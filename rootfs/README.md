# rootfs 系统配置覆盖层

本目录存放 OPD2407 在 Arch Linux ARM 用户态所需的设备专属配置文件，包括 systemd 服务单元、模块参数、udev 规则、sysctl 调优及辅助脚本。完整的 Arch Linux 基础镜像与桌面环境软件包不包含在本仓库内。

## 目录结构

```text
rootfs/overlay/
├── etc/systemd/system/        OPD2407 专属 systemd 服务与 drop-in 覆盖
├── etc/systemd/journald.conf.d/  journal 持久化（50-opd-persistent.conf）
├── etc/opd/                   opd-sched 默认配置（sched.toml）
├── etc/modprobe.d/            模块参数与黑名单（相机、触摸、背光、MT6375、VCP、Wi-Fi/BT 初始化顺序）
├── etc/modules-load.d/        开机按序加载的内核模块列表
├── etc/udev/rules.d/          seat、uinput 权限、UFS LUN 识别、DMA heap 规则
├── etc/sysctl.d/              Wi-Fi DMA 窗口、网络调优与 zram swap 参数
├── etc/xdg/autostart/         会话级默认策略（首次登录 60 Hz）
├── etc/greetd/config.toml     greetd 默认会话（noctalia-greeter-session -- --session niri，user=greeter）
├── etc/systemd/system/greetd.service.d/10-opd-boot-delay.conf  greetd 启动前 wait-boot-25.sh
├── usr/share/wayland-sessions/niri.desktop  会话定义（Exec=/usr/local/lib/opd/niri-session-delayed.sh）
├── etc/ssh/sshd_config.d/     sshd 加固（仅密钥登录）
├── etc/environment            PAM 登录会话环境（含 LIBVA_DRIVER_NAME=v4l2）
├── etc/environment.d/         systemd 用户单元的 VA-API 驱动选择
├── etc/chromium-flags.conf    Chromium 的 Wayland/输入法/VCP 硬解 feature flags
├── etc/pam.d/                 sudo 与登录/锁屏的前摄人脸接线（kde-face/plasmalogin 为旧 KDE 栈，当前 greetd/login 需手动接线）
├── etc/dbus-1/system.d/       net.reactivated.Fprint（人脸冒充指纹）总线策略
├── etc/opd/user-config/       会话默认用户配置种子（niri、fcitx5 拼音、opd 状态、noctalia/config.toml 及其 plugins/opd-tablet）；会话启动时由 usr/local/bin/opd-seed-user-config 按当前登录用户的 $HOME 补齐缺失文件，不覆盖已有文件（--force 才覆盖），不含用户名
├── etc/opd/user-config/noctalia/plugins/opd-tablet/  Noctalia 平板控制面板插件（布置到 ~/.local/share/noctalia/plugins/opd-tablet）
├── usr/lib/gtk-3.0/3.0.0/immodules.cache  GTK3 输入法模块缓存（gtk-query-immodules-3.0 --update-cache 生成，缺失会导致 GTK3/Waterfox 无法使用 fcitx 拼音）
├── usr/local/bin/             niri/桌面脚本（niri-osk.sh、opd-wvkbd.sh、opd-seed-user-config、opd-rotate、opd-autobright、opd-tabletctl、opd-display-refresh、waterfox 包装）与已构建的屏幕键盘 wvkbd-{mobintl,deskintl}
├── usr/local/lib/opd/         niri-session-delayed.sh 与 wait-boot-25.sh（greeter 启动会话延迟/重试脚本）
├── usr/lib/opdface/           人脸认证引擎、fprintd 兼容层与模型下载脚本
├── usr/local/sbin/            硬件初始化、GPU/Wi-Fi/蓝牙守护与自检脚本
└── root/                      启动整机自检（opd-boot-check.sh）与相机脚本
```

`src/pam_face/` 是 `pam_face.so` 的源码，在设备上 `make && make install` 安装到
`/usr/lib/security/`；人脸认证的整体说明见 [`../docs/face-unlock.md`](../docs/face-unlock.md)。

---

## 部署方式

在目标设备上用 `scripts/install-rootfs.sh`（root 运行）部署覆盖层（同步前建议先备份设备上原有的对应文件）。仓库工作树不可信为 root 属主，脚本不会把工作树属主带进目标根：它把 `rootfs/overlay/` 复制到临时 staging（目录 `0755`、文件 `0644`、脚本按源保留执行位、符号链接原样如指向 `/dev/null` 的 `opd-serial.service`，显式 `chown 0:0`），再以 `tar --no-overwrite-dir` 写入目标根，不覆盖 `/etc`、`/usr` 等共享顶层目录的属主与属性；随后离线 `systemctl --root ... enable` 下列 unit，并用 `scripts/check-rootfs-perms.py` 校验目录/文件属主、组/其他写权限、overlay 文件与符号链接类型齐全、unit `Exec*` 可执行，任一项失败即非零退出。不要用 `rsync -aHAX` 或不带 `--no-overwrite-dir` 的方式从工作树直接覆盖，否则会把目录和 PAM/unit 文件一起保留为普通用户可写。

```bash
# 已有系统升级 / 实机
sudo ./scripts/install-rootfs.sh --root /
# 同时解包唯一 release 的模块包并 depmod
sudo ./scripts/install-rootfs.sh --root / --modules output/modules/install/modules-$(uname -r).tar
# 全新 rootfs（目标挂载目录须为空）
sudo ./scripts/install-rootfs.sh --root /mnt --fresh /path/to/ArchLinuxARM-aarch64-latest.tar.gz
# 只检查不写入（普通用户可用）
./scripts/install-rootfs.sh --root / --check-only
ssh root@<tablet-ip> 'systemctl daemon-reload'
```

脚本默认启用的 23 个 unit（`--no-enable` 可跳过）：

```
opd-journal-persist.service opd-health.service opd-crash-report.service
opd-zram.service opd-wifi.service opd-wifi-doctor.service
opd-wifi-rollback.service opd-camera.service opd-thermal.service
opd-sched.service opd-gpu.service opd-gpu-display-env.service
opd-touch-bringup.service bt-boot-check.service wifi-boot-diag.service
opd-charger.service opd-dock-role.service opd-xhci-role.service
opd-vcp.service opd-set-kpoc-flag.service opd-kill-serial-shell.service
opd-slot-successful.timer opd-slot-successful.service
```

`opdface.service` 与 `opdface-fprint.service` 默认**不启用**，仅需人脸时按 `docs/face-unlock.md` 手动启用。`opd-drm-perm.service` 与 `opd-seat-fix.service` 由 `opd-rootfix.sh` 生成并直接写入 `graphical.target.wants`，不需要手工 enable。**不要** enable `opd-power.service`、`opd-keys.service`、`opd-touch.service`（早期 GNOME 时代遗留，脚本已移除）与 `opd-wifi-capture.service`（仅调试采集，需 `/etc/opd-wifi-capture.campaign` 才运行）。`opd-powerkey.service` 由 `userspace/powerkey/install.sh` 单独安装并 enable。

`opd-sched.service` 的可执行文件不在覆盖层里，需要先用 `userspace/opd-sched/install.sh` 安装 `/usr/local/sbin/opd-sched` 与 `/usr/local/lib/opd-sched/`；覆盖层只提供 `/etc/opd/sched.toml` 默认配置（全部规则 `enabled=false`）与 unit。`lvts_thermal.ko`、`zram.ko`/`zsmalloc.ko` 与 VCP/VDEC 模块不在覆盖层里，但都包含在按唯一 `kernelrelease` 构建的干净安装包 `modules-<release>.tar` 中（规范路径 `/lib/modules/<release>/kernel/...`）：解包后 `depmod "$(uname -r)"` 即可，`opd-thermal.service` 的 `ConditionPathExists` 指向 `/lib/modules/%v/kernel/drivers/thermal/mediatek/lvts_thermal.ko`。不要再手工复制到旧 `7.3.4/extra/`；构建与门禁详见 [`docs/build.md`](../docs/build.md) 2.0 节。`opd-zram.service` 找不到模块时仍只记一条 `zram module unavailable` 并跳过。

VCP/VDEC 的模块由同一安装包放入 `/lib/modules/<release>/kernel/` 对应目录；`output/modules/vaapi/v4l2_drv_video.so` 仍需装到 `/usr/lib/dri/`（必须世界可读）。覆盖层提供 `etc/modprobe.d/90-opd-vcp.conf`、`etc/environment`、`etc/environment.d/90-opd-vaapi.conf` 与 `etc/chromium-flags.conf`（`/etc/environment` 会整文件覆盖，同步前先与设备比对）；调用方式见 [`docs/vcp-decode.md`](../docs/vcp-decode.md)。

---

## 核心服务与脚本说明

| 组件 | 作用 |
|---|---|
| `opd-rootfix.sh` | 开机初期检查并修补基础系统环境（seat 配置、DRM 权限及登录管理器服务别名） |
| `opd-gpu.service` | 加载 `opd_gpu_pwr`、启用 `profiling=2` 并等待 `panthor` 绑定完成 |
| `opd-gpu-guard.sh` / `opd-gpu-verify.sh` | 上电前递增尝试计数并读回校验（写不进去就拒绝上电，避免只读根下无限重启）；`panthor` 渲染节点就绪后清零。验证窗口 30 s（probe 约 13 s），未就绪但已进用户态视为上电安全，清 `boot-count` 下轮重试；连续 3 次未绑定才把 `boot-count` 置 2 真正跳过（`unverified` 计数），成功绑定同时清两个计数；`rm /var/lib/opd-gpu/boot-count` 为人工重置（同时清 `unverified`） |
| `opd-thermal.service` | 在 `opd-gpu.service` 之后先 `modprobe -r lvts_thermal` 再 `modprobe lvts_thermal`，让 GPU 域在 MFG 上电后重新 probe；`ConditionPathExists` 指向规范路径 `/lib/modules/%v/kernel/drivers/thermal/mediatek/lvts_thermal.ko`，模块缺失时单元跳过 |
| `opd-sched.service` | 运行 `/usr/local/sbin/opd-sched --config /etc/opd/sched.toml`；`ExecReload=kill -HUP`，`RestartPreventExitStatus=2` 避免配置错误引发重启循环，`RuntimeDirectory=opd-sched` |
| `etc/opd/sched.toml` | `opd-sched` 的白名单配置：`whitelist_only=true`、未命中进程不改动，默认规则全部 `enabled=false`；频率上下限按 policy 取交集，亲和性优先走 cgroup v2 cpuset |
| `opd-wifi.service` | 按依赖顺序加载 `mt76` / `mt7921soc` 并等待 `wlan0` 接口出现 |
| `opd-wifi-doctor.service` | 开机后执行一次连接健康检查：认证无 ACK 时按 `chip_reset → 克隆 MAC → 重载模块` 恢复；健康连接后保存校准缓存，失败时删除缓存并最多连续重启 2 次；密码/4 次握手失败不删缓存、不重启（见 [`docs/wifi-calibration-cache.md`](../docs/wifi-calibration-cache.md)） |
| `opd-wifi-rollback.service` | 记录只读网络状态快照用于诊断（仅快照，不做模块回滚；`WantedBy=multi-user.target`） |
| `bt-doctor` / `bt-boot-check.service` | 启动阶段对蓝牙控制器的只读自检（若用户主动关闭蓝牙则会尊重该状态） |
| `opd-camera.service` | 在显示管理器启动前完成相机链路模块加载并核对 media graph；`cam-libcamera.sh` 只有在 `OPD_CAMERA_ALLOW_OOPS=1` 时才临时关闭 `panic_on_oops`，退出时恢复 |
| `usr/bin/opd-record` | 命令行录像：`libcamerasrc` → x264（无 `gst-plugins-ugly` 时退回 MPEG-4）→ MP4，默认后摄 1080p30，`opd-record 10` 录 10 秒；文件写入 `~/Videos` |
| `etc/environment.d/90-opd-gst-rank.conf` | 把 `v4l2h264enc` 的 rank 降到 0（`mtk-vcp-venc` 的 V4L2 M2M 前端在 GStreamer 里取不到 buffer），让 camerabin/kamoso 选 `x264enc`；完整链路见 [`docs/camera-recording.md`](../docs/camera-recording.md) |
| `opd-dock-role.service` / `opd-xhci-role.service` | 配合 USB-C 角色切换与 xHCI 状态的辅助脚本 |
| `usr/local/sbin/opd-ota` / `opd-slot-successful.service` | A/B 槽运维：写非活动槽并整分区校验、切换 `misc` 的 `bootloader_control`、启动后标记成功、手动回滚；说明见 [`docs/ota.md`](../docs/ota.md) |
| `opd-drm-perm.service.d` / `opd-seat-fix.service.d` | 通过 drop-in 配合 udev 规则管理 DRM 设备权限，避免硬编码 `card0`（udev 规则只给 `card0` 打 `master-of-seat`） |
| `systemd-backlight@backlight:opd-ktz8866.service.d` | 确保等待背光驱动加载完成后再恢复上次保存的屏幕亮度 |
| `opd-touch-bringup.service` | 首次 modeset 前预热 NT36532 触摸固件（`Before=display-manager.service`），避免首屏触摸不可用 |
| `opd-wifi-rollback.sh` | 只读网络状态快照脚本（由上面已启用的 unit 调用） |
| `usr/local/lib/opd/niri-session-delayed.sh` | 桌面会话启动器：等待 uptime ≥ 25 s（避开 mediatek-drm 首次 open timeout），清除 greeter 泄漏的 `MANAGERPID`/`SYSTEMD_EXEC_PID`/`WAYLAND_DISPLAY`，最多 15 次重试 `/usr/bin/niri-session -l`；日志 `/tmp/opd-niri-session.log` |
| `usr/local/bin/niri-osk.sh` / `opd-wvkbd.sh` | wvkbd 屏幕键盘开关/方向自适应（`NIRI_SOCKET`、`niri msg -j outputs` 判横竖屏，横屏 380 / 竖屏 560 高，宽度比 0.60/0.86，`--non-exclusive --wayland-layer overlay`） |
| `usr/local/bin/opd-rotate` | 屏幕旋转守护进程：`monitor-sensor` → niri output transform，仅 `~/.config/opd/rotation_mode` 为 `auto` 时接管 |
| `usr/local/bin/opd-autobright` | 环境光自动亮度守护进程：仅 `~/.config/opd/autobright` 为 `1` 时启用 |
| `usr/local/bin/opd-tabletctl` | Noctalia 平板控制面板后端（JSON `status`、旋转/亮度/缩放/键盘切换、状态存 `~/.config/opd/`） |
| `usr/local/bin/opd-display-refresh` | 旧 KDE 桌面的一次性 60 Hz 设定（`kscreen-doctor`，niri 下不生效，由 `config.kdl` 固化 60 Hz） |
| `etc/opd/user-config/niri/{config.kdl,gestures.kdl}` | niri 会话默认配置：DSI-1 2800×2000@60 scale 2.0、输入法环境、spawn-at-startup（noctalia、fcitx5、niri-osk daemon、xwayland-satellite、opd-rotate、opd-autobright、opd-tabletctl apply-saved）与触控手势 |
| `opd-touch.service` / `opd-power.service` / `opd-keys.service` | 早期独立 GNOME 时代 unit，对应脚本已移除，默认保持禁用；unit 内用 `ConditionPathExists` 防止误启用后启动失败 |
| `opd-journal-persist.service` + `etc/systemd/journald.conf.d/50-opd-persistent.conf` | 让 journal 落盘（`/var/log/journal`），静默冻结/看门狗复位的证据不再随断电丢失（P0-8） |
| `opd-crash-report.service` / `opd-crash-report` | 开机导出上一次启动的崩溃证据：`/sys/fs/pstore`、`expdb` 的 `wdt_status`/`LASTPC`、initramfs 的上一轮诊断，写入 `/var/log/opd-crash/`（只读，不清除源） |
| `opd-health.service` / `opd-health` | 异常复位后的只读自检：btrfs 错误计数、0 字节库文件、pacman 数据库与残留锁；只报告不自动修复（P0-9） |
| `opd-zram.service` / `opd-zram-setup.sh` + `etc/sysctl.d/92-opd-zram.conf` | 建 4 GiB（上限 RAM 75%）lz4 zram0 并 `swapon -p 100`，内存压力不再直接落到 UFS；模块/`mkswap`/`swapon` 失败只记日志、不阻塞启动。回滚：`systemctl mask --now opd-zram.service`（P2 ZRAM） |
| `etc/xdg/autostart/opd-display-refresh.desktop` / `opd-display-refresh` | 首次登录把内屏设为原生分辨率 @ 60 Hz（`OPD_DISPLAY_REFRESH` 可改），成功后写 `~/.config/opd/display-refresh.applied` 不再干预；本机**禁止 DPMS 息屏**，走 `bl_power`（P0-7/P1） |
| `etc/ssh/sshd_config.d/10-opd-hardening.conf` | sshd 只允许密钥登录（禁密码/键盘交互、禁 root 密码、禁 X11/agent 转发），配合桌面账号默认无口令的首次开机流程 |

> 注：`opd-wifi-capture.service` 与 `opd-wifi-doctor.service.d/10-campaign.conf` 用于调试 Wi-Fi 偶发认证失败时采集现场日志。drop-in 只在采集服务确实运行时才跳过 doctor，遗留的 campaign 文件不会禁用 doctor。

---

## 推荐安装的用户态软件包

在基础 Arch Linux ARM 系统之外，桌面与硬件功能通常需要安装以下组件（当前 niri 桌面栈）：

```text
greetd noctalia noctalia-greeter niri-tablet fcitx5 fcitx5-chinese-addons fcitx5-gtk fcitx5-qt
fcitx5-pinyin-zhwiki fcitx5-rime xwayland-satellite xorg-xwayland foot brightnessctl grim slurp wl-clipboard
networkmanager bluez bluez-utils pipewire pipewire-pulse wireplumber rtkit
libcamera libcamera-tools libcamera-ipa gst-plugins-ugly iio-sensor-proxy
alsa-ucm-conf
python-evdev python-dbus python-gobject   # 手写笔守护进程、opd-tabletctl 与侧键 uinput 依赖
```

旧 KDE 桌面栈（`plasma-meta`/`kwin`/`plasma-login-manager`/`plasma-camera`/`kamoso`）已不再是当前桌面栈，覆盖层里的 `kde-face`/`plasmalogin` PAM 与 `kscreen-doctor` 脚本仅作历史保留。系统中保留 `gnome-keyring` 作为 Secret Service 后端；登录管理器采用 `greetd`（设备上 `/etc/greetd/config.toml` 用 Noctalia greeter 拉起 niri，详见 [`../docs/desktop.md`](../docs/desktop.md)）；`gdm.service` 只是 `plasmalogin.service` 的兼容别名。

---

## 注意事项

- 切勿将个人的 Wi-Fi 密码、SSH 私钥或 `/etc/NetworkManager/system-connections/` 中的连接配置提交到此目录。
- 覆盖层脚本均按 `/bin/sh` 或 `bash` 编写，默认在 root 上下文中执行。
- 修改 systemd unit 后需执行 `systemctl daemon-reload`，修改 `modprobe.d` 参数后需重载对应内核模块或重启设备。
