#!/usr/bin/env python3
"""GTK4 configuration UI for the OPPO / OnePlus Pencil side button."""

import json
import os
import sys

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Gdk", "4.0")
from gi.repository import Gdk, Gio, GLib, Gtk

BUS_NAME = "org.oplus.Pen"
OBJ_PATH = "/org/oplus/Pen"
IFACE = "org.oplus.Pen"
CONFIG_PATH = os.path.expanduser("~/.config/oplus-pen/config.json")

ACTIONS = [
    ("single", "单击"),
    ("double", "双击"),
    ("long", "长按"),
]

GDK_NAME_MAP = {
    "Page_Up": "pageup",
    "Page_Down": "pagedown",
    "BackSpace": "backspace",
    "Return": "enter",
    "Escape": "esc",
    "Print": "print",
    "Delete": "delete",
    "Insert": "insert",
    "Home": "home",
    "End": "end",
    "Tab": "tab",
    "space": "space",
    "Up": "up",
    "Down": "down",
    "Left": "left",
    "Right": "right",
    "Caps_Lock": "capslock",
    "Menu": "menu",
    "Pause": "pause",
    "Scroll_Lock": "scrolllock",
    "Num_Lock": "numlock",
}

MODIFIER_KEYS = {
    "Control_L", "Control_R", "Shift_L", "Shift_R", "Alt_L", "Alt_R",
    "Super_L", "Super_R", "Meta_L", "Meta_R", "Hyper_L", "Hyper_R",
    "ISO_Level3_Shift", "Caps_Lock", "Num_Lock",
}


def gdk_name_to_combo_name(name):
    if name in GDK_NAME_MAP:
        return GDK_NAME_MAP[name]
    if len(name) == 1:
        return name.lower()
    if name.startswith("F") and name[1:].isdigit():
        return name.lower()
    return name.lower()


_session_bus = None


def session_bus():
    """PyGObject has no Gio.DBus namespace (that is a GJS-only convenience)."""
    global _session_bus
    if _session_bus is None:
        _session_bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    return _session_bus


def dbus_call(method, args=None, signature=None, reply=None, timeout=2000):
    try:
        ret = session_bus().call_sync(
            BUS_NAME, OBJ_PATH, IFACE, method, args,
            GLib.VariantType.new(reply) if reply else None,
            Gio.DBusCallFlags.NONE, timeout, None)
        if reply:
            return ret.unpack()[0]
        return True
    except Exception as exc:
        print("dbus %s failed: %s" % (method, exc), file=sys.stderr, flush=True)
        return None


class App(Gtk.Application):
    def __init__(self):
        super().__init__(application_id="org.oplus.PenConfig",
                         flags=Gio.ApplicationFlags.DEFAULT_FLAGS)
        self.win = None
        self.config = {}
        self.buttons = {}
        self.recording = None
        self.status_label = None

    def do_activate(self):
        if self.win:
            self.win.present()
            return
        self.load_config()
        self.build_ui()
        self.win.present()
        GLib.timeout_add_seconds(1, self.refresh_status)

    def load_config(self):
        raw = dbus_call("GetConfig", reply="(s)")
        if raw:
            try:
                self.config = json.loads(raw)
                return
            except Exception:
                pass
        try:
            with open(CONFIG_PATH) as f:
                self.config = json.load(f)
        except Exception:
            self.config = {"bindings": {"single": "", "double": "", "long": ""}}

    def build_ui(self):
        self.win = Gtk.ApplicationWindow(application=self, title="OPPO 手写笔")
        self.win.set_default_size(560, 470)
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=12)
        box.set_margin_top(18)
        box.set_margin_bottom(18)
        box.set_margin_start(18)
        box.set_margin_end(18)
        self.win.set_child(box)

        title = Gtk.Label(label="侧键映射")
        title.add_css_class("title-1")
        title.set_xalign(0)
        box.append(title)

        self.status_label = Gtk.Label(label="正在读取状态…")
        self.status_label.set_xalign(0)
        self.status_label.add_css_class("dim-label")
        box.append(self.status_label)

        grid = Gtk.Grid(row_spacing=10, column_spacing=10)
        grid.set_column_homogeneous(False)
        box.append(grid)

        for row, (action, label) in enumerate(ACTIONS):
            name = Gtk.Label(label=label)
            name.set_xalign(0)
            name.set_size_request(72, -1)
            grid.attach(name, 0, row, 1, 1)

            btn = Gtk.Button(label=self.combo_text(action))
            btn.set_hexpand(True)
            btn.connect("clicked", lambda _b, a=action: self.start_record(a))
            grid.attach(btn, 1, row, 1, 1)
            self.buttons[action] = btn

            clear = Gtk.Button(label="清除")
            clear.connect("clicked", lambda _b, a=action: self.clear_binding(a))
            grid.attach(clear, 2, row, 1, 1)

            test = Gtk.Button(label="测试")
            test.connect("clicked", lambda _b, a=action: self.test_binding(a))
            grid.attach(test, 3, row, 1, 1)

        hint = Gtk.Label(label="单击“按键”后按下要绑定的组合键；Esc 取消。\n"
                               "未绑定双击时，单击在松手瞬间触发。")
        hint.set_xalign(0)
        hint.add_css_class("dim-label")
        hint.set_wrap(True)
        box.append(hint)

        timing = Gtk.Grid(row_spacing=8, column_spacing=10)
        box.append(timing)

        dbl_name = Gtk.Label(label="双击判定")
        dbl_name.set_xalign(0)
        dbl_name.set_size_request(72, -1)
        timing.attach(dbl_name, 0, 0, 1, 1)
        dbl_spin = Gtk.SpinButton.new_with_range(100, 600, 25)
        dbl_spin.set_value(float(self.config.get("double_click_ms", 250)))
        dbl_spin.set_hexpand(False)
        dbl_spin.connect("value-changed",
                         lambda b: self.set_number("double_click_ms", int(b.get_value())))
        timing.attach(dbl_spin, 1, 0, 1, 1)
        dbl_unit = Gtk.Label(label="ms，单击要等这么久才确认不是双击")
        dbl_unit.set_xalign(0)
        dbl_unit.add_css_class("dim-label")
        timing.attach(dbl_unit, 2, 0, 1, 1)

        long_name = Gtk.Label(label="长按判定")
        long_name.set_xalign(0)
        long_name.set_size_request(72, -1)
        timing.attach(long_name, 0, 1, 1, 1)
        long_spin = Gtk.SpinButton.new_with_range(300, 2000, 50)
        long_spin.set_value(float(self.config.get("long_press_ms", 700)))
        long_spin.connect("value-changed",
                          lambda b: self.set_number("long_press_ms", int(b.get_value())))
        timing.attach(long_spin, 1, 1, 1, 1)
        long_unit = Gtk.Label(label="ms，按住超过它就算长按")
        long_unit.set_xalign(0)
        long_unit.add_css_class("dim-label")
        timing.attach(long_unit, 2, 1, 1, 1)

        line = Gtk.Separator()
        box.append(line)

        actions = Gtk.Box(spacing=8)
        box.append(actions)

        reconnect = Gtk.Button(label="重新连接")
        reconnect.connect("clicked", lambda _b: self.reconnect())
        actions.append(reconnect)

        spacer = Gtk.Box()
        spacer.set_hexpand(True)
        actions.append(spacer)

        save = Gtk.Button(label="保存")
        save.add_css_class("suggested-action")
        save.connect("clicked", lambda _b: self.save())
        actions.append(save)

        controller = Gtk.EventControllerKey()
        controller.connect("key-pressed", self.on_key)
        self.win.add_controller(controller)

        self.recording_label = hint

    def combo_text(self, action):
        value = (self.config.get("bindings") or {}).get(action, "")
        return value if value else "未绑定"

    def start_record(self, action):
        self.recording = action
        self.buttons[action].set_label("请按下组合键…")
        self.recording_label.set_text("正在录制「%s」：按下组合键，Esc 取消。" %
                                      dict(ACTIONS)[action])

    def stop_record(self):
        action = self.recording
        self.recording = None
        if action:
            self.buttons[action].set_label(self.combo_text(action))
        self.recording_label.set_text("单击“按键”后按下要绑定的组合键；Esc 取消。\n"
                                      "未绑定双击时，单击在松手瞬间触发。")

    def on_key(self, controller, keyval, keycode, state):
        if not self.recording:
            return False
        # GTK4 dropped the Gdk.Keyval namespace; the function lives on Gdk
        to_name = getattr(Gdk, "keyval_name", None)
        name = to_name(keyval) if to_name else None
        if not name:
            return False
        if name in MODIFIER_KEYS:
            return True
        if name == "Escape":
            self.stop_record()
            return True
        mods = []
        if state & Gdk.ModifierType.CONTROL_MASK:
            mods.append("ctrl")
        if state & Gdk.ModifierType.SHIFT_MASK:
            mods.append("shift")
        if state & Gdk.ModifierType.ALT_MASK:
            mods.append("alt")
        if state & Gdk.ModifierType.SUPER_MASK:
            mods.append("super")
        key = gdk_name_to_combo_name(name)
        combo = "+".join(mods + [key])
        self.config.setdefault("bindings", {})[self.recording] = combo
        self.stop_record()
        return True

    def set_number(self, key, value):
        self.config[key] = value

    def clear_binding(self, action):
        self.config.setdefault("bindings", {})[action] = ""
        self.buttons[action].set_label("未绑定")

    def test_binding(self, action):
        combo = (self.config.get("bindings") or {}).get(action, "")
        if not combo:
            self.recording_label.set_text("「%s」还没有绑定组合键。" % dict(ACTIONS)[action])
            return
        ok = dbus_call("EmitCombo", GLib.Variant("(s)", (combo,)))
        if ok:
            self.recording_label.set_text("已发送「%s」：%s" % (dict(ACTIONS)[action], combo))
        else:
            self.recording_label.set_text("发送失败：后台服务未运行，或组合键无效。")

    def reconnect(self):
        dbus_call("Reconnect")

    def save(self):
        payload = json.dumps(self.config, ensure_ascii=False)
        ok = dbus_call("SetConfig", GLib.Variant("(s)", (payload,)))
        if ok is None:
            os.makedirs(os.path.dirname(CONFIG_PATH), exist_ok=True)
            with open(CONFIG_PATH, "w") as f:
                f.write(payload)
            self.recording_label.set_text("后台服务未运行，配置已写入文件。")
        else:
            self.recording_label.set_text("已保存。" if ok else "保存失败：组合键无效。")

    def refresh_status(self):
        raw = dbus_call("GetStatus", reply="(s)")
        if not raw:
            self.status_label.set_text("后台服务未运行")
            return True
        try:
            st = json.loads(raw)
        except Exception:
            return True
        if st.get("connected"):
            text = "已连接 · 电量 %d%%" % st.get("battery", -1)
        else:
            text = "未连接"
        if st.get("present"):
            text += " · 在充电座上"
        self.status_label.set_text(text)
        return True


def main():
    app = App()
    app.run(sys.argv)


if __name__ == "__main__":
    main()