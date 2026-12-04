#!/bin/sh
# Release the USB gadget around system sleep.
#
# mtu3 (11201000.usb) refuses to suspend while a gadget is bound to the UDC:
# the IP sleep handshake fails and platform_pm_suspend() returns -EBUSY, which
# aborts the whole s2idle transition ("Some devices failed to suspend").  The
# host link is not needed while the tablet sleeps, so unbind the UDC before
# sleep.target and bind it back afterwards.  The configfs gadget itself is left
# in place; only the UDC assignment moves.
#
# Invoked by opd-usb-sleep.service:
#   opd-usb-sleep.sh pre    before sleep
#   opd-usb-sleep.sh post   after resume
set -u

GADGET=/sys/kernel/config/usb_gadget/opd
SAVED=/run/opd-usb-udc

[ -d "$GADGET" ] || exit 0

case "${1:-}" in
pre)
	[ -s "$GADGET/UDC" ] || exit 0
	cat "$GADGET/UDC" > "$SAVED" 2>/dev/null || exit 0
	echo "" > "$GADGET/UDC" 2>/dev/null || exit 0
	logger -t opd-usb-sleep "released $(cat "$SAVED") for sleep" 2>/dev/null || true
	;;
post)
	[ -s "$SAVED" ] || exit 0
	udc=$(cat "$SAVED")
	rm -f "$SAVED"
	[ -n "$udc" ] && [ -d "/sys/class/udc/$udc" ] || exit 0
	echo "$udc" > "$GADGET/UDC" 2>/dev/null || exit 0
	logger -t opd-usb-sleep "bound $udc after resume" 2>/dev/null || true
	;;
*)
	echo "usage: $0 pre|post" >&2
	exit 2
	;;
esac
