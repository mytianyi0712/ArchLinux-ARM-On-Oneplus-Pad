"""cgroup v2 cpuset management.

Preferred mechanism: every rule gets its own cpuset cgroup under
``/sys/fs/cgroup/opd-sched/<rule>``.  Moving a process into that cgroup also
moves its threads and every future child inherits the cpuset, which is exactly
the "sticky" affinity semantics we want.  When cgroup v2 or the cpuset
controller is unavailable the daemon falls back to ``sched_setaffinity``.

Original cgroup memberships are recorded before moving a process so releasing
it puts it back where it came from (typically its systemd slice) instead of
dumping everything into the root cgroup.
"""

from __future__ import annotations

import logging
from pathlib import Path

from .cpulist import format_cpu_list


class CgroupManager:
    def __init__(self, root: str, logger: logging.Logger, parent: str | None = None):
        self.root = Path(root)
        self.parent = Path(parent) if parent else self.root.parent
        self.logger = logger
        self.ok = False
        self.reason = "not initialized"
        self.created: set[str] = set()
        self.originals: dict[int, str] = {}
        self._warned: set[str] = set()
        self.root_rel = "/" + self.root.relative_to(self.parent).as_posix() if self.root != self.parent else "/"

    # -- setup -------------------------------------------------------------
    def setup(self) -> bool:
        controllers_path = self.parent / "cgroup.controllers"
        if not controllers_path.is_file():
            self.reason = f"cgroup v2 not mounted at {self.parent}"
            return False
        controllers = self._read(controllers_path) or ""
        if "cpuset" not in controllers.split():
            self.reason = f"cpuset controller unavailable ({controllers.strip() or 'none'})"
            return False
        # cpuset must be delegated by the parent cgroup and by our own root so
        # that rule cgroups expose cpuset.* files.
        if not self._enable_controller(self.parent, "cpuset"):
            return False
        try:
            self.root.mkdir(parents=True, exist_ok=True)
        except OSError as exc:
            self.reason = f"cannot create {self.root}: {exc}"
            return False
        if not self._enable_controller(self.root, "cpuset"):
            return False
        self.ok = True
        self.reason = "active"
        return True

    def _enable_controller(self, cgroup: Path, controller: str) -> bool:
        path = cgroup / "cgroup.subtree_control"
        try:
            current = self._read(path) or ""
            if controller in current.split():
                return True
            path.write_text(f"+{controller}", encoding="ascii")
            return True
        except OSError as exc:
            self.reason = f"cannot enable {controller} controller in {cgroup}: {exc}"
            return False

    # -- rule cgroups ------------------------------------------------------
    def ensure_group(self, name: str, cpus: tuple[int, ...]) -> bool:
        if not self.ok:
            return False
        self._check_name(name)
        group = self.root / name
        try:
            group.mkdir(exist_ok=True)
        except OSError as exc:
            self.logger.warning("cannot create cgroup %s: %s", group, exc)
            return False
        self.created.add(name)
        try:
            mems_path = self.parent / "cpuset.mems.effective"
            mems = self._read(mems_path) or "0"
            current_mems = self._read(group / "cpuset.mems")
            if current_mems != mems:
                (group / "cpuset.mems").write_text(mems, encoding="ascii")
            desired = format_cpu_list(cpus)
            current = self._read(group / "cpuset.cpus")
            if current != desired:
                (group / "cpuset.cpus").write_text(desired, encoding="ascii")
        except OSError as exc:
            self.logger.warning("cannot configure cgroup %s: %s", group, exc)
            return False
        return True

    def assign(self, pid: int, name: str) -> bool:
        if not self.ok:
            return False
        self._check_name(name)
        if pid not in self.originals:
            rel = self._read_cgroup_rel(pid)
            if rel is None:
                return False
            self.originals[pid] = rel
        try:
            (self.root / name / "cgroup.procs").write_text(str(pid), encoding="ascii")
        except OSError as exc:
            if pid not in self._warned:
                self._warned.add(pid)
                self.logger.warning("cannot move pid %s into cgroup %s: %s", pid, name, exc)
            return False
        return True

    def release(self, pid: int) -> None:
        """Move *pid* back to the cgroup it came from (if still alive)."""
        original = self.originals.pop(pid, None)
        if original is None or not self._alive(pid):
            return
        current = self._read_cgroup_rel(pid)
        if current is None:
            return
        if not (current == self.root_rel or current.startswith(self.root_rel + "/")):
            # Somebody else moved it; leave it alone.
            return
        target = self.parent / (original.lstrip("/") or "") / "cgroup.procs"
        if not target.is_file():
            target = self.parent / "cgroup.procs"
        try:
            target.write_text(str(pid), encoding="ascii")
        except OSError as exc:
            self.logger.debug("cannot move pid %s back to %s: %s", pid, target, exc)

    def cleanup_root(self) -> None:
        """Remove our (now empty) root cgroup, leaving the parent untouched."""
        if not self.ok:
            return
        try:
            self.root.rmdir()
            self.ok = False
        except FileNotFoundError:
            self.ok = False
        except OSError as exc:
            self.logger.debug("cgroup root %s still in use: %s", self.root, exc)

    def forget(self, pid: int) -> None:
        """Drop bookkeeping for *pid* without moving it (pid reuse / exit)."""
        self.originals.pop(pid, None)
        self._warned.discard(pid)

    def cleanup(self, name: str | None = None) -> None:
        if not self.ok:
            return
        names = [name] if name else list(self.created)
        for candidate in names:
            group = self.root / candidate
            try:
                group.rmdir()
                self.created.discard(candidate)
            except FileNotFoundError:
                self.created.discard(candidate)
            except OSError as exc:
                # Still populated (process or threads alive): retry later.
                self.logger.debug("cgroup %s not empty yet: %s", group, exc)

    # -- helpers -----------------------------------------------------------
    @staticmethod
    def _check_name(name: str) -> None:
        if not name or "/" in name or name in (".", ".."):
            raise ValueError(f"invalid cgroup name {name!r}")

    def _read_cgroup_rel(self, pid: int) -> str | None:
        try:
            text = Path(f"/proc/{pid}/cgroup").read_text(encoding="utf-8")
        except OSError:
            return None
        for line in text.splitlines():
            if line.startswith("0::"):
                rel = line[3:].strip()
                return rel or "/"
        return None

    @staticmethod
    def _alive(pid: int) -> bool:
        return Path(f"/proc/{pid}").exists()

    @staticmethod
    def _read(path: Path) -> str | None:
        try:
            return path.read_text(encoding="ascii", errors="replace").strip()
        except OSError:
            return None
