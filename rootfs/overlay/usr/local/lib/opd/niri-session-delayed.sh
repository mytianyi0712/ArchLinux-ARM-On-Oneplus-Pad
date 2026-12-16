#!/bin/sh
# OPD2407: mediatek-drm (card1) sometimes fails to open when niri starts in the
# first seconds after boot (observed 2026-12-14 smoke test: open timeout, no
# DSI-1 output). Wait until 25 s after boot, then start. If the user logs in
# later than that, this is a no-op.
# 2026-12-14: greeter-launched session exited in ~1s with no niri journal
# entries. Log to /tmp, force the systemctl branch of niri-session (unset
# MANAGERPID/SYSTEMD_EXEC_PID/WAYLAND_DISPLAY leaked from the greeter), and
# retry while the greeter releases the seat/DRM.
exec >>/tmp/opd-niri-session.log 2>&1
set -x
echo "=== niri-session-delayed start $(date -Is) pid=$$ XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-unset} WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-unset} MANAGERPID=${MANAGERPID:-unset} SYSTEMD_EXEC_PID=${SYSTEMD_EXEC_PID:-unset}"
up=$(cut -d" " -f1 /proc/uptime 2>/dev/null || echo 99)
up=${up%%.*}
[ "$up" -lt 25 ] && sleep $((25 - up))
unset MANAGERPID SYSTEMD_EXEC_PID WAYLAND_DISPLAY
# Seed missing per-user desktop config (niri, fcitx5 pinyin, opd state,
# Noctalia config and the opd-tablet plugin) into this session's $HOME before
# niri starts anything; existing files are left alone.  No username is baked
# into the seed: it follows whichever account greetd logged in.
/usr/local/bin/opd-seed-user-config
i=1
while [ $i -le 15 ]; do
	echo "attempt $i $(date -Is)"
	/usr/bin/niri-session -l
	rc=$?
	echo "niri-session rc=$rc active=$(systemctl --user is-active niri.service 2>&1)"
	systemctl --user -q is-active niri.service && break
	i=$((i + 1))
	sleep 1
done
echo "=== niri-session-delayed exit $(date -Is)"
