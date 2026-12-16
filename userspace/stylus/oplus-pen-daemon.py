#!/usr/bin/env python3
"""
OPPO / OnePlus Pencil daemon.

- keeps the BLE pencil connected (triggered by the wireless charger presence)
- exposes battery / charging / connection state on the session bus as
  org.oplus.Pen  (path /org/oplus/Pen, interface org.oplus.Pen)
- reads the pen's HID side button (KEY_F21) and injects a configurable
  key combination through /dev/uinput
"""

import glob
import json
import os
import re
import struct
import sys
import threading
import time

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

try:
    import evdev
    from evdev import InputDevice, UInput, ecodes, KeyEvent
except Exception as exc:  # pragma: no cover
    evdev = None
    print("evdev import failed: %s" % exc, flush=True)

BUS_NAME = "org.oplus.Pen"
OBJ_PATH = "/org/oplus/Pen"
IFACE = "org.oplus.Pen"

BLUEZ = "org.bluez"
BLUEZ_ROOT = "/"
CHARGER_DIR = "/sys/class/oplus_wireless/pencil"
STATE_DIR = os.path.expanduser("~/.local/state/oplus-pen")
CONFIG_DIR = os.path.expanduser("~/.config/oplus-pen")
CONFIG_PATH = os.path.join(CONFIG_DIR, "config.json")

TRACE = os.environ.get("OPLUS_PEN_TRACE", "1") == "1"

DEFAULT_CONFIG = {
    # Empty by default: a shipped MAC belongs to one physical pen, so every
    # other device would look for a pen that is not there (audit §16.2).
    # Discovery falls back to device_name; the config UI writes the MAC of the
    # user's own pen on first pairing.
    "mac": "",
    "device_name": "OnePlus Pencil",
    "bindings": {
        "single": "ctrl+z",
        "double": "ctrl+shift+z",
        "long": "super+s",
    },
    "long_press_ms": 700,
    "double_click_ms": 250,
    "grab_hid": True,
    "auto_reconnect": True,
    "poll_interval": 60,
    "reconnect_interval": 60,
}

MODIFIERS = {
    "ctrl": "KEY_LEFTCTRL",
    "control": "KEY_LEFTCTRL",
    "shift": "KEY_LEFTSHIFT",
    "alt": "KEY_LEFTALT",
    "super": "KEY_LEFTMETA",
    "meta": "KEY_LEFTMETA",
    "win": "KEY_LEFTMETA",
}

# characters that show up from Gdk key names / common aliases
KEY_ALIASES = {
    "esc": "ESC",
    "escape": "ESC",
    "enter": "ENTER",
    "return": "ENTER",
    "space": "SPACE",
    "backspace": "BACKSPACE",
    "back_space": "BACKSPACE",
    "delete": "DELETE",
    "del": "DELETE",
    "tab": "TAB",
    "pageup": "PAGEUP",
    "page_up": "PAGEUP",
    "pagedown": "PAGEDOWN",
    "page_down": "PAGEDOWN",
    "home": "HOME",
    "end": "END",
    "insert": "INSERT",
    "up": "UP",
    "down": "DOWN",
    "left": "LEFT",
    "right": "RIGHT",
    "print": "PRINT",
    "printscreen": "PRINT",
    "print_screen": "PRINT",
    "capslock": "CAPSLOCK",
    "caps_lock": "CAPSLOCK",
}


def log(*args):
    print(time.strftime("%H:%M:%S"), *args, flush=True)


def keycode_from_name(name):
    if not evdev:
        return None
    n = name.strip().lower()
    if n in MODIFIERS:
        return ecodes.ecodes[MODIFIERS[n]]
    n = KEY_ALIASES.get(n, n)
    up = n.upper()
    if len(up) == 1 and ("A" <= up <= "Z" or "0" <= up <= "9"):
        return ecodes.ecodes["KEY_" + up]
    if up.startswith("F") and up[1:].isdigit():
        return ecodes.ecodes.get("KEY_" + up)
    for cand in ("KEY_" + up, "KEY_" + up.replace(" ", ""), "KEY_" + up.replace("_", "")):
        if cand in ecodes.ecodes:
            return ecodes.ecodes[cand]
    return None


def parse_combo(combo):
    """'ctrl+shift+z' -> ([KEY_LEFTCTRL, KEY_LEFTSHIFT], KEY_Z)"""
    parts = [p.strip() for p in str(combo).split("+") if p.strip()]
    if not parts:
        return None
    mods = []
    for p in parts[:-1]:
        k = keycode_from_name(p)
        if k is None:
            return None
        mods.append(k)
    key = keycode_from_name(parts[-1])
    if key is None:
        return None
    return mods, key


class Config:
    def __init__(self):
        self.lock = threading.Lock()
        self.data = json.loads(json.dumps(DEFAULT_CONFIG))
        self.load()

    def load(self):
        try:
            with open(CONFIG_PATH, "r") as f:
                user = json.load(f)
            if isinstance(user, dict):
                for k, v in user.items():
                    if k == "bindings" and isinstance(v, dict):
                        self.data["bindings"].update({a: b for a, b in v.items()
                                                      if a in ("single", "double", "long")})
                    else:
                        self.data[k] = v
        except FileNotFoundError:
            os.makedirs(CONFIG_DIR, exist_ok=True)
            self.save()
        except Exception as exc:
            log("config load failed:", exc)

    def save(self):
        os.makedirs(CONFIG_DIR, exist_ok=True)
        tmp = CONFIG_PATH + ".tmp"
        with open(tmp, "w") as f:
            json.dump(self.data, f, indent=2, ensure_ascii=False)
            f.write("\n")
        os.replace(tmp, CONFIG_PATH)

    def get(self):
        with self.lock:
            return json.loads(json.dumps(self.data))

    def set(self, data):
        with self.lock:
            if not isinstance(data, dict):
                return False
            for k in ("bindings", "long_press_ms", "double_click_ms", "grab_hid",
                      "auto_reconnect", "poll_interval", "reconnect_interval",
                      "mac", "device_name"):
                if k in data:
                    self.data[k] = data[k]
            for action in ("single", "double", "long"):
                combo = self.data["bindings"].get(action, "")
                if combo and parse_combo(combo) is None:
                    log("invalid combo for", action, repr(combo))
                    return False
            self.save()
            return True


class KeyEmitter:
    def __init__(self, config):
        self.config = config
        self.lock = threading.Lock()
        self.ui = None
        self.rebuild()

    def rebuild(self):
        if not evdev:
            return
        keys = set()
        with self.config.lock:
            for combo in self.config.data["bindings"].values():
                parsed = parse_combo(combo) if combo else None
                if parsed:
                    mods, key = parsed
                    keys.update(mods)
                    keys.add(key)
        if not keys:
            keys = {ecodes.KEY_A}
        with self.lock:
            if self.ui:
                try:
                    self.ui.close()
                except Exception:
                    pass
            try:
                self.ui = UInput({ecodes.EV_KEY: sorted(keys)},
                                 name="oplus-pen-virtual", version=1)
                log("uinput ready with %d keys" % len(keys))
            except Exception as exc:
                self.ui = None
                log("uinput open failed:", exc)

    def emit(self, combo):
        parsed = parse_combo(combo) if combo else None
        if not parsed:
            return False
        mods, key = parsed
        with self.lock:
            ui = self.ui
            if ui is None:
                return False
            try:
                for m in mods:
                    ui.write(ecodes.EV_KEY, m, 1)
                    ui.syn()
                time.sleep(0.005)
                ui.write(ecodes.EV_KEY, key, 1)
                ui.syn()
                time.sleep(0.01)
                ui.write(ecodes.EV_KEY, key, 0)
                ui.syn()
                for m in reversed(mods):
                    ui.write(ecodes.EV_KEY, m, 0)
                    ui.syn()
                return True
            except Exception as exc:
                log("emit failed:", exc)
                return False


class HidButton:
    """Reads KEY_F21 from the pen's HID input device and classifies clicks."""

    def __init__(self, daemon):
        self.daemon = daemon
        self.dev = None
        self.thread = None
        self.stop = threading.Event()
        self.lock = threading.Lock()
        self.down_at = None
        self.long_fired = False
        self.click_count = 0
        self.double_pending = False
        self.long_timer = None
        self.single_timer = None

    def find_device(self):
        for d in glob.glob("/sys/class/input/event*/device/name"):
            try:
                name = open(d).read().strip()
            except OSError:
                continue
            if name != self.daemon.config.get()["device_name"]:
                continue
            ev = "/dev/input/" + d.split("/")[-3]
            try:
                return InputDevice(ev)
            except Exception as exc:
                log("open", ev, "failed:", exc)
        return None

    def start(self):
        if self.thread and self.thread.is_alive():
            return
        self.stop.clear()
        self.thread = threading.Thread(target=self.run, name="hid", daemon=True)
        self.thread.start()

    def run(self):
        while not self.stop.is_set():
            dev = self.find_device()
            if dev is None:
                time.sleep(2)
                continue
            grabbed = False
            want_grab = bool(self.daemon.config.get().get("grab_hid", True))
            if want_grab:
                try:
                    dev.grab()
                    grabbed = True
                except Exception as exc:
                    log("grab failed:", exc)
            if want_grab and not grabbed:
                # The HID button is a keyboard-like device: if the grab failed
                # the side button reaches the compositor as its own key *and*
                # this daemon still injects the configured combo, so every press
                # fires twice.  Do not process events we do not exclusively own;
                # retry the grab on the next loop (audit §16.2).
                log("not processing HID button: device is not exclusively grabbed (would double-fire)")
                try:
                    dev.close()
                except Exception:
                    pass
                time.sleep(2)
                continue
            log("HID button attached:", dev.path, dev.name)
            try:
                for ev in dev.read_loop():
                    if self.stop.is_set():
                        break
                    if ev.type == ecodes.EV_KEY and ev.code == ecodes.KEY_F21:
                        if TRACE:
                            log("trace kernel->daemon %.1fms value=%d"
                                % ((time.time() - ev.timestamp()) * 1000.0, ev.value))
                        self.on_key(ev.value)
            except Exception as exc:
                log("hid read ended:", exc)
            finally:
                try:
                    dev.ungrab()
                except Exception:
                    pass
                dev.close()
            time.sleep(1)

    def _cancel(self, timer):
        if timer:
            timer.cancel()
        return None

    def on_key(self, value):
        cfg = self.daemon.config.get()
        long_ms = int(cfg.get("long_press_ms", 700))
        dbl_ms = int(cfg.get("double_click_ms", 250))
        # as long as nothing is bound to "double" there is no reason to make a
        # single click wait for the double click window
        double_bound = bool((cfg.get("bindings") or {}).get("double"))

        action = None
        with self.lock:
            if value == 1:  # press
                self.down_at = time.monotonic()
                self.long_fired = False
                if double_bound and self.click_count == 1:
                    self.double_pending = True
                self.single_timer = self._cancel(self.single_timer)
                self.long_timer = self._cancel(self.long_timer)
                self.long_timer = threading.Timer(long_ms / 1000.0, self._on_long)
                self.long_timer.daemon = True
                self.long_timer.start()
            elif value == 0:  # release
                self.long_timer = self._cancel(self.long_timer)
                if self.long_fired:
                    self.click_count = 0
                    self.double_pending = False
                elif self.double_pending:
                    self.double_pending = False
                    self.click_count = 0
                    self.single_timer = self._cancel(self.single_timer)
                    action = "double"
                elif not double_bound:
                    self.click_count = 0
                    action = "single"
                else:
                    self.click_count = 1
                    self.single_timer = self._cancel(self.single_timer)
                    self.single_timer = threading.Timer(dbl_ms / 1000.0, self._finish_single)
                    self.single_timer.daemon = True
                    self.single_timer.start()
        if action:
            self.daemon.fire(action)

    def _on_long(self):
        with self.lock:
            if self.down_at is None:
                return
            self.long_fired = True
            self.click_count = 0
            self.double_pending = False
            self.single_timer = self._cancel(self.single_timer)
        self.daemon.fire("long")

    def _finish_single(self):
        with self.lock:
            if self.double_pending or self.click_count != 1:
                return
            self.click_count = 0
        self.daemon.fire("single")


class PenDaemon(dbus.service.Object):
    def __init__(self, sysbus, session):
        super().__init__(session, OBJ_PATH)
        self.bus = sysbus
        self.session = session
        self.config = Config()
        self.emitter = KeyEmitter(self.config)
        self.hid = HidButton(self)
        self.state_lock = threading.Lock()
        self.connected = False
        self.battery = -1
        self.charging = False
        self.present = False
        self.name = self.config.get().get("device_name", "OnePlus Pencil")
        self.dev_path = None
        self.dev = None
        self.props = None
        self.gatt_ready = False
        self.notify_paths = {}
        self.connect_busy = False
        self.last_connect_try = 0.0
        self.connect_failures = 0
        self._gatt_tries = 0
        self.om = dbus.Interface(sysbus.get_object(BLUEZ, BLUEZ_ROOT),
                                 "org.freedesktop.DBus.ObjectManager")
        sysbus.add_signal_receiver(self.on_props, dbus_interface="org.freedesktop.DBus.Properties",
                                signal_name="PropertiesChanged", path_keyword="path")
        self.hid.start()
        GLib.timeout_add_seconds(1, self.poll_charger)
        GLib.timeout_add_seconds(2, self.poll_connection)
        GLib.timeout_add_seconds(1, self.tick)
        self.refresh_device()

    # ---- D-Bus API -------------------------------------------------
    @dbus.service.method(IFACE, in_signature="", out_signature="s")
    def GetStatus(self):
        return json.dumps(self.status(), ensure_ascii=False)

    @dbus.service.method(IFACE, in_signature="", out_signature="s")
    def GetConfig(self):
        return json.dumps(self.config.get(), ensure_ascii=False)

    @dbus.service.method(IFACE, in_signature="s", out_signature="b")
    def SetConfig(self, payload):
        try:
            data = json.loads(payload)
        except Exception:
            return False
        ok = self.config.set(data)
        if ok:
            self.emitter.rebuild()
            self.emit_status()
        return ok

    @dbus.service.method(IFACE, in_signature="s", out_signature="b")
    def EmitCombo(self, combo):
        return self.emitter.emit(combo)

    @dbus.service.method(IFACE, in_signature="", out_signature="b")
    def Reconnect(self):
        self.request_connect(force=True)
        return True

    @dbus.service.signal(IFACE, signature="s")
    def StatusChanged(self, payload):
        pass

    # ---- helpers ---------------------------------------------------
    def status(self):
        with self.state_lock:
            return {
                "connected": self.connected,
                "battery": self.battery,
                "charging": self.charging,
                "present": self.present,
                "name": self.name,
                "mac": self.config.get().get("mac", ""),
                "config": self.config.get(),
            }

    def fire(self, action):
        combo = self.config.get()["bindings"].get(action, "")
        log("action", action, "->", repr(combo))
        if combo:
            t0 = time.time()
            ok = self.emitter.emit(combo)
            if TRACE:
                log("trace emit %s %.1fms ok=%s"
                    % (action, (time.time() - t0) * 1000.0, ok))

    def emit_status(self):
        try:
            self.StatusChanged(json.dumps(self.status(), ensure_ascii=False))
        except Exception as exc:
            log("emit status failed:", exc)

    def refresh_device(self):
        try:
            objs = self.om.GetManagedObjects()
        except Exception as exc:
            log("object manager failed:", exc)
            return
        mac = str(self.config.get().get("mac", "")).upper()
        name = self.config.get().get("device_name", "")
        found = None
        for path, ifaces in objs.items():
            d = ifaces.get("org.bluez.Device1")
            if not d:
                continue
            addr = str(d.get("Address", "")).upper()
            if (mac and addr == mac) or (name and str(d.get("Name", "")) == name):
                found = (path, d)
                break
        if not found:
            self.dev_path = None
            self.dev = None
            self.props = None
            return
        path, d = found
        if path != self.dev_path:
            log("found device", path, d.get("Address"), d.get("Name"))
            self.dev_path = path
            obj = self.bus.get_object(BLUEZ, path)
            self.dev = dbus.Interface(obj, "org.bluez.Device1")
            self.props = dbus.Interface(obj, "org.freedesktop.DBus.Properties")
        self.name = str(d.get("Alias") or d.get("Name") or name)
        self.set_connected(bool(d.get("Connected", False)))

    def set_connected(self, value):
        changed = value != self.connected
        self.connected = value
        if changed:
            log("connected =", value)
            self.gatt_ready = False
            self._gatt_tries = 0
            if value:
                self.connect_failures = 0
                GLib.timeout_add(500, self.setup_gatt)
                GLib.timeout_add(1500, self.read_battery)
            self.emit_status()

    def on_props(self, interface, changed, invalidated, path=None):
        if path is None:
            return
        if path in self.notify_paths and "Value" in changed:
            uuid = self.notify_paths[path]
            try:
                val = bytes(changed["Value"])
            except Exception:
                return
            if val and (uuid.startswith("00002a19") or uuid.startswith("180937bc")):
                level = val[0]
                if 0 <= level <= 100 and level != self.battery:
                    self.battery = level
                    log("battery notify =", level)
                    self.emit_status()
            return
        if path != self.dev_path:
            return
        if "Connected" in changed:
            self.set_connected(bool(changed["Connected"]))
        if "Name" in changed or "Alias" in changed:
            self.name = str(changed.get("Alias") or changed.get("Name") or self.name)
            self.emit_status()

    def find_gatt(self, uuid_prefix):
        try:
            objs = self.om.GetManagedObjects()
        except Exception:
            return []
        out = []
        for path, ifaces in objs.items():
            if self.dev_path and not path.startswith(self.dev_path + "/"):
                continue
            c = ifaces.get("org.bluez.GattCharacteristic1")
            if not c:
                continue
            if str(c.get("UUID", "")).lower().startswith(uuid_prefix):
                out.append((path, c))
        return out

    def setup_gatt(self):
        if not self.connected:
            return False
        wanted = ("00002a19", "00002a4d", "00002a22", "18093046", "180937bc",
                  "1809396a", "180938ac", "180932da")
        done = 0
        for prefix in wanted:
            for path, c in self.find_gatt(prefix):
                flags = [str(f) for f in c.get("Flags", [])]
                if "notify" not in flags and "indicate" not in flags:
                    continue
                try:
                    obj = self.bus.get_object(BLUEZ, path)
                    dbus.Interface(obj, "org.bluez.GattCharacteristic1").StartNotify()
                    self.notify_paths[path] = str(c.get("UUID", "")).lower()
                    done += 1
                except Exception as exc:
                    log("StartNotify", path, "failed:", exc)
        log("GATT notifications enabled:", done)
        if done == 0 and self.connected and self._gatt_tries < 3:
            # BlueZ often needs a moment after Connected=true before the GATT
            # objects are exported.  The old code gave up after the single
            # 500 ms attempt, so a slightly slow pair lost battery and button
            # notifications for the whole session (audit §16.2).
            self._gatt_tries += 1
            GLib.timeout_add_seconds(2, self.retry_gatt)
            return False
        self._gatt_tries = 0
        self.gatt_ready = True
        self.emit_status()
        return False

    def retry_gatt(self):
        if not self.connected or self.gatt_ready:
            return False
        return self.setup_gatt()

    def read_battery(self):
        if not self.connected:
            return False
        for path, c in self.find_gatt("00002a19"):
            try:
                obj = self.bus.get_object(BLUEZ, path)
                val = dbus.Interface(obj, "org.bluez.GattCharacteristic1").ReadValue({})
                if val:
                    self.battery = int(bytes(val)[0])
                    log("battery =", self.battery)
                    self.emit_status()
            except Exception as exc:
                log("read battery failed:", exc)
        return False

    def poll_charger(self):
        present = False
        soc = -1
        try:
            present = open(os.path.join(CHARGER_DIR, "present")).read().strip() == "1"
        except OSError:
            present = False
        try:
            soc = int(open(os.path.join(CHARGER_DIR, "rx_soc")).read().strip())
        except OSError:
            soc = -1
        removed = self.present and not present
        if present != self.present:
            log("charger present =", present, "soc =", soc)
            self.present = present
            if present and soc >= 0 and soc != self.battery:
                self.battery = soc
            self.emit_status()
        elif present and soc >= 0 and soc != self.battery:
            self.battery = soc
            self.emit_status()
        self.charging = self.present
        if removed:
            # Off the charger means it can be used now: a connect attempt made
            # while it was charging would have timed out and grown the backoff.
            self.connect_failures = 0
            self.last_connect_try = 0.0
            if self.config.get().get("auto_reconnect", True):
                self.request_connect(force=True)
        return True

    def poll_connection(self):
        if self.dev_path is None:
            self.refresh_device()
        # While on the wireless charger the pen does not accept BLE
        # connections; do not burn 25 s connect timeouts or grow the backoff.
        if (self.dev_path and not self.connected and not self.present
                and self.config.get().get("auto_reconnect", True)):
            self.request_connect()
        return True

    def tick(self):
        # any properties changed on the device are handled by on_props
        return True

    def request_connect(self, force=False):
        if not self.dev_path:
            self.refresh_device()
        if not self.dev_path or self.connected or self.connect_busy:
            return
        now = time.monotonic()
        base = self.config.get().get("reconnect_interval", 60)
        # A failing attempt holds the radio in a 100% duty connect scan for
        # its 20 s timeout, so back off while the pen stays away. The kernel
        # accept list still finds it within one of its 10 s scans.
        interval = min(base * (2 ** max(0, self.connect_failures - 1)), 600)
        if not force and now - self.last_connect_try < interval:
            return
        self.last_connect_try = now
        self.connect_busy = True

        def work():
            try:
                log("connecting", self.dev_path)
                self.dev.Connect()
                self.connect_failures = 0
                log("connect request returned")
            except Exception as exc:
                self.connect_failures = min(self.connect_failures + 1, 4)
                log("connect failed:", exc)
            finally:
                self.connect_busy = False

        threading.Thread(target=work, daemon=True).start()


def main():
    os.makedirs(STATE_DIR, exist_ok=True)
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    sysbus = dbus.SystemBus()
    session = dbus.SessionBus()
    name = dbus.service.BusName(BUS_NAME, session)
    PenDaemon(sysbus, session)
    log("daemon started as", name)
    GLib.MainLoop().run()


if __name__ == "__main__":
    main()