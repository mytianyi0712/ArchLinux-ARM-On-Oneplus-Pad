#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Expose legacy org.freedesktop.ScreenSaver inhibitors to opd-powerkey.

KWin 6.8.3 implements org.freedesktop.ScreenSaver.Inhibit as a stub: it hands
out a cookie but neither adds a PowerDevil inhibition nor stops its own idle
detector.  Applications that only use this legacy interface (VLC, older
Firefox builds, some XWayland games) therefore still lose the display after
the idle timeout.

This user-session monitor watches the session bus for Inhibit/UnInhibit
method calls, keeps a per-sender count, and publishes it in

    /run/user/<uid>/opd-idle-watch

The root opd-powerkey daemon reads that file only while it is fresh and
defers blanking while the count is non-zero.  Cookies are not decoded: every
UnInhibit releases one inhibition, which is how applications use the API, and
a sender that disappears is dropped through NameOwnerChanged.

Monitoring instead of owning org.freedesktop.ScreenSaver is deliberate: KWin
owns that name and still has to answer locking calls, so replacing the service
would break the screen locker.
"""

import os
import signal
import sys

import dbus
import dbus.mainloop.glib
from gi.repository import GLib

try:  # PyGObject >= 3.44; the GLib fallback is deprecated but still works
    from gi.repository import GLibUnix
except ImportError:
    GLibUnix = None

STATE_NAME = "opd-idle-watch"
HEARTBEAT_SECS = 5
SERVICE = "org.freedesktop.ScreenSaver"


class Watcher:
    def __init__(self):
        runtime = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
        self.path = os.path.join(runtime, STATE_NAME)
        self.counts = {}
        self.bus = None

    def write(self):
        """Publish the live inhibition count; the mtime is the heartbeat."""
        total = sum(self.counts.values())
        tmp = self.path + ".tmp"
        try:
            with open(tmp, "w") as f:
                f.write(f"{total}\n")
            os.chmod(tmp, 0o644)
            os.replace(tmp, self.path)
        except OSError as exc:
            print(f"opd-idle-watch: write {self.path}: {exc}", flush=True)

    def heartbeat(self):
        self.write()
        return True

    def update(self, total_before):
        total = sum(self.counts.values())
        if total != total_before:
            print(f"opd-idle-watch: inhibitors={total}", flush=True)
        self.write()

    def on_message(self, _bus, msg):
        try:
            kind = msg.get_type()
            if kind == dbus.lowlevel.MESSAGE_TYPE_METHOD_CALL:
                if msg.get_interface() != SERVICE:
                    return dbus.lowlevel.HANDLER_RESULT_HANDLED
                sender = msg.get_sender() or "?"
                member = msg.get_member()
                before = sum(self.counts.values())
                if member == "Inhibit":
                    self.counts[sender] = self.counts.get(sender, 0) + 1
                    self.update(before)
                elif member == "UnInhibit":
                    left = self.counts.get(sender, 0) - 1
                    if left > 0:
                        self.counts[sender] = left
                    else:
                        self.counts.pop(sender, None)
                    self.update(before)
            elif kind == dbus.lowlevel.MESSAGE_TYPE_SIGNAL \
                    and msg.get_member() == "NameOwnerChanged":
                name, _old, new = msg.get_args_list()
                if not new and name in self.counts:
                    print(f"opd-idle-watch: {name} vanished, dropping "
                          f"{self.counts[name]} inhibitor(s)", flush=True)
                    del self.counts[name]
                    self.write()
        except Exception as exc:  # never let one message kill the monitor
            print(f"opd-idle-watch: message: {exc}", flush=True)
        # HANDLED is required: a monitor that returns NOT_YET_HANDLED makes
        # libdbus send an error reply, and dbus-broker then disconnects the
        # monitor for sending on a monitor connection.
        return dbus.lowlevel.HANDLER_RESULT_HANDLED

    def run(self):
        dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
        self.bus = dbus.SessionBus()
        self.bus.set_exit_on_disconnect(True)
        try:
            self.bus.call_blocking(
                "org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus.Monitoring", "BecomeMonitor", "asu",
                (["type='method_call',interface='" + SERVICE + "'",
                  "type='signal',sender='org.freedesktop.DBus',"
                  "member='NameOwnerChanged'"], 0))
        except dbus.exceptions.DBusException as exc:
            print(f"opd-idle-watch: cannot monitor the session bus: {exc}",
                  flush=True)
            return 1
        self.bus.add_message_filter(self.on_message)
        self.write()
        print(f"opd-idle-watch: monitoring {SERVICE} on {self.path}", flush=True)
        GLib.timeout_add_seconds(HEARTBEAT_SECS, self.heartbeat)
        loop = GLib.MainLoop()

        def cleanup():
            try:
                os.unlink(self.path)
            except OSError:
                pass
            loop.quit()
            return False

        add_signal = (GLibUnix.signal_add if GLibUnix is not None
                      else GLib.unix_signal_add)
        for sig in (signal.SIGTERM, signal.SIGINT):
            add_signal(GLib.PRIORITY_DEFAULT, sig, cleanup)
        loop.run()
        return 0


def main():
    return Watcher().run()


if __name__ == "__main__":
    sys.exit(main())
