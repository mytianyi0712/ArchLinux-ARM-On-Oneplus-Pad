"""TOML configuration parsing and validation for opd-sched.

The parser is intentionally strict: unknown keys, malformed regular
expressions, bad cluster aliases and out-of-range action values are rejected
with a file/line reference so a broken configuration never starts the daemon.
"""

from __future__ import annotations

import os
import re
import tomllib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Pattern

from .cpulist import CpuListError, default_clusters, format_cpu_list, parse_cpu_list
from .util import parse_log_level, slugify

DEFAULT_CONFIG_PATH = "/etc/opd/sched.toml"
DEFAULT_CGROUP_ROOT = "/sys/fs/cgroup/opd-sched"
DEFAULT_STATE_DIR = "/run/opd-sched"
DEFAULT_POLL_INTERVAL = 1.0
DEFAULT_RECONCILE_INTERVAL = 5.0

_ALLOWED_TOP = {"version", "global", "clusters", "rules", "profiles"}
_ALLOWED_GLOBAL = {
    "whitelist_only",
    "poll_interval",
    "reconcile_interval",
    "use_cgroup",
    "cgroup_root",
    "state_dir",
    "log_level",
    "active_profiles",
    "defaults",
}
_ALLOWED_DEFAULTS = {"cpus", "governor", "nice", "ioprio", "sched", "freq", "priority"}
_ALLOWED_RULE = {
    "id",
    "name",
    "exe",
    "cmdline",
    "uid",
    "priority",
    "cpus",
    "governor",
    "nice",
    "ioprio",
    "sched",
    "freq",
    "enabled",
}
_ALLOWED_FREQ_KEYS = {"min", "max"}
_SCHED_VALUES = {"batch", "idle", "other"}
_IOPRIO_CLASSES = {"none": 0, "rt": 1, "be": 2, "idle": 3}


class ConfigError(Exception):
    """Configuration error carrying an optional source line."""

    def __init__(self, message: str, path: str | None = None, line: int | None = None):
        self.message = message
        self.path = path
        self.line = line
        if path and line:
            super().__init__(f"{path}:{line}: {message}")
        elif path:
            super().__init__(f"{path}: {message}")
        else:
            super().__init__(message)


@dataclass(frozen=True)
class FreqSpec:
    """Frequency bounds (kHz) requested for one cluster alias."""

    min: int | None = None
    max: int | None = None

    def as_dict(self) -> dict[str, int | None]:
        return {"min": self.min, "max": self.max}


@dataclass(frozen=True)
class Ioprio:
    cls: int
    data: int

    def value(self) -> int:
        return (self.cls << 13) | self.data

    def __str__(self) -> str:
        names = {value: key for key, value in _IOPRIO_CLASSES.items()}
        name = names.get(self.cls, f"class{self.cls}")
        return name if self.cls in (0, 3) else f"{name}:{self.data}"


@dataclass
class Defaults:
    cpus_spec: str | None = None
    cpus: tuple[int, ...] | None = None
    governor: str | None = None
    nice: int | None = None
    ioprio: Ioprio | None = None
    sched: str | None = None
    freq: dict[str, FreqSpec] = field(default_factory=dict)
    priority: int = 0


@dataclass
class Rule:
    key: str
    source: str
    line: int
    index: int
    order: int
    name: str | None = None
    exe: str | None = None
    cmdline: str | None = None
    uids: frozenset[int] | None = None
    priority: int = 0
    cpus_spec: str | None = None
    cpus: tuple[int, ...] | None = None
    governor: str | None = None
    nice: int | None = None
    ioprio: Ioprio | None = None
    sched: str | None = None
    freq: dict[str, FreqSpec] = field(default_factory=dict)
    enabled: bool = True
    name_re: Pattern[str] | None = field(default=None, repr=False)
    exe_re: Pattern[str] | None = field(default=None, repr=False)
    cmdline_re: Pattern[str] | None = field(default=None, repr=False)

    @property
    def has_matchers(self) -> bool:
        return any((self.name, self.exe, self.cmdline, self.uids))

    @property
    def needs_matchers(self) -> bool:
        return self.enabled and self.source != "default"

    @property
    def cgroup_name(self) -> str:
        return slugify(self.key.replace(":", "-"))

    def match_summary(self) -> dict[str, Any]:
        summary: dict[str, Any] = {}
        if self.name:
            summary["name"] = self.name
        if self.exe:
            summary["exe"] = self.exe
        if self.cmdline:
            summary["cmdline"] = self.cmdline
        if self.uids:
            summary["uid"] = sorted(self.uids)
        return summary

    def action_summary(self) -> dict[str, Any]:
        summary: dict[str, Any] = {}
        if self.cpus is not None:
            summary["cpus"] = format_cpu_list(self.cpus)
        if self.governor:
            summary["governor"] = self.governor
        if self.nice is not None:
            summary["nice"] = self.nice
        if self.ioprio is not None:
            summary["ioprio"] = str(self.ioprio)
        if self.sched:
            summary["sched"] = self.sched
        if self.freq:
            summary["freq"] = {alias: spec.as_dict() for alias, spec in self.freq.items()}
        return summary


@dataclass
class Config:
    path: str
    whitelist_only: bool = True
    poll_interval: float = DEFAULT_POLL_INTERVAL
    reconcile_interval: float = DEFAULT_RECONCILE_INTERVAL
    use_cgroup: bool = True
    cgroup_root: str = DEFAULT_CGROUP_ROOT
    state_dir: str = DEFAULT_STATE_DIR
    log_level: str = "info"
    clusters: dict[str, str] = field(default_factory=default_clusters)
    defaults: Defaults = field(default_factory=Defaults)
    rules: list[Rule] = field(default_factory=list)
    profiles: dict[str, list[Rule]] = field(default_factory=dict)
    active_profiles: list[str] = field(default_factory=list)
    version: int = 1

    def selected_rules(self, extra_profiles: tuple[str, ...] | list[str] = ()) -> list[Rule]:
        """Return global rules followed by the rules of active profiles."""
        selected = list(self.rules)
        seen: set[str] = set()
        for name in list(self.active_profiles) + list(extra_profiles):
            if name not in self.profiles:
                raise ConfigError(f"unknown profile {name!r}", self.path)
            if name in seen:
                continue
            seen.add(name)
            selected.extend(self.profiles[name])
        return selected

    def profile_names(self) -> list[str]:
        return sorted(self.profiles)


class _Context:
    """Raw config text with helpers to locate offending lines."""

    def __init__(self, path: str, text: str):
        self.path = path
        self.text = text
        self.lines = text.splitlines()

    def error(self, message: str, line: int | None = None) -> ConfigError:
        return ConfigError(message, self.path, line)

    def find(self, pattern: str, start: int = 1, end: int | None = None) -> int | None:
        regex = re.compile(pattern)
        last = len(self.lines) if end is None else min(end, len(self.lines))
        for number in range(max(1, start), last + 1):
            if regex.search(self.lines[number - 1]):
                return number
        return None

    def key_line(self, key: str, start: int = 1, end: int | None = None) -> int | None:
        pattern = rf"^\s*(?:\[\[?[^\]]*\.)?{re.escape(key)}\s*=" \
                  rf"|^\s*\[\[?[^\]]*\.?{re.escape(key)}\s*\]\]?\s*(?:#.*)?$"
        return self.find(pattern, start, end)

    def table_headers(self, table: str) -> list[int]:
        regex = re.compile(rf"^\s*\[\[\s*{re.escape(table)}\s*\]\]\s*(?:#.*)?$")
        return [number for number, text in enumerate(self.lines, 1) if regex.match(text)]

    def block_bounds(self, headers: list[int], index: int) -> tuple[int, int]:
        start = headers[index]
        end = headers[index + 1] - 1 if index + 1 < len(headers) else len(self.lines)
        return start, end


def _expect_table(value: Any, ctx: _Context, name: str, line: int | None = None) -> dict:
    if not isinstance(value, dict):
        raise ctx.error(f"{name} must be a table, got {type(value).__name__}", line)
    return value


def _expect_bool(value: Any, ctx: _Context, name: str, line: int | None) -> bool:
    if not isinstance(value, bool):
        raise ctx.error(f"{name} must be a boolean, got {type(value).__name__}", line)
    return value


def _expect_number(value: Any, ctx: _Context, name: str, line: int | None) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ctx.error(f"{name} must be a number, got {type(value).__name__}", line)
    return float(value)


def _expect_int(value: Any, ctx: _Context, name: str, line: int | None) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise ctx.error(f"{name} must be an integer, got {type(value).__name__}", line)
    return value


def _expect_str(value: Any, ctx: _Context, name: str, line: int | None) -> str:
    if not isinstance(value, str) or not value.strip():
        raise ctx.error(f"{name} must be a non-empty string", line)
    return value.strip()


def parse_ioprio(value: Any, ctx: _Context | None = None, line: int | None = None,
                 path: str | None = None) -> Ioprio:
    """Parse ``be:4`` / ``rt:1`` / ``idle`` / raw integer ioprio values."""
    if isinstance(value, bool):
        raise ConfigError("ioprio must be a string or integer", path, line)
    if isinstance(value, int):
        if value < 0:
            raise ConfigError("ioprio must be non-negative", path, line)
        cls = (value >> 13) & 0x7
        data = value & 0x1FFF
        if cls not in _IOPRIO_CLASSES.values():
            raise ConfigError(f"invalid ioprio class {cls}", path, line)
        return Ioprio(cls, data)
    if not isinstance(value, str):
        raise ConfigError("ioprio must be a string or integer", path, line)
    text = value.strip().lower()
    if text in ("none", "idle"):
        return Ioprio(_IOPRIO_CLASSES[text], 0)
    match = re.fullmatch(r"(rt|be):(\d+)", text)
    if not match:
        raise ConfigError(
            "ioprio must look like 'be:4', 'rt:1', 'idle', 'none' or an integer",
            path,
            line,
        )
    cls = _IOPRIO_CLASSES[match.group(1)]
    data = int(match.group(2))
    if data > 7:
        raise ConfigError("ioprio priority data must be 0-7", path, line)
    return Ioprio(cls, data)


def _parse_regex(value: Any, ctx: _Context, name: str, line: int | None) -> Pattern[str]:
    text = _expect_str(value, ctx, name, line)
    try:
        return re.compile(text)
    except re.error as exc:
        raise ctx.error(f"invalid {name} regex {text!r}: {exc}", line) from None


def _parse_uids(value: Any, ctx: _Context, line: int | None) -> frozenset[int]:
    if isinstance(value, bool):
        raise ctx.error("uid must be an integer or a list of integers", line)
    if isinstance(value, int):
        return frozenset({value})
    if isinstance(value, list) and value:
        uids: set[int] = set()
        for item in value:
            uids.add(_expect_int(item, ctx, "uid", line))
        return frozenset(uids)
    raise ctx.error("uid must be an integer or a non-empty list of integers", line)


def _parse_freq(value: Any, ctx: _Context, clusters: dict[str, str],
                line: int | None, start: int, end: int) -> dict[str, FreqSpec]:
    table = _expect_table(value, ctx, "freq", line)
    table_line = ctx.key_line("freq", start, end) or line
    result: dict[str, FreqSpec] = {}
    for alias, spec_raw in table.items():
        alias_line = ctx.find(rf"^\s*{re.escape(alias)}\s*=", start, end) or table_line
        if alias not in clusters:
            raise ctx.error(
                f"unknown cluster alias {alias!r} in freq (known: {', '.join(sorted(clusters))})",
                alias_line,
            )
        spec = _expect_table(spec_raw, ctx, f"freq.{alias}", alias_line)
        unknown = set(spec) - _ALLOWED_FREQ_KEYS
        if unknown:
            bad = sorted(unknown)[0]
            raise ctx.error(
                f"unknown key {bad!r} in freq.{alias} (allowed: min, max)",
                ctx.key_line(bad, start, end) or alias_line,
            )
        freq_min = freq_max = None
        if "min" in spec:
            freq_min = _expect_int(spec["min"], ctx, f"freq.{alias}.min", alias_line)
        if "max" in spec:
            freq_max = _expect_int(spec["max"], ctx, f"freq.{alias}.max", alias_line)
        if freq_min is None and freq_max is None:
            raise ctx.error(f"freq.{alias} needs at least one of min/max", alias_line)
        if freq_min is not None and freq_min <= 0:
            raise ctx.error(f"freq.{alias}.min must be positive", alias_line)
        if freq_max is not None and freq_max <= 0:
            raise ctx.error(f"freq.{alias}.max must be positive", alias_line)
        if freq_min is not None and freq_max is not None and freq_min > freq_max:
            raise ctx.error(
                f"freq.{alias}: min ({freq_min}) is greater than max ({freq_max})", alias_line
            )
        result[alias] = FreqSpec(freq_min, freq_max)
    if not result:
        raise ctx.error("freq table must not be empty", line)
    return result


def _parse_cpus(value: Any, ctx: _Context, clusters: dict[str, str],
                line: int | None) -> tuple[str, tuple[int, ...]]:
    text = _expect_str(value, ctx, "cpus", line)
    try:
        return text, parse_cpu_list(text, clusters)
    except CpuListError as exc:
        raise ctx.error(f"invalid cpus expression {text!r}: {exc}", line) from None


def _parse_defaults(raw: dict, ctx: _Context, clusters: dict[str, str],
                    start: int, end: int) -> Defaults:
    unknown = set(raw) - _ALLOWED_DEFAULTS
    if unknown:
        bad = sorted(unknown)[0]
        raise ctx.error(
            f"unknown key {bad!r} in [global.defaults] (allowed: "
            f"{', '.join(sorted(_ALLOWED_DEFAULTS))})",
            ctx.key_line(bad, start, end) or start,
        )
    defaults = Defaults()
    if "cpus" in raw:
        defaults.cpus_spec, defaults.cpus = _parse_cpus(raw["cpus"], ctx, clusters, start)
    if "governor" in raw:
        defaults.governor = _expect_str(raw["governor"], ctx, "governor", start)
    if "nice" in raw:
        nice = _expect_int(raw["nice"], ctx, "nice", start)
        if not -20 <= nice <= 19:
            raise ctx.error("nice must be between -20 and 19", start)
        defaults.nice = nice
    if "ioprio" in raw:
        defaults.ioprio = parse_ioprio(raw["ioprio"], path=ctx.path, line=start)
    if "sched" in raw:
        sched = _expect_str(raw["sched"], ctx, "sched", start).lower()
        if sched not in _SCHED_VALUES:
            raise ctx.error(f"sched must be one of {', '.join(sorted(_SCHED_VALUES))}", start)
        defaults.sched = sched
    if "priority" in raw:
        defaults.priority = _expect_int(raw["priority"], ctx, "priority", start)
    if "freq" in raw:
        defaults.freq = _parse_freq(raw["freq"], ctx, clusters, start, start, end)
    return defaults


def _parse_rule(
    raw: dict,
    ctx: _Context,
    *,
    defaults: Defaults,
    clusters: dict[str, str],
    source: str,
    order: int,
    line: int,
    prefix: str,
    start: int,
    end: int,
) -> Rule:
    unknown = set(raw) - _ALLOWED_RULE
    if unknown:
        bad = sorted(unknown)[0]
        raise ctx.error(
            f"unknown key {bad!r} in {source} (allowed: {', '.join(sorted(_ALLOWED_RULE))})",
            ctx.key_line(bad, start, end) or line,
        )

    explicit_id = raw.get("id")
    if explicit_id is not None:
        explicit_id = _expect_str(explicit_id, ctx, "id", line)
        if not re.fullmatch(r"[A-Za-z0-9_.-]+", explicit_id):
            raise ctx.error(
                "id may only contain letters, digits, '.', '_' and '-'", line
            )
        base_id = explicit_id
    else:
        hint = ""
        for key in ("name", "exe", "cmdline", "uid"):
            if key in raw:
                hint = slugify(str(raw[key]), 20)
                break
        base_id = hint or f"rule{order}"
    key = f"{prefix}:{base_id}" if prefix else base_id

    def field_line(key: str) -> int:
        return ctx.key_line(key, start, end) or line

    rule = Rule(
        key=key,
        source=source,
        line=line,
        index=order,
        order=order,
        priority=defaults.priority,
    )
    rule.enabled = (
        _expect_bool(raw["enabled"], ctx, "enabled", field_line("enabled"))
        if "enabled" in raw
        else True
    )

    if "name" in raw:
        rule.name_re = _parse_regex(raw["name"], ctx, "name", field_line("name"))
        rule.name = str(raw["name"])
    if "exe" in raw:
        rule.exe_re = _parse_regex(raw["exe"], ctx, "exe", field_line("exe"))
        rule.exe = str(raw["exe"])
    if "cmdline" in raw:
        rule.cmdline_re = _parse_regex(
            raw["cmdline"], ctx, "cmdline", field_line("cmdline")
        )
        rule.cmdline = str(raw["cmdline"])
    if "uid" in raw:
        rule.uids = _parse_uids(raw["uid"], ctx, field_line("uid"))
    if "priority" in raw:
        rule.priority = _expect_int(raw["priority"], ctx, "priority", field_line("priority"))
    if "cpus" in raw:
        rule.cpus_spec, rule.cpus = _parse_cpus(
            raw["cpus"], ctx, clusters, field_line("cpus")
        )
    else:
        rule.cpus_spec, rule.cpus = defaults.cpus_spec, defaults.cpus
    rule.governor = (
        _expect_str(raw["governor"], ctx, "governor", field_line("governor"))
        if "governor" in raw
        else defaults.governor
    )
    if "nice" in raw:
        nice = _expect_int(raw["nice"], ctx, "nice", field_line("nice"))
        if not -20 <= nice <= 19:
            raise ctx.error("nice must be between -20 and 19", field_line("nice"))
        rule.nice = nice
    else:
        rule.nice = defaults.nice
    if "ioprio" in raw:
        rule.ioprio = parse_ioprio(raw["ioprio"], path=ctx.path, line=field_line("ioprio"))
    else:
        rule.ioprio = defaults.ioprio
    if "sched" in raw:
        sched = _expect_str(raw["sched"], ctx, "sched", field_line("sched")).lower()
        if sched not in _SCHED_VALUES:
            raise ctx.error(
                f"sched must be one of {', '.join(sorted(_SCHED_VALUES))}",
                field_line("sched"),
            )
        rule.sched = sched
    else:
        rule.sched = defaults.sched
    if "freq" in raw:
        rule.freq = dict(defaults.freq)
        rule.freq.update(
            _parse_freq(raw["freq"], ctx, clusters, field_line("freq"), start, end)
        )
    else:
        rule.freq = dict(defaults.freq)

    if rule.enabled and not rule.has_matchers:
        raise ctx.error(
            f"{source} needs at least one of name/exe/cmdline/uid", line
        )
    if rule.governor and not rule.cpus and not rule.freq:
        raise ctx.error(
            f"{source}: governor requires cpus or freq so its target cluster is known", line
        )
    return rule


def _config_error_line(exc: tomllib.TOMLDecodeError) -> int | None:
    match = re.search(r"\(at line (\d+), column \d+\)", str(exc))
    if not match:
        match = re.search(r"line (\d+)", str(exc))
    return int(match.group(1)) if match else None


def parse_config(text: str, path: str = "<string>") -> Config:
    ctx = _Context(path, text)
    try:
        data = tomllib.loads(text)
    except tomllib.TOMLDecodeError as exc:
        raise ConfigError(f"invalid TOML: {exc}", path, _config_error_line(exc)) from None

    unknown = set(data) - _ALLOWED_TOP
    if unknown:
        bad = sorted(unknown)[0]
        raise ctx.error(
            f"unknown top-level key {bad!r} (allowed: {', '.join(sorted(_ALLOWED_TOP))})",
            ctx.key_line(bad) or 1,
        )

    config = Config(path=path)
    config.version = _expect_int(data.get("version", 1), ctx, "version", 1)

    global_raw = data.get("global", {})
    global_line = ctx.key_line("global") or 1
    global_raw = _expect_table(global_raw, ctx, "global", global_line)
    unknown = set(global_raw) - _ALLOWED_GLOBAL
    if unknown:
        bad = sorted(unknown)[0]
        raise ctx.error(
            f"unknown key {bad!r} in [global] (allowed: {', '.join(sorted(_ALLOWED_GLOBAL))})",
            ctx.key_line(bad, global_line) or global_line,
        )

    if "whitelist_only" in global_raw:
        config.whitelist_only = _expect_bool(
            global_raw["whitelist_only"], ctx, "whitelist_only", global_line
        )
    if "use_cgroup" in global_raw:
        config.use_cgroup = _expect_bool(
            global_raw["use_cgroup"], ctx, "use_cgroup", global_line
        )
    if "poll_interval" in global_raw:
        value = _expect_number(global_raw["poll_interval"], ctx, "poll_interval", global_line)
        if value < 0.1:
            raise ctx.error("poll_interval must be at least 0.1 seconds", global_line)
        config.poll_interval = value
    if "reconcile_interval" in global_raw:
        value = _expect_number(
            global_raw["reconcile_interval"], ctx, "reconcile_interval", global_line
        )
        if value < 0.1:
            raise ctx.error("reconcile_interval must be at least 0.1 seconds", global_line)
        config.reconcile_interval = value
    if "log_level" in global_raw:
        try:
            config.log_level = parse_log_level(
                _expect_str(global_raw["log_level"], ctx, "log_level", global_line)
            )
        except ValueError as exc:
            raise ctx.error(str(exc), global_line) from None
    for key in ("cgroup_root", "state_dir"):
        if key in global_raw:
            value = _expect_str(global_raw[key], ctx, key, global_line)
            if not os.path.isabs(value):
                raise ctx.error(f"{key} must be an absolute path", global_line)
            setattr(config, key, value)

    if "active_profiles" in global_raw:
        raw_profiles = global_raw["active_profiles"]
        if not isinstance(raw_profiles, list) or not all(
            isinstance(item, str) and item for item in raw_profiles
        ):
            raise ctx.error(
                "active_profiles must be a list of profile names",
                ctx.key_line("active_profiles", global_line) or global_line,
            )
        config.active_profiles = list(raw_profiles)

    clusters_line = ctx.key_line("clusters") or 1
    config.clusters = default_clusters()
    clusters_raw = data.get("clusters", {})
    if clusters_raw:
        clusters_raw = _expect_table(clusters_raw, ctx, "clusters", clusters_line)
        for alias, spec in clusters_raw.items():
            if not re.fullmatch(r"[A-Za-z][A-Za-z0-9_.-]*", alias):
                raise ctx.error(
                    f"invalid cluster alias {alias!r}",
                    ctx.key_line(alias, clusters_line) or clusters_line,
                )
            text_spec = _expect_str(spec, ctx, f"clusters.{alias}", clusters_line)
            try:
                parse_cpu_list(text_spec, config.clusters)
            except CpuListError as exc:
                raise ctx.error(f"invalid clusters.{alias}: {exc}", clusters_line) from None
            config.clusters[alias] = text_spec

    defaults_line = ctx.key_line("defaults", global_line) or global_line
    if "defaults" in global_raw:
        defaults_raw = _expect_table(global_raw["defaults"], ctx, "defaults", defaults_line)
        config.defaults = _parse_defaults(
            defaults_raw, ctx, config.clusters, defaults_line, len(ctx.lines)
        )

    # Global rules.
    rules_raw = data.get("rules", [])
    if not isinstance(rules_raw, list):
        raise ctx.error("[rules] must be an array of tables ([[rules]])", 1)
    headers = ctx.table_headers("rules")
    seen_ids: set[str] = set()
    for index, item in enumerate(rules_raw):
        line = headers[index] if index < len(headers) else 1
        start, end = ctx.block_bounds(headers, index) if headers else (1, len(ctx.lines))
        item = _expect_table(item, ctx, f"rules[{index}]", line)
        rule = _parse_rule(
            item,
            ctx,
            defaults=config.defaults,
            clusters=config.clusters,
            source=f"rules[{index}]",
            order=index,
            line=line,
            prefix="",
            start=start,
            end=end,
        )
        if rule.key in seen_ids:
            raise ctx.error(f"duplicate rule id {rule.key!r}", line)
        seen_ids.add(rule.key)
        config.rules.append(rule)

    # Profiles.
    profiles_raw = data.get("profiles", {})
    if profiles_raw:
        profiles_raw = _expect_table(profiles_raw, ctx, "profiles", 1)
        for profile_name, profile_raw in profiles_raw.items():
            if not re.fullmatch(r"[A-Za-z0-9_.-]+", profile_name):
                raise ctx.error(
                    f"invalid profile name {profile_name!r}",
                    ctx.key_line(profile_name) or 1,
                )
            profile_raw = _expect_table(profile_raw, ctx, f"profiles.{profile_name}", 1)
            unknown = set(profile_raw) - {"rules"}
            if unknown:
                bad = sorted(unknown)[0]
                raise ctx.error(
                    f"unknown key {bad!r} in profiles.{profile_name} (allowed: rules)",
                    ctx.key_line(bad) or 1,
                )
            profile_rules = profile_raw.get("rules", [])
            if not isinstance(profile_rules, list):
                raise ctx.error(
                    f"[[profiles.{profile_name}.rules]] must be an array of tables", 1
                )
            headers = ctx.table_headers(f"profiles.{profile_name}.rules")
            rules: list[Rule] = []
            seen: set[str] = set()
            for index, item in enumerate(profile_rules):
                line = headers[index] if index < len(headers) else 1
                start, end = ctx.block_bounds(headers, index) if headers else (1, len(ctx.lines))
                item = _expect_table(
                    item, ctx, f"profiles.{profile_name}.rules[{index}]", line
                )
                rule = _parse_rule(
                    item,
                    ctx,
                    defaults=config.defaults,
                    clusters=config.clusters,
                    source=f"profiles.{profile_name}.rules[{index}]",
                    order=index,
                    line=line,
                    prefix=profile_name,
                    start=start,
                    end=end,
                )
                if rule.key in seen:
                    raise ctx.error(f"duplicate rule id {rule.key!r}", line)
                seen.add(rule.key)
                rules.append(rule)
            config.profiles[profile_name] = rules

    for profile_name in config.active_profiles:
        if profile_name not in config.profiles:
            raise ctx.error(
                f"active profile {profile_name!r} is not defined",
                ctx.key_line("active_profiles", global_line) or global_line,
            )

    return config


def load_config(path: str | os.PathLike[str] = DEFAULT_CONFIG_PATH) -> Config:
    text_path = str(Path(path))
    try:
        text = Path(text_path).read_text(encoding="utf-8")
    except OSError as exc:
        raise ConfigError(f"cannot read configuration: {exc}", text_path) from None
    return parse_config(text, text_path)
