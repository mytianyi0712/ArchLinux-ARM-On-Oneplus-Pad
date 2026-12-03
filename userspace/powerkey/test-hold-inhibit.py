#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Hold a legacy org.freedesktop.ScreenSaver.Inhibit for a few seconds.

Run as the desktop user while testing the idle screen-off:

    ./test-hold-inhibit.py 30

It prints the cookie, keeps the D-Bus connection open (closing it would
release the inhibition), then calls UnInhibit.  KWin 6.8.3 accepts the call
but does nothing with it; opd-idle-watch is what turns it into a deferred
opd-powerkey blank.
"""

import argparse
import sys
import time

import dbus


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("seconds", nargs="?", type=float, default=20.0)
    args = parser.parse_args()
    bus = dbus.SessionBus()
    service = bus.get_object("org.freedesktop.ScreenSaver",
                             "/org/freedesktop/ScreenSaver")
    cookie = service.Inhibit("opd-powerkey test", "verify legacy inhibitor",
                             dbus_interface="org.freedesktop.ScreenSaver")
    print(f"cookie {cookie}; holding for {args.seconds:.0f}s", flush=True)
    try:
        time.sleep(args.seconds)
    finally:
        service.UnInhibit(cookie, dbus_interface="org.freedesktop.ScreenSaver")
        print(f"released {cookie}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
