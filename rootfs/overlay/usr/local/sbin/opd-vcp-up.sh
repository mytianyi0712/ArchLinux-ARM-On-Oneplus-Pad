#!/bin/sh
# Cold-boot the VCP firmware and bring up the VDEC front end.
#
# The base module parameters are in /etc/modprobe.d/90-opd-vcp.conf.  The three
# bring-up escape hatches (wdt_off/no_reset/dump_fail) are opt-in: they are only
# appended when an operator created /etc/opd/vcp-bringup for a bench session
# (audit §3.3).  Leaving the watchdog and the secure reset live means a wedged
# firmware is recovered by the platform instead of needing a power cycle.
set -u

LOG_TAG=opd-vcp
say() { echo "$*"; logger -t "$LOG_TAG" "$*" 2>/dev/null || true; }

OPT=""
if [ -e /etc/opd/vcp-bringup ]; then
	say "bring-up escape hatches enabled (wdt_off/no_reset/dump_fail)"
	OPT="wdt_off=1 no_reset=1 dump_fail=1"
fi

# shellcheck disable=SC2086
modprobe mtk_vcp $OPT || { say "modprobe mtk_vcp failed"; exit 1; }

i=0
while [ "$i" -lt 30 ] && [ ! -e /sys/class/remoteproc/remoteproc0/state ]; do
	sleep 0.2
	i=$((i + 1))
done

state=$(cat /sys/class/remoteproc/remoteproc0/state 2>/dev/null || true)
if [ "$state" = offline ]; then
	echo start > /sys/class/remoteproc/remoteproc0/state 2>/dev/null ||
		say "could not start remoteproc0"
fi
sleep 1

modprobe mtk_vcp_vdec || { say "modprobe mtk_vcp_vdec failed"; exit 1; }
# The VENC node asks for the DVFSRC VCORE regulator.  Load the provider and
# regulator before the encoder so its first probe does not stay deferred; a
# missing module only costs the encoder, not the decoder.
modprobe mtk-dvfsrc || say "modprobe mtk-dvfsrc failed (encoder regulator unavailable)"
modprobe mtk-dvfsrc-regulator || say "modprobe mtk-dvfsrc-regulator failed (encoder regulator unavailable)"
# VENC also reports DRAM bandwidth through the EMI ICC provider.  Load the
# provider before the encoder; older rootfs images without it still decode.
modprobe icc-emi || say "modprobe icc-emi failed (encoder ICC unavailable)"
modprobe mt8196 || say "modprobe mt8196 failed (encoder ICC unavailable)"
# Optional: the VENC front end is a separate module, so a missing file (older
# rootfs) must not keep the decoder down.
modprobe mtk-vcp-venc || say "modprobe mtk-vcp-venc failed (encoder unavailable)"
sleep 1
echo 1 > /sys/module/mtk_vcp/parameters/vdec_ipi_init 2>/dev/null || true

say "VCP up: remoteproc0=$(cat /sys/class/remoteproc/remoteproc0/state 2>/dev/null || echo unknown)"
exit 0