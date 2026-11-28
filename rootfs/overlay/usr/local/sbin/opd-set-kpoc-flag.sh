#!/bin/sh
# Tell LK to enter the power-off charging (KPOC) UI on the next charger boot.
P=$(readlink -f /dev/disk/by-partlabel/oplusreserve1 2>/dev/null)
[ -b "$P" ] || exit 0
[ "$(dd if="$P" bs=1 skip=$((0x48a000)) count=12 2>/dev/null)" = "oplus_charge" ] || exit 0
printf "allow_kpoc" > /tmp/opd-kpocflag
dd if=/dev/zero bs=1 count=2 >> /tmp/opd-kpocflag 2>/dev/null
dd if=/tmp/opd-kpocflag of="$P" bs=1 seek=$((0x48a00e)) conv=notrunc 2>/dev/null
rm -f /tmp/opd-kpocflag
sync
exit 0
