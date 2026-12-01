#!/bin/sh
# Verify that panthor bound and exposed a render node, then maintain the
# boot-loop guard counters.
#
# Two problems in the original 15 s / 150-loop version (audit §16.1):
#   * panthor's probe takes about 13 s here, so the window was far too tight;
#   * a boot that reached userspace without a render node consumed the whole
#     two-attempt budget and the third boot skipped the GPU *permanently*,
#     with no way back short of deleting the counter by hand.
#
# The guard exists to break a boot loop caused by the GPU power-on hard-hanging
# the SoC; such a hang never reaches this script.  So when the boot does reach
# userspace but panthor has not bound, the power-on was safe: clear the guard
# counter to retry next boot, and only make it sticky after several consecutive
# unverified boots (tracked separately, and reset by any successful bind).
#
# Runs as ExecStartPost of a unit that is Before=display-manager, so the wait is
# deliberately short: 30 s (probe ~13 s + margin), never minutes.
set -u

d=/var/lib/opd-gpu
WIN_TENTHS=${OPD_GPU_VERIFY_TENTHS:-300}   # 30 s main window
STICKY_AFTER=3                              # unverified boots before skipping
log() { logger -t opd-gpu "$*" 2>/dev/null || echo "opd-gpu: $*"; }

find_panthor() {
	for sys in /sys/class/drm/renderD*/device; do
		[ -e "$sys/driver" ] || continue
		drv=$(basename "$(readlink -f "$sys/driver" 2>/dev/null)" 2>/dev/null) || continue
		[ "$drv" = "panthor" ] || continue
		node=/dev/dri/$(basename "$(dirname "$sys")")
		[ -e "$node" ] || continue
		echo "$node $drv"
		return 0
	done
	return 1
}

# Write a counter and read it back; non-zero when the value did not stick
# (read-only root, full disk, ...).
set_counter() {
	# $1 = path, $2 = value
	printf '%s\n' "$2" > "$1.tmp" 2>/dev/null || return 1
	sync 2>/dev/null || true
	mv -f "$1.tmp" "$1" 2>/dev/null || return 1
	[ "$(cat "$1" 2>/dev/null)" = "$2" ] || return 1
	return 0
}

clear_counters() {
	if set_counter "$d/boot-count" 0 && set_counter "$d/unverified" 0; then
		return 0
	fi
	log "could not clear $d/boot-count; next boot may skip the GPU (rm it by hand)"
	return 1
}

i=0
while [ "$i" -lt "$WIN_TENTHS" ]; do
	if got=$(find_panthor); then
		log "panthor ready: ${got%% *} (driver=${got##* }); clearing boot-count"
		clear_counters
		exit 0
	fi
	sleep 0.1
	i=$((i + 1))
done

# Not bound.  The boot still reached userspace, so the GPU power-on did not
# wedge the SoC.  Track the miss separately from the guard counter.
u=$(cat "$d/unverified" 2>/dev/null || echo 0)
case "$u" in ''|*[!0-9]*) u=0 ;; esac
u=$((u + 1))
if ! set_counter "$d/unverified" "$u"; then
	log "panthor not ready after $((WIN_TENTHS / 10)) s; cannot persist the miss counter, leaving boot-count=$(cat "$d/boot-count" 2>/dev/null) sticky"
	exit 1
fi

if [ "$u" -ge "$STICKY_AFTER" ]; then
	# Make the skip real: the guard skips at boot-count>=2.  The previous
	# version only logged and left boot-count at 0, so the GPU powered on
	# again on the next boot and the "sticky" state never engaged.
	if set_counter "$d/boot-count" 2; then
		log "panthor not ready after $((WIN_TENTHS / 10)) s ($u/$STICKY_AFTER unverified boots); boot-count=2 so the next boot skips the GPU (rm $d/boot-count to retry)"
		exit 1
	fi
	log "panthor not ready after $((WIN_TENTHS / 10)) s ($u/$STICKY_AFTER unverified boots); could not persist the skip, next boot may retry the GPU"
	exit 1
fi

# Safe to retry: clear the guard counter, keep the miss count.
if set_counter "$d/boot-count" 0; then
	log "panthor not ready after $((WIN_TENTHS / 10)) s but the boot was safe (no hang); cleared boot-count to retry next boot ($u/$STICKY_AFTER)"
	exit 0
fi
log "panthor not ready after $((WIN_TENTHS / 10)) s; could not clear boot-count"
exit 1