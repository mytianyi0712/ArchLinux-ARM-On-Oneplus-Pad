#!/bin/bash
# Fetch every capture directory from the device (all boots kept so far).
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
LOGROOT=${OPD_WIFI_CAPTURE_LOGS:-$ROOT/logs}
HOST=${OPD_HOST:-root@10.0.0.202}
OUT=${1:-$LOGROOT/fetch-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT"
ssh -F /dev/null -i "$HOME/.ssh/opd2407_ed25519" -o BatchMode=yes \
	-o ConnectTimeout=7 -o StrictHostKeyChecking=no "$HOST" \
	'tar -C /var/log/opd-wifi-capture -cf - . 2>/dev/null' |
	tar -C "$OUT" -xf - 2>/dev/null || true
echo "fetched to $OUT"
echo "== index =="
cat "$OUT/INDEX" 2>/dev/null || true
echo "== per-boot verdicts =="
for d in "$OUT"/*/; do
	[ -d "$d" ] || continue
	echo "$(basename "$d") $(head -1 "$d/verdict" 2>/dev/null || echo none) $(sed -n '2p' "$d/verdict" 2>/dev/null)"
done