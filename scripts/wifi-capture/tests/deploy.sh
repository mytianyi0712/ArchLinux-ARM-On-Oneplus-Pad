#!/bin/bash
# Deploy the read-only WiFi capture module to the OPD2407 and start a campaign.
# Reversible: tests/stop_campaign.sh removes the flag and the drop-in.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
HOST=${OPD_HOST:-root@10.0.0.202}
SSH=(ssh -F /dev/null -i "$HOME/.ssh/opd2407_ed25519" -o BatchMode=yes -o ConnectTimeout=7 -o StrictHostKeyChecking=no "$HOST")
TS=$(date +%Y%m%d-%H%M%S)
BACKUP=/root/opd-wifi-capture-backup-$TS.tar

chmod 0755 "$ROOT/rootfs/usr/local/sbin/opd-wifi-capture"
bash -n "$ROOT/rootfs/usr/local/sbin/opd-wifi-capture"

echo "== upload =="
tar -C "$ROOT/rootfs" -cf - . |
	"${SSH[@]}" 'rm -rf /tmp/opd-wifi-capture-new; mkdir -p /tmp/opd-wifi-capture-new; tar -C /tmp/opd-wifi-capture-new -xf -'

echo "== backup =="
"${SSH[@]}" "set -eu
b=$BACKUP
tar -C / -cf \"\$b\" \
	etc/systemd/system/opd-wifi-capture.service \
	etc/systemd/system/opd-wifi-doctor.service.d/10-campaign.conf \
	etc/opd-wifi-capture.campaign \
	usr/local/sbin/opd-wifi-capture 2>/dev/null || true
ls -l \"\$b\""

echo "== install =="
"${SSH[@]}" 'set -eu
src=/tmp/opd-wifi-capture-new
install -D -m 0755 "$src/usr/local/sbin/opd-wifi-capture" /usr/local/sbin/opd-wifi-capture
install -D -m 0644 "$src/etc/systemd/system/opd-wifi-capture.service" /etc/systemd/system/opd-wifi-capture.service
install -D -m 0644 "$src/etc/systemd/system/opd-wifi-doctor.service.d/10-campaign.conf" \
	/etc/systemd/system/opd-wifi-doctor.service.d/10-campaign.conf
mkdir -p /etc
: > /etc/opd-wifi-capture.campaign
systemctl daemon-reload
systemctl enable opd-wifi-capture.service
systemctl stop opd-wifi-doctor.service 2>/dev/null || true
mkdir -p /var/log/opd-wifi-capture
'

echo "== static checks =="
"${SSH[@]}" 'set -eu
bash -n /usr/local/sbin/opd-wifi-capture
systemd-analyze verify /etc/systemd/system/opd-wifi-capture.service 2>&1 || true
systemctl is-enabled opd-wifi-capture.service
systemctl is-enabled opd-wifi-doctor.service || true
test -e /etc/opd-wifi-capture.campaign && echo campaign-flag-present
'

echo "== smoke test (current boot) =="
"${SSH[@]}" 'set -u
systemctl start opd-wifi-capture.service
sleep 8
systemctl is-active opd-wifi-capture.service || true
d=/var/log/opd-wifi-capture/$(cat /proc/sys/kernel/random/boot_id)
ls -l "$d" 2>&1
echo "-- timeline"; cat "$d/timeline" 2>&1 | head -20
echo "-- verdict"; cat "$d/verdict" 2>&1
systemctl stop opd-wifi-capture.service 2>/dev/null || true
journalctl -u opd-wifi-capture.service -b --no-pager | tail -20
'

echo "== backup copy =="
mkdir -p "$ROOT/backups"
scp -F /dev/null -i "$HOME/.ssh/opd2407_ed25519" -o BatchMode=yes \
	-o StrictHostKeyChecking=no "$HOST:$BACKUP" "$ROOT/backups/" ||
	echo "warning: could not copy backup to host"

echo "deployed at $TS; backup on device: $BACKUP"