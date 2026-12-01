#!/usr/bin/env bash
# Dump the stock partitions of an OPD2407 running rooted Android.
#
# Usage: ./scripts/backup-partitions.sh DEST [--full]
#
# Requires adb + root (SukiSU). Writes DEST/partitions/*.img and
# DEST/manifest.tsv. --full also dumps super and userdata (about 250 GB).
#
# A failed dump must NOT look like a successful backup (audit §15.1):
#   * every partition is recorded in the manifest with its real status,
#     including failures, so a later restore can tell what is missing;
#   * each image is verified (size match, whole-file sha256 re-read);
#   * the script exits non-zero if anything that was requested is missing;
#   * --full checks free space first and refuses rather than filling the
#     backup disk halfway through super/userdata.
set -uo pipefail
DEST="${1:-}"
FULL="${2:-}"
[ -n "$DEST" ] || { echo "usage: $0 DEST [--full]" >&2; exit 2; }
case "$FULL" in ''|--full) ;; *) echo "usage: $0 DEST [--full]" >&2; exit 2 ;; esac
mkdir -p "$DEST/partitions" "$DEST/logs"
MAN="$DEST/manifest.tsv"
[ -f "$MAN" ] || printf 'name\tsize_bytes\tsha256\tdevice_size\tstatus\n' > "$MAN"

BASE="boot_a boot_b vbmeta_a vbmeta_b init_boot_a init_boot_b dtbo_a dtbo_b misc boot_para"
[ "$FULL" = "--full" ] && BASE="$BASE super userdata"
FAILED=""
SKIPPED=""

# ---------------------------------------------------------------- helpers --
# Size of a block device in bytes, as a bare decimal, or empty.
dev_size() {
    adb shell "su -c 'blockdev --getsize64 /dev/block/by-name/$1'" 2>/dev/null |
        tr -d '\r' | tr -d '[:space:]'
}

manifest_note() {
    # name, size, sha, device_size, status  (fields never contain tabs)
    printf '%s\t%s\t%s\t%s\t%s\n' "$1" "$2" "${3:--}" "${4:--}" "$5" >> "$MAN"
}

manifest_has_ok() {
    [ -f "$MAN" ] || return 1
    awk -F'\t' -v n="$1" 'NR>1 && $1==n && $5=="ok" {found=1} END{exit !found}' "$MAN"
}

free_bytes() {
    df -B1 --output=avail "$DEST" 2>/dev/null | tail -n 1 | tr -d ' '
}

adb wait-for-device
adb shell 'su -c true' || { echo "adb root is not available" >&2; exit 1; }

# ------------------------------------------------- optional --full gate ---
if [ "$FULL" = "--full" ]; then
    need=0
    for name in super userdata; do
        s=$(dev_size "$name")
        case "$s" in ''|*[!0-9]*) echo "warning: cannot read size of $name; space check is partial" >&2 ;;
            *) need=$((need + s)) ;; esac
    done
    avail=$(free_bytes)
    case "$avail" in ''|*[!0-9]*) echo "warning: cannot determine free space on $DEST" >&2 ;;
        *)
            if [ "$need" -gt 0 ] && [ "$avail" -lt "$need" ]; then
                echo "refusing --full: need $need bytes for super+userdata, only $avail available on $DEST" >&2
                exit 1
            fi
            ;;
    esac
fi

# ------------------------------------------------------------- dump loop ---
for name in $BASE; do
    out="$DEST/partitions/${name}.img"
    dev="/dev/block/by-name/$name"
    size=$(dev_size "$name")
    if [ -z "$size" ]; then
        echo "FAIL $name: cannot read device size" >&2
        manifest_note "$name" "-" "-" "-" "fail-no-size"
        FAILED="$FAILED $name"
        continue
    fi

    # A file that matches the device size and whose manifest row says ok and
    # whose sha still matches is left alone; anything else is re-dumped.
    if [ -s "$out" ] && [ "$(stat -c%s "$out")" = "$size" ] && manifest_has_ok "$name"; then
        want_sha=$(awk -F'\t' -v n="$name" '$1==n && $5=="ok"{print $3; exit}' "$MAN")
        if [ -n "$want_sha" ] && [ "$(sha256sum "$out" | awk '{print $1}')" = "$want_sha" ]; then
            echo "skip $name (already complete and verified)"
            SKIPPED="$SKIPPED $name"
            continue
        fi
    fi

    echo "dump $name ($size bytes)"
    ok=0
    for attempt in 1 2 3; do
        tmp="${out}.tmp"
        rm -f "$tmp"
        if adb exec-out "su -c 'dd if=$dev bs=4M 2>/dev/null'" > "$tmp" &&
           [ "$(stat -c%s "$tmp" 2>/dev/null)" = "$size" ]; then
            # Re-read the whole file: sha256sum failing here (media error,
            # short read) must not be recorded as a good image.
            sha=$(sha256sum "$tmp" | awk '{print $1}')
            if [ -n "$sha" ] && [ "$(stat -c%s "$tmp" 2>/dev/null)" = "$size" ]; then
                mv "$tmp" "$out"
                manifest_note "$name" "$size" "$sha" "$size" "ok"
                ok=1
                break
            fi
        fi
        rm -f "$tmp"
        echo "retry $name ($attempt/3)" >&2
        sleep 2
    done
    if [ "$ok" -ne 1 ]; then
        echo "FAIL $name: dump did not complete after 3 attempts" >&2
        manifest_note "$name" "$size" "-" "$size" "fail-dump"
        FAILED="$FAILED $name"
    fi
done

# ----------------------------------------------------------------- report --
echo "manifest: $MAN"
awk -F'\t' 'NR==1 || $5!="ok"' "$MAN"

if [ -n "$SKIPPED" ]; then
    echo "skipped (already complete):$SKIPPED"
fi

if [ -n "$FAILED" ]; then
    echo "ERROR: these partitions were NOT backed up:$FAILED" >&2
    echo "A restore from this directory would be incomplete. Re-run once the device is stable." >&2
    exit 1
fi

echo "all requested partitions backed up and verified"
exit 0