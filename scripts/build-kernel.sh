#!/usr/bin/env bash
# Build Linux 7.3.4 + the OPD2407 patch series + DTB.
#
# Usage: ./scripts/build-kernel.sh /path/to/linux-7.3.4
#
# The kernel tree must be a clean Linux 7.3.4 source tree. Patches already
# applied are detected and skipped, so the script is safe to re-run.
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
KDIR="${1:-}"
if [ -z "$KDIR" ] || [ ! -f "$KDIR/Makefile" ]; then
    echo "usage: $0 /path/to/linux-7.3.4" >&2
    exit 2
fi
KDIR="$(cd -- "$KDIR" && pwd)"
jobs="${JOBS:-12}"

grep -q '^VERSION = 7' "$KDIR/Makefile" || echo "warning: expected Linux 7.x source tree" >&2

echo "== config =="
cp "$ROOT/kernel/config/opd2407-7.3.4.config" "$KDIR/.config"
# Point the built-in initramfs at the repository copy.
sed -i "s#^CONFIG_INITRAMFS_SOURCE=.*#CONFIG_INITRAMFS_SOURCE=\"$ROOT/output/arch-initramfs.cpio\"#" "$KDIR/.config"

echo "== patches =="
for p in "$ROOT"/kernel/patches/*.patch; do
    name="$(basename "$p")"
    if patch -p1 -R --dry-run -s -d "$KDIR" < "$p" >/dev/null 2>&1; then
        echo "  skip (already applied): $name"
    else
        echo "  apply: $name"
        patch -p1 -s -d "$KDIR" < "$p"
    fi
done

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
    cp "$ROOT/kernel/dts/opd2407-frontrear.dtb" "$ROOT/output/dtb/opd2407-r221.dtb"
    sha256sum "$ROOT/output/dtb/opd2407-r221.dtb"
else
    echo "dtc not found; skipping DTB rebuild" >&2
fi
