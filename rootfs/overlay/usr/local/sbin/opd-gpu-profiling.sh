#!/bin/sh
# Enable panthor per-client profiling so ksystemstats can read GPU usage from
# /proc/<pid>/fdinfo ("drm-engine-panthor"). The sysfs attribute is created by
# the panthor driver when it binds, so this runs after `modprobe panthor`.
for f in /sys/class/drm/card*/device/profiling; do
    [ -e "$f" ] && echo 2 > "$f"
done
exit 0
