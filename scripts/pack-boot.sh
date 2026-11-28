#!/usr/bin/env bash
# Pack a kernel Image + DTB into an existing OPDL boot image.
#
# Usage: ./scripts/pack-boot.sh --base BASE.img --image Image --dtb DTB --out OUT.img
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
BASE="" IMAGE="" DTB="" OUT=""
while [ $# -gt 0 ]; do
    case "$1" in
        --base) BASE="$2"; shift 2 ;;
        --image) IMAGE="$2"; shift 2 ;;
        --dtb) DTB="$2"; shift 2 ;;
        --out) OUT="$2"; shift 2 ;;
        -h|--help) sed -n '2,5p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
[ -n "$BASE" ] && [ -n "$IMAGE" ] && [ -n "$DTB" ] && [ -n "$OUT" ] || {
    echo "usage: $0 --base BASE.img --image Image --dtb DTB --out OUT.img" >&2
    exit 2
}
python3 "$ROOT/kernel/dts/mk-boot.py" "$BASE" "$IMAGE" "$DTB" "$OUT"
sha256sum "$OUT"
