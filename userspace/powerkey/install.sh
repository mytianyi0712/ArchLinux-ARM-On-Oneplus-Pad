#!/bin/sh
# Install the OPD2407 power-key -> backlight on/off daemon.
# Run as root on the tablet.
set -e

APP_DIR=$(cd "$(dirname "$0")" && pwd)
DESKTOP_USER="${OPD_DESKTOP_USER:-}"
if [ -z "$DESKTOP_USER" ] && [ -r /etc/opd/desktop-user ]; then
    DESKTOP_USER=$(head -n1 /etc/opd/desktop-user | tr -d '[:space:]')
fi
[ -n "$DESKTOP_USER" ] || DESKTOP_USER=mytianyi

echo "== modprobe: report the power key as KEY_WAKEUP"
install -D -m 644 "$APP_DIR/modprobe-mtk-spmi-keys.conf" \
    /etc/modprobe.d/opd-powerkey.conf
# The option is applied the next time mtk_spmi_keys is loaded (next boot);
# the daemon works with KEY_POWER too, so no module reload is needed here.

echo "== stop the old per-user service (it used DPMS)"
if id "$DESKTOP_USER" >/dev/null 2>&1; then
    UID_N=$(id -u "$DESKTOP_USER")
    HOME_DIR=$(getent passwd "$DESKTOP_USER" | cut -d: -f6)
    if [ -d "/run/user/$UID_N" ]; then
        runuser -u "$DESKTOP_USER" -- env \
            XDG_RUNTIME_DIR="/run/user/$UID_N" \
            DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$UID_N/bus" \
            systemctl --user disable --now opd-powerkey.service \
            >/dev/null 2>&1 || true
    fi
    rm -f "$HOME_DIR/.config/systemd/user/opd-powerkey.service"
fi

echo "== binaries"
install -D -m 755 "$APP_DIR/opd-powerkey.py" /usr/local/bin/opd-powerkey
install -D -m 644 "$APP_DIR/README.md" \
    /usr/local/share/opd-powerkey/README.md
install -D -m 755 "$APP_DIR/test-fake-key.py" \
    /usr/local/share/opd-powerkey/test-fake-key.py
install -D -m 755 "$APP_DIR/test-hold-inhibit.py" \
    /usr/local/share/opd-powerkey/test-hold-inhibit.py

echo "== legacy ScreenSaver monitor (opd-idle-watch)"
if ! python3 -c 'import dbus, gi' >/dev/null 2>&1; then
    echo "WARNING: python-dbus/python-gobject missing;" \
        "legacy ScreenSaver inhibitors will not be monitored"
fi
install -D -m 755 "$APP_DIR/opd-idle-watch.py" /usr/local/bin/opd-idle-watch
if id "$DESKTOP_USER" >/dev/null 2>&1; then
    UID_N=$(id -u "$DESKTOP_USER")
    HOME_DIR=$(getent passwd "$DESKTOP_USER" | cut -d: -f6)
    install -D -m 644 "$APP_DIR/systemd/opd-idle-watch.service" \
        "$HOME_DIR/.config/systemd/user/opd-idle-watch.service"
    if [ -S "/run/user/$UID_N/bus" ]; then
        runuser -u "$DESKTOP_USER" -- env \
            XDG_RUNTIME_DIR="/run/user/$UID_N" \
            DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$UID_N/bus" \
            systemctl --user daemon-reload || true
        runuser -u "$DESKTOP_USER" -- env \
            XDG_RUNTIME_DIR="/run/user/$UID_N" \
            DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$UID_N/bus" \
            systemctl --user enable --now opd-idle-watch.service \
            >/dev/null 2>&1 || true
    fi
fi

echo "== system service"
install -D -m 644 "$APP_DIR/systemd/opd-powerkey.service" \
    /etc/systemd/system/opd-powerkey.service
if [ "${OPD_POWERKEY_DEBUG:-0}" = "1" ]; then
    install -d /etc/systemd/system/opd-powerkey.service.d
    printf '[Service]\nEnvironment=OPD_POWERKEY_DEBUG=1\n' \
        > /etc/systemd/system/opd-powerkey.service.d/debug.conf
fi
systemctl daemon-reload
systemctl enable opd-powerkey.service
systemctl restart opd-powerkey.service

echo "== KDE: no idle DPMS off / auto suspend (DPMS off kills the TDDI touch core)"
# Idle screen-off is handled by the daemon itself (bl_power only, 90 s of input
# silence).  Keep PowerDevil's own DPMS idle timeout disabled so the two paths
# never race and KDE cannot re-open the TDDI-fatal DPMS path after an update.
if id "$DESKTOP_USER" >/dev/null 2>&1; then
    HOME_DIR=$(getent passwd "$DESKTOP_USER" | cut -d: -f6)
    UID_N=$(id -u "$DESKTOP_USER")
    for profile in AC Battery LowBattery; do
        runuser -u "$DESKTOP_USER" -- env HOME="$HOME_DIR" kwriteconfig6 \
            --file powerdevilrc --group "$profile" --group Display \
            --key TurnOffDisplayWhenIdle false || true
        runuser -u "$DESKTOP_USER" -- env HOME="$HOME_DIR" kwriteconfig6 \
            --file powerdevilrc --group "$profile" \
            --group SuspendAndShutdown --key AutoSuspendAction 0 || true
        runuser -u "$DESKTOP_USER" -- env HOME="$HOME_DIR" kwriteconfig6 \
            --file powerdevilrc --group "$profile" \
            --group SuspendAndShutdown --key AutoSuspendIdleTimeoutSec 0 || true
    done
    if [ -S "/run/user/$UID_N/bus" ]; then
        runuser -u "$DESKTOP_USER" -- env \
            XDG_RUNTIME_DIR="/run/user/$UID_N" \
            DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$UID_N/bus" \
            systemctl --user restart plasma-powerdevil >/dev/null 2>&1 || true
    fi
fi

echo "== status"
sleep 1
systemctl --no-pager --lines=8 status opd-powerkey.service || true

echo "== done"
