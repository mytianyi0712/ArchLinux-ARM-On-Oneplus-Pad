# 常见问题与排查

遇到异常时，建议先确认三项基础状态：**设备当前是否仍能枚举 fastboot 或串口**、**当前运行槽位与镜像 SHA256 是否与预期一致**、**本次异常重启是否由看门狗（WDT）触发**。排障时尽量每次只调整一个变量，避免多个改动叠加导致难以定位。

---

## 1. 设备完全黑屏 / 无法开机

1. 用数据线连接电脑，在主机侧执行 `lsusb` 查看 USB 设备枚举状态：
   - 出现 `1d6b:0104`：内核或 UEFI 的 USB ACM 串口已拉起，可使用 `screen /dev/ttyACM0 115200`（或 `userspace/tools/opdterm2.py`）观察 UEFI BDS / LinuxBoot 与 initramfs 日志。
   - 仅出现 `22d9:0006`（OPLUS preloader）：说明 `boot` 分区可能损坏或未正确打包，尝试通过按键进入 fastboot 重新刷写已知正常的镜像，必要时按 [`install.md`](install.md) 恢复原厂镜像。
2. **刷完自制固件后“失联”不一定是固件卡死**：本项目 `mt7921s` 偶发初始化失败，表现为
   开机后 SSH/ping 全不通、`lsusb` 也没有设备（因为压根没进 USB 模式，只是网络没起来）。
   先等 1–2 分钟并重启一次再判断；确认卡死的依据应是串口/`lsusb` 与 `fastboot devices`，
   而不是网络。2026-11-29 就因此误判过一次 UEFI 探针“卡死”。
3. 若主机完全看不到任何 USB 设备：等待约 30 秒观察是否触发看门狗自动重启；若陷入反复重启循环，进入可用系统后第一时间查看 `expdb` 中的崩溃记录（见下一节）。

---

## 2. 静默重启或卡死后自动复位

设备支持通过 MediaTek `expdb` 分区查看上一轮看门狗复位信息与最后 PC 指针。系统现在会在每次开机自动导出（只读，不清除源），先看：

```bash
ls /var/log/opd-crash/            # 每次异常启动一个时间戳目录
cat /var/log/opd-crash/*/expdb-summary.txt   # wdt_status / LASTPC / RAM_CONSOLE
cat /var/log/opd-crash/*/pstore/* 2>/dev/null  # pstore/ramoops（有则导出）
```

> **为什么没有配 `pstore_blk.blkdev=`**：内核已编入 `CONFIG_PSTORE_BLK=y`，但本机没有可安全复用的保留分区。`expdb` 由 MTK 固件/`aee` 持续写入异常日志，把 pstore 块后端指到那里会覆盖原厂 `wdt_status`/`LASTPC`；`misc` 是引导控制区，`super`/`userdata` 是系统与用户数据。在没有单独划出的 pstore 分区之前，**不要**猜测 `blkdev`，否则一次 panic 就可能破坏取证源。当前取证链依赖 journal 持久化 + `expdb` 只读导出 + initramfs 上一轮日志。
>
> 如果将来单独划出一个专用分区（例如 GPT 名 `pstore`，≥ 1 MiB），再在 cmdline 增加 `pstore_blk.blkdev=/dev/disk/by-partlabel/pstore pstore_blk.kmsg_size=64` 即可启用；`opd-crash-report` 已经会导出 `/sys/fs/pstore`，无需改脚本。

也可以手工读取原始分区：

```bash
dd if=/dev/disk/by-partlabel/expdb bs=1M count=8 2>/dev/null | strings | grep -E 'RAM_CONSOLE|wdt_status|LASTPC'
```

`opd-health.service` 会在同一轮开机做只读健康检查（`/var/log/opd-health.log`）：btrfs 错误计数、0 字节库文件、pacman 数据库缺项与残留锁、关键文件哈希抽样。它**只报告不修复**；按日志里的指引手工修复（重装对应包等）。

若日志中出现 `wdt_status:0x6`，说明设备触发了硬件看门狗复位，通常并非电源供电不足所致。常见诱因包括：

- **进入系统休眠**：s2idle 默认启用。长时间睡眠后若出现 `wdt_status`，先看 `journalctl -b -1 | grep -E "PM: suspend|vcp: (suspend|resume)"` 和 `/sys/power/suspend_stats`；`mtu3` 在 gadget UDC 仍绑定时会返回 `-EBUSY`，确认 `opd-usb-sleep.service` 为 enabled 且 `pre` 步骤没有报错。解码会话存在时挂起会被主动拒绝（`suspend: N codec session(s) still live`），关掉播放器即可重试；若日志有 `decoder shutdown uncertain; retaining session and DMA`，2026-12-06 起的驱动会在 1 s 后自动重试并每 10 s 再试，直到另一个 VCP 客户端释放或重启。
- **Wi-Fi DMA 窗口耗尽**：大流量下载触发 `DMA window full`，检查 `dmesg | grep "DMA window"` 以及环形队列/TCP 缓冲配置。
- **非法物理地址访问**：在内核或用户态读取了安全世界独占的内存或寄存器（避免直接操作 `/dev/mem`）。
- **相机 IOMMU / LARB 配置错误**：检查 `dmesg` 中是否正常出现 `1e810000.iommu: bound`；若未绑定，唤醒 larb29 时会触发空指针 oops。

---

## 3. 刷机后无法启动或进入重启循环

- **AVB 校验未关闭**：如果 `vbmeta_a` 的 flags 仍为 `0`，Bootloader 会拒绝未签名镜像。请核对并按安装文档处理 `vbmeta_a`。
- **A/B 槽位镜像不一致**：UEFI 会根据 `misc` 分区中的记录选择槽位；只刷单槽容易导致旧镜像与新配置混用。请统一双槽刷写。
- **镜像体积错误**：`boot` 镜像必须严格为 64 MiB（67,108,864 字节），并包含正确的 OPDL 描述表。
- **无法进入 fastboot**：切勿执行 `fastboot reboot recovery`。若误操作导致 `misc` 被写入 `boot-recovery`，可在可用环境下清理 `misc` 的 BCB 区域（initramfs 启动阶段也会自动清理）。

---

## 4. 根文件系统挂载失败

当挂载失败时，initramfs 会在屏幕和 `/dev/ttyACM0` 串口输出错误提示，**每秒重试、最长 120 次（约 2 分钟，`OPD_ROOT_TRIES`）**，总时长由 `OPD_ROOT_TIMEOUT`（默认 300 秒）封顶；超过上限后进入 `tty0`/`ttyGS0` 救援 shell，并在超时后 `reboot -f`。可以重点检查以下几项：

- **分区标签与名称**：确认 `userdata` 分区已正确格式化并设置 `archroot` 标签（使用 `blkid` 核对）。
- **文件系统错误**：使用 `btrfs check --readonly` 排查，切勿在未备份前直接执行 `--repair`。
- **遗漏 `nodiscard` 挂载参数**：板载 UFS 不兼容标准 UNMAP/discard；若启用 `discard=async`，内核会持续打印 `critical target error ... (DISCARD)` 并拖垮 I/O。
- **多次异常断电导致回滚**：Btrfs 在非正常关机后可能发生 tree-log 回滚，重新部署近期改动过的配置文件后正常重启一次即可稳定。

---

## 5. 触控失效

NT36532 属于 TDDI 芯片，面板每次执行 `prepare` 或复位都会清空触控芯片内部的 SRAM 固件，因此必须在显示模式设置（modeset）后重新下发固件。排查步骤如下：

```bash
dmesg | grep -i nt36532
modinfo panel_novatek_nt36532 | grep parm
```

请确保 `/etc/modprobe.d/panel-novatek-nt36532.conf` 中保留了正确的 `fw_path`、`casc=1` 与 `input=1` 参数。如果此前启用过旧版独立触控服务 `opd-touch.service`，请确认它保持禁用状态，避免与合并后的面板驱动冲突。

触摸驱动只有一处现役源码：`03-display.patch` 里的 `drivers/gpu/drm/panel/opd-touch-p1.c`（合并版）。仓库里的 `kernel/drivers/touch/` 是 r215 旧副本，已停建（`Makefile` 会直接 `$(error ...)`），也**不要**再手工 `insmod` 任何来源不明的 `opd-touch-p1.ko`——两份同时加载会争抢 `spi:NVT-ts-spi` modalias 并导致触摸固件不再重载（审计 §2.4）。

---

## 6. Wi-Fi 无法连接或断流

```bash
nmcli device status
dmesg | grep -E 'mt7921|mtk_connsys|firmware running|scan done|auth'
journalctl -u opd-wifi.service -u opd-wifi-doctor.service -b
```

- **未出现 `wlan0`**：检查 `opd-wifi.service` 状态及模块加载依赖顺序。
- **扫描长时间卡住**：驱动在扫描发出 30 秒后若仍未收到完成事件，会自动取消当前扫描并在必要时触发 `mt792x_reset()` 自愈。
- **连接时认证帧无 ACK 或连上后迟迟没有 IPv4**：属于每启动一次的校准负载失校问题，详见下方小节。
- **高负载后出现 `DMA window full`**：检查是否修改了环形队列参数或 `/etc/sysctl.d/90-opd-wifi.conf` 中的内存窗口上限。

### 偶发认证失败 / 连上无 IP

冷启动后扫描正常但认证帧无 ACK（或已连上 AP 却没有 IPv4）目前有两类已知原因，先查顺序，再查校准：

1. **BT/WiFi 冷启动顺序（2026-12-02 定位，主因）**：WiFi 与蓝牙共享 connsys/A-die。若
   `btmtkbeif` 先给共享部分上电，WiFi 作为第二个 radio 走 `add_radio`，不执行
   `first_power_on` 的 `afe_sw_patch`/`afe_wbg_cal`/`subsys_pll_initial` 与完整 RF 轨上电；
   约 17% 的这类 boot 会留下“TX 进固件但发不出去”（RX 正常），换 MAC、chip_reset、
   重载模块都无效，只有重启能恢复。修复是
   `rootfs/overlay/etc/modprobe.d/zz-opd-wifi-first.conf`：
   `softdep btmtkbeif pre: mt7921soc`，让 WiFi 先 probe。60 轮 `RM_CAL=1` 矩阵 0 失败。
2. **校准负载失校**：ROM 每次启动返回的 176 KB EMI 校准负载可能“结构完整但校准值错误”，
   `05b` 校准缓存 + `opd-wifi-doctor` 负责有界自愈。

校准缓存的行为：

- 首次启动没有缓存，驱动仍会完整校准；只有在 IPv4 已就绪且 RSSI 优于 -75 dBm 的健康连接后，`opd-wifi-doctor` 才会把完整负载写入 `/lib/firmware/mediatek/mt6897/opd-wifi-cal.bin`。
- 之后启动会以 `USE_BACKUP 0x02` 让 ROM 恢复缓存，恢复失败则回退 `RECAL` 重新校准。
- 若某次启动仍失败，doctor 会删除缓存并请求重启，最多连续 2 次；用尽后不再重启，也不会无限自愈，需要人工介入。查看 `/var/log/opd-wifi-doctor.log` 可确认已重启几次、缓存是否被删除。
- **密码错误（WPA2）**：认证和关联都会完成，随后 4 次握手失败，日志出现 `Reason: 15=4WAY_HANDSHAKE_TIMEOUT`、`4-Way Handshake failed - pre-shared key may be incorrect` 或 `reason=WRONG_KEY`。doctor 会将这类证据判为凭据/配置问题，**不会**删除校准缓存或重启。
- 只有认证帧本身超时（`authentication with ... timed out`，且从未 `authenticated`/`associated`、没有 4 次握手失败或去认证日志）才按 RF/校准故障处理。
- 调试时可读取 `/sys/kernel/debug/mt7921soc/cal_cache` 查看缓存状态；注意仅比较前 4 KB（`crc4k`）无法区分好坏负载，判定的单位是完整的 176128 字节。

**抓现场**：认证失败、连上无 IP 或运行中掉线时，用
[`scripts/wifi-capture/README.md`](../scripts/wifi-capture/README.md) 的采集器做只读
取证（regulator/PMIC RC/固件队列/完整 journal），并按那里的判读区分“WiFi auth 失败”
与“内核 hang/整机复位”。完整根因与矩阵见 [`审计-代码缺陷.md`](../../审计-代码缺陷.md)
§21.7 与 [`wifi-calibration-cache.md`](wifi-calibration-cache.md)。

### connsys EMI 只读转储（`opd-wifi-dump`）

怀疑固件下载或 WiFi/BT 共享 EMI 交接有问题时，可以 dump 一段 connsys EMI：

```bash
modprobe opd-wifi-dump            # 模块在 output/modules/wifi/
dmesg | grep 'wifi-dump:'
```

模块只读 DRAM（`0x8ca00000`，12 MiB），**刻意不碰寄存器**——WF 侧断电时读寄存器会把
总线挂死。init 末尾返回 `-EINVAL`，所以 dump 完会自己卸载，不会常驻；也不需要任何参数。
源码在 [`kernel/drivers/wifi/opd-wifi-dump.c`](../kernel/drivers/wifi/opd-wifi-dump.c)。

---

## 7. 摄像头无法出流

```bash
systemctl status opd-camera.service
cam -l
dmesg | grep -E '1e810000.iommu: bound|mtk-camsv|larb:29|hi846'
```

- **只识别到单路摄像头**：前摄固定连接 CAMSV C，确认使用 r224 及以上版本的 DTB（r220/r221 已隔离，仅存隔离归档）与对应的 `cam-libcamera.sh`。
- **唤醒 `larb29` 时内核 oops**：通常是因为设备树中 `mdp` IOMMU 的 larb 列表错误包含了显示侧的 larb13/14，请换回正确的 DTB。
- **同时打开前后摄提示 `pad 0/0 busy`**：目前受限于 libcamera simple pipeline 单实例设计，不支持双摄同时出流。
- **画面整体偏绿**：缺少 `hi846.yaml` 传感器标定文件，属于软件 ISP 白平衡与色彩矩阵未标定问题，并非硬件链路故障。
- **`Kamoso` 等 Qt 多媒体应用看不到摄像头**：Qt6 的多媒体后端会跳过纯 Bayer `IO_MC` 节点或 PipeWire 视频源，请改用 `qcam`、`opd-record` 或 `/root/cam-app/`（当前 niri 桌面栈不安装 `plasma-camera`/`kamoso`）。

---

## 8. GPU 未正常工作或无频率调节

```bash
cat /sys/class/drm/renderD*/device/uevent
cat /sys/class/devfreq/*/cur_freq
journalctl -b | grep -E 'panthor|opd-gpu|GPUEB'
```

`opd-gpu-guard.sh` 会在 GPU 上电前记录尝试计数，并在 `panthor` 成功绑定并创建 render 节点后清零。如果发现重启后该计数没有清零，说明上一次 GPU 初始化失败并已由保护机制跳过，此时应先排查 `opd_gpu_pwr` 与电源/时钟日志，不要盲目反复重装或强行加载模块。

---

## 9. 音频无输出

```bash
aplay -l
wpctl status
dmesg | grep -E 'mt6897-afe|mt6368|aw88261'
```

音频链路依赖模块按顺序加载：`snd` → `snd-soc-core` → `mt6897-afe` → `mt6368` → `aw88261`（参见 `/etc/modules-load.d/opd-audio.conf`）。四颗 AW88261 功放的 I2C 地址与 TDM 时隙映射为 `0x34→3`、`0x35→0`、`0x36→2`、`0x37→1`。

**`wpctl status` 只有「虚拟输出」（auto_null）、看不到内置扬声器**：说明 PipeWire 没有会话管理器，先查 `systemctl --user status wireplumber`。2026-12-08 实例：用户单元被 mask（`~/.config/systemd/user/wireplumber.service -> /dev/null`，12-05 wireplumber 一次 libcamera 相关 SIGSEGV 后被人为 mask），内核与声卡侧其实全好。修复：`systemctl --user unmask wireplumber && systemctl --user daemon-reload && systemctl --user start wireplumber`，随后 `wpctl status` 应出现「内置音频 Speaker」。注意 root 下 `systemctl --user` 看到的是 root 的会话，要用桌面用户（`XDG_RUNTIME_DIR=/run/user/1001`）查。

**长时间播放偶尔破音/爆音**：先查 PipeWire 的 XRUN 记录与 RT 优先级。2026-12-08 实例：rtkit 未装，`journalctl -b _COMM=pipewire | grep "XRun!"` 在负载下出现 underrun（quantum 512 帧 ≈ 10.7 ms，一次即一次爆音），且 pipewire data-loop 线程跑在 SCHED_OTHER。判别命令：

```bash
journalctl -b _COMM=pipewire | grep 'XRun!'          # 有记录 = underrun 破音
ps -Lo pid,tid,cls,rtprio,comm -p "$(pgrep -x pipewire)"   # data-loop.0 应为 RR 20
systemctl status rtkit-daemon                          # 应为 active (running)
```

修复：`pacman -S rtkit && systemctl enable --now rtkit-daemon`，然后以桌面用户
`systemctl --user restart pipewire wireplumber`。注意包名是 `rtkit`（旧的
`realtime-rtkit` 已改名）。修后 data-loop.0 应为 `RR 20`（主线程仍 SCHED_OTHER 属正常），
XRUN 计数不再增长。瞬时 XRUN（<50 ms）轮询 `/proc/asound/card0/pcm0p/sub0/status`
会漏，以 journal 的 `XRun!` 计数为准。

---

## 10. 扩展坞接入供电后不充电或 USB 2.0 掉线（已修）

r235 之前，接入扩展坞后再给坞供电，平板可能不协商充电，或 `lsusb` 只剩 USB 3.0
设备。根因有两处：PPS/AVS 合同被误判成 legacy 后跑 BC1.2 抢走 D+/D-；以及坞上电
后不会主动发 PR_Swap。r236 起 `opd-dock-role` 会主动请求 `sink` 角色，9 V PD 与
两种插拔顺序都已复验。

如果仍遇到：先看 `systemctl status opd-dock-role` 与 `journalctl -u opd-dock-role`，
再确认 `cat /sys/class/typec/port0/power_role`；需要临时强制时执行
`echo sink > /sys/class/typec/port0/power_role`（坞无电时会返回 `not supported`，
属正常拒绝）。

---

## 11. 常见工具与系统环境小问题

- **主机端 SSH 提示 `/etc/ssh/ssh_config.d` 权限或属主错误**：可临时指定 `-F /dev/null` 跳过系统全局配置段。
- **`make olddefconfig` 意外把内核配置改成了 x86**：编译命令漏掉了 `ARCH=arm64 LLVM=1`。
- **设备上 `sudo` 提示 `must be owned by uid 0`**：在 root 下执行 `chmod 4755 /usr/bin/sudo` 修复 SUID 权限。
- **设备端 `pacman` 报错无法启用沙箱**：R2 起内核已启用 Landlock（`cat /sys/kernel/security/lsm` 应包含 `landlock`），正常不需要 `DisableSandbox`。若仍报错，先确认运行的是 R2 或更新的镜像；旧镜像可临时在 `/etc/pacman.conf` 中添加 `DisableSandbox`。

---

## 12. 温度读数缺失、异常降频或过热

先确认模块、温区与冷却设备：

```bash
systemctl status opd-thermal
lsmod | grep lvts
dmesg | grep -iE 'lvts|EDATA|golden'
for z in /sys/class/thermal/thermal_zone*; do echo "$z $(cat $z/type) $(cat $z/temp)"; done
for c in /sys/class/thermal/cooling_device*; do
  echo "$c $(cat $c/type) max=$(cat $c/max_state) cur=$(cat $c/cur_state)"
done
```

- **只有 `mt6375-battery`/`mt6375-charger` 两个温区**：`lvts_thermal.ko` 没装或没加载。确认当前 release 的规范路径 `/lib/modules/$(uname -r)/kernel/drivers/thermal/mediatek/lvts_thermal.ko` 存在、已从同批模块包安装并执行 `depmod "$(uname -r)"`，再用 `modinfo -k "$(uname -r)" lvts_thermal | grep vermagic` 核对 vermagic 与 `uname -r` 一致。不要把旧 `7.3.4` 目录或 `extra/thermal/` 副本混入新 release。
- **缺少 `gpu1`/`gpu2`（只剩 28 个 LVTS 温区）**：模块在 GPUEB 给 MFG 上电之前被 udev 按 modalias 自动加载，GPU 域 probe 返回 `-EIO`。`systemctl restart opd-thermal`（等价于 `modprobe -r lvts_thermal; modprobe lvts_thermal`）后应补全 30 个温区。
- **温区在但读数异常（恒定 0 或频繁 `-EAGAIN`）**：LVTS 校准依赖 bootloader 写好的 EDATA 与 golden=57，不要回写 EDATA 寄存器；`dmesg | grep -i lvts` 应能看到三个域的 probe 记录与 golden 温度。
- **空载 33–41 °C、电池约 25 °C 属正常**，不必按“过热”处理。

降频判断：

```bash
cat /sys/devices/system/cpu/cpufreq/policy{0,4,7}/scaling_max_freq
cat /sys/class/devfreq/13000000.gpu/max_freq
```

- **CPU 上限落到 2.0 GHz 等档位**：看对应 `cpu-*` 温区是否超过 75 °C，以及 `cooling_device0/1/2` 的 `cur_state` 是否非 0。passive trip 为 75/85/95 °C，`hysteresis` 2 °C；little 的 state 2/7/12、medium 6/13/20、big 7/14/21。
- **GPU 上限 1.238 GHz 等**：`cooling_device3` 的 `cur_state` 非 0，10 对应 75 °C 档；`gpu1`/`gpu2` 回落 2 °C 后 state 会下降。
- **设备没有风扇**，不存在风扇转速/风扇故障项，散热只能靠被动降频。若温度长期贴近 95 °C，先检查 `opd-sched` 是否把进程固定在最高频、或 governor 是否被改成 `performance`。
- **119 °C 是 critical trip**，会触发内核关机保护；真触发说明散热或传感器标定异常，应保留 `dmesg` 并检查温区类型与读数是否合理。

---

## 13. opd-sched 不生效或规则未命中

```bash
systemctl status opd-sched
journalctl -u opd-sched -b --no-pager | tail -50
opd-sched --config /etc/opd/sched.toml --check
opd-sched --status
cat /run/opd-sched/state.json
```

- **`--check` 退出码 2**：配置非法，错误信息带 `path:line`；服务设置 `RestartPreventExitStatus=2`，不会陷入重启循环。修正后 `systemctl reload opd-sched`（或等 inotify 自动重载）。
- **`state.json` 的 `event_source` 为 `poll`**：proc connector 不可用，守护进程按 `poll_interval`（默认 1 s）轮询，属预期降级而非故障。
- **进程没有出现在命中列表**：确认规则 `enabled=true`、匹配字段（`name`/`exe`/`cmdline`/`uid`）写对；`whitelist_only=true` 时未命中的进程不会被改动。可先用 `opd-sched --once --dry-run -v --config /etc/opd/sched.toml` 前台验证。
- **亲和性没变**：cgroup v2 可用时实际生效点在 `/sys/fs/cgroup/opd-sched/.../cpuset.cpus.effective`，`/proc/<pid>/status` 的 `Cpus_allowed_list` 应同步变化；cgroup 创建失败会回退 `sched_setaffinity`，非 root 只能改自己的进程。
- **频率没变**：per-policy 最终值是所有命中规则的交集，并受 `scaling_min_freq`/`scaling_max_freq` 的硬件范围约束；某 policy 标记 `degraded` 只表示最近一次写入失败并进入指数退避（0.5–60 s），冷却结束后会自动重试，写入成功即自动清除；服务退出时 `restore_all()` 会清掉冷却并恢复原值，不会被 degraded 阻断。
- **停掉服务后进程仍绑在某个核**：`opd-sched` 退出时会恢复自己改过的亲和性、nice 与频率，但不会覆盖其它工具（`taskset`、桌面会话等）随后写入的值；逐项对比 `Cpus_allowed_list` 与 `/run/opd-sched/state.json` 里的 `original` 字段。

---

## 14. swap / zram 状态与回滚

`opd-zram.service` 在开机时创建 zram0 并启用为优先 swap。检查：

```bash
systemctl status opd-zram
zramctl                      # 应为 4 GiB（或 RAM 75%）、algorithm=lz4
cat /proc/swaps              # /dev/zram0，priority 100
cat /sys/block/zram0/mm_stat # 压缩前后字节数、已用内存
```

- **服务 active 但没有 `/dev/zram0`**：`CONFIG_ZRAM=m` 未编入当前内核，或 `modprobe zram` 失败；看 `journalctl -u opd-zram -b`。缺 swap 不会阻塞启动，只是内存压力直接落 UFS。
- **磁盘已有 zram 配置**：若存在 `/etc/systemd/zram-generator.conf`，本 unit 会被 `ConditionPathExists` 跳过，由 zram-generator 负责；脚本也会在 `disksize` 非 0 时不改动现有设备。
- **回滚**：`systemctl mask --now opd-zram.service`（永久）或 `swapoff /dev/zram0`（本次启动）。`etc/sysctl.d/92-opd-zram.conf` 的 `vm.swappiness=100`/`vm.page-cluster=0` 可单独删除，二者与 unit 无强依赖。
- **内存吃紧时**：`vm.swappiness=100` 会让匿名页优先进入 zram 而不是丢 page cache，属 zram 的推荐值；若某些负载出现卡顿，可先降回 60 再评估。

---

## 15. 刷新率与息屏（禁止 DPMS）

默认策略是**内屏固定 60 Hz**（niri `config.kdl`），需要时手动切 120 Hz；息屏只关背光（`bl_power`），**不走 DPMS**。

```bash
opd-tabletctl status                                # 查看旋转/亮度/缩放/键盘/刷新状态（JSON）
opd-tabletctl refresh 120                           # 切 120 Hz；refresh 60 切回 60 Hz
niri msg outputs                                    # 直接查看输出当前模式与 transform
```

- **登录后仍是 120 Hz**：niri 下 60 Hz 由 `etc/opd/user-config/niri/config.kdl` 的 `output "DSI-1" { mode "2800x2000@60" }` 固化；若被 Noctalia/opd-tabletctl 改过，重启会话或 `opd-tabletctl refresh 60`。旧 KDE 脚本 `opd-display-refresh`（`kscreen-doctor`）在 niri 下不生效。
- **不要用任何 DPMS 息屏**（旧栈的 `kscreen-doctor --dpms off` / KDE `TurnOffDisplayWhenIdle`，或 niri 配置中启用 DPMS 息屏）：NT36532 是 TDDI，停 DSI 会打死触摸核并可能硬复位。息屏统一由 `opd-powerkey` 翻转 `bl_power`；`userspace/powerkey/install.sh` 已将旧 KDE 电源 profile 的该项写为 `false`。
- **为什么不做“交互时自动升 120 Hz”**：niri 没有按输入活动动态切刷新率的接口，而本机每次模式切换都会触发 panel reset 与触摸固件重载（TDDI），频繁切换的代价大于收益。因此策略固定为“默认 60 Hz，手动/按场景切 120 Hz”。

---

## 安全排查原则

- 当设备出现连续异常重启或引导循环时，应立即停止重复刷写，先通过按键组合进入 fastboot 或连接 ACM 串口定位原因。
- 在确认具备可用恢复路径（fastboot / UMS / 串口 / SSH）前，不要对 `misc` 分区执行写入操作。
- 修改 `reserved-memory`、UEFI 内存映射表或 PMIC 相关代码前，务必先验证备用的可启动镜像与回滚方案。
