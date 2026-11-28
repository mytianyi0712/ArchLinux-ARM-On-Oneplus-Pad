#!/bin/bash
# Log OPD2407 USB serial attach/detach transitions (host side, read-only).
# Used while the tablet is off / charging, so the moment it enumerates we know.
LOG=/home/mytianyi/Projects/efi/work/usb-watch.log
prev=""
for _ in $(seq 1 100000); do
    cur=$(ls /dev/ttyACM* 2>/dev/null | head -1)
    if [ "$cur" != "$prev" ]; then
        if [ -n "$cur" ]; then
            echo "$(date -Is) ATTACH $cur" >> "$LOG"
        else
            echo "$(date -Is) DETACH" >> "$LOG"
        fi
        prev="$cur"
    fi
    sleep 3
done
