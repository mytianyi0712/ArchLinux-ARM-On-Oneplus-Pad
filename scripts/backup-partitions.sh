#!/usr/bin/env bash
# Dump the stock partitions of an OPD2407 running rooted Android.
#
# Usage: ./scripts/backup-partitions.sh DEST [--full]
#
# Requires adb + root (SukiSU). Writes DEST/partitions/*.img and
# DEST/manifest.tsv. --full also dumps super and userdata (about 250 GB).
set -euo pipefail
DEST="${1:-}"
FULL="${2:-}"
[ -n "$DEST" ] || { echo "usage: $0 DEST [--full]" >&2; exit 2; }
mkdir -p "$DEST/partitions" "$DEST/logs"
MAN="$DEST/manifest.tsv"
[ -f "$MAN" ] || printf 'name\tsize_bytes\tsha256\tdevice_size\tstatus\n' > "$MAN"

BASE="boot_a boot_b vbmeta_a vbmeta_b init_boot_a init_boot_b dtbo_a dtbo_b misc boot_para"
[ "$FULL" = "--full" ] && BASE="$BASE super userdata"

adb wait-for-device
adb shell 'su -c true' || { echo "adb root is not available" >&2; exit 1; }

for name in $BASE; do
    out="$DEST/partitions/${name}.img"
    dev="/dev/block/by-name/$name"
    size=$(adb shell "su -c 'blockdev --getsize64 $dev'" | tr -d '\r')
    case "$size" in ''|*[!0-9]*) echo "skip $name: cannot read size" >&2; continue ;; esac

    if [ -s "$out" ] && [ "$(stat -c%s "$out")" = "$size" ]; then
        echo "skip $name (already complete)"
        continue
    fi

    echo "dump $name ($size bytes)"
    for attempt in 1 2 3; do
        tmp="${out}.tmp"
        if adb exec-out "su -c 'dd if=$dev bs=4M 2>/dev/null'" > "$tmp" \
           && [ "$(stat -c%s "$tmp")" = "$size" ]; then
            mv "$tmp" "$out"
            sha=$(sha256sum "$out" | awk '{print $1}')
            printf '%s\t%s\t%s\t%s\tok\n' "$name" "$size" "$sha" "$size" >> "$MAN"
            break
        fi
        rm -f "$tmp"
        echo "retry $name ($attempt/3)" >&2
        sleep 2
    done
done

echo "manifest: $MAN"
awk -F'\t' 'NR==1 || $5!="ok"' "$MAN"
