#!/bin/sh
# Read-only per-boot acceptance check for the OPD2407 module bring-up.
# Prints one PASS/FAIL line per subsystem and exits non-zero if any failed.
set -u

fail=0
mark() {
	name=$1
	status=$2
	detail=${3:-}
	printf '%s=%s%s\n' "$name" "$status" "$detail"
	[ "$status" = PASS ] || fail=1
}

echo "boot_id=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
echo "kernel=$(uname -r)"

# Wait for the oneshot services that run during/after boot.
for u in opd-gpu.service opd-gpu-display-env.service opd-camera.service opd-wifi.service bt-boot-check.service; do
	i=0
	while [ "$i" -lt 90 ]; do
		[ "$(systemctl is-active "$u" 2>/dev/null)" != activating ] && break
		sleep 1
		i=$((i + 1))
	done
done

# ---- GPU ---------------------------------------------------------------
gpu=PASS
gpu_detail=""
render=""
for sys in /sys/class/drm/renderD*/device; do
	[ -e "$sys/driver" ] || continue
	drv=$(basename "$(readlink -f "$sys/driver" 2>/dev/null)" 2>/dev/null) || continue
	[ "$drv" = panthor ] || continue
	node=/dev/dri/$(basename "$(dirname "$sys")")
	[ -e "$node" ] || continue
	render=$node
	break
done
count=$(cat /var/lib/opd-gpu/boot-count 2>/dev/null || echo '?')
[ -n "$render" ] || { gpu=FAIL; gpu_detail="$gpu_detail render=none"; }
[ -n "$render" ] && gpu_detail="$gpu_detail render=$render"
[ "$count" = 0 ] || gpu=FAIL
gpu_detail="$gpu_detail count=$count"
if journalctl -b -t opd-gpu --no-pager 2>/dev/null | grep -q 'skipping GPU start'; then
	gpu=FAIL
	gpu_detail="$gpu_detail guard_skip=yes"
fi
mark gpu "$gpu" "$gpu_detail"

# ---- Thermal -----------------------------------------------------------
thermal=PASS
thermal_detail=""
zones=$(ls -d /sys/class/thermal/thermal_zone* 2>/dev/null | wc -l)
[ "$zones" -ge 31 ] || { thermal=FAIL; thermal_detail="$thermal_detail zones=$zones"; }
for name in cpu-little-core0 cpu-big-core7-1 gpu1 gpu2; do
	grep -qx "$name" /sys/class/thermal/thermal_zone*/type 2>/dev/null ||
		{ thermal=FAIL; thermal_detail="$thermal_detail missing=$name"; }
done
cdevs=$(ls -d /sys/class/thermal/cooling_device* 2>/dev/null | wc -l)
[ "$cdevs" -ge 4 ] || { thermal=FAIL; thermal_detail="$thermal_detail cdevs=$cdevs"; }
# The GPU cooling maps in the DTB point at the gpu@13000000 node (phandle 0x8e,
# bound by panthor only after opd-gpu.service; the node is blacklisted for udev
# autoprobe).  If the maps failed to bind, the GPU zones have no cooling device
# links; check the type rather than a hard-coded path.  "gpu1" and "gpu2" both
# reference the same cooling device, so one check is enough.
for z in /sys/class/thermal/thermal_zone*; do
	[ "$(cat "$z/type" 2>/dev/null)" = gpu1 ] || continue
	[ -e "$z/cdev0" ] ||
		{ thermal=FAIL; thermal_detail="$thermal_detail gpu_cdev=none"; }
done
thermal_detail="$thermal_detail zones=$zones cdevs=$cdevs"
mark thermal "$thermal" "$thermal_detail"

# ---- CPU scheduler daemon ---------------------------------------------
sched=PASS
sched_detail=""
systemctl is-active --quiet opd-sched ||
	{ sched=FAIL; sched_detail="$sched_detail inactive"; }
if [ -x /usr/local/sbin/opd-sched ]; then
	/usr/local/sbin/opd-sched --check --config /etc/opd/sched.toml >/dev/null 2>&1 ||
		{ sched=FAIL; sched_detail="$sched_detail config=bad"; }
else
	sched=FAIL
	sched_detail="$sched_detail binary=no"
fi
mark sched "$sched" "$sched_detail"

# ---- WiFi --------------------------------------------------------------
wifi=PASS
wifi_detail=""
[ -e /sys/class/net/wlan0 ] || { wifi=FAIL; wifi_detail="$wifi_detail wlan0=no"; }
journalctl -b -k --no-pager 2>/dev/null | grep -q 'mt7921soc.*firmware running' ||
	{ wifi=FAIL; wifi_detail="$wifi_detail firmware=no"; }

i=0
while [ "$i" -lt 90 ]; do
	st=$(nmcli -g GENERAL.STATE device show wlan0 2>/dev/null || true)
	st=${st%% *}
	[ "$st" = 100 ] && ip -4 addr show wlan0 2>/dev/null | grep -q 'inet ' && break
	sleep 1
	i=$((i + 1))
done
st=$(nmcli -g GENERAL.STATE device show wlan0 2>/dev/null || true)
st=${st%% *}
[ "$st" = 100 ] || wifi=FAIL
ip -4 addr show wlan0 2>/dev/null | grep -q 'inet ' ||
	{ wifi=FAIL; wifi_detail="$wifi_detail ipv4=no"; }
wifi_detail="$wifi_detail nm=$st"
mark wifi "$wifi" "$wifi_detail"

# ---- Bluetooth ---------------------------------------------------------
bt=PASS
bt_detail=""
if [ ! -d /sys/class/bluetooth/hci0 ]; then
	bt=FAIL
	bt_detail=" hci0=no"
else
	i=0
	addr=""
	powered=unknown
	while [ "$i" -lt 20 ]; do
		addr=$(timeout 5 hciconfig hci0 2>/dev/null |
			sed -n 's/.*BD Address: \([0-9A-Fa-f:]*\).*/\1/p' | head -n 1)
		show=$(timeout 4 bluetoothctl show 2>/dev/null || true)
		powered=unknown
		echo "$show" | grep -q 'Powered: yes' && powered=yes
		echo "$show" | grep -q 'Powered: no' && powered=no
		[ -n "$addr" ] && [ "$addr" != 00:00:00:00:00:00 ] &&
			[ "$powered" != unknown ] && break
		sleep 1
		i=$((i + 1))
	done
	if [ -z "$addr" ] || [ "$addr" = 00:00:00:00:00:00 ]; then
		bt=FAIL
	fi
	[ "$powered" = unknown ] && bt=FAIL
	bt_detail=" addr=$addr powered=$powered"
fi
mark bt "$bt" "$bt_detail"

# ---- Camera ------------------------------------------------------------
cam=PASS
cam_detail=""
for m in mtk_camsv mtk_seninf hi846 gt9779; do
	[ -d "/sys/module/$m" ] || { cam=FAIL; cam_detail="$cam_detail $m=no"; }
done
if [ -e /dev/media0 ] && [ -e /dev/video0 ]; then
	graph=$(media-ctl -d /dev/media0 -p 2>/dev/null || true)
	for ent in 'hi846 13-0020' '1a00e000.seninf-top' '1a101000.camsv'; do
		echo "$graph" | grep -q "$ent" ||
			{ cam=FAIL; cam_detail="$cam_detail missing:$ent"; }
	done
	fmt=$(v4l2-ctl -d /dev/video0 --get-fmt-video 2>/dev/null || true)
	echo "$fmt" | grep -q '1280/720' ||
		{ cam=FAIL; cam_detail="$cam_detail fmt!=1280x720"; }
else
	cam=FAIL
	cam_detail="$cam_detail media/video=no"
fi
mark camera "$cam" "$cam_detail"

# ---- DRM / seat --------------------------------------------------------
drm=PASS
drm_detail=""
ls /dev/dri/card* >/dev/null 2>&1 || { drm=FAIL; drm_detail="$drm_detail card=no"; }
[ -e /dev/fb0 ] || { drm=FAIL; drm_detail="$drm_detail fb0=no"; }
can=$(loginctl show-seat seat0 -p CanGraphical --value 2>/dev/null || true)
[ "$can" = yes ] || { drm=FAIL; drm_detail="$drm_detail seat=no"; }
drm_detail="$drm_detail seat=$can"
mark drm "$drm" "$drm_detail"

# ---- Other boot-critical peripherals ----------------------------------
touch=PASS
grep -qi 'NVTCapacitive' /sys/class/input/input*/name 2>/dev/null ||
	touch=FAIL
mark touch "$touch"

audio=PASS
grep -q '^ *[0-9]' /proc/asound/cards 2>/dev/null || audio=FAIL
mark audio "$audio"

backlight=PASS
ls /sys/class/backlight/*/brightness >/dev/null 2>&1 || backlight=FAIL
mark backlight "$backlight"

# ---- Units -------------------------------------------------------------
units=""
for u in opd-gpu.service opd-gpu-display-env.service bt-boot-check.service \
	opd-wifi.service opd-camera.service opd-drm-perm.service opd-seat-fix.service; do
	st=$(systemctl is-failed "$u" 2>/dev/null || true)
	[ "$st" = failed ] && units="${units:+$units }$u"
done
[ -n "$units" ] && fail=1
echo "failed_units=${units:-none}"

if [ "$fail" -ne 0 ]; then
	journalctl -b -k --no-pager 2>/dev/null |
		grep -E 'panthor|mt7921soc|BGF|mtk-camsv|opd-gpu|opd-camera|opd-wifi' |
		tail -300 > /root/opd-last-fail.log
	echo "RESULT: FAIL"
	exit 1
fi

echo "RESULT: PASS"
exit 0