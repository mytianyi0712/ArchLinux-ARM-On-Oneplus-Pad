# 排障

先确认三件事：**设备是否还在 fastboot/串口**、**当前槽位和镜像 SHA256**、
**这次启动是不是看门狗复位**。不要同时改多个变量。

## 设备完全不亮 / 黑屏

1. 接 USB，看主机是否出现 `1d6b:0104`（UEFI ACM）或 `22d9:0006`（preloader）。
2. 有 ACM：`screen /dev/ttyACM0 115200`，看 UEFI 是否走到 `BDS`/`LinuxBoot`。
3. 只有 preloader：boot 分区可能写坏，进 fastboot 重刷；进不去就按安装文档回 Android。
4. 完全不枚举：等 30 s 看是否被 WDT 复位；反复循环先读 `expdb`（见下）。

## 静默重启 / 卡死后复位

```bash
# 设备侧
dd if=/dev/sdc8 bs=1M count=8 2>/dev/null | strings | grep -E 'RAM_CONSOLE|wdt_status|LASTPC'
```

`wdt_status:0x6` 表示看门狗复位，不是电源问题。常见原因：

- 旧内核在 `mtu3` suspend 上卡住 → 已 mask suspend；
- WiFi DMA 窗口耗尽 → 检查环大小和 `dmesg | grep "DMA window"`；
- 访问未映射物理地址 → 不要在驱动外碰 `/dev/mem`；
- 相机 IOMMU/larb 配置错误 → 看 `1e810000.iommu: bound` 是否出现。

## 刷完起不来 / 复位循环

- **vbmeta**：`vbmeta_a` flags 为 0 时校验开启，会复位循环。按安装文档用
  `vbmeta_b` 内容覆盖，或恢复原厂 `vbmeta_a`。
- **槽位**：两个槽必须同一镜像；UEFI 读当前槽，只刷一个会得到混合版本。
- **镜像大小**：必须正好 64 MiB；`mk-boot.py` 会检查 OPDL 越界。
- **fastboot 入口消失**：不要 `fastboot reboot recovery`；BCB 被写成
  `boot-recovery` 后 Linux 不消费，LK 又先处理它。用 UMS/串口清 `misc`。

## 根文件系统挂不上

initramfs 会在 ACM 串口打印原因，并按 20 s 重试：

- 分区 label 不是 `archroot` → `blkid` 确认；
- btrfs 有错误 → 用 `btrfs check --readonly`，不要直接 `--repair`；
- 忘记 `nodiscard` → 这块 UFS 不认 UNMAP，`discard=async` 会持续报
  `critical target error ... (DISCARD)`；
- 多次不干净复位导致 btrfs tree-log 回滚 → 重新部署关键文件后重启一次再校验。

## 触摸失效

NT36532 的固件在每次面板 prepare/reset 后会被清掉。确认：

```bash
systemctl status opd-touch.service
dmesg | grep -i nt36532
modinfo panel_novatek_nt36532 | grep parm
```

当前由合并面板驱动在 modeset 后重下固件；`/etc/modprobe.d/panel-novatek-nt36532.conf`
里的 `fw_path`、`casc=1`、`input=1` 不能丢。登录/切换用户会再次 modeset，
所以服务要在用户会话之后重载。

## WiFi 连不上

```bash
nmcli device status
dmesg | grep -E 'mt7921|mtk_connsys|firmware running|scan done|auth'
journalctl -u opd-wifi.service -u opd-wifi-doctor.service -b
```

- `wlan0` 不存在：`opd-wifi.service` 没等到设备，检查模块依赖顺序。
- 扫描卡住：30 s 后驱动会 cancel；再卡会 `mt792x_reset()`。
- auth 无 ACK：当前已知问题；`opd-wifi-doctor` 会尝试恢复。不要跑自动重启循环，
  先保留失败现场。
- 大流量后 `DMA window full`：环/缓冲上限被改坏了，恢复 `512/512/256` 和
  `/etc/sysctl.d/90-opd-wifi.conf`。

## 相机不出帧

```bash
systemctl status opd-camera.service
cam -l
dmesg | grep -E '1e810000.iommu: bound|mtk-camsv|larb:29|hi846'
```

- 只有后摄：前摄走 CAMSV C，检查 DTB 和 `cam-libcamera.sh` 的 `cammux_id=16`。
- `larb29` resume oops：mdp IOMMU 的 larb 列表又包含了 larb13/14；恢复 r220 DTB。
- `pad 0/0 busy`：libcamera 单实例，不能两路同时开。
- 颜色偏绿：未标定，不是链路故障。

## GPU 没起来

```bash
cat /sys/class/drm/renderD*/device/uevent
cat /sys/class/devfreq/*/cur_freq
journalctl -b | grep -E 'panthor|opd-gpu|GPUEB'
```

`opd-gpu-guard` 在上电前计数，panthor 真正 bind 后清零。如果 `boot-count` 不清零，
说明这次 probe 失败；不要反复 reload，先看 GPU 电源/时钟和 `opd_gpu_pwr` 日志。
GPUEB 的 OPP 是压缩索引，写错会“成功但不生效”。

## 没有声音

```bash
aplay -l
wpctl status
systemctl status opd-audio 2>/dev/null
dmesg | grep -E 'mt6897-afe|mt6368|aw88261'
```

模块顺序：`snd` → `snd-soc-core` → `mt6897-afe` → `mt6368` → `aw88261`。
四颗功放的 TDM slot 映射是 `0x34→3 / 0x35→0 / 0x36→2 / 0x37→1`；
DVDD 轨没有 regulator，probe 依赖硬件默认。

## 坞 USB2 失效

插上坞 PD 电源后 `lsusb` 只看到 USB3 设备、USB2 端口停在 Polling，是已知问题。
拔掉坞电源（source+host）通常恢复；不要反复插拔，先看 `dmesg | grep xhci`。
长期修法见 `docs/status.md`。

## 主机侧

- `ssh pad` 报 `Bad owner or permissions on /etc/ssh/ssh_config.d/...`：
  `ssh -F /dev/null -i ~/.ssh/opd2407_ed25519 root@10.0.0.202`。
- 构建报 `bc: command not found`：用只生成 `timeconst.h` 的 shim。
- `make olddefconfig` 把 config 变成 x86：漏了 `ARCH=arm64 LLVM=1`。
- 磁盘不够：内核构建树约 8 GB，`output/` 约 200 MB；`tmp/` 可安全清理。
- 设备 `sudo` 报 `must be owned by uid 0`：`chmod 4755 /usr/bin/sudo`（root）。
- pacman 报 sandbox 错误：内核没编 Landlock，`/etc/pacman.conf` 加 `DisableSandbox`。

## 什么时候停手

- 设备异常重启/循环时，先等用户物理操作，不要连续刷。
- 没有带内通道（UMS/串口/SSH）时，不要写 `misc`。
- 要动 `reserved-memory`、UEFI 内存图、PMIC 寄存器时，先读工作记录对应章节，
  并准备回滚镜像。
