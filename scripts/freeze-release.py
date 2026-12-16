#!/usr/bin/env python3
"""Build a frozen release staging directory from a release manifest.

Usage:
  ./scripts/freeze-release.py --manifest release/<RELEASE>.json --staging DIR

DIR must not exist yet or be an empty directory.  Each manifest entry is
copied from output/<source> to DIR/<name> and verified against the manifest
size and SHA256 before the copy is accepted.  The output working tree is not
modified and the manifest is never rewritten.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUTPUT = ROOT / "output"


def fail(msg: str) -> None:
    print(f"freeze-release: FAIL: {msg}", file=sys.stderr)
    raise SystemExit(1)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--manifest", required=True, type=Path)
    ap.add_argument("--staging", required=True, type=Path)
    args = ap.parse_args()

    try:
        m = json.loads(args.manifest.read_text())
    except Exception as e:
        fail(f"cannot read manifest {args.manifest}: {e}")
    files = m.get("files")
    if not isinstance(files, list) or not files:
        fail("manifest has no files list")

    staging: Path = args.staging
    if staging.exists():
        if not staging.is_dir():
            fail(f"staging is not a directory: {staging}")
        if any(staging.iterdir()):
            fail(f"staging directory is not empty: {staging}")
    else:
        staging.mkdir(parents=True)

    created: list[Path] = []
    try:
        seen: set[str] = set()
        for e in files:
            for k in ("name", "size", "sha256", "source"):
                if k not in e:
                    fail(f"manifest entry missing {k!r}: {e}")
            name = e["name"]
            if "/" in name or name in seen:
                fail(f"bad or duplicate manifest file name: {name}")
            seen.add(name)
            src = OUTPUT / e["source"]
            if not src.is_file():
                fail(f"source artifact missing: {src}")
            if src.stat().st_size != e["size"]:
                fail(f"source size mismatch {name}: {src.stat().st_size} != {e['size']}")
            got = sha256_file(src)
            if got != e["sha256"]:
                fail(f"source sha256 mismatch {name}: {got} != {e['sha256']}")
            dst = staging / name
            shutil.copyfile(src, dst)
            created.append(dst)
            if dst.stat().st_size != e["size"] or sha256_file(dst) != e["sha256"]:
                fail(f"copied file mismatch {name}")
            print(f"frozen {name} ({e['size']} B, {e['sha256'][:12]}…)")
    except SystemExit:
        for p in created:
            p.unlink(missing_ok=True)
        raise

    print(f"freeze-release: OK {m.get('release', '?')} -> {staging} ({len(files)} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
