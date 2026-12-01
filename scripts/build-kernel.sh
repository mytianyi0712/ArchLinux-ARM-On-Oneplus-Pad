#!/usr/bin/env bash
# Build Linux 7.3.4 + the OPD2407 patch series + DTB.
#
# Usage: ./scripts/build-kernel.sh /path/to/linux-7.3.4 [release]
#
# The kernel tree must be a clean Linux 7.3.4 source tree. Patches already
# applied are detected and skipped, so the script is safe to re-run.
#
# `release` names the DTB under output/dtb/opd2407-<release>.dtb and defaults
# to scripts/release.txt (currently r221).  It used to be hard-coded to r221,
# so a rebuilt DTB could be renamed or silently overwrite a published file
# (audit §2.9).  Pass the tag of this build explicitly when cutting a release.
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
KDIR="${1:-}"
RELEASE="${2:-${OPD_RELEASE:-}}"
if [ -z "$RELEASE" ] && [ -f "$ROOT/scripts/release.txt" ]; then
    RELEASE="$(tr -d '[:space:]' < "$ROOT/scripts/release.txt")"
fi
RELEASE="${RELEASE:-r221}"

if [ -z "$KDIR" ] || [ ! -f "$KDIR/Makefile" ]; then
    echo "usage: $0 /path/to/linux-7.3.4 [release]" >&2
    exit 2
fi
KDIR="$(cd -- "$KDIR" && pwd)"
jobs="${JOBS:-12}"

grep -q '^VERSION = 7' "$KDIR/Makefile" || echo "warning: expected Linux 7.x source tree" >&2

patch_list() {
    # One patch per line, in application order.  The glob this replaced is
    # locale-dependent: under zh_CN.UTF-8 `05b-...` sorts before `05-net-...`,
    # and 05b needs the soc.c/soc.h that 05 creates from /dev/null (audit §2.9).
    local list="$ROOT/scripts/patch-order.txt"
    [ -f "$list" ] || { echo "missing $list" >&2; return 1; }
    sed -e 's/#.*//' -e 's/[[:space:]]//g' -e '/^$/d' "$list"
}

# A patch counts as applied when its sha256 is in this stamp, or when it
# reverses cleanly.  The reverse dry-run alone is unreliable: later local
# edits (another group's fix, an in-tree rebuild) break it for a patch that is
# in fact applied, and re-applying then fails halfway.  The stamp makes a
# second `build-kernel.sh` run on the same tree a no-op.
STAMP="$KDIR/.opd-applied-patches"
stamp_has() { [ -f "$STAMP" ] && grep -qxF "$1" "$STAMP"; }
stamp_add() { printf '%s\n' "$1" >> "$STAMP"; }

echo "== initramfs =="
# Always regenerate the embedded archive from initramfs/ so the Image can never
# carry a stale init (audit §2.9).  build-initramfs.sh verifies the archive's
# ./init hash against the source.  The archive is a build product under build/
# (not output/), and CONFIG_INITRAMFS_SOURCE below points at it, so a build
# does not rewrite the published output/arch-initramfs.cpio hash.
mkdir -p "$ROOT/build"
"$ROOT/scripts/build-initramfs.sh" --out "$ROOT/build/arch-initramfs.cpio"

echo "== config =="
cp "$ROOT/kernel/config/opd2407-7.3.4.config" "$KDIR/.config"
# Point the built-in initramfs at the archive just regenerated above.
sed -i "s#^CONFIG_INITRAMFS_SOURCE=.*#CONFIG_INITRAMFS_SOURCE=\"$ROOT/build/arch-initramfs.cpio\"#" "$KDIR/.config"

echo "== patches =="
while IFS= read -r name; do
    p="$ROOT/kernel/patches/$name"
    if [ ! -f "$p" ]; then
        echo "error: patch-order.txt lists $name but it does not exist" >&2
        exit 1
    fi
    sum="$(sha256sum "$p" | cut -d' ' -f1)"
    if stamp_has "$sum"; then
        echo "  skip (stamp): $name"
    elif patch -p1 -R --dry-run -s -d "$KDIR" < "$p" >/dev/null 2>&1; then
        echo "  skip (already applied): $name"
        stamp_add "$sum"
    else
        echo "  apply: $name"
        patch -p1 -s --no-backup-if-mismatch -d "$KDIR" < "$p"
        stamp_add "$sum"
    fi
done < <(patch_list)

echo "== build =="
make -C "$KDIR" ARCH=arm64 LLVM=1 olddefconfig
make -C "$KDIR" ARCH=arm64 LLVM=1 -j"$jobs" Image modules

mkdir -p "$ROOT/output/kernel"
cp "$KDIR/arch/arm64/boot/Image" "$ROOT/output/kernel/Image"
echo "Image -> output/kernel/Image"
sha256sum "$ROOT/output/kernel/Image"

echo "== DTB =="
if command -v dtc >/dev/null; then
    ( cd "$ROOT/kernel/dts" && python3 patch-dts.py >/dev/null )
    mkdir -p "$ROOT/output/dtb"
    cp "$ROOT/kernel/dts/opd2407-frontrear.dtb" "$ROOT/output/dtb/opd2407-$RELEASE.dtb"
    echo "DTB -> output/dtb/opd2407-$RELEASE.dtb"
    sha256sum "$ROOT/output/dtb/opd2407-$RELEASE.dtb"
else
    echo "dtc not found; skipping DTB rebuild" >&2
fi

echo "== checksums =="
# Refresh output/SHA256SUMS for the artifacts this script (re)generated, so
# `make check` never validates stale hashes (audit §2.9).  Only entries whose
# file exists are emitted; the rest of the baseline (published images/modules)
# is left untouched.  kernel/Image is a transient build product (like the
# in-tree .ko files) and stays out of the manifest.
"$ROOT/scripts/update-sums.sh" \
    "dtb/opd2407-$RELEASE.dtb" | sed 's/^/  /'