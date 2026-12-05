# output（本地预编译产物）

本目录用于存放**当前基线版本**的最终预编译产物（镜像、DTB 与内核模块），方便直接刷机、校验或留作回滚基线。由于二进制文件体积较大，除本说明文件与校验清单外，其余产物均已加入 `.gitignore`，不进入 Git 仓库追踪。

当前基线为 **r238-flash**（2026-12-05：PWM 闪光灯驱动）：`kernel/Image`、`dtb/opd2407-r238-flash.dtb`、`images/boot-r238-flash*.img` 与 `modules/` 下的驱动来自同一棵已上机验收的 7.3.4 树，boot 镜像按槽位分为保留各自 UEFI FD 的两个变体。r237/r236/r235/r224/r221/r220 保留为回滚基线。

> 与 r224 的差异：s2idle 打通（VCP `pm_halt=1`/`pm_reinit=2`、`opd-usb-sleep`、
> systemd 六单元 `WatchdogSec=0`）、SPMI 2.0 与 PMIC keys 中断、GPU runtime 下电（MFG 供电域）、
> PD PPS/AVS 合同不再误跑 BC1.2（扩展坞 USB2）、sink PDO 增加 9 V/2 A 且 probe 阶段写 14.5 V
> VBUS OVP、TCPCI TX 兜底 480→150 ms、IMU/ALS/磁力计/霍尔与 WiFi EMI 转储并入主仓。
> 硬件编解码的 VENC/硬编部分此前由独立会话推进，该会话已于 2026-12-04 结束；
> 编码前端（V4L2 M2M H.264/HEVC）已于 2026-12-05 接入本基线，
> 见 `modules/vcp/mtk-vcp-venc.ko` 与 [`../docs/vcp-encode.md`](../docs/vcp-encode.md)。

```text
output/
├── images/
│   ├── boot-r237-prodcmd.img             r237-prodcmd boot 镜像（保留 boot_b 原 UEFI FD，64 MiB）
│   ├── boot-r237-prodcmd-a.img           r237-prodcmd boot 镜像（保留 boot_a 原 UEFI FD，64 MiB）
│   ├── boot-r236-dock9v.img              r236-dock9v boot 镜像（上一基线，保留 boot_b 原 UEFI FD，64 MiB）
│   ├── boot-r236-dock9v-a.img            r236-dock9v boot 镜像（上一基线，保留 boot_a 原 UEFI FD，64 MiB）
│   ├── boot-r235-s2idle.img              r235-s2idle boot 镜像（上一基线，保留 boot_b 原 UEFI FD）
│   ├── boot-r235-s2idle-a.img            r235-s2idle boot 镜像（上一基线，保留 boot_a 原 UEFI FD）
│   ├── boot-r224-audit.img               r224-audit boot 镜像（保留 boot_b 原 UEFI FD，64 MiB）
│   ├── boot-r224-audit-a.img             r224-audit boot 镜像（保留 boot_a 原 UEFI FD，64 MiB）
│   ├── Image-r224-audit                  r224-audit 内核 Image（两槽相同）
│   ├── boot-r221-thermal.img             r221 boot 镜像（保留 boot_b 原 UEFI FD，64 MiB）
│   ├── boot-r221-thermal-a.img           r221 boot 镜像（保留 boot_a 原 UEFI FD，64 MiB）
│   ├── boot-r220-larb29.img              r220 回滚 boot 镜像（A/B 通用，64 MiB）
│   ├── SILICIUM_UEFI-opd2407-r214.fd     UEFI FD 固件（2 MiB，调试参考）
│   └── Image-r206                        基线内核 Image（两槽相同）
├── kernel/
│   └── Image                              r237-prodcmd 内核 Image（45,525,504 B，两槽相同）
├── arch-initramfs.cpio                   已发布基线的 initramfs 归档（构建时嵌入的是 build/ 下的重建版）
├── dtb/
│   ├── opd2407-r237-prodcmd.dtb           r237-prodcmd 设备树（与 r236 相同：SPMI 2.0、WFI-only idle、9 V sink PDO）
│   ├── opd2407-r236-dock9v.dtb            r236-dock9v 设备树（上一基线）
│   ├── opd2407-r235-s2idle.dtb            r235-s2idle 设备树（上一基线）
│   ├── opd2407-r224-audit.dtb            r224-audit 设备树（回滚基线）
│   ├── opd2407-r221.dtb                  r221 设备树（含 30 个 LVTS 温区）
│   └── opd2407-r220.dtb                  r220 回滚设备树
├── modules/                              与当前内核配套的内核模块
│   ├── audio/  bt/  camera/  core/  display/  gpu/  wifi/
│   ├── leds/opd-flash.ko                 PWM 闪光灯（LED flash class + V4L2 flash）
│   ├── sensors/opd-sensors.ko            BMI3xy + STK37660 + MXG4300 IIO 驱动（SCP 引脚 bit-bang）
│   ├── thermal/lvts_thermal.ko           LVTS 热传感器模块
│   ├── vcp/mtk-vcp-vdec.ko               VCP V4L2 stateful 解码前端（/dev/video2）
│   ├── vcp/mtk-vcp-venc.ko               VCP V4L2 M2M 编码前端（/dev/video3，H.264/HEVC）
│   └── vaapi/v4l2_drv_video.so           libva-v4l2 桥（VA-API on V4L2 M2M）
└── SHA256SUMS                            校验和清单（含 r224-audit、r221/r220 与 VCP/VDEC 产物）
```

`SHA256SUMS` 已并入 r237-prodcmd、r236-dock9v 与 r235-s2idle 产物、r224/r221/r220 回滚基线以及 VCP/VDEC 相关产物（`vcp/`、`vaapi/` 与 `images/boot-r223-iommu.img`），`make check` 会一起校验。硬解的调用方式见 [`../docs/vcp-decode.md`](../docs/vcp-decode.md)。

## 当前基线校验和（r238-flash）

| 文件 | SHA256 | 用途 |
|---|---|---|
| `kernel/Image` | `ee293905b9f0ff519523ea18e5f7bd6f8f0e162245695f02be1e33b4a106c632` | 内核 Image（45,525,504 B，两槽相同；生产 cmdline） |
| `dtb/opd2407-r238-flash.dtb` | `a00530290ebf98a0e719017f88a5944d4a120f7215debdb364446f289c7dc8de` | 65,231 B（新增 PWM 与闪光灯节点） |
| `modules/leds/opd-flash.ko` | `818c4e2ec12b9660a382489446d7e4d833b6e08b67660504d3e21e35b25b4439` | 闪光灯，torch/flash + V4L2 flash |
| `modules/core/opd-mt6375.ko` | `89bd46adff3848c10686441838222e19c4b0b8568fa77992fc2169904897fa98` | charger/OTG，probe 阶段写 14.5 V OVP |
| `modules/gpu/opd_gpu_pwr.ko` | `10b8ab59f872a509fa86cdb929495f5e08a14d94457253ee9d2a9a6715431105` | GPU runtime 关断 MFG 供电域 |
| `modules/sensors/opd-sensors.ko` | `72c1c251f94c7a2a968c20b76b6bbd96951cb4365dd88b110101a7fb28e1c096` | BMI3xy IMU + STK37660 ALS + MXG4300 磁力计 |
| `modules/thermal/lvts_thermal.ko` | `a0519c8e879ac0fc92ea8fc5b11286f3d03d38a4a86fa0aa47cee9228573f111` | 热管理 |
| `modules/wifi/opd-wifi-dump.ko` | `f3c90d84365e8751c1a12e421e718ef8a7ba71098dd79176d806f14daccb47fb` | 只读 connsys EMI 诊断（`modprobe` 打点后自卸载，不常驻） |
| `images/boot-r238-flash.img` | `4540a6408c928c260a06024e9117a31392572512dfa640279d9568e2c45b2761` | 刷 `boot_b` |
| `images/boot-r238-flash-a.img` | `8268ccbdb51c9dc8d4d887811502ea3acfedbb56739aa795509eeba065c4c663` | 刷 `boot_a`（已上机验收） |
| `images/boot-r237-prodcmd.img` | `370227f6585e21cc0e2cdff6bd946c73e03f48c3df276bcac7f2f61d7faedc77` | r237 回滚镜像（`boot_b`） |
| `images/boot-r237-prodcmd-a.img` | `4b1d072a7f01765bae52355e88e566c9eb3d9c1e27a0178f81b4b5478d5ec838` | r237 回滚镜像（`boot_a`） |
| `images/boot-r236-dock9v.img` | `35fd20edf1087c1c06b64e9bec23e664d21090ebc7a46d78904a7ed0e079f970` | r236 回滚镜像（`boot_b`） |
| `images/boot-r236-dock9v-a.img` | `18c8d628818a37cb829cd367f45086daefd09ad1d2d006524bdc7b9a22d0a8d8` | r236 回滚镜像（`boot_a`） |
| `images/boot-r224-audit.img` | `7d67278572b5a84458989520db23483901d270f663ed6db92ade6388ff4b9567` | r224 回滚镜像（`boot_b`） |

两个 boot 变体的内核与 DTB 载荷相同，仅内嵌 UEFI FD 不同（分别沿用 `boot_b` / `boot_a` 原值），不能用一个文件覆盖两槽。

## 上一基线校验和（r235-s2idle）

| 文件 | SHA256 | 用途 |
|---|---|---|
| `kernel/Image` 的 r235 版 | `48653467aba03e34fa750ee298193c250ddc45d42c767c964127eed490b17cca` | 已被 r236 覆盖，哈希仅作对照 |
| `dtb/opd2407-r235-s2idle.dtb` | `5e2657c89be9e75c5f7f9392968b43c7819906c86ed4c6f33e44d9195b4a7bbc` | 与 r236 DTB 内容相同 |
| `images/boot-r235-s2idle.img` | `7f901f54227b44325e8225b2c5f0a39c52f5ea0e382a1696cd666cb4db959377` | 刷 `boot_b` |
| `images/boot-r235-s2idle-a.img` | `c1e9ad387d55d18e17c10c47a63a4e24eafe8c0ae58c6bea685e9dc4ed88f8f9` | 刷 `boot_a`（设备原备份 `boot_a-pre-r236.img` 即此镜像） |

## 续航实验（r229/r230，2026-12-02）

| 文件 | SHA256 | 用途 |
|---|---|---|
| `images/boot-r230-teo.img` | `45cb22c9a76ac320fbfd55846b4beb48217ed60b0b548a07d3c5a573741a71da` | 刷 `boot_b`；TEO governor + PSCI idle-states |
| `images/Image-r230-teo` | `40cdd700f1d718aa23e225f531fe39a38ab382c2268e0f70a9f28c9ec94e6663` | 内核 Image（`CONFIG_CPU_IDLE_GOV_TEO=y`，45,656,576 B） |
| `dtb/opd2407-r230-teo.dtb` | `8cba9e37499417a32eef07851a9e98ce8972464bd799107e883a43a2a2b82c65` | `/cpus/idle-states`（`min-residency-us=800`） |
| `images/boot-r229-cpuidle.img` | `0e2421855eddadf1c41c3aea925fa9f802be803838fd363d3afd5c3b5966597c` | 中间实验：只换 DTB（menu + idle-states） |
| `dtb/opd2407-r229-cpuidle.dtb` | `8cba9e37499417a32eef07851a9e98ce8972464bd799107e883a43a2a2b82c65` | 与 r230 同一 DTB |

r230 实测 `psci_idle` 已注册、`teo` 已接管，但 `state1/usage` 仍为 0：本机唤醒周期
（state0 平均 0.8–3.5 ms，TEO 的 intercept 统计）短于深状态的实际收益点，所以深 idle
没有真正进入。回滚到 r228-f3：`images/boot-r228-f3.img`（`0e2a1de9…`）。

> **发布口径**：r229/r230 是续航实验镜像，只用于上机验证，未单独占用发布基线。
> 当前发布基线为 r236-dock9v，`scripts/release.txt`、`output/SHA256SUMS` 与 `make check`
> 已与之对齐。

## SPMI 2.0 实验（r232-spmi，2026-12-02）

MT6897 的 SPMI 是 2.0：修好 arbiter 的 IRQ domain 之后，PMIC 子设备才有中断。这一组
文件必须**成套使用**——新 DTB 配旧 `spmi-mtk-pmif.ko` 会让 PMIC 永久 deferred probe
（r231 的故障），旧 DTB 配新模块则等于没改。

| 文件 | SHA256 | 用途 |
|---|---|---|
| `images/boot-r232-spmi.img` | `dc2f2286961761858694f0ae9edc06d1fc182b42706f6fce7b344e3348b85f74` | 刷 `boot_b`；r230-teo Image + 新 DTB |
| `dtb/opd2407-r232-spmi.dtb` | `84e5f04d3d038beb97757044e42da5c0d1576d389319f33ccc30d74fbd139bf7` | `#interrupt-cells=<3>`、`rcs`、两个 PMIC 的 `interrupts` |
| `modules/wifi/spmi-mtk-pmif-r232-spmi.ko` | `0d1f2f26517453419da3bc46ac97216824a1e55968d3fa7cde25bfa258f0b3ac` | 装上后覆盖 `/usr/lib/modules/7.3.4/extra/wifi/spmi-mtk-pmif.ko` |

实测：PMIC 不再打印 `Cannot get IRQ`；`/sys/kernel/irq/` 下出现 59 个
`chip_name=mtk-spmi-pmic` 的子中断，上游 `rcs` 链是 `mt-eint` hwirq 248（virq 153，
level）；WiFi `connected`、`systemctl --failed` 为空、无 regulator 报错、子中断计数为 0
（还没人开 PMIC 中断源，属预期）。回滚：`/root/spmi-mtk-pmif-r230.ko`
（`1cac084d…`）+ `images/boot-r230-teo.img`。

下一步（未做）：给 `mtk-spmi-keys` 加 IRQ 路径（PSC 组 hwirq 48/49 按下、51/52 释放）
并 `enable_irq_wake()`，电源键才能作为 s2idle 唤醒源。

### r233-spmi：按键中断 + 唤醒（2026-12-02）

接着 r232 做 Stage B：`mtk-spmi-keys` 从纯轮询改成中断驱动，并把电源键接成真正的
唤醒源。新 DTB 与 `mtk-spmi-keys.ko` 要一起换；`spmi-mtk-pmif.ko` 沿用 r232。

| 文件 | SHA256 | 用途 |
|---|---|---|
| `images/boot-r233-spmi.img` | `a9e73178e18a9f81e8fc6b5d3dbceac0b873b4ab5229c915a5a404c16f9d9f28` | 刷 `boot_b`；r232 基础上 keys 节点加 PSC 中断 |
| `dtb/opd2407-r233-spmi.dtb` | `3bc78c78710b2900ff455f214954b6a80370a0fc493a983e85eceb351c397756` | `mt6363keys` 的 `interrupts = <48 4>,<49 4>,<51 4>,<52 4>` |
| `modules/core/mtk-spmi-keys-r233-spmi.ko` | `bd58c9904170407acd54bfd80aee419630213be4fce394a8e18937e6df7eb970` | 覆盖 `/usr/lib/modules/7.3.4/extra/opd-keys/mtk-spmi-keys.ko` |

实测：`probed 2 keys, interrupt driven (Poll every 2000 ms)`；按一次电源键后
`hwirq 48`（按下）与 `hwirq 51`（释放）各 +2，Home 组 0 次；`irq 233` `wake=enabled`，
`wakeup_sources` 出现 `…mt6363keys`；`opd-powerkey` 正常收到 `code=143` 并开关背光。
轮询降为 2 s 兜底。注意手动 `insmod` 会丢掉 `/etc/modprobe.d/opd-powerkey.conf` 里的
`power_keycode=143`，要用 `modprobe mtk_spmi_keys` 加载。

回滚：`/root/mtk-spmi-keys-r232.ko`（`7891fe23…`）+ `images/boot-r232-spmi.img`。

**仍未做**：s2idle 本身仍卡在 VCP `-EBUSY`，"按键把机器从 sleep 唤醒"这一条要等
suspend 能进得去才能验。

## 续航止血（r234-wfi，2026-12-02）

短唤醒源审计发现 `cpu-sleep`（PSCI `CPU_SUSPEND` powerdown）**不是选不中，而是选了进不去**：
8 个 CPU 的 `state1/usage` 一直是 0，`state1/rejected` 却以每秒 9k–23k 增长，说明固件拒绝
进入、`do_idle()` 立刻重试。每次失败仍要付一遍 tick broadcast + genpd runtime PM + SMC
（约 20 µs），实测每个 CPU 有 26–45% 记在 idle 里的时间其实在醒着空转。完整数据见
`tmp/audit-fix/reports/wakeup-audit-20261202.md`。

r234 直接从 DT 里去掉 `/cpus/idle-states`：`cpuidle-psci` 的 `dt_init_idle_driver()` 拿不到
状态就不注册任何 idle state，内核回到 arch WFI 路径，也不再产生失败重试。注意
`cpuidle.off=1` 这个 bootarg 在本树里没有任何读取代码，靠它达不到同样效果。

| 文件 | SHA256 | 用途 |
|---|---|---|
| `images/boot-r234-wfi.img` | `ef5a1a6ec35411ebcb331c8ee78e2f077bfb896babf8a8778437c3ab377ba3fe` | 刷 `boot_b`；r233 的全部内容 + 无 idle-states 的 DTB |
| `dtb/opd2407-r234-wfi.dtb` | `fb4d80c708a141730b62c9c58e31ed64fa865d977e1dbfaa828fac5aadbf6172` | 64,559 B，相对 r233 只删掉 `idle-states` 与 8 条 `cpu-idle-states` |

实测（刷入并重启后）：`/sys/devices/system/cpu/cpu*/cpuidle` **整个不存在**，DT 的
`/cpus/` 下也没有 `idle-states`；30 s 窗口 `IPI4`（tick broadcast）增量 **0**（止血前
47/s），每个 CPU 的 idle 记帐 27–30 s/30 s；WiFi `connected`、`systemctl --failed` 为空、
`power_keycode=143`、`irq 233 wake=enabled`、GPU `suspended`。

回滚：`images/boot-r233-spmi.img`（`a9e73178…`）。续航代价是深 idle 仍然没有——本来也没
进去过，现在只是不再空转。

## 上一基线校验和（r221，可回滚）

| 文件 | SHA256 | 用途 |
|---|---|---|
| `images/boot-r221-thermal.img` | `02298b6f23cbdec9ea618485a2af92cf66e3b973cafdfb1fa1e4e22038435664` | 刷 `boot_b` |
| `images/boot-r221-thermal-a.img` | `cb66dd5e2c5c3b191d0d1de7756dd1a93f40d36ecc7b7c4c1293bcf414cc42dc` | 刷 `boot_a` |
| `images/Image-r206` | `e45fc25f202df5cc085bb428d619951e6357a5fd7af95bc658a4c05a10326a34` | 内核 Image（两槽相同） |
| `dtb/opd2407-r221.dtb` | `e2a7410493afb4d4442f4f12af2a3da1d98ba26640d17c0977fdbaf3e4b550c9` | 63395 字节，相对 r220 只增不改 |

> r221 只保留引导侧产物作回滚。`modules/` 目录已整体更新到 r224-audit；r221 的旧模块
> 备份在仓库外 `tmp/audit-fix/output-backup-20261202/`，若要整套回到 r221，需连同旧模块一起部署。

## VCP/VDEC 产物（r223-iommu 调试基线）

| 文件 | SHA256 | 用途 |
|---|---|---|
| `images/boot-r223-iommu.img` | `1a6d8b838376b3613cb2a194b69e6413403b2ad7d90e4a1fe5caeb105407a271` | 刷 `boot_b`；内置 r221 DTB，VCP/VDEC iommus 为 `0x50560` |
| `modules/vcp/mtk-vcp-vdec.ko` | `4733117efa4890525930e4be6532505737c4b431a2c5d5148cbbd4c8dd278c93` | 装到 `/lib/modules/7.3.4/kernel/drivers/media/platform/mediatek/vcodec/vcp/` |
| `modules/vcp/mtk-vcp-venc.ko` | `df09723f76259648a7b863f6f7b169186b46723088a618ddfb45310f4921a6c7` | 同上目录；编码前端（H.264/HEVC） |
| `modules/vcp/mtk_vcp.ko` | `eb5eaea88ffa69230d04309cea131b1b26bebc697160411167400378c369c20c` | 装到 `/lib/modules/7.3.4/kernel/drivers/remoteproc/` |
| `modules/vaapi/v4l2_drv_video.so` | `701e108f8490a866ef4a32327e525d1b03e827299afb7918a49f135c58406e66` | 装到 `/usr/lib/dri/`（libva-v4l2 桥） |

## 回滚基线（r220）

| 文件 | SHA256 |
|---|---|
| `images/boot-r220-larb29.img` | `7c030d2e0e3aa1de19ac77e61ffc50812bc3ab5b675c640b4341cf190885c354` |
| `images/SILICIUM_UEFI-opd2407-r214.fd` | `4d2ecd02a2e3bffcb70a03b1e04ac0d6c966fe8973a9d9fec9375ab305bf3f52` |
| `dtb/opd2407-r220.dtb` | `efec29b26694b9548d7bc268342be63fea6f35da1901235cd93feb14a5f36f30` |

回滚时两槽刷同一个 `boot-r220-larb29.img` 即可（`./scripts/flash-boot.sh output/images/boot-r220-larb29.img both`），`misc` 不需要改动；详见 [`../docs/install.md`](../docs/install.md)。

## 重新生成产物

- `./scripts/build-initramfs.sh`（或 `make initramfs`）：从 `initramfs/` 重建 `build/arch-initramfs.cpio`，并校验归档内 `init` 与源码 sha256 一致；已发布的 `output/arch-initramfs.cpio` 默认不被覆盖。
- `./scripts/build-kernel.sh /path/to/linux-7.3.4 [release]`：先重建 initramfs，再编译内核与内树模块，`Image` 输出到 `output/kernel/Image`，DTB 输出到 `output/dtb/opd2407-<release>.dtb`（`release` 默认取 `scripts/release.txt`，当前 `r224-audit`）。
- `./scripts/build-modules.sh /path/to/linux-7.3.4`：编译树外驱动模块与内树 LVTS 模块，更新 `output/modules/` 下的对应 `.ko` 文件（含 `thermal/lvts_thermal.ko`）。
- `./scripts/pack-boot.sh`：基于现有 `boot` 底包重新打包 `Image` 与 `DTB`，生成新的 64 MiB 启动镜像；底包决定保留哪一份 UEFI FD。

上述脚本在生成产物后都会调用 `scripts/update-sums.sh` 把结果写回本目录的 `SHA256SUMS`，因此 **`SHA256SUMS` 不再需要手工维护**；需要单独补记时用 `make sums`。`make check` 本身**只校验、不改写**：先 `sha256sum -c` 逐条比对，再断言 `kernel/Image`、当次 `RELEASE` 的 DTB 与 `modules/thermal/lvts_thermal.ko` 都已入清单且哈希匹配——被篡改或过期的产物会直接报错，而不是被“自动批准”。

历史版本的构建镜像请留存在仓库外或通过 GitHub Releases 分发，不要直接提交到 Git 历史中。
