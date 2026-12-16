#!/usr/bin/env python3
"""Validate an OPD2407 modules install package before it reaches a device.

The package must contain one clean /lib/modules/<release> tree: no build/source
symlinks, no duplicate module names, and all declared out-of-tree modules under
extra/.  Device critical modules and aliases must resolve to their canonical
in-tree paths under the target release.

With --baseline-tar the package is extracted on top of an existing root tree;
resolver checks use -S <release>, mirroring the actual device kernel release.
With --self-test two stale Wi-Fi PMIF injections under extra/wifi must make the
gate fail.
"""

from __future__ import annotations

import argparse
import fnmatch
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from collections import defaultdict
from pathlib import Path, PurePosixPath

REPO_ROOT = Path(__file__).resolve().parent.parent

# A kernel release without a localversion suffix reuses /lib/modules/7.3.4 and
# lets stale r252 modules shadow a new package (release audit RC-15).
REQUIRED_MODULES = {
    "spmi_mtk_pmif": "kernel/drivers/spmi/spmi-mtk-pmif.ko",
    "mtk_spmi_pmic": "kernel/drivers/mfd/mtk-spmi-pmic.ko",
    "mt6363_regulator": "kernel/drivers/regulator/mt6363-regulator.ko",
    "mt6368_regulator": "kernel/drivers/regulator/mt6368-regulator.ko",
    "mtk_connsys": "kernel/drivers/soc/mediatek/mtk-connsys.ko",
    "mt7921soc": "kernel/drivers/net/wireless/mediatek/mt76/mt7921/mt7921soc.ko",
    "btmtkbeif": "kernel/drivers/bluetooth/btmtkbeif.ko",
    "lvts_thermal": "kernel/drivers/thermal/mediatek/lvts_thermal.ko",
}

DEVICE_ALIASES = {
    "of:NspmiT(null)Cmediatek,mt6897-spmiCmediatek,mt8195-spmi":
        ("spmi_mtk_pmif", REQUIRED_MODULES["spmi_mtk_pmif"]),
    "of:NconsysT(null)Cmediatek,mt6897-consys":
        ("mtk_connsys", REQUIRED_MODULES["mtk_connsys"]),
    "of:NwifiT(null)Cmediatek,mt6897-wifi":
        ("mt7921soc", REQUIRED_MODULES["mt7921soc"]),
    "of:NbluetoothT(null)Cmediatek,mt6897-bluetooth":
        ("btmtkbeif", REQUIRED_MODULES["btmtkbeif"]),
}

# Must match scripts/build-modules.sh's MODULE_DIRS/OUTDIR mapping.
MODULE_DIRS = (
    ("camera", "camera"),
    ("gpu", "gpu"),
    ("backlight", "core"),
    ("charger", "core"),
    ("thermal-probe", "thermal"),
    ("sensors", "sensors"),
    ("wifi", "wifi"),
    ("flash", "leds"),
)

REQUIRED_METADATA = (
    "modules.alias",
    "modules.builtin",
    "modules.dep",
    "modules.order",
)


class GateError(Exception):
    pass


def declared_ko(makefile: Path) -> list[str]:
    result: set[str] = set()
    pattern = re.compile(r"^\s*obj-(?:m|\$\([^)]*\))\s*\+?=\s*(.*)$")
    for raw in makefile.read_text().splitlines():
        line = raw.split("#", 1)[0]
        m = pattern.match(line)
        if not m:
            continue
        for token in m.group(1).split():
            if token.endswith(".o"):
                result.add(token[:-2] + ".ko")
    return sorted(result)


def expected_extra_modules() -> dict[str, Path]:
    """Map package-relative extra path -> repo source .ko for every declared module."""
    expected: dict[str, Path] = {}
    for module_dir, outdir in MODULE_DIRS:
        src = REPO_ROOT / "kernel" / "drivers" / module_dir
        makefile = src / "Makefile"
        if not makefile.is_file():
            raise GateError(f"source Makefile missing: {makefile}")
        for ko in declared_ko(makefile):
            rel = f"extra/{outdir}/{ko}"
            if rel in expected:
                raise GateError(f"two source directories declare {rel}")
            expected[rel] = src / ko
    return expected


def run(cmd: list[str], *, check: bool = True) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(cmd, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if check and proc.returncode != 0:
        detail = (proc.stderr or proc.stdout).strip()
        raise GateError(f"command failed ({proc.returncode}): {' '.join(cmd)}\n{detail}")
    return proc


def modinfo(path: Path, field: str) -> str:
    proc = run(["modinfo", "-F", field, str(path)])
    return proc.stdout.strip()


def check_tar_members(tf: tarfile.TarFile, release: str | None = None) -> list[tarfile.TarInfo]:
    members = tf.getmembers()
    if not members:
        raise GateError("archive is empty")
    for member in members:
        name = PurePosixPath(member.name)
        if name.is_absolute() or ".." in name.parts or not name.parts:
            raise GateError(f"unsafe archive member path: {member.name!r}")
        if not (member.isfile() or member.isdir()):
            raise GateError(f"archive member is not a regular file or directory: {member.name!r}")
        if len(name.parts) < 3 or name.parts[:2] != ("lib", "modules"):
            raise GateError(f"archive member outside lib/modules: {member.name!r}")
        if release is not None and name.parts[2] != release:
            raise GateError(
                f"archive member {member.name!r} is not under lib/modules/{release}"
            )
        if len(name.parts) >= 4 and name.parts[-1] in ("build", "source"):
            raise GateError(f"archive contains host build/source link: {member.name!r}")
    return members


def extract_tar(tar_path: Path, root: Path, release: str | None = None) -> None:
    root.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tar_path, "r:*") as tf:
        members = check_tar_members(tf, release)
        for member in members:
            rel = PurePosixPath(member.name)
            dst = root.joinpath(*rel.parts)
            if member.isdir():
                dst.mkdir(parents=True, exist_ok=True)
                continue
            dst.parent.mkdir(parents=True, exist_ok=True)
            extracted = tf.extractfile(member)
            if extracted is None:
                raise GateError(f"cannot read archive member {member.name!r}")
            with extracted, open(dst, "wb") as out:
                shutil.copyfileobj(extracted, out)
            os.chmod(dst, 0o644)


def alias_index(modules_root: Path) -> dict[str, set[str]]:
    patterns: dict[str, set[str]] = defaultdict(set)
    alias_file = modules_root / "modules.alias"
    for raw in alias_file.read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 2)
        if len(parts) != 3 or parts[0] != "alias":
            continue
        patterns[parts[1]].add(parts[2])
    return patterns


def matching_modules(patterns: dict[str, set[str]], modalias: str) -> set[str]:
    matched: set[str] = set()
    for pattern, mods in patterns.items():
        if fnmatch.fnmatchcase(modalias, pattern):
            matched.update(mods)
    return matched


def resolved_last_module(root: Path, release: str, target: str) -> Path:
    proc = run([
        "modprobe", "-d", str(root.resolve()), "-S", release,
        "--show-depends", target,
    ])
    insmods: list[Path] = []
    for raw in proc.stdout.splitlines():
        line = raw.strip()
        if not line.startswith("insmod "):
            continue
        rest = line[len("insmod "):].strip()
        if not rest:
            continue
        insmods.append(Path(rest.split()[0]))
    if not insmods:
        raise GateError(f"modprobe resolved {target!r} to no module\n{proc.stdout}{proc.stderr}")
    return insmods[-1].resolve()


def check_tree(root: Path, release: str, require_extra_manifest: bool) -> dict[str, int]:
    modules_root = root / "lib" / "modules" / release
    if not modules_root.is_dir():
        raise GateError(f"package did not create {modules_root}")
    for meta in REQUIRED_METADATA:
        if not (modules_root / meta).is_file():
            raise GateError(f"missing {modules_root / meta}")

    for link in (modules_root / "build", modules_root / "source"):
        if link.exists() or link.is_symlink():
            raise GateError(f"release tree contains forbidden host link: {link}")

    kos = sorted(modules_root.rglob("*.ko"))
    if not kos:
        raise GateError(f"no .ko files under {modules_root}")

    compressed = sorted(
        p for p in modules_root.rglob("*.ko.*")
        if p.suffix not in (".alias", ".dep") and p.is_file()
    )
    if compressed:
        raise GateError(
            "compressed modules are not supported by this package check: "
            + ", ".join(str(p.relative_to(modules_root)) for p in compressed[:5])
        )

    by_norm: dict[str, list[str]] = defaultdict(list)
    for ko in kos:
        rel = ko.relative_to(modules_root).as_posix()
        by_norm[ko.stem.replace("-", "_")].append(rel)
    dupes = {name: paths for name, paths in by_norm.items() if len(paths) > 1}
    if dupes:
        detail = "; ".join(f"{name}: {', '.join(paths)}" for name, paths in sorted(dupes.items()))
        raise GateError(f"duplicate module filenames in release tree: {detail}")

    extra_actual = {
        ko.relative_to(modules_root).as_posix()
        for ko in kos
        if ko.relative_to(modules_root).parts[0] == "extra"
    }
    if require_extra_manifest:
        expected_extra = expected_extra_modules()
        missing = sorted(set(expected_extra) - extra_actual)
        unexpected = sorted(extra_actual - set(expected_extra))
        if missing:
            raise GateError("package lacks declared out-of-tree modules: " + ", ".join(missing))
        if unexpected:
            raise GateError(
                "package has undeclared/legacy modules under extra/: " + ", ".join(unexpected)
            )
        for rel, src_ko in sorted(expected_extra.items()):
            target = modules_root / rel
            if not src_ko.is_file():
                raise GateError(f"source module missing for {rel}: {src_ko}")
            want_name = Path(rel).stem.replace("-", "_")
            got_name = modinfo(target, "name")
            if got_name != want_name:
                raise GateError(
                    f"{rel}: modinfo name {got_name!r} != expected {want_name!r}"
                )
            vm = modinfo(target, "vermagic").split()[0]
            if vm != release:
                raise GateError(f"{rel}: vermagic {vm!r} != release {release!r}")

    for name, rel in sorted(REQUIRED_MODULES.items()):
        path = modules_root / rel
        if not path.is_file():
            raise GateError(f"required canonical module missing: lib/modules/{release}/{rel}")
        got_name = modinfo(path, "name")
        if got_name != name:
            raise GateError(f"{rel}: modinfo name {got_name!r} != required {name!r}")
        vm = modinfo(path, "vermagic").split()[0]
        if vm != release:
            raise GateError(f"{rel}: vermagic {vm!r} != release {release!r}")

    shipped_dep = modules_root / "modules.dep"
    shipped_paths = {
        line.split(":", 1)[0]
        for line in shipped_dep.read_text().splitlines()
        if ":" in line
    }
    for rel in sorted(extra_actual):
        if rel not in shipped_paths:
            raise GateError(
                f"package modules.dep omits {rel}; run depmod before creating the tar"
            )
    for name, rel in sorted(REQUIRED_MODULES.items()):
        if rel not in shipped_paths:
            raise GateError(f"package modules.dep omits required module {rel}")

    shipped_aliases = alias_index(modules_root)
    for modalias, (expected_name, expected_rel) in sorted(DEVICE_ALIASES.items()):
        matched = matching_modules(shipped_aliases, modalias)
        if matched != {expected_name}:
            raise GateError(
                f"package modules.alias for {modalias} matches {sorted(matched)}, "
                f"expected only {expected_name!r}"
            )

    run(["depmod", "-b", str(root.resolve()), release])
    patterns = alias_index(modules_root)

    for modalias, (expected_name, expected_rel) in sorted(DEVICE_ALIASES.items()):
        matched = matching_modules(patterns, modalias)
        if matched != {expected_name}:
            raise GateError(
                f"alias collision for {modalias}: matched {sorted(matched)}, "
                f"expected only {expected_name!r}"
            )
        got = resolved_last_module(root, release, modalias)
        want = (modules_root / expected_rel).resolve()
        if got != want:
            raise GateError(
                f"modprobe {modalias} resolved to {got}, expected canonical {want}"
            )

    for name, rel in sorted(REQUIRED_MODULES.items()):
        got = resolved_last_module(root, release, name)
        want = (modules_root / rel).resolve()
        if got != want:
            raise GateError(f"modprobe {name} resolved to {got}, expected {want}")

    return {"modules": len(kos), "extra": len(extra_actual)}


def run_self_tests(root: Path, release: str) -> None:
    modules_root = root / "lib" / "modules" / release
    canonical = modules_root / REQUIRED_MODULES["spmi_mtk_pmif"]
    cases = (
        "spmi-mtk-pmif.ko",
        "spmi-mtk-pmif-r232-spmi.ko",
    )
    base = root.parent
    for filename in cases:
        mutated = base / f"selftest-{filename}"
        if mutated.exists():
            shutil.rmtree(mutated)
        shutil.copytree(root, mutated, symlinks=True)
        stale_dir = mutated / "lib" / "modules" / release / "extra" / "wifi"
        stale_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(canonical, stale_dir / filename)
        failed = False
        try:
            check_tree(mutated, release, require_extra_manifest=True)
        except GateError as exc:
            failed = True
            print(f"selftest ok: rejected extra/wifi/{filename}: {exc.__class__.__name__}")
        if not failed:
            raise GateError(f"selftest failed: extra/wifi/{filename} was accepted")
        shutil.rmtree(mutated)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", required=True, type=Path)
    parser.add_argument("--release", required=True)
    parser.add_argument("--baseline-tar", type=Path)
    parser.add_argument(
        "--work-dir", type=Path,
        help="parent directory for extraction (use repo build/ on Btrfs for replay)",
    )
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--keep-work-dir", action="store_true")
    args = parser.parse_args()

    if not args.package.is_file():
        raise GateError(f"package not found: {args.package}")
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+-.+", args.release):
        raise GateError(
            f"release {args.release!r} must include a localversion suffix "
            "(e.g. 7.3.4-r254-audit-fixes)"
        )

    work_parent = args.work_dir
    if work_parent is not None:
        work_parent.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="check-modules-", dir=work_parent)).resolve()
    try:
        root = work / "root"
        if args.baseline_tar is not None:
            if not args.baseline_tar.is_file():
                raise GateError(f"baseline tar not found: {args.baseline_tar}")
            extract_tar(args.baseline_tar, root)
        extract_tar(args.package, root, args.release)
        stats = check_tree(root, args.release, require_extra_manifest=True)
        if args.baseline_tar is not None:
            print(
                f"ok package {args.package.name}: release={args.release} "
                f"modules={stats['modules']} extra={stats['extra']} "
                f"(upgraded on baseline {args.baseline_tar.name})"
            )
        else:
            print(
                f"ok package {args.package.name}: release={args.release} "
                f"modules={stats['modules']} extra={stats['extra']}"
            )
        if args.self_test:
            run_self_tests(root, args.release)
        return 0
    except GateError as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        return 1
    finally:
        if args.keep_work_dir:
            print(f"kept extraction tree: {work}", file=sys.stderr)
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
