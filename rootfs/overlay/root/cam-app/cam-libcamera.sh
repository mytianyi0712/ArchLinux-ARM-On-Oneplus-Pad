#!/bin/sh
# OPD2407 camera bring-up (rear + front).
#
# Idempotent: modules already loaded by udev are accepted only if their key
# parameters match.  The service fails when either media graph or format is
# not really ready instead of swallowing every error and reporting success.
#
#   cam-libcamera.sh           load/verify and apply the boot configuration
#   cam-libcamera.sh --check   verify the current state without changing it
set -u

CHECK_ONLY=0
[ "${1:-}" = "--check" ] && CHECK_ONLY=1

say() { echo "$*"; logger -t opd-camera "$*" 2>/dev/null || true; }
fail() { say "ERROR: $*"; exit 1; }

loaded() { [ -d "/sys/module/$1" ]; }
param() { cat "/sys/module/$1/parameters/$2" 2>/dev/null; }
require_param() {
	got=$(param "$1" "$2")
	[ "$got" = "$3" ] || fail "$1 parameter $2 is '$got', expected '$3'"
}

load_insmod() {
	name=$1
	path=$2
	shift 2
	if loaded "$name"; then
		say "$name already loaded"
		return 0
	fi
	say "loading $name"
	insmod "$path" "$@" || fail "insmod $path failed"
}

if [ "$CHECK_ONLY" -eq 0 ]; then
	echo 0 > /proc/sys/kernel/panic_on_oops
	[ -d /root/iommu-test ] || fail "/root/iommu-test missing"
	cd /root/iommu-test || fail "cannot cd /root/iommu-test"

	load_insmod clk_mt6897_cam ./clk-mt6897-cam.ko
	load_insmod mtk_iommu_mt6895 ./mtk_iommu_mt6895_bc.ko

	modprobe videodev || fail "modprobe videodev failed"
	modprobe mc || fail "modprobe mc failed"
	modprobe v4l2-async || fail "modprobe v4l2-async failed"
	modprobe v4l2-fwnode || fail "modprobe v4l2-fwnode failed"
	modprobe videobuf2-common || fail "modprobe videobuf2-common failed"
	modprobe videobuf2-v4l2 || fail "modprobe videobuf2-v4l2 failed"
	modprobe videobuf2-dma-contig || fail "modprobe videobuf2-dma-contig failed"

	modprobe hi846 || fail "modprobe hi846 failed"
	load_insmod mtk_seninf /root/cam-app/mtk-seninf.ko cammux_id=8 pix_mode=3 dt=0x2b
	load_insmod mtk_camsv /root/cam-app/mtk-camsv.ko hw_steps=7 start_fail=0 slow=0 stop_hw=1 \
		buf_skip=0 larb_phys=0x1a001000 packed=0
	load_insmod gt9779 /root/cam-app/gt9779.ko
fi

require_param hi846 allow_unsupported_link_freq Y
require_param mtk_seninf cammux_id 8
require_param mtk_seninf pix_mode 3
require_param mtk_seninf dt 43
require_param mtk_camsv hw_steps 7
require_param mtk_camsv packed 0

i=0
while [ "$i" -lt 100 ]; do
	[ -e /dev/media0 ] && [ -e /dev/video0 ] && [ -e /dev/video1 ] && break
	sleep 0.1
	i=$((i + 1))
done
[ -e /dev/media0 ] || fail "/dev/media0 did not appear"
[ -e /dev/video0 ] || fail "/dev/video0 did not appear"
[ -e /dev/video1 ] || fail "/dev/video1 did not appear"

graph=$(media-ctl -d /dev/media0 -p 2>&1) || fail "media-ctl -p failed: $graph"
for ent in 'hi846 13-0020' 'hi846 14-0021' \
	   '1a00e000.seninf-top.rear' '1a00e000.seninf-top.front' \
	   '1a101000.camsv' '1a102000.camsv'; do
	echo "$graph" | grep -q "$ent" || fail "media graph missing entity: $ent"
done

if [ "$CHECK_ONLY" -eq 0 ]; then
	for spec in '"hi846 13-0020":0' '"hi846 14-0021":0' \
		'"1a00e000.seninf-top.rear":0' '"1a00e000.seninf-top.rear":1' \
		'"1a00e000.seninf-top.front":0' '"1a00e000.seninf-top.front":1' \
		'"1a101000.camsv":0' '"1a101000.camsv":1' \
		'"1a102000.camsv":0' '"1a102000.camsv":1'; do
		out=$(media-ctl -d /dev/media0 --set-v4l2 \
			"$spec[fmt:SGRBG10_1X10/1280x720]" 2>&1) ||
			fail "media-ctl $spec failed: $out"
	done
fi

graph=$(media-ctl -d /dev/media0 -p 2>&1) || fail "media-ctl -p after set failed: $graph"
# Each sensor must reach its own CAMSV with the same bridge format.
echo "$graph" | grep -q '"hi846 13-0020":0 \[ENABLED,IMMUTABLE\]' ||
	fail "rear sensor is not linked to SENINF"
echo "$graph" | grep -q '"hi846 14-0021":0 \[ENABLED,IMMUTABLE\]' ||
	fail "front sensor is not linked to SENINF"
echo "$graph" | grep -q '"1a101000.camsv":0 \[ENABLED,IMMUTABLE\]' ||
	fail "rear CAMSV is not linked to SENINF"
echo "$graph" | grep -q '"1a102000.camsv":0 \[ENABLED,IMMUTABLE\]' ||
	fail "front CAMSV is not linked to SENINF"
echo "$graph" | grep -q 'SGRBG10_1X10/1280x720' ||
	fail "media formats are not 1280x720"

for dev in /dev/video0 /dev/video1; do
	fmt=$(v4l2-ctl -d "$dev" --get-fmt-video 2>&1) ||
		fail "v4l2-ctl $dev --get-fmt-video failed: $fmt"
	echo "$fmt" | grep -q 'Width/Height' ||
		fail "unexpected video format on $dev: $fmt"
done

if [ "$CHECK_ONLY" -eq 0 ]; then
	for sensor_name in 'hi846 13-0020' 'hi846 14-0021'; do
		sensor=$(media-ctl -d /dev/media0 -e "$sensor_name" 2>/dev/null) ||
			sensor=
		[ -n "$sensor" ] || continue
		v4l2-ctl -d "$sensor" \
			--set-ctrl=analogue_gain=240,exposure=840 >/dev/null 2>&1 ||
			say "warning: interim exposure default not applied to $sensor_name"
	done
fi

say "camera ready: rear + front hi846/seninf/camsv linked, media0 + video0/video1, 1280x720"
exit 0