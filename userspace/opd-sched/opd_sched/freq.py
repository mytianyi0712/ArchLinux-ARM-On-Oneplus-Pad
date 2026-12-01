"""Per-policy CPU frequency management.

A policy (``/sys/devices/system/cpu/cpufreq/policyN``) is the hardware unit
that owns ``scaling_min_freq`` / ``scaling_max_freq``.  Rules describe their
wishes per cluster alias; this module aggregates every active rule onto the
policies it overlaps and applies the strictest intersection:

    effective_min = max(requested mins)      # highest lower bound
    effective_max = min(requested maxes)     # lowest upper bound

When no rule constrains a policy any more the original values captured before
the first write are restored (unless somebody else changed them meanwhile).
"""

from __future__ import annotations

import errno
import logging
import os
import re
import time
from dataclasses import dataclass, field
from pathlib import Path

from .cpulist import format_cpu_list

FREQ_ROOT = "/sys/devices/system/cpu/cpufreq"


@dataclass(frozen=True)
class Policy:
    index: int
    path: str
    cpus: tuple[int, ...]
    available: tuple[int, ...] | None
    hw_min: int
    hw_max: int
    governors: tuple[str, ...]


@dataclass(frozen=True)
class Constraint:
    """One rule's frequency/governor wish for a set of CPUs."""

    rule_key: str
    order: int
    cpus: tuple[int, ...]
    min: int | None = None
    max: int | None = None
    governor: str | None = None
    alias: str | None = None
    priority: int = 0


@dataclass
class PolicyState:
    orig_min: int | None = None
    orig_max: int | None = None
    applied_min: int | None = None
    applied_max: int | None = None
    orig_governor: str | None = None
    applied_governor: str | None = None
    sources: set[str] = field(default_factory=set)

    def has_freq_state(self) -> bool:
        return self.applied_min is not None or self.applied_max is not None

    def has_governor_state(self) -> bool:
        return self.applied_governor is not None


def _read_text(path: str) -> str | None:
    try:
        return Path(path).read_text(encoding="ascii", errors="replace").strip()
    except OSError:
        return None


def _read_int(path: str) -> int | None:
    text = _read_text(path)
    if not text:
        return None
    try:
        return int(text)
    except ValueError:
        return None


def _read_int_list(path: str) -> tuple[int, ...] | None:
    text = _read_text(path)
    if not text:
        return None
    values: list[int] = []
    for token in re.split(r"[\s,]+", text):
        if token.isdigit():
            values.append(int(token))
    return tuple(values) if values else None


def _read_cpu_list(path: str) -> tuple[int, ...] | None:
    text = _read_text(path)
    if not text:
        return None
    cpus: set[int] = set()
    for token in re.split(r"[\s,]+", text):
        if not token:
            continue
        if "-" in token:
            lo, _, hi = token.partition("-")
            if lo.isdigit() and hi.isdigit():
                cpus.update(range(int(lo), int(hi) + 1))
        elif token.isdigit():
            cpus.add(int(token))
    return tuple(sorted(cpus)) if cpus else None


def _write_int(path: str, value: int) -> None:
    with open(path, "w", encoding="ascii") as handle:
        handle.write(str(value))


def _write_text(path: str, value: str) -> None:
    with open(path, "w", encoding="ascii") as handle:
        handle.write(value)


def _write_int_verified(path: str, value: int, timeout: float) -> None:
    """Write a cpufreq knob and wait until the kernel reflects the value.

    mtk-cpufreq-hw updates the policy asynchronously: reads right after a
    write can still return the previous value for ~100-200 ms.  Waiting for
    the new value keeps the min/max write ordering valid and lets us log the
    real state instead of a stale one.
    """
    _write_int(path, value)
    deadline = time.monotonic() + timeout
    while True:
        if _read_int(path) == value:
            return
        if time.monotonic() >= deadline:
            raise OSError(
                errno.EIO, f"{path}: write of {value} was not reflected within {timeout}s"
            )
        time.sleep(0.02)


def _write_text_verified(path: str, value: str, timeout: float) -> None:
    _write_text(path, value)
    deadline = time.monotonic() + timeout
    while True:
        if _read_text(path) == value:
            return
        if time.monotonic() >= deadline:
            raise OSError(
                errno.EIO, f"{path}: write of {value!r} was not reflected within {timeout}s"
            )
        time.sleep(0.02)


def _snap_to_available(policy: Policy, low: int, high: int) -> tuple[int, int]:
    """Snap [low, high] to the policy's frequency table (kHz)."""
    hw_min, hw_max = policy.hw_min, policy.hw_max
    low = min(max(low, hw_min), hw_max)
    high = min(max(high, hw_min), hw_max)
    if low > high:
        low = high = max(low, high)
    table = policy.available
    if not table:
        return low, high
    inside = [freq for freq in table if low <= freq <= high]
    if inside:
        return inside[0], inside[-1]
    nearest = min(table, key=lambda freq: (abs(freq - low), freq))
    return nearest, nearest


class FreqManager:
    """Aggregate and apply frequency/governor constraints."""

    def __init__(
        self,
        root: str | Path = FREQ_ROOT,
        logger: logging.Logger | None = None,
        write_timeout: float = 2.0,
        dry_run: bool = False,
    ):
        self.root = Path(root)
        self.logger = logger or logging.getLogger("opd-sched.freq")
        self.write_timeout = write_timeout
        self.dry_run = dry_run
        self.policies = self._discover()
        self.state: dict[str, PolicyState] = {p.path: PolicyState() for p in self.policies}
        # A policy whose write failed is reported as "degraded", but that must
        # only slow the *apply* path down, never block it and never block the
        # restore path: a single transient EIO/EACCES used to pin the CPU at the
        # rule value until the next reboot because both apply and restore
        # returned early (audit §16.1).
        self.degraded: set[str] = set()
        self._cooldown: dict[str, float] = {}
        self._fail_streak: dict[str, int] = {}
        self.errors: list[str] = []
        self._unsupported_governors: set[tuple[str, str]] = set()

    # -- discovery ---------------------------------------------------------
    def _discover(self) -> list[Policy]:
        policies: list[Policy] = []
        if not self.root.is_dir():
            self.logger.warning("cpufreq sysfs root %s is missing; frequency control disabled", self.root)
            return policies
        for policy_dir in sorted(self.root.glob("policy*"), key=lambda p: _policy_index(p.name)):
            if not policy_dir.is_dir():
                continue
            cpus = _read_cpu_list(str(policy_dir / "related_cpus")) or _read_cpu_list(
                str(policy_dir / "affected_cpus")
            )
            hw_min = _read_int(str(policy_dir / "cpuinfo_min_freq"))
            hw_max = _read_int(str(policy_dir / "cpuinfo_max_freq"))
            available = _read_int_list(
                str(policy_dir / "scaling_available_frequencies")
            ) or _read_int_list(str(policy_dir / "available_frequencies"))
            available = tuple(sorted(available)) if available else None
            if hw_min is None:
                hw_min = available[0] if available else 0
            if hw_max is None:
                hw_max = available[-1] if available else 0
            if not cpus or hw_min is None or hw_max is None or hw_min <= 0 or hw_max < hw_min:
                self.logger.warning("skipping unusable cpufreq policy %s", policy_dir)
                continue
            raw_gov = _read_text(str(policy_dir / "scaling_available_governors"))
            gov_names = tuple(raw_gov.split()) if raw_gov else ()
            policies.append(
                Policy(
                    index=_policy_index(policy_dir.name),
                    path=str(policy_dir),
                    cpus=cpus,
                    available=available,
                    hw_min=hw_min,
                    hw_max=hw_max,
                    governors=gov_names,
                )
            )
        return policies

    # -- public API --------------------------------------------------------
    def reconcile(self, constraints: list[Constraint]) -> list[str]:
        """Apply *constraints* and return a list of human readable changes."""
        changes: list[str] = []
        if not self.policies:
            return changes
        ordered = sorted(constraints, key=lambda c: (-c.priority, c.order))
        for policy in self.policies:
            relevant = [c for c in ordered if set(c.cpus) & set(policy.cpus)]
            st = self.state[policy.path]
            st.sources = {c.rule_key for c in relevant}
            freq_reqs = [c for c in relevant if c.min is not None or c.max is not None]
            gov_reqs = [c for c in relevant if c.governor]
            changes.extend(self._reconcile_freq(policy, st, freq_reqs))
            changes.extend(self._reconcile_governor(policy, st, gov_reqs))
        # Forget cooldowns whose policy disappeared (hotplug/offline), so the
        # dict cannot grow without bound on a long-running daemon.
        live = {p.path for p in self.policies}
        for path in [p for p in self._cooldown if p not in live]:
            self._cooldown.pop(path, None)
            self._fail_streak.pop(path, None)
            self.degraded.discard(path)
        return changes

    def snapshot(self) -> list[dict]:
        result: list[dict] = []
        for policy in self.policies:
            st = self.state[policy.path]
            current_min = _read_int(os.path.join(policy.path, "scaling_min_freq"))
            current_max = _read_int(os.path.join(policy.path, "scaling_max_freq"))
            current_gov = _read_text(os.path.join(policy.path, "scaling_governor"))
            result.append(
                {
                    "policy": policy.index,
                    "path": policy.path,
                    "cpus": format_cpu_list(policy.cpus),
                    "hw_min": policy.hw_min,
                    "hw_max": policy.hw_max,
                    "available_count": len(policy.available) if policy.available else 0,
                    "min": current_min,
                    "max": current_max,
                    "governor": current_gov,
                    "original": {
                        "min": st.orig_min,
                        "max": st.orig_max,
                        "governor": st.orig_governor,
                    },
                    "managed": st.has_freq_state() or st.has_governor_state(),
                    "degraded": policy.path in self.degraded,
                    "sources": sorted(st.sources),
                }
            )
        return result

    def restore_all(self) -> None:
        # On shutdown the daemon is leaving: a retry cooldown must not stop the
        # final restore attempt, because there will be no later reconcile to
        # retry it.  Clear the cooldowns (and the degraded marks) so the
        # original frequencies/governor are put back now (audit §16.1: "only
        # logs/rate-limiting, never block the restore path").
        self._cooldown.clear()
        self._fail_streak.clear()
        self.degraded.clear()
        for policy in self.policies:
            st = self.state[policy.path]
            if st.has_freq_state():
                self._restore_freq(policy, st)
            if st.has_governor_state():
                self._restore_governor(policy, st)
            st.sources.clear()

    # -- frequency ---------------------------------------------------------
    def _reconcile_freq(self, policy: Policy, st: PolicyState, reqs: list[Constraint]) -> list[str]:
        if not reqs:
            return self._restore_freq(policy, st)
        base_min = st.orig_min if st.orig_min is not None else _read_int(
            os.path.join(policy.path, "scaling_min_freq")
        )
        base_max = st.orig_max if st.orig_max is not None else _read_int(
            os.path.join(policy.path, "scaling_max_freq")
        )
        if base_min is None or base_max is None:
            self._record_error(f"cannot read scaling_min/max_freq of {policy.path}")
            return []
        mins = [c.min for c in reqs if c.min is not None]
        maxes = [c.max for c in reqs if c.max is not None]
        desired_min = max(mins) if mins else base_min
        desired_max = min(maxes) if maxes else base_max
        conflict = desired_min > desired_max
        if conflict:
            pinned = min(max(desired_min, policy.hw_min), policy.hw_max)
            pinned, _ = _snap_to_available(policy, pinned, policy.hw_max)
            desired_min = desired_max = pinned
        target_min, target_max = _snap_to_available(policy, desired_min, desired_max)
        if st.applied_min is not None and st.applied_max is not None:
            current_min, current_max = st.applied_min, st.applied_max
        else:
            current_min = _read_int(os.path.join(policy.path, "scaling_min_freq"))
            current_max = _read_int(os.path.join(policy.path, "scaling_max_freq"))
        if current_min is None or current_max is None:
            self._record_error(f"cannot read scaling_min/max_freq of {policy.path}")
            return []
        if (current_min, current_max) == (target_min, target_max):
            return []
        if conflict:
            self.logger.warning(
                "frequency conflict on policy%s: requested bounds are empty; "
                "pinning to %s kHz",
                policy.index, target_min,
            )
        if self.dry_run:
            message = (
                f"[dry-run] policy{policy.index}: would set "
                f"scaling_min/max_freq {target_min}/{target_max} kHz "
                f"(rules: {', '.join(sorted(st.sources)) or '-'})"
            )
            self.logger.info("%s", message)
            return [message]
        if self._cooling(policy.path):
            return []
        if st.orig_min is None:
            st.orig_min = current_min
            st.orig_max = current_max
        try:
            self._set_minmax(policy, current_min, current_max, target_min, target_max)
        except OSError as exc:
            self._degrade(policy, exc)
            return []
        self._recovered(policy)
        st.applied_min, st.applied_max = target_min, target_max
        message = (
            f"policy{policy.index}: scaling_min/max_freq {target_min}/{target_max} kHz "
            f"(rules: {', '.join(sorted(st.sources)) or '-'})"
        )
        self.logger.info("%s", message)
        return [message]

    def _set_minmax(
        self,
        policy: Policy,
        current_min: int,
        current_max: int,
        new_min: int,
        new_max: int,
    ) -> None:
        mi_path = os.path.join(policy.path, "scaling_min_freq")
        ma_path = os.path.join(policy.path, "scaling_max_freq")
        # Keep max >= min at every step: raise max first, verify it, then min,
        # then lower max to its final value.
        first_max = max(new_max, current_min)
        if first_max != current_max:
            _write_int_verified(ma_path, first_max, self.write_timeout)
        if new_min != current_min:
            _write_int_verified(mi_path, new_min, self.write_timeout)
        if new_max != first_max:
            _write_int_verified(ma_path, new_max, self.write_timeout)

    def _restore_freq(self, policy: Policy, st: PolicyState) -> list[str]:
        if not st.has_freq_state():
            return []
        if self.dry_run:
            self.logger.info(
                "[dry-run] policy%s: would restore scaling_min/max_freq", policy.index
            )
            st.applied_min = st.applied_max = None
            st.orig_min = st.orig_max = None
            return []
        if self._cooling(policy.path):
            return []
        current_min = _read_int(os.path.join(policy.path, "scaling_min_freq"))
        current_max = _read_int(os.path.join(policy.path, "scaling_max_freq"))
        if current_min is None or current_max is None:
            self._record_error(f"cannot read scaling_min/max_freq of {policy.path}")
            return []
        restore_min = st.applied_min is not None and current_min == st.applied_min
        restore_max = st.applied_max is not None and current_max == st.applied_max
        base_min = st.orig_min if st.orig_min is not None else current_min
        base_max = st.orig_max if st.orig_max is not None else current_max
        target_min = base_min if restore_min else current_min
        target_max = base_max if restore_max else current_max
        if target_min > target_max:
            target_min = target_max = min(target_min, policy.hw_max)
        if not restore_min and not restore_max:
            self.logger.warning(
                "policy%s: not restoring frequency, current %s/%s changed outside opd-sched "
                "(applied %s/%s)",
                policy.index, current_min, current_max, st.applied_min, st.applied_max,
            )
            st.applied_min = st.applied_max = None
            st.orig_min = st.orig_max = None
            return []
        if (current_min, current_max) != (target_min, target_max):
            try:
                self._set_minmax(
                    policy, current_min, current_max, target_min, target_max
                )
            except OSError as exc:
                self._degrade(policy, exc)
                return []
        if not restore_min:
            self.logger.warning(
                "policy%s: scaling_min_freq was changed outside opd-sched; keeping %s kHz",
                policy.index, current_min,
            )
        if not restore_max:
            self.logger.warning(
                "policy%s: scaling_max_freq was changed outside opd-sched; keeping %s kHz",
                policy.index, current_max,
            )
        st.applied_min = st.applied_max = None
        st.orig_min = st.orig_max = None
        message = (
            f"policy{policy.index}: restored scaling_min/max_freq {target_min}/{target_max} kHz"
        )
        self.logger.info("%s", message)
        return [message]

    # -- governor ----------------------------------------------------------
    def _reconcile_governor(self, policy: Policy, st: PolicyState, reqs: list[Constraint]) -> list[str]:
        if not reqs:
            return self._restore_governor(policy, st)
        wanted = reqs[0].governor
        others = sorted({c.governor for c in reqs if c.governor != wanted})
        current = _read_text(os.path.join(policy.path, "scaling_governor"))
        if current is None:
            return []
        if current == wanted:
            if st.applied_governor is not None:
                st.applied_governor = wanted
            return []
        if others:
            self.logger.warning(
                "policy%s: conflicting governors %s; using %r from the highest priority rule",
                policy.index, sorted({wanted, *others}), wanted,
            )
        if policy.governors and wanted not in policy.governors:
            marker = (policy.path, wanted)
            if marker not in self._unsupported_governors:
                self._unsupported_governors.add(marker)
                self.logger.warning(
                    "policy%s: governor %r not in %s; skipping",
                    policy.index, wanted, list(policy.governors),
                )
            return []
        if self.dry_run:
            self.logger.info(
                "[dry-run] policy%s: would set scaling_governor %r", policy.index, wanted
            )
            return []
        if self._cooling(policy.path):
            return []
        if st.orig_governor is None:
            st.orig_governor = current
        try:
            _write_text_verified(
                os.path.join(policy.path, "scaling_governor"),
                str(wanted),
                self.write_timeout,
            )
        except OSError as exc:
            self._degrade(policy, exc)
            return []
        self._recovered(policy)
        st.applied_governor = wanted
        message = f"policy{policy.index}: scaling_governor {wanted}"
        self.logger.info("%s", message)
        return [message]

    def _restore_governor(self, policy: Policy, st: PolicyState) -> list[str]:
        if not st.has_governor_state():
            return []
        if self.dry_run:
            st.applied_governor = None
            st.orig_governor = None
            return []
        # Rate-limit retries after a failed write, but never block the path:
        # the cooldown expires on its own and restore_all() clears it so the
        # final restore always runs (audit §16.1).  There is deliberately no
        # `degraded` early-return: that used to pin the rule's governor until
        # reboot.
        if self._cooling(policy.path):
            return []
        current = _read_text(os.path.join(policy.path, "scaling_governor"))
        if current != st.applied_governor:
            self.logger.warning(
                "policy%s: not restoring governor, current %r changed outside opd-sched",
                policy.index, current,
            )
            st.applied_governor = None
            st.orig_governor = None
            return []
        if st.orig_governor is None or current == st.orig_governor:
            st.applied_governor = None
            st.orig_governor = None
            return []
        try:
            _write_text_verified(
                os.path.join(policy.path, "scaling_governor"),
                st.orig_governor,
                self.write_timeout,
            )
        except OSError as exc:
            self._degrade(policy, exc)
            return []
        self._recovered(policy)
        message = f"policy{policy.index}: restored scaling_governor {st.orig_governor}"
        self.logger.info("%s", message)
        st.applied_governor = None
        st.orig_governor = None
        return [message]

    # -- helpers -----------------------------------------------------------
    def _cooling(self, path: str) -> bool:
        """True while a failed policy is in its retry cooldown.

        Cooling only skips *writes for the moment*; it never makes the policy
        unmanaged, so a later reconcile retries and can recover on its own.
        """
        until = self._cooldown.get(path)
        return until is not None and time.monotonic() < until

    def _degrade(self, policy: Policy, exc: OSError) -> None:
        streak = self._fail_streak.get(policy.path, 0) + 1
        self._fail_streak[policy.path] = streak
        # Exponential backoff capped at 60 s, so a permanently failing knob is
        # not hammered but a transient one is retried soon enough to restore.
        backoff = min(60.0, 0.5 * (2 ** min(streak - 1, 7)))
        self._cooldown[policy.path] = time.monotonic() + backoff
        if policy.path not in self.degraded:
            self.degraded.add(policy.path)
            self.logger.warning(
                "policy%s: frequency writes failed (%s); backing off %.1f s (retries continue, restore is not blocked)",
                policy.index, exc, backoff,
            )
        self._record_error(f"policy{policy.index}: {exc}")

    def _recovered(self, policy: Policy) -> None:
        if policy.path in self.degraded:
            self.degraded.discard(policy.path)
            self.logger.info(
                "policy%s: frequency writes are working again; left degraded state",
                policy.index,
            )
        self._fail_streak.pop(policy.path, None)
        self._cooldown.pop(policy.path, None)

    def _record_error(self, message: str) -> None:
        self.errors.append(message)
        if len(self.errors) > 32:
            del self.errors[:-32]


def _policy_index(name: str) -> int:
    match = re.fullmatch(r"policy(\d+)", name)
    return int(match.group(1)) if match else 1 << 30
