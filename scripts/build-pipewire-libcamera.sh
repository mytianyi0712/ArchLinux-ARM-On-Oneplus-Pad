#!/bin/sh
# Build the SPA libcamera plugin with the frame-rate / default-size fix.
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
PATCH=$HERE/../rootfs/patches/pipewire-libcamera/0001-libcamera-source-advertise-framerate.patch

[ -f "$SRC/spa/plugins/libcamera/libcamera-source.cpp" ] || {
	echo "not a pipewire source tree: $SRC" >&2
	exit 1
}

if patch -p1 -d "$SRC" --dry-run < "$PATCH" >/dev/null 2>&1; then
	patch -p1 -d "$SRC" < "$PATCH"
else
	echo "patch already applied (or does not apply); building as-is"
fi

cd "$SRC/spa/plugins/libcamera"
${CXX:-g++} -std=c++20 -O2 -fPIC -shared \
	-o libspa-libcamera.so \
	libcamera.c libcamera-manager.cpp libcamera-device.cpp libcamera-source.cpp \
	-I/usr/include/spa-0.2 -I/usr/include/pipewire-0.3 \
	$(pkg-config --cflags libcamera) \
	-lcamera -lcamera-base -lpthread

echo "built: $SRC/spa/plugins/libcamera/libspa-libcamera.so"
sha256sum libspa-libcamera.so

if [ "$INSTALL" = "--install" ]; then
	DST=/usr/lib/spa-0.2/libcamera/libspa-libcamera.so
	if [ ! -f "$DST.dist" ]; then
		cp -a "$DST" "$DST.dist"
	fi
	install -m755 libspa-libcamera.so "$DST"
	echo "installed: $DST (original kept as $DST.dist)"
	echo "restart WirePlumber as the session user, e.g."
	echo "  systemctl --user restart wireplumber"
fi
