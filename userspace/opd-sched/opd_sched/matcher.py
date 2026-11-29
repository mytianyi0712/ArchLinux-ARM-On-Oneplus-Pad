"""Rule matching against procfs metadata."""

from __future__ import annotations

from .config import Rule
from .procfs import ProcInfo


def rule_matches(rule: Rule, info: ProcInfo) -> bool:
    """Return True when *info* satisfies every matcher of *rule*.

    A matcher whose data is unavailable (permission denied, zombie process,
    kernel thread without ``exe``) never matches; the daemon must not touch a
    process it cannot identify.
    """
    if not rule.enabled:
        return False
    if rule.name_re is not None and not rule.name_re.search(info.comm or ""):
        return False
    if rule.exe_re is not None:
        if not info.exe or not rule.exe_re.search(info.exe):
            return False
    if rule.cmdline_re is not None:
        if not info.cmdline or not rule.cmdline_re.search(info.cmdline):
            return False
    if rule.uids is not None:
        if info.uid is None or info.uid not in rule.uids:
            return False
    return True


def select_rule(rules: list[Rule], info: ProcInfo) -> Rule | None:
    """Pick the winning rule: highest priority, then earliest in the list.

    The list order is the order the daemon configured: global rules first,
    then the rules of each active profile in activation order.
    """
    best: Rule | None = None
    best_key: tuple[int, int] | None = None
    for position, rule in enumerate(rules):
        if not rule_matches(rule, info):
            continue
        key = (rule.priority, -position)
        if best_key is None or key > best_key:
            best = rule
            best_key = key
    return best


def explain_match(rule: Rule, info: ProcInfo) -> dict[str, object]:
    """Return a small diagnostic dict used by the test-suite and --once."""
    return {
        "rule": rule.key,
        "pid": info.pid,
        "comm": info.comm,
        "exe": info.exe,
        "uid": info.uid,
        "matched": rule_matches(rule, info),
    }
