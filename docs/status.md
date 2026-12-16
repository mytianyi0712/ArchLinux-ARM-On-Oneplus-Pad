# 硬件支持状态

> **2026-12-16 更新**：验收基线 `r254-audit-fixes`（内核 `7.3.4-r254-audit-fixes`，Image `d401fc98…`，
> 45,525,504 B；DTB `bd1b63f7…`，65,358 B；干净 boot `4663ee06…`；UEFI FD `76a9d81e…`；干净模块包
> `d1f08cc2…`，92,620,800 B）。本轮修复 RC-01～RC-19 的可发布范围项，并通过设备 a/b 双槽冷启、
> 新 UEFI `opd.boot_slot=a/b`、`opd-ota write` A→B 自动成功与手动回滚、Wi-Fi/蓝牙/GPU/相机/充电/热区验收。
> 模块与内核现在使用唯一 `kernelrelease`，换 Image 必须同批解包 `modules-7.3.4-r254-audit-fixes.tar`
> 并 `depmod 7.3.4-r254-audit-fixes`；不要混用旧 `7.3.4` 目录。r252 仍是可用回退（`2d0c5fb3…`）。
> 公开可安装版本仍为 **NO-GO**：冻结候选包已预发布，全新 rootfs 基础安装与权限门禁已复验（`scripts/install-rootfs.sh`），但桌面首次启动与故障注入矩阵尚未完成，见
> [`release-audit-2026-12-15.md`](release-audit-2026-12-15.md)。

本文档记录当前验收基线（**r254-audit-fixes**，2026-12-16：Linux 7.3.4 + r254 审计修复内核与树外模块
+ r254 DTB + r254 UEFI FD；UEFI FD `76a9d81e…`、BIOS 构建期日期）在 OPD2407 上的
各子系统支持情况、核心验证结论以及已知遗留问题。仅 `r252` 为上一版可用回退；旧库存中的 r220/r221/r223 及 r222 实验镜像因旧 init 开放未认证 root shell 已隔离，不得分发或推荐（见 [`install.md`](install.md) §3）。

## 子系统支持矩阵

| 子系统 | 当前状态 | 实测情况与说明 |
|---|---|---|
| UEFI 引导 | 可用 | 完成 UFS、GOP 显示及输入枚举；`CheckpointDxe` 从当前活动槽位读取 OPDL，并向 `/chosen/bootargs` 追加唯一 `opd.boot_slot=a/b` 供用户态确认实际运行槽；`dmidecode` 与 `hostnamectl` 硬件信息正常 |
| A/B 槽与 OTA | 可用（A↔B 实机通过；故障注入待测） | `CheckpointDxe` 递减 tries、耗尽自动换槽并注入 `opd.boot_slot`；`opd-ota` 用内核 token 确认实际运行槽，拒绝写运行槽或已有未决事务时再开新事务，写前撤销目标 `successful`、读取块设备真实容量（`blockdev --getsize64`）、写后整分区校验。`opd-slot-successful.timer` 开机 30 s 后触发健康检查，等待 `graphical.target` 与真实 `display-manager.service` 后标记成功。2026-12-16 实测从 a `opd-ota write` 到 b、b 冷启自动标记、`rollback` 回 a 均通过；两槽均 `successful=1`。实际启动的 UEFI FD 仍来自 **a 槽**，更新 UEFI 写 a 槽；掉电/坏槽/tries 耗尽自动回退和早期 panic 复位仍未验证，见 [`ota.md`](ota.md) |
| 显示输出 | 可用 | `mediatek-drm` 接管 2800×2000；默认 60 Hz（niri 配置 `output "DSI-1" { mode "2800x2000@60" }` 固化，`opd-tabletctl` 可切 120 Hz）；niri Wayland 配合 `panthor` 正常合成渲染 |
| 触摸屏 | 可用 | Novatek NT36532 多点触控正常；每次屏幕 modeset/reset 后由驱动自动重载固件 |
| 背光控制 | 可用 | 双 KTZ8866 驱动屏幕左右两半（`dual=1`），亮度分布均匀且支持开机恢复 |
| Wi-Fi | 基本可用 | 支持 2.4G/5G、WPA2 与 DHCP；单跳 4 流 iperf3 实测下行 654 Mbps / 上行 519 Mbps。校准缓存（`05b`）已合入，偶发认证无响应已收敛为“有界自愈”。2026-12-01 R3 修复运行中掉线：RX 看门狗原依赖本 SoC 恒为 0 的 `MT_MIB_SDR37`，把空闲链路误判为停摆并每 30 s 整颗复位；现改为软件 RX 计数 + 仅在等回包时检查，见 `../审计-代码缺陷.md` §21.6。WPA3-SAE/CCMP_256 的代码路径已就位，但环境里没有 WPA3 AP，尚未做实网验证（§21.11） |
| 蓝牙 | 可用 | 支持 BLE 键鼠与 A2DP 音频播放；HFP 通话麦克风（SCO 数据通路）尚待测试 |
| 音频 | 可用 | 四扬声器与双麦克风均已接通，由 PipeWire 配合 UCM 管理输出与路由 |
| GPU | 可用 | `panthor` 配合 GPUEB 正常工作，支持 56 档 OPP 调频（空闲 443 MHz，满载 1.4 GHz）；devfreq 同时作为 `cooling_device3` 参与 GPU 温区节流；LVTS 的 `gpu1`/`gpu2` 温区（`thermal_zone30`/`31`）可用于桌面显示 GPU 温度（旧 KDE/Caelestia 插件已随 KDE 桌面退役） |
| 温度传感器与热管理 | 可用 | LVTS 三域驱动 + r221 DTB：32 个温区（30 个 LVTS、`mt6375-battery`、`mt6375-charger`），16 个 CPU/DSU、12 个 SoC/MD、2 个 GPU 类型；12 个 CPU 温区与 2 个 GPU 温区为 75/85/95 °C passive + 119 °C critical（其余 DSU/SoC/MD 仅 119 °C critical），共 42 条 cooling-device 映射；`mt6375-charger` 用 TEMPJC 结温（无电芯 NTC）并带 80 °C passive + 110 °C critical trip 与 `mt6375-charger` cooling device（超温挂起主充），`mt6375-battery` 的 TEMP 同样报告 TEMPJC 保守估值；空闲轻载 33–41 °C |
| 内存与 swap | 可用 | `opd-zram.service` 开机创建 4 GiB（上限 RAM 75%）lz4 zram0、`swapon -p 100`，并设 `vm.swappiness=100`/`page-cluster=0`；实测 `swapon --show` 为 `/dev/zram0 4G PRIO 100`、`Swap 4095 MB`。模块或 `mkswap`/`swapon` 失败只记日志，不影响启动 |
| CPU 调度与亲和性 | 可用（可选启用） | `opd-sched` 守护进程按 TOML 白名单接管进程；默认 `/etc/opd/sched.toml` 全部规则 `enabled=false`，不改变任何进程 |
| 手写笔 | 可用 | OnePlus Pencil 支持 BLE 配对、电量上报及侧键通过 `uinput` 映射；依赖 `python-evdev`/`python-dbus`/`python-gobject`（`userspace/stylus/install.sh` 已检查）。充电座上 `present=1` 时笔不响应 BLE 连接，daemon 此时不空耗重连；离开充电座 (`present` 1→0) 后立即重置退避并强连。`opd-tabletctl status`/控制面板显示真实连接、充电位与电量状态 |
| 人脸解锁（前摄） | 可用但默认不启用（无活体，有门禁） | `opdface` 用 YuNet + SFace 做人脸比对（阈值 0.40，不做活体）；当前 niri 桌面栈下 PAM 接线仅生效于 `greetd`（登录界面）与 `login`（`etc/pam.d/` 内 `kde-face`/`plasmalogin` 为旧 KDE 桌面栈入口），Noctalia 会话锁屏尚未接入人脸 PAM；`sudo` 不挂人脸（见 [`face-unlock.md`](face-unlock.md)）；模块自带门禁：开机后首次解锁必须密码、每 72 小时必须重输密码（`/var/lib/opdface/<user>.auth`），记录由 session 阶段 `opdface-note-session` 写入、刷脸不刷新。2026-12-11 上机端到端：`opdface verify` 3/3 `match`（0.55/0.57/0.54），PAM `authenticate=0` 3.8 s；此前“前摄不出帧”是引擎侧相机 id 写错，非驱动问题。`opdface.service`/`opdface-fprint.service` 默认不 enable（按需启用）；CLI/PAM 不再把登录密码写入 `.secret`，D-Bus `net.reactivated.Fprint` 桥把 Claim/验证/登记/删除绑定到原连接，断线撤销。 |
| 摄像头 | 部分可用 | 前后摄均可输出 3264×2448 @ 30 fps 画面并完成自动对焦，适配 libcamera / PipeWire，用户态入口为 `qcam`、`opd-record` 与 `/root/cam-app/`（旧 KDE 桌面的 `plasma-camera`/`kamoso` 不在当前栈）；暂不支持双摄并发 |
| 传感器（IMU/ALS/霍尔/磁力计） | 可用 | `opd-sensors.ko`：BMI3xy（SCP SPI1）提供加速度/陀螺/温度，STK37660（SCP I2C3）提供环境光与 RGB，MXG4300（SCP I2C0 `0x0c`）提供三轴磁场（IIO `mxg4300`，Gauss）；MHA100KN 霍尔（GPIO 513）上报 `SW_LID`，`opd-powerkey` 负责合盖关背光、开盖亮屏；niri 桌面栈下旋转由 `opd-rotate`（`monitor-sensor` → niri output transform，受 `~/.config/opd/rotation_mode` 控制）负责，自动亮度由 `opd-autobright`（受 `~/.config/opd/autobright` 控制）负责，传感器安装矩阵见 `etc/udev/rules.d/61-opd-accel-mount-matrix.rules`（旧 KWin 的 `autoRotation`/`automaticBrightness` 配置已不再使用） |
| 闪光灯 | 可用 | `opd-flash.ko` 注册 LED flash class 与 V4L2 flash subdev：torch 24–120 mA、flash 28–1 180 mA，`flash_strobe` 700 ms 超时自动关断；GPIO16 ENF、GPIO120 ENM/PWM。本板 PWM 计数器实际跑在 32.768 kHz，period 取 100 计数（约 331 Hz），避免 1000 计数下 32 Hz 的可见闪烁。2026-12-06 修复超时 work 与 setter/remove 的 `cancel_work_sync()` 死锁（work 改 `mutex_trylock()`，状态读改 `READ_ONCE()`）；`opd-flash.ko` `d1f19db2…` 已上机，100 次 100 ms 超时 + `rmmod` 循环通过 |
| 振动 / NFC | 无硬件 | 本机生效 overlay（e01-id1）无 haptic/NFC 节点；`mt6368_vibr` 用作后摄 AF 电源，手机变体的 AW86927/SN220T 不适用 |
| USB-C 扩展坞 | 可用 | `source + host` 与 `sink + host` 两种角色下键鼠、读卡器、NVMe 均正常；先插坞再插供电时由 `opd-dock-role` 主动请求 PR_Swap 完成切换。早期“接 PD 电源后 USB 2.0 失效”经 `e5527f2` 修复并复验 |
| 充电 | 部分可用 | 原厂 5 V、直插 9 V PD 与经扩展坞 9 V PD 均实测通过；SuperVOOC 自动握手并可稳定灌流：72–78 % SOC 段 8.9–9.05 V / 2.4–2.95 A（约 26 W），83–87 % 段 8.95 V / 2.0 A（约 18 W）。**周期性掉压根因已定稿（2026-12-14）**：适配器偶发 move 头帧（rx=0x41），按厂商 move 转换回包会被双移位解码失败、适配器静默罢工；已改为普通转换回答（`opd_vooc_move_mode` 默认 1），9.2 V/2.76 A 连稳 4 分钟零掉压。P0 协调退场（`opd_vooc_exit_soc` 默认 93）亦已验收，90 % 退场后交主充、0 次掉压。残留：holding 交接 USB 整轮重枚举（P1）、约 27 % 回包未被芯片确认。官方 Android 15 OTA 项目 24922 的 DTBO、热控配置已离线解析，现场 OCP/overlay 待核，见 `../../supervooc-状态.md` §12.11–§12.16 及 `../../官方OTA-SuperVOOC取证-2026-12-13.md` |
| 电量计 | 可用 | 采用原厂 ZCV 查表、IR 内阻补偿与库仑计数，电量读数与电压匹配 |
| 关机 | 可用 | 通过 PSCI 实现完整掉电；若关机时仍插着充电线，PMIC 会按充电逻辑重新拉起开机 |
| 系统休眠（suspend） | 可用 | s2idle：睡眠前解绑 gadget UDC、halt VCP，唤醒后重载 TCM 重新放核；超过 3 分钟的睡眠依赖 `WatchdogSec=0` drop-in，否则 systemd 会在唤醒瞬间杀掉 logind/journald |
| 硬件视频解码 | 可用（H.264/HEVC/VP9；HEVC 4K；10-bit → P010） | VCP 冷启动后注册 `/dev/videoN`（节点号由 probe 顺序决定，用 `v4l2-ctl --list-devices` 查；当前 boot 为 `/dev/video3`）；ffmpeg（`h264_v4l2m2m` / `hevc_v4l2m2m` / `vp9_v4l2m2m` / VA-API）、GStreamer 与 Chromium 均能直接调用；1080p H.264 450 帧稳定；2026-12-06 修复 START `data[0]/data[1]` 顺序后，HEVC 320×240 10/10、3840×1920/2160 30 帧 3/3、VP9 320×240 3/3 均通过，无 IOMMU fault；teardown 失败自动延迟重试；2026-12-09 起 8-bit 出图与软件解码逐字节一致，10-bit（固件 `MT2R`）解码到 P010、亮度逐像素相等。更大分辨率/长片源矩阵仍待补，见 [`vcp-decode.md`](vcp-decode.md) |
| 硬件视频编码 | 可用（H.264/HEVC，≤ 4K） | `mtk-vcp-venc` 注册 `/dev/videoN`（节点号由 probe 顺序决定；当前 boot 为 `/dev/video0`）；ffmpeg `h264_v4l2m2m`/`hevc_v4l2m2m`、GStreamer `v4l2h264enc` 可调用，1080p30 30 帧 0.39 s、4K 5 帧与 H.264 High/HEVC Main 实测可解，见 [`vcp-encode.md`](vcp-encode.md) |
| 双摄同时开启 | 不支持 | 受限于 libcamera simple pipeline 的单实例限制 |

---

## 当前基线产物

下表列出当前基线版本的核心镜像及部分关键组件的 SHA256 校验值；音频、GPU、Wi-Fi 与蓝牙等其余模块的校验和请参见 [`output/SHA256SUMS`](../output/SHA256SUMS)。

| 文件 | SHA256 |
|---|---|
| `output/images/boot-r254-audit-fixes-clean-a.img`（两槽同用，64 MiB） | `4663ee06c7ff222d531cde973017529368beea28db2194dc30cf48757ed290b2` |
| `output/images/boot-r252-vcp-deps.img`（上一个可用回退） | `2d0c5fb3d4f56d87de1b66b8d79c9cfe6e40963fb92678c97ac13ec5b21570dd` |
| `output/images/SILICIUM_UEFI-opd2407-r254-audit-fixes.fd` | `76a9d81e61162a2e51a36b55d3bb0ccbe238b1ad13a8922d1b3531398f16a4d5` |
| `output/kernel/Image`（45,525,504 B） | `d401fc9860ef164e50ac9ed79c8f9e556d3fcc81d874e4a492bf60941d768f71` |
| `output/dtb/opd2407-r254-audit-fixes.dtb`（65,358 B） | `bd1b63f7bbb3f43c82753aca27078b4fa37fafc47dda60d7d349af5b4621d11e` |
| `output/modules/install/modules-7.3.4-r254-audit-fixes.tar`（92,620,800 B） | `d1f08cc2904d06bb16c534cc20dc7982b4acbbdb11aac97531a536687d005c18` |
| `output/modules/leds/opd-flash.ko` | `d1f19db2bdb28022ff75c972fab0344ac53838da14c5ed981f5b0fcccd6d8c3c` |
| `output/modules/thermal/lvts_thermal.ko` | `fe9dd2d965d3af67f11481d002728e20f20d948f308f5455e8a24a543e4a9abc` |
| `output/modules/thermal/opd_lvts_probe.ko` | `2f6710e2ea191da0a1b67e2d2decf1a5ddd375bb54f265ae51724b991548891a` |
| `output/modules/core/zram.ko` | `700231ae5c20473829a563238eb9788fbd114e589057bc6339d36482651292ea` |
| `output/modules/core/zsmalloc.ko` | `7ceb2512e57772ec9ca1d9264675118624cbe0e7afec7c561be071e7d824b42c` |
| `output/modules/gpu/opd_gpu_pwr.ko` | `1c9625ab3cf21ee4e6e57f57ff7ad969c97c228e7ea2eef1085202709a9bde3b` |
| `output/modules/core/mtk-dvfsrc.ko` | `0f22040f2975fb4bc0f77e70cd64433a9f4010543d435426e15444e1a080d935` |
| `output/modules/core/mtk-dvfsrc-regulator.ko` | `45bd0c12da382e968f500e65ce2f88e0301e76d950b341696cfd388ef43783b6` |
| `output/modules/core/icc-emi.ko` | `565448fc4703bd966756a7c38debbb82d4439b045503e1aa80ccf9890df91d87` |
| `output/modules/core/mt8196.ko` | `e6c58a188d144a2df880fdd42321175a1ab90092fc7d3b78779febe6773020b2` |
| `rootfs/overlay/root/cam-app/cam-libcamera.sh` | `a55d4b95e9b8b70de03d193f2408a4a12206b76eddf8001b5b0d6f9152604947` |

VCP/VDEC 调试模块（`vcp/`、`vaapi/`）保持不变，校验和见 [`output/SHA256SUMS`](../output/SHA256SUMS)；
危险旧 init 镜像 `boot-r220-larb29`、`boot-r221-thermal*`、`boot-r222-vcp*`、`boot-r223-iommu`、超门限的
`boot-r253-svooc-irq` 及对应 `dtb/opd2407-r220.dtb`/`r221.dtb`/`r222-vcp*.dtb`/`r253-svooc-irq.dtb`
已于 2026-12-16 移出 `output/`，归档在 `../归档/隔离-危险旧init镜像-20261216/`，不得分发或推荐（RC-01/RC-07）。

---

## 关键技术说明

在移植和调试过程中，有几项与平台特性密切相关的结论需要留意，修改对应模块时不要轻易推翻：

- **A/B 槽位选择机制**：UEFI 从 `misc` 分区的 `bootloader_control` 读取 `slot_suffix`，两槽的 `Image`/`DTB` 必须相同。实际运行的 UEFI FD 来自 **a 槽**；b 槽里的 UEFI FD 不参与启动（2026-12-06 用 BIOS 日期标记 FD 写入 b 后切 b 启动，`bios_date` 未变，tries 也未递减）。因此 b 槽只能更新内核/DTB，更新 UEFI 需要写 a 槽，且 a 槽 UEFI 损坏后没有自动恢复路径。槽位读写在 Linux 侧由 `opd-ota` 完成（`opd-ota write` / `activate` / `rollback`），控制块只有 32 字节、CRC 覆盖前 28 字节；首级 bootloader 不递减 `tries_remaining`，现在由 UEFI `CheckpointDxe` 在每次启动时递减并在耗尽后自动换槽。该逻辑已写入 a 槽并在设备上验证：b 的 tries 1→0 后再次重启，UEFI 自动切回 a，详见 [`ota.md`](ota.md)。
- **UFS 稳定性**：在接管 UFS 的 6 个门控时钟与 3 个复位信号后，冷启动首次探测已经稳定，正常启动不再需要额外 rebind。
- **8 GB 物理内存与 `MemTotal`**：按本机 43 个 mblock 重建 `reserved-memory` 并经全盘与内存压测验证后，Linux 可见内存 `MemTotal ≈ 6.22 GiB` 属于正常现象。其余部分为固件、安全世界页表与帧缓冲保留区，切勿随意删除保留节点。
- **相机 IOMMU 与 LARB 分配**：`mdp` IOMMU 的 `mediatek,larbs` 列表不能包含显示侧已占用的 larb13/14，否则会导致 component 框架拒绝绑定 `mdp` 主设备，使 larb29 的 `mmu` 指针为空并在 CAMSV C 唤醒时触发 oops。r220 的设备树已修正此配置。
- **GPU DVFS 索引方式**：GPUEB 接受的是压缩后的 OPP 索引（`0` 对应 1.4 GHz，`55` 对应 443 MHz），且 `CMD_COMMIT(8)` 虽然返回成功但实际不生效，调频必须发送 `CMD_FIX_TARGET_OPPIDX`。
- **LVTS 三域与 golden 温度**：MT6897 的 LVTS 拆成 MCU（`0x10316000`，IRQ 265）、AP（`0x10315000`，无中断）、GPU（`0x13ff0000`，IRQ 592）三个实例；efuse word0 按 32 位字节序交换后 golden=57，传感器校准 count 从 EDATA 读取——bootloader 已写好 EDATA，驱动不得回写。AP 域请求 IRQ 264 会触发 vendor reboot WA，因此其 12 个温区只用 1000 ms 轮询，其余温区 `polling-delay=0` 走中断。
- **LVTS 加载顺序**：udev 按 OF modalias 在开机早期（约 9.5 s）自动加载 `lvts_thermal`，此时 GPUEB 还没给 MFG 域上电，GPU 域 probe 返回 `-EIO`；`opd-thermal.service`（`After=opd-gpu.service`，约 10.4 s）执行 `modprobe -r lvts_thermal; modprobe lvts_thermal` 后 30 个 LVTS 温区全部注册。冷启动已复验两次，无 `-EAGAIN`、无 oops。
- **opd-sched 的接管边界**：`whitelist_only` 默认开启，只处理显式命中的进程；优先使用 cgroup v2 cpuset，失败回退 `sched_setaffinity`；per-policy 频率取所有命中规则的交集；proc connector 不可用时退化为 1 s 轮询，配置经 inotify 或 SIGHUP 热加载；退出或规则消失时恢复接管前的亲和性、nice 与频率。实测临时规则 `name="^opdspin$" cpus="0" nice=5` 后目标进程 `Cpus_allowed_list=0`、policy0 上限 1.4 GHz，SIGTERM 后恢复 `0-7`、nice 0、480000/2200000。
- **Wi-Fi DMA 窗口限制**：connsys 预留的 DMA 窗口仅有 20 MiB，因此收发环深度与 TCP 队列上限需要收敛控制，避免大流量下耗尽窗口；驱动内已加入扫描完成超时（30 s）后的取消与复位自愈逻辑。
- **触控固件重载**：面板每次 `prepare` 或复位都会清空 NT36532 内部 SRAM 固件，因此必须在每次显示模式设置（modeset）完成后由合并后的面板驱动重新下发固件。触摸驱动只有一处现役源码（`03-display.patch` 的 `drivers/gpu/drm/panel/opd-touch-p1.c`）；`kernel/drivers/touch/` 的 r215 旧副本已停建，不得加载。
- **PSCI 关机与充电唤醒**：系统的 `pm_power_off` 由 ATF PSCI 提供，并不依赖额外 PMIC 关机驱动；关机状态下只要检测到 VBUS 供电，PMIC 就会自动开机进入充电流程，这属于硬件预期行为。

---

## 已知问题与后续方向

### Wi-Fi 偶发认证失败 / 连上无 IP（2026-12-02 已定位并修复）

约 17% 的冷启动中，`wlan0`、固件状态和周边网络扫描都完全正常，但发起 2.4 GHz 或 5 GHz 连接时认证帧收不到任何 ACK。失败 boot 里同频点扫描仍能收到 beacon，`WFDMA0` head=tail（描述符已进固件），整 boot 没有 RX/TX stalled、WF restart 或 chip reset，只有重启能恢复。

根因是 **BT 与 Wi-Fi 共享 connsys/A-die 的冷启动顺序**：

- `mtk-connsys` 的 `first_power_on` 会执行 `afe_sw_patch`、`afe_wbg_cal`、`subsys_pll_initial` 等完整初始化；第二个 radio 走 `add_radio`，只做 `a_die_cfg` / `subsys_status_update` / `spi_master_cfg`。
- 正常冷启动里 `btmtkbeif` 经常先 probe 并给共享 connsys 上电，Wi-Fi 只能以第二个 radio 加入。12 轮无缓存冷启动中 2 次失败（16.7%）。
- 让 Wi-Fi 成为第一个 radio 后：BT 完全不加载 20/20、Wi-Fi 关联后再加载 BT 20/20、用模块顺序保证 Wi-Fi 先 probe 20/20，全部通过；Wi-Fi 已连上后再加载 BT 也不掉线。

修复在 `rootfs/overlay/etc/modprobe.d/zz-opd-wifi-first.conf`：

```text
softdep btmtkbeif pre: mt7921soc
```

让 kmod 先加载并 probe `mt7921soc`，Wi-Fi 走 `first_power_on`，BT 之后以 `add_radio` 加入。2026-12-02 的 20 轮 `RM_CAL=1` 冷启动矩阵全部连接成功，同次验证里 BT 上电、扫描和 Wi-Fi ping 都正常。

校准 payload、PMIC 两个 regmap 的全量寄存器、内核日志模板、RX/TX 看门狗、AP/MAC、模块重载均已排除。校准缓存（`05b-wifi-calibration-cache.patch` + `opd-wifi-doctor`）仍然保留，用于避免每次启动重复完整校准；176 KB payload 的差异属于自然方差，不是认证失败的根因。完整数据见 `../tmp/audit-fix/reports/wifi-auth-r3.md`。

### 扩展坞供电角色切换

扩展坞接入后，平板先以 `source + host` 给坞供电，键鼠、读卡器和 NVMe 正常工作。如果此时才把充电器插进坞的供电口，坞的 PD 控制器不会主动发 PR_Swap、也不改变 CC 终结，tcpm 收不到任何事件，平板就一直不充电；反过来先给坞供电再插坞则正常。

`rootfs/overlay/root/opd-dock-role.sh` 现在会在这个状态下发 `echo sink > power_role`：前 6 次失败保持 10 s 一次，之后退到 30 s、60 s，角色变化或成功接管即清零。坞没电时约 25 ms 内回 Reject，VBUS 不动、设备不掉线；坞一上电就接受，平板转为 sink 并开始充电。

r236 上按失败顺序复验通过（2026-12-04）：坞不带电接入并枚举完成后插上坞供电，下一次轮询触发 PR_Swap，约 2 s 内完成 9 V/2 A 合同，实测 8.79 V / 1.09 A，USB2 hub、鼠标、`1a86:8095` hub、读卡器与 USB3 hub + NVMe 全部在线。PR_Swap 后 tcpm 会做一次 Hard Reset 重新协商，期间出现过一次 `ERROR_RECOVERY`，随后自行恢复。坞掉电时会主动断开 CC，脚本随之回到 source 继续轮询。

旧版本的 `tcpc_dump`/`usbsw_clear` 路径在 r235 重建后失效（属性挂到 MFD 子设备 `mt6375-charger.0.auto`），脚本已改为先探平台设备、再回退 i2c `5-0034`。早期“接 PD 电源后 USB 2.0 失效”的根因是 PPS/AVS 合同被误判成 legacy、跑 BC1.2 抢走 D+/D-，`e5527f2` 修复后复验正常。

### 人脸解锁的安全边界

前摄是普通 RGB 传感器，明确不做活体检测（2026-12-11 决定：活体要把认证拉长数秒，与“快速解锁”冲突）：打印照片、屏幕照片、本人视频都能骗过它，只能当作免输密码的便利入口，不能替代强认证。风险由三条硬约束压住：

- `sudo` 不再接受人脸，提权必须输密码；
- 开机后第一次解锁必须是密码：`pam_face` 比对 `/var/lib/opdface/<user>.auth` 里的 `boot_id`，与本次启动不符就返回 `PAM_IGNORE` 落回密码栈；
- 每 72 小时（`max_age=259200`）必须重新输入一次密码；记录由 session 阶段的 `opdface-note-session` 写入，人脸成功时不刷新。

`/var/lib/opdface/<user>.secret` 里存的是明文登录口令（root 0600），只在 PAM 栈里有人消费 `PAM_AUTHTOK` 时才有用；当前 sudo 与锁屏栈都不消费它，可以删掉。

PAM 栈保留了 `pam_unix` 兜底：人脸失败、超时或引擎不可用时仍可输入密码。认证有硬超时：`pam_face` 的 socket 读超时为 `timeout+8` 秒，引擎侧每个请求还有 `SIGALRM` 截止（`timeout+6`）与相机熔断（连续两次开流失败后 60 秒内直接返回“无相机”），所以引擎卡死不会把锁屏卡住。上机实测：相机故障时首次请求 5.8 s 返回、第二次 216 ms、之后 10 ms。

前摄“不出帧”已定位并修复（2026-12-11），根因在用户态，不在 `mtk-camsv`/`hi846`：① `opdface._dt_camera_name()` 拼出 `/soc/i2c@11cc1000/camera@21`，而 libcamera 给平台设备的相机 id 是 `/base/soc/i2c@11cc1000/camera@21`（`opd-record` 一直是对的），`libcamerasrc camera-name=` 因此报 `Could not find a camera named ...`，人脸链从未真正打开前摄；② 引擎关流直接 `set_state(NULL)`，libcamera 0.7.2 在 `PipelineHandler::stop()` 撞 `assertion "data->queuedRequests_.empty()"` 并 SIGABRT，崩溃残留在流状态会让随后几次开流报 `start: still no frame after re-arm, returning -EIO`（`err irq status 0x00000200` 每帧一次），这才是当时看到的 CAMSV 报错。修法：相机 id 改为枚举 `cam -l` 按设备树后缀匹配；关流先发 EOS 把在途请求排空再 `set_state(NULL)`。复测：`cam -c1` 在 3264×2448 / 1632×1224 / 1280×720 各 10/10 出帧，`gst-launch-1.0 libcamerasrc ... ! fakesink` 正常退出，`opdface verify` 3/3 `match`，临时 PAM 服务 `authenticate=0`（3.8 s）。遗留：`hi846 probe` 的 `External clock freq should be 25000000, not 24000000` 是上游单点告警，厂商 DTS 同为 24 MHz，出帧正常，不修；`Unable to set format on pad 0/0: Invalid argument` 是 libcamera 枚举时试 640×480（4 lane 无该模式）留下的噪声，只打一次。

### 系统休眠（suspend）与功耗管理

系统挂起默认可用。`mtu3` 的真正问题是「有 gadget 绑定时 IP sleep 握手返回 `-EBUSY`」，所以 `opd-usb-sleep.service` 在 `sleep.target` 之前把 configfs gadget 的 UDC 解绑、唤醒后再绑回，硬件看门狗复位那条路就不会再走到。VCP 在挂起前主动 halt 核并关时钟，唤醒后重载 TCM、重新放核，硬解随之恢复（`工作记录.md` §71/§72）。

还有一条容易忽略的坑：s2idle 不冻结 `CLOCK_MONOTONIC`（`kernel/power/suspend.c` 对 `PM_SUSPEND_TO_IDLE` 直接走 `s2idle_loop()`，跳过 `syscore_suspend()`），任何超过 3 分钟的睡眠都会让 systemd 认为 logind/journald 卡死并在唤醒瞬间 SIGABRT 掉它们，桌面随即失去 DRM master。`rootfs` 覆盖层给 systemd 自带的 `logind`/`journald`/`udevd`/`timesyncd`/`localed`/`hostnamed` 加了 `WatchdogSec=0` 的 drop-in（systemd issue #9538 的通行做法），OPD2407 自己的服务不受影响。`logind` 的 `IdleAction` 仍为 `ignore`，自动睡眠交给 `opd-powerkey`。

功耗优化目前完成了 GPU DVFS 与 LVTS 热节流（75/85/95 °C 依次压低 CPU 三簇与 GPU 上限）、GPU runtime 下电（MFG 供电域随 panthor 静默关断）、空闲关背光（`opd-powerkey` 的 `bl_power` 路径，**不使用 DPMS**，因为停 DSI 会打死 TDDI 触摸核）、默认 60 Hz 刷新率（首次登录由 `opd-display-refresh` 一次性设定，可手动切 120 Hz）以及 4 GiB lz4 zram swap（`opd-zram.service`）。s2idle 已打通；剩下的功耗缺口是 CPU 深 idle、DVFSRC 消费端与媒体 IP 电源域常开。深 idle 在 2026-12-06 用 vendor 小核参数（`local-timer-stop`、`min-residency-us=1890`）复测，8 个 CPU 的 `state1/usage` 仍为 0、`state1/rejected` 短时间涨到 13.8–31.5 万，确认固件仍拒绝 PSCI `CPU_SUSPEND(0x00010000)`；需要 SILICIUM UEFI/ATF 实现 powerdown 或移植 MTK LPM，内核 DT/governor 不是瓶颈。测试后已回滚 a 槽，b 槽恢复原 r238。DVFSRC 的 MT6897 provider 已按 vendor MT6983 寄存器/OPP 接入 mainline（patch 18，`CONFIG_MTK_DVFSRC=m`，`modules/core/mtk-dvfsrc.ko`），provider/regulator 与 VENC 使用的 ICC `emi` 默认启用；当前由 DTS 的 `mediatek,dvfsrc-start-delay-ms = <15000>` 在启动 15 s 后发 `START`；此时 display CRTC 与 VENC 消费者已注册，无该属性时仍保持 INIT-only。b 槽 INIT-only 实测 `DRAM type 0, 42 OPPs`、`vbuck6 775000 uV`，运行稳定；regulator 子节点也已接入（patch 19，`CONFIG_REGULATOR_MTK_DVFSRC=m`，`modules/core/mtk-dvfsrc-regulator.ko`），电压表为 `575/600/650/725/750/800 mV`；b 槽测试 DTB 同时启用 provider 和 regulator 后，`dvfsrc-vcore` 成功注册并读回 `575000 uV`，运行稳定。ICC provider 也已接入（patch 20，`CONFIG_INTERCONNECT_MTK=y`/`_DVFSRC_EMI=m`/`_MT8196=m`，`modules/core/icc-emi.ko` 与 `mt8196.ko`）；MT6897 暂时复用 mt8196 的 EMI 拓扑和 ID，vendor `mt6873-emi` 的 ID 不同，接 vendor consumer 时要先映射。b 槽测试 DTB 同时启用 provider、regulator 和 `emi` 后，`1c00f000.dvfsrc:emi` 成功绑定，运行稳定。随后做了单 consumer 试验：测试 DTB 把 VENC 的 `dvfsrc-vcore-supply` 从固定 rail 改到新 regulator；VENC 先 `-EPROBE_DEFER`，加载 provider/regulator 后重新 probe 并注册 `/dev/video3`，H.264 720p/1080p 编码 `rc=0`，无复位；临时 `pr_info` 与 1080p60 复测确认：VENC 在编码期间请求 `725000 uV`（OPP3），编码结束后 `venc_vote_idle()` 把请求释放到 0（575000），所以编码后读回的 575000 是 idle 状态，不是请求丢失。请求路径正常；720p/1080p 的选档符合 `venc_dvfs_freq()`/`dvfs_scale_pct=250` 的计算。临时打印已删除。2026-12-06 晚已把生产 DTS 的 VENC 迁到新 regulator：`dvfsrc@1c00f000` 与 `dvfsrc-vcore` 默认 `okay`，VENC 的 `dvfsrc-vcore-supply` 指向新 regulator；b 槽默认 DTB（65,495 B）启动后 provider/regulator 自动加载，VENC 注册为 `/dev/video2`，1080p60 编码 `rc=0`、无复位。`opd-vcp-up.sh` 也显式在 VENC 前 `modprobe mtk-dvfsrc`/`mtk-dvfsrc-regulator`。ICC `emi` 节点在源 DTS 中已默认 `okay`，VENC 增加 `interconnects = <&emi 12 &emi 0>` / `interconnect-names = "venc-ddr"`；b 槽用 1080p60 实测时 `interconnect_summary` 的 VENC 节点为 avg 186624 kBps、peak 279936 kBps，编码结束回 0，`rc=0` 且无复位。生产 VENC 模块更新为 `e35712da…`。2026-12-06 22:37 a 槽刷入 `r242-display-icc` 后验证：BIOS `12/06/2026`，provider/regulator/ICC/VENC 自动加载，1080p60 编码 `rc=0`，编码中 ICC VENC 节点 avg 186624/peak 279936 kBps，编码结束回 0；tries 7→6 后手动 mark-successful，a/b 均 successful。`r243-dvfsrc-start` 发布 DTB 为 65,495 B，已包含 display/VENC 两个 ICC consumer 和 15 s 延迟 START；源树 DTB 同为 65,495 B（距 65,536 B 上限 41 B）。2026-12-06 23:50 a 槽刷入 r243-dvfsrc-start 后，启动 15 s 时打印 `DVFSRC START sent after delayed work`，display/VENC ICC 与 1080p60 编码正常，运行稳定、无复位；r243 已上机。

### 硬件视频解码（VCP / VDEC）

H.264 硬件解码已可被常用软件直接调用：VCP 固件冷启动后发出 `READY_1`，`remoteproc0` 为 `running`，`mtk_vcp_vdec` 注册一个 `/dev/videoN`（stateful M2M；节点号由 probe 顺序决定，当前 boot 为 `/dev/video3`）。ffmpeg `-c:v h264_v4l2m2m` 与 `-hwaccel vaapi`（经 libva-v4l2 桥）、GStreamer `v4l2h264dec`、Chromium 158 的 V4L2 后端都能选中该单元；1080p H.264 实测 450 帧无解码错误，Chromium `chrome://media-internals` 显示 `kVideoDecoderName = V4L2VideoDecoder`。驱动侧的关键修复是三处 vendor ABI 对齐（消息 ID、VSI 布局、CAPTURE 尺寸判定）以及三处客户端契约（profile/level 控制、`ENUM_FRAMESIZES` 步长 2、首个 header 必发 `SOURCE_CHANGE`）。调用方式、部署文件与验证命令见 [`vcp-decode.md`](vcp-decode.md)，VCP 冷启动与 UEFI 侧结论见 [`vcp-preload.md`](vcp-preload.md)。

2026-12-06 增加了 teardown 延迟重试：`vdec_release()` 发现 `session_stop()` 失败后 1 s 调度 `recover_work`，之后每 10 s 重试同一个 retained ctx；成功后释放 ctx/DMA，`ctx_list` 清空，suspend 不再被永久挡住。`vdec_remove()` 先置 `stopping` 并 `cancel_delayed_work_sync()`。单路 320×240/1080p 解码、两路并发解码、VENC+VDEC 并发回归通过；旧 r238 日志里 118 s 的 `decoder shutdown uncertain; retaining session and DMA` 仍是触发条件，暂时无法人为复现，永久坏固件仍会拒绝 suspend。同轮还修掉了首次解码后 `mtk_vcp_vdec` 的 `refcnt` 停在 1 的问题：`opd-vcp.service` 在启动时把 VCP 启动并保持，`mtk_vcp_shutdown()` 只减少 VDEC 的 boot 引用，`mtk_vcp_is_offline()` 因此为假，旧代码据此跳过 `hw_stop()`，把 `hw->pm_ref` 和模块引用留了下来；现在改为按“最后一个 VDEC 会话”（`ctx_list` 单元素）调用 `hw_stop()`，不再依赖 VCP 是否 offline。验证：单路、两路解码后 `refcnt` 均为 0，`modprobe -r mtk_vcp_vdec`/重新加载成功。

2026-12-06 已修复 H.265 首帧失败与 4K 不出帧：根因是 START 消息把 `data[0]`（固件按已用长度解释）写成缓冲区容量、`data[1]`（容量）写成实际长度，HEVC 固件从 64 KiB 缓冲区读满 64 KiB，越过末尾触发 IOMMU fault 后 `-110`。交换为 `data[0]=bytes`、`data[1]=capacity` 后，HEVC 320×240 10/10、3840×1920/2160 30 帧 3/3、VP9 320×240 3/3 均 `rc=0`，无 fault；更大分辨率、长片源与 VP9 Profile 2/10-bit 仍待回归。编码侧已由 `mtk-vcp-venc` 接通（H.264/HEVC；节点号同样由 probe 顺序决定，见 [`vcp-encode.md`](vcp-encode.md)）。HEVC/VP9 的 profile 控制默认不注册（`experimental_profiles=1` 才打开），避免浏览器在未完整回归的规格上自动选硬解。

### 摄像头画质与驱动加固

- **色彩偏绿（2026-12-07 复核）**：不是只缺 `hi846.yaml`。把 postmarketOS `libcamera-ipa` 里的 `hi846.yaml` 放到 `/usr/share/libcamera/ipa/simple/` 后，IPA 能加载文件，但 v0.7.2 报 `Failed to create camera sensor helper for hi846`，抓图全黑；移除文件、回到 `uncalibrated.yaml` 后恢复出图。需要先给 libcamera 补 `CameraSensorHelperHi846`（增益模型可参考内核 `HI846_ANAL_GAIN_MIN/MAX/STEP = 0/240/8`，black level 4096），重建 `ipa_soft_simple.so` 后再评估 tuning；postmarketOS 文件里的 CCM 是从 imx355 复制的，也不能直接当 hi846 标定。
- **双摄并发**：受限于 libcamera simple pipeline 单实例设计，同时打开两路会返回 `-EBUSY`。
- **录像**：`opd-record`（`libcamerasrc` → x264 → MP4，软编）已实测 1080p30 连续录制，文件可被 `ffprobe`/播放器正常读取；需要 `gst-plugins-ugly` 提供 `x264enc`，没有时自动退回 MPEG-4。桌面相机应用（旧 KDE 桌面下的 `plasma-camera` 与 `kamoso`）走 `pipewiresrc`，节点帧率问题的修复见下方条目；软件 ISP 与软件编码的实际吞吐目前仍在每秒数帧到十余帧，流畅度属于后续性能问题。硬件编码已可选：`v4l2h264enc` / `hevc_v4l2m2m` 直接调用 VENC 的 `/dev/videoN`（节点号由 probe 顺序决定，当前 boot 为 `/dev/video0`，用 `v4l2-ctl --list-devices` 查；见 [`vcp-encode.md`](vcp-encode.md)），`opd-record` 仍默认软编以免与解码会话争用 VCP。
- **CAMSV A（larb14）**：当前 DTB（r254 沿用 r250 结构）不实例化 `camsv@1a100000`，前摄固定走 CAMSV C/larb29；`larb14` 保持 `suspended`。2026-12-06 用 kexec 加载 live FDT 测试 DTB（A 启用与 A `disabled` 探针各一次），`kexec_file` 日志显示 DTB 已装入（如 `0xad900000`），但每次都在进入用户态前复位，设备随后回到正常 r238；未写 boot 分区，也未取得 A 的运行证据。历史 r217/r218 的“larb14 写回不前进”既未在 r238 复现，也未被新的证据否定。2026-12-02 §21.13 的“CAMSV_A 不出帧已证伪”实际测的是 `1a101000`（B）和 `1a102000`（C），没有 `1a100000`（A），只覆盖前摄绕行 C 的路径。
- **SMI 空指针防护**：`mtk_smi_larb_config_port_gen2_general()` 已合入 `larb->mmu == NULL` 防护（`08-iommu-memory.patch`，打印 `larb-%d has no iommu: port config skipped` 并跳过端口配置）。
- **间歇开流硬复位（防护已上，继续观察）**：2026-12-04 17:17 一次 `s_stream(1)` 时整机复位，日志停在 `front sensor format` 之后、`route[after-stream]` 之前，无 pstore 记录；同 boot 此前每次停流都是 `seninf off ret=0`，连续开/关 70 次（含背光切换）未复现。`16-camera-hi846-stream-guard.patch` 增加两处防护：若驱动仍认为传感器在流中，先写 standby 再继续；`0x0034` 调试读改为只在 `dump_regs` 时执行（这块板子流中读寄存器会挂死 SoC）。新增 `trace_stream` 模块参数打印 `set_stream`/`power_on`/流启动各阶段。崩溃取证已落到镜像：`91-opd-debug.conf` 设 `panic=10`、hardlockup/softlockup panic，硬挂会主动 panic 并把 ramoops 落盘。2026-12-06 打开 `trace_stream=1` 与 `dmesg -n 8` 后先跑 100 次、再跑 400 次全分辨率单帧抓拍（累计 500 次，含此前 70 次共 570 次），全部 `rc=0`，无复位；每次 trace 都完整走完 `power_on` → `stream on done` → `route[after-stream]`。`opdface` 实际使用的 1280×720 libcamerasrc 路径也跑了 100 次（100/100 正常退出，无复位）；随后 20 次冷启动矩阵（每次重启后 2 次开流）全部正常退出，无复位。矩阵里 `trace_stream` 实际没生效：`hi846` 是在 `opdface` 打开相机时才加载，脚本写参数时模块还没到，下一轮要把 `options hi846 trace_stream=1` 放进 modprobe.d 再做更长矩阵。取证前发现设备根文件系统没有安装仓库里的 `opd-crash-report.service`（overlay 有、设备没有），已补装并 `enable`，20 次重启均正常导出到 `/var/log/opd-crash/`（expdb 摘要为空，说明没有 watchdog 复位记录）。
- **对比度 AF 采样（已修）**：`camsv_af_metric()` 曾在完成中断里每两帧对整帧做一次 `dma_sync_single_for_cpu()` 再抽样。libcamera/kamoso 传入的是导入的 dma-buf，其 sg 地址属于导出方的映射，`iommu_dma_sync_single_for_cpu()` 会把它当作本域 IOVA 换算出未映射的物理地址，在 `dcache_inval_poc_nosync()` 里直接 oops（ramoops：`mtk_camsv_done_irq → __dma_sync_single_for_cpu → dcache_inval_poc_nosync`，地址 `ffff0000b6800000`）；同一个整帧同步也让 kamoso 的录像视频分支只写出 1–2 个 Theora 包。现在中断里只对驱动自己分配的 `VB2_MEMORY_MMAP` 缓冲采样（dma-contig 是 coherent，不需要手工同步），导入缓冲跳过，对焦交给应用。实测同一 camerabin 管线在 640×480 下录像从 2 帧恢复到 182 帧 / 6.07 s，AF 保持开启且无 panic。
- **零帧启动（已加自愈）**：另有一次 boot 里 CAMSV 只报 `err irq status 0x00000200`（TAG1 OVRUN）、从不产生 pass1-done，vb2 一直等不到 buffer，相机看起来“坏了”，要等下一次关闭或重启才恢复。`mtk-camsv` 的 `start_streaming()` 现在等首帧 `first_frame_ms`（默认 500 ms，可运行时改）：超时就 `hw_stop()` + 重新编程 + 再 arm 一次；仍然没有帧则返回 `-EIO`，让用户态重试，而不是无限等 DQBUF。正常开流首帧在 `hw_vf_on` 的 150 ms 等待内就到达，不会触发重试。
- **kamoso / camerabin 录像（已修）**：节点由 `pipewire-libcamera` 提供（WirePlumber 关闭 v4l2 监控），它原先不声明帧率、默认尺寸写死 640x480，`camerabin` 因此把编码器 caps fixate 到 `1/2147483647`，只写出一个视频包；同时 `camerabin` 启动录制时会重连 PipeWire 流，造成开头约 2 秒空洞。现在三处补丁：①节点只报 1632x1224（唯一的全画幅模式，2x2 binning）与 24 fps，其他尺寸由客户端缩放；②`pipewiresrc` 在当前 caps 仍满足新约束时跳过重连；③`camerabin` 默认改为 Matroska + H.264（x264enc ultrafast/zerolatency）+ Vorbis，不再重置源 caps。默认输出 1920x1080、16:9、30 fps，`video-capture-caps` 可设 1280x720、2560x1440 等档位；采集始终用 1632x1224 全画幅源，上下裁剪与缩放都在 GStreamer 内完成，降分辨率不裁画面。实测 kamoso 8 秒 211 帧、1920x1080、最大帧间隔 34 ms、按下录制即开始，无空洞；720p 与 2K 同步验证可用（2K 由 1632 源放大）。`v4l2h264enc` 在本驱动上取不到 buffer，已用环境变量降级，camerabin 选 `x264enc`。构建见 `scripts/build-pipewire-libcamera.sh` 与 `scripts/build-gst-camerabin.sh`，细节见 [`camera-recording.md`](camera-recording.md)。节点同时提供 1632x1224（默认）与 3260x2448（8 MP 原生，传感器 3264 列减去 debayer 的 2 像素边界），经 camerabin 实测 3260x2448 H.264 可录；直接请求 3264x2448 会因 caps 不匹配失败。高分辨率快速录制仍可用 `opd-record`（1080p30）。

### PD 9 V 快充与私有协议

9 V PD 已可用：DT 的 sink PDO 加了 9 V/2 A（`0x2d0c8`），`mt6375_probe()` 在初始化时写入 14.5 V 输入 OVP，直插与原厂 9 V 充电器实测 8.8 V / 1.76 A。经扩展坞供电同样到 9 V：坞本身对上游只报自己的 Source PDO，平板按 sink PDO 选 9 V 档，实测 8.5 V / 1.78 A。

早期 `tcpm.c` 有一条板级 quirk `usb_partner_5v`（带 USB_COMM 位的数据设备压 5 V），依据是 bring-up 时 9 V 会掉坞的下游 5 V 电。2026-12-04 复测后该依据不成立（9 V 下 hub、鼠标、读卡器、NVMe 全部在线），r236 起默认关闭，保留 `usb_partner_5v=1` 作为旧坞回退开关。

SuperVOOC 私有协议已实现：`opd-sc8547a.c` 走 DPDM 帧协议驱动 SC8547A 电荷泵，`opd-mt6375.c` 提供快充接管期间的暂停/恢复投票。2026-12-13 自动进入 SVOOC 后可稳定灌流（8.9–9.05 V / 2.4–2.95 A；83 % 以上 8.95 V / 2.0 A），同时修复 allow 位序、`0xa8` 首帧误判、停放电压轨、`disable_pump` 提前返回导致主充永久挂起，以及默认死区把适配器稳压点判成 LOW 的问题。2026-12-14 定稿周期性掉压根因：适配器偶发 move 头帧（rx=0x41），按厂商 move 转换回包被双移位解码失败、适配器静默罢工（此前误判为高 SOC 收摊，已由帧 trace 与 0/51 续连统计推翻）；改为普通转换回答 move 帧（`opd_vooc_move_mode` 默认 1）后 9.2 V/2.76 A 连稳 4 分钟零 holding。P0 协调退场（`opd_vooc_exit_soc` 默认 93，含三条 stalled 判据的 `!vooc_retired` 保护）亦已验收：90 % 从满功率协调退场、交主充、0 次掉压。残留 holding 交接 USB 整轮重枚举（P1）与约 27 % 回包未确认。开机自动接管由 `rootfs/overlay/etc/modprobe.d/opd-sc8547a.conf` 打开。官方 Android 15 OTA 已给出项目 24922 的 SC8547A DTBO 参数和 SVOOC 温控表，但实际 overlay、OCP 寄存器值仍需现场日志核对，见 `../../supervooc-状态.md` §12.11–§12.16 和 `../../官方OTA-SuperVOOC取证-2026-12-13.md`。

---

## 基础回归检查

每次更新 `boot` 镜像或关键内核模块后，建议在设备上运行以下检查确认各主要子系统状态正常：

```bash
/root/opd-boot-check.sh          # 检查 GPU、Wi-Fi、蓝牙、相机、DRM、触摸、音频与背光
systemctl --failed               # 确认无异常失败的 systemd 服务
systemctl status opd-thermal opd-sched   # 热管理 30 个温区、调度守护进程状态
dmesg -l err,crit,alert          # 查看本次启动的内核错误日志
dmesg | grep lvts                # 三个域 probe 结果（GPU 域在 reload 后才成功）
```
