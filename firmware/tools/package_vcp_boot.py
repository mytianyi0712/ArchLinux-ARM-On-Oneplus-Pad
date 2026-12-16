#!/usr/bin/env python3
"""Replace the UEFI FD inside an OPD2407 boot v4 image.

The OPD2407 boot flow compresses a 4 MiB "low arena" as the Android kernel
payload.  Its first 2 MiB are the Mu handoff wrapper and the second 2 MiB are
the platform FD at load address 0x40200000.  This tool keeps the wrapper and
the rest of the boot image byte-for-byte, and swaps only that FD.

It is host-only: it never invokes adb, fastboot or any flashing command.

Usage:
    python3 firmware/tools/package_vcp_boot.py \
        --base output/images/boot-r254-audit-fixes-clean-a.img \
        --fd   /path/to/SILICIUM_UEFI-opd2407-<tag>.fd \
        --output build/boot-opd2407-<tag>.img
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import struct
import sys
from pathlib import Path

PAGE_SIZE = 4096
HEADER_V4_SIZE = 1584
PARTITION_SIZE = 64 * 1024 * 1024
ARENA_BASE = 0x40000000
WRAPPER_SIZE = 0x200000
FD_SIZE = 0x200000
FD_OFFSET = WRAPPER_SIZE
OPDL_OFFSET = 0x700000


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def verify_fv(fd: bytes, label: str) -> None:
    if len(fd) != FD_SIZE:
        raise ValueError(f"{label}: expected {FD_SIZE} bytes, got {len(fd)}")
    if fd[40:44] != b"_FVH":
        raise ValueError(f"{label}: missing _FVH signature at offset 40")

    header_length = struct.unpack_from("<H", fd, 48)[0]
    if header_length == 0 or header_length > len(fd):
        raise ValueError(f"{label}: invalid FV header length {header_length}")
    checksum = sum(struct.unpack_from(f"<{header_length // 2}H", fd, 0))
    if checksum & 0xFFFF:
        raise ValueError(f"{label}: FV header checksum mismatch")


def fd_entry(fd: bytes) -> int:
    word = struct.unpack_from("<I", fd, 0)[0]
    if word >> 26 != 5:
        raise ValueError("FD does not start with an ARM64 branch instruction")
    immediate = word & 0x3FFFFFF
    if immediate & (1 << 25):
        immediate -= 1 << 26
    return immediate * 4


def parse_boot(image: bytes, label: str) -> dict[str, object]:
    if len(image) != PARTITION_SIZE:
        raise ValueError(
            f"{label}: expected {PARTITION_SIZE} bytes, got {len(image)}"
        )
    if image[:8] != b"ANDROID!":
        raise ValueError(f"{label}: missing ANDROID! magic")

    kernel_size, ramdisk_size, os_version, header_size = struct.unpack_from(
        "<4I", image, 8
    )
    header_version = struct.unpack_from("<I", image, 40)[0]
    cmdline = image[44:1580].split(b"\0", 1)[0]

    if header_version != 4 or header_size != HEADER_V4_SIZE:
        raise ValueError(
            f"{label}: expected boot v4 / {HEADER_V4_SIZE}-byte header, "
            f"got v{header_version} / {header_size}"
        )
    if ramdisk_size != 0:
        raise ValueError(f"{label}: expected no ramdisk, got {ramdisk_size} bytes")
    if not 0 < kernel_size <= OPDL_OFFSET - PAGE_SIZE:
        raise ValueError(f"{label}: kernel does not fit before the OPDL table")

    compressed = image[PAGE_SIZE : PAGE_SIZE + kernel_size]
    try:
        arena = gzip.decompress(compressed)
    except (OSError, EOFError) as error:
        raise ValueError(f"{label}: kernel payload is not valid gzip") from error

    # Older diagnostic images used a larger arena (0x4480000).  The FD still
    # starts at 0x200000 in every variant, so only require the first 4 MiB.
    if len(arena) < WRAPPER_SIZE + FD_SIZE:
        raise ValueError(f"{label}: arena is only {len(arena)} bytes")
    if struct.unpack_from("<Q", arena, 16)[0] != len(arena):
        raise ValueError(f"{label}: arena length field does not match its size")

    return {
        "kernel_size": kernel_size,
        "ramdisk_size": ramdisk_size,
        "os_version": os_version,
        "header_size": header_size,
        "header_version": header_version,
        "cmdline": cmdline.decode("ascii"),
        "arena": arena,
    }


def package(args: argparse.Namespace) -> dict[str, object]:
    base_path = args.base.resolve()
    fd_path = args.fd.resolve()
    output_path = args.output.resolve()
    manifest_path = args.manifest.resolve() if args.manifest else output_path.with_suffix(
        ".json"
    )

    base = base_path.read_bytes()
    base_info = parse_boot(base, "base")
    base_arena: bytes = base_info["arena"]  # type: ignore[assignment]
    base_wrapper = base_arena[:WRAPPER_SIZE]
    base_fd = base_arena[FD_OFFSET : FD_OFFSET + FD_SIZE]

    verify_fv(base_fd, "base arena FD")
    fd = fd_path.read_bytes()
    verify_fv(fd, str(fd_path))

    if fd_entry(base_fd) != fd_entry(fd):
        raise ValueError(
            "replacement FD entry differs from the base FD; the fixed handoff "
            "wrapper would jump to the wrong address"
        )

    arena = bytearray(base_arena)
    arena[FD_OFFSET : FD_OFFSET + FD_SIZE] = fd
    struct.pack_into("<Q", arena, 16, len(arena))

    compressed = gzip.compress(bytes(arena), compresslevel=9, mtime=0)
    if len(compressed) > OPDL_OFFSET - PAGE_SIZE:
        raise ValueError("compressed arena overlaps the OPDL table")

    new_image = bytearray(base)
    struct.pack_into("<I", new_image, 8, len(compressed))
    old_kernel_end = PAGE_SIZE + int(base_info["kernel_size"])
    new_kernel_end = PAGE_SIZE + len(compressed)
    if old_kernel_end > new_kernel_end:
        new_image[new_kernel_end:old_kernel_end] = bytes(
            old_kernel_end - new_kernel_end
        )
    new_image[PAGE_SIZE : PAGE_SIZE + len(compressed)] = compressed

    # Everything outside the header word and the kernel window must stay
    # identical: the OPDL table at 0x700000 and Image/DTB at 0x800000 are what
    # make this image bootable.
    kernel_region_end = max(old_kernel_end, new_kernel_end)
    if new_image[:8] != base[:8] or new_image[12:PAGE_SIZE] != base[12:PAGE_SIZE]:
        raise ValueError("internal error: header changed outside kernel_size")
    if new_image[kernel_region_end:] != base[kernel_region_end:]:
        raise ValueError("internal error: image changed outside the kernel window")
    if new_image[PAGE_SIZE:new_kernel_end] != compressed:
        raise ValueError("internal error: kernel payload was not written verbatim")
    if any(new_image[new_kernel_end:kernel_region_end]):
        raise ValueError("internal error: stale bytes after the kernel payload")

    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(new_image)

    # Round-trip the produced file instead of trusting the in-memory copy.
    verify = parse_boot(output_path.read_bytes(), str(output_path))
    verify_arena: bytes = verify["arena"]  # type: ignore[assignment]
    verify_fd = verify_arena[FD_OFFSET : FD_OFFSET + FD_SIZE]
    if verify_arena != bytes(arena):
        raise ValueError("round-trip arena differs from the composed arena")
    if verify_fd != fd:
        raise ValueError("round-trip FD differs from the requested FD")

    output_sha = sha256_file(output_path)
    manifest = {
        "base": str(base_path),
        "base_sha256": sha256_file(base_path),
        "fd": str(fd_path),
        "fd_sha256": sha256_file(fd_path),
        "fd_entry": hex(ARENA_BASE + FD_OFFSET + fd_entry(fd)),
        "wrapper_sha256": sha256_bytes(base_wrapper),
        "arena_bytes": len(arena),
        "output": str(output_path),
        "output_bytes": output_path.stat().st_size,
        "output_sha256": output_sha,
        "compressed_kernel_bytes": len(compressed),
        "layout": {
            "boot_header": "0x0000000",
            "kernel_gzip": "0x0001000",
            "opdl_table": "0x0700000",
            "linux_image": "0x0800000",
            "dtb": "0x3400000",
            "arena_load": hex(ARENA_BASE),
            "wrapper": f"0x{ARENA_BASE:08x}-0x{ARENA_BASE + WRAPPER_SIZE:08x}",
            "fd": (
                f"0x{ARENA_BASE + FD_OFFSET:08x}-"
                f"0x{ARENA_BASE + FD_OFFSET + FD_SIZE:08x}"
            ),
        },
    }
    manifest_path.write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )

    print(f"wrote {output_path} ({manifest['output_bytes']} bytes)")
    print(f"sha256 {output_sha}")
    print(f"wrote {manifest_path}")
    return manifest


def main() -> int:
    repo = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--base",
        type=Path,
        default=repo / "output/images/boot-r254-audit-fixes-clean-a.img",
        help="boot v4 image whose non-FD contents are preserved",
    )
    parser.add_argument(
        "--fd",
        type=Path,
        required=True,
        help="2 MiB SILICIUM_UEFI FD to place at 0x40200000",
    )
    parser.add_argument(
        "--output",
        type=Path,
        required=True,
        help="candidate 64 MiB boot image path",
    )
    parser.add_argument(
        "--manifest",
        type=Path,
        help="verification manifest path (default: <output>.json)",
    )
    args = parser.parse_args()

    try:
        package(args)
    except (FileNotFoundError, OSError, ValueError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
