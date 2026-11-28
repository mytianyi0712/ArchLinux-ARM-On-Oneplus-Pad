#!/usr/bin/env python3
"""Append a host-verified Linux probe payload to the OPD UEFI boot_b image.

This only writes a local 64 MiB Android boot-v4 image. It never touches a
device. Layout:
  0x00000000  Android boot-v4 UEFI loader (existing r7 image)
  0x00700000  OPD_LINUX_TAIL (4096 bytes, magic OPDL)
  0x00800000  AArch64 Linux Image
  0x03400000  DTB
  0x04000000  end of boot_b
"""
import argparse
import hashlib
import json
import struct
import zlib
from pathlib import Path

TAIL_OFFSET = 0x00700000
KERNEL_OFFSET = 0x00800000
DTB_OFFSET = 0x03400000
BOOT_SIZE = 0x04000000
MAGIC = 0x4C44504F  # OPDL
VERSION = 1
HEADER = struct.Struct("<IIIIQQQQQQQQ")  # 80 bytes


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def align(value: int, boundary: int) -> int:
    return (value + boundary - 1) & ~(boundary - 1)


def check_kernel(data: bytes) -> None:
    if len(data) < 0x100 or data[:2] != b"MZ":
        raise SystemExit("kernel is not a PE/MZ image")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if pe + 6 > len(data) or data[pe:pe + 4] != b"PE\0\0":
        raise SystemExit("kernel has no PE header")
    machine = struct.unpack_from("<H", data, pe + 4)[0]
    if machine != 0xAA64:
        raise SystemExit(f"kernel PE machine is 0x{machine:04x}, expected 0xaa64")
    if struct.unpack_from("<I", data, 0x38)[0] != 0x644D5241:
        raise SystemExit("kernel does not contain the arm64 Image 'ARMd' marker")


def check_dtb(data: bytes) -> None:
    if data[:4] != b"\xd0\x0d\xfe\xed":
        raise SystemExit("DTB has no FDT magic")
    if len(data) < 0x40:
        raise SystemExit("DTB is too small")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", required=True, type=Path)
    ap.add_argument("--kernel", required=True, type=Path)
    ap.add_argument("--dtb", required=True, type=Path)
    ap.add_argument("--output", required=True, type=Path)
    ap.add_argument("--manifest", required=True, type=Path)
    args = ap.parse_args()

    base = bytearray(args.base.read_bytes())
    kernel = args.kernel.read_bytes()
    dtb = args.dtb.read_bytes()
    if len(base) != BOOT_SIZE:
        raise SystemExit(f"base is {len(base)} bytes, expected {BOOT_SIZE}")
    if base[:8] != b"ANDROID!":
        raise SystemExit("base does not start with Android boot magic")
    check_kernel(kernel)
    check_dtb(dtb)
    if KERNEL_OFFSET + len(kernel) > DTB_OFFSET:
        raise SystemExit("kernel overlaps the DTB offset")
    if DTB_OFFSET + len(dtb) > BOOT_SIZE:
        raise SystemExit("DTB does not fit in boot_b")

    # Keep the verified UEFI payload in the first 4 MiB byte-for-byte.
    prefix = bytes(base[:0x400000])

    tail = bytearray(0x1000)
    HEADER.pack_into(
        tail, 0, MAGIC, VERSION, HEADER.size, 0,
        KERNEL_OFFSET, len(kernel),
        DTB_OFFSET, len(dtb),
        0, 0,
        0, 0,
    )

    out = bytearray(base)
    out[TAIL_OFFSET:TAIL_OFFSET + 0x1000] = tail
    out[KERNEL_OFFSET:KERNEL_OFFSET + len(kernel)] = kernel
    out[DTB_OFFSET:DTB_OFFSET + len(dtb)] = dtb
    out[DTB_OFFSET + len(dtb):] = b"\x00" * (BOOT_SIZE - DTB_OFFSET - len(dtb))
    if out[:0x400000] != prefix:
        raise AssertionError("UEFI prefix changed during packaging")

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(out)

    manifest = {
        "format": "opd2407-bootb-linux-probe-v1",
        "scope": "host-only package; no device write or reboot",
        "boot_partition_bytes": BOOT_SIZE,
        "tail_offset": TAIL_OFFSET,
        "header_size": HEADER.size,
        "magic": f"0x{MAGIC:08x}",
        "version": VERSION,
        "kernel": {
            "offset": KERNEL_OFFSET,
            "size": len(kernel),
            "sha256": hashlib.sha256(kernel).hexdigest(),
            "source": str(args.kernel),
        },
        "dtb": {
            "offset": DTB_OFFSET,
            "size": len(dtb),
            "sha256": hashlib.sha256(dtb).hexdigest(),
            "source": str(args.dtb),
        },
        "base": {
            "size": len(base),
            "sha256": hashlib.sha256(base).hexdigest(),
            "source": str(args.base),
        },
        "uefi_prefix": {
            "size": 0x400000,
            "sha256": hashlib.sha256(prefix).hexdigest(),
        },
        "output": {
            "size": len(out),
            "sha256": hashlib.sha256(out).hexdigest(),
        },
        "phone_write_or_reboot": False,
        "padding_crc32": zlib.crc32(out[DTB_OFFSET + len(dtb):]) & 0xFFFFFFFF,
    }
    args.manifest.parent.mkdir(parents=True, exist_ok=True)
    args.manifest.write_text(json.dumps(manifest, indent=2) + "\n")

    print(f"output {args.output} {len(out)} bytes sha256 {manifest['output']['sha256']}")
    print(f"kernel {len(kernel)} bytes dtb {len(dtb)} bytes")
    print(f"manifest {args.manifest}")


if __name__ == "__main__":
    main()
