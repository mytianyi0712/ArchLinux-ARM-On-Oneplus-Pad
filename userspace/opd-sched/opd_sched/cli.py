"""Command line interface for opd-sched."""

from __future__ import annotations

import argparse
import json
import os
import sys

from . import __version__
from .config import (
    DEFAULT_CONFIG_PATH,
    DEFAULT_STATE_DIR,
    ConfigError,
    load_config,
)
from .daemon import (
    SchedulerDaemon,
    process_alive,
    read_state_file,
    state_path,
)
from .engine import Engine
from .util import get_logger


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="opd-sched",
        description=(
            "CPU affinity, cpufreq and scheduling policy daemon for OPD2407. "
            "Rules are whitelisted by process name/exe/cmdline/uid; unmatched "
            "processes are never modified while whitelist_only is enabled."
        ),
    )
    parser.add_argument(
        "--config",
        default=os.environ.get("OPD_SCHED_CONFIG", DEFAULT_CONFIG_PATH),
        help=f"TOML configuration path (default: {DEFAULT_CONFIG_PATH})",
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="validate the configuration and exit")
    mode.add_argument("--status", action="store_true", help="print the daemon state as JSON")
    mode.add_argument("--once", action="store_true", help="scan/apply once in the foreground, print JSON")
    parser.add_argument(
        "--profile",
        action="append",
        default=[],
        metavar="NAME",
        help="activate a profile in addition to active_profiles (repeatable)",
    )
    parser.add_argument("--json", action="store_true", help="machine readable output (--status/--once)")
    parser.add_argument("--dry-run", action="store_true", help="log actions without changing anything")
    parser.add_argument("-v", "--verbose", action="count", default=0, help="increase log verbosity")
    parser.add_argument("--log-level", choices=["debug", "info", "warning", "error"], default=None)
    parser.add_argument("--state-file", default=None, help="override the state file path")
    parser.add_argument("--pid-file", default=None, help="override the pid file path")
    parser.add_argument("--version", action="version", version=f"opd-sched {__version__}")
    return parser


def _resolve_level(args: argparse.Namespace, fallback: str = "info") -> str:
    if args.log_level:
        return args.log_level
    if args.verbose >= 2:
        return "debug"
    if args.verbose == 1:
        return "info"
    return fallback


def cmd_check(args: argparse.Namespace) -> int:
    try:
        config = load_config(args.config)
        rules = config.selected_rules(args.profile)
    except ConfigError as exc:
        print(f"opd-sched: {exc}", file=sys.stderr)
        return 2
    print(f"configuration OK: {config.path}")
    print(
        f"  whitelist_only: {str(config.whitelist_only).lower()}"
        + (" (unmatched processes are never touched)" if config.whitelist_only else "")
    )
    print(f"  cgroup: {'enabled' if config.use_cgroup else 'disabled'} at {config.cgroup_root}")
    print(f"  poll_interval: {config.poll_interval}s  reconcile_interval: {config.reconcile_interval}s")
    print(
        "  clusters: "
        + " ".join(f"{alias}={config.clusters[alias]}" for alias in sorted(config.clusters))
    )
    profiles = config.active_profiles + [p for p in args.profile if p not in config.active_profiles]
    print(
        f"  rules: {len(config.rules)} global + "
        f"{len(rules) - len(config.rules)} from profiles {profiles or '[]'}"
    )
    for rule in rules:
        match = ", ".join(f"{key}={value}" for key, value in rule.match_summary().items()) or "-"
        action = ", ".join(
            f"{key}={value}" for key, value in rule.action_summary().items()
        ) or "no actions"
        state = "" if rule.enabled else " [disabled]"
        print(f"  - {rule.key} priority={rule.priority} {match} -> {action}{state}")
    return 0


def _state_file_for(args: argparse.Namespace) -> str:
    try:
        config = load_config(args.config)
        default_dir = config.state_dir
    except ConfigError:
        default_dir = DEFAULT_STATE_DIR
    return state_path(default_dir, args.state_file)


def cmd_status(args: argparse.Namespace) -> int:
    path = _state_file_for(args)
    state = read_state_file(path)
    if state is None:
        payload = {
            "running": False,
            "config_path": args.config,
            "state_file": path,
            "reason": "state file not found (daemon not started yet?)",
        }
    else:
        payload = dict(state)
        pid = payload.get("pid")
        if payload.get("running") and not process_alive(int(pid or 0)):
            payload["running"] = False
            payload["stale"] = True
            payload["reason"] = "daemon pid is gone; state is stale"
    print(json.dumps(payload, indent=2, sort_keys=False))
    return 0


def cmd_once(args: argparse.Namespace) -> int:
    try:
        config = load_config(args.config)
        rules = config.selected_rules(args.profile)
    except ConfigError as exc:
        print(f"opd-sched: {exc}", file=sys.stderr)
        return 2
    level = _resolve_level(args, config.log_level)
    logger = get_logger(level)
    engine = Engine(config, logger, rules=rules, dry_run=args.dry_run)
    try:
        result = engine.reconcile()
    except Exception as exc:  # pragma: no cover - keep CLI usable
        print(f"opd-sched: reconciliation failed: {exc}", file=sys.stderr)
        return 1
    payload = {
        "schema": 1,
        "version": __version__,
        "mode": "once",
        "config_path": config.path,
        "result": result,
        "dry_run": args.dry_run,
    }
    payload.update(engine.status())
    print(json.dumps(payload, indent=2, sort_keys=False))
    return 0


def cmd_daemon(args: argparse.Namespace) -> int:
    config_level = None
    if args.log_level:
        config_level = args.log_level
    elif args.verbose >= 2:
        config_level = "debug"
    elif args.verbose == 1:
        config_level = "info"
    daemon = SchedulerDaemon(
        args.config,
        extra_profiles=tuple(args.profile),
        log_level=config_level,
        dry_run=args.dry_run,
        state_override=args.state_file,
        pid_override=args.pid_file,
    )
    return daemon.run()


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.check:
        return cmd_check(args)
    if args.status:
        return cmd_status(args)
    if args.once:
        return cmd_once(args)
    return cmd_daemon(args)


if __name__ == "__main__":  # pragma: no cover
    sys.exit(main())
