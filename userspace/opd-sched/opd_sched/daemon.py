"""Daemon loop: proc connector / poll driven reconciliation, reload, status."""

from __future__ import annotations

import json
import logging
import os
import select
import signal
import time

from . import __version__
from .config import Config, ConfigError, load_config
from .connector import ProcConnector
from .engine import Engine
from .inotify import IN_ATTRIB, IN_DELETE_SELF, InotifyWatcher
from .procfs import read_starttime
from .util import atomic_write_text, get_logger, utc_now_iso

STATE_FILENAME = "state.json"
PID_FILENAME = "opd-sched.pid"
STATE_INTERVAL = 2.0
MTIME_INTERVAL = 1.0


def state_path(state_dir: str, override: str | None = None) -> str:
    return override or os.environ.get("OPD_SCHED_STATE") or os.path.join(state_dir, STATE_FILENAME)


def pid_path(state_dir: str, override: str | None = None) -> str:
    return override or os.environ.get("OPD_SCHED_PID") or os.path.join(state_dir, PID_FILENAME)


def pid_file_path(state_dir: str, override: str | None = None) -> str:
    """Resolve the pid file path, honouring an explicit override.

    ``pid_path`` returns the override verbatim, which is right for
    ``--pid-file`` but wrong for the directory-based lookup in
    ``pid_owner``: passing the override twice would glue it onto itself.  This
    helper returns the directory/id form so ``pid_owner`` can take the same
    arguments as ``state_path``.
    """
    if override:
        return override
    env = os.environ.get("OPD_SCHED_PID")
    if env:
        return env
    return os.path.join(state_dir, PID_FILENAME)


def read_state_file(path: str) -> dict | None:
    try:
        with open(path, "r", encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, ValueError):
        return None
    return data if isinstance(data, dict) else None


def process_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    except OSError:
        return True
    return True


def pid_owner(state_dir: str, override: str | None = None) -> tuple[int, int | None] | None:
    """Return (pid, starttime) of the instance owning the pid file, or None.

    The pid file alone cannot identify a process: after a reboot or a pid
    wraparound the recorded number may belong to an unrelated process.  Record
    the kernel starttime next to it and compare, so a stale file is treated as
    free instead of making the daemon refuse to start forever.
    """
    path = pid_file_path(state_dir, override)
    try:
        text = open(path, "r", encoding="ascii").read().strip()
    except OSError:
        return None
    parts = text.split()
    if not parts or not parts[0].isdigit():
        return None
    pid = int(parts[0])
    if not process_alive(pid):
        return None
    recorded = int(parts[1]) if len(parts) > 1 and parts[1].isdigit() else None
    if recorded is not None:
        current = read_starttime(pid)
        if current is not None and current != recorded:
            return None
    return pid, recorded


class SchedulerDaemon:
    def __init__(
        self,
        config_path: str,
        *,
        extra_profiles: tuple[str, ...] = (),
        log_level: str | None = None,
        dry_run: bool = False,
        state_override: str | None = None,
        pid_override: str | None = None,
    ):
        self.config_path = os.path.abspath(config_path)
        self.extra_profiles = tuple(extra_profiles)
        self.dry_run = dry_run
        self.state_override = state_override or os.environ.get("OPD_SCHED_STATE")
        self.pid_override = pid_override or os.environ.get("OPD_SCHED_PID")
        self.logger = get_logger("info")
        self._level = log_level
        self.config: Config | None = None
        self.engine: Engine | None = None
        self.state_file = ""
        self.pid_file = ""
        self._stop = False
        self._reload_requested = False
        self._wake_r: int | None = None
        self._wake_w: int | None = None
        self._inotify: InotifyWatcher | None = None
        self._connector: ProcConnector | None = None
        self._config_stamp: tuple[int, int, int] | None = None
        self._script_started = utc_now_iso()

    # -- setup -------------------------------------------------------------
    def _load(self) -> Config:
        config = load_config(self.config_path)
        level = self._level or config.log_level
        self.logger.setLevel(getattr(logging, level.upper()))
        self.config = config
        self.state_file = state_path(config.state_dir, self.state_override)
        self.pid_file = pid_path(config.state_dir, self.pid_override)
        return config

    def _build_engine(self, config: Config) -> Engine:
        rules = config.selected_rules(self.extra_profiles)
        return Engine(config, self.logger, rules=rules, dry_run=self.dry_run)

    def _stamp(self) -> tuple[int, int, int] | None:
        try:
            info = os.stat(self.config_path)
        except OSError:
            return None
        return (info.st_mtime_ns, info.st_size, info.st_ino)

    def _setup_signals(self) -> None:
        wake_r, wake_w = os.pipe()
        os.set_blocking(wake_r, False)
        os.set_blocking(wake_w, False)
        self._wake_r, self._wake_w = wake_r, wake_w

        def on_hup(_signum, _frame):
            self._reload_requested = True

        def on_stop(_signum, _frame):
            self._stop = True

        signal.set_wakeup_fd(wake_w)
        signal.signal(signal.SIGHUP, on_hup)
        signal.signal(signal.SIGTERM, on_stop)
        signal.signal(signal.SIGINT, on_stop)

    def _setup_inotify(self) -> None:
        watcher = InotifyWatcher(self.logger)
        if not watcher.active:
            self.logger.info("config reload falls back to mtime polling")
            return
        directory = os.path.dirname(self.config_path) or "."
        if watcher.add(directory) and watcher.add(self.config_path):
            self._inotify = watcher
        else:
            watcher.close()
            self.logger.info("config reload falls back to mtime polling")

    def _drain_wake(self) -> None:
        if self._wake_r is None:
            return
        try:
            while os.read(self._wake_r, 4096):
                pass
        except BlockingIOError:
            pass
        except OSError:
            pass

    # -- state -------------------------------------------------------------
    def _status_payload(self, *, running: bool, error: str | None = None) -> dict:
        engine = self.engine
        payload: dict = {
            "schema": 1,
            "version": __version__,
            "running": running,
            "pid": os.getpid(),
            "started_at": self._script_started,
            "updated_at": utc_now_iso(),
            "config": {
                "path": self.config_path,
                "stamp": list(self._config_stamp) if self._config_stamp else None,
                "profiles": self.config.profile_names() if self.config else [],
                "active_profiles": (
                    self.config.active_profiles + list(self.extra_profiles)
                    if self.config
                    else []
                ),
            },
            "event_source": (
                "proc-connector"
                if self._connector is not None and self._connector.active
                else "poll"
            ),
            "poll_interval": self.config.poll_interval if self.config else None,
        }
        if error:
            payload["error"] = error
        if engine is not None:
            payload.update(engine.status())
        return payload

    def _write_state(self, *, running: bool, error: str | None = None) -> None:
        if not self.state_file:
            return
        payload = self._status_payload(running=running, error=error)
        try:
            atomic_write_text(
                self.state_file, json.dumps(payload, indent=2, sort_keys=False) + "\n"
            )
        except OSError as exc:
            self.logger.warning("cannot write state file %s: %s", self.state_file, exc)

    def _ensure_runtime_dir(self) -> None:
        directory = os.path.dirname(self.state_file) or "."
        try:
            os.makedirs(directory, exist_ok=True)
        except OSError as exc:
            self.logger.warning("cannot create runtime directory %s: %s", directory, exc)

    # -- reload ------------------------------------------------------------
    def _reload(self) -> bool:
        self._reload_requested = False
        self.logger.info("reloading configuration %s", self.config_path)
        try:
            config = load_config(self.config_path)
            rules = config.selected_rules(self.extra_profiles)
        except ConfigError as exc:
            self.logger.error("configuration reload rejected: %s", exc)
            self._config_stamp = self._stamp()
            return False
        level = self._level or config.log_level
        self.logger.setLevel(getattr(logging, level.upper()))
        # Release the old assignments *before* building the new engine: the
        # shutdown removes our cgroup root when it becomes empty, and the new
        # engine must be able to create it again.
        old_engine = self.engine
        if old_engine is not None:
            old_engine.shutdown()
        try:
            new_engine = Engine(config, self.logger, rules=rules, dry_run=self.dry_run)
        except Exception as exc:  # pragma: no cover - defensive
            self.logger.error("cannot build engine for reloaded config: %s", exc)
            if self.config is not None:
                try:
                    self.engine = Engine(
                        self.config,
                        self.logger,
                        rules=self.config.selected_rules(self.extra_profiles),
                        dry_run=self.dry_run,
                    )
                except Exception:  # pragma: no cover - defensive
                    self.engine = None
            return False
        self.config = config
        self.engine = new_engine
        self._config_stamp = self._stamp()
        self.logger.info("configuration reloaded (%d rules)", len(rules))
        return True

    def _ensure_single_instance(self) -> bool:
        """Refuse to start when another live daemon owns the pid file.

        The old code wrote the pid file and never read it, so two instances
        could manage the same processes and fight over the same counters
        (audit §16.2).  A stale file (dead pid, or a pid reused by another
        process with a different starttime) is removed and the start proceeds.
        """
        if not self.pid_file:
            return True
        owner = pid_owner(os.path.dirname(self.pid_file) or ".", self.pid_file)
        if owner is None:
            # Stale file (dead pid or reused pid with another starttime): clear
            # it and start normally.
            try:
                os.unlink(self.pid_file)
            except OSError:
                pass
            return True
        pid, starttime = owner
        self.logger.error(
            "another opd-sched is already running (pid %s%s); not starting a second instance",
            pid, f", starttime {starttime}" if starttime is not None else "",
        )
        return False

    def _claim_pid_file(self) -> None:
        if not self.pid_file:
            return
        start = read_starttime(os.getpid())
        content = f"{os.getpid()}"
        if start is not None:
            content += f" {start}"
        atomic_write_text(self.pid_file, content + "\n", mode=0o644)

    # -- main loop ---------------------------------------------------------
    def run(self) -> int:
        try:
            config = self._load()
        except ConfigError as exc:
            self.logger.error("%s", exc)
            return 2
        level = self._level or config.log_level
        self.logger.setLevel(getattr(logging, level.upper()))
        self_logger = self.logger
        self_logger.info("opd-sched %s starting with %s", __version__, self.config_path)

        self._ensure_runtime_dir()
        if not self._ensure_single_instance():
            return 1
        self._setup_signals()
        self._setup_inotify()
        self._connector = ProcConnector(self.logger)
        self._connector.open()
        self._config_stamp = self._stamp()

        self.engine = self._build_engine(config)
        try:
            self._claim_pid_file()
        except OSError as exc:
            self_logger.warning("cannot write pid file %s: %s", self.pid_file, exc)
        self._write_state(running=True)

        scan_interval = config.poll_interval
        if self._connector is not None and self._connector.active:
            scan_interval = max(config.poll_interval, config.reconcile_interval)
        next_scan = time.monotonic()
        next_state = time.monotonic() + STATE_INTERVAL
        next_mtime = time.monotonic() + MTIME_INTERVAL
        pending_scan = False

        try:
            while not self._stop:
                now = time.monotonic()
                timeout = max(0.0, next_scan - now)
                timeout = min(timeout, max(0.0, next_state - now), max(0.0, next_mtime - now))
                read_fds: list[int] = []
                if self._wake_r is not None:
                    read_fds.append(self._wake_r)
                if self._connector is not None and self._connector.fd is not None:
                    read_fds.append(self._connector.fd)
                if self._inotify is not None and self._inotify.fd is not None:
                    read_fds.append(self._inotify.fd)
                try:
                    ready, _, _ = select.select(read_fds, [], [], min(timeout, 1.0))
                except InterruptedError:
                    continue

                if self._wake_r is not None and self._wake_r in ready:
                    self._drain_wake()

                if self._connector is not None and self._connector.fd is not None:
                    if self._connector.fd in ready:
                        events = self._connector.read()
                        if events:
                            pending_scan = True
                            for event in events:
                                if event.kind & 0x04:  # PROC_EVENT_EXIT
                                    self.logger.debug(
                                        "process exit event pid=%s tgid=%s",
                                        event.pid, event.tgid,
                                    )

                if self._inotify is not None and self._inotify.fd is not None:
                    if self._inotify.fd in ready:
                        for path, mask in self._inotify.read():
                            if mask & (IN_DELETE_SELF | IN_ATTRIB) and path == self.config_path:
                                self._reload_requested = True
                            elif os.path.basename(path) == os.path.basename(self.config_path):
                                self._reload_requested = True
                            elif mask & IN_DELETE_SELF:
                                self._reload_requested = True

                now = time.monotonic()
                if now >= next_mtime:
                    next_mtime = now + MTIME_INTERVAL
                    stamp = self._stamp()
                    if stamp is not None and self._config_stamp is not None and stamp != self._config_stamp:
                        self._reload_requested = True

                if self._reload_requested:
                    if self._reload():
                        scan_interval = self.config.poll_interval if self.config else scan_interval
                        if self._connector is not None and self._connector.active:
                            scan_interval = max(
                                self.config.poll_interval if self.config else 1.0,
                                self.config.reconcile_interval if self.config else 5.0,
                            )
                        pending_scan = True

                if self._stop:
                    break

                now = time.monotonic()
                if pending_scan or now >= next_scan:
                    pending_scan = False
                    if self.engine is not None:
                        try:
                            self.engine.reconcile()
                        except Exception as exc:  # pragma: no cover - keep daemon alive
                            self_logger.exception("reconcile failed: %s", exc)
                    next_scan = time.monotonic() + scan_interval
                    self._write_state(running=True)
                    next_state = time.monotonic() + STATE_INTERVAL

                now = time.monotonic()
                if now >= next_state:
                    self._write_state(running=True)
                    next_state = now + STATE_INTERVAL
        finally:
            self_logger.info("opd-sched stopping; restoring managed state")
            if self.engine is not None:
                try:
                    self.engine.shutdown()
                except Exception as exc:  # pragma: no cover - defensive
                    self_logger.warning("shutdown cleanup failed: %s", exc)
            self._write_state(running=False)
            self._cleanup_runtime()
        return 0

    def _cleanup_runtime(self) -> None:
        if self._connector is not None:
            self._connector.close()
        if self._inotify is not None:
            self._inotify.close()
        if self._wake_r is not None:
            try:
                os.close(self._wake_r)
            except OSError:
                pass
        if self._wake_w is not None:
            try:
                os.close(self._wake_w)
            except OSError:
                pass
        signal.set_wakeup_fd(-1)
        if self.pid_file:
            try:
                os.unlink(self.pid_file)
            except OSError:
                pass
