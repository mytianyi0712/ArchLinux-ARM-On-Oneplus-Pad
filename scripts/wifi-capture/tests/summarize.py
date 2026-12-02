#!/usr/bin/env python3
"""Summarise one opd-wifi-capture boot directory (or compare two).

    tests/summarize.py <boot-dir> [<other-boot-dir>]

Prints the verdict, the timeline, the RF/PMIC state of the first snapshot and
the mt7921 lines of the boot kernel log, so a failed boot can be read next to a
healthy one without opening the raw files.
"""
import gzip
import os
import re
import sys


def read(path):
    try:
        return open(path, encoding="utf-8", errors="replace").read()
    except OSError:
        return ""


def read_gz(path):
    if not os.path.exists(path):
        return ""
    try:
        with gzip.open(path, "rt", encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def read_bytes(path):
    try:
        return open(path, "rb").read()
    except OSError:
        return b""


def first_snap(d):
    snaps = sorted(
        os.path.join(d, "snap", n)
        for n in os.listdir(os.path.join(d, "snap"))
        if n.endswith(".txt")
    ) if os.path.isdir(os.path.join(d, "snap")) else []
    return snaps


def pick_snap(snaps):
    """Prefer the failure-time snapshot; else the boot snapshot."""
    for s in snaps:
        if "auth-failed" in os.path.basename(s) or "no-ip" in os.path.basename(s):
            return s
    return snaps[0] if snaps else ""


def sections(text):
    out, cur = {}, None
    for line in text.splitlines():
        if line.startswith("-- "):
            cur = line[3:].strip()
            out[cur] = []
        elif cur:
            out[cur].append(line)
    return {k: "\n".join(v).strip() for k, v in out.items()}


def keep(lines, keys):
    return [ln for ln in lines if any(k in ln for k in keys)]


def sec(snap, prefix):
    """A section whose header may carry a value after the name."""
    for k, v in snap.items():
        if k == prefix or k.startswith(prefix + " ") or k.startswith(prefix + ":"):
            return v
    return ""


def pmic_6368(text):
    """The 0-05 regmap is MT6368; only its VANT18/VCN33 rows matter."""
    m = re.search(r"== 0-05-regulator\n(.*?)(?:\n== |\Z)", text, re.S)
    if not m:
        return "(no 0-05 block)"
    return m.group(1).strip()


def summary(d):
    name = os.path.basename(d.rstrip("/"))
    verdict = read(os.path.join(d, "verdict")).strip().splitlines()
    meta = read(os.path.join(d, "meta")).strip().splitlines()
    timeline = read(os.path.join(d, "timeline")).splitlines()
    snaps = first_snap(d)
    snap = sections(read(pick_snap(snaps))) if snaps else {}
    boot = read_gz(os.path.join(d, "kernel-boot.log.gz"))

    print(f"########## {name}")
    print("verdict: " + (verdict[0] if verdict else "none"))
    for ln in verdict[1:]:
        print("         " + ln)
    print("meta: " + " | ".join(l for l in meta if l.startswith(("started=", "cmdline="))))
    for l in meta:
        if l.endswith(".ko") or "opd-wifi-cal.bin" in l:
            print("      " + l)

    print("\n-- timeline --")
    for ln in timeline[-40:]:
        print("   " + ln)

    print("\n-- regulators / rc mode --")
    print("   rc_mode 1c00d004:", (snap.get("rc_mode 1c00d004", "") or "?").strip())
    for ln in (snap.get("regulator", "") or "").splitlines():
        print("   " + ln)

    print("\n-- PMIC RF rails (debugfs logical address = vendor address - 0x30) --")
    for ln in (snap.get("pmic", "") or "").splitlines():
        if re.match(r"^(== |1ba[1-9a]:|1bf[7-9a-f]:|1c0[0-2]:|1c9[4-9a-d]:|1ca[2-9ab]:|1cd[b-f]:|1ce[0-9a-c]:)", ln):
            print("   " + ln)

    print("\n-- rt6160 / gpio / pcb --")
    for key, label in (("rt6160", "rt6160"),
                       ("gpio173-186 mux", "gpio"),
                       ("proinfo", "proinfo")):
        body = sec(snap, key)
        if body:
            print("   " + label + ": " + body.replace("\n", "\n   "))

    print("\n-- phy cal --")
    for ln in (sec(snap, "phy_cal") or "").splitlines():
        print("   " + ln)

    print("\n-- calibration blob --")
    cal = read(os.path.join(d, "cal-info")).strip()
    print("   " + (cal.replace("\n", "\n   ") if cal else "(not captured: collector older than 2026-12-01)"))

    print("\n-- watchdog --")
    for ln in (sec(snap, "watchdog") or "").splitlines():
        print("   " + ln)

    print("\n-- iface --")
    info = (snap.get("info", "") or "").splitlines()
    link = (snap.get("link", "") or "").splitlines()
    nm = (snap.get("nm", "") or "").splitlines()
    for ln in nm + keep(info, ["txpower", "channel ", "addr", "type "]) + keep(link, ["Connected", "signal", "SSID", "freq"]):
        print("   " + ln)

    print("\n-- scan cache (top 5) --")
    for ln in (snap.get("scan_cache", "") or "").splitlines()[:6]:
        print("   " + ln)

    print("\n-- tx stats --")
    for ln in (snap.get("tx_stats", "") or "").splitlines()[:3]:
        print("   " + ln)
    print("   queued: " + " ".join((snap.get("xmit_queues", "") or "").split()))

    print("\n-- kernel: mt7921 boot / auth --")
    pat = re.compile(
        r"(PHY action|calibration data|calibration cache|cal crc|firmware in memory|"
        r"firmware running|FEM|channel privilege|send auth|authenticated|associated|"
        r"timed out|TX stalled|RX stalled|restarting the WF|WF restart|no more WF|"
        r"while the WF part is off|chip reset|mt7921soc.*event: eid)"
    )
    seen = 0
    for ln in boot.splitlines():
        if pat.search(ln):
            print("   " + ln.replace("archpad kernel: ", ""))
            seen += 1
            if seen > 80:
                print("   ...")
                break
    return snaps


def blob_compare(d1, d2):
    """Two calibration blobs: how much and where they differ."""
    a = read_bytes(os.path.join(d1, "cal-boot.bin"))
    b = read_bytes(os.path.join(d2, "cal-boot.bin"))
    print("-- calibration blob comparison --")
    if not a or not b:
        missing = [os.path.basename(x) for x, v in
                   ((d1, a), (d2, b)) if not v]
        print("   missing cal-boot.bin in: " + ", ".join(missing))
        return
    import hashlib
    for tag, v in (("A", a), ("B", b)):
        print(f"   {tag}: {len(v)} bytes sha256 "
              + hashlib.sha256(v).hexdigest()[:16])
    if len(a) != len(b):
        print(f"   length differs: {len(a)} vs {len(b)}")
    n = min(len(a), len(b))
    diffs = [i for i in range(n) if a[i] != b[i]]
    print(f"   differ: {len(diffs)} of {n} bytes "
          f"({100.0 * len(diffs) / n:.3f}%)")
    if diffs:
        blocks = sorted({i // 64 * 64 for i in diffs})
        print(f"   first differing 64-byte blocks: "
              + " ".join(f"{x:#06x}" for x in blocks[:24])
              + (" ..." if len(blocks) > 24 else ""))
        print("   first bytes:")
        for i in diffs[:24]:
            print(f"     {i:#06x}: {a[i]:02x} -> {b[i]:02x}")


def pmic_compare(d1, d2):
    """The two full PMIC regmap dumps: which registers differ at all."""
    print("-- PMIC register comparison --")
    any_diff = False
    for name in ("pmic-0-04-regulator.txt", "pmic-0-05-regulator.txt"):
        a = read(os.path.join(d1, name))
        b = read(os.path.join(d2, name))
        if not a or not b:
            print(f"   {name}: missing on one side")
            continue
        ra = dict(l.split(": ", 1) for l in a.splitlines() if ": " in l)
        rb = dict(l.split(": ", 1) for l in b.splitlines() if ": " in l)
        keys = sorted(set(ra) & set(rb))
        d = [k for k in keys if ra[k] != rb[k]]
        print(f"   {name}: {len(d)} of {len(keys)} registers differ")
        for k in d[:40]:
            print(f"     {k}: {ra[k]} -> {rb[k]}")
            any_diff = True
        if len(d) > 40:
            print(f"     ... {len(d) - 40} more")
    if not any_diff:
        print("   identical")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    for i, d in enumerate(sys.argv[1:]):
        if i:
            print("\n" + "=" * 78 + "\n")
        summary(d)
    if len(sys.argv) > 2:
        print("\n" + "=" * 78 + "\n")
        blob_compare(sys.argv[1], sys.argv[2])
        print()
        pmic_compare(sys.argv[1], sys.argv[2])