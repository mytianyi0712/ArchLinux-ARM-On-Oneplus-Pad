#!/usr/bin/env bash
# Flash a complete 64 MiB OPDL boot image to exactly one slot.
#
# Usage: ./scripts/flash-boot.sh IMAGE a|b [--both]
#
# Safety:
#   * The slot is mandatory.  The two slots carry different UEFI FDs, so a
#     single image must never be written to both by default (audit §3.2).
#     --both is accepted only for the old single-image r220 rollback variant
#     and must be requested explicitly.
#   * The image content is verified before anything is written (audit §15.1):
#     Android boot magic, OPDL table (magic/version/ranges), arm64 Image
#     ("ARMd" + PE machine 0xaa64) and DTB FDT magic.  The firmware-side
#     packager performs the same checks; a wrong file now fails here instead
#     of producing a 64 MiB "valid size" image that bricks a slot.
#   * It never touches misc/vbmeta/userdata.
set -euo pipefail

BOOT_SIZE=67108864          # 64 MiB
OPDL_OFFSET=$((0x700000))
DTB_LIMIT=$((0x10000))      # UEFI rejects DtbSize > 0x10000
DTB_SOFT_LIMIT=$((0xF000))  # 60 KiB: warn before the hard limit

IMG="${1:-}"
SLOT="${2:-}"
BOTH=0
for arg in "$@"; do
    [ "$arg" = "--both" ] && BOTH=1
done
FB="${FASTBOOT:-fastboot}"

[ -n "$IMG" ] && [ -f "$IMG" ] || { echo "usage: $0 IMAGE a|b [--both]" >&2; exit 2; }
case "$SLOT" in a|b) ;; *) echo "refusing: slot must be 'a' or 'b' (got '${SLOT}')" >&2; exit 2 ;; esac

# ------------------------------------------------------------------ helpers --
# Small read-only peeks at fixed offsets, no xxd/od dependency beyond od.
rd_le32() { od -An -tu4 -N4 -j "$1" "$IMG" | tr -d ' '; }
rd_le64() { od -An -tu8 -N8 -j "$1" "$IMG" | tr -d ' '; }
bytes_at() { dd if="$IMG" bs=1 skip="$1" count="$2" status=none 2>/dev/null; }

size=$(stat -c%s "$IMG")
[ "$size" -eq "$BOOT_SIZE" ] || {
    echo "refusing: $IMG is $size bytes, expected $BOOT_SIZE (64 MiB)" >&2
    exit 1
}

# 1) Android boot v4 header -- the UEFI payload lives here.
[ "$(bytes_at 0 8)" = "ANDROID!" ] || {
    echo "refusing: $IMG does not start with the Android boot 'ANDROID!' magic" >&2
    exit 1
}

# 1b) The first 4 MiB after the page header is a gzip stream that expands to
#     the 2 MiB gop65 loader + 2 MiB UEFI FD.  A truncated or non-gzip body is
#     exactly what leaves a slot unbootable while the sizes still look right.
[ "$(od -An -tx1 -N2 -j $((0x1000)) "$IMG" | tr -d ' \n')" = "1f8b" ] || {
    echo "refusing: no gzip stream at 0x1000 (the UEFI arena is missing)" >&2
    exit 1
}

# 1c) Decompress the arena and check the firmware volume the bootloader will
#     actually execute: 2 MiB gop65 loader + 2 MiB FD with a valid _FVH header
#     and header checksum.  A garbage arena still has a plausible size, so the
#     size/magic checks alone cannot catch it.
python3 - "$IMG" <<'PYCHECK' || { echo "refusing: UEFI arena failed validation" >&2; exit 1; }
import struct, sys, zlib
img = open(sys.argv[1], "rb").read()
klen = struct.unpack_from("<I", img, 8)[0]
obj = zlib.decompressobj(16 + zlib.MAX_WBITS)
try:
    arena = obj.decompress(img[0x1000:0x1000 + klen])
except Exception as exc:
    sys.exit("gzip arena does not decompress: %s" % exc)
if not obj.eof:
    sys.exit("gzip arena is truncated (header kernel_size=%d does not cover the stream)" % klen)
if len(arena) != 0x400000:
    sys.exit("arena expands to %#x bytes, expected 0x400000" % len(arena))
fd = arena[0x200000:]
if fd[40:44] != b"_FVH":
    sys.exit("no EFI_FIRMWARE_VOLUME_HEADER at arena+0x200000")
fvlen = struct.unpack_from("<Q", fd, 32)[0]
hdrlen = struct.unpack_from("<H", fd, 48)[0]
if fvlen != 0x200000 or hdrlen < 56 or hdrlen > 0x1000:
    sys.exit("FV header claims FvLength=%#x HeaderLength=%#x" % (fvlen, hdrlen))
if sum(struct.unpack_from("<%dH" % (hdrlen // 2), fd, 0)) & 0xFFFF != 0:
    sys.exit("FV header checksum is wrong")
print("arena ok: loader sha256 %s, FD _FVH FvLength 0x%x" %
      (__import__("hashlib").sha256(arena[:0x200000]).hexdigest()[:16], fvlen))
PYCHECK

# 2) OPDL table: magic, version, and the Image/DTB ranges must be sane and
#    inside the 64 MiB image.  These are the fields the firmware reads.
[ "$(bytes_at $OPDL_OFFSET 4)" = "OPDL" ] || {
    echo "refusing: no OPDL tail at 0x$(printf %x $OPDL_OFFSET)" >&2
    exit 1
}
opdl_ver=$(rd_le32 $((OPDL_OFFSET + 4)))
[ "$opdl_ver" = "1" ] || {
    echo "refusing: OPDL version is $opdl_ver, this tool writes/expects 1" >&2
    exit 1
}
h_size=$(rd_le64 $((OPDL_OFFSET + 0x08)))
# Same predicate as the firmware (CheckpointDxe/Checkpoint.c UfsBootLinux): a
# tail that passes here but fails there leaves a slot that never boots, so the
# host must reject every field the firmware rejects.
[ "$h_size" -ge 80 ] && [ "$h_size" -le 4096 ] || {
    echo "refusing: OPDL header size $h_size is outside 80..4096 (firmware rejects it)" >&2
    exit 1
}
k_off=$(rd_le64 $((OPDL_OFFSET + 0x10)))
k_size=$(rd_le64 $((OPDL_OFFSET + 0x18)))
d_off=$(rd_le64 $((OPDL_OFFSET + 0x20)))
d_size=$(rd_le64 $((OPDL_OFFSET + 0x28)))
[ "$k_off" -ge $OPDL_OFFSET ] && [ "$k_size" -gt 0 ] || {
    echo "refusing: OPDL kernel range is invalid (offset $k_off size $k_size)" >&2
    exit 1
}
[ $((k_off + k_size)) -le $BOOT_SIZE ] || {
    echo "refusing: OPDL kernel range runs past the end of the image" >&2
    exit 1
}
[ $((k_off & 0xFFF)) -eq 0 ] || {
    echo "refusing: OPDL kernel offset 0x$(printf %x "$k_off") is not page aligned" >&2
    exit 1
}
[ "$k_off" -ge $((0x800000)) ] || {
    echo "refusing: OPDL kernel offset 0x$(printf %x "$k_off") is below 0x800000 (it would sit inside the loader/OPDL table)" >&2
    exit 1
}
[ "$k_size" -le $((0x4000000)) ] || {
    echo "refusing: OPDL kernel size $k_size exceeds 0x4000000 (firmware rejects it)" >&2
    exit 1
}
[ "$d_off" -ge "$k_off" ] && [ "$d_size" -gt 0 ] || {
    echo "refusing: OPDL DTB range is invalid (offset $d_off size $d_size)" >&2
    exit 1
}
[ $((d_off + d_size)) -le $BOOT_SIZE ] || {
    echo "refusing: OPDL DTB range runs past the end of the image" >&2
    exit 1
}
[ $((d_off & 0xFFF)) -eq 0 ] || {
    echo "refusing: OPDL DTB offset 0x$(printf %x "$d_off") is not page aligned" >&2
    exit 1
}
[ $((k_off + k_size)) -le "$d_off" ] || {
    echo "refusing: kernel range ends at 0x$(printf %x $((k_off + k_size))), past the DTB at 0x$(printf %x "$d_off") (firmware rejects it)" >&2
    exit 1
}

# 3) arm64 Image: the Image header carries the "ARMd" magic at offset 0x38
#    and the PE machine type must be 0xaa64.  Check the packed range, not
#    the whole 64 MiB.
[ "$(bytes_at $((k_off + 0x38)) 4)" = "ARMd" ] || {
    echo "refusing: kernel payload at 0x$(printf %x "$k_off") has no arm64 'ARMd' magic" >&2
    exit 1
}
pe_off_bytes=$(od -An -tu4 -N4 -j $((k_off + 0x3C)) "$IMG" | tr -d ' ')
pe_abs=$((k_off + pe_off_bytes))
# Same decimal comparison trick as for the DTB magic: "PE\0\0" contains NULs.
pe_magic=$(od -An -tu1 -N4 -j "$pe_abs" "$IMG" | tr -s ' \n' ' ' | sed 's/^ //; s/ $//')
[ "$pe_magic" = "80 69 0 0" ] || {
    echo "refusing: kernel payload has no PE header at 0x$(printf %x "$pe_abs") (got '$pe_magic')" >&2
    exit 1
}
machine=$(od -An -tx2 -N2 -j $((pe_abs + 4)) "$IMG" | tr -d ' ')
[ "$machine" = "aa64" ] || {
    echo "refusing: kernel PE machine is 0x$machine, expected 0xaa64" >&2
    exit 1
}
# A truly empty region where the kernel should be still passes the three magic
# checks above only by luck; require a plausible minimum header size so a
# truncated/misplaced payload does not sail through.
[ "$k_size" -ge 64 ] || {
    echo "refusing: OPDL kernel size $k_size is implausibly small" >&2
    exit 1
}

# 4) DTB: FDT magic, and the 64 KiB ceiling the UEFI enforces.
#    od prints the four bytes as unsigned decimals (0xd0 0x0d 0xfe 0xed), which
#    is the only representation bash can compare reliably (the magic contains
#    bytes that cannot live in a shell string).
dtb_magic=$(od -An -tu1 -N4 -j "$d_off" "$IMG" | tr -s ' \n' ' ' | sed 's/^ //; s/ $//')
[ "$dtb_magic" = "208 13 254 237" ] || {
    echo "refusing: DTB at 0x$(printf %x "$d_off") has no FDT magic (got '$dtb_magic')" >&2
    exit 1
}
[ "$d_size" -le $DTB_LIMIT ] || {
    echo "refusing: DTB is $d_size bytes; UEFI rejects anything over $DTB_LIMIT (0x10000)" >&2
    exit 1
}
[ "$d_size" -le $DTB_SOFT_LIMIT ] || {
    echo "warning: DTB is $d_size bytes (limit $DTB_LIMIT); almost no room for more properties" >&2
}

if [ -n "${EXPECTED_SHA256:-}" ]; then
    got=$(sha256sum "$IMG" | awk '{print $1}')
    [ "$got" = "$EXPECTED_SHA256" ] || {
        echo "refusing: sha256 $got != $EXPECTED_SHA256" >&2
        exit 1
    }
fi

# ------------------------------------------------------------- device gate --
devices=$("$FB" devices 2>&1 || true)
[ -n "$devices" ] || {
    echo "refusing: no device in fastboot mode ('$FB devices' printed nothing)" >&2
    exit 1
}
echo "== current slot =="
# `fastboot getvar` prints "current-slot: a" on stdout and "(bootloader)
# current-slot: a" on stderr depending on the version, so keep both.
active=$("$FB" getvar current-slot 2>&1 | sed -n 's/.*current-slot: *\([ab]\).*/\1/p' | tail -1 || true)
echo "active slot: ${active:-unknown} (target $SLOT)"
# Rewriting the running slot is a flash operation with no A/B fallback: the
# bootloader still picks it, and a bad loader/FD region cannot be rolled back
# from the device.  The device-side opd-ota asks for --force here; the host
# script asks for OPD_FORCE_ACTIVE=1.
if [ -n "$active" ] && [ "$active" = "$SLOT" ] && [ "${OPD_FORCE_ACTIVE:-0}" != "1" ]; then
    echo "refusing: slot $SLOT is the running slot." >&2
    echo "  Write the other slot, reboot into it, then write $SLOT; or set" >&2
    echo "  OPD_FORCE_ACTIVE=1 if you really are outside the running system." >&2
    exit 1
fi

echo "image: $IMG ($size bytes)"
sha256sum "$IMG"

# --both is only for the r220 single-image rollback: the boot FD in both slots
# must match and the Image/DTB must be byte-identical.  Refuse it for anything
# else, because writing an a-variant into boot_b silently replaces b's UEFI.
if [ "$BOTH" = 1 ]; then
    echo "refusing to use --both without OPD_ROLLBACK=1: the slots carry different UEFI FDs." >&2
    echo "  Flashing one image to both slots is only correct for the legacy r220 rollback." >&2
    echo "  Set OPD_ROLLBACK=1 to override if this really is that image." >&2
    [ "${OPD_ROLLBACK:-0}" = "1" ] || exit 1
    echo "== both slots -- legacy rollback image =="
    "$FB" flash boot_a "$IMG"
    "$FB" flash boot_b "$IMG"
else
    echo "== target slot $SLOT =="
    "$FB" flash "boot_$SLOT" "$IMG"
fi

echo "done. reboot with: $FB reboot"
echo "do NOT use 'fastboot reboot recovery'"