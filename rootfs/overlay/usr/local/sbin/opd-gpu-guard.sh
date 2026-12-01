#!/bin/sh
# Boot-loop breaker for the GPU power-on path.
#
# The counter is incremented *before* the hazardous power-on.  It is cleared
# only by opd-gpu-verify.sh after panthor has really bound and exposed a render
# node.  A guard skip never clears the counter, so the protection stays sticky
# until an operator inspects the failure and removes the counter by hand.
#
# The increment is verified by reading it back (audit §16.1).  The old code
# ignored the write result, so on a read-only/full root the counter stayed at 0
# and the guard never engaged: the device powered the GPU and hard-hung again
# on every boot.
set -u

d=/var/lib/opd-gpu
mkdir -p "$d" 2>/dev/null || true

log() { logger -t opd-gpu "$*" 2>/dev/null || echo "opd-gpu: $*"; }

# `rm /var/lib/opd-gpu/boot-count` is the documented manual reset.  Treat a
# missing counter as that reset and clear the consecutive-miss counter too;
# otherwise an operator retry would power the GPU on once and immediately go
# sticky again because `unverified` still held the old count.
[ -e "$d/boot-count" ] || rm -f "$d/unverified" 2>/dev/null || true

n=$(cat "$d/boot-count" 2>/dev/null || echo 0)
case "$n" in
''|*[!0-9]*) n=0 ;;
esac

if [ "$n" -ge 2 ]; then
	log "skipping GPU start: boot-count=$n; inspect the previous boots, then 'rm $d/boot-count' to retry"
	exit 1
fi

n=$((n + 1))
if ! printf '%s\n' "$n" > "$d/boot-count.tmp" 2>/dev/null; then
	log "REFUSING GPU start: cannot write attempt counter $d/boot-count.tmp; leaving the GPU off instead of risking a boot loop"
	exit 1
fi
sync 2>/dev/null || true
if ! mv -f "$d/boot-count.tmp" "$d/boot-count" 2>/dev/null; then
	log "REFUSING GPU start: cannot install attempt counter $d/boot-count; leaving the GPU off"
	exit 1
fi
back=$(cat "$d/boot-count" 2>/dev/null || echo unknown)
if [ "$back" != "$n" ]; then
	log "REFUSING GPU start: attempt counter read back '$back', expected '$n'"
	exit 1
fi
log "GPU power-on attempt $n/2"
exit 0