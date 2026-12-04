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
PROLE=/sys/class/typec/port0/power_role
LOG=/root/dock-role.log

# The charger exposes its debugfs helpers on the MFD child device; older
# module layouts put them on the i2c device itself, so probe both.
for base in /sys/bus/platform/devices/mt6375-charger.0.auto \
            /sys/bus/i2c/devices/5-0034; do
    if [ -r "$base/tcpc_dump" ]; then
        DUMP=$base/tcpc_dump
        SWCLEAR=$base/usbsw_clear
        break
    fi
done

: > "$LOG"
echo "=== role watcher $(date)" >> "$LOG"

last=""; count=0; seen=""; target=""

# A single failed tcpc_dump read is not a detach: the CC level then decodes as
# 0x0, looks "detached" and tears down xhci under a working dock.  Only after
# this many consecutive unreadable samples do we believe the port is gone.
CC_MISS_MAX=5
cc_miss=0

# Bus-powered docks keep their PD chip in the sink role when a charger is
# plugged into them after they are already attached: CC stays Rd, so tcpm has
# no event to react to and the tablet never starts charging.  While this port
# is the source, periodically ask a PD-capable partner to source instead.  With
# no external power it rejects in ~25 ms without dropping VBUS; with power it
# accepts and tcpm hands the port over to sink.  A dock that is never powered
# should not cost a PR_Swap every 10 s, so the interval backs off to 30 s and
# then 60 s while the refusals continue, and resets on any role change.
swap_tick=0
swap_miss=0
was_sink=""

swap_interval() {
    if [ "$swap_miss" -lt 6 ]; then
        echo 10
    elif [ "$swap_miss" -lt 12 ]; then
        echo 30
    else
        echo 60
    fi
}

while :; do
    pr=$(cat /sys/class/typec/port0/power_role 2>/dev/null)
    case "$pr" in *'[sink]'*) now_sink=1 ;; *) now_sink=0 ;; esac
    if [ "$now_sink" = 0 ] && [ "$was_sink" = 1 ]; then
        echo "$(date) power role back to source, partner stopped sourcing" >> "$LOG"
    fi
    was_sink=$now_sink

    case "$pr" in
    *'[source]'*)
        swap_tick=$((swap_tick + 1))
        if [ "$swap_tick" -ge "$(swap_interval)" ]; then
            swap_tick=0
            if [ "$(cat /sys/class/typec/port0-partner/supports_usb_power_delivery 2>/dev/null)" = yes ]; then
                # The write blocks until the partner answers; a refusal is
                # -EOPNOTSUPP, which is the normal "still bus-powered" case.
                echo sink > "$PROLE" 2>/dev/null
                if grep -q '\[sink\]' "$PROLE" 2>/dev/null; then
                    echo "$(date) partner took over sourcing, tablet charging" >> "$LOG"
                    swap_miss=0
                    sleep 2
                    continue
                fi
                swap_miss=$((swap_miss + 1))
                if [ $((swap_miss % 6)) -eq 1 ]; then
                    echo "$(date) source with PD partner, partner declined ($swap_miss)" >> "$LOG"
                fi
            fi
        fi ;;
    *)
        swap_tick=0; swap_miss=0 ;;
    esac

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
        if [ "$target" = host ] && [ -n "$SWCLEAR" ]; then
            echo 1 > "$SWCLEAR" 2>>"$LOG"
        fi
        echo "$target" > "$ROLE" 2>>"$LOG"
        sleep 1
        echo "  role now=$(cat "$ROLE" 2>/dev/null)" >> "$LOG"
        seen=$(cat "$ROLE" 2>/dev/null)
    fi
    sleep 1
done
