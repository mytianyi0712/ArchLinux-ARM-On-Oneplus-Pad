"""The scheduling engine: matches processes, applies actions, restores state.

The engine is transport agnostic so ``--once`` and the daemon share exactly the
same logic.  It owns:

* the rule list (global rules + active profile rules),
* the pid -> assignment table with original scheduling values,
* the cgroup cpuset groups and the frequency manager.
"""

from __future__ import annotations

import logging
import os
import re
import time
from dataclasses import dataclass, field
from pathlib import Path

from .actions import ProcessState, apply_process, refresh_threads, restore_process
from .cgroup import CgroupManager
from .config import Config, Rule
from .cpulist import format_cpu_list, parse_cpu_list
from .freq import Constraint, FreqManager
from .matcher import select_rule
from .procfs import ProcInfo, list_pids, read_proc
from .util import utc_now_iso


@dataclass
class Assignment:
    pid: int
    starttime: int | None
    rule: Rule
    state: ProcessState
    cgroup_name: str | None = None
    cgroup: bool = False
    applied_at: str = field(default_factory=utc_now_iso)


def read_online_cpus() -> tuple[int, ...]:
    try:
        text = Path("/sys/devices/system/cpu/online").read_text(encoding="ascii").strip()
    except OSError:
        text = ""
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
    if not cpus:
        fallback = os.cpu_count() or 1
        cpus = set(range(fallback))
    return tuple(sorted(cpus))


class Engine:
    def __init__(
        self,
        config: Config,
        logger: logging.Logger,
        *,
        rules: list[Rule] | None = None,
        dry_run: bool = False,
        freq_root: str | None = None,
    ):
        self.config = config
        self.logger = logger
        self.dry_run = dry_run
        self.rules = list(rules if rules is not None else config.selected_rules())
        self.rule_positions = {rule.key: index for index, rule in enumerate(self.rules)}
        self.online_cpus = read_online_cpus()
        self.cluster_cpus = self._expand_clusters()
        self.assignments: dict[int, Assignment] = {}
        self.errors: list[str] = []
        self.scans = 0
        self.started_at = utc_now_iso()
        self.last_scan: float | None = None
        self._current_pids: dict[int, ProcInfo] = {}

        self.cgroup: CgroupManager | None = None
        self.cgroup_ok = False
        if config.use_cgroup and dry_run:
            self.cgroup = CgroupManager(config.cgroup_root, logger)
            self.cgroup.reason = "dry-run"
            logger.info("dry-run: cgroup cpuset management skipped")
        elif config.use_cgroup:
            manager = CgroupManager(config.cgroup_root, logger)
            if manager.setup():
                self.cgroup = manager
                self.cgroup_ok = True
            else:
                logger.warning(
                    "cgroup cpuset unavailable (%s); falling back to sched_setaffinity",
                    manager.reason,
                )
                self.cgroup = manager
        else:
            logger.info("cgroup support disabled by configuration; using sched_setaffinity")

        self.freq = FreqManager(freq_root, dry_run=dry_run) if freq_root else FreqManager(
            dry_run=dry_run
        )
        self.freq.logger = logger
        self.default_rule = self._build_default_rule() if not config.whitelist_only else None
        for rule in self.rules:
            if rule.cpus is not None:
                effective = self.effective_cpus(rule)
                if not effective:
                    self._warn_once(
                        f"rule {rule.key}: cpus {rule.cpus_spec!r} are all offline; affinity skipped"
                    )
        self.logger.info(
            "engine ready: %d rules, %d cpus online (%s), cgroup=%s, whitelist_only=%s",
            len(self.rules),
            len(self.online_cpus),
            format_cpu_list(self.online_cpus),
            "yes" if self.cgroup_ok else "no",
            config.whitelist_only,
        )

    # -- configuration helpers --------------------------------------------
    def _expand_clusters(self) -> dict[str, tuple[int, ...]]:
        online = set(self.online_cpus)
        result: dict[str, tuple[int, ...]] = {}
        for alias, spec in self.config.clusters.items():
            try:
                cpus = parse_cpu_list(spec, self.config.clusters)
            except ValueError as exc:
                self.logger.warning("cluster %s is invalid: %s", alias, exc)
                result[alias] = ()
                continue
            result[alias] = tuple(cpu for cpu in cpus if cpu in online)
        return result

    def effective_cpus(self, rule: Rule) -> tuple[int, ...]:
        if rule.cpus is None:
            return ()
        online = set(self.online_cpus)
        return tuple(cpu for cpu in rule.cpus if cpu in online)

    def _build_default_rule(self) -> Rule:
        defaults = self.config.defaults
        return Rule(
            key="default",
            source="default",
            line=0,
            index=0,
            order=-1,
            cpus=defaults.cpus,
            cpus_spec=defaults.cpus_spec,
            governor=defaults.governor,
            nice=defaults.nice,
            ioprio=defaults.ioprio,
            sched=defaults.sched,
            freq=dict(defaults.freq),
            priority=-1,
            enabled=True,
        )

    def _warn_once(self, message: str) -> None:
        if message not in self.errors:
            self.errors.append(message)
            if len(self.errors) > 32:
                del self.errors[:-32]
        self.logger.warning("%s", message)

    # -- reconciliation ----------------------------------------------------
    def reconcile(self) -> dict[str, int]:
        """Scan /proc once and converge the system to the configured policy."""
        start = time.monotonic()
        infos: dict[int, ProcInfo] = {}
        for pid in list_pids():
            if pid == os.getpid():
                continue
            info = read_proc(pid)
            if info is not None:
                infos[pid] = info
        self._current_pids = infos

        for pid, assignment in list(self.assignments.items()):
            info = infos.get(pid)
            if info is None:
                self._drop(pid, restore=False, reused=False)
                continue
            if (
                assignment.starttime is not None
                and info.starttime is not None
                and info.starttime != assignment.starttime
            ):
                self._drop(pid, restore=False, reused=True)

        matched = 0
        for pid, info in infos.items():
            rule = select_rule(self.rules, info)
            if rule is None and self.default_rule is not None:
                rule = self.default_rule
            current = self.assignments.get(pid)
            if rule is None:
                if current is not None:
                    self._drop(pid, restore=True, reused=False)
                continue
            matched += 1
            if current is not None and current.rule.key == rule.key:
                # Re-apply the per-thread parts to threads that appeared since
                # the process was taken over (they otherwise inherit defaults).
                refresh_threads(
                    pid, info, current.state, self.logger, dry_run=self.dry_run
                )
                continue
            if current is not None:
                self._drop(pid, restore=True, reused=False)
            self._apply(pid, info, rule)

        self._reconcile_freq()
        self._cleanup_groups()
        self.scans += 1
        self.last_scan = time.monotonic()
        self._last_duration_ms = int((self.last_scan - start) * 1000)
        return {
            "matched": matched,
            "managed": len(self.assignments),
            "duration_ms": self._last_duration_ms,
        }

    def _apply(self, pid: int, info: ProcInfo, rule: Rule) -> None:
        cpus = self.effective_cpus(rule)
        cgroup_name: str | None = None
        used_cgroup = False
        if rule.cpus is not None and cpus:
            if self.cgroup_ok and self.cgroup is not None:
                name = rule.cgroup_name
                if self.cgroup.ensure_group(name, cpus) and self.cgroup.assign(pid, name):
                    cgroup_name = name
                    used_cgroup = True
                else:
                    if self.cgroup is not None:
                        self.cgroup.release(pid)
            if not used_cgroup:
                self.logger.debug(
                    "pid %s rule %s: cgroup assignment failed, using sched_setaffinity",
                    pid, rule.key,
                )
        state = apply_process(
            pid,
            info,
            rule,
            self.logger,
            dry_run=self.dry_run,
            with_affinity=not used_cgroup and bool(cpus),
            affinity_cpus=cpus,
        )
        self.assignments[pid] = Assignment(
            pid=pid,
            starttime=info.starttime,
            rule=rule,
            state=state,
            cgroup_name=cgroup_name,
            cgroup=used_cgroup,
        )
        if self.dry_run:
            self.logger.info("[dry-run] would manage pid %s with rule %s", pid, rule.key)

    def _drop(self, pid: int, *, restore: bool, reused: bool) -> None:
        assignment = self.assignments.pop(pid, None)
        if assignment is None:
            return
        if reused or not Path(f"/proc/{pid}").exists():
            if self.cgroup is not None:
                self.cgroup.forget(pid)
            return
        if restore:
            if assignment.cgroup and self.cgroup is not None:
                self.cgroup.release(pid)
            restore_process(pid, assignment.state, self.logger, dry_run=self.dry_run)
        elif self.cgroup is not None:
            self.cgroup.forget(pid)

    def _reconcile_freq(self) -> None:
        if not self.freq.policies:
            return
        constraints = self._build_constraints()
        for change in self.freq.reconcile(constraints):
            self.logger.debug("frequency: %s", change)

    def _build_constraints(self) -> list[Constraint]:
        active: dict[str, Rule] = {}
        for assignment in self.assignments.values():
            active[assignment.rule.key] = assignment.rule
        ordered = sorted(
            active.values(), key=lambda rule: (rule.priority, -self.rule_positions.get(rule.key, 1 << 20))
        )
        constraints: list[Constraint] = []
        for rule in ordered:
            position = self.rule_positions.get(rule.key, 1 << 20)
            cpus = self.effective_cpus(rule)
            if rule.governor and cpus:
                constraints.append(
                    Constraint(
                        rule_key=rule.key,
                        order=position,
                        cpus=cpus,
                        governor=rule.governor,
                        priority=rule.priority,
                    )
                )
            for alias, spec in rule.freq.items():
                alias_cpus = self.cluster_cpus.get(alias, ())
                if not alias_cpus:
                    self._warn_once(f"rule {rule.key}: frequency alias {alias!r} has no online CPUs")
                    continue
                governor = rule.governor if not cpus else None
                constraints.append(
                    Constraint(
                        rule_key=rule.key,
                        order=position,
                        cpus=alias_cpus,
                        min=spec.min,
                        max=spec.max,
                        governor=governor,
                        alias=alias,
                        priority=rule.priority,
                    )
                )
        return constraints

    def _cleanup_groups(self) -> None:
        if self.cgroup is None or not self.cgroup_ok:
            return
        in_use = {assignment.cgroup_name for assignment in self.assignments.values()}
        for name in list(self.cgroup.created):
            if name not in in_use:
                self.cgroup.cleanup(name)

    # -- reporting ---------------------------------------------------------
    def shutdown(self) -> None:
        for pid in list(self.assignments):
            self._drop(pid, restore=True, reused=False)
        if not self.dry_run:
            try:
                self.freq.restore_all()
            except OSError as exc:  # pragma: no cover - defensive
                self.logger.warning("frequency restore failed: %s", exc)
        if self.cgroup is not None:
            self.cgroup.cleanup()
            self.cgroup.cleanup_root()
        self.assignments.clear()

    def policy_alias(self, cpus: tuple[int, ...]) -> str | None:
        for alias, alias_cpus in self.cluster_cpus.items():
            if tuple(sorted(alias_cpus)) == tuple(sorted(cpus)):
                return alias
        return None

    def status(self) -> dict:
        rules: list[dict] = []
        pids_by_rule: dict[str, list[int]] = {}
        for assignment in self.assignments.values():
            pids_by_rule.setdefault(assignment.rule.key, []).append(assignment.pid)
        all_rules = list(self.rules)
        if self.default_rule is not None and self.default_rule.key in pids_by_rule:
            all_rules.append(self.default_rule)
        for rule in all_rules:
            entry = {
                "key": rule.key,
                "id": rule.key,
                "priority": rule.priority,
                "source": rule.source,
                "match": rule.match_summary(),
                "actions": rule.action_summary(),
                "pids": sorted(pids_by_rule.get(rule.key, [])),
                "enabled": rule.enabled,
            }
            rules.append(entry)

        processes: list[dict] = []
        for assignment in sorted(self.assignments.values(), key=lambda item: item.pid):
            info = self._current_pids.get(assignment.pid)
            processes.append(
                {
                    "pid": assignment.pid,
                    "rule": assignment.rule.key,
                    "comm": info.comm if info else None,
                    "exe": info.exe if info else None,
                    "uid": info.uid if info else None,
                    "cgroup": assignment.cgroup_name,
                    "affinity": format_cpu_list(self.effective_cpus(assignment.rule))
                    if assignment.rule.cpus is not None
                    else None,
                    "starttime": assignment.starttime,
                    "applied_at": assignment.applied_at,
                }
            )

        policies = self.freq.snapshot()
        for policy in policies:
            try:
                cpus = parse_cpu_list(str(policy.get("cpus", "")), {})
            except ValueError:
                cpus = ()
            policy["alias"] = self.policy_alias(cpus) or f"policy{policy['policy']}"

        return {
            "whitelist_only": self.config.whitelist_only,
            "modes": {
                "cgroup": "active" if self.cgroup_ok else (
                    "dry-run"
                    if self.dry_run
                    else "disabled"
                    if not self.config.use_cgroup
                    else "fallback (sched_setaffinity)"
                ),
                "cgroup_root": self.config.cgroup_root,
                "cgroup_reason": None if self.cgroup_ok else (
                    self.cgroup.reason if self.cgroup is not None else "disabled by config"
                ),
                "frequency": "active" if self.freq.policies else "unavailable",
                "dry_run": self.dry_run,
            },
            "online_cpus": format_cpu_list(self.online_cpus),
            "clusters": {alias: format_cpu_list(cpus) for alias, cpus in self.cluster_cpus.items()},
            "rules": rules,
            "processes": processes,
            "policies": policies,
            "stats": {
                "scans": self.scans,
                "managed_processes": len(self.assignments),
                "active_rules": len(pids_by_rule),
                "last_scan_ms": getattr(self, "_last_duration_ms", None),
            },
            "errors": (self.errors + self.freq.errors)[-10:],
        }
