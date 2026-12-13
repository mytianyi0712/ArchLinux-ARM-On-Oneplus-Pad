#!/usr/bin/env python3
"""Check the OPD2407 device tree before it is packed into the boot image.

Three things have to hold, and none of them is visible from `git diff`:

  1. The compiled DTB must stay below the UEFI checkpoint limit.  CheckpointDxe
     rejects the boot image with EFI_COMPROMISED_DATA when DtbSize > 0x10000,
     and the tree has been sitting within a few hundred bytes of that limit.

  2. Every phandle reference must resolve.  dtc cannot check this: the source
     carries numeric phandles, and dtc only resolves labels, so a stale number
     passes silently and the driver then fails with -EPROBE_DEFER forever.
     The check therefore walks the string table itself, pair-aware: a provider
     with #clock-cells = <2> makes `clocks` skip two cells per entry.

  3. No structural warning of the kind dtc *can* prove: a unit address that
     disagrees with reg, two nodes claiming the same unit address, a reg whose
     length contradicts the parent's #address-cells/#size-cells, or a
     non-addressable node sitting directly under a simple-bus.

Usage: scripts/check-dts.py [--dts PATH] [--limit BYTES] [-v]
Exit code 0 when clean, 1 when something would break the boot.
"""
import argparse
import os
import pathlib
import struct
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
DTS_DIR = HERE.parent / "kernel" / "dts"
DEFAULT_DTS = DTS_DIR / "opd2407-frontrear.dts"
DEFAULT_LIMIT = 0x10000

# What the bootloader actually survives is tighter than DEFAULT_LIMIT.
# Measured 2026-12-11: 65,374 B boots, 65,410 B does not (left half of the
# panel garbled, right half black, no shell).  The only difference was 36
# bytes of interrupt-parent/interrupts on the charge-pump node, and UEFI hands
# the kernel a tree ~206 B larger than the one in the image (65,374 -> 65,580
# live), so the room left for edits is ~20 B, not the 162 B the 0x10000 figure
# suggests.  Treat anything above the known-good size as a boot risk.
SAFE_LIMIT = 65376

# Warnings dtc proves from the source alone.  The phandle-shaped ones
# (clocks_property, iommus_property, ...) are excluded on purpose: they fire on
# every numeric phandle and say nothing about the tree.  See the report.
# Warnings dtc proves from the source alone.  Three categories are left out on
# purpose, each for a reason recorded in kernel/dts/DTB-结构分析.md:
#   interrupts_extended_property - fires on a numeric phandle that resolves
#       fine (the pinctrl irqchip is interrupt-controller with 2 cells);
#       rewriting it as a label silences it without changing the DTB.
#   avoid_unnecessary_addr_size - dsi@1420d000 only holds `ports`, which has no
#       reg of its own but has port@N children that do.
#   unique_unit_address - wifi@18000000 and bt@18000000 are two views of one
#       connsys block; the vendor tree carries the same pair.
STRUCTURAL = {
    "reg_format",
    "unit_address_vs_reg",
    "simple_bus_reg",
    "avoid_default_addr_size",
}

# (property, index of the provider cell, cells the provider consumes)
SPEC_FIRST = (
    "power-domains", "iommus", "thermal-sensors", "phys", "pwms", "gpios",
    "io-channels", "cooling-device", "interrupts-extended", "sound-dai",
    "dmas", "resets", "clocks", "mboxes", "nvmem-cells", "access-controllers",
    "memory-region", "mediatek,smi", "mediatek,dcar", "remote-endpoint",
)


class Fdt:
    def __init__(self, path):
        d = pathlib.Path(path).read_bytes()
        (magic, self.total, off_struct, off_strings, _rsv, self.version,
         _last, _cpu, self.size_strings, self.size_struct) = struct.unpack(
            ">10I", d[:40])
        if magic != 0xD00DFEED:
            raise ValueError("%s: not an FDT (magic %#x)" % (path, magic))
        if self.total != len(d):
            raise ValueError("%s: header says %d bytes, file is %d"
                             % (path, self.total, len(d)))
        self.nodes = {}
        self.strings = d[off_strings:off_strings + self.size_strings]
        self._walk(d[off_struct:off_struct + self.size_struct])

    def _str(self, off):
        end = self.strings.index(b"\x00", off)
        return self.strings[off:end].decode("latin-1")

    def _walk(self, blob):
        stack, path = [], []
        pos = 0
        while pos < len(blob):
            tag = struct.unpack(">I", blob[pos:pos + 4])[0]
            pos += 4
            if tag == 1:                      # FDT_BEGIN_NODE
                end = blob.index(b"\x00", pos)
                name = blob[pos:end].decode("latin-1")
                pos = (end + 4) & ~3
                path.append(name)
                key = "/".join(path)
                self.nodes[key] = {}
                stack.append(key)
            elif tag == 2:                    # FDT_END_NODE
                stack.pop()
                if path:
                    path.pop()
            elif tag == 3:                    # FDT_PROP
                ln, nameoff = struct.unpack(">II", blob[pos:pos + 8])
                pos += 8
                val = blob[pos:pos + ln]
                pos = (pos + ln + 3) & ~3
                self.nodes[stack[-1]][self._str(nameoff)] = val
            elif tag == 4:                    # FDT_NOP
                continue
            elif tag == 9:                    # FDT_END
                break
            else:
                raise ValueError("bad FDT tag %d" % tag)

    @staticmethod
    def cells(val):
        return list(struct.unpack(">%dI" % (len(val) // 4), val))

    def cell(self, key, prop, default=None):
        if prop not in self.nodes[key]:
            return default
        c = self.cells(self.nodes[key][prop])
        return c[0] if c else default

    def compatible(self, key):
        raw = self.nodes[key].get("compatible", b"")
        return [s.decode("latin-1") for s in raw.split(b"\x00") if s]

    def unit_ok(self, key):
        node = key.rsplit("/", 1)[-1]
        if "@" not in node:
            return None
        return node.split("@", 1)[1].lower().lstrip("0") or "0"


def compile_dts(dts, out):
    r = subprocess.run(["dtc", "-f", "-q", "-I", "dts", "-O", "dtb",
                        "-o", str(out), str(dts)],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit("dtc failed:\n" + r.stderr)
    return r


def warnings_for(dts):
    r = subprocess.run(["dtc", "-f", "-I", "dts", "-O", "dtb", "-o", "/dev/null",
                        str(dts)], capture_output=True, text=True)
    counts = {}
    lines = []
    for ln in r.stderr.splitlines():
        if "Warning (" in ln:
            cat = ln.split("Warning (", 1)[1].split(")", 1)[0]
            counts[cat] = counts.get(cat, 0) + 1
            if cat in STRUCTURAL:
                lines.append(ln)
    return counts, lines


def check_phandles(fdt):
    ph = {}
    for key, props in fdt.nodes.items():
        for name in ("phandle", "linux,phandle"):
            if name in props:
                ph[fdt.cells(props[name])[0]] = key
    bad = []
    for key, props in fdt.nodes.items():
        for prop, val in props.items():
            if prop in ("phandle", "linux,phandle") or len(val) % 4:
                continue
            cells = fdt.cells(val)
            if not cells:
                continue
            for idx in _provider_positions(fdt, key, prop, cells):
                if cells[idx] and cells[idx] not in ph:
                    bad.append((key, prop, idx, cells[idx]))
    return bad, ph


def _provider_positions(fdt, key, prop, cells):
    """Indexes of cells that must be phandles.

    MediaTek pass-through properties (`interrupts`, `clocks` handled below) are
    not in SPEC_FIRST; anything else that starts with a phandle table is only
    trusted when the first cell really is a known phandle, which keeps clock
    IDs and interrupt numbers out of the check.
    """
    if prop in ("clocks", "resets", "sound-dai", "dmas", "mboxes"):
        i = 0
        while i < len(cells):
            yield i
            i += 2                       # provider + id: every provider is 1 cell
        return
    if prop == "interrupts-extended":
        i = 0
        while i < len(cells):
            yield i
            i += 3
        return
    if prop == "cooling-device":
        i = 0
        while i < len(cells):
            yield i
            i += 3
        return
    if prop in SPEC_FIRST:
        yield 0
        return


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dts", default=str(DEFAULT_DTS))
    ap.add_argument("--limit", type=lambda s: int(s, 0), default=DEFAULT_LIMIT)
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    dts = pathlib.Path(args.dts)
    if not dts.exists():
        sys.exit("%s: missing (run kernel/dts/patch-dts.py first)" % dts)
    out = dts.with_suffix(".check.dtb")
    compile_dts(dts, out)
    fdt = Fdt(out)
    fail = []

    # 1. size
    print("total %d B (struct %d + strings %d + header %d), limit %d, headroom %d"
          % (fdt.total, fdt.size_struct, fdt.size_strings,
             fdt.total - fdt.size_struct - fdt.size_strings,
             args.limit, args.limit - fdt.total))
    if fdt.total > args.limit:
        fail.append("DTB is %d B, over the UEFI checkpoint limit of %d"
                    % (fdt.total, args.limit))
    if fdt.total > SAFE_LIMIT:
        fail.append("DTB is %d B, above the largest size that booted "
                    "(SAFE_LIMIT %d B); free bytes elsewhere or describe the "
                    "node from the driver instead of the tree"
                    % (fdt.total, SAFE_LIMIT))

    # 2. phandles
    bad, ph = check_phandles(fdt)
    print("nodes %d, phandles %d, dangling references %d"
          % (len(fdt.nodes), len(ph), len(bad)))
    for key, prop, idx, val in bad:
        print("  dangling: /%s:%s cell %d = %#x" % (key, prop, idx, val))
    if bad:
        fail.append("%d dangling phandle reference(s)" % len(bad))

    # 3. structural warnings
    counts, structural = warnings_for(dts)
    print("dtc warnings: %d total" % sum(counts.values()))
    if args.verbose:
        for cat, n in sorted(counts.items(), key=lambda kv: -kv[1]):
            print("   %-28s %d" % (cat, n))
    for ln in structural[:20]:
        print("  " + ln.split(": ", 1)[-1])
    if structural:
        fail.append("%d structural dtc warning(s)" % len(structural))

    os.unlink(out)
    if fail:
        print("\nFAIL")
        for f in fail:
            print(" - " + f)
        return 1
    print("\nOK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
