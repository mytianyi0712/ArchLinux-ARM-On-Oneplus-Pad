#!/bin/sh
# Only drop the software-rendering override when a panthor render node exists.
# Identify the driver through sysfs instead of assuming /dev/dri/renderD128.
set -u

ok=0
i=0
while [ "$i" -lt 50 ]; do
	for sys in /sys/class/drm/renderD*/device; do
		[ -e "$sys/driver" ] || continue
		drv=$(basename "$(readlink -f "$sys/driver" 2>/dev/null)" 2>/dev/null) || continue
		[ "$drv" = "panthor" ] || continue
		node=/dev/dri/$(basename "$(dirname "$sys")")
		[ -e "$node" ] || continue
		ok=1
		break 2
	done
	sleep 0.1
	i=$((i + 1))
done

if [ "$ok" -ne 1 ]; then
	logger -t opd-gpu "no panthor render node, keeping software rendering"
	for kv in "LIBGL_ALWAYS_SOFTWARE=1" "GALLIUM_DRIVER=llvmpipe"; do
		k=${kv%%=*}
		grep -q "^$k=" /etc/environment || echo "$kv" >> /etc/environment
	done
	exit 0
fi

sed -i -e "/^LIBGL_ALWAYS_SOFTWARE=/d" -e "/^GALLIUM_DRIVER=/d" /etc/environment
for kv in "MUTTER_DEBUG_USE_FBOS=1" "MUTTER_DEBUG_SEND_KMS_MODIFIERS=0"; do
	k=${kv%%=*}
	grep -q "^$k=" /etc/environment || echo "$kv" >> /etc/environment
done
exit 0