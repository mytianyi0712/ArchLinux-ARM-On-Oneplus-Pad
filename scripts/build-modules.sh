#!/usr/bin/env bash
# Build the out-of-tree OPD2407 modules against a prepared kernel tree.
#
# Usage: ./scripts/build-modules.sh /path/to/linux-7.3.4 [--lenient]
#
# The kernel tree must already be configured for OPD2407 (run build-kernel.sh
# at least through `make modules_prepare`). hi846 is in-tree and is built by
# the kernel itself.
#
# Fixes vs the old script (audit §2.4/§2.9):
#   * touch is no longer built: kernel/drivers/touch is the r215 copy that the
#     merged driver in 03-display.patch superseded.  Building it produced a
#     second opd-touch-p1.ko that fights the panel driver for the same SPI
#     modalias ("Driver already registered").
#   * thermal-probe is built too, so the module list matches the tree.
#   * a missing source directory is an error (--lenient downgrades to a
#     warning) instead of a silent `continue`.
#   * modules this script produced before but that are no longer declared are
#     removed from output (tracked in output/modules/<sub>/.built-modules), so
#     a rename cannot leave an installable stale .ko; published in-tree modules
#     in the same directory (camera/hi846.ko, core/*.ko) are never touched.
#   * every expected .ko is verified to exist after the build, and its
#     vermagic is compared with the kernel tree's release.
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
KDIR="${1:-}"
LENIENT=0
[ "${2:-}" = "--lenient" ] && LENIENT=1
[ "${MODULES_LENIENT:-0}" = 1 ] && LENIENT=1

if [ -z "$KDIR" ] || [ ! -f "$KDIR/Makefile" ]; then
    echo "usage: $0 /path/to/linux-7.3.4 [--lenient]" >&2
    exit 2
fi
KDIR="$(cd -- "$KDIR" && pwd)"
jobs="${JOBS:-12}"

# source dir -> output subdir.  backlight/charger go to core/ because that is
# where the published baseline keeps them (output/README.md); writing them to
# output/modules/backlight instead would create a second install location.
declare -A OUTDIR=(
    [camera]=camera
    [gpu]=gpu
    [backlight]=core
    [charger]=core
    [thermal-probe]=thermal
    [sensors]=sensors
    [wifi]=wifi
    [flash]=leds
)
# touch is deliberately absent: see the header.
MODULE_DIRS=(camera gpu backlight charger thermal-probe sensors wifi flash)

KREL="$(make -s -C "$KDIR" ARCH=arm64 kernelrelease 2>/dev/null || true)"
[ -n "$KREL" ] && echo "kernel release: $KREL"

check_mod() {
    # $1 = .ko path, $2 = expected module name (file stem)
    local ko="$1" want="${2%.ko}"
    [ -f "$ko" ] || { echo "error: expected $ko was not produced" >&2; return 1; }
    if command -v modinfo >/dev/null; then
        local vm
        vm="$(modinfo -F vermagic "$ko" 2>/dev/null | awk '{print $1}')"
        if [ -n "$vm" ] && [ -n "$KREL" ] && [ "$vm" != "$KREL" ]; then
            echo "error: $ko vermagic '$vm' != kernel '$KREL'; it cannot load" >&2
            return 1
        fi
    fi
    printf '  ok %-34s %s\n' "$(basename "$ko")" \
        "$(sha256sum "$ko" | cut -d' ' -f1)"
}

# Expected module objects declared by a directory's Makefile (obj-m += x.o and
# obj-$(CONFIG_...) += y.o), one .ko name per line.
declared_ko() {
    awk '
        /^[[:space:]]*obj-(\$\([^)]*\)|m)[[:space:]]*\+?=/ {
            # strip everything up to the +=
            line = $0
            sub(/^[^+]*\+=[[:space:]]*/, "", line)
            n = split(line, a, /[[:space:]]+/)
            for (i = 1; i <= n; i++)
                if (a[i] ~ /\.o$/) { sub(/\.o$/, ".ko", a[i]); print a[i] }
        }' "$1" | LC_ALL=C sort -u
}

fail=0
# Several source dirs can publish into the same output dir (backlight and
# charger both go to core/).  The stale sweep and the manifest write must run
# once per output dir, otherwise the second source dir deletes the .ko the
# first one just built and rewrites the manifest with only its own entries.
declare -A od_seen=()
for d in "${MODULE_DIRS[@]}"; do
    src="$ROOT/kernel/drivers/$d"
    od="$ROOT/output/modules/${OUTDIR[$d]}"
    if [ ! -f "$src/Makefile" ]; then
        if [ "$LENIENT" = 1 ]; then
            echo "warning: $src/Makefile missing; skipping $d" >&2
            continue
        fi
        echo "error: $src/Makefile missing (module list and tree disagree;" \
             "pass --lenient to skip)" >&2
        fail=1
        continue
    fi

    mapfile -t kos < <(declared_ko "$src/Makefile")
    if [ "${#kos[@]}" -eq 0 ]; then
        echo "warning: $src/Makefile declares no obj-m module; skipping" >&2
        continue
    fi

    echo "== $d -> output/modules/${OUTDIR[$d]} =="
    mkdir -p "$od"

    manifest="$od/.built-modules"

    # Clear the old .ko of this directory before building (audit §2.9), so a
    # module that was renamed or dropped cannot linger and be installed as if
    # current.  The files this script produced are known from the manifest;
    # anything else here (camera/hi846.ko, core/backlight.ko, core/uinput.ko …)
    # is a published in-tree module and is left alone.  The cleared files are
    # kept in a temp dir and put back if the build fails, so a broken build
    # does not destroy the published baseline.
    backup="$(mktemp -d "${TMPDIR:-/tmp}/opd-ko.XXXXXX")"
    touched=()
    if [ -z "${od_seen[$od]:-}" ]; then
        od_seen[$od]=1
        rm -f "$manifest.new"
        if [ -f "$manifest" ]; then
            while IFS= read -r old; do
                [ -n "$old" ] || continue
                [ -f "$od/$old" ] || continue
                cp -p "$od/$old" "$backup/$old"
                rm -f "$od/$old"
                touched+=("$old")
            done < "$manifest"
        fi
    fi
    for ko in "${kos[@]}"; do
        if [ -f "$od/$ko" ] && [ ! -f "$backup/$ko" ]; then
            cp -p "$od/$ko" "$backup/$ko"
        fi
        [ -f "$od/$ko" ] && rm -f "$od/$ko"
        [ -f "$backup/$ko" ] && touched+=("$ko")
    done
    rm -f "$src"/*.ko

    if ! make -C "$KDIR" M="$src" ARCH=arm64 LLVM=1 -j"$jobs" modules; then
        echo "error: building $d failed (see the make output above)" >&2
        # Restore the .ko we cleared so the failed build leaves the published
        # modules in place; restore is idempotent.
        for ko in "${touched[@]}"; do
            [ -f "$backup/$ko" ] && cp -p "$backup/$ko" "$od/$ko"
        done
        rm -rf "$backup"
        fail=1
        continue
    fi

    for ko in "${kos[@]}"; do
        if check_mod "$src/$ko" "$ko"; then
            cp "$src/$ko" "$od/"
            printf '%s\n' "$ko" >> "$manifest.new"
        else
            fail=1
        fi
    done
    rm -rf "$backup"
done

# Flush one manifest per output dir, now that every source dir publishing into
# it has been built.
for od in "${!od_seen[@]}"; do
    manifest="$od/.built-modules"
    if [ -f "$manifest.new" ]; then
        LC_ALL=C sort -u "$manifest.new" > "$manifest"
        rm -f "$manifest.new"
    fi
done

# LVTS is an in-tree driver shipped as a module; patch 12 makes it usable on
# MT6897.  Build it against the same prepared tree as the out-of-tree modules.
if [ -f "$KDIR/drivers/thermal/mediatek/lvts_thermal.c" ] &&
   grep -q '^CONFIG_MTK_LVTS_THERMAL=m' "$KDIR/.config"; then
    echo "== thermal (in-tree lvts) =="
    rm -f "$KDIR/drivers/thermal/mediatek/lvts_thermal.ko"
    make -C "$KDIR" M="$KDIR/drivers/thermal/mediatek" ARCH=arm64 LLVM=1 -j"$jobs" modules
    mkdir -p "$ROOT/output/modules/thermal"
    # Copy only after the new .ko is verified, so a failed build leaves the
    # published lvts_thermal.ko in place.
    if check_mod "$KDIR/drivers/thermal/mediatek/lvts_thermal.ko" lvts_thermal.ko; then
        cp "$KDIR/drivers/thermal/mediatek/lvts_thermal.ko" "$ROOT/output/modules/thermal/"
        "$ROOT/scripts/update-sums.sh" modules/thermal/lvts_thermal.ko >/dev/null \
            && echo "  recorded in output/SHA256SUMS"
    else
        fail=1
    fi
else
    if [ "$LENIENT" = 1 ]; then
        echo "warning: lvts_thermal source or =m config missing; skipped" >&2
    else
        echo "error: lvts_thermal needs $KDIR/drivers/thermal/mediatek/lvts_thermal.c" \
             "and CONFIG_MTK_LVTS_THERMAL=m (run build-kernel.sh first)" >&2
        fail=1
    fi
fi

# zram/zsmalloc are in-tree as well, but they are product modules:
# opd-zram.service creates the compressed swap device and logs "zram module
# unavailable" (then boots without swap) when the module was never published.
# Build them from the same tree as the kernel so vermagic matches, and publish
# next to the other in-tree modules in output/modules/core/.
if grep -q '^CONFIG_ZRAM=m' "$KDIR/.config"; then
    echo "== core (in-tree zram/zsmalloc) =="
    mkdir -p "$ROOT/output/modules/core"
    for d in mm drivers/block/zram; do
        make -C "$KDIR" M="$KDIR/$d" ARCH=arm64 LLVM=1 -j"$jobs" modules
    done
    for ko in mm/zsmalloc.ko drivers/block/zram/zram.ko; do
        name="$(basename "$ko")"
        if check_mod "$KDIR/$ko" "$name"; then
            cp "$KDIR/$ko" "$ROOT/output/modules/core/"
            "$ROOT/scripts/update-sums.sh" "modules/core/$name" >/dev/null \
                && echo "  recorded in output/SHA256SUMS"
        else
            fail=1
        fi
    done
else
    if [ "$LENIENT" = 1 ]; then
        echo "warning: CONFIG_ZRAM=m missing; zram modules skipped" >&2
    else
        echo "error: CONFIG_ZRAM=m missing; opd-zram.service would have no module" >&2
        fail=1
    fi
fi

echo "== built =="
find "$ROOT/output/modules" -name '*.ko' -printf '%p\n' | sort

# Record the modules this run (re)built so `make check` covers them.
if [ "$fail" = 0 ]; then
    rels=()
    for d in "${MODULE_DIRS[@]}"; do
        [ -f "$ROOT/kernel/drivers/$d/Makefile" ] || continue
        while IFS= read -r ko; do
            [ -n "$ko" ] && rels+=("modules/${OUTDIR[$d]}/$ko")
        done < <(declared_ko "$ROOT/kernel/drivers/$d/Makefile")
    done
    [ "${#rels[@]}" -gt 0 ] && "$ROOT/scripts/update-sums.sh" "${rels[@]}" >/dev/null
fi

[ "$fail" = 0 ] || { echo "build-modules: FAILED" >&2; exit 1; }