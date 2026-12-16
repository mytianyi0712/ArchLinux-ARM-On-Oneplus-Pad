#!/usr/bin/env bash
# Build the out-of-tree OPD2407 modules against a prepared kernel tree.
#
# Usage: ./scripts/build-modules.sh /path/to/linux-7.3.4 [--lenient] [--no-install-pkg]
#
# The package is a single clean /lib/modules/<release> tree: in-tree modules
# from modules_install plus every declared out-of-tree module under extra/.
# An unsuffixed kernel release (e.g. 7.3.4) is refused because it would reuse
# the old r252 directory and can let stale modules shadow the new package
# (release audit RC-15).  Set OPD_ALLOW_UNSUFFIXED_RELEASE=1 only for a
# deliberate legacy experiment.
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
#   * the VCP trio (mtk_vcp, mtk-vcp-vdec, mtk-vcp-venc) is built by the kernel
#     itself now that CONFIG_MTK_VCP / CONFIG_VIDEO_MEDIATEK_VCP{,_DEC}=m are
#     in the config; this script only publishes and verifies it (audit C-10).
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
KDIR="${1:-}"
LENIENT=0
NOPKG=0
for arg in "${@:2}"; do
    case "$arg" in
        --lenient) LENIENT=1 ;;
        --no-install-pkg) NOPKG=1 ;;
        *) echo "usage: $0 /path/to/linux-7.3.4 [--lenient] [--no-install-pkg]" >&2; exit 2 ;;
    esac
done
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

# Same reproducible-build environment as build-kernel.sh (audit B-04): without
# it every rebuild of an out-of-tree module embeds a fresh timestamp and
# user@host in its .modinfo, so publishing a module changes its hash for no
# reason and the manifest never matches twice.
if [ -z "${SOURCE_DATE_EPOCH:-}" ]; then
    SOURCE_DATE_EPOCH="$(git -C "$ROOT" log -1 --format=%ct 2>/dev/null || true)"
    SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1765339200}"
fi
export SOURCE_DATE_EPOCH
export KBUILD_BUILD_TIMESTAMP="${KBUILD_BUILD_TIMESTAMP:-$(date -u -d "@$SOURCE_DATE_EPOCH" '+%Y-%m-%d %H:%M:%S')}"
export KBUILD_BUILD_USER="${KBUILD_BUILD_USER:-opd2407}"
export KBUILD_BUILD_HOST="${KBUILD_BUILD_HOST:-opd2407}"
export KCFLAGS="-ffile-prefix-map=$KDIR=. ${KCFLAGS:-}"

KREL="$(make -s -C "$KDIR" ARCH=arm64 kernelrelease 2>/dev/null || true)"
KVER="$(make -s -C "$KDIR" ARCH=arm64 kernelversion 2>/dev/null || true)"
[ -n "$KREL" ] && echo "kernel release: $KREL"
if [ -n "$KREL" ] && [ "$KREL" = "$KVER" ] &&
   [ "${OPD_ALLOW_UNSUFFIXED_RELEASE:-0}" != 1 ]; then
    echo "error: refusing to package unsuffixed kernel release '$KREL';" \
         "rebuild with build-kernel.sh and RELEASE=<tag> so modules install" \
         "under a unique /lib/modules/$KREL-<tag> directory" >&2
    exit 1
fi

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
    mkdir -p "$ROOT/output/modules/display"
    if check_mod "$KDIR/drivers/gpu/drm/mediatek/mediatek-drm.ko" mediatek-drm.ko; then
        cp "$KDIR/drivers/gpu/drm/mediatek/mediatek-drm.ko" \
            "$ROOT/output/modules/display/"
        "$ROOT/scripts/update-sums.sh" modules/display/mediatek-drm.ko >/dev/null \
            && echo "  recorded in output/SHA256SUMS"
    else
        fail=1
    fi
fi

# The VCP trio (mtk_vcp, mtk-vcp-vdec, mtk-vcp-venc) is in-tree and enabled by
# CONFIG_MTK_VCP / CONFIG_VIDEO_MEDIATEK_VCP{,_DEC}=m, so `make Image modules`
# builds it with the same vermagic as anything else.  Publish and verify it
# here rather than rebuilding it behind kbuild's back (audit C-10).
vcp_kos="drivers/remoteproc/mtk_vcp.ko \
          drivers/media/platform/mediatek/vcodec/vcp/mtk-vcp-vdec.ko \
          drivers/media/platform/mediatek/vcodec/vcp/mtk-vcp-venc.ko"
if grep -q '^CONFIG_MTK_VCP=m' "$KDIR/.config"; then
    echo "== vcp (in-tree mtk_vcp + mtk-vcp-vdec/venc) =="
    mkdir -p "$ROOT/output/modules/vcp"
    for ko in $vcp_kos; do
        name="$(basename "$ko")"
        if check_mod "$KDIR/$ko" "$name"; then
            cp "$KDIR/$ko" "$ROOT/output/modules/vcp/"
            "$ROOT/scripts/update-sums.sh" "modules/vcp/$name" >/dev/null \
                && echo "  recorded in output/SHA256SUMS"
        else
            fail=1
        fi
    done
else
    echo "error: CONFIG_MTK_VCP is not m in $KDIR/.config; hardware decode/encode" \
         "would have no module (re-run build-kernel.sh after updating the config)" >&2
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

# Publish an installable /lib/modules tree (audit D-19).  The Image and the
# in-tree modules are one release unit: flashing an Image without these leaves
# VENC/VDEC in -EPROBE_DEFER and /dev/video2,3 missing.  `modules_install`
# also carries modules.builtin / modules.order, which a hand-copied directory
# lacks and depmod warns about.
if [ "$fail" = 0 ] && [ "$NOPKG" = 0 ]; then
    rel="${KREL:-$(make -s -C "$KDIR" ARCH=arm64 LLVM=1 kernelrelease)}"
    stage="$ROOT/build/modules-root"
    rm -rf "$stage"
    mkdir -p "$stage"
    echo "== install package (modules_install -> output/modules/install) =="
    make -C "$KDIR" ARCH=arm64 LLVM=1 INSTALL_MOD_PATH="$stage" \
        INSTALL_MOD_STRIP=1 modules_install >/dev/null || fail=1
    # modules_install creates build/source symlinks back to the host kernel
    # tree.  They are host-specific, unnecessary at runtime, and would make a
    # "clean" install package depend on (and potentially expose) the builder.
    rm -f "$stage/lib/modules/$rel/build" "$stage/lib/modules/$rel/source"

    # Put every declared out-of-tree module into the same clean tree.  Do not
    # copy from output/modules/*/*.ko: stale published directories can contain
    # legacy duplicates (audit RC-15).  Strip debug info like modules_install
    # does for in-tree modules.
    if [ "$fail" = 0 ]; then
        strip_tool=""
        if command -v llvm-strip >/dev/null 2>&1; then
            strip_tool="llvm-strip"
        elif command -v aarch64-linux-gnu-strip >/dev/null 2>&1; then
            strip_tool="aarch64-linux-gnu-strip"
        else
            echo "error: no llvm-strip or aarch64-linux-gnu-strip to package out-of-tree modules" >&2
            fail=1
        fi
        for d in "${MODULE_DIRS[@]}"; do
            src="$ROOT/kernel/drivers/$d"
            [ -f "$src/Makefile" ] || continue
            while IFS= read -r ko; do
                [ -n "$ko" ] || continue
                if [ ! -f "$src/$ko" ]; then
                    echo "error: declared out-of-tree module missing: $src/$ko" >&2
                    fail=1
                    continue
                fi
                dest="$stage/lib/modules/$rel/extra/${OUTDIR[$d]}/$ko"
                mkdir -p "$(dirname "$dest")"
                cp "$src/$ko" "$dest"
                if [ -n "$strip_tool" ]; then
                    "$strip_tool" --strip-debug "$dest" || fail=1
                fi
            done < <(declared_ko "$src/Makefile")
        done
    fi

    if [ "$fail" = 0 ]; then
        # Rebuild the release's module index *inside the package* after adding
        # the out-of-tree modules.  modules_install + depmod runs before they
        # exist, so without this the tar's modules.dep/modules.alias do not
        # mention extra/* and modprobe <name> cannot resolve them on the device
        # (the gate would still pass only because it runs depmod itself).
        depmod -b "$stage" "$rel" || fail=1
    fi

    pkg="$ROOT/output/modules/install/modules-$rel.tar"
    if [ "$fail" = 0 ]; then
        mkdir -p "$(dirname "$pkg")"
        # Archive members are lib/modules/<release>/... so the package can be
        # unpacked at / directly (tar -xf pkg -C /).
        tar -C "$stage" --mtime="@$SOURCE_DATE_EPOCH" --sort=name \
            --owner=0 --group=0 --numeric-owner \
            -cf "$pkg" "lib/modules/$rel" || fail=1
        for f in modules.builtin modules.order kernel/drivers/remoteproc/mtk_vcp.ko; do
            tar -tf "$pkg" "lib/modules/$rel/$f" >/dev/null 2>&1 || {
                echo "error: $pkg lacks lib/modules/$rel/$f" >&2
                fail=1
            }
        done
    fi
    if [ "$fail" = 0 ]; then
        gate_args=(--package "$pkg" --release "$rel" --work-dir "$ROOT/build")
        if [ -n "${OPD_BASELINE_MODULES_TAR:-}" ]; then
            gate_args+=(--baseline-tar "$OPD_BASELINE_MODULES_TAR")
        fi
        python3 "$ROOT/scripts/check-modules-package.py" "${gate_args[@]}" || fail=1
    fi
    if [ "$fail" = 0 ]; then
        "$ROOT/scripts/update-sums.sh" "modules/install/modules-$rel.tar" >/dev/null \
            && echo "  $(du -h "$pkg" | cut -f1)\t$pkg (recorded in output/SHA256SUMS)"
    fi
fi

[ "$fail" = 0 ] || { echo "build-modules: FAILED" >&2; exit 1; }
