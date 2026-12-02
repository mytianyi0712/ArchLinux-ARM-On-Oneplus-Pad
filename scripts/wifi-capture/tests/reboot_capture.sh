#!/bin/bash
# Reboot the OPD2407 until one boot shows the WiFi failure, fetching every
# boot's capture directory as it comes.  Stops at the first failing boot and
# leaves the device exactly in that state (no doctor, no reload, no reboot).
#
#   tests/reboot_capture.sh [max_cycles] [wait_seconds]
#
# RM_CAL=1 deletes /lib/firmware/mediatek/mt6897/opd-wifi-cal.bin before each
# reboot, so every round exercises the first-boot full calibration path (the
# doctor is disabled during a campaign, so nothing re-saves it).
#
# Verdicts from the capture collector:
#   connected  - wlan0 associated and had an IPv4 address
#   failed     - mac80211 reported "authentication ... timed out"
#   no_ip      - associated but no IPv4 for 60 s
#   no_wlan0   - no netdev after 60 s
#   pending    - neither, after the wait (reported as unknown)
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
LOGROOT=${OPD_WIFI_CAPTURE_LOGS:-$ROOT/logs}
HOST=${OPD_HOST:-root@10.0.0.202}
SSH=(ssh -F /dev/null -i "$HOME/.ssh/opd2407_ed25519" -o BatchMode=yes -o ConnectTimeout=7 -o StrictHostKeyChecking=no "$HOST")
MAX=${1:-25}
WAIT=${2:-300}
RM_CAL=${RM_CAL:-0}
OUT=$LOGROOT/capture-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT"

sshx() { timeout 30 "${SSH[@]}" "$@" 2>/dev/null; }
fetch_boot() {
	local boot=$1
	mkdir -p "$OUT/$boot"
	timeout 120 "${SSH[@]}" "tar -C /var/log/opd-wifi-capture -cf - '$boot' 2>/dev/null" |
		tar -C "$OUT" -xf - 2>/dev/null || true
}

prev=$(sshx 'cat /proc/sys/kernel/random/boot_id' || true)
if [ -z "${prev:-}" ]; then
	echo "cannot reach device before the test" >&2
	exit 1
fi
echo "start boot=$prev cycles=$MAX out=$OUT rm_cal=$RM_CAL"

for n in $(seq 1 "$MAX"); do
	echo "===== cycle $n / $MAX ====="

	if [ "$RM_CAL" = 1 ]; then
		sshx 'rm -f /lib/firmware/mediatek/mt6897/opd-wifi-cal.bin; sync' >/dev/null 2>&1 || true
	fi
	sshx 'sync; systemctl reboot -i' >/dev/null 2>&1 || true

	boot=""
	for _ in $(seq 1 100); do
		sleep 3
		cur=$(sshx 'cat /proc/sys/kernel/random/boot_id' || true)
		if [ -n "${cur:-}" ] && [ "$cur" != "$prev" ]; then
			boot=$cur
			break
		fi
	done
	if [ -z "$boot" ]; then
		echo "cycle $n: device did not return over SSH" | tee "$OUT/run.log"
		exit 1
	fi
	prev=$boot
	echo "cycle $n: boot $boot"

	v=pending
	t=0
	while [ "$t" -lt "$WAIT" ]; do
		v=$(sshx "head -1 /var/log/opd-wifi-capture/$boot/verdict 2>/dev/null" || true)
		case "$v" in
		failed|no_ip|no_wlan0|connected) break ;;
		esac
		sleep 5
		t=$((t + 5))
	done
	[ -z "${v:-}" ] && v=pending

	# give the collector its final journal dump
	sleep 6
	fetch_boot "$boot"
	echo "$(date -Is) cycle=$n boot=$boot verdict=$v" | tee -a "$OUT/run.log"

	case "$v" in
	failed|no_ip|no_wlan0)
		echo "STOP: WiFi failure captured on boot $boot"
		echo "capture: $OUT/$boot"
		echo "device left in the failing state"
		exit 0
		;;
	pending)
		echo "STOP: verdict still pending on boot $boot (NM did not try); inspect"
		echo "capture: $OUT/$boot"
		exit 2
		;;
	esac
done

echo "no failure in $MAX cycles; captures in $OUT"
exit 3