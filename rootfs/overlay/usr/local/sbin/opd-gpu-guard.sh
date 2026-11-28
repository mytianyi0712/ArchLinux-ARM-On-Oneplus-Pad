#!/bin/sh
# Boot-loop breaker for the GPU power-on path.
#
# The counter is incremented *before* the hazardous power-on.  It is cleared
# only by opd-gpu-verify.sh after panthor has really bound and exposed a render
# node.  A guard skip never clears the counter, so the protection stays sticky
# until an operator inspects the failure and removes the counter by hand.
set -u

d=/var/lib/opd-gpu
mkdir -p "$d"

n=$(cat "$d/boot-count" 2>/dev/null || echo 0)
case "$n" in
''|*[!0-9]*) n=0 ;;
esac

if [ "$n" -ge 2 ]; then
	logger -t opd-gpu "skipping GPU start: boot-count=$n; inspect the previous boots, then 'rm $d/boot-count' to retry"
	exit 1
fi

n=$((n + 1))
printf '%s\n' "$n" > "$d/boot-count.tmp" && mv -f "$d/boot-count.tmp" "$d/boot-count"
sync
logger -t opd-gpu "GPU power-on attempt $n/2"
exit 0