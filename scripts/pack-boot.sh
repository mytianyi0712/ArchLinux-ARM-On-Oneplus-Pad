#!/usr/bin/env bash
# Pack a kernel Image + DTB into an existing OPDL boot image.
#
# Usage: ./scripts/pack-boot.sh --base BASE.img --image Image --dtb DTB --out OUT.img
#
# After packing, the new image is added to output/SHA256SUMS so `make check`
# covers it (audit §2.9: the old script printed a hash but never recorded it,
# and SHA256SUMS was hand-maintained).
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
BASE="" IMAGE="" DTB="" OUT=""
while [ $# -gt 0 ]; do
    case "$1" in
        --base) BASE="$2"; shift 2 ;;
        --image) IMAGE="$2"; shift 2 ;;
        --dtb) DTB="$2"; shift 2 ;;
        --out) OUT="$2"; shift 2 ;;
        -h|--help) sed -n '2,8p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
[ -n "$BASE" ] && [ -n "$IMAGE" ] && [ -n "$DTB" ] && [ -n "$OUT" ] || {
    echo "usage: $0 --base BASE.img --image Image --dtb DTB --out OUT.img" >&2
    exit 2
}
for f in "$BASE" "$IMAGE" "$DTB"; do
    [ -f "$f" ] || { echo "error: $f does not exist" >&2; exit 2; }
done

python3 "$ROOT/kernel/dts/mk-boot.py" "$BASE" "$IMAGE" "$DTB" "$OUT"

# Record the result relative to output/ when it lives there (the usual case);
# a path outside output/ is printed but cannot be tracked by the manifest.
abs="$(cd -- "$(dirname -- "$OUT")" && pwd)/$(basename -- "$OUT")"
case "$abs" in
    "$ROOT/output/"*)
        rel="${abs#"$ROOT/output/"}"
        "$ROOT/scripts/update-sums.sh" "$rel"
        ;;
    *)
        echo "note: $OUT is outside output/; not added to SHA256SUMS" >&2
        sha256sum "$OUT"
        ;;
esac