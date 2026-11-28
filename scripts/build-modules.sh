#!/usr/bin/env bash
# Build the out-of-tree OPD2407 modules against a prepared kernel tree.
#
# Usage: ./scripts/build-modules.sh /path/to/linux-7.3.4
#
# The kernel tree must already be configured for OPD2407 (run build-kernel.sh
# at least through `make modules_prepare`). hi846 is in-tree and is built by
# the kernel itself.
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
KDIR="${1:-}"
if [ -z "$KDIR" ] || [ ! -f "$KDIR/Makefile" ]; then
    echo "usage: $0 /path/to/linux-7.3.4" >&2
    exit 2
fi
KDIR="$(cd -- "$KDIR" && pwd)"
jobs="${JOBS:-12}"

for d in camera gpu touch backlight charger; do
    src="$ROOT/kernel/drivers/$d"
    [ -f "$src/Makefile" ] || continue
    echo "== $d =="
    make -C "$KDIR" M="$src" ARCH=arm64 LLVM=1 -j"$jobs" modules
    mkdir -p "$ROOT/output/modules/$d"
    find "$src" -maxdepth 1 -name '*.ko' -exec cp {} "$ROOT/output/modules/$d/" \;
done

echo "== built =="
find "$ROOT/output/modules" -name '*.ko' -printf '%p\n' | sort
