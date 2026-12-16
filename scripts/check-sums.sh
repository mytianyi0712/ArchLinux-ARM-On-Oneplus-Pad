#!/usr/bin/env bash
# Check output/SHA256SUMS without requiring every historical artifact to be
# present in this checkout.
#
# Why (audit B-01/B-06): output/ keeps only README.md and SHA256SUMS in git
# (.gitignore), while the manifest lists every image, DTB and module ever
# built.  `sha256sum -c SHA256SUMS` therefore printed ~137 "No such file or
# directory" lines on a fresh clone, and a mismatch was impossible to spot in
# that noise.  This script:
#
#   * verifies every listed file that exists here (a mismatch is an error);
#   * counts the listed files that are not in this checkout (not an error —
#     they live on the build machine or in the archive);
#   * fails when an artifact exists in output/ that no manifest mentions
#     (the "rebuilt image looked verified but was unlisted" case).
#
# Manifest entries may be split across SHA256SUMS (current baseline) and
# SHA256SUMS.history (older baselines); both files, if present, are read.
#
# Usage: ./scripts/check-sums.sh [-q] [--strict]
#   -q        only report failures
#   --strict  an artifact present in output/ but missing from the manifests is
#             an error (what `make check` uses); without it, a warning.
#   --release also require every manifest entry to exist and verify (for a
#             candidate staging tree; never use this on a source checkout).
# Exit: 0 consistent (or nothing to verify), 1 inconsistency, 2 bad usage.
set -uo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$ROOT/output"
quiet=0
strict=0
release=0
for arg in "$@"; do
    case "$arg" in
        -q|--quiet) quiet=1 ;;
        --strict) strict=1 ;;
        --release) release=1; strict=1 ;;
        *) echo "check-sums: unknown argument $arg" >&2; exit 2 ;;
    esac
done

err=0
verified=0
missing=0
listed="$(mktemp "${TMPDIR:-/tmp}/opd-listed.XXXXXX")" || exit 2
trap 'rm -f "$listed"' EXIT
: > "$listed"

for sums in "$OUT/SHA256SUMS" "$OUT/SHA256SUMS.history"; do
    [ -f "$sums" ] || continue
    while read -r want path; do
        case "${want:-}" in ''|'#'*) continue ;; esac
        case "${path:-}" in '') continue ;; esac
        # Normalize "./x" and "x" so the two manifests and the listing agree.
        rel="${path#./}"
        printf '%s\n' "$rel" >> "$listed"
        f="$OUT/$rel"
        if [ ! -e "$f" ]; then
            missing=$((missing + 1))
            continue
        fi
        got="$(sha256sum -- "$f" | cut -d' ' -f1)"
        if [ "$got" = "$want" ]; then
            verified=$((verified + 1))
            [ "$quiet" = 1 ] || printf 'OK   %s\n' "$rel"
        else
            printf 'FAIL %s\n  want %s\n  got  %s\n' "$rel" "$want" "$got"
            err=$((err + 1))
        fi
    done < "$sums"
done

# Artifacts that exist but nobody hashed: the exact failure that made a fresh
# build look verified.  Only build outputs count, not notes.
while IFS= read -r -d '' f; do
    rel="${f#"$OUT"/}"
    if ! grep -qxF -- "$rel" "$listed"; then
        if [ "$strict" = 1 ]; then
            printf 'FAIL %s exists but is not in SHA256SUMS\n' "$rel"
            err=$((err + 1))
        else
            [ "$quiet" = 1 ] || printf 'WARN %s exists but is not hashed\n' "$rel"
        fi
    fi
done < <(find "$OUT" -type f \
    \( -name '*.dtb' -o -name '*.img' -o -name '*.ko' -o -name '*.cpio' \
       -o -name '*.fd' -o -path "$OUT/kernel/*" \) -print0 2>/dev/null)

if [ "$release" = 1 ] && [ "$missing" -gt 0 ]; then
    printf 'check-sums: release gate requires all manifest entries present (%d missing)\n' "$missing"
    err=$((err + 1))
fi
if [ "$release" = 1 ] && [ "$verified" = 0 ]; then
    printf 'check-sums: release gate found no artifacts to verify\n'
    err=$((err + 1))
fi

if [ "$err" -gt 0 ]; then
    printf 'check-sums: %d inconsistent entr%s (%d verified, %d not here)\n' \
        "$err" "$([ "$err" = 1 ] && echo y || echo ies)" "$verified" "$missing"
    exit 1
fi

printf 'check-sums: %d verified, %d listed but not in this checkout\n' \
    "$verified" "$missing"
[ "$verified" = 0 ] && printf 'check-sums: no artifacts present, nothing to verify\n'
exit 0