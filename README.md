# Linux on OnePlus Pad (OPD2407)

为 **OnePlus Pad / OPPO Pad 3**（型号 `OPD2407`，MediaTek MT6897 / 天玑 8350）提供基于 Mu-Silicium UEFI 与 Linux 7.3.4 的主线化内核移植、设备树、引导打包脚本及 Arch Linux ARM 系统配置。

目前平板已经可以作为日常桌面设备使用（Arch Linux ARM + niri-tablet 26.04 + Noctalia，fcitx5 拼音与 wvkbd 屏幕键盘，桌面栈说明见 [`docs/desktop.md`](docs/desktop.md)），显示、触控、Wi-Fi、蓝牙、四扬声器、GPU 加速、手写笔与前后摄像头均可工作，但部分硬件特性仍在完善中，整体仍属于实验性移植。

> **刷机风险提示**
>
> 该设备的 Bootloader 不支持 `fastboot boot` 临时启动，所有测试均需直接刷写 `boot_a` / `boot_b` 分区。错误的镜像或槽位操作可能导致设备无法启动。
> 在进行任何刷机操作前，请务必先完整备份原厂分区（参见 [`docs/install.md`](docs/install.md)），并确认手头有一台可正常使用 `fastboot` 的电脑。
> 日常内核/DTB 更新可用系统内的 `opd-ota` 写非活动槽并切换，见 [`docs/ota.md`](docs/ota.md)；r254 起 `opd-ota` 用 `opd.boot_slot=a/b` 确认实际运行槽，写后校验、重启后由定时器做健康检查并标记成功。UEFI `CheckpointDxe` 已实现 tries 递减、耗尽自动换槽和槽位 token。实际 UEFI FD 始终来自 a 槽；b 槽试写新 FD 不生效，更新 UEFI 必须写 a 槽。r254 已在本机 a/b 双槽实测冷启、`opd-ota write` A→B 自动成功和手动 `rollback` B→A；掉电/坏槽/tries 耗尽故障矩阵尚未验证。公开安装仍为 NO-GO，见 [`docs/release-audit-2026-12-15.md`](docs/release-audit-2026-12-15.md)。

---

## 功能支持概览

| 子系统 | 状态 | 说明 |
|---|---|---|
| UEFI 引导 | 可用 | 基于 Mu-Silicium `degas` 平台包适配 OPD2407，支持 UFS、GOP 显示、输入枚举与 A/B 槽位识别 |
| 显示输出 | 可用 | `mediatek-drm` 接管 2800×2000；默认 60 Hz（niri 配置 `output "DSI-1" { mode "2800x2000@60" }` 固化，`opd-tabletctl` 可切 120 Hz），配合 `panthor` 运行 niri Wayland |
| 触摸与手写笔 | 可用 | Novatek NT36532 多点触控；支持 OnePlus Pencil 蓝牙配对、电量读取与侧键映射 |
| 背光控制 | 可用 | 双 KTZ8866 驱动屏幕左右分区，支持重启后亮度持久化 |
| Wi-Fi | 基本可用 | 支持 2.4 GHz / 5 GHz、WPA2 与 DHCP，实测单跳速率可达 654 / 519 Mbps；冷启动顺序修复已合入（`softdep btmtkbeif pre: mt7921soc`，60 轮 0 失败），校准缓存保留为兜底；WPA3-SAE 等尚未实网验证（见下文已知问题） |
| 蓝牙 | 可用 | 支持 BLE 键鼠与 A2DP 音频输出；HFP 通话麦克风（SCO）尚未验证 |
| 音频 | 可用 | MT6897 AFE + MT6368 编解码器 + 四颗 AW88261 功放，支持四扬声器与双麦克风 |
| GPU | 可用 | `panthor` 配合 GPUEB 固件实现 56 档 DVFS 调频（443 MHz – 1.4 GHz）；其 devfreq 同时注册为冷却设备 `devfreq-13000000.gpu`，由 GPU 温区按档限频 |
| 温度传感器与热管理 | 可用 | MT6897 LVTS 三域（MCU / AP / GPU）共 30 个温区，叠加 `mt6375-battery` 后共 31 个；CPU 三簇 12 路与 GPU 2 路为 75 / 85 / 95 °C passive + 119 °C critical，DSU/SoC/MD 仅 critical；CPU 三簇与 GPU 按档降频（见下文“温度与调度”） |
| 内存与 swap | 可用 | `opd-zram.service` 建 4 GiB（上限 RAM 75%）lz4 zram0 并设为优先 swap，内存压力不再直接写 UFS；失败不阻塞启动 |
| CPU 调度与亲和性 | 可选 | `opd-sched` 按 TOML 白名单绑定 CPU 簇、设置 per-policy 频率范围 / governor / nice / ioprio / sched 策略，默认配置不接管任何进程 |
| 摄像头 | 部分可用 | 前后摄均可在 libcamera / PipeWire / `qcam`、`opd-record` 与 `/root/cam-app/` 中以 3264×2448 @ 30 fps 出流并支持自动对焦；色彩尚待标定，暂不支持双摄同时开启 |
| USB-C 与扩展坞 | 可用 | source + host 与 sink + host 两种角色下键鼠、读卡器、NVMe 均正常；先插坞后接供电时由 `opd-dock-role` 主动请求 PR_Swap，自动切到坞供电 |
| 电池与充电 | 部分可用 | 原厂 5 V、直插 9 V PD 与经扩展坞 9 V PD 均已实测通过；SuperVOOC 自动握手并可稳定灌流：72–78 % SOC 段为 8.9–9.05 V / 2.4–2.95 A（约 26 W），83–87 % 段为 8.95 V / 2.0 A（约 18 W），容量稳步上升。此前“8 V 无电流”已定位为 2:1 泵输出低于电池电压，以及默认死区把适配器稳压点判成 LOW 后一路逼高到自身上限。**周期性掉压根因已定稿（2026-12-14）**：适配器偶发 move 头帧（rx=0x41，正常帧右移一位），按厂商 move 转换回包会被双移位解码失败、适配器静默罢工，表现为每几十秒掉压；已改为普通转换回答 move 帧（`opd_vooc_move_mode` 默认 1），9.2 V/2.76 A 连稳 4 分钟零掉压。P0 协调退场（`opd_vooc_exit_soc` 默认 93）亦已上机验收，90 % 退场后交主充、0 次掉压。尚未解决：holding 交接时 USB 仍整轮重枚举（P1）、约 27 % 回包未被芯片确认、move 转换对 VOOC2/VOOC3 适配器未实测。开机自动接管由 `rootfs/overlay/etc/modprobe.d/opd-sc8547a.conf` 打开；现场 overlay/OCP 与断连根因见 `../supervooc-状态.md` §12.11–§12.16 及 `../官方OTA-SuperVOOC取证-2026-12-13.md` |
| 硬件视频解码 | 可用（H.264/HEVC/VP9；HEVC 4K） | VCP 冷启动后注册 `/dev/videoN`（节点号由 probe 顺序决定，用 `v4l2-ctl --list-devices` 查）；ffmpeg、GStreamer 与 Chromium 均可调用；2026-12-06 修复 HEVC 首帧/4K 的 START 参数顺序后，HEVC 320×240 10/10、3840×1920/2160 30 帧 3/3、VP9 320×240 3/3 通过；2026-12-09 修回属性表双键（`layout.debug 1` + `layout.mode 0`）后出图与软件解码**逐字节一致**（320×240 与 1080p High+B 帧的 Y/UV 均 PSNR=inf），Chromium 播 4K 画面正常；2026-12-09 另加入 10-bit（固件 `MT2R` 布局）支持：H.264 High 10 解码到 P010，亮度与软件解码逐像素相等、色度差 ≤3；teardown 失败自动重试，最后会话关闭时释放 PM 引用。注意 3840×2160 的 H.264 在 ffmpeg 下受客户端 capture buffer 数量限制会报 `can't request capture buffers`（HEVC 4K 不受影响） |
| 硬件视频编码 | 可用（H.264/HEVC ≤ 4K） | `mtk-vcp-venc` 注册 `/dev/videoN`（V4L2 M2M，节点号同样由 probe 顺序决定），ffmpeg 与 GStreamer 可调用 |
| 闪光灯 | 可用 | `opd-flash.ko` 接 LED flash class 与 V4L2 flash，torch/flash 可用，700 ms 超时自动关断 |
| A/B 槽与 OTA | 可用（A↔B 实机通过；故障注入待测） | `opd-ota` 用内核命令行 `opd.boot_slot=a/b` 确认运行槽，拒绝写运行槽或已有未决事务；写前撤销目标 `successful`，校验块设备真实容量和完整镜像，重启后由 `opd-slot-successful.timer` 等待图形目标与显示管理器后标记成功。`CheckpointDxe` 递减 tries、耗尽后自动换槽，并追加槽位 token。实测 r254 从 a `opd-ota write` 到 b 自动成功、`rollback` 回 a 均正常；实际 UEFI FD 来自 **a 槽**，更新 UEFI 写 a 槽。掉电/坏槽/tries 耗尽故障注入仍未验证 |

### 当前主要已知问题

- **Wi-Fi 偶发认证失败 / 连上无 IP**：根因是 BT 与 Wi-Fi 共享 connsys/A-die 的冷启动交错，而不是 EMI 校准负载。2026-12-02 已用 `softdep btmtkbeif pre: mt7921soc` 让 Wi-Fi 先走 `first_power_on`，软依赖组与三组矩阵共 60 轮 0 失败。`05b` 的校准缓存保留为兜底：健康启动后保存完整负载，后续启动用 `USE_BACKUP 0x02` 恢复、失败回退 `RECAL`；`opd-wifi-doctor` 在失败时删除缓存并最多连续重启 2 次。详见 [`docs/status.md`](docs/status.md) 与 [`docs/wifi-calibration-cache.md`](docs/wifi-calibration-cache.md)。
- **休眠与续航优化**：s2idle 已默认可用（含 mtu3/VCP 的挂起与唤醒恢复）；解码会话未关闭时会拒绝挂起，总线径失败可能保留会话直到重启。深 idle 仍依赖 UEFI PSCI 的 CPU_SUSPEND powerdown；DVFSRC 的 MT6897 provider、VCORE regulator 与 EMI interconnect provider 已接入（INIT-only）；生产 VENC 已改用新的 `dvfsrc-vcore` regulator，1080p60 编码通过，VENC 已通过 EMI ICC provider 报 `venc-ddr` 带宽（1080p60 实测 avg 186624/peak 279936 kBps），`START` 仍待后续。
- **相机画质与多路并发**：缺少 `hi846.yaml` 标定配置，软件 ISP 没有 CCM，成像偏色；受限于 libcamera simple pipeline 单实例机制，前后摄暂不能同时开启。录像可用 `opd-record`（软件 ISP + x264）；相机开流偶有整机复位/零帧，已加 standby 防护与首帧重 arm，2026-12-06 累计 640 次开流与 20 次冷启动矩阵未再复现，根因仍在观察。
- **硬件视频编解码规格**：H.264 解码到 1080p、编码到 4K；HEVC 解码 320×240 与 3840×2160 已通过，VP9 320×240 已通过；更大分辨率、长片源与 VP9 Profile 2/10-bit 仍待回归，详见 [`docs/vcp-decode.md`](docs/vcp-decode.md)。

更详细的模块验证记录与基线数据请见 [`docs/status.md`](docs/status.md)。

---

## 硬件规格

| 项目 | 规格 |
|---|---|
| 设备型号 | OnePlus Pad (2024) / OPPO Pad 3（`OPD2407`，开发代号 `OP615AL1`） |
| SoC | MediaTek MT6897（天玑 8350），4× Cortex-A715 + 4× Cortex-A510 |
| GPU | Mali-G615 MC6 |
| 内存 / 存储 | 8 GB LPDDR5X / 256 GB UFS |
| 屏幕 | 2800×2000，144 Hz 面板（默认 60 Hz，可切 120 Hz） |
| 触控芯片 | Novatek NT36532 |
| 无线模块 | MediaTek MT7922（使用 `mt7921soc` 驱动配合 legacy CE 命令层）+ BEIF 蓝牙 |
| 音频芯片 | MT6368 编解码器 + 4× AW88261 功放 |
| 电源管理 | MT6375 + MT6363 PMIC，原厂电量计 |
| 引导方式 | UFS A/B 双槽位；2 MiB UEFI FD + Android Boot v4 镜像容器 |

更多分区布局与内存保留区说明见 [`docs/hardware.md`](docs/hardware.md)。

---

## 仓库目录说明

```text
.
├── docs/               硬件规格、安装刷写、编译构建、支持状态与故障排查文档
├── firmware/           基于 Mu-Silicium 的 UEFI 平台包（degasPkg）、补丁与构建工具
│   ├── degasPkg/       针对 OPD2407 修改的 UEFI 平台包
│   ├── patches/        上游 Mu-Silicium 补丁元数据与基线说明
│   ├── source-patches/ Mu_Basecore 本地补丁与新增头文件
│   └── tools/          UEFI 构建与镜像辅助脚本
├── kernel/
│   ├── config/         Linux 7.3.4 配置文件
│   ├── patches/        按子系统拆分的内核补丁系列（01–23）
│   ├── drivers/        树外内核模块（相机、GPU、背光、充电、LVTS 探针；touch/ 为停用留档）
│   └── dts/            OPD2407 设备树、DTB 生成脚本与 OPDL 打包工具
├── initramfs/          基于静态 busybox 的内嵌 init 脚本
├── rootfs/             Arch Linux ARM 系统配置覆盖层（systemd、udev、modprobe 等）
├── userspace/          手写笔守护进程/配置工具与主机侧诊断脚本
├── scripts/            备份、内核编译、模块编译、打包与刷写脚本
├── output/             当前基线的预编译产物（镜像/模块本身已加入 .gitignore）
├── Makefile            常用构建与校验快捷入口
└── LICENSE             多许可证说明
```

`output/` 目录仅用于存放当前基线的本地产物及校验文件；体积较大的二进制镜像、内核源码树、rootfs 镜像和厂商固件均不纳入 Git 追踪。

---

## 快速开始

开始操作前，建议按顺序阅读以下文档：

1. [`docs/install.md`](docs/install.md) — 分区备份、A/B 槽位机制、刷写步骤与回滚至 Android 的方法。
2. [`docs/build.md`](docs/build.md) — 从源码编译 UEFI、Linux 内核、树外模块并打包 boot 镜像。
3. [`docs/desktop.md`](docs/desktop.md) — 桌面栈总览：greeter → niri 会话、手势、旋转/自动亮度、屏幕键盘与输入法、已知限制。
4. [`docs/troubleshooting.md`](docs/troubleshooting.md) — 启动异常与各子系统常见故障的排查方法。

### 1. 构建内核与 DTB

准备一份干净的 Linux 7.3.4 源码树及交叉编译依赖（`aarch64-linux-gnu-binutils`、`clang`/`lld`/`llvm`、`dtc`、`python3`、`bc`、`flex`、`bison` 等），然后执行：

```bash
./scripts/build-kernel.sh /path/to/linux-7.3.4
# 或通过 Makefile：
make kernel KDIR=/path/to/linux-7.3.4
```

脚本会先由 `initramfs/` 重建 `build/arch-initramfs.cpio`（并校验归档内 `init` 与源码一致，不改写已发布的 `output/arch-initramfs.cpio`），再复制配置文件、按 `scripts/patch-order.txt` 的显式顺序打入 `kernel/patches/` 下的全部补丁（当前 25 个：01–24 加 `05b`；不能用 glob 排序）、编译 `Image` 与内树模块，并重新生成 DTB：`Image` 输出到 `output/kernel/`，DTB 输出到 `output/dtb/opd2407-<RELEASE>.dtb`（`RELEASE` 取自 `scripts/release.txt`，当前 `r254-audit-fixes`，可用第二个参数或 `RELEASE=` 指定）。脚本把本次 release 写入唯一 `CONFIG_LOCALVERSION`（当前内核 `7.3.4-r254-audit-fixes`），并自动生成同批模块树；`kernel/Image` 与 DTB 会写回 `output/SHA256SUMS`（若重建旧版，请用 `RELEASE=` 显式传名，不要改 `release.txt`）。

发布前建议跑一次干净树验证：

```bash
make check-patches TREE=/path/to/clean-7.3.4   # 按 patch-order.txt 回放全部补丁
make check                                     # 校验 SHA256SUMS 与补丁序列
```

### 2. 构建树外驱动模块

```bash
./scripts/build-modules.sh /path/to/linux-7.3.4
# 或通过 Makefile：
make modules KDIR=/path/to/linux-7.3.4
```

这会编译相机链路（`mtk-camsv`、`mtk-seninf`、`gt9779`）、GPU 上电（`opd_gpu_pwr`）、背光（`opd_ktz8866_bl`）、充电管理（`opd_mt6375`）、离散传感器（`opd-sensors`）与 LVTS 探针（`opd_lvts_probe`）等树外模块。目录缺失会直接报错（临时跳过用 `--lenient`），构建前会清掉旧 `.ko`，构建后逐个校验存在性与 `vermagic`。旧的 `kernel/drivers/touch/` 已停建，触摸驱动随 `03-display.patch` 走面板驱动。

`build-modules.sh` 默认会生成以唯一 `kernelrelease` 命名的干净安装包 `output/modules/install/modules-7.3.4-<RELEASE>.tar`：内树模块（含 LVTS、zram/zsmalloc、VCP/VDEC）走 `modules_install`，声明的树外模块放入 `extra/<分类>/`，并运行 `scripts/check-modules-package.py` 门禁（拒绝旧 `7.3.4/extra` 残留重名遮蔽）。安装时解到 `/` 后 `depmod "$(uname -r)"`；不要手工复制 `output/modules/*/*.ko`。LVTS 基于补丁 `12-thermal-dvfs.patch`，必须与目标内核同源（当前 `vermagic` 为 `7.3.4-<RELEASE>`）。

### 3. 打包 boot 镜像

```bash
./scripts/pack-boot.sh \
  --base  output/images/boot-r254-audit-fixes-clean-a.img \
  --image output/kernel/Image \
  --dtb   output/dtb/opd2407-r254-audit-fixes.dtb \
  --out   output/images/boot-custom.img
```

打包只替换 `Image` 与 `DTB`，`base` 镜像中保留的 UEFI FD 原样带入；完整镜像只有一个统一文件，不再分 `-a`/`-b` 内核变体，两槽写同一个文件即可；实际启动的 UEFI FD 仍只来自 a 槽。

64 MiB `boot` 镜像采用如下固定布局：

| 偏移地址 | 内容 |
|---|---|
| `0x000000` | Android Boot v4 头部 + gzip 压缩的 UEFI FD |
| `0x700000` | OPDL 描述表（记录内核 `Image` 与 `DTB` 的偏移及长度） |
| `0x800000` | ARM64 Linux `Image`（内嵌 initramfs） |
| `0x3400000` | 设备树二进制文件（DTB） |
| `0x4000000` | 镜像末尾（总长 64 MiB） |

UEFI 会在启动时从 `misc` 分区的 `bootloader_control` 读取当前活动槽位，因此**两槽必须写入同一份内核与 DTB 载荷**。boot 镜像已统一为单一文件（r252 起），不再维护按槽位的 MD5/变体；但实际启动的 UEFI FD 仍来自 **a 槽**，b 槽里的 FD 不参与启动，更新 UEFI 必须写 a 槽。若两槽都要换成含新 UEFI FD 的完整镜像，可分别写非活动槽并重启（见 [`docs/install.md`](docs/install.md) 与 [`docs/ota.md`](docs/ota.md)）。

### 4. 构建 UEFI（可选）

如果只是更换内核或设备树，通常直接复用现有 `boot` 镜像中的 UEFI 即可，无需重新编译。如需修改 UEFI，请参考 [`firmware/README.md`](firmware/README.md)。

### 5. 安装热管理与调度组件

```bash
# LVTS 已包含在唯一 kernelrelease 的干净安装包里（规范路径 kernel/drivers/thermal/mediatek/lvts_thermal.ko）
rel="$(uname -r)"
tar -xf "output/modules/install/modules-$rel.tar" -C /
depmod "$rel"

install -Dm644 rootfs/overlay/etc/systemd/system/opd-thermal.service \
    /etc/systemd/system/opd-thermal.service
systemctl daemon-reload
systemctl enable --now opd-thermal.service

# CPU 亲和性/调频守护进程（Python 3.11+，无编译步骤）
./userspace/opd-sched/install.sh
```

`opd-thermal.service` 必须排在 `opd-gpu.service` 之后：udev 会按 OF modalias 在开机早期自动加载 `lvts_thermal`，此时 GPUEB 还没给 MFG 域上电，GPU 域 probe 会返回 `-EIO`；服务用 `modprobe -r` + `modprobe` 重新加载，让 30 个 LVTS 温区全部注册。

### 6. 刷写到设备

在确认已完成原厂分区备份、校验过镜像 SHA256，且设备已进入 `fastboot` 模式后执行：

```bash
./scripts/flash-boot.sh output/images/boot-r254-audit-fixes-clean-a.img b   # 当前 a 运行
fastboot reboot
./scripts/flash-boot.sh output/images/boot-r254-audit-fixes-clean-a.img a
```

> **注意**：请勿执行 `fastboot reboot recovery`，也不要在没有串口或 UMS 等应急通道的情况下直接改写 `misc` 分区。具体原因请参见 [`docs/install.md`](docs/install.md)。

---

## 温度与调度

- **热管理**：`kernel/patches/12-thermal-dvfs.patch` 扩展 `drivers/thermal/mediatek/lvts_thermal.c`，接入 MT6897 LVTS 的 MCU（`0x10316000`）、AP（`0x10315000`）、GPU（`0x13ff0000`）三个域；`kernel/dts/patch-dts.py` 在 DTB 中生成 30 个温区、42 条 cooling-device 映射。AP 域只轮询（避开 IRQ 264 的 vendor reboot 问题），MCU/GPU 走中断；GPU 域需要 GPUEB 上电后重新加载模块。
- **调度**：`userspace/opd-sched/` 提供基于 TOML 白名单的守护进程，可绑定 CPU 簇、收紧 per-policy `scaling_min/max_freq`、切换 governor，并设置 nice / ioprio / sched 策略；只接管显式命中的进程，退出时恢复原值。
- 温区清单、trip 与实测降频数据见 [`docs/status.md`](docs/status.md) 与 [`docs/freq-tables.md`](docs/freq-tables.md)；配置语法、CLI 与 cgroup 行为见 [`userspace/opd-sched/README.md`](userspace/opd-sched/README.md)。

---

## 当前版本基线

- **基线版本**：`r254-audit-fixes`（2026-12-16：Linux `7.3.4-r254-audit-fixes`；修复发布审计 RC-01～RC-19 的可发布范围项，含 UEFI 槽位 token 与 OTA 事务/健康门禁、唯一 release 模块包、驱动回收与相机/GPU/充电修复、USB 睡眠钩子和人脸桥授权；开发候选已完成本机 a/b 双槽验收；冻结候选包已预发布；公开安装仍待新 rootfs 复验与故障矩阵）
- **boot 镜像**：`output/images/boot-r254-audit-fixes-clean-a.img`（`4663ee06…`，64 MiB，两槽同文件；r252 `boot-r252-vcp-deps.img` = `2d0c5fb3…` 仍是上一版可用回退）
- **内核 Image**：`output/kernel/Image`（`d401fc98…`，45,525,504 B）
- **设备树 DTB**：`output/dtb/opd2407-r254-audit-fixes.dtb`（`bd1b63f7…`，65,358 B）
- **模块安装包**：`output/modules/install/modules-7.3.4-r254-audit-fixes.tar`（`d1f08cc2…`，92,620,800 B，唯一 release，内树 + 树外模块，换 Image 必须同批）
- **UEFI FD**：`output/images/SILICIUM_UEFI-opd2407-r254-audit-fixes.fd`（`76a9d81e…`，2,097,152 B）
- **回滚基线**：仅 `r252`（上一版可用回退，仍需按 `docs/install.md` §3 用 `scripts/check-boot-init.py` 核对内嵌 init）；旧库存中 `r220`/`r221`/`r223` 及 r222 实验镜像使用未认证 root shell 的旧 init，已隔离，不得分发或推荐
- **审计修复**：2026-12-15/16 全量审计与 r254 实机验收见 [`docs/release-audit-2026-12-15.md`](docs/release-audit-2026-12-15.md)（RC-01～RC-19）；旧 R2/R3 记录见 `审计-代码缺陷.md` §21；闪光灯死锁见 §22.10；A/B 自动回滚见 §22.18

基线细节与逐项校验值见 [`output/README.md`](output/README.md) 与 [`docs/status.md`](docs/status.md)。

`output/SHA256SUMS` 覆盖全量产物；`make check` 会校验整份清单、断言 `kernel/Image`/当次 DTB/`lvts_thermal.ko` 都已入清单，并先跑一遍 `check-patches`。

发布前还需要一次干净树验证（详见 [`docs/build.md`](docs/build.md) §7）：

```bash
make check-patches TREE=/path/to/clean-7.3.4
make kernel KDIR=/path/to/clean-7.3.4 && make modules KDIR=/path/to/clean-7.3.4 && make check
```

---

## 致谢

- [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) 与 Project Mu / EDK2：提供 MT6897 UEFI 基础框架及 Xiaomi 14T（`degas`）平台包。
- [OnePlusOSS](https://github.com/OnePlusOSS)：公开的设备内核及模块源码参考。
- [buntOS](https://github.com/begss/buntOS) 与 Linux Mainline 社区：提供 MT6897 音频、显示与时钟子系统的参考实现。

## 许可证

本仓库按目录采用混合开源许可证：UEFI 固件相关代码遵循 **BSD-2-Clause-Patent**，内核补丁、驱动及构建脚本遵循 **GPL-2.0-only**，文档采用 **CC BY-SA 4.0**。详情请参阅 [`LICENSE`](LICENSE) 及各文件头部的 SPDX 声明。
