# 硬件规格与分区布局

本文档介绍 OnePlus Pad（OPD2407）的硬件配置、UFS 分区布局、镜像启动链路以及关键保留内存区域。

## 硬件配置

| 组件 | 规格与驱动说明 |
|---|---|
| 市场型号 | OnePlus Pad (2024)，与 OPPO Pad 3 为同平台双胞胎机型 |
| 内部型号 / 代号 | `OPD2407` / `OP615AL1`（注：部分原厂设备树字符串写为 `OnePlus Pad 3 (OPD2407)`，请以市场命名为准） |
| SoC | MediaTek MT6897（天玑 8350），4× Cortex-A715 + 4× Cortex-A510 |
| GPU | Mali-G615 MC6（`panthor` + GPUEB） |
| 内存 | 8 GB LPDDR5X（Linux 可见 `MemTotal ≈ 6.22 GiB`，其余为固件与安全保留区） |
| 存储 | 256 GB UFS |
| 屏幕面板 | 2800×2000，144 Hz 物理面板（默认 60 Hz，可在系统设置切 120 Hz） |
| 触控芯片 | Novatek NT36532（`dtbo_idx=1`，project ID `0x615a`） |
| Wi-Fi | MediaTek MT7922（沿用 `mt7921soc` 驱动与 legacy CE 命令层） |
| 蓝牙 | MT7922 + BEIF HCI |
| 音频 | MT6368 编解码器、MT6897 AFE、4× AW88261 功放、双麦克风 |
| 背光 | 双 KTZ8866 芯片，分别控制屏幕左右两个区域（`dual=1`） |
| 电源管理与充电 | MT6375（TCPC / 充电）、MT6363、原厂电量计 |
| 温度传感器 | MT6897 LVTS 三域（MCU / AP / GPU，共 30 路）+ MT6375 TEMPJC 结温区（`mt6375-charger`，80 °C passive/110 °C critical trip；电池 NTC 未接，电池温度用此估值）；r221 起由 `lvts_thermal` 接入 thermal 框架 |
| 摄像头 | 后置 HI846 + GT9779 对焦马达；前置 HI846 |
| 闪光灯 | `flashlights_dunhuang` + `flash@0`（vendor overlay `fragment@70`，含 enable/flash/PWM 引脚）；Linux 驱动与主 DTS 尚未移植 |
| 传感器 | 加速度计/陀螺仪 BMI3xy（SCP SPI1，pin 54–57，芯片 ID 0x41 变体）、色温/ALS STK37660（SCP I2C3 `0x48`，本机未贴 TCS3408 `0x39`）、霍尔开关 MHA100KN（GPIO 513，`SW_LID`）、磁力计 MXG4300（SCP I2C0 `0x0c`，芯片 ID `0x0043`）；四颗均由 `opd-sensors.ko` 接入，详见 [`sensors.md`](sensors.md) |
| 触觉 / NFC | **本机无振动马达、无 NFC**：生效 overlay（`dtbo_idx=1`，e01-id1）无 haptic/NFC 节点，`mt6368_vibr` 被用作后摄 AF 电源；手机变体 overlay 里的 AW86927/SN220T 不适用于本机 |
| 手写笔 | OnePlus Pencil（BLE HID） |

### 为什么 Linux 只显示约 6.22 GiB 内存？

8 GB 物理内存中，UEFI 内存映射表、设备树 `no-map` 保留区（包括帧缓冲、安全世界页表、调制解调器与无线固件窗口等）以及内核页表/CMA 会占用约 1.8 GiB。这些区域大多属于真实硬件或安全世界（TrustZone / Secure World）的独占范围，不能为了凑齐 8 GiB 而随意删除设备树中的 `reserved-memory` 节点，否则极易导致系统静默卡死或触发 IOMMU 错误。

---

## UFS 分区布局

在 Linux 下，板载 UFS 主存储通常映射为 `/dev/sdc`。不同版本原厂固件的分区号可能存在差异，操作块设备前务必通过 `/dev/disk/by-partlabel/` 或 `lsblk -o NAME,PARTLABEL,SIZE` 核实，切勿硬编码 `/dev/sdcNN`。

| 分区名 | 容量 | 常见节点 | 用途与移植处理方式 |
|---|---|---|---|
| `misc` | 512 KiB | `sdc1` | 存放 Android BCB 与 A/B `bootloader_control`（未暴露在 fastboot 分区表中） |
| `boot_a` | 64 MiB | `sdc40` | 完整启动镜像（UEFI + OPDL + Kernel Image + DTB） |
| `boot_b` | 64 MiB | `sdc73` | 同上，需与 `boot_a` 保持一致 |
| `init_boot_a/b` | 8 MiB | `sdc42` / `sdc75` | 保持原厂内容，Linux 启动不使用 |
| `vendor_boot_a/b` | 64 MiB | `sdc41` / `sdc74` | 保持原厂内容，Linux 启动不使用 |
| `vbmeta_a/b` | 8 MiB | `sdc14` / `sdc17` | 首次安装需关闭 AVB 校验（将 `vbmeta_b` 的 flags=`0x3` 内容刷入 `vbmeta_a`） |
| `dtbo_a/b` | 8 MiB | `sdc43` / `sdc79` | 保持原厂内容；Linux 使用打包在 `boot` 镜像中的 DTB |
| `super` | 12.25 GB | `sdc86` | 原厂 Android 动态分区 |
| `userdata` | 约 240 GB | `sdc87` | 格式化为 Btrfs（label `archroot`），用作 Arch Linux ARM 根文件系统 |

---

## 启动链路

```text
LK / ABL（原厂已解锁的 Bootloader）
  └─ 读取当前活动槽位 boot_a 或 boot_b（64 MiB 镜像）
       ├─ 0x0000000  Android Boot v4 头部 + gzip 压缩的 UEFI FD
       │               └─ Mu-Silicium UEFI (degasPkg)
       │                    ├─ 初始化 UFS / GOP 显示 / 基础输入
       │                    └─ LinuxBoot：读取当前槽位的 OPDL 表
       ├─ 0x0700000  OPDL 描述表（记录 Image 与 DTB 的偏移和大小）
       ├─ 0x0800000  ARM64 Linux Image（内嵌 initramfs）
       └─ 0x3400000  DTB（设备树）
            └─ initramfs：拉起 USB ACM 串口与 UMS → 挂载 userdata → switch_root
                 └─ Arch Linux ARM + niri-tablet 26.04 + Noctalia（旧栈 KDE Plasma 已退役，见 docs/desktop.md）
```

UEFI 在启动时会读取 `misc` 分区中的 `bootloader_control.slot_suffix`（若字段无效则回落到 `_a`，与原厂 LK 逻辑一致）。两槽的 `Image`/`DTB` 必须保持一致，避免切槽后版本错配；但 r221/r224-audit 起的两个 boot 变体各自保留槽位原有的 UEFI FD（`*-a.img` / `*.img`），因此不能用单个文件 `both` 覆盖两槽。

---

## 关键物理地址与保留区

以下地址与本机硬件及安全固件绑定，调整设备树 `reserved-memory` 或 UEFI 内存映射前请务必核对：

| 区域 | 物理地址 / 大小 | 说明 |
|---|---|---|
| Framebuffer | `0xf93af000` + `0x6c50000` | 显示帧缓冲保留区 |
| SMMU `protpgd` | `0xf7000000 – 0xf9200000` | 安全世界页表区域；UEFI 绝不能将其作为普通 RAM 上报给操作系统 |
| `wifi-emi` | `0x8d700000`（20 MiB） | LK 为 connsys 预留的 DMA 窗口，内核无法自行扩容 |
| VCP 保留区 | `0xbe500000` / `0xbe502000` / `0xbe700000` | 分别为 VCP loader、固件与 DRAM 区（位于 `0xbe300000` 保留段内），需由 UEFI 预加载 |
| `ramoops` | `0x90000000`（`0xe0000`） | 内核崩溃日志（pstore）保留区 |
| `expdb` | `/dev/sdc8`（128 MiB） | MediaTek 平台异常日志分区，内含看门狗复位与 LASTPC 文本记录 |

---

## UEFI 硬件身份（SMBIOS / ACPI）

本仓库中的 UEFI 已经将原 `degas`（Xiaomi 14T）的设备识别信息替换为 OPD2407 的真实硬件信息，同时修正了 8 GiB 内存上限与物理地址范围（`ExpandedRam.inc` 共描述 17 段常规内存，总计 7671 MiB）。启动后在系统内执行查询应得到如下结果：

```text
$ hostnamectl
  Hardware Vendor: OnePlus
  Hardware Model:  OPD2407
  Hardware Version: OP615AL1
  Firmware Version: OnePlus Pad (OPD2407) UEFI

$ dmidecode -t 1,4,16,17,19
  Manufacturer: OnePlus
  Product Name: OnePlus Pad (OPD2407)
  Version: MediaTek Dimensity 8350
  Maximum Capacity: 8 GiB
```

SMBIOS Type 16/17/19 的容量上限和扩展结束地址（`0x23fffffff`）必须与真实 8 GiB 物理内存布局保持一致；如果错误放大到 12 GiB，会导致操作系统越界访问安全世界页表并引发立即卡死。
