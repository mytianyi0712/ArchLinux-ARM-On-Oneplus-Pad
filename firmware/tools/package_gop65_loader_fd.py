#!/usr/bin/env python3
"""Replace only the FD inside the known-good gop65 loader arena.

This is a host-only packager. It does not invoke adb or fastboot.

With --keep-tail the source may be a live OPDL slot image: the region from
0x700000 (OPDL table + Image + DTB) is carried over byte for byte instead of
being required to be zero, so an FD refresh does not disturb the kernel payload.
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import struct
from pathlib import Path


PAGE = 4096
BOOT_SIZE = 67_108_864
ARENA_SIZE = 0x400000
FD_OFFSET = 0x200000
FD_SIZE = 0x200000


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def parse_header(page: bytes) -> dict[str, int]:
    if len(page) != PAGE or page[:8] != b"ANDROID!":
        raise ValueError("not an Android boot v4 header page")
    kernel_size, ramdisk_size, _, header_size = struct.unpack_from("<4I", page, 8)
    if struct.unpack_from("<I", page, 40)[0] != 4 or header_size != 1584:
        raise ValueError("source is not an Android boot v4 image")
    if ramdisk_size != 0:
        raise ValueError("gop65 source unexpectedly has a ramdisk")
    if struct.unpack_from("<I", page, 1580)[0] != 0:
        raise ValueError("gop65 source unexpectedly has a boot signature")
    return {"kernel_size": kernel_size, "ramdisk_size": ramdisk_size, "header_size": header_size}


def validate_fd(fd: bytes) -> None:
    if len(fd) != FD_SIZE or fd[40:44] != b"_FVH":
        raise ValueError("replacement FD is not a 2 MiB firmware volume")
    header_length = struct.unpack_from("<H", fd, 48)[0]
    if header_length == 0 or header_length > len(fd) or header_length % 2:
        raise ValueError("invalid firmware-volume header length")
    words = struct.unpack_from("<" + "H" * (header_length // 2), fd, 0)
    if sum(words) & 0xFFFF:
        raise ValueError("replacement FD header checksum is invalid")


OPDL_OFFSET = 0x700000


def package(source: Path, reference_fd_path: Path, fd_path: Path, output: Path, manifest: Path,
            keep_tail: bool = False) -> None:
    source_bytes = source.read_bytes()
    if len(source_bytes) != BOOT_SIZE:
        raise ValueError(f"source boot image is {len(source_bytes)} bytes, expected {BOOT_SIZE}")
    source_header = parse_header(source_bytes[:PAGE])
    source_payload = source_bytes[PAGE : PAGE + source_header["kernel_size"]]
    arena = gzip.decompress(source_payload)
    if len(arena) != ARENA_SIZE:
        raise ValueError(f"gop65 arena expands to {len(arena):#x}, expected {ARENA_SIZE:#x}")
    if keep_tail:
        if source_bytes[OPDL_OFFSET:OPDL_OFFSET + 4] != b"OPDL" or \
                struct.unpack_from("<I", source_bytes, OPDL_OFFSET + 4)[0] != 1:
            raise ValueError("--keep-tail needs an OPDL v1 tail at 0x700000")
    elif source_bytes[PAGE + source_header["kernel_size"] :].strip(b"\0"):
        raise ValueError("source contains non-zero bytes after the aligned kernel payload"
                         " (pass --keep-tail for a live OPDL slot image)")

    replacement_fd = fd_path.read_bytes()
    validate_fd(replacement_fd)
    old_loader = arena[:FD_OFFSET]
    old_fd = arena[FD_OFFSET : FD_OFFSET + FD_SIZE]
    reference_fd = reference_fd_path.read_bytes()
    if old_fd != reference_fd and not keep_tail:
        # --keep-tail repacks a live slot whose FD may already be a rebuild; the
        # loader prefix hash below is the invariant that still has to hold.
        raise ValueError("gop65 arena FD does not match its archived FD")
    resolved_inputs = {source.resolve(), reference_fd_path.resolve(), fd_path.resolve()}
    resolved_outputs = {output.resolve(), manifest.resolve()}
    if len(resolved_outputs) != 2 or resolved_inputs & resolved_outputs:
        raise ValueError("output and manifest must be distinct from each other and all inputs")
    if not source.resolve().is_file() or not reference_fd_path.resolve().is_file() or not fd_path.resolve().is_file():
        raise FileNotFoundError("one or more input files do not exist")

    candidate_arena = old_loader + replacement_fd
    if len(candidate_arena) != ARENA_SIZE:
        raise AssertionError("candidate arena size changed")
    compressed = gzip.compress(candidate_arena, compresslevel=9, mtime=0)
    if gzip.decompress(compressed) != candidate_arena:
        raise AssertionError("gzip round-trip failed")
    if candidate_arena[:FD_OFFSET] != arena[:FD_OFFSET]:
        raise AssertionError("loader prefix changed")

    candidate_header = bytearray(source_bytes[:PAGE])
    struct.pack_into("<I", candidate_header, 8, len(compressed))
    body_end = PAGE + ((len(compressed) + PAGE - 1) // PAGE) * PAGE
    if body_end > BOOT_SIZE:
        raise ValueError("compressed candidate exceeds boot partition")
    candidate = bytes(candidate_header) + compressed
    candidate += bytes(body_end - len(candidate))
    if keep_tail:
        if body_end > OPDL_OFFSET:
            raise ValueError("compressed candidate overruns the OPDL tail")
        candidate += bytes(OPDL_OFFSET - len(candidate))
        candidate += source_bytes[OPDL_OFFSET:]
    candidate += bytes(BOOT_SIZE - len(candidate))
    if len(candidate) != BOOT_SIZE:
        raise ValueError("candidate is not %d bytes" % BOOT_SIZE)
    if keep_tail and candidate[OPDL_OFFSET:] != source_bytes[OPDL_OFFSET:]:
        raise AssertionError("OPDL tail changed")
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(candidate)

    record = {
        "source": str(source),
        "source_sha256": sha256(source_bytes),
        "source_kernel_size": source_header["kernel_size"],
        "arena_bytes": ARENA_SIZE,
        "arena_sha256": sha256(arena),
        "loader_prefix_bytes": FD_OFFSET,
        "loader_prefix_sha256": sha256(old_loader),
        "archived_fd_sha256": sha256(old_fd),
        "archived_fd_reference": str(reference_fd_path),
        "archived_fd_reference_sha256": sha256(reference_fd),
        "replacement_fd": str(fd_path),
        "replacement_fd_sha256": sha256(replacement_fd),
        "compressed_kernel_bytes": len(compressed),
        "compressed_kernel_sha256": sha256(compressed),
        "output": str(output),
        "output_sha256": sha256(candidate),
        "verified": {
            "android_boot_v4": True,
            "arena_gzip_roundtrip": True,
            "loader_prefix_unchanged": True,
            "opdl_tail_preserved": bool(keep_tail),
            "fd_offset": hex(FD_OFFSET),
            "fd_size": hex(FD_SIZE),
            "phone_write_or_reboot": False,
        },
    }
    manifest.parent.mkdir(parents=True, exist_ok=True)
    manifest.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(record, indent=2))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--reference-fd", type=Path, required=True)
    parser.add_argument("--fd", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--keep-tail", action="store_true",
                        help="source is a live OPDL slot image; carry 0x700000+ over")
    args = parser.parse_args()
    package(args.source, args.reference_fd, args.fd, args.output, args.manifest,
            keep_tail=args.keep_tail)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
