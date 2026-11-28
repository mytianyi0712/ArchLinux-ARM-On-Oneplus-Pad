#!/bin/sh
# Idempotent OPD2407 rootfs fixes (HANDOFF.md §14.1, §17.1, §18.5, §19.5).
# Run from the initramfs before switch_root; safe to run at any time.
say() { echo "opd-rootfix: $*"; }

# 1. simpledrm card0 must be tagged master-of-seat, and the rule has to sort
#    before 73-seat-late.rules (hence 71-).
printf '%s\n' 'SUBSYSTEM=="drm", KERNEL=="card[0-9]*", TAG+="master-of-seat"' \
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
XDG_CURRENT_DESKTOP=GNOME
GDK_BACKEND=wayland
MOZ_ENABLE_WAYLAND=1
EOE
  say "environment: wayland"
}

# 5. graphical default + GDM autologin.
mkdir -p /etc/systemd/system/graphical.target.wants /etc/gdm
ln -sf /usr/lib/systemd/system/graphical.target /etc/systemd/system/default.target
ln -sf /usr/lib/systemd/system/gdm.service /etc/systemd/system/display-manager.service
ln -sf /usr/lib/systemd/system/gdm.service /etc/systemd/system/graphical.target.wants/gdm.service
grep -q '^AutomaticLogin=mytianyi' /etc/gdm/custom.conf 2>/dev/null || cat > /etc/gdm/custom.conf <<'EOG'
[daemon]
AutomaticLoginEnable=True
AutomaticLogin=mytianyi
EOG

# 6. udev must not stay masked (it was masked in an early image).
rm -f /etc/systemd/system/systemd-udevd.service

# 7. No suspend: mtu3 suspend returns -EBUSY and hangs the kernel, the
#    watchdog then reboots after ~31 s (§18.5, §19.5).
for t in sleep suspend hibernate hybrid-sleep; do
  ln -sf /dev/null /etc/systemd/system/$t.target
done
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
cat > /etc/systemd/system/opd-drm-perm.service <<'EOS'
[Unit]
Description=Grant video group access to the DRM framebuffer
After=systemd-udevd.service
Before=display-manager.service
[Service]
Type=oneshot
ExecStart=/bin/sh -c 'i=0; while [ $i -lt 20 ] && [ ! -e /dev/dri/card0 ]; do sleep 0.5; i=$((i+1)); done; chgrp video /dev/dri/card0 /dev/fb0 2>/dev/null; chmod 660 /dev/dri/card0 /dev/fb0 2>/dev/null'
[Install]
WantedBy=graphical.target
EOS
cat > /etc/systemd/system/opd-seat-fix.service <<'EOS'
[Unit]
Description=Tag simpledrm card0 for logind seat0
After=systemd-udevd.service opd-drm-perm.service
Before=display-manager.service
[Service]
Type=oneshot
ExecStart=/bin/sh -c 'i=0; while [ $i -lt 40 ] && [ ! -e /dev/dri/card0 ]; do sleep 0.5; i=$((i+1)); done; udevadm trigger --subsystem-match=drm --action=change; sleep 1; [ "$(loginctl show-seat seat0 -p CanGraphical --value 2>/dev/null)" = yes ] || systemctl restart systemd-logind'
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

# 11. Developer account (password 071212) and its home directory.
if ! grep -q '^mytianyi:' /etc/passwd; then
  useradd -m -G wheel,video,audio,input,render -s /bin/bash mytianyi && \
    echo 'mytianyi:071212' | chpasswd
  say "created mytianyi"
fi
chown -R 1001:1001 /home/mytianyi 2>/dev/null || true
chmod 700 /home/mytianyi 2>/dev/null || true
mkdir -p /etc/sudoers.d
echo '%wheel ALL=(ALL:ALL) ALL' > /etc/sudoers.d/10-wheel
chmod 440 /etc/sudoers.d/10-wheel

# 12. the flashed image is 12 GiB inside a 240 GB partition: grow to max.
if command -v btrfs >/dev/null 2>&1; then
  btrfs filesystem resize max / >/dev/null 2>&1 && say "btrfs grown to partition size"
fi

# 13. stale locks/progress markers from interrupted offline installs.
rm -f /var/lib/pacman/db.lck
echo done
