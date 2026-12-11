#!/bin/sh
# Build libcamera's ipa_soft_simple.so out-of-tree against the libcamera
# 0.7.2 installed on the target (Arch Linux ARM), carrying the local hi846
# sensor helper:
#
#   src/ipa/libipa/camera_sensor_helper.cpp
#       CameraSensorHelperHi846 (analogue gain = 1 + code/16 for codes
#       0-240 step 8, black level 4096 = 64 at 10 bits).  Without it the
#       soft IPA logs "Failed to create camera sensor helper for hi846"
#       and AGC/AWB operate on raw gain codes instead of real gains.
#
# usage: build-libcamera-ipa.sh <libcamera-source-tree> [--install]
#
# The tree must be libcamera v0.7.2, the version installed on the target
# (0.7.2-4):
#   git clone --depth 1 --branch v0.7.2 https://git.libcamera.org/libcamera/libcamera.git
# Run this on the target: it needs g++ with C++20, pkg-config and the
# libcamera/libcamera-base development files.  Only the simple IPA is
# rebuilt; the generated interface header (soft_ipa_interface.h) and
# version.h are taken from the installed package (same v0.7.2), every
# other header from the tree.  The previous module is kept as
# ipa_soft_simple.so.pre-hi846 next to the installed one.
set -eu

SRC=${1:?usage: build-libcamera-ipa.sh <libcamera-source-tree> [--install]}
INSTALL=${2:-}
HERE=$(cd "$(dirname "$0")" && pwd)
PATCHDIR=$HERE/../rootfs/patches/libcamera

[ -f "$SRC/src/ipa/simple/soft_simple.cpp" ] || {
	echo "not a libcamera source tree: $SRC" >&2
	exit 1
}

apply() {
	if patch -p1 -d "$SRC" --dry-run < "$1" >/dev/null 2>&1; then
		patch -p1 -d "$SRC" < "$1"
	else
		echo "patch $(basename "$1") already applied (or does not apply); building as-is"
	fi
}

for p in "$PATCHDIR"/*.patch; do
	[ -f "$p" ] || continue
	apply "$p"
done

cd "$SRC"
g++ -std=c++20 -O2 -fPIC -shared -DLIBCAMERA_BASE_PRIVATE -o ipa_soft_simple.so \
	src/ipa/simple/ipa_context.cpp \
	src/ipa/simple/soft_simple.cpp \
	src/ipa/simple/algorithms/*.cpp \
	src/ipa/libipa/*.cpp \
	-Iinclude -Isrc -Isrc/ipa -Isrc/ipa/simple \
	-I/usr/include/libcamera -I/usr/include/libcamera/libcamera \
	-I/usr/include/libcamera/libcamera/ipa \
	$(pkg-config --cflags --libs libcamera libcamera-base)

echo "built: $SRC/ipa_soft_simple.so"
sha256sum ipa_soft_simple.so

if [ "$INSTALL" = "--install" ]; then
	DEST=/usr/lib/libcamera/ipa/ipa_soft_simple.so
	if [ ! -e "$DEST.pre-hi846" ]; then
		cp -a "$DEST" "$DEST.pre-hi846"
	fi
	install -m 755 ipa_soft_simple.so "$DEST"
	echo "installed: $DEST (previous: $DEST.pre-hi846)"
fi