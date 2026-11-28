#!/bin/sh
# Bind/unbind xhci-mtk whenever the mtu3 usb-role-switch changes.
# The xhci child fails probe in device mode; after tcpm switches the port to
# host it must be re-bound.  This watcher never changes the role itself.

ROLE=/sys/class/usb_role/11201000.usb-role-switch/role
DEV=11200000.usb
DRV=/sys/bus/platform/drivers/xhci-mtk
LOG=/root/xhci-role.log

last=""
while :; do
    r=$(cat "$ROLE" 2>/dev/null)
    if [ "$r" != "$last" ]; then
        echo "=== $(date) role=$r" >> "$LOG"
        if [ "$r" = "host" ]; then
            sleep 1
            echo "$DEV" > "$DRV/bind" 2>>"$LOG"
            echo "bind rc=$?" >> "$LOG"
            dmesg | tail -20 >> "$LOG"
        else
            echo "$DEV" > "$DRV/unbind" 2>>"$LOG"
            echo "unbind rc=$?" >> "$LOG"
        fi
        last="$r"
    fi
    sleep 0.5
done
