#!/usr/bin/env bash
# Rebuild output/arch-initramfs.cpio from initramfs/ so the init that is
# compiled into the kernel Image can never drift from the init in the tree —
# but never silently replace the *published* archive: doing so would change a
# shipped hash and, without the original busybox, produce an archive we cannot
# prove matches the device.  build-kernel.sh keeps the archive in a build
# directory and points CONFIG_INITRAMFS_SOURCE there.
#
# Background (audit §2.9): the kernel embeds a cpio archive and
# build-kernel.sh only pointed CONFIG_INITRAMFS_SOURCE at a checked-in
# output/arch-initramfs.cpio, so editing initramfs/init and rebuilding the
# kernel still produced an Image with the old (r34) init inside.  This script
# regenerates the archive from source and verifies the archive's ./init is
# byte-identical to initramfs/init.
#
# Usage:
#   ./scripts/build-initramfs.sh [--out PATH] [--busybox PATH]
#
# Output defaults to build/arch-initramfs.cpio (a build product; build-kernel.sh
# points CONFIG_INITRAMFS_SOURCE here).  The published output/arch-initramfs.cpio
# is only replaced when you pass `--out output/arch-initramfs.cpio` explicitly,
# because overwriting it changes a shipped hash.
#
# The static aarch64 busybox is not shipped in the repository (bin/* is a
# build product).  Lookup order:
#   1. --busybox PATH
#   2. $OPD_BUSYBOX
#   3. the copy inside build/arch-initramfs.cpio or (legacy) the published
#      output/arch-initramfs.cpio if it exists (extracted to a temp dir, so a
#      re-run keeps the same busybox).  The dangerous old published archive
#      was quarantined on 2026-12-16; its busybox lives on as
#      ../归档/隔离-危险旧init镜像-20261216/busybox-aarch64-static
#   4. error with instructions
#
# Set SOURCE_DATE_EPOCH=... to get a byte-for-byte reproducible archive
# (all member mtimes are clamped to it).
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$ROOT/build/arch-initramfs.cpio"
BUSYBOX="${OPD_BUSYBOX:-}"
# The published archive always carries the busybox that went into the device;
# with a build-directory OUT it is still the best source for the binary.
PUBLISHED="$ROOT/output/arch-initramfs.cpio"

while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT="$2"; shift 2 ;;
        --busybox) BUSYBOX="$2"; shift 2 ;;
        -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

INIT_SRC="$ROOT/initramfs/init"
[ -f "$INIT_SRC" ] || { echo "error: $INIT_SRC missing" >&2; exit 2; }

work="$(mktemp -d "${TMPDIR:-/tmp}/opd-initramfs.XXXXXX")"
trap 'rm -rf "$work"' EXIT
mkdir -p "$work"/{bin,dev,proc,sys,tmp}
chmod 755 "$work"

if [ -z "$BUSYBOX" ]; then
    for archive in "$OUT" "$PUBLISHED"; do
        [ -f "$archive" ] || continue
        # Reuse the busybox from a known archive: the tree has never tracked
        # bin/busybox, and re-downloading it would change the hash.
        if cpio -i --to-stdout bin/busybox < "$archive" > "$work/bin/busybox" 2>/dev/null \
           && [ -s "$work/bin/busybox" ]; then
            BUSYBOX="$work/bin/busybox"
            echo "busybox: reused from $archive"
            break
        fi
        rm -f "$work/bin/busybox"
    done
fi

if [ -z "$BUSYBOX" ] || [ ! -f "$BUSYBOX" ]; then
    cat >&2 <<'EOF'
error: no static aarch64 busybox found.

Place one at $OPD_BUSYBOX=/path/to/busybox, pass --busybox PATH, or keep a
build/arch-initramfs.cpio (its bin/busybox is reused).  A build machine that
has never built this tree needs the binary once, e.g. from the
../归档/隔离-危险旧init镜像-20261216/busybox-aarch64-static copy or the
Arch Linux ARM aarch64 busybox package:

    curl -LO https://archlinuxarm.org/packages/aarch64/busybox-<ver>-aarch64.pkg.tar.xz
    tar -xf busybox-*.pkg.tar.xz --strip-components=1 -C /tmp usr/bin/busybox
    ./scripts/build-initramfs.sh --busybox /tmp/usr/bin/busybox
EOF
    exit 2
fi

install -m 755 "$INIT_SRC" "$work/init"
# The reuse path above already placed the binary at $work/bin/busybox;
# install(1) refuses a source and destination that are the same file.
if [ "$(cd -- "$(dirname -- "$BUSYBOX")" && pwd)/$(basename -- "$BUSYBOX")" \
     != "$work/bin/busybox" ]; then
    install -m 755 "$BUSYBOX" "$work/bin/busybox"
else
    chmod 755 "$work/bin/busybox"
fi

if [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    find "$work" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
fi

mkdir -p "$(dirname "$OUT")"
( cd "$work" && find . -print0 \
    | cpio --null --quiet --reproducible -R 0:0 -o -H newc ) > "$OUT"

# --- verify: the archive's ./init must equal the source -----------------------
got="$(cpio -i --to-stdout init < "$OUT" | sha256sum | cut -d' ' -f1)"
want="$(sha256sum "$INIT_SRC" | cut -d' ' -f1)"
if [ "$got" != "$want" ]; then
    echo "error: $OUT ./init is $got but initramfs/init is $want" >&2
    echo "       the archive was not rebuilt from this source tree" >&2
    exit 1
fi

echo "wrote $OUT"
echo "  init sha256    $got"
echo "  busybox sha256 $(sha256sum "$work/bin/busybox" | cut -d' ' -f1)"
echo "  size           $(stat -c %s "$OUT") bytes"