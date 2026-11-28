# 硬件与分区

## 设备

| 项目 | 值 |
|---|---|
| 市场名 | OnePlus Pad (2024)；OPPO Pad 3 的双胞胎机型 |
| 型号 | OPD2407，代号 OP615AL1 |
| SoC | MediaTek MT6897（Dimensity 8350） |
| CPU | 4×Cortex-A715 + 4×Cortex-A510 |
| GPU | Mali-G615 MC6 |
| 内存 | 8 GB LPDDR5X（Linux 可见 `MemTotal ≈ 6.22 GiB`，其余是固件/secure carveout） |
| 存储 | 256 GB UFS |
| 屏幕 | 2800×2000，144 Hz 面板；当前桌面 120 Hz |
| 触摸 | Novatek NT36532（dtbo_idx=1，project 0x615a） |
| WiFi | MediaTek MT7922，驱动按 `mt7921soc` 使用（legacy CE 命令层） |
| 蓝牙 | MT7922 + BEIF HCI |
| 音频 | MT6368 codec、MT6897 AFE、4×AW88261 功放、两路麦克风 |
| 背光 | 两颗 KTZ8866，分别驱动面板左右两半（`dual=1`） |
| PMIC / 充电 | MT6375（TCPC/charger）、MT6363；原厂电量计 |
| 摄像头 | 后摄 HI846 + GT9779 VCM，前摄 HI846 |
| 手写笔 | OnePlus Pencil，BLE HID |

`MemTotal` 不是 8 GiB 是预期结果：UEFI 内存图、DT `no-map` 和内核/CMA/页表会占掉
约 1.8 GiB。不要为了凑 8 GiB 删除真实 carveout，详见工作记录 §0 第 32 条。

## 分区（UFS，Linux 下为 `/dev/sdc`）

| 分区 | 大小 | Linux 节点 | 说明 |
|---|---|---|---|
| `misc` | 512 KiB | `sdc1` | Android BCB 与 A/B `bootloader_control`；不在 fastboot 分区表 |
| `boot_a` | 64 MiB | `sdc40` | 完整 boot 镜像（UEFI + OPDL + Image + DTB） |
| `boot_b` | 64 MiB | `sdc73` | 同上 |
| `init_boot_a/b` | 8 MiB | `sdc42/75` | 不使用 |
| `vendor_boot_a/b` | 64 MiB | `sdc41/74` | 不使用 |
| `vbmeta_a/b` | 8 MiB | `sdc14/17` | `vbmeta_a` 已被 `vbmeta_b` 内容覆盖（flags=0x3） |
| `dtbo_a/b` | 8 MiB | `sdc43/79` | 不使用；DTB 放在 boot 镜像里 |
| `super` | 12.25 GB | `sdc86` | 原厂动态分区 |
| `userdata` | 约 240 GB | `sdc87` | Arch rootfs（btrfs，label `archroot`） |

分区编号在不同固件版本上可能变化，写之前用 `by-partlabel` 或 `lsblk` 核对，
不要硬编码 `/dev/sdcNN`。

## 启动链

```text
LK / ABL (stock bootloader, unlocked)
  └─ boot_a 或 boot_b
       ├─ 0x000000  Android boot v4 + gzip UEFI FD
       │             └─ Mu-Silicium UEFI (degasPkg)
       │                  ├─ UFS / GOP / 输入枚举
       │                  └─ LinuxBoot: 读当前槽的 OPDL 表
       ├─ 0x400000  OPDL (Image/DTB 偏移与长度)
       ├─ 0x800000  Linux arm64 Image（内嵌 initramfs）
       └─ 0x3400000 DTB
            └─ initramfs: 建 ACM/UMS 带内通道 → 挂 userdata → switch_root
                 └─ Arch Linux ARM + KDE Plasma
```

UEFI 从 `misc` 的 `bootloader_control` 读取 `slot_suffix`；无效时回落 `_a`，
与 LK 的行为一致。因此 **不要在只刷一个槽后期待另一个槽保持旧版本**：
两个槽都应该是同一份完整镜像。

## 关键地址与保留区

| 区域 | 地址 | 说明 |
|---|---|---|
| framebuffer | `0xf93af000 + 0x6c50000` | 本机显示 carveout |
| SMMU protpgd | `0xf7000000–0xf9200000` | secure world 页表；UEFI 不能当普通 RAM 发布 |
| wifi-emi | `0x8d700000`，20 MiB | LK 预留给 connsys 的 DMA 窗口，内核改不大 |
| VCP loader/firmware/dram | `0xbe500000 / 0xbe502000 / 0xbe700000` | 需 UEFI 阶段预载 |
| ramoops | `0x90000000` | 崩溃日志 |
| expdb | `/dev/sdc8`，128 MiB | MTK 异常日志，纯文本 |

改 DT 的 `reserved-memory` 前先读工作记录 §0 第 31 条和 §6.16；删错一块会静默冻结。

## 设备身份

UEFI 的 SMBIOS/ACPI 已从 Xiaomi 14T `degas` 改为本机：

```text
hostnamectl
  Hardware Vendor: OnePlus
  Hardware Model:  OPD2407
  Hardware Version: OP615AL1
  Firmware Version: OPD2407 UEFI

dmidecode -t 1/4/16/17/19
  Manufacturer: OnePlus
  Product Name: OnePlus Pad (OPD2407)
  CPU: MediaTek Dimensity 8350
  Maximum Capacity: 8 GiB
```

Type 16/17/19 的容量与结束地址必须和真实 8 GiB 一致；`ExpandedRam.inc` 的 17 条
RAM 描述必须和本机内存图逐值一致。改错会导致 Linux 把 secure world 的页表当普通
内存使用。
