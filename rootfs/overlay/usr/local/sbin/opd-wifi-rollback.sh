#!/bin/sh
# Read-only WiFi state snapshot.
#
# Association, authentication and DHCP failures are not module failures.  This
# script must never replace modules, touch a marker, sync and reboot the
# machine: doing that destroys the evidence and changes the software baseline
# while a network problem is being investigated.
set -u

LOG=/var/log/opd-wifi-state.log

# One snapshot per boot is small, but this file has no other rotation and the
# tablet is expected to run for months.  Bound it so a long-lived install
# cannot slowly fill the root filesystem (same class as the camera log).
if [ -f "$LOG" ] && [ "$(stat -c %s "$LOG" 2>/dev/null || echo 0)" -gt 1048576 ]; then
	mv -f "$LOG" "$LOG.1" 2>/dev/null || true
fi

{
	echo "---- $(date -Is) boot $(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
	echo "-- modules"
	lsmod | grep -E '^(mt7921|mt792x|mt76)' || true
	echo "-- firmware"
	dmesg | grep -E 'mt7921soc.*(firmware running|PHY action|WM firmware)' | tail -10
	echo "-- netdev"
	ip -4 addr show wlan0 2>&1
	echo "-- link"
	iw dev wlan0 link 2>&1
	echo "-- nm"
	nmcli -g GENERAL.STATE,GENERAL.CONNECTION device show wlan0 2>&1
} >>"$LOG" 2>&1

exit 0