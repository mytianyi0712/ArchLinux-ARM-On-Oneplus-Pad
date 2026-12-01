#!/bin/sh
# OPD2407 data-role owner (userspace extcon).
#
# tcpm keeps CC/PD/power; this watcher owns the mtu3 data role:
#   power_role = source                              -> host
#   power_role = sink + attached + (TERM or already host) -> host
#   detached / toggling / plain sink charger         -> device
#
# Hysteresis matters: during PD renegotiation the role/CC bits flicker for a
# few hundred ms.  Flipping mtu3 on every sample tears down xhci and drops
# every downstream device (the mouse "disconnects").  Once host, we stay
# host while the port still has a CC connection.

ROLE=/sys/class/usb_role/11201000.usb-role-switch/role
DUMP=/sys/bus/i2c/devices/5-0034/tcpc_dump
LOG=/root/dock-role.log

: > "$LOG"
echo "=== role watcher $(date)" >> "$LOG"

last=""; count=0; seen=""; target=""

# A single failed tcpc_dump read is not a detach: the CC level then decodes as
# 0x0, looks "detached" and tears down xhci under a working dock.  Only after
# this many consecutive unreadable samples do we believe the port is gone.
CC_MISS_MAX=5
cc_miss=0

while :; do
    pr=$(cat /sys/class/typec/port0/power_role 2>/dev/null)
    cc=$(grep '0x1d=' "$DUMP" 2>/dev/null | head -1 | sed 's/.*=0x//; s/ .*//')
    if [ -n "$cc" ]; then
        cc_miss=0
    else
        cc_miss=$((cc_miss + 1))
        if [ "$cc_miss" -le "$CC_MISS_MAX" ]; then
            # Keep the current role while the register read is unreadable
            sleep 1
            continue
        fi
        echo "$(date) tcpc_dump unreadable $cc_miss times, treating port as detached" >> "$LOG"
    fi
    if [ -n "$cc" ]; then v=$((0x$cc)); else v=0; fi
    term=$((v & 0x10))
    lvl=$((v & 0x0f))
    tog=$((v & 0x20))

    case "$pr" in
        *'[source]'*)
            target=host; why=source ;;
        *'[sink]'*)
            if [ "$lvl" -ne 0 ] && [ "$tog" -eq 0 ]; then
                if [ "$seen" = host ] || [ "$term" -ne 0 ]; then
                    target=host; why=sticky-dock
                else
                    target=device; why=sink-plain
                fi
            else
                target=device; why=detached
            fi ;;
        *)
            target=""; why="" ;;
    esac

    if [ "$target" = "$last" ]; then count=$((count + 1)); else last="$target"; count=1; fi

    cur=$(cat "$ROLE" 2>/dev/null)
    if [ -n "$seen" ] && [ "$cur" != "$seen" ]; then
        echo "$(date) role changed externally: $seen -> $cur (target=$target)" >> "$LOG"
    fi
    seen="$cur"

    if [ -n "$target" ] && [ "$count" -ge 3 ] && [ "$cur" != "$target" ]; then
        echo "$(date) pr=$pr cc=$cc term=$term lvl=$lvl tog=$tog -> $target ($why, stable $count)" >> "$LOG"
        if [ "$target" = host ]; then
            echo 1 > /sys/bus/i2c/devices/5-0034/usbsw_clear 2>>"$LOG"
        fi
        echo "$target" > "$ROLE" 2>>"$LOG"
        sleep 1
        echo "  role now=$(cat "$ROLE" 2>/dev/null)" >> "$LOG"
        seen=$(cat "$ROLE" 2>/dev/null)
    fi
    sleep 1
done
