#!/bin/sh
# Tell LK to enter the power-off charging (KPOC) UI on the next charger boot.
P=$(readlink -f /dev/disk/by-partlabel/oplusreserve1 2>/dev/null)
[ -b "$P" ] || exit 0
[ "$(dd if="$P" bs=1 skip=$((0x48a000)) count=12 2>/dev/null)" = "oplus_charge" ] || exit 0
# The staging file lives in a private mktemp file: this runs as root on the
# poweroff path, and a predictable /tmp name lets any local user pre-create a
# symlink and have root truncate or overwrite an arbitrary file (CWE-377).
TMP=$(mktemp "${TMPDIR:-/tmp}/opd-kpocflag.XXXXXX") || exit 0
trap 'rm -f "$TMP"' EXIT
printf "allow_kpoc" > "$TMP"
dd if=/dev/zero bs=1 count=2 >> "$TMP" 2>/dev/null
dd if="$TMP" of="$P" bs=1 seek=$((0x48a00e)) conv=notrunc 2>/dev/null
sync
exit 0
