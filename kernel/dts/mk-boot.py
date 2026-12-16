#!/usr/bin/env python3
"""Pack a new arm64 Image + DTB into an existing OPDL boot image.

Layout (offsets in the final boot.img):
  0x000000  Android boot v4 header + gzip UEFI payload (untouched)
  0x400000  OPDL tail (magic "OPDL") describing Image/DTB
  0x800000  arm64 Image
  0x3400000 DTB

Usage: mk-boot.py BASE.img IMAGE DTB OUT.img
"""
import struct
import sys

OPDL = 0x700000
IMG = 0x800000
DTB = 0x3400000
TAIL_END = 0x4000000
# Measured boot limit: 65,374 B boots, 65,410 B does not.  The UEFI 64 KiB
# check alone leaves no margin for firmware fixups; reject at the tested limit.
SAFE_DTB_MAX = 65376
DTB_MAX = SAFE_DTB_MAX


def main(base_path, image_path, dtb_path, out_path):
    base = bytearray(open(base_path, "rb").read())
    image = open(image_path, "rb").read()
    dtb = open(dtb_path, "rb").read()

    if len(base) != 0x4000000:
        raise SystemExit("unexpected boot image size: %#x" % len(base))
    if base[OPDL:OPDL + 4] != b"OPDL":
        raise SystemExit("no OPDL tail in %s" % base_path)
    if IMG + len(image) > DTB:
        raise SystemExit("Image too big: %#x bytes, max %#x"
                         % (len(image), DTB - IMG))
    if len(dtb) > DTB_MAX:
        raise SystemExit("DTB too big: %d bytes, max %d (safe limit)"
                         % (len(dtb), DTB_MAX))
    if DTB + len(dtb) > TAIL_END:
        raise SystemExit("DTB does not fit before the OPDL tail")

    base[IMG:IMG + len(image)] = image
    base[DTB:DTB + len(dtb)] = dtb

    struct.pack_into("<Q", base, OPDL + 0x10, IMG)
    struct.pack_into("<Q", base, OPDL + 0x18, len(image))
    struct.pack_into("<Q", base, OPDL + 0x20, DTB)
    struct.pack_into("<Q", base, OPDL + 0x28, len(dtb))

    open(out_path, "wb").write(base)
    print("image %d bytes (max %d), dtb %d bytes -> %s"
          % (len(image), DTB - IMG, len(dtb), out_path))


if __name__ == "__main__":
    main(*sys.argv[1:5])