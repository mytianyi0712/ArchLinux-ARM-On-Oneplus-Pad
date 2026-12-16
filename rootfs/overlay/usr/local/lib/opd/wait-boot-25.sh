#!/bin/sh
# OPD2407: wait until 25 s after boot before the display manager touches DRM.
# Early-boot opens of /dev/dri/card1 (mediatek-drm) can time out (observed
# 2026-12-14 with niri under plasmalogin autologin); the greeter compositor
# would hit the same race. No-op when invoked later than 25 s after boot.
up=$(cut -d" " -f1 /proc/uptime 2>/dev/null || echo 99)
up=${up%%.*}
[ "$up" -lt 25 ] && sleep $((25 - up))
