#!/usr/bin/env python3
"""Release gate: verify a frozen OPD2407 candidate staging directory.

Usage:
  ./scripts/check-release.py --manifest release/<RELEASE>.json --staging DIR

The staging directory must contain exactly the files listed in the manifest,
each matching its recorded size and SHA256.  Role-specific checks:

  boot    64 MiB OPDL boot image: descriptor offsets in range, embedded DTB
          <= 65,376 B safety gate, embedded kernel/DTB hash to manifest
          image_sha256/dtb_sha256, embedded initramfs init hashes to
          init_sha256.
  image   ARM64 kernel Image carrying "Linux version <kernel_release>".
  dtb     FDT blob, size <= 65,376 B.
  modules modules install tar for <kernel_release>
          (scripts/check-modules-package.py --release <kernel_release>).
  fd      UEFI FD appearing verbatim inside a gzip payload embedded in boot.

Manifest build_inputs hashes are checked against the current source checkout
so a candidate cannot pair binaries with different sources.  Missing, extra,
mixed or mismatched files fail.  The manifest is never rewritten.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import subprocess
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OPDL_OFF = 0x700000
BOOT_SIZE = 0x4000000
CPIO_MAGIC = b"070701"
CPIO_HDR = 110
FDT_MAGIC = b"\xd0\x0d\xfe\xed"
SAFE_DTB_MAX = 65376
REQUIRED_ROLES = ("boot", "image", "dtb", "modules", "fd")


def fail(msg: str) -> None:
    print(f"check-release: FAIL: {msg}", file=sys.stderr)
    raise SystemExit(1)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def gzip_payloads(blob: bytes):
    pos = 0
    while True:
        pos = blob.find(b"\x1f\x8b\x08", pos)
        if pos < 0:
            return
        try:
            d = zlib.decompressobj(16 + zlib.MAX_WBITS)
            out = d.decompress(blob[pos:])
            if d.eof:
                yield out
        except zlib.error:
            pass
        pos += 1


def embedded_init_sha(kernel: bytes) -> str:
    found: set[str] = set()
    for out in gzip_payloads(kernel):
        if not out.startswith(CPIO_MAGIC):
            continue
        q = 0
        while q + CPIO_HDR <= len(out) and out[q:q + 6] == CPIO_MAGIC:
            h = out[q:q + CPIO_HDR]
            namesize = int(h[94:102], 16)
            filesize = int(h[54:62], 16)
            name = out[q + CPIO_HDR:q + CPIO_HDR + namesize - 1]
            q = (q + CPIO_HDR + namesize + 3) & ~3
            payload = out[q:q + filesize]
            q = (q + filesize + 3) & ~3
            if name in (b"init", b"./init"):
                found.add(hashlib.sha256(payload).hexdigest())
            if name == b"TRAILER!!!":
                break
    if len(found) != 1:
        fail(f"embedded init ambiguous or missing: {sorted(found)}")
    return next(iter(found))


HEX64 = re.compile(r"^[0-9a-f]{64}$")


def check_manifest(m: dict) -> None:
    keys = ("release", "kernel_release", "source_commit", "kernel_base",
            "toolchain", "build_inputs", "image_sha256", "dtb_sha256",
            "init_sha256", "files")
    for k in keys:
        if k not in m or m[k] in (None, "", [], {}):
            fail(f"manifest missing {k!r}")
    if not m["release"] or not m["kernel_release"].startswith(m["kernel_base"] + "-"):
        fail("kernel_release must be <kernel_base>-<release>")
    for k in ("image_sha256", "dtb_sha256", "init_sha256"):
        if not HEX64.match(str(m[k])):
            fail(f"manifest {k} is not a sha256 hex digest")
    files = m["files"]
    if not isinstance(files, list) or not files:
        fail("manifest files list is empty")
    names = set()
    roles = {}
    for e in files:
        for k in ("name", "role", "size", "sha256"):
            if k not in e:
                fail(f"manifest entry missing {k!r}: {e}")
        if "/" in e["name"] or e["name"] in names:
            fail(f"bad or duplicate manifest file name: {e['name']}")
        if e["role"] not in REQUIRED_ROLES:
            fail(f"unknown role {e['role']!r} for {e['name']}")
        if e["role"] in roles:
            fail(f"duplicate role {e['role']!r}")
        if not isinstance(e["size"], int) or e["size"] <= 0:
            fail(f"bad size for {e['name']}")
        if not HEX64.match(str(e["sha256"])):
            fail(f"sha256 for {e['name']} is not a hex digest")
        names.add(e["name"])
        roles[e["role"]] = e
    for role in REQUIRED_ROLES:
        if role not in roles:
            fail(f"manifest lacks required role {role!r}")
    if roles["image"]["sha256"] != m["image_sha256"]:
        fail("image entry sha256 != manifest image_sha256")
    if roles["dtb"]["sha256"] != m["dtb_sha256"]:
        fail("dtb entry sha256 != manifest dtb_sha256")
    fw = m.get("firmware") or {}
    if "fd_sha256" in fw and fw["fd_sha256"] != roles["fd"]["sha256"]:
        fail("firmware.fd_sha256 != fd entry sha256")
    for k, v in m["build_inputs"].items():
        if not HEX64.match(str(v)):
            fail(f"build_inputs[{k!r}] is not a sha256 hex digest")


def check_staging(m: dict, staging: Path) -> dict[str, Path]:
    entries = {e["name"]: e for e in m["files"]}
    for p in sorted(staging.rglob("*")):
        rel = p.relative_to(staging).as_posix()
        if p.is_dir():
            fail(f"staging must be flat; found directory {rel}")
        if not p.is_file() or p.is_symlink():
            fail(f"staging entry is not a regular file: {rel}")
        if rel not in entries:
            fail(f"unlisted file in staging: {rel}")
    paths: dict[str, Path] = {}
    for e in m["files"]:
        p = staging / e["name"]
        if not p.is_file():
            fail(f"missing required file {e['name']}")
        if p.stat().st_size != e["size"]:
            fail(f"size mismatch {e['name']}: {p.stat().st_size} != {e['size']}")
        got = sha256_file(p)
        if got != e["sha256"]:
            fail(f"sha256 mismatch {e['name']}: {got} != {e['sha256']}")
        paths[e["name"]] = p
    return paths


def check_build_inputs(m: dict) -> None:
    for rel, want in sorted(m["build_inputs"].items()):
        p = ROOT / rel
        if not p.is_file():
            fail(f"build input missing from checkout: {rel}")
        got = sha256_file(p)
        if got != want:
            fail(f"build input {rel} hash {got} != manifest {want}")


def check_boot(path: Path, m: dict) -> bytes:
    data = path.read_bytes()
    if len(data) != BOOT_SIZE:
        fail(f"boot size {len(data):#x} != {BOOT_SIZE:#x}")
    if data[OPDL_OFF:OPDL_OFF + 4] != b"OPDL":
        fail("boot lacks OPDL descriptor")
    k_off, k_size, d_off, d_size = struct.unpack_from("<QQQQ", data, OPDL_OFF + 0x10)
    if not k_size or not d_size or k_off + k_size > len(data) or d_off + d_size > len(data):
        fail("OPDL descriptor out of range")
    if d_size > SAFE_DTB_MAX:
        fail(f"embedded DTB {d_size} > safe limit {SAFE_DTB_MAX}")
    kernel = data[k_off:k_off + k_size]
    dtb = data[d_off:d_off + d_size]
    if hashlib.sha256(kernel).hexdigest() != m["image_sha256"]:
        fail("embedded kernel sha256 != manifest image_sha256")
    if hashlib.sha256(dtb).hexdigest() != m["dtb_sha256"]:
        fail("embedded DTB sha256 != manifest dtb_sha256")
    if embedded_init_sha(kernel) != m["init_sha256"]:
        fail("embedded init sha256 != manifest init_sha256")
    return data


def check_image(path: Path, m: dict) -> None:
    data = path.read_bytes()
    if len(data) < 0x40 or data[0x38:0x3c] != b"ARMd":
        fail("kernel Image lacks the arm64 Image magic")
    needle = b"Linux version " + m["kernel_release"].encode()
    if needle not in data:
        fail(f"kernel Image lacks {needle.decode()!r}")


def check_dtb(path: Path) -> None:
    data = path.read_bytes()
    if data[:4] != FDT_MAGIC:
        fail("DTB lacks FDT magic")
    if len(data) > SAFE_DTB_MAX:
        fail(f"DTB {len(data)} > safe limit {SAFE_DTB_MAX}")


def check_modules(path: Path, m: dict) -> None:
    proc = subprocess.run(
        [sys.executable, str(ROOT / "scripts/check-modules-package.py"),
         "--package", str(path), "--release", m["kernel_release"],
         "--work-dir", str(ROOT / "build")],
        text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode != 0:
        fail("modules package gate failed:\n" + (proc.stderr or proc.stdout).strip())


def check_fd_in_boot(fd_path: Path, boot: bytes) -> None:
    fd = fd_path.read_bytes()
    if not fd:
        fail("FD file is empty")
    for out in gzip_payloads(boot):
        if fd in out:
            return
    fail("FD file not found verbatim in boot embedded payload")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--manifest", required=True, type=Path)
    ap.add_argument("--staging", type=Path)
    ap.add_argument("--manifest-only", action="store_true",
                    help="validate manifest and build inputs against this checkout only")
    ap.add_argument("--skip-build-inputs", action="store_true",
                    help="only for checking a staging on a machine without the source checkout")
    args = ap.parse_args()
    if not args.staging and not args.manifest_only:
        ap.error("--staging is required unless --manifest-only is given")
    try:
        m = json.loads(args.manifest.read_text())
    except Exception as e:
        fail(f"cannot read manifest {args.manifest}: {e}")
    check_manifest(m)
    if args.manifest_only:
        check_build_inputs(m)
        init_p = ROOT / "initramfs/init"
        if init_p.is_file() and sha256_file(init_p) != m["init_sha256"]:
            fail("manifest init_sha256 != initramfs/init")
        print(f"check-release: OK manifest {m['release']} ({len(m['build_inputs'])} build inputs)")
        return 0
    if not args.staging.is_dir():
        fail(f"staging is not a directory: {args.staging}")
    paths = check_staging(m, args.staging)
    boot_ent = next(e for e in m["files"] if e["role"] == "boot")
    image_ent = next(e for e in m["files"] if e["role"] == "image")
    dtb_ent = next(e for e in m["files"] if e["role"] == "dtb")
    mod_ent = next(e for e in m["files"] if e["role"] == "modules")
    fd_ent = next(e for e in m["files"] if e["role"] == "fd")
    if not args.skip_build_inputs:
        check_build_inputs(m)
        init_p = ROOT / "initramfs/init"
        if init_p.is_file() and sha256_file(init_p) != m["init_sha256"]:
            fail("manifest init_sha256 != initramfs/init")
    boot = check_boot(paths[boot_ent["name"]], m)
    check_image(paths[image_ent["name"]], m)
    check_dtb(paths[dtb_ent["name"]])
    check_modules(paths[mod_ent["name"]], m)
    check_fd_in_boot(paths[fd_ent["name"]], boot)
    print(f"check-release: OK {m['release']} ({len(m['files'])} files, "
          f"kernel {m['kernel_release']})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
