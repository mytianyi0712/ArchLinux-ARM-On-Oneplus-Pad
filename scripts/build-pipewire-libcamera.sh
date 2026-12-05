#!/bin/sh
# Build the PipeWire camera plugins with the local fixes:
#
#   spa/plugins/libcamera/libspa-libcamera.so
#       advertise only 1632x1224 (full field of view) and 24 fps;
#   gstreamer-1.0/libgstpipewire.so
#       do not tear down the stream when a renegotiation carries caps that
#       the running stream already satisfies (camerabin relinks its video
#       branch at start-capture).
#
# usage: build-pipewire-libcamera.sh <pipewire-source-tree> [--install]
#
# The tree must match the pipewire version installed on the target
# (1.6.11 as of r238). It can come from the distro package sources or
# from https://gitlab.freedesktop.org/pipewire/pipewire/-/archive/1.6.11/pipewire-1.6.11.tar.gz
set -eu

SRC=${1:?usage: $0 <pipewire-source-tree> [--install]}
INSTALL=${2:-}
HERE=$(cd "$(dirname "$0")" && pwd)
PATCHDIR=$HERE/../rootfs/patches/pipewire-libcamera
SPAPATCH=$PATCHDIR/0001-libcamera-source-full-fov.patch
GSTPATCH=$PATCHDIR/0002-gstpipewiresrc-skip-redundant-renegotiation.patch

[ -f "$SRC/spa/plugins/libcamera/libcamera-source.cpp" ] || {
	echo "not a pipewire source tree: $SRC" >&2
	exit 1
}

apply() {
	if patch -p1 -d "$SRC" --dry-run < "$1" >/dev/null 2>&1; then
		patch -p1 -d "$SRC" < "$1"
	else
		echo "patch $(basename "$1") already applied (or does not apply); building as-is"
	fi
}
apply "$SPAPATCH"
apply "$GSTPATCH"

# --- SPA libcamera node ---------------------------------------------------
cd "$SRC/spa/plugins/libcamera"
${CXX:-g++} -std=c++20 -O2 -fPIC -shared \
	-o libspa-libcamera.so \
	libcamera.c libcamera-manager.cpp libcamera-device.cpp libcamera-source.cpp \
	-I/usr/include/spa-0.2 -I/usr/include/pipewire-0.3 \
	$(pkg-config --cflags libcamera) \
	-lcamera -lcamera-base -lpthread

echo "built: $SRC/spa/plugins/libcamera/libspa-libcamera.so"
sha256sum libspa-libcamera.so

# --- GStreamer pipewiresrc plugin ----------------------------------------
# The plugin's headers include <gst/gstpipewire*.h>, so the build directory
# needs a "gst" entry that points back at itself.  A minimal config.h is
# enough for this plugin; it only defines package strings and the optional
# GStreamer feature switches.
GSTBUILD=$SRC/.build-gst
rm -rf "$GSTBUILD"
mkdir -p "$GSTBUILD"
cp "$SRC"/src/gst/*.c "$SRC"/src/gst/*.h "$GSTBUILD/"
: > "$GSTBUILD/config.h"
{
	echo '#define PACKAGE "pipewire"'
	echo '#define PACKAGE_NAME "PipeWire"'
	echo '#define PACKAGE_VERSION "1.6.11"'
	echo '#define VERSION "1.6.11"'
	echo '#define GETTEXT_PACKAGE "pipewire"'
	echo '#define HAVE_GSTREAMER_DEVICE_PROVIDER 1'
	echo '#define HAVE_GSTREAMER_SHM_ALLOCATOR 1'
} >> "$GSTBUILD/config.h"
ln -s . "$GSTBUILD/gst"
cd "$GSTBUILD"
${CC:-gcc} -shared -fPIC -O2 -DHAVE_CONFIG_H \
	-o libgstpipewire.so ./*.c -I"$GSTBUILD" \
	$(pkg-config --cflags --libs gstreamer-1.0 gstreamer-base-1.0 \
		gstreamer-video-1.0 gstreamer-audio-1.0 gstreamer-allocators-1.0 \
		libpipewire-0.3)

echo "built: $GSTBUILD/libgstpipewire.so"
sha256sum libgstpipewire.so

if [ "$INSTALL" = "--install" ]; then
	SPA=/usr/lib/spa-0.2/libcamera/libspa-libcamera.so
	GST=/usr/lib/gstreamer-1.0/libgstpipewire.so
	for f in "$SPA" "$GST"; do
		if [ ! -f "$f.dist" ]; then
			cp -a "$f" "$f.dist"
		fi
	done
	install -m755 "$SRC/spa/plugins/libcamera/libspa-libcamera.so" "$SPA"
	install -m755 "$GSTBUILD/libgstpipewire.so" "$GST"
	echo "installed: $SPA and $GST (originals kept as *.dist)"
	echo "restart WirePlumber and the application as the session user, e.g."
	echo "  systemctl --user restart wireplumber"
fi
