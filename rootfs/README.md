# rootfs 覆盖层

这里只放设备 rootfs 上需要持久化的 OPD2407 专用文件，不包含 Arch Linux
基础系统、桌面环境和用户数据。

## 结构

```text
rootfs/overlay/
├── etc/systemd/system/        OPD 专用 unit 与 drop-in
├── etc/modprobe.d/            模块参数（相机、触摸、背光、MT6375）
├── etc/modules-load.d/        开机模块顺序
├── etc/udev/rules.d/          seat、uinput、UFS LUN、DMA heap
├── etc/sysctl.d/              WiFi 内存窗口、调试
├── usr/local/sbin/            rootfix、WiFi/BT/GPU 守护脚本
└── root/                      启动自检与相机脚本
```

## 部署

```bash
sudo rsync -aHAX rootfs/overlay/ root@10.0.0.202:/
ssh -F /dev/null -i ~/.ssh/opd2407_ed25519 root@10.0.0.202 \
  'systemctl daemon-reload && systemctl enable --now opd-wifi.service opd-camera.service'
```

部署前先备份设备上的原文件。历史上用 `/root/opd-fix-backup-*.tar` 保存替换前的
一组 unit/脚本；新改动也应沿用这个方式。

## 关键 unit

| unit | 作用 |
|---|---|
| `opd-rootfix.sh` | initramfs 每次启动生成/修复 rootfs 侧文件（seat、DRM 权限、gdm 链接） |
| `opd-gpu.service` | 加载 `opd_gpu_pwr`、设置 `profiling=2`、等待 panthor bind |
| `opd-gpu-guard.sh` / `opd-gpu-verify.sh` | 上电前计数，panthor render node 出现后清零；失败不清零，避免假成功 |
| `opd-wifi.service` | 按顺序加载 mt76/mt7921soc，等 `wlan0` 出现 |
| `opd-wifi-doctor` | 每个 boot 一次：空闲则触发关联；auth 超时按 chip_reset → 克隆 MAC → 重载恢复 |
| `opd-wifi-rollback.sh` | 只读状态快照；不再因无 IPv4 覆盖模块/重启（2026-11-28 起） |
| `bt-doctor` / `bt-boot-check.service` | boot 路径只读检查，`Powered: no` 视为用户意图 |
| `opd-camera.service` | 在显示管理器之前加载相机链路并校验 media graph |
| `opd-touch.service` | 旧版 NT36532 独立模块 watcher；现在触摸由面板驱动接管，unit 保留但 disabled |
| `opd-drm-perm.service.d` / `opd-seat-fix.service.d` | drop-in 覆盖 rootfix 生成的 card0 硬编码，改用 udev 权限 |
| `systemd-backlight@backlight:opd-ktz8866.service.d` | 等背光模块加载后再恢复亮度 |

`opd-wifi-capture.service` 与 `opd-wifi-doctor.service.d/10-campaign.conf` 是
WiFi 失败现场采集用的临时配置；日常使用时应 disable，避免每个 boot 跑采集。

## 依赖的软件包

基础系统之外至少需要：

```text
plasma-meta / plasma-desktop / kwin / plasma-login-manager
networkmanager bluez bluez-utils pipewire pipewire-pulse wireplumber
libcamera libcamera-tools plasma-camera
alsa-ucm-conf iio-sensor-proxy
```

`gnome-keyring` 保留（KDE 的 secret service）。`gdm.service` 在本机只是指向
`plasmalogin.service` 的别名，由 `opd-rootfix.sh` 每次启动重建。

## 注意

- 不要把 WiFi 密码、SSH 私钥、`/etc/NetworkManager/system-connections/` 放进这里。
- 覆盖层里的脚本按 `/bin/sh` 或 `bash` 写，注意设备上没有 `sudo` 依赖。
- 改 unit 后必须 `systemctl daemon-reload`；改模块参数后要重载模块或重启。
- 历史轮次的完整设备文件清单在 `归档/工作区/*/device/FILES.txt`（仓库外）。
