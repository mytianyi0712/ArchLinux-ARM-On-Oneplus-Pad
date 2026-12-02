#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""OPD2407 power key == screen (backlight) on/off.

The MT6363 PMIC keys are exposed by the polled mtk-spmi-keys driver as a
normal input device.  If KEY_POWER reaches KWin/ksmserver, KDE opens its
"shutdown" dialog and that dialog powers the tablet off after a timeout;
with USB attached the PMIC then boots it again, which looks like "a short
power press reboots the tablet after a while".

This daemon grabs the key device so the compositor never sees the power
key, then turns the KTZ8866 backlight off/on.  It does NOT use DPMS:

  The NT36532 is a TDDI panel (touch and display share one die).  Stopping
  the DSI video (DPMS off) kills the touch core; the touch driver then spins
  on a dead IRQ line, hammers the CPU with bad frames and the tablet hard
  resets.  That is exactly what happened on 2026-11-30 17:42 (the kernel log
  shows `opd_tp_spi: panel prepare: firmware reloaded`, then the journal
  stops without any shutdown record).  Keeping the DSI running and only
  switching the backlight is the safe "screen off" for this panel.

It does not suspend, does not lock the session and does not touch the rest
of the session.  Every other key of the device (the second PMIC key reports
KEY_VOLUMEUP) is forwarded through uinput, so volume handling keeps working.
A key press or a touch while the backlight is off turns it back on.

The power keycode may be switched to KEY_WAKEUP through the driver module
parameter (see modprobe-mtk-spmi-keys.conf); all known keycodes are accepted.
"""

import argparse
import fcntl
import os
import select
import signal
import struct
import sys
import time

import evdev
from evdev import ecodes

DEVICE_NAME = "mtk-spmi-keys"
TOUCH_NAME = "NVTCapacitive"
HALL_NAME = "opd-hall"
FORWARD_NAME = "opd-powerkey-forward"
BACKLIGHT = "/sys/class/backlight/opd-ktz8866/bl_power"

# Numeric constants on purpose: this tablet's python-evdev maps KEY_WAKEUP to
# 143 while 247 is KEY_RFKILL.  247 was used as the module parameter by
# mistake, so keep accepting it (and never forward it: the kernel rfkill
# handler would soft-block Wi-Fi/Bluetooth).
KEY_POWER = 116
KEY_WAKEUP = 143
KEY_RFKILL = 247
POWER_KEYS = (KEY_POWER, KEY_WAKEUP, KEY_RFKILL)

DEBUG = os.environ.get("OPD_POWERKEY_DEBUG") == "1"


def log(msg):
    print(msg, flush=True)


def switch_state(dev):
    """Return the EV_SW bitmap (EVIOCGSW) of an input device."""
    buf = bytearray(8)
    try:
        fcntl.ioctl(dev.fd, 0x8008451b, buf)  # EVIOCGSW(8)
    except OSError:
        return 0
    return struct.unpack("<Q", buf)[0]


def find_device(name):
    for path in sorted(evdev.list_devices()):
        try:
            dev = evdev.InputDevice(path)
        except OSError:
            continue
        if dev.name == name:
            return dev
        dev.close()
    return None


def backlight_read(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError as exc:
        log(f"read {path}: {exc}")
        return None


def backlight_set(path, off):
    try:
        with open(path, "w") as f:
            f.write("1\n" if off else "0\n")
        return True
    except OSError as exc:
        log(f"write {path}: {exc}")
        return False


def toggle_screen(path, state):
    """Invert the backlight.  Returns the new "screen is off" state."""
    if state is None:
        state = backlight_read(path) == "1"
    target = not state
    ok = backlight_set(path, target)
    log(f"power key: backlight {'off' if target else 'on'} "
        f"({'ok' if ok else 'failed'})")
    return target if ok else state


def set_screen_off(path, state, reason):
    """Turn the backlight off (used by the idle timer)."""
    if state:
        return True
    ok = backlight_set(path, True)
    log(f"idle: backlight off ({'ok' if ok else 'failed'}) [{reason}]")
    return ok


def wake(path, state, reason):
    """Turn the backlight on; returns the new "screen off" flag."""
    if not state:
        return False
    if backlight_set(path, False):
        log(f"wake by {reason}")
        return False
    return True


def forward_capabilities(dev):
    caps = dev.capabilities(verbose=False)
    forward = {}
    for ev_type, codes in caps.items():
        if ev_type == ecodes.EV_SYN:
            continue
        if ev_type == ecodes.EV_KEY:
            codes = [c for c in codes if c not in POWER_KEYS]
            if not codes:
                continue
        forward[ev_type] = codes
    return forward


def run(dev, backlight, forward_name, touch_name, idle_secs=0.0, hall_name=HALL_NAME):
    ui = evdev.UInput(
        forward_capabilities(dev),
        name=forward_name,
        vendor=0x0000,
        product=0x0000,
        version=0x0001,
        bustype=ecodes.BUS_HOST,
    )
    log(f"grabbing {dev.path} ({dev.name}) and forwarding other keys")
    dev.grab()

    screen_off = backlight_read(backlight) == "1"
    log(f"backlight {backlight}: {'off' if screen_off else 'on'}")
    touch = None
    touch_scan_at = 0.0
    touch_ignore_until = 0.0

    # The cover hall switch (opd-hall) reports EV_SW/SW_LID.  Grab it so
    # logind does not turn a "screen off" into a suspend; this daemon owns the
    # lid policy: closed -> backlight off, open -> backlight on.
    hall = find_device(hall_name) if hall_name else None
    hall_scan_at = 0.0
    if hall is not None:
        try:
            hall.grab()
            log(f"grabbing {hall.path} ({hall.name}) for lid switch")
        except OSError as exc:
            log(f"grab {hall.path}: {exc}")
            hall.close()
            hall = None
    else:
        log(f"lid switch {hall_name!r} not present")

    if hall is not None and switch_state(hall) & (1 << ecodes.SW_LID):
        if backlight_set(backlight, True):
            screen_off = True
        log("lid already closed at start: backlight off")

    # Idle screen-off (audit P0-2/P0-7): KDE's own DPMS path cannot be used on
    # this TDDI panel, so the daemon switches the backlight off after a period
    # of complete input silence.  Any key or touch wakes it, exactly like the
    # manual power-key path.  A manual off is not disturbed: the timer only ever
    # turns an already-on screen off, and the manual key resets it.
    last_activity = time.monotonic()

    try:
        while True:
            fds = [dev.fd]
            if touch is None and touch_name:
                now = time.monotonic()
                if now >= touch_scan_at:
                    touch_scan_at = now + 2.0
                    touch = find_device(touch_name)
            if touch is not None:
                fds.append(touch.fd)
            if hall is None and hall_name:
                now = time.monotonic()
                if now >= hall_scan_at:
                    hall_scan_at = now + 2.0
                    hall = find_device(hall_name)
                    if hall is not None:
                        try:
                            hall.grab()
                            log(f"grabbing {hall.path} ({hall.name}) "
                                f"for lid switch")
                        except OSError as exc:
                            log(f"grab {hall.path}: {exc}")
                            hall.close()
                            hall = None
            if hall is not None:
                fds.append(hall.fd)

            # Wake often enough to honour the idle deadline without a busy loop.
            timeout = 1.0
            if idle_secs > 0 and not screen_off:
                timeout = min(timeout, max(0.05, idle_secs - (time.monotonic() - last_activity)))
            try:
                ready, _, _ = select.select(fds, [], [], timeout)
            except InterruptedError:
                continue

            if dev.fd in ready:
                for event in dev.read():
                    if event.type == ecodes.EV_KEY \
                            and event.code in POWER_KEYS:
                        if DEBUG:
                            log(f"power event code={event.code} "
                                f"value={event.value}")
                        if event.value == 1:
                            screen_off = toggle_screen(backlight, screen_off)
                            last_activity = time.monotonic()
                            # The finger that pressed the key must not be
                            # woken by a stray touch event right after.
                            touch_ignore_until = time.monotonic() + 0.4
                        continue

                    if DEBUG and event.type == ecodes.EV_KEY:
                        log(f"forward key code={event.code} "
                            f"value={event.value}")
                    if event.type == ecodes.EV_KEY and event.value == 1:
                        last_activity = time.monotonic()
                        screen_off = wake(backlight, screen_off, "key")
                    ui.write_event(event)

            if touch is not None and touch.fd in ready:
                try:
                    list(touch.read())
                except OSError:
                    touch.close()
                    touch = None
                    continue
                last_activity = time.monotonic()
                if time.monotonic() >= touch_ignore_until:
                    screen_off = wake(backlight, screen_off, "touch")

            if hall is not None and hall.fd in ready:
                try:
                    events = list(hall.read())
                except OSError:
                    hall.close()
                    hall = None
                    continue
                for event in events:
                    if event.type != ecodes.EV_SW or event.code != ecodes.SW_LID:
                        continue
                    if DEBUG:
                        log(f"lid event value={event.value}")
                    last_activity = time.monotonic()
                    if event.value:
                        if not screen_off:
                            if backlight_set(backlight, True):
                                screen_off = True
                            log(f"lid closed: backlight "
                                f"{'off' if screen_off else 'on'}")
                    else:
                        screen_off = wake(backlight, screen_off, "lid open")

            if idle_secs > 0 and not screen_off:
                if time.monotonic() - last_activity >= idle_secs:
                    if set_screen_off(backlight, screen_off, f"{idle_secs:.0f}s idle"):
                        screen_off = True
    finally:
        try:
            dev.ungrab()
        except OSError:
            pass
        if hall is not None:
            try:
                hall.ungrab()
            except OSError:
                pass
            hall.close()
        if touch is not None:
            touch.close()
        ui.close()


def wait_for_device(name, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        dev = find_device(name)
        if dev is not None:
            return dev
        time.sleep(1.0)
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--device",
        default=DEVICE_NAME,
        help="input device name or /dev/input/eventN path "
             f"(default: {DEVICE_NAME})",
    )
    parser.add_argument(
        "--wait",
        type=float,
        default=30.0,
        help="seconds to wait for the device at startup (default: 30)",
    )
    parser.add_argument(
        "--backlight",
        default=BACKLIGHT,
        help=f"backlight bl_power path (default: {BACKLIGHT})",
    )
    parser.add_argument(
        "--forward-name",
        default=FORWARD_NAME,
        help=f"uinput device name (default: {FORWARD_NAME})",
    )
    parser.add_argument(
        "--touch",
        default=TOUCH_NAME,
        help=f"touch device that wakes the screen (default: {TOUCH_NAME})",
    )
    parser.add_argument(
        "--no-touch",
        action="store_true",
        help="do not watch the touch device",
    )
    parser.add_argument(
        "--hall",
        default=HALL_NAME,
        help=f"lid switch input device name (default: {HALL_NAME}); "
             "use an empty value to disable",
    )
    parser.add_argument(
        "--idle-secs",
        type=float,
        default=0.0,
        help="turn the backlight off after this many seconds of input silence "
             "(0 disables the idle timer; default 0)",
    )
    args = parser.parse_args()

    if args.device.startswith("/dev/"):
        dev = evdev.InputDevice(args.device)
    else:
        dev = wait_for_device(args.device, args.wait)
    if dev is None:
        log(f"input device {args.device!r} not found")
        return 1

    def stop(_signum, _frame):
        raise SystemExit(0)

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)

    try:
        run(dev, args.backlight, args.forward_name,
            None if args.no_touch else args.touch, args.idle_secs,
            args.hall or None)
    except SystemExit:
        log("stopping")
    finally:
        dev.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
