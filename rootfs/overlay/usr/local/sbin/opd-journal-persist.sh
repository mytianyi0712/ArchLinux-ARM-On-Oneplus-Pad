#!/bin/sh
# One-time helper: make /var/log/journal exist and restart journald so the
# journal becomes persistent on a device that is already running.
#
# Normally opd-journal-persist.service does this at boot; this script is for the
# first deployment on a live system (rsync + enable, no reboot yet).
set -u

mkdir -p /var/log/journal || { echo "cannot create /var/log/journal" >&2; exit 1; }
# journald refuses to keep a world-writable directory and silently drops to
# volatile storage, so pin the standard ownership/mode.
chown root:systemd-journal /var/log/journal 2>/dev/null || chown root:root /var/log/journal
chmod 2755 /var/log/journal
systemd-tmpfiles --create --prefix /var/log/journal 2>/dev/null || true

systemctl daemon-reload 2>/dev/null || true
systemctl enable opd-journal-persist.service 2>/dev/null || true
systemctl restart systemd-journald 2>/dev/null || true

# Show which storage mode journald ended up in.
journalctl --header 2>/dev/null | head -5 || true
systemctl show systemd-journald -p FragmentPath 2>/dev/null || true
echo "journal is persistent when /var/log/journal/journal/ exists:"
ls -ld /var/log/journal 2>/dev/null || true