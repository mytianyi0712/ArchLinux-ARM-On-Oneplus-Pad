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
import collections
import ctypes
import ctypes.util
import fcntl
import glob
import os
import pwd
import select
import signal
import struct
import subprocess
import sys
import time

import evdev
from evdev import ecodes

DEVICE_NAME = "mtk-spmi-keys"
TOUCH_NAME = "NVTCapacitive"
HALL_NAME = "opd-hall"
FORWARD_NAME = "opd-powerkey-forward"
BACKLIGHT = "/sys/class/backlight/opd-ktz8866/bl_power"

# While the backlight is off the desktop shell is still animating: on this
# device quickshell issues enough GPU work to keep the panthor-job IRQ around
# 1200/s, which in turn keeps the CPU out of any deep idle state.  Pausing the
# shell for the duration of the screen-off period drops that to zero; it is
# resumed before the backlight comes back on.  Set OPD_POWERKEY_SHELL="" (or
# pass --no-pause-shell) to disable this.
SHELL_NAME = os.environ.get("OPD_POWERKEY_SHELL", "quickshell")
_shell_paused = False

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


def shell_pid(name):
    """Find a process by comm name (the shell has no stable PID)."""
    if not name:
        return None
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            with open(f"/proc/{entry}/comm") as f:
                if f.read().strip() == name:
                    return int(entry)
        except OSError:
            continue
    return None


def shell_pause(paused):
    """SIGSTOP/SIGCONT the desktop shell, idempotently."""
    global _shell_paused
    if not SHELL_NAME or paused == _shell_paused:
        return
    pid = shell_pid(SHELL_NAME)
    if pid is None:
        return
    try:
        os.kill(pid, signal.SIGSTOP if paused else signal.SIGCONT)
        _shell_paused = paused
        log(f"shell {SHELL_NAME} ({pid}): "
            f"{'paused' if paused else 'resumed'}")
    except OSError as exc:
        log(f"shell {pid} {'stop' if paused else 'cont'}: {exc}")


# ---------------------------------------------------------------------------
# Keep-awake inhibitors
#
# The idle timer must not blank the screen while something holds the session
# awake.  Plasma has two independent inhibitor paths and neither covers the
# other:
#
#   * PowerDevil's PolicyAgent (ChangeScreenSettings) aggregates logind's
#     `systemd-inhibit --what=idle` locks and xdg-desktop-portal Inhibit Idle
#     requests.  KWin does not know about them.
#   * Wayland's idle-inhibit protocol (Caelestia's KeepAwake widget, video
#     players, games) only stops KWin's own idle detector and is invisible on
#     D-Bus.
#
# So the idle clock lives in KWin: ext-idle-notify-v1 gets a notification with
# the idle timeout, KWin restarts it on any input (including mouse input this
# daemon never sees) and stops it while a Wayland inhibitor is active.  The
# idled event is then checked against PolicyAgent before the backlight is
# switched off.  When no compositor or no ext-idle-notify is available the
# daemon falls back to the plain input-silence timer.
POLICY_AGENT_SERVICE = "org.kde.Solid.PowerManagement"
POLICY_AGENT_PATH = "/org/kde/Solid/PowerManagement/PolicyAgent"
POLICY_AGENT_IFACE = "org.kde.Solid.PowerManagement.PolicyAgent"
POLICY_CHANGE_SCREEN = 4       # RequiredPolicy::ChangeScreenSettings
POLICY_RECHECK = 10.0          # seconds between checks while postponed
WAYLAND_RETRY = 2.0            # seconds between compositor (re)connects

# opd-idle-watch publishes legacy org.freedesktop.ScreenSaver inhibitors here.
# The file is only trusted while its heartbeat is recent, so stopping the
# watcher falls back to the old behaviour instead of pinning the screen on.
LEGACY_INHIBIT_FILE = "opd-idle-watch"
LEGACY_INHIBIT_STALE = 20.0


class _WlMessage(ctypes.Structure):
    pass


class _WlInterface(ctypes.Structure):
    pass


_WlMessage._fields_ = [
    ("name", ctypes.c_char_p),
    ("signature", ctypes.c_char_p),
    ("types", ctypes.POINTER(ctypes.POINTER(_WlInterface))),
]
_WlInterface._fields_ = [
    ("name", ctypes.c_char_p),
    ("version", ctypes.c_int),
    ("method_count", ctypes.c_int),
    ("methods", ctypes.POINTER(_WlMessage)),
    ("event_count", ctypes.c_int),
    ("events", ctypes.POINTER(_WlMessage)),
]

_VoidFunc = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_void_p)
_GlobalFunc = ctypes.CFUNCTYPE(
    None, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32,
    ctypes.c_char_p, ctypes.c_uint32)
_GlobalRemoveFunc = ctypes.CFUNCTYPE(
    None, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32)


class _RegistryListener(ctypes.Structure):
    _fields_ = [("global_", _GlobalFunc), ("global_remove", _GlobalRemoveFunc)]


class _NotificationListener(ctypes.Structure):
    _fields_ = [("idled", _VoidFunc), ("resumed", _VoidFunc)]


class _WlApi:
    __slots__ = ("lib", "registry", "seat", "notifier", "notification",
                 "keep")


_WL_API = None


def _wayland_api():
    """Load libwayland-client and build the ext-idle-notify interfaces."""
    global _WL_API
    if _WL_API is not None:
        return _WL_API
    libname = ctypes.util.find_library("wayland-client") \
        or "libwayland-client.so.0"
    try:
        lib = ctypes.CDLL(libname)
    except OSError as exc:
        log(f"idle: {libname}: {exc}")
        return None

    def core_interface(name):
        symbol = ctypes.c_char.in_dll(lib, name)
        return ctypes.cast(ctypes.addressof(symbol),
                           ctypes.POINTER(_WlInterface))

    try:
        registry = core_interface("wl_registry_interface")
        seat = core_interface("wl_seat_interface")
    except (ValueError, AttributeError) as exc:
        log(f"idle: wayland symbols: {exc}")
        return None

    notification = _WlInterface()
    notification.name = b"ext_idle_notification_v1"
    notification.version = 1
    notification_methods = (_WlMessage * 1)(
        _WlMessage(b"destroy", b"", None),
    )
    notification_events = (_WlMessage * 2)(
        _WlMessage(b"idled", b"", None),
        _WlMessage(b"resumed", b"", None),
    )
    notification.method_count = 1
    notification.methods = ctypes.cast(notification_methods,
                                       ctypes.POINTER(_WlMessage))
    notification.event_count = 2
    notification.events = ctypes.cast(notification_events,
                                      ctypes.POINTER(_WlMessage))

    idle_types = (ctypes.POINTER(_WlInterface) * 3)(
        ctypes.pointer(notification), None, seat)
    notifier_methods = (_WlMessage * 3)(
        _WlMessage(b"destroy", b"", None),
        _WlMessage(b"get_idle_notification", b"nuo", idle_types),
        _WlMessage(b"get_input_idle_notification", b"2nuo", idle_types),
    )
    notifier = _WlInterface()
    notifier.name = b"ext_idle_notifier_v1"
    notifier.version = 2
    notifier.method_count = 3
    notifier.methods = ctypes.cast(notifier_methods,
                                   ctypes.POINTER(_WlMessage))

    lib.wl_display_connect.restype = ctypes.c_void_p
    lib.wl_display_connect.argtypes = [ctypes.c_char_p]
    lib.wl_display_get_fd.restype = ctypes.c_int
    lib.wl_display_get_fd.argtypes = [ctypes.c_void_p]
    lib.wl_display_dispatch.restype = ctypes.c_int
    lib.wl_display_dispatch.argtypes = [ctypes.c_void_p]
    lib.wl_display_flush.restype = ctypes.c_int
    lib.wl_display_flush.argtypes = [ctypes.c_void_p]
    lib.wl_display_roundtrip.restype = ctypes.c_int
    lib.wl_display_roundtrip.argtypes = [ctypes.c_void_p]
    lib.wl_display_disconnect.argtypes = [ctypes.c_void_p]
    lib.wl_proxy_get_version.restype = ctypes.c_uint32
    lib.wl_proxy_get_version.argtypes = [ctypes.c_void_p]
    lib.wl_proxy_marshal_flags.restype = ctypes.c_void_p
    lib.wl_proxy_add_listener.restype = ctypes.c_int
    lib.wl_proxy_add_listener.argtypes = [
        ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p]

    api = _WlApi()
    api.lib = lib
    api.registry = registry
    api.seat = seat
    api.notifier = notifier
    api.notification = notification
    api.keep = (notification_methods, notification_events, idle_types,
                notifier_methods, ctypes.pointer(notification))
    _WL_API = api
    return api


class _WaylandConn:
    """One connection to the compositor and its idle notification."""

    def __init__(self, path, timeout_ms, emit):
        self.path = path
        self.timeout_ms = int(timeout_ms)
        self.emit = emit
        self.api = None
        self.display = None
        self.fd = -1
        self.registry = None
        self.seat = None
        self.notifier = None
        self.notification = None
        self._registry_listener = None
        self._notification_listener = None

    def _marshal(self, proxy, opcode, iface, version, *args):
        return self.api.lib.wl_proxy_marshal_flags(
            ctypes.c_void_p(proxy), opcode, iface,
            ctypes.c_uint32(version), ctypes.c_uint32(0), *args)

    def open(self):
        api = _wayland_api()
        if api is None:
            return False
        self.api = api
        self.display = api.lib.wl_display_connect(self.path.encode())
        if not self.display:
            if DEBUG:
                log(f"idle: connect {self.path}: failed")
            return False
        self.fd = api.lib.wl_display_get_fd(ctypes.c_void_p(self.display))
        self.registry = self._marshal(self.display, 1, api.registry, 1, None)
        if not self.registry:
            return False
        self._registry_listener = _RegistryListener(
            _GlobalFunc(self._on_global),
            _GlobalRemoveFunc(lambda *_args: None),
        )
        api.lib.wl_proxy_add_listener(
            ctypes.c_void_p(self.registry),
            ctypes.cast(ctypes.byref(self._registry_listener),
                        ctypes.c_void_p),
            None)
        if api.lib.wl_display_roundtrip(ctypes.c_void_p(self.display)) < 0:
            return False
        return self._arm()

    def _on_global(self, _data, registry, name, interface, version):
        try:
            iface = interface.decode() if interface else ""
        except UnicodeDecodeError:
            return
        if iface == "wl_seat" and self.seat is None:
            self.seat = self._marshal(
                registry, 0, self.api.seat, 1,
                ctypes.c_uint32(name), ctypes.c_char_p(interface),
                ctypes.c_uint32(1), None)
        elif iface == "ext_idle_notifier_v1" and self.notifier is None:
            self.notifier = self._marshal(
                registry, 0, ctypes.pointer(self.api.notifier), 1,
                ctypes.c_uint32(name), ctypes.c_char_p(interface),
                ctypes.c_uint32(1), None)

    def _arm(self):
        if self.notification:
            self.api.lib.wl_proxy_marshal_flags(
                ctypes.c_void_p(self.notification), 0, None,
                ctypes.c_uint32(self.api.lib.wl_proxy_get_version(
                    ctypes.c_void_p(self.notification))), ctypes.c_uint32(1))
            self.notification = None
        if not self.notifier or not self.seat:
            return False
        self.notification = self._marshal(
            self.notifier, 1, ctypes.pointer(self.api.notification), 1,
            None, ctypes.c_uint32(self.timeout_ms),
            ctypes.c_void_p(self.seat))
        if not self.notification:
            return False
        self._notification_listener = _NotificationListener(
            _VoidFunc(lambda *_args: self.emit("idled")),
            _VoidFunc(lambda *_args: self.emit("resumed")),
        )
        self.api.lib.wl_proxy_add_listener(
            ctypes.c_void_p(self.notification),
            ctypes.cast(ctypes.byref(self._notification_listener),
                        ctypes.c_void_p),
            None)
        self.api.lib.wl_display_flush(ctypes.c_void_p(self.display))
        return True

    def rearm(self):
        self._arm()

    def dispatch(self):
        if not self.display:
            return False
        return self.api.lib.wl_display_dispatch(
            ctypes.c_void_p(self.display)) >= 0

    def close(self):
        if self.display and self.api is not None:
            self.api.lib.wl_display_disconnect(ctypes.c_void_p(self.display))
        self.display = None
        self.fd = -1
        self.registry = None
        self.seat = None
        self.notifier = None
        self.notification = None


class DesktopSession:
    __slots__ = ("user", "uid", "runtime_dir", "sockets", "wayland")

    def __init__(self, user, uid, runtime_dir, sockets):
        self.user = user
        self.uid = uid
        self.runtime_dir = runtime_dir
        self.sockets = sockets
        self.wayland = sockets[0]


def _loginctl(*args):
    try:
        res = subprocess.run(("loginctl",) + args, capture_output=True,
                             text=True, timeout=2.0)
    except (OSError, subprocess.SubprocessError):
        return None
    if res.returncode != 0:
        return None
    return res.stdout


def _newest_first(paths):
    def mtime(path):
        try:
            return os.stat(path).st_mtime
        except OSError:
            return 0.0
    return sorted(paths, key=mtime, reverse=True)


def desktop_session():
    """Find the active Wayland session (name, uid and display socket)."""
    listing = _loginctl("list-sessions", "--no-legend")
    if listing:
        for line in listing.splitlines():
            fields = line.split()
            if len(fields) < 3 or not fields[0].isdigit() \
                    or not fields[1].isdigit():
                continue
            session_id, uid_text, user = fields[0], fields[1], fields[2]
            info = _loginctl("show-session", session_id,
                             "-p", "Type", "-p", "Active", "-p", "State")
            if not info:
                continue
            props = dict(item.split("=", 1) for item in info.splitlines()
                         if "=" in item)
            if props.get("Type") != "wayland" \
                    or props.get("Active") != "yes" \
                    or props.get("State") not in (None, "active"):
                continue
            uid = int(uid_text)
            runtime_dir = f"/run/user/{uid}"
            paths = [p for p in glob.glob(f"{runtime_dir}/wayland-*")
                     if not p.endswith(".lock")]
            if paths:
                return DesktopSession(user, uid, runtime_dir,
                                      _newest_first(paths))
    # logind unavailable: fall back to the newest socket on the machine.
    paths = [p for p in glob.glob("/run/user/*/wayland-*")
             if not p.endswith(".lock")]
    if not paths:
        return None
    best = _newest_first(paths)[0]
    runtime_dir = os.path.dirname(best)
    uid = int(os.path.basename(runtime_dir))
    try:
        user = pwd.getpwuid(uid).pw_name
    except KeyError:
        return None
    return DesktopSession(user, uid, runtime_dir, [best])


def policy_inhibited(session):
    """True when PowerDevil reports an inhibitor against screen changes."""
    if session is None:
        return False
    env = {
        "PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        "XDG_RUNTIME_DIR": session.runtime_dir,
        "DBUS_SESSION_BUS_ADDRESS": f"unix:path={session.runtime_dir}/bus",
        "LC_ALL": "C",
    }
    try:
        res = subprocess.run(
            ("runuser", "-u", session.user, "--",
             "busctl", "--user", "call",
             POLICY_AGENT_SERVICE, POLICY_AGENT_PATH, POLICY_AGENT_IFACE,
             "HasInhibition", "u", str(POLICY_CHANGE_SCREEN)),
            capture_output=True, text=True, timeout=1.0, env=env,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        if DEBUG:
            log(f"idle: policy agent: {exc}")
        return False
    if res.returncode != 0:
        if DEBUG:
            log(f"idle: policy agent: {res.stderr.strip()}")
        return False
    return res.stdout.strip().endswith("true")


def legacy_inhibited(session):
    """True while a legacy ScreenSaver inhibitor is held.

    opd-idle-watch writes the number of live
    org.freedesktop.ScreenSaver.Inhibit cookies.  KWin itself is a stub for
    that interface, so this is the only way those applications are seen.
    A stale file means the watcher is not running; ignore it.
    """
    if session is None:
        return False
    path = os.path.join(session.runtime_dir, LEGACY_INHIBIT_FILE)
    try:
        if time.time() - os.stat(path).st_mtime > LEGACY_INHIBIT_STALE:
            return False
        with open(path) as f:
            return int(f.read().strip() or "0") > 0
    except (OSError, ValueError) as exc:
        if DEBUG:
            log(f"idle: legacy inhibitor: {exc}")
        return False


class IdleGuard:
    """Decide when the idle backlight timer may fire.

    While connected to the compositor the notification's idled event is the
    clock; PolicyAgent is consulted before every blank.  While disconnected the
    plain input-silence timer keeps working exactly as before.
    """

    def __init__(self, timeout, use_compositor=True):
        self.timeout = float(timeout)
        self.use_compositor = use_compositor
        self.last_activity = time.monotonic()
        self.session = None
        self.conn = None
        self.retry_at = 0.0
        self.postponed = False
        self.next_policy = 0.0
        self.blank = False
        self.events = collections.deque()

    def note_activity(self, now=None):
        self.last_activity = time.monotonic() if now is None else now
        self.blank = False

    def fileno(self):
        return self.conn.fd if self.conn is not None else -1

    def rearm(self):
        """Restart the idle period after the screen was woken."""
        self.blank = False
        self.postponed = False
        if self.conn is not None:
            self.conn.rearm()

    def dispatch(self):
        if self.conn is None:
            return
        if not self.conn.dispatch():
            self._drop()
            return
        while self.events:
            if self.events.popleft() == "idled":
                self._idled()
            else:
                self._resumed()

    def poll(self, now=None):
        """Serve reconnects/postponement; True means "blank the screen"."""
        now = time.monotonic() if now is None else now
        if self.use_compositor and self.conn is None \
                and now >= self.retry_at:
            self._connect(now)
        if self.postponed and now >= self.next_policy:
            if policy_inhibited(self.session) \
                    or legacy_inhibited(self.session):
                self.next_policy = now + POLICY_RECHECK
            else:
                self.postponed = False
                log("idle: inhibitors released, timer restarted")
                if self.conn is not None:
                    self.conn.rearm()
        if self.conn is not None:
            blank, self.blank = self.blank, False
            return blank
        return now - self.last_activity >= self.timeout

    def remaining(self, now=None):
        """Upper bound for the next select() timeout."""
        if self.conn is not None:
            return 1.0
        now = time.monotonic() if now is None else now
        return max(0.05, self.timeout - (now - self.last_activity))

    def close(self):
        if self.conn is not None:
            self.conn.close()
            self.conn = None

    def _idled(self):
        policy = policy_inhibited(self.session)
        legacy = legacy_inhibited(self.session)
        if policy or legacy:
            self.postponed = True
            self.next_policy = time.monotonic() + POLICY_RECHECK
            log("idle: blank deferred by %s inhibitor"
                % ("session" if policy else "legacy ScreenSaver"))
            # A notification that is already idle would miss a Wayland
            # inhibitor added later; arm a fresh one for the next check.
            if self.conn is not None:
                self.conn.rearm()
        elif self.postponed:
            # The D-Bus inhibitor went away since the last probe.  KWin never
            # saw it, so restart the idle period rather than blanking now.
            self.postponed = False
            log("idle: inhibitors released, timer restarted")
            if self.conn is not None:
                self.conn.rearm()
        else:
            self.blank = True

    def _resumed(self):
        self.postponed = False
        self.next_policy = 0.0
        self.blank = False
        self.last_activity = time.monotonic()

    def _drop(self):
        log("idle: compositor connection lost, using input-silence timer")
        if self.conn is not None:
            self.conn.close()
        self.conn = None
        self.session = None
        self.postponed = False
        self.blank = False
        self.events.clear()
        self.retry_at = time.monotonic() + WAYLAND_RETRY
        # Do not blank the instant the compositor restarts: give the fallback
        # timer a full period from now.
        self.last_activity = time.monotonic()

    def _connect(self, now):
        self.retry_at = now + WAYLAND_RETRY
        session = desktop_session()
        if session is None:
            if DEBUG:
                log("idle: no active wayland session")
            return
        conn = None
        for path in session.sockets:
            candidate = _WaylandConn(path, self.timeout * 1000.0,
                                     self.events.append)
            if candidate.open():
                conn = candidate
                break
            candidate.close()
        if conn is None:
            if DEBUG:
                log(f"idle: ext-idle-notify unavailable on {session.wayland}")
            return
        self.session = session
        self.conn = conn
        self.postponed = False
        log(f"idle: compositor idle tracking on {conn.path}")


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
    if ok:
        shell_pause(target)
    log(f"power key: backlight {'off' if target else 'on'} "
        f"({'ok' if ok else 'failed'})")
    return target if ok else state


def set_screen_off(path, state, reason):
    """Turn the backlight off (used by the idle timer)."""
    if state:
        return True
    ok = backlight_set(path, True)
    if ok:
        shell_pause(True)
    log(f"idle: backlight off ({'ok' if ok else 'failed'}) [{reason}]")
    return ok


def wake(path, state, reason):
    """Turn the backlight on; returns the new "screen off" flag."""
    if not state:
        return False
    # Resume the shell first so the frame it shows is the one painted as the
    # panel lights up.
    shell_pause(False)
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


def run(dev, backlight, forward_name, touch_name, idle_secs=0.0,
        hall_name=HALL_NAME, use_idle_inhibit=True):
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
    if screen_off:
        shell_pause(True)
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
    #
    # The clock is the compositor's own idle notification (see IdleGuard), so
    # keep-awake inhibitors are honoured.  With no compositor the guard falls
    # back to input silence.
    idle_guard = IdleGuard(idle_secs, use_idle_inhibit) if idle_secs > 0 else None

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

            wl_fd = -1
            if idle_guard is not None:
                wl_fd = idle_guard.fileno()
                if wl_fd >= 0:
                    fds.append(wl_fd)

            # Wake often enough to honour the idle deadline without a busy loop.
            timeout = 1.0
            if idle_guard is not None and not screen_off:
                timeout = min(timeout, idle_guard.remaining())
            try:
                ready, _, _ = select.select(fds, [], [], timeout)
            except InterruptedError:
                continue

            if wl_fd >= 0 and wl_fd in ready:
                idle_guard.dispatch()

            if dev.fd in ready:
                for event in dev.read():
                    if event.type == ecodes.EV_KEY \
                            and event.code in POWER_KEYS:
                        if DEBUG:
                            log(f"power event code={event.code} "
                                f"value={event.value}")
                        if event.value == 1:
                            was_off = screen_off
                            screen_off = toggle_screen(backlight, screen_off)
                            if idle_guard is not None:
                                idle_guard.note_activity()
                                if was_off and not screen_off:
                                    # The power key is grabbed, so KWin never
                                    # saw it: restart its idle notification.
                                    idle_guard.rearm()
                            # The finger that pressed the key must not be
                            # woken by a stray touch event right after.
                            touch_ignore_until = time.monotonic() + 0.4
                        continue

                    if DEBUG and event.type == ecodes.EV_KEY:
                        log(f"forward key code={event.code} "
                            f"value={event.value}")
                    if event.type == ecodes.EV_KEY and event.value == 1:
                        was_off = screen_off
                        screen_off = wake(backlight, screen_off, "key")
                        if idle_guard is not None:
                            idle_guard.note_activity()
                            if was_off and not screen_off:
                                idle_guard.rearm()
                    ui.write_event(event)

            if touch is not None and touch.fd in ready:
                try:
                    list(touch.read())
                except OSError:
                    touch.close()
                    touch = None
                    continue
                was_off = screen_off
                if idle_guard is not None:
                    idle_guard.note_activity()
                if time.monotonic() >= touch_ignore_until:
                    screen_off = wake(backlight, screen_off, "touch")
                    if was_off and not screen_off and idle_guard is not None:
                        idle_guard.rearm()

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
                    if idle_guard is not None:
                        idle_guard.note_activity()
                    if event.value:
                        if not screen_off:
                            if backlight_set(backlight, True):
                                screen_off = True
                                shell_pause(True)
                            log(f"lid closed: backlight "
                                f"{'off' if screen_off else 'on'}")
                    else:
                        was_off = screen_off
                        screen_off = wake(backlight, screen_off, "lid open")
                        if was_off and not screen_off and idle_guard is not None:
                            idle_guard.rearm()

            if idle_guard is not None:
                if idle_guard.poll() and not screen_off:
                    if set_screen_off(backlight, screen_off,
                                      f"{idle_secs:.0f}s idle"):
                        screen_off = True
                    else:
                        # bl_power write failed: retry after a full period
                        # instead of staying on until the next input.
                        idle_guard.rearm()
    finally:
        if idle_guard is not None:
            idle_guard.close()
        shell_pause(False)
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
        help="turn the backlight off after this many seconds without input "
             "or keep-awake inhibitors (0 disables the idle timer; default 0)",
    )
    parser.add_argument(
        "--no-idle-inhibit",
        action="store_true",
        help="ignore compositor and PowerDevil keep-awake inhibitors "
             "(debugging only)",
    )
    parser.add_argument(
        "--no-pause-shell",
        action="store_true",
        help="do not SIGSTOP the desktop shell while the screen is off",
    )
    args = parser.parse_args()

    if args.no_pause_shell:
        global SHELL_NAME
        SHELL_NAME = ""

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
            args.hall or None, not args.no_idle_inhibit)
    except SystemExit:
        log("stopping")
    finally:
        dev.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
