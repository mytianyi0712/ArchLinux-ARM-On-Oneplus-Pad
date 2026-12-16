#!/usr/bin/env python3
"""opdface-fprint —— 把前摄人脸认证伪装成 fprintd。

任何使用 fprintd（net.reactivated.Fprint）的现有程序——pam_fprintd、
KDE 系统设置、桌面壳的生物识别按钮——都能直接调用本服务，而不需要知道
底层是前摄。方法/属性/信号按 fprintd 1.94 的 D-Bus 接口实现，未实现的
登记流程（EnrollStart）返回 NotSupported，登记改用 `opdface enroll`。
"""

import json
import os
import socket
import sys
import threading

import gi

gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib

BUS_NAME = "net.reactivated.Fprint"
MANAGER_PATH = "/net/reactivated/Fprint"
DEVICE_PATH = "/net/reactivated/Fprint/Device/0"
CTL_SOCKET = os.environ.get("OPDFACE_SOCKET", "/run/opdface/ctl.sock")

MANAGER_XML = """
<node>
  <interface name="net.reactivated.Fprint.Manager">
    <method name="GetDevices">
      <arg name="devices" type="as" direction="out"/>
    </method>
    <method name="GetDefaultDevice">
      <arg name="device" type="o" direction="out"/>
    </method>
  </interface>
</node>
"""

DEVICE_XML = """
<node>
  <interface name="net.reactivated.Fprint.Device">
    <method name="Claim">
      <arg name="username" type="s" direction="in"/>
    </method>
    <method name="Release"/>
    <method name="VerifyStart">
      <arg name="finger_name" type="s" direction="in"/>
    </method>
    <method name="VerifyStop"/>
    <method name="EnrollStart">
      <arg name="finger_name" type="s" direction="in"/>
    </method>
    <method name="EnrollStop"/>
    <method name="ListEnrolledFingers">
      <arg name="username" type="s" direction="in"/>
      <arg name="fingers" type="as" direction="out"/>
    </method>
    <method name="DeleteEnrolledFingers">
      <arg name="username" type="s" direction="in"/>
    </method>
    <method name="DeleteEnrolledFingers2"/>
    <method name="DeleteEnrolledFinger">
      <arg name="username" type="s" direction="in"/>
      <arg name="finger_name" type="s" direction="in"/>
    </method>
    <signal name="VerifyStatus">
      <arg name="result" type="s"/>
      <arg name="done" type="b"/>
    </signal>
    <signal name="VerifyFingerSelected">
      <arg name="finger_name" type="s"/>
    </signal>
    <signal name="VerifyFingerMatched">
      <arg name="finger_name" type="s"/>
    </signal>
    <signal name="EnrollStatus">
      <arg name="result" type="s"/>
      <arg name="done" type="b"/>
    </signal>
    <property name="name" type="s" access="read"/>
    <property name="num-enroll-stages" type="u" access="read"/>
    <property name="scan-type" type="s" access="read"/>
    <property name="finger-present" type="b" access="read"/>
    <property name="finger-needed" type="b" access="read"/>
  </interface>
</node>
"""


def state_of(user):
    path = os.path.join("/var/lib/opdface", user + ".json")
    if os.path.exists(path):
        return True
    return False


def engine_call(req, timeout=8.0):
    """与 opdface 守护进程对话；失败返回带 reason 的字典。"""
    try:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(timeout + 6)
        sock.connect(CTL_SOCKET)
        sock.sendall((json.dumps(req) + "\n").encode())
        data = b""
        while b"\n" not in data:
            chunk = sock.recv(4096)
            if not chunk:
                break
            data += chunk
        sock.close()
        return json.loads(data.decode() or "{}")
    except Exception as exc:
        return {"ok": False, "reason": "engine-error", "detail": repr(exc)}


def engine_verify(user, timeout=8.0):
    return engine_call({
        "cmd": "verify",
        "user": user,
        "timeout": timeout,
        "liveness": True,
    }, timeout)


class Device:
    def __init__(self, conn):
        self.conn = conn
        self.claimed = None       # 已 Claim 的用户名
        self.claimed_sender = None  # 独占 Claim 的 D-Bus 唯一连接名
        self.claimed_uid = None
        self.claim_serial = 0
        self.verifying = False
        self.enrolling = False
        self.finger_needed = False
        self.stop_event = threading.Event()

    def drop_claim(self, reason=None):
        """撤销当前 Claim，并让正在运行的异步认证结果失效。"""
        had = self.claimed is not None or self.claimed_sender is not None
        self.stop_event.set()
        self.claim_serial += 1
        self.claimed = None
        self.claimed_sender = None
        self.claimed_uid = None
        if had and reason:
            sys.stderr.write("opdface-fprint: dropped claim: %s\n" % reason)
            sys.stderr.flush()

    def require_claim(self, sender, invocation):
        if not self.claimed:
            invocation.return_dbus_error(
                "net.reactivated.Fprint.Error.NoEnrolledPrints", "先 Claim"
            )
            return False
        if sender != self.claimed_sender:
            invocation.return_dbus_error(
                "net.reactivated.Fprint.Error.PermissionDenied",
                "Claim 已属于其他 D-Bus 连接",
            )
            return False
        return True

    # ---- properties -----------------------------------------------------
    def get_property(self, iface, prop):
        if prop == "name":
            return GLib.Variant("s", "OPD2407 front camera")
        if prop == "num-enroll-stages":
            return GLib.Variant("u", 1)
        if prop == "scan-type":
            return GLib.Variant("s", "press")
        if prop == "finger-present":
            return GLib.Variant("b", False)
        if prop == "finger-needed":
            return GLib.Variant("b", self.finger_needed)
        return None

    def set_finger_needed(self, value):
        if self.finger_needed == value:
            return
        self.finger_needed = value
        try:
            self.conn.emit_signal(
                None, DEVICE_PATH,
                "org.freedesktop.DBus.Properties", "PropertiesChanged",
                GLib.Variant("(sa{sv}as)", (
                    "net.reactivated.Fprint.Device",
                    {"finger-needed": GLib.Variant("b", value)},
                    [],
                )),
            )
        except Exception as exc:
            sys.stderr.write("opdface-fprint: props changed failed: %r\n" % exc)

    # ---- helpers --------------------------------------------------------
    def emit(self, signal, *args):
        try:
            self.conn.emit_signal(
                None, DEVICE_PATH, "net.reactivated.Fprint.Device", signal,
                GLib.Variant("(s)", (args[0],)) if len(args) == 1
                else GLib.Variant("(sb)", args),
            )
        except Exception as exc:
            sys.stderr.write("opdface-fprint: emit %s failed: %r\n" %
                             (signal, exc))

    def emit_status(self, result, done=True):
        self.emit("VerifyStatus", result, done)

    def emit_enroll_status(self, result, done):
        self.emit("EnrollStatus", result, done)

    def run_enroll(self, user, serial):
        self.set_finger_needed(True)
        result = engine_call(
            {"cmd": "enroll", "user": user, "timeout": 5.0}, timeout=5.0
        )
        self.set_finger_needed(False)
        if (self.stop_event.is_set() or serial != self.claim_serial
                or self.claimed != user):
            self.enrolling = False
            return
        if result.get("ok"):
            self.emit_enroll_status("enroll-stage-passed", False)
            self.emit_enroll_status("enroll-completed", True)
        else:
            self.emit_enroll_status("enroll-failed", True)
        self.enrolling = False

    def run_verify(self, user, serial):
        self.emit("VerifyFingerSelected", "any")
        result = engine_verify(user)
        if (self.stop_event.is_set() or serial != self.claim_serial
                or self.claimed != user):
            self.verifying = False
            return
        if result.get("ok"):
            self.emit("VerifyFingerMatched", "any")
            self.emit_status("verify-match", True)
        else:
            reason = result.get("reason")
            if reason == "no-face":
                self.emit_status("verify-retry-scan", True)
            elif reason == "no-blink":
                self.emit_status("verify-retry-scan", True)
            elif reason == "not-enrolled":
                self.emit_status("verify-no-match", True)
            elif reason == "no-match":
                self.emit_status("verify-no-match", True)
            else:
                self.emit_status("verify-unknown-error", True)
        self.verifying = False

    # ---- method dispatch ------------------------------------------------
    def call(self, conn, sender, path, iface, method, params, invocation):
        if method not in ("GetDevices", "GetDefaultDevice"):
            try:
                extra = " args=%r" % (params.unpack(),)
            except Exception:
                extra = ""
            sys.stderr.write(
                "opdface-fprint: %s from uid %s (claimed=%s)%s\n"
                % (method, self._caller_uid(conn, sender), self.claimed, extra)
            )
            sys.stderr.flush()
        try:
            if method == "Claim":
                (user,) = params.unpack()
                uid = self._caller_uid(conn, sender)
                # KDE 的 kcm_users 传的是空串（它的用户对象 RealName 为空），
                # fprintd 客户端也常把“当前用户”留空；这里按调用者补全。
                user = user or self._name_of_uid(uid)
                if uid not in (0,) and uid != self._uid_of(user):
                    invocation.return_dbus_error(
                        "net.reactivated.Fprint.Error.PermissionDenied",
                        "只能 Claim 自己",
                    )
                    return
                if self.claimed or self.verifying or self.enrolling:
                    invocation.return_dbus_error(
                        "net.reactivated.Fprint.Error.AlreadyInUse",
                        "设备已被占用",
                    )
                    return
                self.claim_serial += 1
                self.claimed = user
                self.claimed_sender = sender
                self.claimed_uid = uid
                self.stop_event.clear()
                invocation.return_value(None)
            elif method == "Release":
                if not self.require_claim(sender, invocation):
                    return
                self.drop_claim()
                invocation.return_value(None)
            elif method == "VerifyStart":
                if not self.require_claim(sender, invocation):
                    return
                if self.verifying or self.enrolling:
                    invocation.return_dbus_error(
                        "net.reactivated.Fprint.Error.AlreadyInUse",
                        "设备正忙",
                    )
                    return
                user = self.claimed
                serial = self.claim_serial
                self.verifying = True
                self.stop_event.clear()
                threading.Thread(
                    target=self.run_verify, args=(user, serial), daemon=True
                ).start()
                invocation.return_value(None)
            elif method == "VerifyStop":
                if not self.require_claim(sender, invocation):
                    return
                self.stop_event.set()
                self.claim_serial += 1
                invocation.return_value(None)
            elif method == "EnrollStart":
                if not self.require_claim(sender, invocation):
                    return
                if self.enrolling or self.verifying:
                    invocation.return_dbus_error(
                        "net.reactivated.Fprint.Error.AlreadyInUse",
                        "设备正忙",
                    )
                    return
                user = self.claimed
                serial = self.claim_serial
                self.enrolling = True
                self.stop_event.clear()
                threading.Thread(
                    target=self.run_enroll, args=(user, serial), daemon=True
                ).start()
                invocation.return_value(None)
            elif method == "EnrollStop":
                if not self.require_claim(sender, invocation):
                    return
                self.stop_event.set()
                self.claim_serial += 1
                invocation.return_value(None)
            elif method == "ListEnrolledFingers":
                (user,) = params.unpack()
                uid = self._caller_uid(conn, sender)
                user = user or self._name_of_uid(uid)
                if uid != 0 and uid != self._uid_of(user):
                    invocation.return_dbus_error(
                        "net.reactivated.Fprint.Error.PermissionDenied",
                        "只能查询自己的人脸登记",
                    )
                    return
                invocation.return_value(
                    GLib.Variant("(as)", (["any"] if state_of(user) else [],))
                )
            elif method in ("DeleteEnrolledFingers", "DeleteEnrolledFingers2",
                            "DeleteEnrolledFinger"):
                # 本引擎只有一个前摄模板，删除即移除登记
                if not self.require_claim(sender, invocation):
                    return
                user = self.claimed
                for suffix in (".json", ".secret"):
                    path = os.path.join("/var/lib/opdface", user + suffix)
                    try:
                        os.unlink(path)
                    except FileNotFoundError:
                        pass
                invocation.return_value(None)
            else:
                invocation.return_dbus_error(
                    "org.freedesktop.DBus.Error.UnknownMethod", method
                )
        except Exception as exc:
            sys.stderr.write("opdface-fprint: %s failed: %r\n" % (method, exc))
            try:
                invocation.return_dbus_error(
                    "org.freedesktop.DBus.Error.Failed", repr(exc)
                )
            except Exception:
                pass

    @staticmethod
    def _caller_uid(conn, sender):
        try:
            res = conn.call_sync(
                "org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus", "GetConnectionUnixUser",
                GLib.Variant("(s)", (sender,)), None,
                Gio.DBusCallFlags.NONE, -1, None,
            )
            return int(res.unpack()[0])
        except Exception:
            return -1

    @staticmethod
    def _uid_of(user):
        try:
            import pwd

            return pwd.getpwnam(user).pw_uid
        except Exception:
            return -1

    @staticmethod
    def _name_of_uid(uid):
        try:
            import pwd

            return pwd.getpwuid(uid).pw_name
        except Exception:
            return ""


def main():
    node_mgr = Gio.DBusNodeInfo.new_for_xml(MANAGER_XML)
    node_dev = Gio.DBusNodeInfo.new_for_xml(DEVICE_XML)
    conn = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
    device = Device(conn)

    def on_name_owner_changed(conn, sender_name, path, iface, signal_name, params):
        try:
            name, _old, new = params.unpack()
        except Exception:
            return
        if not new and device.claimed_sender and name == device.claimed_sender:
            device.drop_claim("client disconnected")

    conn.signal_subscribe(
        "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
        "/org/freedesktop/DBus", None, Gio.DBusSignalFlags.NONE,
        on_name_owner_changed,
    )

    def on_call(conn, sender, path, iface, method, params, invocation):
        device.call(conn, sender, path, iface, method, params, invocation)

    def on_manager_call(conn, sender, path, iface, method, params, invocation):
        if method == "GetDevices":
            invocation.return_value(GLib.Variant("(as)", ([DEVICE_PATH],)))
        elif method == "GetDefaultDevice":
            invocation.return_value(GLib.Variant("(o)", (DEVICE_PATH,)))
        else:
            invocation.return_dbus_error(
                "org.freedesktop.DBus.Error.UnknownMethod", method
            )

    def on_get(conn, sender, path, iface, prop):
        v = device.get_property(iface, prop)
        if v is None:
            raise GLib.Error("unknown property")
        return v

    # fprintd 把 Manager 放在 /net/reactivated/Fprint/Manager；KDE 的
    # kcm_users 只认这个路径（挂在根上时报 "Object does not exist at path"）。
    conn.register_object(
        MANAGER_PATH + "/Manager", node_mgr.interfaces[0], on_manager_call, None, None
    )
    # 根路径保留，旧脚本和文档里用的都是它。
    conn.register_object(
        MANAGER_PATH, node_mgr.interfaces[0], on_manager_call, None, None
    )
    conn.register_object(
        DEVICE_PATH, node_dev.interfaces[0], on_call, on_get, None
    )

    def on_bus_acquired(conn, name):
        sys.stderr.write("opdface-fprint: acquired %s\n" % name)

    Gio.bus_own_name_on_connection(
        conn, BUS_NAME, Gio.BusNameOwnerFlags.NONE, on_bus_acquired, None
    )
    loop = GLib.MainLoop()
    try:
        loop.run()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
