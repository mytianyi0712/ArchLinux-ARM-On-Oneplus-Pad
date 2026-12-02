#!/bin/bash
# End the capture campaign and give the association doctor back its job.
# Keeps /var/log/opd-wifi-capture untouched.
set -eu
HOST=${OPD_HOST:-root@10.0.0.202}
SSH=(ssh -F /dev/null -i "$HOME/.ssh/opd2407_ed25519" -o BatchMode=yes -o ConnectTimeout=7 -o StrictHostKeyChecking=no "$HOST")
"${SSH[@]}" 'set -eu
systemctl stop opd-wifi-capture.service 2>/dev/null || true
systemctl disable opd-wifi-capture.service 2>/dev/null || true
rm -f /etc/opd-wifi-capture.campaign
rm -f /etc/modprobe.d/zz-opd-no-bt.conf
rm -f /etc/systemd/system/opd-wifi-doctor.service.d/10-campaign.conf
rmdir /etc/systemd/system/opd-wifi-doctor.service.d 2>/dev/null || true
systemctl disable opd-bt-after-wifi.service 2>/dev/null || true
rm -f /etc/systemd/system/opd-bt-after-wifi.service
rm -f /usr/local/sbin/opd-bt-after-wifi
rm -f /var/log/opd-bt-after-wifi.log
systemctl daemon-reload
systemctl enable opd-wifi-doctor.service
systemctl start opd-wifi-doctor.service 2>/dev/null || true
echo "campaign ended; Bluetooth modprobe blacklist removed; captures kept in /var/log/opd-wifi-capture"
'