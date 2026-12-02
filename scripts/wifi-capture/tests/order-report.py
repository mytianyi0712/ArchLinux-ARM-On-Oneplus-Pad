#!/usr/bin/env python3
"""Report the per-boot connsys bring-up order from captured boot directories.

Used by the 2026-12-02 order experiment: WiFi must power on first, Bluetooth
only after wlan0 has associated.  Reads journal-full.log.gz when the collector
has finished, otherwise falls back to dmesg-final.log / kernel-boot.log.gz
(the live fetch is taken before the collector writes its final dump).

    tests/order-report.py logs/capture-20261202-*
"""
import gzip
import re
import sys
from datetime import datetime
from pathlib import Path

EVENTS = [
    ("wifi_power", re.compile(r"radio 3 power on")),
    ("wifi_fw", re.compile(r"firmware running")),
    ("assoc", re.compile(r"wlan0: (?:associated|authenticated)|"
                         r"Associated with|CTRL-EVENT-CONNECTED")),
    ("bt_power", re.compile(r"radio 0 power on")),
    ("bgf", re.compile(r"BGF: function on")),
    ("wmt_cal", re.compile(r"WMT calibration|BGF: WMT")),
]

LOG_NAMES = ["journal-full.log.gz", "dmesg-final.log", "kernel-boot.log.gz"]

ISO = re.compile(r"^(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:[+-]\d{2}:\d{2})?)")
SYSLOG = re.compile(r"^([A-Z][a-z]{2} +\d{1,2} \d{2}:\d{2}:\d{2})")
SYSLOG_CN = re.compile(r"^(\d{1,2})月\s*(\d{1,2}) (\d{2}:\d{2}:\d{2}(?:\.\d+)?)")
DMESG = re.compile(r"^\[\s*(\d+\.\d+)\]")


def open_log(path: Path):
    if path.suffix == ".gz":
        return gzip.open(path, "rt", errors="replace")
    return open(path, errors="replace")


def parse_time(line):
    m = DMESG.match(line)
    if m:
        return ("mono", float(m.group(1)))
    m = ISO.match(line)
    if m:
        return ("abs", datetime.fromisoformat(m.group(1)))
    m = SYSLOG_CN.match(line)
    if m:
        month, day, clock = m.groups()
        stamp = f"2000-{int(month):02d}-{int(day):02d} {clock}"
        fmt = "%Y-%m-%d %H:%M:%S.%f" if "." in clock else "%Y-%m-%d %H:%M:%S"
        return ("abs", datetime.strptime(stamp, fmt))
    m = SYSLOG.match(line)
    if m:
        return ("abs", datetime.strptime("2000 " + m.group(1), "%Y %b %d %H:%M:%S"))
    return None


def first_event(lines, regex):
    for i, line in enumerate(lines):
        if regex.search(line):
            return i, line
    return None


def report(boot_dir: Path):
    verdict = ""
    vp = boot_dir / "verdict"
    if vp.exists():
        lines = vp.read_text(errors="replace").splitlines()
        verdict = lines[0].strip() if lines else ""

    log = next((boot_dir / n for n in LOG_NAMES if (boot_dir / n).exists()), None)
    if log is None:
        return boot_dir.name, verdict, {}, "no-log"
    lines = open_log(log).read().splitlines()

    found = {}
    for name, regex in EVENTS:
        hit = first_event(lines, regex)
        if hit:
            found[name] = hit

    # Relative time of each event, when every timestamp uses the same clock.
    times = {}
    for name, (idx, line) in found.items():
        t = parse_time(line)
        if t:
            times[name] = t

    base = None
    if times:
        kinds = {k for k, _ in times.values()}
        if len(kinds) == 1:
            kind = kinds.pop()
            vals = [v for _, v in times.values()]
            if kind == "mono":
                base = min(vals)
                times = {n: ("mono", v - base) for n, (k, v) in times.items()}
            else:
                base = min(vals)
                times = {n: ("abs", (v - base).total_seconds()) for n, (k, v) in times.items()}

    order = sorted(found.items(), key=lambda kv: kv[1][0])
    order_ok = None
    if "wifi_power" in found and "bt_power" in found:
        order_ok = found["wifi_power"][0] < found["bt_power"][0]
    bt_after_assoc = None
    if "bt_power" in found and "assoc" in found:
        bt_after_assoc = found["bt_power"][0] > found["assoc"][0]

    flags = []
    if order_ok is False:
        flags.append("BT-BEFORE-WIFI")
    if bt_after_assoc is False:
        flags.append("BT-BEFORE-ASSOC")
    if "bt_power" not in found:
        flags.append("no-bt")
    if "wifi_power" not in found:
        flags.append("no-wifi")
    if log.name != "journal-full.log.gz":
        flags.append("partial:" + log.name.split(".")[0])

    return boot_dir.name, verdict, times, " ".join(flags), order, found


def main():
    roots = [Path(p) for p in sys.argv[1:]]
    if not roots:
        print(__doc__)
        return 1

    for root in roots:
        boots = sorted(p for p in root.iterdir() if p.is_dir())
        print(f"== {root} ({len(boots)} boots)")
        header = f"{'boot':38} {'verdict':10} " + " ".join(
            f"{name:>10}" for name, _ in EVENTS)
        print(header)
        for boot in boots:
            name, verdict, times, *rest = report(boot)
            cells = []
            for ev, _ in EVENTS:
                t = times.get(ev)
                if t and isinstance(t[1], (int, float)):
                    cells.append(f"{t[1]:+10.1f}")
                else:
                    cells.append(f"{'-':>10}")
            flags = " ".join(str(x) for x in rest if isinstance(x, str))
            print(f"{name:38} {verdict:10} " + " ".join(cells) + (f"  {flags}" if flags else ""))
        print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
