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


def main(base_path, image_path, dtb_path, out_path):
    base = bytearray(open(base_path, "rb").read())
    image = open(image_path, "rb").read()
    dtb = open(dtb_path, "rb").read()

    assert len(base) == 0x4000000, "unexpected boot image size"
    assert base[OPDL:OPDL + 4] == b"OPDL", "no OPDL tail"
    assert IMG + len(image) <= DTB, (
        "Image too big: %#x bytes, max %#x" % (len(image), DTB - IMG))
    assert DTB + len(dtb) <= TAIL_END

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