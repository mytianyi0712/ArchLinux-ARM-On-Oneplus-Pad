# wvkbd (OPD2407)

Floating on-screen keyboard for the tablet UI. Upstream:
<https://git.sr.ht/~sircmpwn/wvkbd>, commit
`2800fd8e8358feb5b3c6c5b77c05ceb03055c425` (2026-12-05).

## Patches

- `0001-opd-uinput-virtual-keyboard.patch`: emit keys through a kernel
  `/dev/uinput` keyboard ("wvkbd-uinput") instead of `zwp_virtual_keyboard_v1`.
  Smithay's virtual-keyboard path delivers `wl_keyboard.key` straight to the
  focused client, bypassing the compositor input-method grab, so fcitx5 never
  saw on-screen-keyboard keys. A uinput device goes through libinput like a
  real keyboard and reaches fcitx5; pinyin then commits through text-input-v3.
  The keymap upload calls are compiled out. On OPD2407 `/dev/uinput` is
  `root:uinput 0660` (`rootfs/overlay/etc/udev/rules.d/99-uinput-perms.rules`
  clears ACLs); `opd-rootfix.sh` adds the desktop account to the dedicated
  `uinput` group on every boot, so the on-screen keyboard works on a clean
  install without running the stylus installer first.

- `0002-opd-hide-idle-gamepad-focus.patch`: do not paint the gamepad focus ring
  on one key (upstream defaults focus to index 20, i.e. `d`) when `--gamepad` is
  not passed. With a gamepad attached the focus ring still uses its own color.

- `0003-opd-double-tap-drag-handle-hide.patch`: double-tap the floating
  keyboard's top drag handle (`--drag-handle`) to hide it without closing the
  input session. The keyboard stays hidden while the text field remains focused
  and appears again when the user taps an input field; dragging the handle still
  moves the keyboard, and a single tap does nothing.

Requires `<linux/uinput.h>` (linux-api-headers) at build time.

## Build

```sh
git clone https://git.sr.ht/~sircmpwn/wvkbd
cd wvkbd
git checkout 2800fd8e8358feb5b3c6c5b77c05ceb03055c425
git apply /path/to/0001-opd-uinput-virtual-keyboard.patch
git apply /path/to/0002-opd-hide-idle-gamepad-focus.patch
git apply /path/to/0003-opd-double-tap-drag-handle-hide.patch
make LAYOUT=mobintl -j"$(nproc)"
install -m755 wvkbd-mobintl /usr/local/bin/wvkbd-mobintl
```

The patched `wvkbd-mobintl` and the unpatched `wvkbd-deskintl` are shipped in
`rootfs/overlay/usr/local/bin/`; `opd-wvkbd.sh` and `niri-osk.sh` launch
`wvkbd-mobintl`. Rebuild and replace the binary if the patch or upstream
changes.

## Input method notes

- `fcitx5` + `fcitx5-chinese-addons` provide pinyin. Config in
  `rootfs/overlay/etc/opd/user-config/fcitx5/` selects `pinyin` by default
  and uses `Tools` as an alternate trigger (the physical keyboard's
  `Super+Space` is also a niri binding, so the wvkbd `中/英` key emits `Tools`).
- GTK3 input in Wayland needs `/usr/lib/gtk-3.0/3.0.0/immodules.cache`. It is
  pre-generated in `rootfs/overlay/usr/lib/gtk-3.0/3.0.0/immodules.cache`
  (run `gtk-query-immodules-3.0 --update-cache` if gtk3 is upgraded).
- niri environment uses `GTK_IM_MODULE=wayland` and `QT_IM_MODULE=fcitx`.
  Native GTK3 Wayland text-input works with the on-screen keyboard; Waterfox
  (GTK3, `MOZ_ENABLE_WAYLAND=1`), GTK3 apps, and the Noctalia launcher (Qt6)
  were verified with pinyin commits.
