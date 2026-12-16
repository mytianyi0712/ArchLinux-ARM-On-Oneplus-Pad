#!/usr/bin/env python3
"""Check that root-executed paths on an installed OPD2407 rootfs are safe.

Usage:
  ./scripts/check-rootfs-perms.py --root DIR [--overlay DIR]

Audit RC-02: an ordinary-user checkout deployed with `rsync -a` leaves
directories, PAM files and units writable by a normal account, so that
account controls what root executes at boot.  This checker verifies an
installed rootfs (fresh or upgraded) instead of trusting the source tree:

  * every ancestor directory from / down to each critical directory is owned
    by uid 0 and not group/other writable;
  * critical trees (systemd units/drop-ins, PAM, greetd, sshd drop-ins,
    udev/modprobe/modules-load/sysctl/tmpfiles/dbus/sysusers config, local
    sbin/bin/lib, opdface, systemd-sleep hooks, /etc and /root top-level
    files) are root-owned and not writable by group or other;
  * files that root executes carry the owner execute bit;
  * Exec* targets of installed units that exist in the rootfs have a safe
    owner/mode chain;
  * with --overlay, every overlay path exists in the rootfs with the same
    type and execute bit.

Symlinks are resolved inside the target root (an absolute link points inside
that root, not the host).  Exit: 0 clean, 1 violations, 2 bad usage.
"""

from __future__ import annotations

import argparse
import os
import stat
import sys

# Directories (and all their ancestors) that must be root-owned and not
# group/other writable: the root execution chain and every root-read config
# directory the overlay writes into.
CRITICAL_DIRS = (
    "/",
    "/etc",
    "/etc/systemd",
    "/etc/systemd/system",
    "/etc/systemd/journald.conf.d",
    "/etc/environment.d",
    "/etc/greetd",
    "/etc/opd",
    "/etc/opd/user-config",
    "/etc/modprobe.d",
    "/etc/modules-load.d",
    "/etc/udev",
    "/etc/udev/rules.d",
    "/etc/sysctl.d",
    "/etc/dbus-1",
    "/etc/dbus-1/system.d",
    "/etc/tmpfiles.d",
    "/etc/sysusers.d",
    "/etc/pam.d",
    "/etc/ssh",
    "/etc/ssh/sshd_config.d",
    "/etc/xdg",
    "/etc/xdg/autostart",
    "/usr",
    "/usr/bin",
    "/usr/lib",
    "/usr/lib/systemd",
    "/usr/lib/systemd/system",
    "/usr/lib/systemd/system-sleep",
    "/usr/lib/gtk-3.0",
    "/usr/lib/gtk-3.0/3.0.0",
    "/usr/lib/opdface",
    "/usr/lib/security",
    "/usr/local",
    "/usr/local/bin",
    "/usr/local/lib",
    "/usr/local/lib/opd",
    "/usr/local/sbin",
    "/root",
    "/root/cam-app",
)

# Trees whose files are all checked recursively.
SCAN_TREES = (
    "/etc/systemd/system",
    "/etc/systemd/journald.conf.d",
    "/etc/environment.d",
    "/etc/greetd",
    "/etc/opd",
    "/etc/modprobe.d",
    "/etc/modules-load.d",
    "/etc/udev/rules.d",
    "/etc/sysctl.d",
    "/etc/dbus-1/system.d",
    "/etc/tmpfiles.d",
    "/etc/sysusers.d",
    "/etc/pam.d",
    "/etc/ssh/sshd_config.d",
    "/etc/xdg/autostart",
    "/usr/local/sbin",
    "/usr/local/bin",
    "/usr/local/lib/opd",
    "/usr/lib/opdface",
    "/usr/lib/security",
    "/usr/lib/systemd/system",
    "/usr/lib/systemd/system-sleep",
    "/usr/lib/gtk-3.0/3.0.0",
    "/root/cam-app",
)

# Top-level files of these directories are checked too (not recursive).
SCAN_FLAT = (
    "/etc",
    "/root",
)

# Files under these trees must carry the owner execute bit.
EXEC_TREES = (
    "/usr/local/sbin",
    "/usr/local/bin",
    "/usr/local/lib/opd",
    "/usr/lib/opdface",
    "/usr/lib/systemd/system-sleep",
)

SKIP_NAMES = {"__pycache__"}
SKIP_SUFFIXES = (".pyc", ".pyo")
UNIT_SUFFIXES = (".service", ".timer", ".socket", ".target", ".path")


def kind_of(mode: int) -> str:
    if stat.S_ISDIR(mode):
        return "dir"
    if stat.S_ISREG(mode):
        return "file"
    if stat.S_ISLNK(mode):
        return "symlink"
    return "special"


def ancestors(path: str) -> list[str]:
    parts = [p for p in path.split("/") if p]
    out = ["/"]
    for i in range(len(parts)):
        out.append("/" + "/".join(parts[: i + 1]))
    return out


class Checker:
    def __init__(self, root: str, overlay: str | None) -> None:
        self.root = os.path.abspath(root)
        self.overlay = os.path.abspath(overlay) if overlay else None
        self.problems: list[str] = []
        self.checked_dirs = 0
        self.checked_files = 0
        self._seen_dirs: set[str] = set()
        self._seen_files: set[tuple[str, bool]] = set()
        self._seen_symlinks: set[str] = set()

    # -- helpers ----------------------------------------------------------
    def _fail(self, msg: str) -> None:
        self.problems.append(msg)

    def _fs(self, target_path: str) -> str:
        if target_path == "/":
            return self.root
        return os.path.join(self.root, target_path.lstrip("/"))

    def resolve(self, abspath: str) -> str | None:
        """Resolve symlinks inside the target root; None when missing/looping."""
        parts = [p for p in abspath.split("/") if p]
        stack: list[str] = []
        hops = 0
        while parts:
            part = parts.pop(0)
            if part == ".":
                continue
            if part == "..":
                if stack:
                    stack.pop()
                continue
            cand = "/" + "/".join(stack + [part])
            fs = self._fs(cand)
            try:
                st = os.lstat(fs)
            except OSError:
                return None
            if stat.S_ISLNK(st.st_mode):
                hops += 1
                if hops > 40:
                    self._fail(f"{abspath}: symlink loop")
                    return None
                link = os.readlink(fs)
                lparts = [p for p in link.split("/") if p]
                if link.startswith("/"):
                    stack = []
                parts = lparts + parts
            else:
                stack.append(part)
        return "/" + "/".join(stack) if stack else "/"

    # -- checks -----------------------------------------------------------
    def check_dir(self, abspath: str) -> bool:
        if abspath in self._seen_dirs:
            return True
        self._seen_dirs.add(abspath)
        fs = self._fs(abspath)
        try:
            st = os.lstat(fs)
        except FileNotFoundError:
            return False
        k = kind_of(st.st_mode)
        if k == "symlink":
            self._check_symlink_node(abspath, st)
            target = self.resolve(abspath)
            if target is not None and target != abspath:
                self.check_dir(target)
            return True
        if k != "dir":
            self._fail(f"{abspath}: expected a directory, found {k}")
            return False
        self.checked_dirs += 1
        if st.st_uid != 0:
            self._fail(f"{abspath}: directory owned by uid {st.st_uid}, expected 0")
        if st.st_mode & 0o022:
            self._fail(
                f"{abspath}: directory mode {oct(st.st_mode & 0o7777)} "
                "is group/other writable"
            )
        return True

    def _check_symlink_node(self, abspath: str, st: os.stat_result) -> None:
        if abspath in self._seen_symlinks:
            return
        self._seen_symlinks.add(abspath)
        if st.st_uid != 0:
            self._fail(f"{abspath}: symlink owned by uid {st.st_uid}, expected 0")

    def check_file(self, abspath: str, require_exec: bool = False) -> None:
        key = (abspath, require_exec)
        if key in self._seen_files:
            return
        self._seen_files.add(key)
        fs = self._fs(abspath)
        try:
            st = os.lstat(fs)
        except FileNotFoundError:
            self._fail(f"{abspath}: missing")
            return
        k = kind_of(st.st_mode)
        if k == "symlink":
            self._check_symlink_node(abspath, st)
            target = self.resolve(abspath)
            if target is not None and target != abspath:
                self.check_file(target, require_exec=require_exec)
            return
        if k == "special":
            # e.g. /dev/null used as a unit mask; node itself must be root's
            if st.st_uid != 0:
                self._fail(f"{abspath}: special file owned by uid {st.st_uid}, expected 0")
            return
        if k != "file":
            self._fail(f"{abspath}: expected a regular file, found {k}")
            return
        self.checked_files += 1
        if st.st_uid != 0:
            self._fail(f"{abspath}: file owned by uid {st.st_uid}, expected 0")
        if st.st_mode & 0o022:
            self._fail(
                f"{abspath}: file mode {oct(st.st_mode & 0o7777)} "
                "is group/other writable"
            )
        if require_exec and not (st.st_mode & 0o100):
            self._fail(
                f"{abspath}: file mode {oct(st.st_mode & 0o7777)} "
                "lacks owner execute bit"
            )

    def check_tree(self, tree: str, require_exec: bool = False) -> None:
        fs = self._fs(tree)
        if not os.path.lexists(fs):
            return
        self.check_dir(tree)
        base = self.resolve(tree)
        if base is None:
            return
        fs = self._fs(base)
        if not os.path.isdir(fs) or os.path.islink(fs):
            return
        for dirpath, dirnames, filenames in os.walk(fs, followlinks=False):
            dirnames[:] = sorted(d for d in dirnames if d not in SKIP_NAMES)
            rel = os.path.relpath(dirpath, fs)
            rel_dir = base if rel == "." else base.rstrip("/") + "/" + rel.replace(os.sep, "/")
            for name in list(dirnames):
                self.check_dir(rel_dir.rstrip("/") + "/" + name)
            for name in sorted(filenames):
                if name in SKIP_NAMES or name.endswith(SKIP_SUFFIXES):
                    continue
                self.check_file(
                    rel_dir.rstrip("/") + "/" + name, require_exec=require_exec
                )

    def check_flat(self, directory: str) -> None:
        fs = self._fs(directory)
        if not os.path.isdir(fs):
            return
        self.check_dir(directory)
        # A 0700 /root is unreachable for normal accounts, so build artifacts
        # owned by other users inside it are not part of the root execution
        # chain (overlay files and unit Exec* targets are checked separately).
        private_root = directory == "/root" and not (os.lstat(fs).st_mode & 0o077)
        for name in sorted(os.listdir(fs)):
            if name in SKIP_NAMES or name.endswith(SKIP_SUFFIXES):
                continue
            abspath = directory.rstrip("/") + "/" + name
            try:
                st = os.lstat(self._fs(abspath))
            except OSError:
                continue
            if kind_of(st.st_mode) == "dir":
                if private_root:
                    if st.st_mode & 0o022:
                        self._fail(
                            f"{abspath}: directory mode {oct(st.st_mode & 0o7777)} "
                            "is group/other writable"
                        )
                else:
                    self.check_dir(abspath)
            else:
                # top-level /root shell scripts are executed by root
                require = directory == "/root" and name.endswith(".sh")
                self.check_file(abspath, require_exec=require)

    def check_unit_execs(self) -> None:
        """Check owner/mode of existing Exec* targets of installed units."""
        for base in ("/etc/systemd/system", "/usr/lib/systemd/system"):
            base_fs = self._fs(base)
            if not os.path.isdir(base_fs):
                continue
            self._check_unit_tree(base, base_fs)

    def _check_unit_tree(self, base: str, base_fs: str) -> None:
        for dirpath, dirnames, filenames in os.walk(base_fs, followlinks=False):
            dirnames[:] = sorted(d for d in dirnames if d not in SKIP_NAMES)
            rel = os.path.relpath(dirpath, base_fs)
            rel_dir = base if rel == "." else base.rstrip("/") + "/" + rel.replace(os.sep, "/")
            for name in sorted(filenames):
                if not name.endswith(UNIT_SUFFIXES):
                    continue
                abspath = rel_dir.rstrip("/") + "/" + name
                target = self.resolve(abspath)
                if target is None:
                    continue
                fs = self._fs(target)
                if not os.path.isfile(fs) or os.path.islink(fs):
                    continue
                try:
                    with open(fs, encoding="utf-8", errors="replace") as f:
                        lines = f.readlines()
                except OSError:
                    continue
                section = None
                for raw in lines:
                    line = raw.strip()
                    if not line or line.startswith(("#", ";")):
                        continue
                    if line.startswith("[") and line.endswith("]"):
                        section = line[1:-1]
                        continue
                    if section != "Service" or "=" not in line:
                        continue
                    key, value = line.split("=", 1)
                    key = key.strip()
                    if not key.startswith("Exec"):
                        continue
                    tokens = value.split()
                    if not tokens:
                        continue
                    token = tokens[0]
                    while token[:1] in ("-", "@", "+", "!"):
                        token = token[1:]
                    if not token.startswith("/") or "%" in token or "$" in token:
                        continue
                    if os.path.lexists(self._fs(token)):
                        self.check_file(token, require_exec=True)

    def check_overlay(self) -> None:
        assert self.overlay is not None
        ov = self.overlay
        if not os.path.isdir(ov):
            self._fail(f"--overlay: {ov}: not a directory")
            return
        for dirpath, dirnames, filenames in os.walk(ov, followlinks=False):
            dirnames[:] = sorted(d for d in dirnames if d not in SKIP_NAMES)
            rel = os.path.relpath(dirpath, ov)
            base = "/" if rel == "." else "/" + rel.replace(os.sep, "/")
            if rel != ".":
                if not self.check_dir(base):
                    self._fail(f"{base}: overlay directory missing from rootfs")
            for name in sorted(filenames):
                if name in SKIP_NAMES or name.endswith(SKIP_SUFFIXES):
                    continue
                src = os.path.join(dirpath, name)
                abspath = base.rstrip("/") + "/" + name
                sst = os.lstat(src)
                s_kind = kind_of(sst.st_mode)
                try:
                    tst = os.lstat(self._fs(abspath))
                except FileNotFoundError:
                    self._fail(f"{abspath}: overlay file missing from rootfs")
                    continue
                t_kind = kind_of(tst.st_mode)
                if s_kind == "symlink":
                    if t_kind != "symlink":
                        self._fail(f"{abspath}: overlay symlink is a {t_kind} in rootfs")
                        continue
                    if os.readlink(src) != os.readlink(self._fs(abspath)):
                        self._fail(f"{abspath}: overlay symlink target differs in rootfs")
                    self.check_file(abspath)
                    continue
                if t_kind == "symlink" or t_kind != "file":
                    self._fail(f"{abspath}: overlay file is a {t_kind} in rootfs")
                    continue
                src_exec = bool(sst.st_mode & 0o111)
                self.check_file(abspath, require_exec=src_exec)
                if src_exec and not (tst.st_mode & 0o111):
                    self._fail(f"{abspath}: overlay script lost its execute bit")

    def run(self) -> None:
        all_dirs: set[str] = set()
        for d in CRITICAL_DIRS:
            all_dirs.update(ancestors(d))
        for d in sorted(all_dirs):
            self.check_dir(d)
        for tree in SCAN_TREES:
            self.check_tree(tree, require_exec=tree in EXEC_TREES)
        for directory in SCAN_FLAT:
            self.check_flat(directory)
        self.check_unit_execs()
        if self.overlay is not None:
            self.check_overlay()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default="/", help="installed rootfs root (default /)")
    ap.add_argument("--overlay", help="also require every path of this overlay in the rootfs")
    ap.add_argument("-q", "--quiet", action="store_true")
    args = ap.parse_args()

    if not os.path.isdir(args.root):
        print(f"check-rootfs-perms: {args.root}: not a directory", file=sys.stderr)
        return 2

    checker = Checker(args.root, args.overlay)
    checker.run()
    if checker.problems:
        for problem in checker.problems:
            print("FAIL " + problem)
        print(f"check-rootfs-perms: {len(checker.problems)} problem(s)")
        return 1
    if not args.quiet:
        print(
            f"check-rootfs-perms: OK ({checker.checked_dirs} dirs, "
            f"{checker.checked_files} files)"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
