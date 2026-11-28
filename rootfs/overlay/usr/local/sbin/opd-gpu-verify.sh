#!/bin/sh
# Verify that panthor really bound and exposed a render node, then clear the
# boot-loop counter.  This is the only place that clears the counter.
set -u

d=/var/lib/opd-gpu
i=0
while [ "$i" -lt 150 ]; do
	for sys in /sys/class/drm/renderD*/device; do
		[ -e "$sys/driver" ] || continue
		drv=$(basename "$(readlink -f "$sys/driver" 2>/dev/null)" 2>/dev/null) || continue
		[ "$drv" = "panthor" ] || continue
		node=/dev/dri/$(basename "$(dirname "$sys")")
		[ -e "$node" ] || continue

		logger -t opd-gpu "panthor ready: $node (driver=$drv); clearing boot-count"
		printf '0\n' > "$d/boot-count.tmp" && mv -f "$d/boot-count.tmp" "$d/boot-count"
		sync
		exit 0
	done
	sleep 0.1
	i=$((i + 1))
done

logger -t opd-gpu "panthor not ready after 15 s; keeping boot-count=$(cat "$d/boot-count" 2>/dev/null)"
exit 1