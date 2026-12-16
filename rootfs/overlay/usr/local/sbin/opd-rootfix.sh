#!/bin/sh
# Idempotent OPD2407 rootfs fixes (HANDOFF.md §14.1, §17.1, §18.5, §19.5).
# Run from the initramfs before switch_root; safe to run at any time.
say() { echo "opd-rootfix: $*"; }

# 1. The primary DRM card must be tagged master-of-seat, and the rule has to
#    sort before 73-seat-late.rules (hence 71-).  Tag only card0: marking every
#    card* as a seat-bearing device lets logind pick a device that is not the
#    panel (or a future render-only card), which leaves the seat without a
#    usable session on this single-panel machine.
printf '%s\n' 'SUBSYSTEM=="drm", KERNEL=="card0", TAG+="master-of-seat"' \
  > /etc/udev/rules.d/71-opd-seat.rules
rm -f /etc/udev/rules.d/99-opd-seat.rules

# 2. gdm: sysusers creates the group only; the greeter needs the user.
if ! grep -q '^gdm:' /etc/passwd; then
  grep -q '^gdm:' /etc/group || echo 'gdm:x:120:' >> /etc/group
  useradd --system -u 120 -g 120 -d /var/lib/gdm -s /sbin/nologin -M gdm \
    || echo 'gdm:x:120:120::/var/lib/gdm:/sbin/nologin' >> /etc/passwd
  say "created gdm user"
fi
mkdir -p /var/lib/gdm
chown 120:120 /var/lib/gdm
usermod -aG video gdm 2>/dev/null || true

# 3. Accounts appended by hand (e.g. gdm) have no shadow/gshadow entry, which
#    makes shadow.service fail and leaves the system "degraded".
while IFS=: read -r u _; do
  [ -n "$u" ] || continue
  grep -q "^$u:" /etc/shadow 2>/dev/null || echo "$u:!:::::::" >> /etc/shadow
done < /etc/passwd
while IFS=: read -r gg _; do
  [ -n "$gg" ] || continue
  grep -q "^$gg:" /etc/gshadow 2>/dev/null || echo "$gg:!::" >> /etc/gshadow
done < /etc/group

# 4. llvmpipe for the simpledrm framebuffer.
grep -q '^LIBGL_ALWAYS_SOFTWARE=' /etc/environment 2>/dev/null || {
  cat >> /etc/environment <<'EOE'
LIBGL_ALWAYS_SOFTWARE=1
GALLIUM_DRIVER=llvmpipe
EOE
  say "environment: software rendering"
}
grep -q '^XDG_SESSION_TYPE=' /etc/environment 2>/dev/null || {
  cat >> /etc/environment <<'EOE'
XDG_SESSION_TYPE=wayland
XDG_CURRENT_DESKTOP=KDE
GDK_BACKEND=wayland
MOZ_ENABLE_WAYLAND=1
EOE
  say "environment: wayland"
}

# 5. graphical default.  No automatic login: a display manager that logs a
#    user in without a password turns anyone holding the tablet (or a USB
#    dock) into that user, and this image used to do exactly that.
#
#    The desktop is Plasma, so plasmalogin is preferred.  The old code linked
#    display-manager.service straight at gdm.service; when gdm is not installed
#    (the normal case on this image) that link dangles and the boot ends with no
#    display manager at all -- a black screen that looks like a driver failure.
#    Pick the first installed manager, and only rewrite the alias when it
#    actually resolves to something that exists.
mkdir -p /etc/systemd/system/graphical.target.wants
ln -sf /usr/lib/systemd/system/graphical.target /etc/systemd/system/default.target

dm_pick() {
  for c in plasmalogin sddm gdm lightdm greetd ly; do
    for d in /usr/lib/systemd/system /lib/systemd/system /etc/systemd/system; do
      [ -e "$d/$c.service" ] && { echo "$d/$c.service"; return 0; }
    done
  done
  return 1
}
DM_SVC=$(dm_pick)
if [ -n "$DM_SVC" ]; then
  ln -sf "$DM_SVC" /etc/systemd/system/display-manager.service
  say "display-manager -> $DM_SVC"
else
  # Nothing installed: remove a stale/dangling alias instead of keeping one
  # that systemd will fail to start on every boot.
  if [ -L /etc/systemd/system/display-manager.service ] &&
     [ ! -e /etc/systemd/system/display-manager.service ]; then
    rm -f /etc/systemd/system/display-manager.service
    say "display-manager: no manager installed, removed dangling link"
  fi
fi
# gdm may still be present as the compatibility alias; keep automatic login off
# in it as well (harmless when gdm is absent).
if [ -d /etc/gdm ] || [ -n "$(command -v gdm 2>/dev/null)" ]; then
  mkdir -p /etc/gdm
  if ! grep -q '^AutomaticLoginEnable=false' /etc/gdm/custom.conf 2>/dev/null; then
    cat > /etc/gdm/custom.conf <<'EOG'
[daemon]
AutomaticLoginEnable=false
EOG
    say "gdm: automatic login disabled"
  fi
fi

# 6. udev must not stay masked (it was masked in an early image).
rm -f /etc/systemd/system/systemd-udevd.service

# 7. Suspend.  s2idle used to be masked here because mtu3 returned -EBUSY
#    with a gadget bound and the kernel watchdog then rebooted the tablet
#    (§18.5, §19.5).  opd-usb-sleep.service now releases the UDC before
#    sleep.target and binds it back on the way out, and the VCP driver halts
#    and re-releases its core around the same transition, so the real targets
#    may stay enabled.  The hibernate flavours stay masked: this image has no
#    swap and resume-from-disk is not part of the target.
for t in hibernate hybrid-sleep; do
  ln -sf /dev/null /etc/systemd/system/$t.target
done
rm -f /etc/systemd/system/sleep.target /etc/systemd/system/suspend.target
mkdir -p /etc/systemd/logind.conf.d
cat > /etc/systemd/logind.conf.d/99-opd-no-idle.conf <<'EOL'
[Login]
IdleAction=ignore
HandlePowerKey=ignore
HandleSuspendKey=ignore
HandleHibernateKey=ignore
EOL

# 8. GNOME defaults that would otherwise poke the broken suspend path.
mkdir -p /usr/share/glib-2.0/schemas
cat > /usr/share/glib-2.0/schemas/99-opd-session.gschema.override <<'EOG'
[org.gnome.settings-daemon.plugins.power]
sleep-inactive-ac-type='nothing'
sleep-inactive-battery-type='nothing'

[org.gnome.desktop.session]
idle-delay=uint32 0

[org.gnome.desktop.interface]
enable-animations=false
EOG
if command -v glib-compile-schemas >/dev/null 2>&1; then
  glib-compile-schemas /usr/share/glib-2.0/schemas || say "glib-compile-schemas failed"
fi

# 9. Device nodes must not depend on udev alone, and the seat fixup has to run
#    before the display manager.
# NB: these are generated into /etc/systemd/system and read by systemd, which
# expands $NAME in Exec lines.  The shell loop variable and the command
# substitution must therefore be escaped as $$i / $$(...).
cat > /etc/systemd/system/opd-drm-perm.service <<'EOS'
[Unit]
Description=Grant video group access to the DRM framebuffer
After=systemd-udevd.service
Before=display-manager.service
[Service]
Type=oneshot
ExecStart=/bin/sh -c 'i=0; while [ $$i -lt 20 ] && [ ! -e /dev/dri/card0 ]; do sleep 0.5; i=$$((i+1)); done; chgrp video /dev/dri/card0 /dev/fb0 2>/dev/null; chmod 660 /dev/dri/card0 /dev/fb0 2>/dev/null'
[Install]
WantedBy=graphical.target
EOS
cat > /etc/systemd/system/opd-seat-fix.service <<'EOS'
[Unit]
Description=Tag card0 for logind seat0
After=systemd-udevd.service opd-drm-perm.service
Before=display-manager.service
[Service]
Type=oneshot
ExecStart=/bin/sh -c 'i=0; while [ $$i -lt 40 ] && [ ! -e /dev/dri/card0 ]; do sleep 0.5; i=$$((i+1)); done; udevadm trigger --subsystem-match=drm --action=change; sleep 1; [ "$$(loginctl show-seat seat0 -p CanGraphical --value 2>/dev/null)" = yes ] || systemctl restart systemd-logind'
[Install]
WantedBy=graphical.target
EOS
mkdir -p /etc/systemd/system/graphical.target.wants
ln -sf /etc/systemd/system/opd-drm-perm.service /etc/systemd/system/graphical.target.wants/opd-drm-perm.service
ln -sf /etc/systemd/system/opd-seat-fix.service /etc/systemd/system/graphical.target.wants/opd-seat-fix.service

# 10. The initramfs shell owns ttyGS0; userspace units must not fight for it.
for u in opd-serial.service serial-debug.service serial-getty@ttyGS0.service; do
  ln -sf /dev/null /etc/systemd/system/$u
done
rm -f /etc/systemd/system/multi-user.target.wants/opd-serial.service \
      /etc/systemd/system/multi-user.target.wants/serial-debug.service \
      /etc/systemd/system/multi-user.target.wants/opd-diag.service \
      /etc/systemd/system/opd-diag.service

# 11. Desktop account and its home directory.
#
# No password is set here.  A hardcoded password shipped in a public repo
# (and baked into the kernel initramfs) is a root-equivalent credential for
# everyone who can clone the repo, so the account is created locked and the
# user sets a password on first login.  `passwd` prompts on the console/TTY;
# on a fresh install the account has no usable password until that happens,
# which is the intended fail-closed state (SSH key login still works if a key
# is provisioned through the normal Arch flow).
#
# The account name defaults to mytianyi (what the docs use) and is not yanked
# into this script from the outside: put the wanted name on one line in
# /etc/opd/desktop-user (or export OPD_DESKTOP_USER) to use another account.
OPD_USER="${OPD_DESKTOP_USER:-}"
if [ -z "$OPD_USER" ] && [ -r /etc/opd/desktop-user ]; then
  OPD_USER=$(head -n1 /etc/opd/desktop-user | tr -d '[:space:]')
fi
[ -n "$OPD_USER" ] || OPD_USER=mytianyi
OPD_USER_HOME=$(getent passwd "$OPD_USER" 2>/dev/null | cut -d: -f6)
[ -n "$OPD_USER_HOME" ] || OPD_USER_HOME="/home/$OPD_USER"
if ! grep -q "^$OPD_USER:" /etc/passwd; then
  if useradd -m -G wheel,video,audio,input,render -s /bin/bash "$OPD_USER"; then
    # Lock the password field explicitly: `useradd` without -p leaves "!" on
    # most setups, but do not rely on the distro default.
    usermod -p '!' "$OPD_USER" 2>/dev/null || true
    say "created $OPD_USER (password locked; set it with 'passwd $OPD_USER')"
    if ! grep -qs "^$OPD_USER:" /etc/shadow; then
      echo "$OPD_USER:!:::::::" >> /etc/shadow
    fi
  fi
fi
# The on-screen keyboard injects keys through /dev/uinput (wvkbd-uinput, see
# userspace/wvkbd/README.md), which is root:uinput 0660 by 99-uinput-perms.rules.
# Granting the desktop account membership here makes OSK work on a clean
# install without running the stylus installer first; the group stays
# dedicated (not the generic "input" group), so no other local account gets
# keystroke injection.
if ! getent group uinput >/dev/null 2>&1; then
  groupadd --system uinput || true
fi
if id "$OPD_USER" >/dev/null 2>&1; then
  usermod -aG uinput "$OPD_USER" 2>/dev/null || true
fi
# Only take ownership of files that are still root-owned, so re-running the
# fixup cannot hand a user's own chown'd tree back to uid 1001.  Derive the
# uid/gid from the account instead of hard-coding 1001: the audit found the
# literal 1001:1001 here, and a distro or a re-created account can use another
# id, which would leave the home directory owned by the wrong user.
U_UID=$(id -u "$OPD_USER" 2>/dev/null || true)
U_GID=$(id -g "$OPD_USER" 2>/dev/null || true)
if [ -d "$OPD_USER_HOME" ] && [ -n "$U_UID" ] && [ -n "$U_GID" ]; then
  chown -R --from=0:0 "$U_UID:$U_GID" "$OPD_USER_HOME" 2>/dev/null || true
  chmod 700 "$OPD_USER_HOME" 2>/dev/null || true
fi
mkdir -p /etc/sudoers.d
# wheel keeps full sudo, but the group now contains exactly one account whose
# password is not published anywhere.
echo '%wheel ALL=(ALL:ALL) ALL' > /etc/sudoers.d/10-wheel
chmod 440 /etc/sudoers.d/10-wheel

# 11b. First-boot password prompt.  Runs every boot but acts only while the
#      account password is still locked, so it is idempotent and disappears
#      as soon as the operator sets one.  The notice goes to /etc/issue
#      (agetty prints it above the login prompt on tty1 and ttyS0) instead of
#      an interactive unit, because a blocking prompt in early boot is a new
#      way to wedge the device.
cat > /usr/local/sbin/opd-firstboot-passwd <<'EOF'
#!/bin/sh
# Set the desktop account password.  Run from the local console after logging
# in as root, or over SSH with a provisioned key.
set -e
user="${1:-}"
if [ -z "$user" ] && [ -r /etc/opd/desktop-user ]; then
  user=$(head -n1 /etc/opd/desktop-user | tr -d '[:space:]')
fi
[ -n "$user" ] || user=mytianyi
id "$user" >/dev/null 2>&1 || { echo "no such user: $user" >&2; exit 2; }
exec passwd "$user"
EOF
chmod 755 /usr/local/sbin/opd-firstboot-passwd
if awk -F: -v u="$OPD_USER" '$1==u{print $2}' /etc/shadow 2>/dev/null | grep -q '^!'; then
  cat > /etc/issue <<EOI

OPD2407: the desktop account "$OPD_USER" has no password yet.
         Log in as root on this console and run:  opd-firstboot-passwd
         (then reboot or log in graphically as "$OPD_USER").

EOI
else
  # Password already set by the operator: drop the stale notice, but leave a
  # file the operator may have customised alone.
  grep -q 'OPD2407: the desktop account' /etc/issue 2>/dev/null && rm -f /etc/issue
fi

# 12. the flashed image is 12 GiB inside a 240 GB partition: grow to max.
if command -v btrfs >/dev/null 2>&1; then
  btrfs filesystem resize max / >/dev/null 2>&1 && say "btrfs grown to partition size"
fi

# 13. stale locks/progress markers from interrupted offline installs.
rm -f /var/lib/pacman/db.lck
echo done
