#!/bin/bash
# Order experiment (2026-12-02): keep Bluetooth out of the cold-boot connsys
# bring-up so WiFi is the first user (first_power_on), then load btmtkbeif once
# wlan0 is associated, so BT joins as a second radio (add_radio).
#
# Reverse with tests/stop_campaign.sh (which also removes the blacklist).
set -euo pipefail

HOST=${OPD_HOST:-root@10.0.0.202}
SSH=(ssh -F /dev/null -i "$HOME/.ssh/opd2407_ed25519" -o BatchMode=yes -o ConnectTimeout=7 -o StrictHostKeyChecking=no "$HOST")

"${SSH[@]}" 'set -eu
cat > /etc/modprobe.d/zz-opd-no-bt.conf <<"EOF"
# OPD2407 experiment: keep BT out of the cold-boot connsys bring-up.
blacklist btmtkbeif
EOF
cat > /usr/local/sbin/opd-bt-after-wifi <<"EOF"
#!/bin/sh
# Wait for wlan0 to associate, then let BT join the shared connsys.
LOG=/var/log/opd-bt-after-wifi.log
i=0
while [ "$i" -lt 600 ]; do
	if /usr/bin/iw dev wlan0 link 2>/dev/null | grep -q "^Connected to"; then
		echo "$(date -Is) wlan0 associated, loading btmtkbeif" >>"$LOG"
		/sbin/modprobe btmtkbeif
		echo "$(date -Is) modprobe rc=$?" >>"$LOG"
		exit 0
	fi
	i=$((i + 1))
	sleep 0.5
done
echo "$(date -Is) gave up after 300s: wlan0 not associated, BT left off" >>"$LOG"
exit 0
EOF
chmod 0755 /usr/local/sbin/opd-bt-after-wifi
cat > /etc/systemd/system/opd-bt-after-wifi.service <<"EOF"
[Unit]
Description=Load Bluetooth after WiFi association (OPD2407 order experiment)
After=NetworkManager.service

[Service]
Type=simple
ExecStart=/usr/local/sbin/opd-bt-after-wifi

[Install]
WantedBy=multi-user.target
EOF
systemctl daemon-reload
systemd-analyze verify /etc/systemd/system/opd-bt-after-wifi.service 2>&1 || true
systemctl enable opd-bt-after-wifi.service
echo "installed: BT blacklisted at boot, opd-bt-after-wifi enabled"
'
