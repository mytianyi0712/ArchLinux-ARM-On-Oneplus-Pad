#!/bin/sh
# Install opd-sched on the tablet (run as root).
#
#   ./install.sh              install, enable and start opd-sched.service
#   ./install.sh --no-start   install and enable, but do not start now
#
# PREFIX / DESTDIR can be overridden for packaging.
set -eu

PREFIX=${PREFIX:-/usr/local}
DESTDIR=${DESTDIR:-}
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

START=1
for arg in "$@"; do
    case "$arg" in
        --no-start) START=0 ;;
        -h|--help)
            sed -n '2,9p' "$0"
            exit 0
            ;;
        *)
            echo "unknown argument: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "$(id -u)" -ne 0 ] && [ -z "$DESTDIR" ]; then
    echo "install.sh: must be run as root (or set DESTDIR)" >&2
    exit 1
fi

python3 - <<'PY' || { echo "install.sh: python3 >= 3.11 with tomllib is required" >&2; exit 1; }
import sys
import tomllib
if sys.version_info < (3, 11):
    raise SystemExit(1)
PY

echo "== opd-sched"
install -d "$DESTDIR$PREFIX/lib/opd-sched/opd_sched" "$DESTDIR$PREFIX/sbin" \
    "$DESTDIR$PREFIX/share/doc/opd-sched"
install -m 755 "$SCRIPT_DIR/opd-sched" "$DESTDIR$PREFIX/sbin/opd-sched"
install -m 644 "$SCRIPT_DIR"/opd_sched/*.py "$DESTDIR$PREFIX/lib/opd-sched/opd_sched/"
install -m 644 "$SCRIPT_DIR/README.md" "$DESTDIR$PREFIX/share/doc/opd-sched/README.md"

echo "== configuration"
install -d "$DESTDIR/etc/opd"
if [ -f "$DESTDIR/etc/opd/sched.toml" ]; then
    echo "   keeping existing /etc/opd/sched.toml"
else
    install -m 644 "$SCRIPT_DIR/sched.toml" "$DESTDIR/etc/opd/sched.toml"
fi

echo "== systemd unit"
UNIT_SRC="$SCRIPT_DIR/../../rootfs/overlay/etc/systemd/system/opd-sched.service"
if [ -f "$UNIT_SRC" ]; then
    install -d "$DESTDIR/etc/systemd/system"
    install -m 644 "$UNIT_SRC" "$DESTDIR/etc/systemd/system/opd-sched.service"
else
    echo "   $UNIT_SRC not found; copy the unit manually" >&2
fi

if [ -z "$DESTDIR" ]; then
    "$DESTDIR$PREFIX/sbin/opd-sched" --check --config /etc/opd/sched.toml
    systemctl daemon-reload
    systemctl enable opd-sched.service
    if [ "$START" -eq 1 ]; then
        systemctl restart opd-sched.service
        systemctl --no-pager --lines=5 status opd-sched.service || true
    fi
fi

echo
echo "installed. status:"
echo "  opd-sched --status"
echo "  journalctl -u opd-sched -f"
