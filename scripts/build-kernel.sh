#!/usr/bin/env bash
# Build Linux 7.3.4 + the OPD2407 patch series + DTB.
#
# Usage: ./scripts/build-kernel.sh /path/to/linux-7.3.4 [release]
#
# The kernel tree must be a clean Linux 7.3.4 source tree. Patches already
# applied are detected and skipped, so the script is safe to re-run.
#
# `release` names the DTB under output/dtb/opd2407-<release>.dtb and defaults
# to scripts/release.txt (currently r238-flash).  It used to be hard-coded to
# r221, so a rebuilt DTB could be renamed or silently overwrite a published
# file (audit §2.9).  Pass the tag of this build explicitly when cutting a
# release.
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
KDIR="${1:-}"
RELEASE="${2:-${OPD_RELEASE:-}}"
if [ -z "$RELEASE" ] && [ -f "$ROOT/scripts/release.txt" ]; then
    RELEASE="$(tr -d '[:space:]' < "$ROOT/scripts/release.txt")"
fi
RELEASE="${RELEASE:-r221}"
case "$RELEASE" in
    *[!A-Za-z0-9._-]*|'')
        echo "error: release tag '$RELEASE' must contain only A-Z a-z 0-9 . _ -" >&2
        exit 2
        ;;
esac

if [ -z "$KDIR" ] || [ ! -f "$KDIR/Makefile" ]; then
    echo "usage: $0 /path/to/linux-7.3.4 [release]" >&2
    exit 2
fi
KDIR="$(cd -- "$KDIR" && pwd)"
jobs="${JOBS:-12}"

# Kbuild runs `bc` to generate include/generated/timeconst.h.  Without it the
# build dies deep inside Kbuild with a bare "bc: command not found"; fail
# early with the actual dependency instead.  A compatible script earlier in
# PATH is enough (build.md documents the minimal alternative).
if ! command -v bc >/dev/null 2>&1; then
    echo "error: kbuild needs 'bc' to generate include/generated/timeconst.h" >&2
    echo "       install bc (Arch: sudo pacman -S bc) or put a compatible script in PATH" >&2
    exit 1
fi

grep -q '^VERSION = 7' "$KDIR/Makefile" || echo "warning: expected Linux 7.x source tree" >&2

# Reproducible build (audit B-04).  Everything that ends up inside Image and
# the modules is derived from these: the UTC stamp kills __DATE__/__TIME__ and
# the uts release date, the build user/host kill the "user@host" in
# /proc/version, and -ffile-prefix-map strips the absolute build directory out
# of __FILE__ and debug info, so two checkouts at different paths produce the
# same bytes.  Override any of them from the environment when bisecting.
if [ -z "${SOURCE_DATE_EPOCH:-}" ]; then
    SOURCE_DATE_EPOCH="$(git -C "$ROOT" log -1 --format=%ct 2>/dev/null || true)"
    # No git (a source export): pin to the config's documented date instead of
    # "now", otherwise every build differs.
    SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-1765339200}"
fi
export SOURCE_DATE_EPOCH
export KBUILD_BUILD_TIMESTAMP="$(date -u -d "@$SOURCE_DATE_EPOCH" '+%Y-%m-%d %H:%M:%S')"
export KBUILD_BUILD_USER="${KBUILD_BUILD_USER:-opd2407}"
export KBUILD_BUILD_HOST="${KBUILD_BUILD_HOST:-opd2407}"
export KCFLAGS="-ffile-prefix-map=$KDIR=. ${KCFLAGS:-}"
echo "reproducible build: SOURCE_DATE_EPOCH=$SOURCE_DATE_EPOCH KBUILD_BUILD_TIMESTAMP=$KBUILD_BUILD_TIMESTAMP"
if command -v clang >/dev/null 2>&1; then
    echo "compiler: $(clang --version | head -1)"
fi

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
# The stamp lives outside the kernel tree, keyed by the tree's absolute path
# (audit C-17): a stamp written inside the tree survives a copy, and then a
# reverted or partially applied copy would be silently skipped.  A copied tree
# simply has no stamp and falls back to the reverse dry-run.
STAMP_DIR="$ROOT/build/stamps"
mkdir -p "$STAMP_DIR"
STAMP_KEY="$(cd "$KDIR" && pwd -P | sha256sum | cut -c1-16)"
STAMP="$STAMP_DIR/$STAMP_KEY"
stamp_has() { [ -f "$STAMP" ] && grep -qxF "$1" "$STAMP"; }
stamp_add() {
    [ -f "$STAMP" ] || printf '# %s\n' "$(cd "$KDIR" && pwd -P)" > "$STAMP"
    printf '%s\n' "$1" >> "$STAMP"
}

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
# A unique localversion puts this release's modules in a new /lib/modules
# directory; reusing 7.3.4 lets stale r252 modules shadow the package (audit
# RC-15).  Keep LOCALVERSION_AUTO off so the directory is reproducible.
sed -i -e "s#^CONFIG_LOCALVERSION=.*#CONFIG_LOCALVERSION=\"-$RELEASE\"#" \
    -e 's#^CONFIG_LOCALVERSION_AUTO=.*#CONFIG_LOCALVERSION_AUTO=n#' "$KDIR/.config"
if ! grep -q '^CONFIG_LOCALVERSION_AUTO=' "$KDIR/.config"; then
    printf 'CONFIG_LOCALVERSION_AUTO=n\n' >> "$KDIR/.config"
fi
grep -q '^CONFIG_LOCALVERSION=' "$KDIR/.config" || {
    echo "error: config lacks CONFIG_LOCALVERSION; cannot set unique kernel release" >&2
    exit 1
}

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
    elif git -C "$KDIR" apply -p1 -R --check "$p" >/dev/null 2>&1; then
        echo "  skip (already applied): $name"
        stamp_add "$sum"
    else
        echo "  apply: $name"
        # git apply, not patch(1): it never applies a hunk with fuzz, so a
        # drifted baseline fails loudly instead of half-applying (audit C-06).
        git -C "$KDIR" apply -p1 --whitespace=nowarn "$p"
        stamp_add "$sum"
    fi
done < <(patch_list)

echo "== build =="
make -C "$KDIR" ARCH=arm64 LLVM=1 olddefconfig
# kernelrelease is a no-sync-config target: sync auto.conf/utsrelease first so
# the check below sees the new localversion instead of the previous build's.
make -C "$KDIR" ARCH=arm64 LLVM=1 prepare >/dev/null
expected_release="$(make -s -C "$KDIR" ARCH=arm64 kernelversion)-$RELEASE"
kernel_release="$(make -s -C "$KDIR" ARCH=arm64 kernelrelease)"
if [ "$kernel_release" != "$expected_release" ]; then
    echo "error: kernelrelease '$kernel_release' != expected '$expected_release'" >&2
    exit 1
fi
echo "kernel release: $kernel_release"
# kbuild only refreshes Module.symvers when it decides modpost is out of
# date.  An incremental `make Image` rewrites it with vmlinux exports; if the
# in-tree modules are already built, the following `make modules` then skips
# modpost and never appends their exports.  External modules (opd-flash,
# mtk-vcp-vdec) fail with "undefined!" against that partial file.  Removing it
# forces one complete modpost pass over vmlinux and every in-tree module.
rm -f "$KDIR/Module.symvers" "$KDIR/vmlinux.symvers"
make -C "$KDIR" ARCH=arm64 LLVM=1 -j"$jobs" Image modules

mkdir -p "$ROOT/output/kernel"
cp "$KDIR/arch/arm64/boot/Image" "$ROOT/output/kernel/Image"
# The OPDL layout puts the DTB at 0x3400000, so Image has 0x2C00000 bytes
# (44 MiB) before it.  Fail here rather than at pack time (audit B-07).
img_max=$((0x3400000 - 0x800000))
img_size=$(stat -c %s "$ROOT/output/kernel/Image")
if [ "$img_size" -gt "$img_max" ]; then
    echo "error: Image is $img_size bytes, over the ${img_max}-byte OPDL slot" >&2
    exit 1
fi
echo "Image -> output/kernel/Image"
sha256sum "$ROOT/output/kernel/Image"

echo "== DTB =="
if command -v dtc >/dev/null; then
    ( cd "$ROOT/kernel/dts" && python3 patch-dts.py >/dev/null )
    python3 "$ROOT/scripts/check-dts.py" >/dev/null
    mkdir -p "$ROOT/output/dtb"
    src_dtb="$ROOT/kernel/dts/opd2407-frontrear.dtb"
    dst_dtb="$ROOT/output/dtb/opd2407-$RELEASE.dtb"
    # A release name is immutable: never silently replace an existing DTB with
    # different bytes.  Pick a fresh scripts/release.txt tag (or pass RELEASE).
    if [ -e "$dst_dtb" ] && ! cmp -s "$src_dtb" "$dst_dtb"; then
        echo "error: $dst_dtb already exists with different contents; choose a fresh release tag" >&2
        exit 1
    fi
    cp "$src_dtb" "$dst_dtb"
    echo "DTB -> output/dtb/opd2407-$RELEASE.dtb"
    sha256sum "$dst_dtb"
else
    echo "dtc not found; skipping DTB rebuild" >&2
fi

echo "== checksums =="
# Refresh output/SHA256SUMS for the artifacts this script (re)generated, so
# `make check` never validates stale hashes (audit §2.9).  Only entries whose
# file exists are emitted; the rest of the baseline (published images/modules)
# is left untouched.  kernel/Image is part of the published baseline now:
# `make check` asserts it is listed, matching README/build.md.
"$ROOT/scripts/update-sums.sh" \
    "kernel/Image" "dtb/opd2407-$RELEASE.dtb" | sed 's/^/  /'