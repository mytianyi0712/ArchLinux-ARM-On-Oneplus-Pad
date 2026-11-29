#!/usr/bin/env python3
"""Verify a host-only OPD boot_b Linux probe package (no hardware access)."""
import argparse
import gzip
import hashlib
import json
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("image", nargs="?", type=Path,
                    default=ROOT / "artifacts/boot_opd_uefi_linuxprobe_20261116-r3.img")
parser.add_argument("--manifest", type=Path)
parser.add_argument("--baseline", type=Path,
                    help="Require the same loader, Linux payload, DTB and tail as this image")
args = parser.parse_args()
IMAGE = args.image
TAIL_OFFSET = 0x00700000
MAGIC = 0x4C44504F
HEADER = struct.Struct("<IIIIQQQQQQQQ")

data = IMAGE.read_bytes()
assert len(data) == 0x04000000
assert data[:8] == b"ANDROID!"
assert struct.unpack_from("<I", data, 40)[0] == 4
assert struct.unpack_from("<I", data, 20)[0] == 1584
boot_kernel_size, boot_ramdisk_size = struct.unpack_from("<II", data, 8)
assert boot_ramdisk_size == 0
assert struct.unpack_from("<I", data, 1580)[0] == 0
assert 4096 + boot_kernel_size <= 0x400000
arena = gzip.decompress(data[4096:4096 + boot_kernel_size])
assert len(arena) == 0x400000
fd = arena[0x200000:]
assert fd[40:44] == b"_FVH"
fv_header_size = struct.unpack_from("<H", fd, 48)[0]
assert 0 < fv_header_size <= len(fd) and fv_header_size % 2 == 0
assert sum(struct.unpack_from("<" + "H" * (fv_header_size // 2), fd)) & 0xFFFF == 0
magic, version, hsize, _reserved, koff, ksize, doff, dsize, ioff, isize, coff, csize = HEADER.unpack_from(data, TAIL_OFFSET)
assert (magic, version) == (MAGIC, 1)
assert hsize == HEADER.size
assert (ioff, isize, coff, csize) == (0, 0, 0, 0)
assert koff == 0x00800000 and doff == 0x03400000
assert ksize > 0 and dsize > 0
assert koff + ksize <= doff
assert doff + dsize <= len(data)
kernel = data[koff:koff + ksize]
dtb = data[doff:doff + dsize]
assert kernel[:2] == b"MZ"
pe = struct.unpack_from("<I", kernel, 0x3C)[0]
assert kernel[pe:pe + 4] == b"PE\0\0"
assert struct.unpack_from("<H", kernel, pe + 4)[0] == 0xAA64
assert struct.unpack_from("<I", kernel, 0x38)[0] == 0x644D5241
assert dtb[:4] == b"\xD0\x0D\xFE\xED"
assert struct.unpack_from(">I", dtb, 4)[0] <= len(dtb)
manifest = json.loads((args.manifest or IMAGE.with_suffix(".json")).read_text())

def digest(value):
    return hashlib.sha256(value).hexdigest()

assert manifest["output"]["size"] == len(data)
assert manifest["output"]["sha256"] == digest(data)
for name, payload, offset in (("kernel", kernel, koff), ("dtb", dtb, doff)):
    assert manifest[name]["offset"] == offset
    assert manifest[name]["size"] == len(payload)
    assert manifest[name]["sha256"] == digest(payload)
base = Path(manifest["base"]["source"]).read_bytes()
assert len(base) == manifest["base"]["size"]
assert digest(base) == manifest["base"]["sha256"]
assert data[:0x400000] == base[:0x400000]
assert digest(data[:0x400000]) == manifest["uefi_prefix"]["sha256"]
assert data[doff + dsize:] == bytes(len(data) - doff - dsize)
if args.baseline:
    baseline = args.baseline.read_bytes()
    baseline_kernel_size = struct.unpack_from("<I", baseline, 8)[0]
    baseline_arena = gzip.decompress(baseline[4096:4096 + baseline_kernel_size])
    assert arena[:0x200000] == baseline_arena[:0x200000]
    assert data[0x400000:] == baseline[0x400000:]
    print("PASS: baseline loader and all bytes after the UEFI prefix are unchanged")
print(f"PASS: boot_b layout {len(data)} bytes, kernel {ksize} @ {koff:#x}, dtb {dsize} @ {doff:#x}")
print("PASS: Android v4, firmware checksum, manifest hashes and base prefix")
