#!/usr/bin/env python3
"""Offline tests for rootfs/overlay/usr/local/sbin/opd-ota.

Uses a real release image plus sparse fake boot/misc partitions.  No device
or root privileges are needed.
"""
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import stat
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "rootfs/overlay/usr/local/sbin/opd-ota"
IMAGE = ROOT / "output/images/boot-r254-audit-fixes-clean-a.img"
IMG_SIZE = 0x4000000
PREFIX_SIZE = 0x400000
BCB_OFF = 2048


def main():
    if not IMAGE.exists():
        sys.exit("missing test image: %s" % IMAGE)
    tmp = Path(tempfile.mkdtemp(prefix="opd-ota-test-"))
    try:
        misc = tmp / "misc"
        boot_a = tmp / "boot_a"
        boot_b = tmp / "boot_b"
        cmdline = tmp / "cmdline"
        state = tmp / "state"
        log = tmp / "opd-ota.log"
        fakebin = tmp / "bin"
        fakebin.mkdir()

        fake_systemctl = fakebin / "systemctl"
        fake_systemctl.write_text(
            "#!/bin/sh\n"
            "case \"$1\" in\n"
            "  is-active) echo active ;;\n"
            "  show) echo greetd.service ;;\n"
            "  list-units) exit 0 ;;\n"
            "  *) echo \"\" ;;\n"
            "esac\n")
        fake_systemctl.chmod(0o755)

        # storage_size() must query block devices through blockdev(8): stat(2)
        # reports st_size == 0 for a block device.  Use a dummy non-regular path
        # and a fake blockdev so the offline suite exercises that branch too.
        fake_blockdev = fakebin / "blockdev"
        fake_blockdev.write_text("#!/bin/sh\necho 67108864\n")
        fake_blockdev.chmod(0o755)

        with open(misc, "wb") as f:
            f.truncate(0x100000)
        for part, fill in ((boot_a, 0x41), (boot_b, 0x42)):
            with open(part, "wb") as f:
                f.truncate(IMG_SIZE)
                f.seek(0)
                f.write(bytes([fill]) * 4096)
                f.seek(PREFIX_SIZE - 4096)
                f.write(bytes([fill ^ 0xff]) * 4096)

        def prefix_sha(path):
            h = hashlib.sha256()
            with open(path, "rb") as f:
                h.update(f.read(PREFIX_SIZE))
            return h.hexdigest()

        a_prefix_before = prefix_sha(boot_a)
        b_prefix_before = prefix_sha(boot_b)

        ns = runpy.run_path(str(SCRIPT))
        old_path = os.environ.get("PATH", "")
        os.environ["PATH"] = str(fakebin) + os.pathsep + old_path
        try:
            assert ns["storage_size"](str(tmp)) == IMG_SIZE
        finally:
            os.environ["PATH"] = old_path
        slots = [
            {"priority": 15, "tries": 7, "successful": 1},
            {"priority": 14, "tries": 7, "successful": 1},
            {"priority": 0, "tries": 0, "successful": 0},
            {"priority": 0, "tries": 0, "successful": 0},
        ]
        with open(misc, "r+b") as f:
            f.seek(BCB_OFF)
            f.write(ns["build"]("_a", slots, 1, 2))
        cmdline.write_text("console=tty0 opd.boot_slot=a\n")

        env = os.environ.copy()
        env.update({
            "OPD_OTA_MISC": str(misc),
            "OPD_OTA_BOOT_A": str(boot_a),
            "OPD_OTA_BOOT_B": str(boot_b),
            "OPD_OTA_CMDLINE": str(cmdline),
            "OPD_OTA_STATE_DIR": str(state),
            "OPD_OTA_LOG": str(log),
            "OPD_OTA_VAR_LIB": str(tmp),
            "OPD_OTA_ALLOW_NONROOT": "1",
            "PATH": str(fakebin) + os.pathsep + env["PATH"],
        })

        def run(*args, ok=True):
            p = subprocess.run([sys.executable, str(SCRIPT)] + list(args),
                               env=env, text=True, capture_output=True)
            if ok and p.returncode != 0:
                raise AssertionError("command failed: %s\nstdout: %s\nstderr: %s"
                                     % (" ".join(args), p.stdout, p.stderr))
            if not ok and p.returncode == 0:
                raise AssertionError("command unexpectedly succeeded: %s\n%s"
                                     % (" ".join(args), p.stdout))
            return p

        def bcb():
            with open(misc, "rb") as f:
                f.seek(BCB_OFF)
                raw = f.read(32)
            return ns["parse"](raw)

        def tx():
            p = state / "transaction.json"
            return json.loads(p.read_text()) if p.exists() else None

        # 1. safe staged write: other slot, prefix preserved, full tail verified
        run("write", "--no-activate", str(IMAGE))
        suffix, _v, _n, s, _valid = bcb()
        assert suffix == "_a", suffix
        assert s[1]["successful"] == 0 and s[1]["tries"] == 0
        assert s[0]["successful"] == 1
        assert tx()["phase"] == "staged"
        assert prefix_sha(boot_a) == a_prefix_before
        assert prefix_sha(boot_b) == b_prefix_before
        tail = ns["sha256_range"](str(boot_b), PREFIX_SIZE, IMG_SIZE - PREFIX_SIZE)
        assert tail == ns["verify_boot_image"](str(IMAGE))

        # 2. staged activate -> committed -> mark successful after boot
        run("activate", "b")
        suffix, _v, _n, s, _valid = bcb()
        assert suffix == "_b"
        assert s[1]["successful"] == 0 and s[1]["tries"] == 7 and s[1]["priority"] == 15
        assert s[0]["successful"] == 1
        assert tx()["phase"] == "committed"
        cmdline.write_text("console=tty0 opd.boot_slot=b\n")
        run("mark-successful", "--wait", "0")
        suffix, _v, _n, s, _valid = bcb()
        assert s[1]["successful"] == 1 and s[1]["tries"] == 7
        assert tx() is None

        # 3. stage a from b, boot it pending, then manual rollback
        run("write", "--no-activate", str(IMAGE))
        assert prefix_sha(boot_a) == a_prefix_before
        run("activate", "a")
        cmdline.write_text("console=tty0 opd.boot_slot=a\n")
        # 3. running pending slot refuses another OTA
        p = run("write", "--no-activate", str(IMAGE), ok=False)
        assert "not successful" in p.stderr
        run("rollback")
        suffix, _v, _n, s, _valid = bcb()
        assert suffix == "_b" and s[0]["successful"] == 0 and s[1]["successful"] == 1
        assert tx() is None

        # 4. after booting b again, an interrupted transaction can be recovered
        cmdline.write_text("console=tty0 opd.boot_slot=b\n")
        run("write", "--no-activate", str(IMAGE))
        p = run("recover")
        assert "staged" in p.stdout and tx()["phase"] == "staged"
        with open(boot_a, "r+b") as f:
            f.seek(PREFIX_SIZE + 1000)
            old = f.read(1)
            f.seek(PREFIX_SIZE + 1000)
            f.write(bytes([old[0] ^ 0xff]))
        p = run("recover")
        assert "discarded" in p.stdout and tx() is None

        # 6. never write the running slot; no slot token is fatal
        run("write", "--no-activate", "--slot", "b", str(IMAGE), ok=False)
        cmdline.write_text("console=tty0\n")
        run("write", "--no-activate", str(IMAGE), ok=False)
        cmdline.write_text("console=tty0 opd.boot_slot=b\n")

        # 7. malformed image is rejected before touching a partition
        bad = tmp / "bad.img"
        bad.write_bytes(b"not an image")
        run("write", "--no-activate", str(bad), ok=False)
        suffix, _v, _n, s, _valid = bcb()
        assert suffix == "_b" and s[1]["successful"] == 1

        print("opd-ota offline tests passed")
    finally:
        shutil.rmtree(tmp)


if __name__ == "__main__":
    main()
