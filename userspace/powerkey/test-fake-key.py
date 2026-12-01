#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Self-test for opd-powerkey.py without touching the physical power key.

Creates a uinput device named "mtk-spmi-keys-test" and a temporary file that
stands in for /sys/class/backlight/.../bl_power, starts the daemon against
both and checks:

  1. first power press  -> backlight off
  2. second power press -> backlight on
  3. 247 (KEY_RFKILL, the old module parameter) is handled like a power key
     and is NOT forwarded
  4. KEY_VOLUMEUP is forwarded through the daemon's uinput device
  5. no power keycode is ever forwarded

Run as root on the tablet.  The daemon only matches its --device path here,
so the real service (and the real backlight) are not touched.
"""

import argparse
import os
import select
import subprocess
import sys
import tempfile
import time

import evdev
from evdev import UInput, ecodes as e

FAKE_NAME = "mtk-spmi-keys-test"
FORWARD_NAME = "opd-powerkey-selftest"


def find_device(name):
    for node in sorted(evdev.list_devices()):
        dev = evdev.InputDevice(node)
        if dev.name == name:
            return dev
        dev.close()
    return None


def drain(dev, timeout):
    out = []
    deadline = time.monotonic() + timeout
    while True:
        left = deadline - time.monotonic()
        if left <= 0:
            return out
        ready, _, _ = select.select([dev.fd], [], [], left)
        if not ready:
            return out
        out.extend(dev.read())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--daemon", default="/usr/local/bin/opd-powerkey")
    parser.add_argument("--log", default="/tmp/opd-powerkey-selftest.log")
    args = parser.parse_args()

    failed = []

    def check(ok, what):
        print(("PASS  " if ok else "FAIL  ") + what)
        if not ok:
            failed.append(what)

    bl = tempfile.NamedTemporaryFile(prefix="opd-bl-", delete=False)
    bl.write(b"0\n")
    bl.close()

    ui = UInput({e.EV_KEY: [e.KEY_POWER, e.KEY_VOLUMEUP, e.KEY_RFKILL]},
                name=FAKE_NAME, bustype=e.BUS_HOST)
    time.sleep(0.5)
    dev = find_device(FAKE_NAME)
    if dev is None:
        print("fake uinput device did not appear")
        ui.close()
        os.unlink(bl.name)
        return 1
    print("fake device:", dev.path)

    log = open(args.log, "w")
    daemon = subprocess.Popen(
        [args.daemon, "--device", dev.path, "--backlight", bl.name,
         "--forward-name", FORWARD_NAME, "--no-touch"],
        stdout=log, stderr=subprocess.STDOUT,
    )
    time.sleep(1.5)
    if daemon.poll() is not None:
        log.close()
        print(open(args.log).read())
        print("daemon exited early")
        return 1

    def bl_state():
        with open(bl.name) as f:
            return f.read().strip()

    fwd = find_device(FORWARD_NAME)
    if fwd is None:
        print("forward device did not appear")
        daemon.terminate()
        return 1

    def press(code):
        ui.write(e.EV_KEY, code, 1)
        ui.syn()
        time.sleep(0.08)
        ui.write(e.EV_KEY, code, 0)
        ui.syn()
        time.sleep(0.25)

    press(e.KEY_POWER)
    check(bl_state() == "1", "power press 1 -> backlight off")
    check(not drain(fwd, 0.3), "KEY_POWER not forwarded")

    press(e.KEY_POWER)
    check(bl_state() == "0", "power press 2 -> backlight on")

    press(e.KEY_RFKILL)
    check(bl_state() == "1", "247 (KEY_RFKILL) treated as power key")
    check(not drain(fwd, 0.3), "247 (KEY_RFKILL) not forwarded")

    press(e.KEY_RFKILL)
    check(bl_state() == "0", "247 press 2 -> backlight on")

    press(e.KEY_VOLUMEUP)
    events = drain(fwd, 0.6)
    codes = [ev.code for ev in events if ev.type == e.EV_KEY and ev.value == 1]
    check(codes == [e.KEY_VOLUMEUP], f"KEY_VOLUMEUP forwarded ({codes})")
    check(not any(c in (116, 143, 247) for c in codes),
          "no power keycode forwarded")

    # Idle screen-off: restart with a short timer and check it fires, then that
    # a forwarded key wakes it again (the manual path is already covered).
    daemon.terminate()
    try:
        daemon.wait(timeout=5)
    except subprocess.TimeoutExpired:
        daemon.kill()
    log.close()
    fwd.close()
    with open(bl.name, "w") as f:
        f.write("0\n")
    log = open(args.log, "a")
    daemon = subprocess.Popen(
        [args.daemon, "--device", dev.path, "--backlight", bl.name,
         "--forward-name", FORWARD_NAME, "--no-touch", "--idle-secs", "1"],
        stdout=log, stderr=subprocess.STDOUT,
    )
    time.sleep(2.5)
    check(bl_state() == "1", "idle timer -> backlight off after 1 s of silence")
    fwd = find_device(FORWARD_NAME)
    press(e.KEY_VOLUMEUP)
    time.sleep(0.3)
    check(bl_state() == "0", "key wakes an idle-off screen")

    daemon.terminate()
    try:
        daemon.wait(timeout=5)
    except subprocess.TimeoutExpired:
        daemon.kill()
    log.close()
    fwd.close()
    dev.close()
    ui.close()
    os.unlink(bl.name)

    print("---- daemon log ----")
    print(open(args.log).read())
    print("RESULT:", "FAIL" if failed else "PASS")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
