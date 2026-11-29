"""CPU list parsing and formatting.

Accepted syntax (comma separated, whitespace ignored):

    0            single CPU
    2-5          range, inclusive
    little       cluster alias defined in the configuration
    all          built-in alias covering every CPU known to the config

Aliases are expanded recursively (an alias may point at a range or at another
alias), with cycle detection.  The result is always a sorted tuple of unique,
non-negative CPU numbers.
"""

from __future__ import annotations

import re

BUILTIN_CLUSTERS: dict[str, str] = {
    "little": "0-3",
    "medium": "4-6",
    "big": "7",
    "all": "0-7",
}

_ALIAS_RE = re.compile(r"^[A-Za-z][A-Za-z0-9_.-]*$")
_RANGE_RE = re.compile(r"^(\d+)-(\d+)$")


class CpuListError(ValueError):
    """Raised for a malformed or out-of-range CPU list expression."""


def default_clusters() -> dict[str, str]:
    """Return a copy of the built-in MT6897 cluster map."""
    return dict(BUILTIN_CLUSTERS)


def parse_cpu_list(
    spec: str,
    clusters: dict[str, str] | None = None,
    max_cpu: int | None = None,
) -> tuple[int, ...]:
    """Expand *spec* into a sorted tuple of CPU numbers.

    ``clusters`` maps aliases to CPU list expressions.  ``max_cpu`` is an
    optional inclusive upper bound used to reject obviously invalid input
    (the daemon additionally intersects with the online CPU set).
    """
    if not isinstance(spec, str):
        raise CpuListError(f"CPU list must be a string, got {type(spec).__name__}")
    aliases = clusters if clusters is not None else BUILTIN_CLUSTERS
    cpus = _parse(spec, aliases, max_cpu, stack=(), depth=0)
    if not cpus:
        raise CpuListError(f"empty CPU list: {spec!r}")
    return tuple(sorted(cpus))


def _parse(
    spec: str,
    aliases: dict[str, str],
    max_cpu: int | None,
    stack: tuple[str, ...],
    depth: int,
) -> set[int]:
    if depth > 16:
        raise CpuListError(f"CPU alias nesting too deep at {spec!r}")
    result: set[int] = set()
    for raw_token in spec.split(","):
        token = raw_token.strip()
        if not token:
            continue
        alias = token.lower()
        if _ALIAS_RE.match(alias) and not alias.isdigit():
            if alias not in aliases:
                known = ", ".join(sorted(aliases))
                raise CpuListError(f"unknown CPU alias {token!r} (known: {known})")
            if alias in stack:
                chain = " -> ".join(stack + (alias,))
                raise CpuListError(f"CPU alias cycle: {chain}")
            result |= _parse(aliases[alias], aliases, max_cpu, stack + (alias,), depth + 1)
            continue
        if token.isdigit():
            value = int(token)
            _check_bound(value, max_cpu, token)
            result.add(value)
            continue
        match = _RANGE_RE.match(token)
        if match:
            lo, hi = int(match.group(1)), int(match.group(2))
            if lo > hi:
                raise CpuListError(f"reversed CPU range {token!r}")
            _check_bound(lo, max_cpu, token)
            _check_bound(hi, max_cpu, token)
            result.update(range(lo, hi + 1))
            continue
        raise CpuListError(f"invalid CPU token {token!r}")
    return result


def _check_bound(value: int, max_cpu: int | None, token: str) -> None:
    if max_cpu is not None and value > max_cpu:
        raise CpuListError(f"CPU {value} in {token!r} is above the maximum ({max_cpu})")


def format_cpu_list(cpus: object) -> str:
    """Compress an iterable of CPU numbers into ``0-3,5`` form."""
    numbers = sorted({int(c) for c in cpus})  # type: ignore[union-attr]
    if not numbers:
        return ""
    parts: list[str] = []
    start = prev = numbers[0]
    for cpu in numbers[1:]:
        if cpu == prev + 1:
            prev = cpu
            continue
        parts.append(str(start) if start == prev else f"{start}-{prev}")
        start = prev = cpu
    parts.append(str(start) if start == prev else f"{start}-{prev}")
    return ",".join(parts)


def expand_clusters(clusters: dict[str, str], max_cpu: int | None = None) -> dict[str, tuple[int, ...]]:
    """Expand every alias in *clusters* to a concrete CPU tuple."""
    expanded: dict[str, tuple[int, ...]] = {}
    for name, spec in clusters.items():
        expanded[name] = parse_cpu_list(spec, clusters, max_cpu=max_cpu)
    return expanded
