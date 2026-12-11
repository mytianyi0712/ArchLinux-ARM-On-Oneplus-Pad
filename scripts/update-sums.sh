#!/usr/bin/env bash
# Refresh output/SHA256SUMS entries for given artifacts.
#
# Usage:
#   ./scripts/update-sums.sh [--verify] [path ...]
#
#   path        a file relative to output/ (e.g. dtb/opd2407-r221.dtb).  Its
#               entry is recomputed when the file exists; when it does not exist
#               the old entry is left alone.
#   --verify    do not write; instead check that every argument is consistent
#               with SHA256SUMS.  A path that exists must have a matching entry
#               (missing or differing is an error).  An absent path is an error
#               when git tracks it (a published artifact was deleted) and a
#               skip only when this checkout never had it.  "Had it" is
#               recorded in output/.built-sums, which every write to this
#               manifest updates; a fresh clone has no such record (B-05).
#
# Writers take an flock on output/.SHA256SUMS.lock: `make -j2 kernel modules`
# runs two script chains at once, and an unlocked read-modify-write silently
# dropped the other chain's entries (audit B-05).
#
# Why (audit §2.9): build-kernel.sh and pack-boot.sh wrote new artifacts but
# never touched SHA256SUMS, so `make check` validated yesterday's hashes and a
# rebuilt image looked "verified" while a fresh one was unlisted.  This keeps
# the manifest in step with what the scripts actually produce.
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
OUTDIR="$ROOT/output"
SUMS="$OUTDIR/SHA256SUMS"
verify=0

while [ $# -gt 0 ]; do
    case "$1" in
        --verify) verify=1; shift ;;
        -h|--help) sed -n '2,19p' "$0"; exit 0 ;;
        --) shift; break ;;
        *) break ;;
    esac
done

if [ "$verify" = 0 ]; then
    # Serialise writers before the read below, not just before the write.
    if command -v flock >/dev/null 2>&1; then
        exec 9>"$OUTDIR/.SHA256SUMS.lock"
        flock 9
    else
        echo "warning: flock not found; concurrent runs may lose entries" >&2
    fi
fi
[ -f "$SUMS" ] || { [ "$verify" = 0 ] && : > "$SUMS"; }

tmp="$(mktemp "${TMPDIR:-/tmp}/opd-sums.XXXXXX")"
trap 'rm -f "$tmp"' EXIT
cp "$SUMS" "$tmp"

rc=0
for rel in "$@"; do
    rel="${rel#./}"
    file="$OUTDIR/$rel"
    if [ "$verify" = 1 ]; then
        # `|| true`: under pipefail a missing file would abort the script here
        # (set -e) instead of reaching the documented "not built" branch.
        got="$(sha256sum "$file" 2>/dev/null | cut -d' ' -f1 || true)"
        line="$(awk -v p="./$rel" '$2 == p' "$tmp")"
        if [ -z "$got" ]; then
            if [ -f "$OUTDIR/.built-sums" ] && grep -qxF "$rel" "$OUTDIR/.built-sums"; then
                # This checkout recorded building it, so it was deleted.
                echo "missing artifact: ./$rel (built here before, now gone)" >&2
                rc=1
                continue
            fi
            # Never built here (a fresh clone without the published baseline).
            echo "skip (not built): ./$rel"
        elif [ -z "$line" ]; then
            echo "missing from SHA256SUMS: ./$rel (built but unlisted)" >&2
            rc=1
        elif [ "$line" != "$got  ./$rel" ]; then
            echo "checksum mismatch: ./$rel (SHA256SUMS has ${line%% *})" >&2
            rc=1
        else
            echo "OK ./$rel"
        fi
        continue
    fi
    if [ ! -f "$file" ]; then
        # Keep an existing entry (a baseline file this run did not rebuild).
        echo "skip (not built): ./$rel"
        continue
    fi
    hash="$(sha256sum "$file" | cut -d' ' -f1)"
    # Drop any previous line for this path, then append the fresh hash.
    awk -v p="./$rel" '$2 != p' "$tmp" > "$tmp.new" && mv "$tmp.new" "$tmp"
    printf '%s  %s\n' "$hash" "./$rel" >> "$tmp"
    grep -qxF "$rel" "$OUTDIR/.built-sums" 2>/dev/null \
        || printf '%s\n' "$rel" >> "$OUTDIR/.built-sums"
    echo "$hash  ./$rel"
done

if [ "$verify" = 0 ]; then
    # Stable order (LC_ALL=C so the file is identical on every host locale).
    LC_ALL=C sort -k2 "$tmp" > "$SUMS"
    echo "updated $SUMS"
fi
exit "$rc"