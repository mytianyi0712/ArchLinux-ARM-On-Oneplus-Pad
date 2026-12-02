#!/bin/bash
# Install the production WiFi-before-BT dependency on a running device.
#
# A cold boot where btmtkbeif powered the shared connsys/A-die first failed
# ~17% of the time (send auth, no ACK, RX fine).  WiFi powering on first never
# failed.  The canonical config lives in the rootfs overlay; this script just
# pushes that exact file and removes older experiment units.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
CONF="$ROOT/rootfs/overlay/etc/modprobe.d/zz-opd-wifi-first.conf"
[ -f "$CONF" ] || { echo "missing $CONF" >&2; exit 1; }

HOST=${OPD_HOST:-root@10.0.0.202}
SSH=(ssh -F /dev/null -i "$HOME/.ssh/opd2407_ed25519" -o BatchMode=yes
	-o ConnectTimeout=7 -o StrictHostKeyChecking=no "$HOST")

"${SSH[@]}" 'set -eu
rm -f /etc/modprobe.d/zz-opd-no-bt.conf
systemctl disable opd-bt-after-wifi.service 2>/dev/null || true
rm -f /etc/systemd/system/opd-bt-after-wifi.service
rm -f /usr/local/sbin/opd-bt-after-wifi
systemctl daemon-reload
cat > /etc/modprobe.d/zz-opd-wifi-first.conf
cat /etc/modprobe.d/zz-opd-wifi-first.conf
echo "-- resolved dependency:"
modprobe --show-depends btmtkbeif 2>&1 | head -20
echo "wifi-first softdep installed"
' < "$CONF"
