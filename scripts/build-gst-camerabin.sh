#!/bin/sh
# Build camerabin with the local recording fixes:
#
#   * default recording profile is Matroska + H.264 (x264enc ultrafast,
#     zerolatency) + Vorbis instead of Ogg/Theora;
#   * start-capture keeps the negotiated source caps instead of resetting
#     them to ANY and querying allowed caps (that blocked the streaming
#     thread until the encoder branch was ready);
#   * only renegotiate when the camera mode actually changes.
#
# usage: build-gst-camerabin.sh <gst-plugins-bad-source-tree> [--install]
#
# The tree must match the GStreamer version installed on the target
# (1.28.9 as of r238).  The plugin file must be libgstcamerabin.so: that is
# the module registered as the "camerabin" element.  Installing it under
# the name libgstcamerabin2.so makes the element disappear.
set -eu

SRC=${1:?usage: $0 <gst-plugins-bad-source-tree> [--install]}
INSTALL=${2:-}
HERE=$(cd "$(dirname "$0")" && pwd)
PATCH=$HERE/../rootfs/patches/gst-camerabin/0001-camerabin-full-fov-h264.patch
DIR=$SRC/gst/camerabin2

[ -f "$DIR/gstcamerabin2.c" ] || {
	echo "not a gst-plugins-bad source tree: $SRC" >&2
	exit 1
}

if patch -p1 -d "$SRC" --dry-run < "$PATCH" >/dev/null 2>&1; then
	patch -p1 -d "$SRC" < "$PATCH"
else
	echo "patch already applied (or does not apply); building as-is"
fi

# The plugin only needs the package strings and the default source/sink
# names; the private glib-compat header is unavailable outside the
# GStreamer build tree, hence gst_compat.h from the patch.
cat > "$DIR/config.h" <<'EOF'
#define VERSION "1.28.9"
#define PACKAGE "gst-plugins-bad"
#define PACKAGE_NAME "GStreamer Bad Plug-ins"
#define PACKAGE_ORIGIN "https://gstreamer.freedesktop.org"
#define GST_PACKAGE_NAME PACKAGE_NAME
#define GST_PACKAGE_ORIGIN PACKAGE_ORIGIN
#define GETTEXT_PACKAGE "gst-plugins-bad-1.0"
#define DEFAULT_VIDEOSRC "autovideosrc"
#define DEFAULT_AUDIO_SRC "autoaudiosrc"
#define DEFAULT_VIDEOSINK "autovideosink"
#define DEFAULT_AUDIOSINK "autoaudiosink"
#define DEFAULT_IMAGE_SINK "multifilesink"
EOF

cd "$DIR"
${CC:-gcc} -shared -fPIC -O2 -DHAVE_CONFIG_H -DGST_USE_UNSTABLE_API \
	-o libgstcamerabin.so ./*.c -I. \
	$(pkg-config --cflags --libs gstreamer-1.0 gstreamer-base-1.0 \
		gstreamer-video-1.0 gstreamer-audio-1.0 gstreamer-pbutils-1.0 \
		gstreamer-tag-1.0) \
	-lgstphotography-1.0 -lgstbasecamerabinsrc-1.0

echo "built: $DIR/libgstcamerabin.so"
sha256sum libgstcamerabin.so

if [ "$INSTALL" = "--install" ]; then
	DST=/usr/lib/gstreamer-1.0/libgstcamerabin.so
	if [ ! -f "$DST.dist" ]; then
		cp -a "$DST" "$DST.dist"
	fi
	install -m755 libgstcamerabin.so "$DST"
	echo "installed: $DST (original kept as $DST.dist)"
fi
