#!/usr/bin/env bash
# Install the OPD2407 rootfs overlay (and optionally a fresh Arch Linux ARM
# base + modules package) with normalized ownership and modes.
#
# Usage:
#   ./scripts/install-rootfs.sh [--root DIR] [--overlay DIR]
#                               [--fresh ARCHLINUXARM_TARBALL]
#                               [--modules MODULES_TAR]
#                               [--no-enable] [--no-check] [--check-only]
#
# Audit RC-02: never deploy the overlay straight from an ordinary-user
# checkout.  The script first copies the overlay into a staging directory
# with explicit owner/group (0:0) and modes (dirs 0755, files 0644/0755 from
# the source execute bit), archives it with numeric root ownership, and
# extracts it with `tar --no-overwrite-dir` so shared top-level directories
# keep their existing attributes on upgrade.  It then enables the documented
# unit list and, unless told otherwise, runs check-rootfs-perms.py against
# the installed root together with the overlay; any violation fails the
# install.
#
# --fresh TARBALL extracts the official ArchLinuxARM tarball into an EMPTY
# --root first (format/mount the partition beforehand).  --modules TARBALL
# extracts modules-<release>.tar and runs depmod -b so the rootfs can be
# prepared on a host without the tablet's kernel.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(dirname "$SCRIPT_DIR")"

ROOT="/"
OVERLAY="$REPO_DIR/rootfs/overlay"
FRESH=""
MODULES=""
ENABLE=1
CHECK=1
CHECK_ONLY=0

UNITS=(
    opd-journal-persist.service opd-health.service opd-crash-report.service
    opd-zram.service opd-wifi.service opd-wifi-doctor.service
    opd-wifi-rollback.service opd-camera.service opd-thermal.service
    opd-sched.service opd-gpu.service opd-gpu-display-env.service
    opd-touch-bringup.service bt-boot-check.service wifi-boot-diag.service
    opd-charger.service opd-dock-role.service opd-xhci-role.service
    opd-vcp.service opd-set-kpoc-flag.service opd-kill-serial-shell.service
    opd-slot-successful.timer opd-slot-successful.service
)

die() { echo "install-rootfs: $*" >&2; exit 1; }

usage() {
    cat <<'EOF'
usage: install-rootfs.sh [--root DIR] [--overlay DIR]
                         [--fresh ARCHLINUXARM_TARBALL] [--modules MODULES_TAR]
                         [--no-enable] [--no-check] [--check-only]
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --root) [ "$#" -ge 2 ] || die "--root needs a directory"; ROOT="$2"; shift 2 ;;
        --overlay) [ "$#" -ge 2 ] || die "--overlay needs a directory"; OVERLAY="$2"; shift 2 ;;
        --fresh) [ "$#" -ge 2 ] || die "--fresh needs a tarball"; FRESH="$2"; shift 2 ;;
        --modules) [ "$#" -ge 2 ] || die "--modules needs a tarball"; MODULES="$2"; shift 2 ;;
        --no-enable) ENABLE=0; shift ;;
        --no-check) CHECK=0; shift ;;
        --check-only) CHECK_ONLY=1; CHECK=1; ENABLE=0; shift ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; die "unknown argument: $1" ;;
    esac
done

[ -d "$OVERLAY" ] || die "overlay directory not found: $OVERLAY"
[ -d "$ROOT" ] || die "root directory not found: $ROOT"
ROOT="$(realpath -e "$ROOT")"
OVERLAY="$(realpath -e "$OVERLAY")"

check_perms() {
    "$SCRIPT_DIR/check-rootfs-perms.py" --root "$ROOT" --overlay "$OVERLAY"
}

if [ "$CHECK_ONLY" = 1 ]; then
    check_perms
    exit 0
fi

[ "$(id -u)" = 0 ] || die "must run as root (or use --check-only to verify an installed root)"
[ -z "$FRESH" ] || [ -f "$FRESH" ] || die "fresh tarball not found: $FRESH"
[ -z "$MODULES" ] || [ -f "$MODULES" ] || die "modules tarball not found: $MODULES"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/opd-rootfs-install.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

# 1) Fresh base: official ArchLinuxARM tarball into an empty root.  The
#    tarball already carries root:root ownership; -p keeps it and modes.
if [ -n "$FRESH" ]; then
    if [ -n "$(find "$ROOT" -mindepth 1 -maxdepth 1 ! -name lost+found -print -quit)" ]; then
        die "refusing --fresh: $ROOT is not empty"
    fi
    echo "install-rootfs: extracting $(basename "$FRESH") into $ROOT"
    tar --numeric-owner -xpf "$FRESH" -C "$ROOT"
fi

# 2) Controlled staging: explicit owner/group/mode, independent of how the
#    work tree happens to be owned.  __pycache__/*.pyc noise is skipped.
STAGE="$WORK/stage"
mkdir -p "$STAGE"
(
    cd "$OVERLAY"
    while IFS= read -r rel; do
        install -d -m 0755 -o 0 -g 0 "$STAGE/$rel"
    done < <(find . -mindepth 1 -type d -not -path '*/__pycache__*' -printf '%P\n' | sort)
    while IFS= read -r rel; do
        if [ -L "$rel" ]; then
            mkdir -p "$STAGE/$(dirname "$rel")"
            ln -s "$(readlink "$rel")" "$STAGE/$rel"
            chown -h 0:0 "$STAGE/$rel"
        elif [ -x "$rel" ]; then
            install -D -m 0755 -o 0 -g 0 "$rel" "$STAGE/$rel"
        else
            install -D -m 0644 -o 0 -g 0 "$rel" "$STAGE/$rel"
        fi
    done < <(find . -mindepth 1 \( -type f -o -type l \) -not -path '*/__pycache__/*' -not -name '*.pyc' -not -name '*.pyo' -printf '%P\n' | sort)
)
tar --sort=name --numeric-owner --owner=0 --group=0 -cf "$WORK/overlay.tar" -C "$STAGE" .
overlay_files=$(find "$STAGE" -type f -o -type l | wc -l)

# 3) Extract with --no-overwrite-dir: existing shared directories (/etc,
#    /usr, ...) keep their current attributes; new directories get 0755
#    root:root and files get the staged owner/mode.
tar --numeric-owner --no-overwrite-dir -xpf "$WORK/overlay.tar" -C "$ROOT"

# 4) Optional modules install pack: modules-<release>.tar under /.
if [ -n "$MODULES" ]; then
    rel="${MODULES##*/}"
    rel="${rel#modules-}"
    rel="${rel%.tar}"
    case "$rel" in
        ""|*/*|*..*) die "cannot derive kernel release from $(basename "$MODULES")" ;;
    esac
    tar --numeric-owner -xpf "$MODULES" -C "$ROOT"
    [ -d "$ROOT/lib/modules/$rel" ] || die "modules tarball did not create lib/modules/$rel"
    if [ "$ROOT" = "/" ]; then
        depmod "$rel"
    else
        depmod -b "$ROOT" "$rel"
    fi
fi

# 5) Enable the documented units.  --root manipulates symlinks offline;
#    opdface*, opd-power, opd-keys, opd-touch and opd-wifi-capture stay off.
if [ "$ENABLE" = 1 ]; then
    if [ "$ROOT" = "/" ]; then
        systemctl enable "${UNITS[@]}" >/dev/null
    else
        systemctl --root="$ROOT" enable "${UNITS[@]}" >/dev/null
    fi
    echo "install-rootfs: enabled ${#UNITS[@]} units"
fi

# 6) Verify the installed root (the gate, not a suggestion).
if [ "$CHECK" = 1 ]; then
    check_perms
fi
echo "install-rootfs: OK $ROOT ($overlay_files overlay files)"
