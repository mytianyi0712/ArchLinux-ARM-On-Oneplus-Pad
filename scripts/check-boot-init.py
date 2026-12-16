#!/usr/bin/env python3
"""Verify that a boot image embeds the current initramfs/init.

The kernel Image contains the compressed initramfs, not just a copy on disk:
changing the script and repacking only the Image without rebuilding the
embedded archive silently boots the old init.  This check extracts the init
entry from the newc archive inside the gzip-compressed initramfs in the Image
and compares it with initramfs/init.
"""
import argparse
import hashlib
import struct
import sys
import zlib
from pathlib import Path

OPDL_OFF = 0x700000
OPDL_MAGIC = b"OPDL"
CPIO_MAGIC = b"070701"
CPIO_HDR = 110


def extract_init(image_path: Path):
    img = image_path.read_bytes()
    if img[OPDL_OFF:OPDL_OFF + 4] != OPDL_MAGIC:
        raise ValueError("missing OPDL descriptor at 0x700000")
    k_off, k_size = struct.unpack_from("<QQ", img, OPDL_OFF + 0x10)
    if k_off + k_size > len(img) or k_size == 0:
        raise ValueError("invalid kernel region in OPDL descriptor")
    kernel = img[k_off:k_off + k_size]

    # The Image may contain more than one gzip stream (the embedded initramfs
    # and other compressed blobs).  Try each one and keep only zlib streams
    # that decompress to a newc cpio archive.
    pos = 0
    inits = {}
    while True:
        pos = kernel.find(b"\x1f\x8b\x08", pos)
        if pos < 0:
            break
        try:
            d = zlib.decompressobj(16 + zlib.MAX_WBITS)
            out = d.decompress(kernel[pos:])
            if d.eof and out.startswith(CPIO_MAGIC):
                q = 0
                while q + CPIO_HDR <= len(out) and out[q:q + 6] == CPIO_MAGIC:
                    h = out[q:q + CPIO_HDR]
                    namesize = int(h[94:102], 16)
                    filesize = int(h[54:62], 16)
                    name = out[q + CPIO_HDR:q + CPIO_HDR + namesize - 1]
                    q = (q + CPIO_HDR + namesize + 3) & ~3
                    payload = out[q:q + filesize]
                    q = (q + filesize + 3) & ~3
                    if name in (b"init", b"./init"):
                        inits.setdefault(hashlib.sha256(payload).hexdigest(), len(payload))
                    if name == b"TRAILER!!!":
                        break
        except zlib.error:
            pass
        pos += 1

    if not inits:
        raise ValueError("no init entry found in embedded newc archive")
    if len(inits) != 1:
        raise ValueError("ambiguous embedded init entries: " + ", ".join(sorted(inits)))
    return next(iter(inits.items()))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("image", type=Path)
    ap.add_argument("--expected", type=Path,
                    default=Path(__file__).resolve().parent.parent / "initramfs" / "init")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    expected_data = args.expected.read_bytes()
    expected = hashlib.sha256(expected_data).hexdigest()
    try:
        got, size = extract_init(args.image)
    except (OSError, ValueError) as e:
        print(f"check-boot-init: {args.image}: {e}", file=sys.stderr)
        return 2
    if got != expected:
        print(f"check-boot-init: {args.image}: embedded init sha256 {got} ({size} bytes) "
              f"does not match {args.expected} ({expected})", file=sys.stderr)
        return 1
    if not args.quiet:
        print(f"{args.image}: init sha256 {got} matches {args.expected}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
