"""Per-process scheduling actions: nice, ioprio, scheduler policy, affinity.

Every action records the value it replaced so the daemon can undo it when a
rule stops matching.  Restoration is best effort and only happens when the
current value still equals the value opd-sched wrote; external changes are
never clobbered.  Missing privileges only produce a warning.
"""

from __future__ import annotations

import ctypes
import logging
import os
import platform
from dataclasses import dataclass, field

from .config import Rule
from .procfs import ProcInfo

_IOPRIO_WHO_PROCESS = 1
_IOPRIO_CLASS_SHIFT = 13

_SYSCALLS = {
    "x86_64": (251, 252),
    "aarch64": (30, 31),
    "arm64": (30, 31),
    "armv7l": (314, 315),
    "i686": (289, 290),
    "i386": (289, 290),
    "riscv64": (30, 31),
    "loongarch64": (30, 31),
}

SCHED_POLICIES = {
    "batch": getattr(os, "SCHED_BATCH", 3),
    "idle": getattr(os, "SCHED_IDLE", 5),
    "other": getattr(os, "SCHED_OTHER", 0),
}

_libc = ctypes.CDLL(None, use_errno=True)


def ioprio_value(cls: int, data: int) -> int:
    return (cls << _IOPRIO_CLASS_SHIFT) | data


def ioprio_set(pid: int, value: int) -> None:
    syscall_set, _ = _SYSCALLS.get(platform.machine(), (251, 252))
    result = _libc.syscall(syscall_set, _IOPRIO_WHO_PROCESS, pid, value)
    if result != 0:
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error))


def ioprio_get(pid: int) -> int:
    _, syscall_get = _SYSCALLS.get(platform.machine(), (251, 252))
    result = _libc.syscall(syscall_get, _IOPRIO_WHO_PROCESS, pid)
    if result < 0:
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error))
    return int(result)


@dataclass
class ProcessState:
    """Original values captured before opd-sched modified a process."""

    nice_applied: int | None = None
    nice_original: int | None = None
    ioprio_applied: int | None = None
    ioprio_original: dict[int, int] = field(default_factory=dict)
    sched_applied: int | None = None
    sched_original: dict[int, int] = field(default_factory=dict)
    affinity_applied: tuple[int, ...] | None = None
    affinity_original: dict[int, frozenset[int]] = field(default_factory=dict)
    errors: list[str] = field(default_factory=list)

    def touched(self) -> bool:
        return any(
            (
                self.nice_applied is not None,
                self.ioprio_applied is not None,
                self.sched_applied is not None,
                self.affinity_applied is not None,
            )
        )


def _log_action(logger: logging.Logger, message: str) -> None:
    logger.debug("%s", message)


def _tids(pid: int, info: ProcInfo | None) -> tuple[int, ...]:
    if info is not None and info.threads:
        return info.threads
    return (pid,)


def _apply_nice(pid: int, rule: Rule, state: ProcessState, logger: logging.Logger, dry: bool) -> None:
    if rule.nice is None:
        return
    try:
        original = os.getpriority(os.PRIO_PROCESS, pid)
    except OSError as exc:
        state.errors.append(f"nice get failed for {pid}: {exc}")
        logger.warning("cannot read nice of pid %s: %s", pid, exc)
        return
    if original == rule.nice:
        return
    if not dry:
        try:
            os.setpriority(os.PRIO_PROCESS, pid, rule.nice)
        except OSError as exc:
            state.errors.append(f"nice set failed for {pid}: {exc}")
            logger.warning(
                "cannot set nice %s for pid %s: %s (degraded)", rule.nice, pid, exc
            )
            return
    state.nice_applied = rule.nice
    state.nice_original = original


def _apply_ioprio(
    pid: int, tids: tuple[int, ...], rule: Rule, state: ProcessState,
    logger: logging.Logger, dry: bool,
) -> None:
    if rule.ioprio is None:
        return
    target = ioprio_value(rule.ioprio.cls, rule.ioprio.data)
    applied = False
    for tid in tids:
        try:
            current = ioprio_get(tid)
        except OSError as exc:
            state.errors.append(f"ioprio get failed for {tid}: {exc}")
            logger.debug("cannot read ioprio of tid %s: %s", tid, exc)
            continue
        if current != target:
            if not dry:
                try:
                    ioprio_set(tid, target)
                except OSError as exc:
                    state.errors.append(f"ioprio set failed for {tid}: {exc}")
                    logger.warning(
                        "cannot set ioprio %s for tid %s: %s (degraded)",
                        rule.ioprio, tid, exc,
                    )
                    continue
            state.ioprio_original.setdefault(tid, current)
            applied = True
        elif tid not in state.ioprio_original:
            state.ioprio_original[tid] = current
    if applied:
        state.ioprio_applied = target


def _apply_sched(
    pid: int, tids: tuple[int, ...], rule: Rule, state: ProcessState,
    logger: logging.Logger, dry: bool,
) -> None:
    if rule.sched is None:
        return
    target = SCHED_POLICIES[rule.sched]
    applied = False
    for tid in tids:
        try:
            current = os.sched_getscheduler(tid)
        except OSError as exc:
            state.errors.append(f"sched get failed for {tid}: {exc}")
            logger.debug("cannot read scheduler policy of tid %s: %s", tid, exc)
            continue
        if current != target:
            if not dry:
                try:
                    os.sched_setscheduler(tid, target, os.sched_param(0))
                except OSError as exc:
                    state.errors.append(f"sched set failed for {tid}: {exc}")
                    logger.warning(
                        "cannot set scheduler policy %s for tid %s: %s (degraded)",
                        rule.sched, tid, exc,
                    )
                    continue
            state.sched_original.setdefault(tid, current)
            applied = True
        elif tid not in state.sched_original:
            state.sched_original[tid] = current
    if applied:
        state.sched_applied = target


def apply_affinity(
    pid: int, cpus: tuple[int, ...], info: ProcInfo | None,
    state: ProcessState, logger: logging.Logger, dry: bool,
) -> None:
    """Set the affinity mask on every thread of *pid* (new threads inherit)."""
    tids = _tids(pid, info)
    applied_tids: list[int] = []
    for tid in tids:
        try:
            current = frozenset(os.sched_getaffinity(tid))
        except OSError as exc:
            state.errors.append(f"affinity get failed for {tid}: {exc}")
            logger.debug("cannot read affinity of tid %s: %s", tid, exc)
            continue
        desired = frozenset(cpus)
        if current == desired:
            state.affinity_original.setdefault(tid, current)
            continue
        if not dry:
            try:
                os.sched_setaffinity(tid, desired)
            except OSError as exc:
                state.errors.append(f"affinity set failed for {tid}: {exc}")
                logger.warning(
                    "cannot set affinity %s for tid %s: %s (degraded)",
                    sorted(desired), tid, exc,
                )
                continue
        state.affinity_original.setdefault(tid, current)
        applied_tids.append(tid)
    if applied_tids:
        state.affinity_applied = tuple(cpus)


def apply_process(
    pid: int,
    info: ProcInfo | None,
    rule: Rule,
    logger: logging.Logger,
    *,
    dry_run: bool = False,
    with_affinity: bool = True,
    affinity_cpus: tuple[int, ...] | None = None,
) -> ProcessState:
    """Apply all non-cgroup actions of *rule* to *pid*."""
    state = ProcessState()
    tids = _tids(pid, info)
    _apply_nice(pid, rule, state, logger, dry_run)
    _apply_ioprio(pid, tids, rule, state, logger, dry_run)
    _apply_sched(pid, tids, rule, state, logger, dry_run)
    if with_affinity and (affinity_cpus or rule.cpus):
        apply_affinity(
            pid,
            affinity_cpus if affinity_cpus is not None else rule.cpus,  # type: ignore[arg-type]
            info, state, logger, dry_run,
        )
    if state.touched():
        _log_action(
            logger,
            f"pid {pid} rule {rule.key}: "
            f"nice={rule.nice} ioprio={rule.ioprio} sched={rule.sched} "
            f"cpus={rule.cpus_spec}",
        )
    return state


def _restore_ioprio(state: ProcessState, logger: logging.Logger, dry: bool) -> None:
    if state.ioprio_applied is None:
        return
    for tid, original in state.ioprio_original.items():
        try:
            current = ioprio_get(tid)
        except OSError:
            continue
        if current != state.ioprio_applied:
            continue
        if dry:
            continue
        try:
            ioprio_set(tid, original)
        except OSError as exc:
            logger.debug("cannot restore ioprio of tid %s: %s", tid, exc)


def _restore_sched(state: ProcessState, logger: logging.Logger, dry: bool) -> None:
    if state.sched_applied is None:
        return
    for tid, original in state.sched_original.items():
        try:
            current = os.sched_getscheduler(tid)
        except OSError:
            continue
        if current != state.sched_applied:
            continue
        if dry:
            continue
        try:
            os.sched_setscheduler(tid, original, os.sched_param(0))
        except OSError as exc:
            logger.debug("cannot restore scheduler policy of tid %s: %s", tid, exc)


def _restore_affinity(state: ProcessState, logger: logging.Logger, dry: bool) -> None:
    if state.affinity_applied is None:
        return
    desired = frozenset(state.affinity_applied)
    for tid, original in state.affinity_original.items():
        try:
            current = frozenset(os.sched_getaffinity(tid))
        except OSError:
            continue
        if current != desired or dry:
            continue
        try:
            os.sched_setaffinity(tid, original)
        except OSError as exc:
            logger.debug("cannot restore affinity of tid %s: %s", tid, exc)


def restore_process(
    pid: int,
    state: ProcessState,
    logger: logging.Logger,
    *,
    dry_run: bool = False,
) -> None:
    """Undo the actions recorded in *state* (best effort)."""
    if state.nice_applied is not None and state.nice_original is not None:
        try:
            current = os.getpriority(os.PRIO_PROCESS, pid)
            if current == state.nice_applied and not dry_run:
                os.setpriority(os.PRIO_PROCESS, pid, state.nice_original)
        except OSError as exc:
            logger.debug("cannot restore nice of pid %s: %s", pid, exc)
    _restore_ioprio(state, logger, dry_run)
    _restore_sched(state, logger, dry_run)
    _restore_affinity(state, logger, dry_run)
