# Linux 内核（7.3.4）

本目录包含用于 OPD2407 的 Linux 7.3.4 内核配置文件、按子系统拆分的主线化补丁系列、树外内核模块源码，以及设备树与启动镜像打包工具。

## 目录结构

```text
kernel/
├── config/
│   └── opd2407-7.3.4.config    OPD2407 完整内核配置
├── patches/                    按子系统拆分的补丁系列（01–24，Wi-Fi 校准缓存另为 `05b`，共 25 个）
│   ├── 01-arch-arm64.patch
│   ├── 02-clk.patch
│   ├── 03-display.patch
│   ├── 04-media-camera.patch
│   ├── 05-net-wireless.patch
│   ├── 05b-wifi-calibration-cache.patch
│   ├── 06-bluetooth.patch
│   ├── 07-audio.patch
│   ├── 08-iommu-memory.patch
│   ├── 09-include.patch
│   ├── 10-docs.patch
│   ├── 11-drivers-other.patch
│   ├── 12-thermal-dvfs.patch   MT6897 LVTS 三域热传感器
│   ├── 13-rtc-pm-relax.patch   RTC 唤醒闹钟后的 pm_relax
│   ├── 14-spmi-mt6897.patch    MT6897 PMIF/SPMI
│   ├── 15-spmi-keys-irq.patch  mtk-spmi-keys 的中断模式
│   ├── 16-camera-hi846-stream-guard.patch
│   ├── 17-venc-frontend.patch  VCP VENC 前端
│   ├── 18-dvfsrc-mt6897.patch  DVFSRC 主体
│   ├── 19-dvfsrc-regulator-mt6897.patch
│   ├── 20-interconnect-mt6897.patch
│   ├── 21-venc-icc-consumer.patch
│   ├── 22-display-icc-consumer.patch
│   ├── 23-dvfsrc-delayed-start.patch
│   └── 24-dvfsrc-vote-start-panic.patch
├── drivers/                    树外模块源码
│   ├── camera/                 mtk-camsv、mtk-seninf、gt9779（hi846 在树内编译）
│   ├── gpu/                    opd_gpu_pwr（MFG 时钟与 GPUEB 电源管理）
│   ├── backlight/              opd-ktz8866-bl（双路 KTZ8866 背光）
│   ├── charger/                opd-mt6375（MT6375 充电与电量计）
│   └── touch/                  早期独立的 opd-touch-p1（现已由面板驱动接管，仅留档）
└── dts/
    ├── base/opd2407-r215.dts   冻结基线设备树源码
    ├── patch-dts.py            生成双摄及 r220 IOMMU 修复后的 DTS/DTB
    ├── opd2407-frontrear.dts   当前生成的设备树源码
    └── mk-boot.py              将 Image 与 DTB 封装进 64 MiB OPDL 镜像
```

---

## 内核构建与补丁应用

推荐使用仓库根目录的构建脚本一键完成配置、打补丁、编译及 DTB 生成：

```bash
./scripts/build-kernel.sh /path/to/linux-7.3.4
```

所有补丁均为标准 `git format-patch` 邮件（`From:` / `Subject: [PATCH n/25]` / `Signed-off-by:`，新文件用 `--- /dev/null`），基于干净的 Linux 7.3.4 源码生成，完整 diff 约 2.3 MB（218 个文件段），按顺序 `git am` 可逐字重放出同一棵树。应用顺序以 `scripts/patch-order.txt` 为准（`05b` 依赖 `05` 新建的 `soc.c`/`soc.h`，不能按 glob 排序）。

手工重放整个系列：

```bash
git -C /path/to/linux-7.3.4 init && \
  git -C /path/to/linux-7.3.4 add -A && \
  git -C /path/to/linux-7.3.4 commit -m "Linux 7.3.4 baseline"
while read -r p; do
    case "$p" in ''|'#'*) continue ;; esac
    git -C /path/to/linux-7.3.4 am "kernel/patches/$p"
done < scripts/patch-order.txt
```

只应用某个子系统时，用 `git apply` 而不要用 `patch(1)`：后者会对上下文做模糊匹配，基线一漂移就会半途错位地“成功”。

```bash
git -C /path/to/linux-7.3.4 apply -p1 kernel/patches/03-display.patch
```

两个脚本分工：`scripts/build-kernel.sh` 按 `patch-order.txt` 逐个 `git apply`（幂等戳在 `build/stamps/<树路径哈希>`，不写进内核树），`scripts/check-patches.sh` 校验顺序、构建产物、format-patch 形状，并在 `--tree` 下用 `git am` 重放整个系列。

### 配置说明

- `CONFIG_INITRAMFS_SOURCE`：仓库里的 config 留空（不能带本机构建目录），`build-kernel.sh` 每次构建时写入刚生成的 `build/arch-initramfs.cpio` 绝对路径。
- `CONFIG_CMDLINE`：只给 `console=/loglevel/panic/oops` 兜底，`CONFIG_CMDLINE_FORCE` 已关，`root=` 与板级参数以 UEFI 传入的 DTB `bootargs` 为准。
- 核心模块选项：`CONFIG_MT7921_SOC=m`、`CONFIG_VIDEO_HI846=m`、`CONFIG_DRM_PANTHOR=m`、`CONFIG_SND_SOC_AW88261=m`。
- 暂未启用的特性：`CONFIG_ZRAM`（待评估）、`CONFIG_MTK_DVFSRC` 与 `CONFIG_INTERCONNECT_MTK`（后续功耗调优阶段引入）。

---

## 补丁内容概览

| 编号 | 主要内容 |
|---|---|
| `01` | 在 `arm64` 的 `/proc/cpuinfo` 中导出 DMI `Processor Version`，方便桌面系统识别处理器名称 |
| `02` | MT6897 `topckgen`、`apmixedsys`、`mmsys`、`ufs`、`vcodec`、`cam`、`peri_ao` 等时钟驱动 |
| `03` | `mediatek-drm`、OVL、DSC、DSI、PHY 及面板驱动（120 Hz 支持与集成触控/背光支持） |
| `04` | HI846 传感器、CAMSV、SENINF、相机 IOMMU/SMI 与 ISP 相关支持 |
| `05` | `mt76` / `mt7921soc` legacy CE 命令层、扫描超时自愈、A-MSDU/BA、160 MHz 与吞吐修复 |
| `05b` | Wi-Fi 校准缓存：按完整 176128 字节保存/恢复 EMI 校准负载（缓存魔数 `CAL1`；恢复用 `USE_BACKUP 0x02`，失败回退 ROM `RECAL`），debugfs `/sys/kernel/debug/mt7921soc/cal_cache`；完整记录见 [`docs/wifi-calibration-cache.md`](../docs/wifi-calibration-cache.md) |
| `06` | `btmtkbeif` HCI、RFCOMM 与蓝牙 HID 支持 |
| `07` | MT6897 AFE、MT6368 编解码器、四颗 AW88261 功放与声卡 machine 驱动 |
| `08` | `mtk-iommu` 电源状态管理、`mtk-smi` 与 `reserved-memory` 适配 |
| `09` / `10` | 设备树 binding 头文件与文档 |
| `11` | Regulator、MFD、USB/PHY、firmware、SoC、温控与 pinctrl 等其余驱动修改 |
| `12` | MT6897 LVTS：三域 data/ops（MCU `0x10316000` / AP `0x10315000` / GPU `0x13ff0000`）、EDATA 校准（golden=57）与 v2 公式；AP 域跳过 IRQ 264、改用 DT 轮询 |
| `13` | RTC 唤醒闹钟中断后调 `pm_relax()`，否则系统停在“无法挂起”状态 |
| `14` | MT6897 是 SPMI 2.0，PMIF/SPMI master 寄存器布局与 MT8195/MT8196 相同；与该型号不同，它只有一条总线，节点上带 MMIO 范围 |
| `15` | MT6363 没有 mainline `mtk-pmic-keys` 入口、PMIC 中断线也没写进 DT，所以轮询去抖后的状态寄存器，DT 给了中断时改用 IRQ |
| `16` | HI846 忽略重复的 stream on/off，并跟踪电源轨阶段，避免陈旧的帧中断把管线卡死 |
| `17` | VCP VENC 前端（`mtk_vcp_venc` 与硬件 ops） |
| `18` | DVFSRC 的 MT6983 式寄存器表与 OPP 描述，带可选 `no_start` 模式 |
| `19` | VCORE / VCORE_SSHUB / VGPU 三个经 DVFSRC 的稳压器 |
| `20` | 按 mt8196 写法补 MT6897 的 interconnect provider |
| `21` / `22` | VENC 与显示控制器改为 ICC consumer，不再直接写 EMI 带宽寄存器 |
| `23` | DVFS 投票推迟到 `delayed_work`，等稳压器与 consumer 注册完再启动 |
| `24` | 首次投票前经 SMC 暂停 VCOREFS，并注册 panic notifier，让“初始化前投票”干净报错而不是 panic |

---

## 树外模块

在完成内核构建树准备后，编译全部树外驱动模块：

```bash
./scripts/build-modules.sh /path/to/linux-7.3.4
```

树外模块必须和目标运行内核基于同一份源码树与配置编译，否则 `insmod` 时会因 `vermagic` 不匹配而被拒绝加载。预编译产物的校验值见 [`../output/SHA256SUMS`](../output/SHA256SUMS)（含 r220 回滚基线与 r221 新增产物），目录说明见 [`../output/README.md`](../output/README.md)。

### LVTS 热传感器模块

补丁 `12` 把 MT6897 支持写进内树驱动 `drivers/thermal/mediatek/lvts_thermal.c`，模块需要在同一棵源码树上用 `M=` 单独编译。`scripts/build-modules.sh` 已包含这一步：

```bash
./scripts/build-modules.sh /path/to/linux-7.3.4   # 另生成 output/modules/thermal/lvts_thermal.ko
```

设备侧安装：

```bash
install -Dm644 output/modules/thermal/lvts_thermal.ko \
    /lib/modules/7.3.4/extra/thermal/lvts_thermal.ko
depmod -a 7.3.4
systemctl restart opd-thermal.service
```

### GPU 上电顺序

`opd-thermal.service` 必须 `After=opd-gpu.service`。udev 会按 OF modalias 在开机早期自动加载 `lvts_thermal`，此时 GPUEB 还没给 MFG 域上电，GPU 域 probe 返回 `-EIO`（CPU/SoC 域仍能注册）；服务用 `ExecStartPre=-/sbin/modprobe -r lvts_thermal` 卸载后重新 `modprobe lvts_thermal`，30 个 LVTS 温区才全部出现。验证：

```bash
dmesg | grep -i lvts
ls -d /sys/class/thermal/thermal_zone* | wc -l    # 31（30 LVTS + 电池）
```

---

## 设备树（DTB）

```bash
cd kernel/dts
python3 patch-dts.py
```

脚本会生成 `opd2407-frontrear.dts` 与 `opd2407-frontrear.dtb`（`build-kernel.sh` 复制为 `output/dtb/opd2407-<RELEASE>.dtb`，当前发布件是 `opd2407-r252-vcp-deps.dtb`、65,374 B，与 r251/r250 逐字节相同）。生成后 `make dtb` 与 `build-kernel.sh` 都会自动跑 `scripts/check-dts.py`（失败即构建失败）：它检查 UEFI 的 `0x10000` 尺寸上限、phandle 引用完整性（dtc 查不了源码里手写的数字 phandle）与 reg/unit-address 一致性，理由与逐条修法见 `dts/DTB-结构分析.md`。除前后摄与 IOMMU 修复外，`patch-dts.py` 还生成 3 个 `lvts` provider、30 个温区与 42 条 cooling-map；随后可通过 `mk-boot.py` 或 `./scripts/pack-boot.sh` 打入 64 MiB `boot` 镜像。

---

## 已知驱动层待完善项

- `drivers/memory/mtk-smi.c` 中的 `mtk_smi_larb_config_port_gen2_general()` 尚未添加 `larb->mmu == NULL` 空指针防护，目前依赖正确的 DTB 避免触发，后续更新内核镜像时建议补充。
- CAMSV A（display `larb14`）通道目前仍有 DMA 写回问题，前置摄像头已固定改走 CAMSV C。
- VCP/VDEC 视频硬解已完成内核侧的 `rproc` / `mbox` / `heap` 接入，仍需 UEFI 阶段预先加载 VCP 固件后方可使用。
- 缺少 `hi846.yaml` 传感器标定文件，目前软件 ISP 成像尚待色彩与白平衡调校。
