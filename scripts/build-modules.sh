#!/usr/bin/env bash
# Build the out-of-tree OPD2407 modules against a prepared kernel tree.
#
# Usage: ./scripts/build-modules.sh /path/to/linux-7.3.4 [--lenient]
#
# The kernel tree must already be configured for OPD2407 and built through
# `make modules` (build-kernel.sh does this).  `make modules_prepare` alone is
# not enough: it does not write the in-tree module symbol versions that
# external modules such as opd-flash need (e.g. v4l2-flash-led-class).  hi846
# is in-tree and is built by the kernel itself.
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
#   * the VCP trio (mtk_vcp, mtk-vcp-vdec, mtk-vcp-venc) is built and published
#     here instead of by hand: its Kconfig symbols stay unset in .config, so
#     `make Image modules` never produced them (audit §22.32.4).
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

# External modules are linked against the kernel tree's top-level
# Module.symvers.  A full `make modules` writes vmlinux and in-tree module
# exports there; an incremental/partial build can leave a vmlinux-only file,
# and every external module then fails modpost with undefined symbols (this
# is what forced the flash/VDEC builds to pass KBUILD_EXTRA_SYMBOLS by hand).
# Rebuild the symbol table when modules.order is missing or the file has no
# module provider.  This is a generic kbuild consistency check, not a
# flash-specific workaround.
if [ ! -s "$KDIR/modules.order" ] || [ ! -f "$KDIR/Module.symvers" ] ||
   ! awk '$3 != "vmlinux" { found = 1 } END { exit !found }' "$KDIR/Module.symvers"; then
    echo "== in-tree module symbols =="
    if ! command -v bc >/dev/null 2>&1; then
        echo "error: rebuilding in-tree modules needs 'bc' (timeconst.h)" >&2
        echo "       install bc (Arch: sudo pacman -S bc) or run build-kernel.sh on a host that has it" >&2
        exit 1
    fi
    rm -f "$KDIR/Module.symvers"
    if ! make -C "$KDIR" ARCH=arm64 LLVM=1 -j"$jobs" modules; then
        echo "error: failed to build in-tree modules / Module.symvers" >&2
        echo "       run build-kernel.sh or: make -C $KDIR ARCH=arm64 LLVM=1 modules" >&2
        exit 1
    fi
fi
if [ -s "$KDIR/modules.order" ] &&
   ! awk '$3 != "vmlinux" { found = 1 } END { exit !found }' "$KDIR/Module.symvers"; then
    echo "error: $KDIR/Module.symvers has no in-tree module symbols" >&2
    exit 1
fi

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

# DVFSRC is in-tree and only binds when the board DTS enables the node.  Ship
# it next to the other core modules so enabling the provider does not need a
# second build.  It stays INIT-only until the regulator/ICC consumers exist.
if grep -q '^CONFIG_MTK_DVFSRC=m' "$KDIR/.config"; then
    echo "== core (in-tree mtk-dvfsrc) =="
    rm -f "$KDIR/drivers/soc/mediatek/mtk-dvfsrc.ko"
    make -C "$KDIR" M="$KDIR/drivers/soc/mediatek" ARCH=arm64 LLVM=1 -j"$jobs" modules
    mkdir -p "$ROOT/output/modules/core"
    if check_mod "$KDIR/drivers/soc/mediatek/mtk-dvfsrc.ko" mtk-dvfsrc.ko; then
        cp "$KDIR/drivers/soc/mediatek/mtk-dvfsrc.ko" "$ROOT/output/modules/core/"
        "$ROOT/scripts/update-sums.sh" modules/core/mtk-dvfsrc.ko >/dev/null \
            && echo "  recorded in output/SHA256SUMS"
    else
        fail=1
    fi

    if grep -q '^CONFIG_REGULATOR_MTK_DVFSRC=m' "$KDIR/.config"; then
        rm -f "$KDIR/drivers/regulator/mtk-dvfsrc-regulator.ko"
        make -C "$KDIR" M="$KDIR/drivers/regulator" ARCH=arm64 LLVM=1 -j"$jobs" \
            KBUILD_EXTRA_SYMBOLS="$KDIR/drivers/soc/mediatek/Module.symvers" modules
        if check_mod "$KDIR/drivers/regulator/mtk-dvfsrc-regulator.ko" \
                     mtk-dvfsrc-regulator.ko; then
            cp "$KDIR/drivers/regulator/mtk-dvfsrc-regulator.ko" \
                "$ROOT/output/modules/core/"
            "$ROOT/scripts/update-sums.sh" modules/core/mtk-dvfsrc-regulator.ko >/dev/null \
                && echo "  recorded in output/SHA256SUMS"
        else
            fail=1
        fi
    fi
fi

if grep -q '^CONFIG_INTERCONNECT_MTK_MT8196=m' "$KDIR/.config"; then
    echo "== core (in-tree interconnect) =="
    rm -f "$KDIR/drivers/interconnect/mediatek/icc-emi.ko" \
          "$KDIR/drivers/interconnect/mediatek/mt8196.ko"
    make -C "$KDIR" M="$KDIR/drivers/interconnect/mediatek" ARCH=arm64 LLVM=1 -j"$jobs" \
        KBUILD_EXTRA_SYMBOLS="$KDIR/drivers/soc/mediatek/Module.symvers" modules
    for m in icc-emi.ko mt8196.ko; do
        if check_mod "$KDIR/drivers/interconnect/mediatek/$m" "$m"; then
            cp "$KDIR/drivers/interconnect/mediatek/$m" "$ROOT/output/modules/core/"
            "$ROOT/scripts/update-sums.sh" "modules/core/$m" >/dev/null \
                && echo "  recorded in output/SHA256SUMS"
        else
            fail=1
        fi
    done
fi

if grep -q '^CONFIG_DRM_MEDIATEK=m' "$KDIR/.config"; then
    echo "== display (in-tree mediatek-drm) =="
    rm -f "$KDIR/drivers/gpu/drm/mediatek/mediatek-drm.ko"
    make -C "$KDIR" M="$KDIR/drivers/gpu/drm/mediatek" ARCH=arm64 LLVM=1 -j"$jobs" modules
    if check_mod "$KDIR/drivers/gpu/drm/mediatek/mediatek-drm.ko" mediatek-drm.ko; then
        cp "$KDIR/drivers/gpu/drm/mediatek/mediatek-drm.ko" \
            "$ROOT/output/modules/display/"
        "$ROOT/scripts/update-sums.sh" modules/display/mediatek-drm.ko >/dev/null \
            && echo "  recorded in output/SHA256SUMS"
    else
        fail=1
    fi
fi

# The VCP front-ends are in-tree too, but their Kconfig symbols are tristate
# and unset in .config, so `make Image modules` never builds them and hardware
# decode/encode was only reachable through the hand-run commands in
# docs/vcp-encode.md (audit §22.32.4).  Build the trio here from the same tree
# as the kernel so vermagic matches, and publish all three together: a
# front-end without its mtk_vcp core would load and then fail every session.
if [ -f "$KDIR/drivers/remoteproc/mtk_vcp.c" ]; then
    echo "== vcp (in-tree mtk_vcp + mtk-vcp-vdec/venc) =="
    mkdir -p "$ROOT/output/modules/vcp"
    vcp_dir="$KDIR/drivers/media/platform/mediatek/vcodec/vcp"
    rm -f "$KDIR/drivers/remoteproc/mtk_vcp.ko" "$vcp_dir"/mtk-vcp-v*.ko
    vcp_ok=1
    if ! make -C "$KDIR" M="$KDIR/drivers/remoteproc" ARCH=arm64 LLVM=1 \
              -j"$jobs" CONFIG_MTK_VCP=m modules; then
        echo "error: building mtk_vcp.ko failed (see the make output above)" >&2
        vcp_ok=0
    elif ! check_mod "$KDIR/drivers/remoteproc/mtk_vcp.ko" mtk_vcp.ko; then
        vcp_ok=0
    fi
    # The front-ends need mtk_vcp's exports; the core build above just wrote
    # the matching Module.symvers.  CONFIG_VIDEO_MEDIATEK_VCP_DEC covers both
    # the decoder and the encoder front-end (the encoder is added by patch
    # 17-venc-frontend.patch).
    if [ "$vcp_ok" = 1 ] && ! make -C "$KDIR" M="$vcp_dir" ARCH=arm64 LLVM=1 \
              -j"$jobs" CONFIG_VIDEO_MEDIATEK_VCP=m \
              CONFIG_VIDEO_MEDIATEK_VCP_DEC=m \
              KBUILD_EXTRA_SYMBOLS="$KDIR/drivers/remoteproc/Module.symvers" \
              modules; then
        echo "error: building the vcp codec front-ends failed" >&2
        vcp_ok=0
    fi
    if [ "$vcp_ok" = 1 ]; then
        for ko in drivers/remoteproc/mtk_vcp.ko \
                  drivers/media/platform/mediatek/vcodec/vcp/mtk-vcp-vdec.ko \
                  drivers/media/platform/mediatek/vcodec/vcp/mtk-vcp-venc.ko; do
            name="$(basename "$ko")"
            if check_mod "$KDIR/$ko" "$name"; then
                cp "$KDIR/$ko" "$ROOT/output/modules/vcp/"
                "$ROOT/scripts/update-sums.sh" "modules/vcp/$name" >/dev/null \
                    && echo "  recorded in output/SHA256SUMS"
            else
                vcp_ok=0
            fi
        done
    fi
    [ "$vcp_ok" = 1 ] || fail=1
elif [ "$LENIENT" = 1 ]; then
    echo "warning: mtk_vcp source missing; vcp modules skipped" >&2
else
    echo "error: mtk_vcp.c missing (run build-kernel.sh first); hardware" \
         "decode/encode would have no module" >&2
    fail=1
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