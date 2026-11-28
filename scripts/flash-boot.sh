#!/usr/bin/env bash
# Flash a complete 64 MiB OPDL boot image to one or both slots.
#
# Usage: ./scripts/flash-boot.sh IMAGE [a|b|both]
#
# Safety: verifies the image size, prints the device slot, and refuses to
# continue unless FASTBOOT is present. It never touches misc/vbmeta/userdata.
set -euo pipefail
IMG="${1:-}"
SLOT="${2:-both}"
FB="${FASTBOOT:-fastboot}"

[ -n "$IMG" ] && [ -f "$IMG" ] || { echo "usage: $0 IMAGE [a|b|both]" >&2; exit 2; }
case "$SLOT" in a|b|both) ;; *) echo "slot must be a, b or both" >&2; exit 2 ;; esac

size=$(stat -c%s "$IMG")
[ "$size" -eq 67108864 ] || {
    echo "refusing: $IMG is $size bytes, expected 67108864 (64 MiB)" >&2
    exit 1
}
if [ -n "${EXPECTED_SHA256:-}" ]; then
    got=$(sha256sum "$IMG" | awk '{print $1}')
    [ "$got" = "$EXPECTED_SHA256" ] || {
        echo "refusing: sha256 $got != $EXPECTED_SHA256" >&2
        exit 1
    }
fi

"$FB" devices
echo "== current slot =="
"$FB" getvar current-slot 2>&1 | tail -1 || true

echo "image: $IMG"
sha256sum "$IMG"

case "$SLOT" in
    a) "$FB" flash boot_a "$IMG" ;;
    b) "$FB" flash boot_b "$IMG" ;;
    both)
        "$FB" flash boot_a "$IMG"
        "$FB" flash boot_b "$IMG"
        ;;
esac

echo "done. reboot with: $FB reboot"
echo "do NOT use 'fastboot reboot recovery'"
