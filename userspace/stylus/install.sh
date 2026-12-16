#!/bin/sh
# Install the OPPO/OnePlus Pencil support (daemon + tray extension + config UI).
# Run as root on the tablet.
set -e

# Desktop account: OPD_DESKTOP_USER > /etc/opd/desktop-user > mytianyi.
USER_NAME="${OPD_DESKTOP_USER:-}"
if [ -z "$USER_NAME" ] && [ -r /etc/opd/desktop-user ]; then
    USER_NAME=$(head -n1 /etc/opd/desktop-user | tr -d '[:space:]')
fi
[ -n "$USER_NAME" ] || USER_NAME=mytianyi
USER_UID=$(id -u "$USER_NAME")
HOME_DIR=$(getent passwd "$USER_NAME" | cut -d: -f6)
APP_DIR=$(cd "$(dirname "$0")" && pwd)
RUNTIME_DIR=/run/user/$USER_UID
SESSION_BUS=unix:path=$RUNTIME_DIR/bus

run_user() {
    runuser -u "$USER_NAME" -- env \
        XDG_RUNTIME_DIR="$RUNTIME_DIR" \
        DBUS_SESSION_BUS_ADDRESS="$SESSION_BUS" \
        "$@"
}

echo "== python dependencies"
for mod in evdev dbus gi; do
    if ! python3 -c "import $mod" >/dev/null 2>&1; then
        case "$mod" in
            evdev) pkg=python-evdev ;;
            dbus) pkg=python-dbus ;;
            gi) pkg=python-gobject ;;
        esac
        echo "error: python module '$mod' is missing (package: $pkg)" >&2
        echo "  install it first: pacman -S python-evdev python-dbus python-gobject" >&2
        exit 1
    fi
done

echo "== uinput"
# uinput is a keystroke-injection device: only the pen daemon's account may
# write it.  Use a dedicated group instead of the generic "input" group so a
# random seated user cannot synthesise global key events.
if ! getent group uinput >/dev/null 2>&1; then
    groupadd --system uinput || true
fi
usermod -aG uinput "$USER_NAME" 2>/dev/null || true
if ! lsmod | grep -q '^uinput'; then
    # uinput is CONFIG_INPUT_UINPUT=m in the shipped kernel config, so it is
    # always modprobe-able.  The old code installed a bundled modules/uinput.ko,
    # but *.ko is git-ignored: a clean checkout or a release tarball has no such
    # file, and under `set -e` that `install` aborted the whole installation
    # before any udev rule or user service was written (audit §2.6).  Do not
    # ship a .ko from the userspace tree.
    if ! modprobe uinput; then
        echo "error: cannot load the uinput module" >&2
        echo "  the running kernel needs CONFIG_INPUT_UINPUT=m" >&2
        echo "  check: zcat /proc/config.gz | grep UINPUT   (or /boot/config-\$(uname -r))" >&2
        echo "  then:  depmod -a \$(uname -r) && modprobe uinput" >&2
        echo "  module: /lib/modules/\$(uname -r)/kernel/drivers/input/misc/uinput.ko*" >&2
        exit 1
    fi
fi
if [ ! -c /dev/uinput ]; then
    echo "error: /dev/uinput is missing after modprobe uinput" >&2
    echo "  install the kernel modules that match this kernel (depmod -a \$(uname -r))" >&2
    exit 1
fi
printf 'uinput\n' > /etc/modules-load.d/uinput.conf
printf 'KERNEL=="uinput", SUBSYSTEM=="misc", GROUP="uinput", MODE="0660", RUN+="/bin/sh -c '\''/usr/bin/setfacl -b /dev/uinput; /usr/bin/chgrp uinput /dev/uinput; /usr/bin/chmod 660 /dev/uinput'\''"\n' \
    > /etc/udev/rules.d/99-uinput-perms.rules
udevadm control --reload-rules || true
udevadm trigger --subsystem-match=misc --sysname-match=uinput || true
sleep 1
chgrp uinput /dev/uinput 2>/dev/null || true
chmod 660 /dev/uinput 2>/dev/null || true
setfacl -b /dev/uinput 2>/dev/null || true

echo "== binaries"
install -d -o "$USER_NAME" -g "$USER_NAME" "$HOME_DIR/.local/bin"
install -o "$USER_NAME" -g "$USER_NAME" -m 755 "$APP_DIR/oplus-pen-daemon.py" \
    "$HOME_DIR/.local/bin/oplus-pen-daemon.py"
install -o "$USER_NAME" -g "$USER_NAME" -m 755 "$APP_DIR/oplus-pen-config.py" \
    "$HOME_DIR/.local/bin/oplus-pen-config"
install -d -o "$USER_NAME" -g "$USER_NAME" "$HOME_DIR/.local/share/applications"
# The shipped unit/desktop templates carry the default /home/mytianyi path;
# rewrite it to this account's real home so another username works too.
sed "s|/home/mytianyi|$HOME_DIR|g" "$APP_DIR/oplus-pen-config.desktop" \
    > "$HOME_DIR/.local/share/applications/oplus-pen-config.desktop"
chown "$USER_NAME:$USER_NAME" "$HOME_DIR/.local/share/applications/oplus-pen-config.desktop"
chmod 644 "$HOME_DIR/.local/share/applications/oplus-pen-config.desktop"

echo "== config"
install -d -o "$USER_NAME" -g "$USER_NAME" "$HOME_DIR/.config/oplus-pen"
if [ ! -f "$HOME_DIR/.config/oplus-pen/config.json" ]; then
    install -o "$USER_NAME" -g "$USER_NAME" -m 644 "$APP_DIR/default-config.json" \
        "$HOME_DIR/.config/oplus-pen/config.json"
fi

echo "== systemd user service"
install -d -o "$USER_NAME" -g "$USER_NAME" "$HOME_DIR/.config/systemd/user"
sed "s|/home/mytianyi|$HOME_DIR|g" "$APP_DIR/systemd/oplus-pen.service" \
    > "$HOME_DIR/.config/systemd/user/oplus-pen.service"
chown "$USER_NAME:$USER_NAME" "$HOME_DIR/.config/systemd/user/oplus-pen.service"
chmod 644 "$HOME_DIR/.config/systemd/user/oplus-pen.service"
run_user systemctl --user daemon-reload
run_user systemctl --user enable oplus-pen.service
run_user systemctl --user restart oplus-pen.service

echo "== gnome shell extension"
# NOTE: Arch's gnome-shell 51.1 ships a broken /usr/share/dbus-1/services/
# org.gnome.Shell.Extensions.service (it imports /usr/share/gnome-shell/main.js,
# which the package does not contain).  So `gnome-extensions` cannot talk to the
# shell at all; write the gsettings keys the shell reads at startup instead.
EXT_UUID=oplus-pen@mytianyi
EXT_DIR="$HOME_DIR/.local/share/gnome-shell/extensions/$EXT_UUID"
install -d -o "$USER_NAME" -g "$USER_NAME" "$EXT_DIR"
install -o "$USER_NAME" -g "$USER_NAME" -m 644 "$APP_DIR/extension/metadata.json" "$EXT_DIR/"
install -o "$USER_NAME" -g "$USER_NAME" -m 644 "$APP_DIR/extension/extension.js" "$EXT_DIR/"
run_user gsettings set org.gnome.shell disable-user-extensions false
run_user gsettings set org.gnome.shell disable-extension-version-validation true
CURRENT=$(run_user gsettings get org.gnome.shell enabled-extensions 2>/dev/null || echo "@as []")
case "$CURRENT" in
    *"$EXT_UUID"*) ;;
    '@as []'|'[]') run_user gsettings set org.gnome.shell enabled-extensions "['$EXT_UUID']" ;;
    *) run_user gsettings set org.gnome.shell enabled-extensions \
           "$(printf '%s' "$CURRENT" | sed "s/\]$/, '$EXT_UUID']/")" ;;
esac
echo "extension installed; it is loaded by the shell the next time the user logs in"

echo "== done"
run_user systemctl --user --no-pager status oplus-pen.service | head -12 || true