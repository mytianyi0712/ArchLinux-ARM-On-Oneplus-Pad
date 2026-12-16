# 桌面栈（niri-tablet + Noctalia）

本文说明 OPD2407 当前的桌面环境：会话如何启动、配置放在哪里、旋转/亮度/屏幕键盘/输入法如何协作，以及已知限制。旧的 KDE Plasma 桌面栈已退役，相关文档与覆盖层文件（`kde-face`/`plasmalogin` PAM、`opd-display-refresh` 的 `kscreen-doctor` 路径）仅作历史保留。

## 会话启动链

```text
greetd (/etc/greetd/config.toml)
  command = "/usr/bin/noctalia-greeter-session -- --session niri"
  user = "greeter"
    └─ Noctalia greeter（登录界面）→ 以登录用户拉起 niri
         └─ niri.desktop → niri-session-delayed.sh（先跑 opd-seed-user-config 按 $HOME 补齐默认配置）→ niri-session
              ├─ mediatek-drm DSI-1 2800×2000@60（config.kdl）；panthor 合成
              ├─ spawn-at-startup: noctalia、fcitx5 -d、niri-osk.sh daemon、xwayland-satellite、
              │                   opd-rotate、opd-autobright、opd-tabletctl apply-saved
              └─ 手势：include "gestures.kdl"（niri-tablet 多点触控手势补丁集）
```

- `/usr/local/lib/opd/niri-session-delayed.sh` 是 greeter 拉起 niri 的问题修复脚本：等待 uptime ≥ 25 s（避开 `mediatek-drm` 首次 open timeout），清除 greeter 泄漏的 `MANAGERPID`/`SYSTEMD_EXEC_PID`/`WAYLAND_DISPLAY`，最多 15 次重试 `/usr/bin/niri-session -l`；日志 `/tmp/opd-niri-session.log`。覆盖层 `usr/share/wayland-sessions/niri.desktop` 已将 `Exec=` 指向该脚本（greeter 按会话名 `niri` 解析此 desktop 文件）。
- greeter 采用 `greetd` + `noctalia-greeter`：覆盖层已收录 `/etc/greetd/config.toml`（`command = "/usr/bin/noctalia-greeter-session -- --session niri"`、`user = "greeter"`）、`/etc/systemd/system/greetd.service.d/10-opd-boot-delay.conf`（`ExecStartPre=-/usr/local/lib/opd/wait-boot-25.sh`）与 `/usr/local/lib/opd/wait-boot-25.sh`。
- **冷启验证（2026-12-16）**：平板重启（boot 14:25:30）后 `greetd` 于 14:25:40 开始启动、14:25:55.6 才 `Started`（`wait-boot-25.sh` 等到启动 25 s）；`noctalia-greeter sessions` 列出 `Niri`；通过 greeter 登录后 greetd 拉起 `/usr/local/lib/opd/niri-session-delayed.sh`（pid 记录在 `/tmp/opd-niri-session.log`，uptime 113 s 故不等待，attempt 1 起 `niri-session -l`），`niri.service`/`graphical-session.target` active，`niri msg outputs` 可见 DSI-1。
- `niri-tablet` 是带触控手势与平板补丁的 niri 分支，设备已装；仓库 `userspace/niri-tablet/` 只收录了补丁 `0021-feat-input-emulate-pointer-for-clients-without-tablet-prot.patch`（对未绑定 `zwp_tablet_manager_v2` 的客户端把笔输入模拟为指针）。

## 配置位置

| 路径 | 内容 |
|---|---|
| `/etc/opd/user-config/niri/config.kdl` → `~/.config/niri/config.kdl` | DSI-1 `mode "2800x2000@60"`、`scale 2.0`、键盘/触控板输入、环境变量（`XMODIFIERS=@im=fcitx`、`GTK_IM_MODULE=wayland`、`QT_IM_MODULE=fcitx`、`LIBVA_DRIVER_NAME=v4l2`、`XDG_CURRENT_DESKTOP=niri`）、布局与启动项 |
| `~/.config/niri/gestures.kdl` | niri-tablet 触控手势：3 指横拖调整列宽、3 指点击最大列、4 指上/下滑全屏/关窗等（见文件内注释） |
| `~/.config/opd/scale` | 输出缩放（`opd-tabletctl` 操作，默认 2.0） |
| `~/.config/opd/rotation_mode` | 旋转模式：`auto`（默认）或固定方向 |
| `~/.config/opd/autobright` | 自动亮度开关：`1` 启用，其它禁用（默认 0） |
| `~/.config/noctalia/config.toml` | Noctalia 用户配置（Control Center 快捷方式指向 `opd/tablet`） |
| `~/.local/share/noctalia/plugins/opd-tablet/` | Noctalia `opd-tablet` 插件（平板控制面板与四个快捷方式） |
| `~/.config/systemd/user/opd-idle-watch.service` | 用户级空闲守护，由 `userspace/powerkey/install.sh` 安装（源码 `userspace/powerkey/opd-idle-watch.py`） |

默认配置在 greetd 登录后、niri 启动前由 `/usr/local/bin/opd-seed-user-config`（`niri-session-delayed.sh` 调用）从 `/etc/opd/user-config/` 拷贝到当前 `$HOME`：只看当前登录账号的 `$HOME`，不硬编码用户名；目标文件已存在则跳过，`opd-seed-user-config --force` 才覆盖。种子目录不含 `mytianyi` 路径。

## 旋转与自动亮度

- `opd-rotate`（`/usr/local/bin/opd-rotate`）：订阅 `iio-sensor-proxy` 的 `monitor-sensor`，仅在 `~/.config/opd/rotation_mode` 为 `auto` 时调用 niri IPC 设置 DSI-1 的 output transform（`normal`/`180`/`90`/`270`），切回 `auto` 时立即应用最新姿态。`~/.config/opd/rotation_mode` 为固定方向时不动输出。
- `opd-autobright`：读取 IIO 环境光（STK37660），仅在 `~/.config/opd/autobright` 为 `1` 时调节背光（KTZ8866，经 `brightnessctl`）。
- 传感器安装方向由 `etc/udev/rules.d/61-opd-accel-mount-matrix.rules` 的 `ENV{ACCEL_MOUNT_MATRIX}="0,1,0;-1,0,0;0,0,1"` 修正，否则横向握持会被报成 `left-up`。传感器细节见 [`sensors.md`](sensors.md)。
- `opd-tabletctl`（JSON `status`、`rotate`、`autobright`、`scale`、`osk` 等）是 Noctalia 平板控制面板的后端，状态均存 `~/.config/opd/`。

## 屏幕键盘（wvkbd）

- 二进制：`/usr/local/bin/wvkbd-mobintl`（打补丁）与 `wvkbd-deskintl`（未打补丁）；源码补丁与构建步骤见 [`../userspace/wvkbd/README.md`](../userspace/wvkbd/README.md)。
- `niri-osk.sh`：`daemon|start` 以 `--auto --hidden` 启动；`show`/`hide`/`toggle` 发 `SIGUSR2`/`SIGUSR1`；`resize` 按方向重启。通过 `niri msg -j outputs` 读取 `logical.transform` 判断横竖屏，横屏高 380、宽度比 0.60，竖屏高 560、宽度比 0.86，`--dock right --non-exclusive --wayland-layer overlay`。
- `0001-opd-uinput-virtual-keyboard.patch`：wvkbd 经 `/dev/uinput` 虚拟键盘发键（而不是 `zwp_virtual_keyboard_v1`），使按键经过 libinput 到达 fcitx5；`0002` 隐藏未接手柄时的焦点圈；`0003` 双击浮动键盘顶部拖动手柄隐藏而不关闭输入会话。
- 输入法：`fcitx5` + `fcitx5-chinese-addons` 拼音 + `fcitx5-pinyin-zhwiki`，配置在 `/etc/opd/user-config/fcitx5/`（默认 `pinyin`，`Tools` 为备用切换键，wvkbd 的 `中/英` 键发 `Tools`）。GTK3 需要 `/usr/lib/gtk-3.0/3.0.0/immodules.cache`（覆盖层已预生成）。

## 浏览器与输入法

- Waterfox 由官方 ARM64 压缩包安装到 `/opt/waterfox`（不在覆盖层），`/usr/local/bin/waterfox-g` 导出 `MOZ_ENABLE_WAYLAND=1`、`GTK_IM_MODULE=wayland`、`zh_CN.UTF-8`，使 GTK3 走 `im-wayland.so`（text-input-v3）并接受 wvkbd + fcitx5 拼音上屏。详见 [`../userspace/waterfox/README.md`](../userspace/waterfox/README.md)。
- `usr/local/bin/waterfox` 是兼容入口；桌面条目需按 Waterfox README 安装 `waterfox.desktop`。

## Noctalia 平板面板

Noctalia 插件 `opd-tablet`（`plugin.toml`、`panel.luau`、`shortcut_control.luau`/`shortcut_rotate.luau`/`shortcut_osk.luau`/`shortcut_autobright.luau`）已收录在仓库覆盖层 `etc/opd/user-config/noctalia/plugins/opd-tablet/`（连同 `etc/opd/user-config/noctalia/config.toml`），由 `opd-seed-user-config` 布置到 `~/.local/share/noctalia/plugins/opd-tablet/` 与 `~/.config/noctalia/config.toml`。插件是 480 宽的平板控制面板（旋转、自动亮度、缩放、键盘），依赖 `niri`/`brightnessctl`/`wvkbd-mobintl`/`monitor-sensor`，后端为 `opd-tabletctl`。

## 已知限制

- 仓库覆盖层已收录 `etc/greetd/config.toml`、`etc/systemd/system/greetd.service.d/10-opd-boot-delay.conf`、`usr/local/lib/opd/wait-boot-25.sh` 与 `usr/share/wayland-sessions/niri.desktop`（`Exec=/usr/local/lib/opd/niri-session-delayed.sh`）；`niri.desktop` 会覆盖 `niri-tablet` 包内同名文件，用现场 `Exec=niri-session` 之前需重部署覆盖层。
- 桌面账号默认 `mytianyi`（`opd-rootfix.sh` 创建）；要换名可在首次启动前把用户名写入 `/etc/opd/desktop-user`（一行），`opd-rootfix.sh`、`userspace/stylus/install.sh`/`userspace/powerkey/install.sh`与 `opd-firstboot-passwd` 都会按它解析；配置种子本身不含用户名。
- 屏幕键盘经 `/dev/uinput` 发键（`wvkbd-uinput`）：`opd-rootfix.sh` 每次启动都会把桌面账号加入专用 `uinput` 组，干净系统不装手写笔也能用 OSK；`99-uinput-perms.rules` 仍只给 `root:uinput 0660` 并清 ACL，不放宽为全局可写。手写笔安装脚本不再需要单独授权。
- 人脸解锁的 PAM 接线（`kde-face`/`plasmalogin`）是旧 KDE 桌面栈入口；当前 greetd/Noctalia 锁屏下未接入（见 [`face-unlock.md`](face-unlock.md)）。
- 相机入口为 `qcam`、`opd-record` 与 `/root/cam-app/`，旧 `plasma-camera`/`kamoso` 不再随当前栈安装；`opd-record` 默认软编，硬件编码见 [`vcp-encode.md`](vcp-encode.md)。
- 本机 TDDI 触摸核在 DSI 停止时会死，**禁止**任何走 DPMS 的空闲息屏；息屏统一由 `opd-powerkey` 翻转 `bl_power`。
- 旧 `opd-display-refresh.desktop`（`OnlyShowIn=KDE`，`kscreen-doctor`）在 niri 下不生效；60 Hz 由 `config.kdl` 固化，120 Hz 用 `opd-tabletctl` 切换。
