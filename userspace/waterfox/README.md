# Waterfox (OPD2407)

Waterfox is installed on the tablet from the official ARM64 Linux release
tarball, unpacked to `/opt/waterfox` (Waterfox 6.7.x line). The large binary
tree is not part of the rootfs overlay.

Install on a fresh root:

```sh
# run as root on the device, using the ARM64 Linux tarball from
# https://www.waterfox.net/download/
tar -xf waterfox-*-linux-arm64.tar.bz2 -C /opt   # must unpack to /opt/waterfox
install -m755 rootfs/overlay/usr/local/bin/waterfox-g /usr/local/bin/waterfox-g
install -m755 rootfs/overlay/usr/local/bin/waterfox /usr/local/bin/waterfox
install -m644 waterfox.desktop /usr/share/applications/waterfox.desktop
```

`/usr/local/bin/waterfox-g` is the launcher used by the bundled
`waterfox.desktop` (`Exec=waterfox-g %u`). It exports
`MOZ_ENABLE_WAYLAND=1`, `GTK_IM_MODULE=wayland` and a `zh_CN.UTF-8` locale so
GTK3 uses `im-wayland.so` (text-input-v3) for the on-screen keyboard and
fcitx5 pinyin. Waterfox works with pinyin commits via the wvkbd uinput keyboard
(see `../wvkbd/README.md`) and the pre-generated GTK3 `immodules.cache`.

If upgrading GTK3, regenerate the cache on the device with
`gtk-query-immodules-3.0 --update-cache` (the overlay ships the current
`/usr/lib/gtk-3.0/3.0.0/immodules.cache`).
