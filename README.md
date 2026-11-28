# Linux on the OnePlus Pad (OPD2407)

> **Port status: usable as a daily Linux tablet, still experimental.**
> This repository contains the source, build scripts, device tree and rootfs
> overlay needed to boot Arch Linux ARM on the OnePlus Pad / OPPO Pad 3
> (model **OPD2407**, MediaTek **MT6897 / Dimensity 8350**).

中文说明见下方。这个项目把一台 Android 平板改造成 Arch Linux ARM + KDE Plasma：
UEFI 由 Mu-Silicium 的 `degas` 移植改写而来，内核是 Linux 7.3.4 加一组 MT6897
与 OPD2407 专用补丁，用户态是一份可复现的 rootfs 覆盖层。

**这不是一个可以随便刷的实验。** 刷机会改写 `boot_a` / `boot_b`，错误的镜像或槽位
会让设备无法启动。开始之前先完整备份原厂分区（见 [`docs/install.md`](docs/install.md)），
并确认你有一台能跑 `fastboot` 的主机。

---

## 当前可用功能

| 子系统 | 状态 |
|---|---|
| UEFI 引导 | UFS、显示、输入枚举；LinuxBoot 从当前槽读 OPDL/内核/DTB |
| 显示 | 2800×2000，120 Hz，`mediatek-drm` + panthor，KWin Wayland |
| 触摸 / 手写笔 | NT36532 多点触摸；OnePlus Pencil BLE 配对、电量、侧键 |
| 背光 | 双 KTZ8866，亮度持久化 |
| WiFi | 2.4G/5G、WPA2、DHCP，实测 654/519 Mbps；偶发认证失败（见下） |
| 蓝牙 | BLE 键鼠、A2DP 音频；HFP SCO 未验证 |
| 音频 | 四扬声器 + 两路麦克风（MT6897 AFE + MT6368 + 4×AW88261） |
| GPU | panthor + GPUEB，56 档 DVFS（443 MHz–1.4 GHz），KDE 可读负载 |
| 相机 | 前后摄单流 3264×2448@30，AF，libcamera / PipeWire / plasma-camera |
| USB-C | 坞键鼠/NVMe（source+host）；插 PD 电源时 USB2 失效 |
| 电源 | 原厂 5 V 充电、ZCV 电量计、PSCI 关机；PD 9 V / SuperVOOC 未实现 |

**已知的主要问题**

- **WiFi 偶发认证失败**：约 12% 的启动中，扫描和固件都正常，但 2.4G/5G 的 auth
  都没有 ACK，只能重启。已定位两处驱动不一致，尚未修改。
- **坞 USB2**：插上坞的 PD 电源（sink+host）后 USB2 必坏，USB3 仍可用；失败后需要拔线。
- **续航**：没有 suspend，息屏也不关屏；功耗优化只完成了 GPU DVFS。
- **相机**：颜色/白平衡未标定；两路不能同时出流；录像未验证。
- **硬件视频解码**：VDEC 已注册，但 VCP 固件需要 UEFI 阶段预载，尚未实现。

详细状态和验收证据见 [`docs/status.md`](docs/status.md)。

## 硬件

| 项目 | 值 |
|---|---|
| 设备 | OnePlus Pad (2024) / OPPO Pad 3 双胞胎机型，OPD2407，代号 OP615AL1 |
| SoC | MediaTek MT6897（Dimensity 8350），4×Cortex-A715 + 4×Cortex-A510 |
| 内存 / 存储 | 8 GB LPDDR5X / 256 GB UFS |
| 屏幕 | 2800×2000，144 Hz 面板（当前跑 120 Hz） |
| 触摸 | Novatek NT36532 |
| WiFi / 蓝牙 | MediaTek MT7922（mt7921soc）+ BEIF |
| 音频 | MT6368 codec + 4×AW88261 |
| 电池 | MT6375 PMIC + 原厂 gauge |
| 引导 | UFS，A/B 双槽；UEFI 2 MiB FD，Android boot v4 容器 |

更多分区表和硬件细节见 [`docs/hardware.md`](docs/hardware.md)。

## 仓库结构

```text
main/
├── README.md
├── LICENSE
├── docs/               硬件、安装、构建、状态、排障
├── firmware/           Mu-Silicium UEFI 的 OPD2407 平台包与补丁
│   ├── degasPkg/       Platforms/Xiaomi/degasPkg（OPD2407 修改）
│   ├── patches/        顶层 Mu 的本地补丁说明与上游版本
│   ├── source-patches/ Mu_Basecore 补丁与新文件
│   └── tools/          构建脚本
├── kernel/
│   ├── config/         Linux 7.3.4 的 OPD2407 配置
│   ├── patches/        按子系统拆分的补丁系列（01–11）
│   ├── drivers/        树外模块：相机、GPU、触摸、背光、充电
│   ├── dts/            OPD2407 DTS、DTB 生成与打包脚本
│   └── scripts/        内核构建脚本
├── initramfs/          自定义 init（带内 UMS/ACM 通道、根挂载重试）
├── rootfs/             设备 rootfs 覆盖层（systemd/udev/modprobe/脚本）
├── userspace/          手写笔应用、串口与诊断工具
├── scripts/            构建、打包、刷写脚本
└── output/             当前最终产物（镜像/模块/DTB，gitignore）
```

`output/` 只保留当前版本，历史版本在工作区外的 `归档/` 或 GitHub Releases。
大文件（boot 镜像、内核构建树、rootfs 镜像、厂商固件）不进入 git。

## 快速开始

### 0. 先读

1. [`docs/install.md`](docs/install.md) — 备份、分区、槽位、刷写与回滚。
2. [`docs/build.md`](docs/build.md) — 从源码构建 UEFI、内核、模块和 boot 镜像。
3. [`docs/troubleshooting.md`](docs/troubleshooting.md) — 已知硬约束和常见故障。

### 1. 构建内核与模块

```bash
# 需要：aarch64 交叉工具链、clang/LLVM、python3、bc、flex、bison、dtc
./scripts/build-kernel.sh /path/to/linux-7.3.4
```

脚本会复制配置、按顺序应用 `kernel/patches/*.patch`、构建 `Image` 和模块，
再把结果放到 `output/kernel/`。也可以手动执行：

```bash
make ARCH=arm64 LLVM=1 olddefconfig
make ARCH=arm64 LLVM=1 -j12 Image modules
```

### 2. 构建树外模块

```bash
./scripts/build-modules.sh /path/to/linux-7.3.4
```

覆盖相机（`mtk-camsv`、`mtk-seninf`、`gt9779`、`hi846`）、GPU（`opd_gpu_pwr`）、
背光（`opd_ktz8866_bl`）、充电（`opd_mt6375`）和触摸的旧版模块。

### 3. 打包 boot 镜像

```bash
./scripts/pack-boot.sh \
  --base  output/images/boot-r220-larb29.img \
  --image output/kernel/Image \
  --dtb   output/kernel/opd2407-r220.dtb \
  --out   output/images/boot-custom.img
```

boot 镜像布局（64 MiB）：

| 偏移 | 内容 |
|---|---|
| `0x000000` | Android boot v4 header + gzip 的 UEFI FD |
| `0x400000` | OPDL 表（记录 Image/DTB 的偏移和长度） |
| `0x800000` | arm64 `Image` |
| `0x3400000` | DTB |
| `0x4000000` | 结束 |

UEFI 从 `misc` 的 `bootloader_control` 读取当前槽，**两个槽必须刷同一份镜像**。

### 4. 构建 UEFI

见 [`firmware/README.md`](firmware/README.md)。简要流程：检出 Mu-Silicium 的
记录版本与子模块，应用 `firmware/source-patches/`，用本仓库的 `degasPkg` 覆盖
平台包，再运行 `firmware/tools/build_opd.sh control-fd`。

### 5. 刷写

```bash
# 只在已备份、已核对 sha256、设备在 fastboot 时执行
./scripts/flash-boot.sh output/images/boot-custom.img both
```

不要执行 `fastboot reboot recovery`；不要在没有带内通道时写 `misc`。详见安装文档。

## 版本与开发

- 当前基线：**r220**（2026-11-28），boot sha256 `7c030d2e…`，Image r206 `e45fc25f…`，
  DTB `efec29b2…`，UEFI FD r214 `4d2ecd02…`。
- 每个可发布版本打 tag；`output/` 里只放最新产物。
- 内核以 Linux 7.3.4 为基线，补丁系列以 `a/`、`b/` 路径可直接 `patch -p1` 应用。
- 设备特定的历史过程、根因与复现配方在仓库外的 `工作记录.md`；进度和待办在 `任务总览.md`。

## 致谢

- [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) 与 Project Mu / EDK2：
  UEFI 基础与 Xiaomi 14T `degas` 平台包。
- [OnePlusOSS](https://github.com/OnePlusOSS)：内核与内核模块源码。
- [buntOS](https://github.com/begss/buntOS) 与 Linux mainline 社区：MT6897 音频、
  显示与时钟的参考实现。
- 所有在 `归档/工作区/` 里留下过日志、补丁和结论的调试轮次。

## License

混合许可证：UEFI 部分为 BSD-2-Clause-Patent，内核补丁/驱动/脚本为 GPL-2.0-only，
详见 [`LICENSE`](LICENSE) 与各目录的 SPDX 头。
