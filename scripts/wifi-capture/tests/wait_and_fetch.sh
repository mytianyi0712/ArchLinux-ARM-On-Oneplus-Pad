#!/bin/bash
# Wait for the OPD2407 to come back over SSH, fetch the capture tree, then print
# the newest failed boot next to the newest healthy one.
#
#   tests/wait_and_fetch.sh [max_minutes] [out_dir]
#
# The link to the tablet flaps while its WiFi is recovering, so a single tar can
# die mid-stream. Keep retrying until a complete INDEX is on disk.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
LOGROOT=${OPD_WIFI_CAPTURE_LOGS:-$ROOT/logs}
HOST=${OPD_HOST:-root@10.0.0.202}
SSH=(ssh -F /dev/null -i "$HOME/.ssh/opd2407_ed25519" -o BatchMode=yes
	-o ConnectTimeout=8 -o ServerAliveInterval=5 -o ServerAliveCountMax=3
	-o StrictHostKeyChecking=no "$HOST")
MAX=${1:-20}
OUT=${2:-$LOGROOT/handoff-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT"

sshx() { timeout 25 "${SSH[@]}" "$@" 2>/dev/null; }

# ---- 1. wait for a login that survives more than one command ----------------
i=0
while [ "$i" -lt $((MAX * 12)) ]; do
	if sshx 'cat /proc/sys/kernel/random/boot_id' >/dev/null &&
		sshx 'true' >/dev/null; then
		echo "device reachable after ~$((i * 5))s"
		break
	fi
	sleep 5
	i=$((i + 1))
done
if ! sshx 'true' >/dev/null; then
	echo "device still unreachable after ${MAX} min"
	exit 1
fi
sshx 'echo boot=$(cat /proc/sys/kernel/random/boot_id) uptime=$(cut -d. -f1 /proc/uptime)'

# collector writes its first snapshots within ~10s of the service starting
sleep 20

# ---- 2. fetch until a whole tree lands --------------------------------------
try=0
while [ "$try" -lt 12 ]; do
	try=$((try + 1))
	tmp="$OUT/.part"
	rm -rf "$tmp"; mkdir -p "$tmp"
	if timeout 240 "${SSH[@]}" \
		'tar -C /var/log/opd-wifi-capture -cf - . 2>/dev/null' |
		tar -C "$tmp" -xf - 2>/dev/null; then
		if [ -s "$tmp/INDEX" ] && ls "$tmp"/*/verdict >/dev/null 2>&1; then
			rm -rf "$OUT"/*/ "$OUT/INDEX"
			mv "$tmp"/* "$OUT"/ 2>/dev/null
			rm -rf "$tmp"
			echo "fetched $OUT (attempt $try)"
			break
		fi
	fi
	echo "fetch attempt $try incomplete, retrying in 20s"
	rm -rf "$tmp"
	sleep 20
done
[ -s "$OUT/INDEX" ] || { echo "could not fetch a complete tree into $OUT"; exit 1; }

echo "== index =="
cat "$OUT/INDEX"
echo "== verdicts =="
for d in "$OUT"/*/; do
	[ -d "$d" ] || continue
	echo "$(basename "$d") $(head -1 "$d/verdict" 2>/dev/null || echo none) $(sed -n 2p "$d/verdict" 2>/dev/null)"
done

fail=$(grep -l -E '^(failed|no_ip|no_wlan0)$' "$OUT"/*/verdict 2>/dev/null | head -1)
good=$(grep -l '^connected$' "$OUT"/*/verdict 2>/dev/null | tail -1)
if [ -n "${fail:-}" ]; then
	echo
	echo "================ FAILED vs HEALTHY ================"
	python3 "$ROOT/tests/summarize.py" \
		"$(dirname "$fail")" ${good:+"$(dirname "$good")"}
else
	echo "no failed verdict in the fetched set"
fi