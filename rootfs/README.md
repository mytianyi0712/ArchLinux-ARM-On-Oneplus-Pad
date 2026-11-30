# rootfs 系统配置覆盖层

本目录存放 OPD2407 在 Arch Linux ARM 用户态所需的设备专属配置文件，包括 systemd 服务单元、模块参数、udev 规则、sysctl 调优及辅助脚本。完整的 Arch Linux 基础镜像与桌面环境软件包不包含在本仓库内。

## 目录结构

```text
rootfs/overlay/
├── etc/systemd/system/        OPD2407 专属 systemd 服务与 drop-in 覆盖
├── etc/opd/                   opd-sched 默认配置（sched.toml）
├── etc/modprobe.d/            模块参数与黑名单（相机、触摸、背光、MT6375、VCP）
├── etc/modules-load.d/        开机按序加载的内核模块列表
├── etc/udev/rules.d/          seat、uinput 权限、UFS LUN 识别、DMA heap 规则
├── etc/sysctl.d/              Wi-Fi DMA 窗口及网络调优参数
├── etc/environment            PAM 登录会话环境（含 LIBVA_DRIVER_NAME=v4l2）
├── etc/environment.d/         systemd 用户单元的 VA-API 驱动选择
├── etc/chromium-flags.conf    Chromium 的 Wayland/输入法/VCP 硬解 feature flags
├── usr/local/sbin/            硬件初始化、GPU/Wi-Fi/蓝牙守护与自检脚本
└── root/                      启动整机自检（opd-boot-check.sh）与相机脚本
```

---

## 部署方式

在目标设备上同步覆盖层并重载 systemd 配置（同步前建议先备份设备上原有的对应文件）：

```bash
sudo rsync -aHAX rootfs/overlay/ root@<tablet-ip>:/
ssh root@<tablet-ip> 'systemctl daemon-reload && systemctl enable --now opd-wifi.service opd-camera.service opd-thermal.service opd-sched.service'
```

`opd-sched.service` 的可执行文件不在覆盖层里，需要先用 `userspace/opd-sched/install.sh` 安装 `/usr/local/sbin/opd-sched` 与 `/usr/local/lib/opd-sched/`；覆盖层只提供 `/etc/opd/sched.toml` 默认配置（全部规则 `enabled=false`）与 unit。`lvts_thermal.ko` 同样不属于覆盖层，需按 [`docs/build.md`](../docs/build.md) 2.1 节安装到 `/lib/modules/7.3.4/extra/thermal/` 后执行 `depmod`，`opd-thermal.service` 才会生效。

VCP/VDEC 的二进制也不在覆盖层：`output/modules/vcp/*.ko` 装到 `/lib/modules/7.3.4/` 对应目录，`output/modules/vaapi/v4l2_drv_video.so` 装到 `/usr/lib/dri/`（必须世界可读）。覆盖层只提供 `etc/modprobe.d/90-opd-vcp.conf`、`etc/environment`、`etc/environment.d/90-opd-vaapi.conf` 与 `etc/chromium-flags.conf`（`/etc/environment` 会整文件覆盖，同步前先与设备比对）；调用方式见 [`docs/vcp-decode.md`](../docs/vcp-decode.md)。

---

## 核心服务与脚本说明

| 组件 | 作用 |
|---|---|
| `opd-rootfix.sh` | 开机初期检查并修补基础系统环境（seat 配置、DRM 权限及登录管理器服务别名） |
| `opd-gpu.service` | 加载 `opd_gpu_pwr`、启用 `profiling=2` 并等待 `panthor` 绑定完成 |
| `opd-gpu-guard.sh` / `opd-gpu-verify.sh` | 上电前递增尝试计数，在 `panthor` 渲染节点就绪后清零，避免硬件异常时反复硬挂死 |
| `opd-thermal.service` | 在 `opd-gpu.service` 之后先 `modprobe -r lvts_thermal` 再 `modprobe lvts_thermal`，让 GPU 域在 MFG 上电后重新 probe；`ConditionPathExists` 指向 `/lib/modules/%v/extra/thermal/lvts_thermal.ko`，模块缺失时单元跳过 |
| `opd-sched.service` | 运行 `/usr/local/sbin/opd-sched --config /etc/opd/sched.toml`；`ExecReload=kill -HUP`，`RestartPreventExitStatus=2` 避免配置错误引发重启循环，`RuntimeDirectory=opd-sched` |
| `etc/opd/sched.toml` | `opd-sched` 的白名单配置：`whitelist_only=true`、未命中进程不改动，默认规则全部 `enabled=false`；频率上下限按 policy 取交集，亲和性优先走 cgroup v2 cpuset |
| `opd-wifi.service` | 按依赖顺序加载 `mt76` / `mt7921soc` 并等待 `wlan0` 接口出现 |
| `opd-wifi-doctor.service` | 开机后执行一次连接健康检查：认证无 ACK 时按 `chip_reset → 克隆 MAC → 重载模块` 恢复；健康连接后保存校准缓存，失败时删除缓存并最多连续重启 2 次；密码/4 次握手失败不删缓存、不重启（见 [`docs/wifi-calibration-cache.md`](../docs/wifi-calibration-cache.md)） |
| `opd-wifi-rollback.sh` | 记录只读网络状态快照用于诊断 |
| `bt-doctor` / `bt-boot-check.service` | 启动阶段对蓝牙控制器的只读自检（若用户主动关闭蓝牙则会尊重该状态） |
| `opd-camera.service` | 在显示管理器启动前完成相机链路模块加载并核对 media graph |
| `opd-dock-role.service` / `opd-xhci-role.service` | 配合 USB-C 角色切换与 xHCI 状态的辅助脚本 |
| `opd-drm-perm.service.d` / `opd-seat-fix.service.d` | 通过 drop-in 配合 udev 规则管理 DRM 设备权限，避免硬编码 `card0` |
| `systemd-backlight@backlight:opd-ktz8866.service.d` | 确保等待背光驱动加载完成后再恢复上次保存的屏幕亮度 |
| `opd-touch.service` | 早期独立 NT36532 触摸驱动的守护服务；现触控已合并至面板驱动，默认保持禁用 |

> 注：`opd-wifi-capture.service` 与 `opd-wifi-doctor.service.d/10-campaign.conf` 用于调试 Wi-Fi 偶发认证失败时采集现场日志。drop-in 只在采集服务确实运行时才跳过 doctor，遗留的 campaign 文件不会禁用 doctor。

---

## 推荐安装的用户态软件包

在基础 Arch Linux ARM 系统之外，桌面与硬件功能通常需要安装以下组件：

```text
plasma-meta kwin plasma-login-manager
networkmanager bluez bluez-utils pipewire pipewire-pulse wireplumber
libcamera libcamera-tools plasma-camera
alsa-ucm-conf iio-sensor-proxy
```

系统中保留 `gnome-keyring` 作为 Secret Service 后端；登录管理器采用 `plasma-login-manager`（`gdm.service` 仅作为指向 `plasmalogin.service` 的兼容别名使用）。

---

## 注意事项

- 切勿将个人的 Wi-Fi 密码、SSH 私钥或 `/etc/NetworkManager/system-connections/` 中的连接配置提交到此目录。
- 覆盖层脚本均按 `/bin/sh` 或 `bash` 编写，默认在 root 上下文中执行。
- 修改 systemd unit 后需执行 `systemctl daemon-reload`，修改 `modprobe.d` 参数后需重载对应内核模块或重启设备。
