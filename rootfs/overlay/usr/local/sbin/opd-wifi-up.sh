#!/bin/sh
# OPD2407 minimal WiFi bring-up: load the module chain, then let
# NetworkManager (connection profile "home") do the associating.
set -eu

FWDIR=/lib/firmware/mediatek/mt6897
FW=$FWDIR/WIFI

if [ ! -s "$FW" ]; then
	mkdir -p /run/opd-nvdata "$FWDIR"
	if mount -t ext4 -o ro /dev/disk/by-partlabel/nvdata /run/opd-nvdata; then
		cp /run/opd-nvdata/APCFG/APRDEB/WIFI "$FW"
		umount /run/opd-nvdata
	else
		echo "opd-wifi: cannot mount nvdata" >&2
		exit 1
	fi
fi

modprobe mt76
modprobe mt76-connac-lib
modprobe mt792x-lib
modprobe mt7921-common
modprobe mt7921soc

# The driver's probe is asynchronous: the firmware boot and ring setup take
# about 13 s, so wlan0 only appears after that. Wait for it instead of
# failing the whole unit on a too-early `ip link show`.
i=0
while [ ! -e /sys/class/net/wlan0 ] && [ "$i" -lt 30 ]; do
	sleep 1
	i=$((i + 1))
done

if [ ! -e /sys/class/net/wlan0 ]; then
	echo "opd-wifi: wlan0 did not appear after 30 s" >&2
	exit 1
fi

echo "opd-wifi: wlan0 present, NetworkManager takes over"