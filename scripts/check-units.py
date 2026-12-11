#!/usr/bin/env python3
"""Static checks for the units in rootfs/overlay/etc/systemd/system.

Two failures this catches, both of which shipped in the r249 image:

  * an ExecStart that points at a file which is missing or not executable —
    the unit then fails at boot with status=203/EXEC, which is how
    opd-usb-sleep.service and opd-slot-successful.service died (audit F-01);
  * an ordering cycle: `After=graphical.target` on a unit that is itself
    `WantedBy=graphical.target` (audit F-02).  systemd breaks such a cycle by
    dropping edges, so the unit's position in the boot depends on luck.

Usage: ./scripts/check-units.py [--root rootfs/overlay]
Exit: 0 clean, 1 problems, 2 bad usage.
"""
import argparse
import os
import sys

SECTION = None

# Binaries that the overlay does not contain because another package installs
# them (the userspace/ install.sh scripts build their destination path from
# $PREFIX, so a literal-path grep cannot find them).  Each entry names the
# installer that provides it; if that file disappears the check is stale and
# should be fixed, not the unit.
PROVIDED_ELSEWHERE = {
    "/usr/local/sbin/opd-sched": "userspace/opd-sched/install.sh",
}


def parse_unit(path):
    unit = {"After": set(), "Before": set(), "Wants": set(),
            "Requires": set(), "WantedBy": set(), "RequiredBy": set(),
            "Exec": [], "Description": "", "ConditionPathExists": set()}
    section = None
    with open(path, encoding="utf-8") as f:
        for raw in f:
            line = raw.strip()
            if not line or line.startswith("#") or line.startswith(";"):
                continue
            if line.startswith("[") and line.endswith("]"):
                section = line[1:-1]
                continue
            if "=" not in line:
                continue
            key, value = line.split("=", 1)
            key = key.strip()
            value = value.strip()
            if section == "Unit" and key in ("After", "Before", "Wants",
                                             "Requires"):
                unit[key].update(value.split())
            elif section == "Install" and key in ("WantedBy", "RequiredBy"):
                unit[key].update(value.split())
            elif section == "Service" and key in (
                    "ExecStart", "ExecStartPre", "ExecStartPost"):
                unit["Exec"].append((key, value))
            elif section == "Unit" and key == "Description":
                unit["Description"] = value
            elif section == "Unit" and key == "ConditionPathExists":
                unit["ConditionPathExists"].update(value.split())
    return unit


def exec_target(value):
    """First token of an Exec line, minus the '-'/'@'/'+' prefixes."""
    token = value.split()[0] if value.split() else ""
    while token[:1] in ("-", "@", "+", "!"):
        token = token[1:]
    return token


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default="rootfs/overlay")
    ap.add_argument("-q", "--quiet", action="store_true")
    args = ap.parse_args()

    base = os.path.join(args.root, "etc/systemd/system")
    if not os.path.isdir(base):
        print("check-units: %s not found" % base, file=sys.stderr)
        return 2

    units = {}
    for dirpath, _dirnames, filenames in os.walk(base):
        for name in filenames:
            if not name.endswith((".service", ".timer", ".target", ".socket")):
                continue
            path = os.path.join(dirpath, name)
            units[name] = parse_unit(path)

    problems = []

    for name, unit in sorted(units.items()):
        for key, value in unit["Exec"]:
            target = exec_target(value)
            if not target.startswith("/"):
                continue            # PATH lookup or a shell string
            inside = os.path.join(args.root, target.lstrip("/"))
            if os.path.exists(inside):
                if not os.access(inside, os.X_OK):
                    problems.append(
                        "%s: %s %s is not executable in the overlay"
                        % (name, key, target))
            elif not os.path.exists(target):
                if target in unit["ConditionPathExists"]:
                    continue        # unit is intentionally disableable
                provider = PROVIDED_ELSEWHERE.get(target)
                if provider and os.path.exists(os.path.join(args.root, "..", "..", provider)):
                    continue
                problems.append(
                    "%s: %s %s does not exist (neither in the overlay nor on "
                    "this machine)" % (name, key, target))

        for pulled_by in sorted(unit["WantedBy"] | unit["RequiredBy"]):
            if pulled_by in unit["After"]:
                problems.append(
                    "%s: ordering cycle — After=%s while being pulled in by %s"
                    % (name, pulled_by, pulled_by))

    names = sorted(units)
    for i, a in enumerate(names):
        for b in names[i + 1:]:
            if b in units[a]["After"] and a in units[b]["After"]:
                problems.append("%s and %s are ordered After each other"
                                % (a, b))

    if problems:
        for problem in problems:
            print("FAIL " + problem)
        print("check-units: %d problem(s) in %d units"
              % (len(problems), len(units)))
        return 1

    if not args.quiet:
        print("check-units: %d units OK" % len(units))
    return 0


if __name__ == "__main__":
    sys.exit(main())