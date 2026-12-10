# output（本地预编译产物）

本目录用于存放**当前基线版本**的最终预编译产物（镜像、DTB 与内核模块），方便直接刷机、校验或留作回滚基线。由于二进制文件体积较大，除本说明文件与校验清单外，其余产物均已加入 `.gitignore`，不进入 Git 仓库追踪。

当前基线为 **r243-dvfsrc-start**（2026-12-06：r238 内核 + DVFSRC/VENC/display ICC DTB + A/B 自动回滚 UEFI FD）：`kernel/Image`、`dtb/opd2407-r243-dvfsrc-start.dtb`、`images/boot-r243-dvfsrc-start*.img`、`images/SILICIUM_UEFI-opd2407-r243-dvfsrc-start.fd` 与 `modules/` 下的驱动来自同一棵已上机验收的 7.3.4 树。两个 boot 变体都含 2026-12-06 自建 FD，内容相同；实际启动的 UEFI FD 仍只来自 a 槽，b 槽的 FD 不参与启动。r242/r242/r241/r240/r239/r238/r237/r236/r235/r224/r221/r220 保留为回滚基线。

> **2026-12-09 17:26 起的新增产物**（下面那段“当前基线 r243”与目录树是历史记录，暂未重排）：
> - `dtb/opd2407-r250-dtb-soc.dtb` `6f587a21c70afd22564b860e94367f2631d42b2163714f969d7c72ef1b3662f1`（65,374 B）：
>   soc 节点改为上游写法的 `/soc` 并补 40 位 `dma-ranges`，另修 12 项 unit address / reg / cells，
>   六个不可寻址节点移出 `simple-bus`；功能内容与 r245-thermal-poll 相同。校验入口 `scripts/check-dts.py`。
> - `images/boot-r250-dtb-soc.img` `ad3de892313e672bf892c136bf4da9899c1c19249862aa79c8b9689d55ee96b2`（64 MiB）：
>   在 r249 镜像上只换 DTB（内核 `a4db9d22…` 与 arena 未动），已 dd 写入 a 槽并上机验证；
>   b 槽仍是 `boot-r249-uefi-auditround3.img`（`05e7f912…`），可直接回退。
> - 内核基线仍为 r245-thermal-poll `Image` `a4db9d22…`，UEFI FD 仍为 r249-auditround3 `54dad533…`。

> **2026-12-10 新增产物**（在 r250 镜像上只换内核与 DTB）：
> - `kernel/Image` `7983f722b4c18e7710faea2ae9ddfd16b4617f17ac1f096eca2fb5668d455056`：
>   在 r245 内核源码上只改 `_tcpm_log()`，logbuffer 写满后不再把 "overflow" 占位符镜像进内核日志。
> - `dtb/opd2407-r251-tcpm-quiet.dtb` `6f587a21c70afd22564b860e94367f2631d42b2163714f969d7c72ef1b3662f1`：
>   与 r250-dtb-soc 逐字节相同（重新生成可复现）。
> - `images/boot-r251-tcpm-quiet.img` `144c6c33…`（64 MiB）：已 dd 写入 a 槽并上机验证，
>   `dmesg | grep -c 'tcpm: overflow'` = 0；b 槽仍为 `boot-r249-uefi-auditround3.img` 可回退。

> **2026-12-10 15:2x 日志噪声整改（只换 wifi 模块，未动内核基线）**：
> - `modules/wifi/mt7921-common.ko` `ed697640379b0d91b1cf2556145f88d5cbdfa7e19d63dd6e111a85a9ff813d9a`
>   （3,022,616 B）：`mt7921_mcu_debug_msg_event()` 的固件日志转发改为默认关闭，由模块参数
>   `mt7921_fwlog`（`/sys/module/mt7921_common/parameters/mt7921_fwlog`，运行时可翻转）控制。
>   已热替换进设备 `/lib/modules/7.3.4/extra/wifi/`（`modprobe -r mt7921soc` → 换文件 → `modprobe`，
>   带自动回滚，wifi 与 ssh 全程未断）；实测 `ieee80211 phy0: PWR TINFO/RATIO/SINFO` 由约 14k 行/天降为 0，
>   置 1 可在 40 s 内复现原输出。其余 wifi 模块仍是 r250 构建，只有这一个文件与旧集不同。
> - 设备侧删除 `/etc/systemd/system/opd-powerkey.service.d/debug.conf`（11-30 遗留的
>   `OPD_POWERKEY_DEBUG=1`），opd-powerkey 不再周期性写 `idle: no active wayland session`。
> - `kernel/Image` 仍为 r251 的 `7983f722…`（未重新发布：同一源码树两次构建的 Image 因内嵌
>   initramfs 时间戳而哈希不同，本次改动只落在模块里）。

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
│   ├── boot-r243-dvfsrc-start.img              r243-dvfsrc-start boot 镜像（当前基线，含新 UEFI FD 与 DVFSRC DTB，64 MiB）
│   ├── boot-r243-dvfsrc-start-a.img            r243-dvfsrc-start boot 镜像（当前基线，同上，内容相同）
│   ├── SILICIUM_UEFI-opd2407-r243-dvfsrc-start.fd  r243-dvfsrc-start 的 UEFI FD（2 MiB，A/B 自动回滚）
│   ├── boot-r239-uefi-ab.img             r239-uefi-ab boot 镜像（回滚基线，含新 UEFI FD，64 MiB）
│   ├── boot-r239-uefi-ab-a.img           r239-uefi-ab boot 镜像（回滚基线，同上，内容相同）
│   ├── SILICIUM_UEFI-opd2407-r239-uefi-ab.fd  r239-uefi-ab 的 UEFI FD（2 MiB，A/B 自动回滚）
│   ├── boot-r238-flash.img               r238-flash boot 镜像（回滚基线，保留 boot_b 原 UEFI FD，64 MiB）
│   ├── boot-r238-flash-a.img             r238-flash boot 镜像（回滚基线，保留 boot_a 原 UEFI FD，64 MiB）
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
│   └── Image                              r243-dvfsrc-start 内核 Image（与 r238-flash 相同，45,591,040 B）
├── arch-initramfs.cpio                   已发布基线的 initramfs 归档（构建时嵌入的是 build/ 下的重建版）
├── dtb/
│   ├── opd2407-r243-dvfsrc-start.dtb            r243-dvfsrc-start 设备树（DVFSRC provider/regulator + VENC supply + VENC ICC + display ICC，65,495 B）
│   ├── opd2407-r239-uefi-ab.dtb           r239-uefi-ab 设备树（回滚基线，与 r238-flash 相同）
│   ├── opd2407-r238-flash.dtb             r238-flash 设备树（回滚基线，新增 PWM 与闪光灯节点）
│   ├── opd2407-r237-prodcmd.dtb           r237-prodcmd 设备树（与 r236 相同：SPMI 2.0、WFI-only idle、9 V sink PDO）
│   ├── opd2407-r236-dock9v.dtb            r236-dock9v 设备树（上一基线）
│   ├── opd2407-r235-s2idle.dtb            r235-s2idle 设备树（上一基线）
│   ├── opd2407-r224-audit.dtb            r224-audit 设备树（回滚基线）
│   ├── opd2407-r221.dtb                  r221 设备树（含 30 个 LVTS 温区）
│   └── opd2407-r220.dtb                  r220 回滚设备树
├── modules/                              与当前内核配套的内核模块
│   ├── audio/  bt/  camera/  core/  display/  gpu/  wifi/
│   ├── core/mtk-dvfsrc.ko                MT6897 DVFSRC provider（INIT-only，默认启用）
│   ├── core/mtk-dvfsrc-regulator.ko      MT6897 DVFSRC VCORE regulator（6 档，默认启用）
│   ├── core/icc-emi.ko                  MT6897 EMI interconnect provider（mt8196 拓扑）
│   ├── core/mt8196.ko                   MT8196/MT6897 EMI ICC provider
│   ├── leds/opd-flash.ko                 PWM 闪光灯（LED flash class + V4L2 flash）
│   ├── sensors/opd-sensors.ko            BMI3xy + STK37660 + MXG4300 IIO 驱动（SCP 引脚 bit-bang）
│   ├── thermal/lvts_thermal.ko           LVTS 热传感器模块
│   ├── vcp/mtk-vcp-vdec.ko               VCP V4L2 stateful 解码前端（/dev/videoN，probe 顺序决定）
│   ├── vcp/mtk-vcp-venc.ko               VCP V4L2 M2M 编码前端（/dev/videoN；DVFSRC VCORE regulator + EMI ICC 带宽）
│   └── vaapi/v4l2_drv_video.so           libva-v4l2 桥（VA-API on V4L2 M2M）
└── SHA256SUMS                            校验和清单（含 r243-dvfsrc-start、r242-display-icc、r241-venc-icc、r240-dvfsrc、r239-uefi-ab、r238-flash、r237/r236/r235、r224/r221/r220 与 VCP/VDEC 产物）
```

`SHA256SUMS` 已并入 r243-dvfsrc-start、r239-uefi-ab、r238-flash、r237-prodcmd、r236-dock9v 与 r235-s2idle 产物、r224/r221/r220 回滚基线以及 VCP/VDEC 相关产物（`vcp/`、`vaapi/` 与 `images/boot-r223-iommu.img`），`make check` 会一起校验。硬解的调用方式见 [`../docs/vcp-decode.md`](../docs/vcp-decode.md)。

## 当前基线校验和（r243-dvfsrc-start）

| 文件 | SHA256 | 用途 |
|---|---|---|
| `dtb/opd2407-r243-dvfsrc-start.dtb` | `c229f0eef0440fd0a1c3caedadf839ba58c608e514cfa465f4823494027d3c5d` | 65,495 B；DVFSRC provider/regulator + VENC supply + VENC ICC |
| `images/SILICIUM_UEFI-opd2407-r243-dvfsrc-start.fd` | `10d1b63acf815398b36da235071211bb66d2068272f725eb674e2b6142505e7e` | 2,097,152 B；A/B tries 递减与自动换槽 |
| `images/boot-r243-dvfsrc-start-a.img` | `3bec60de736f8183409e2dd4d4e2ee9708fdf153d0fca0a5d51b06d371203d67` | 刷 `boot_a`（含新 FD 与 DVFSRC DTB） |
| `images/boot-r243-dvfsrc-start.img` | `3bec60de736f8183409e2dd4d4e2ee9708fdf153d0fca0a5d51b06d371203d67` | 刷 `boot_b`（内容相同；b 槽 FD 不参与启动） |
| `modules/display/mediatek-drm.ko` | `091f8e14a43e6c7016359856900640471978d3776abd24b91016a6d44be4ccde` | display ICC consumer（CRTC pixel clock） |
| `kernel/Image` | `a4db9d2264478d49cc8f83b5ab3c926aa5871f1afbc006ae13c9c3ae057a4e62` | 内核 Image（与 r238 相同，45,591,040 B，两槽相同；生产 cmdline） |
| `dtb/opd2407-r239-uefi-ab.dtb` | `a00530290ebf98a0e719017f88a5944d4a120f7215debdb364446f289c7dc8de` | 65,231 B（与 r238 相同） |
| `images/SILICIUM_UEFI-opd2407-r239-uefi-ab.fd` | `10d1b63acf815398b36da235071211bb66d2068272f725eb674e2b6142505e7e` | 2,097,152 B；A/B tries 递减与自动换槽 |
| `images/boot-r239-uefi-ab-a.img` | `0b632d499409b73efa207b3764c979d0d77f81801aa68dcb37332b7579d9db18` | 刷 `boot_a`（含新 FD） |
| `images/boot-r239-uefi-ab.img` | `0b632d499409b73efa207b3764c979d0d77f81801aa68dcb37332b7579d9db18` | 刷 `boot_b`（内容相同；b 槽 FD 不参与启动） |
| `dtb/opd2407-r238-flash.dtb` | `a00530290ebf98a0e719017f88a5944d4a120f7215debdb364446f289c7dc8de` | r238 回滚基线（65,231 B） |
| `modules/leds/opd-flash.ko` | `d1f19db2bdb28022ff75c972fab0344ac53838da14c5ed981f5b0fcccd6d8c3c` | 闪光灯，torch/flash + V4L2 flash；超时 work 死锁已修 |
| `modules/core/opd-mt6375.ko` | `7636a3a0f2de016da280f1524f65837d802d16d208aad1d8b0b1d2b36c1e723a` | charger/OTG，probe 阶段写 14.5 V OVP |
| `modules/core/mtk-dvfsrc.ko` | `0f22040f2975fb4bc0f77e70cd64433a9f4010543d435426e15444e1a080d935` | MT6897 DVFSRC provider；当前 INIT-only，节点默认 disabled |
| `modules/core/mtk-dvfsrc-regulator.ko` | `45bd0c12da382e968f500e65ce2f88e0301e76d950b341696cfd388ef43783b6` | MT6897 DVFSRC VCORE regulator；575/600/650/725/750/800 mV |
| `modules/core/icc-emi.ko` | `565448fc4703bd966756a7c38debbb82d4439b045503e1aa80ccf9890df91d87` | EMI ICC provider；通过 dvfsrc 发带宽请求 |
| `modules/core/mt8196.ko` | `e6c58a188d144a2df880fdd42321175a1ab90092fc7d3b78779febe6773020b2` | EMI ICC provider；MT6897 复用 mt8196 拓扑/ID |
| `modules/gpu/opd_gpu_pwr.ko` | `1c9625ab3cf21ee4e6e57f57ff7ad969c97c228e7ea2eef1085202709a9bde3b` | GPU runtime 关断 MFG 供电域 |
| `modules/sensors/opd-sensors.ko` | `9a9e5ba7e5713d2de18e9c2426a9704cb2e6fca778ab4913181ed6b806ebd8f4` | BMI3xy IMU + STK37660 ALS + MXG4300 磁力计 |
| `modules/thermal/lvts_thermal.ko` | `fe9dd2d965d3af67f11481d002728e20f20d948f308f5455e8a24a543e4a9abc` | 热管理 |
| `modules/wifi/opd-wifi-dump.ko` | `711f5ceb1b534180c7aa5f3582dbea11bf59cc50b4858f078308f680d562d002` | 只读 connsys EMI 诊断（`modprobe` 打点后自卸载，不常驻） |
| `images/boot-r238-flash.img` | `4540a6408c928c260a06024e9117a31392572512dfa640279d9568e2c45b2761` | r238 回滚镜像（`boot_b`，旧 FD） |
| `images/boot-r238-flash-a.img` | `8268ccbdb51c9dc8d4d887811502ea3acfedbb56739aa795509eeba065c4c663` | r238 回滚镜像（`boot_a`，旧 FD） |
| `images/boot-r237-prodcmd.img` | `370227f6585e21cc0e2cdff6bd946c73e03f48c3df276bcac7f2f61d7faedc77` | r237 回滚镜像（`boot_b`） |
| `images/boot-r237-prodcmd-a.img` | `4b1d072a7f01765bae52355e88e566c9eb3d9c1e27a0178f81b4b5478d5ec838` | r237 回滚镜像（`boot_a`） |
| `images/boot-r236-dock9v.img` | `35fd20edf1087c1c06b64e9bec23e664d21090ebc7a46d78904a7ed0e079f970` | r236 回滚镜像（`boot_b`） |
| `images/boot-r236-dock9v-a.img` | `18c8d628818a37cb829cd367f45086daefd09ad1d2d006524bdc7b9a22d0a8d8` | r236 回滚镜像（`boot_a`） |
| `images/boot-r224-audit.img` | `7d67278572b5a84458989520db23483901d270f663ed6db92ade6388ff4b9567` | r224 回滚镜像（`boot_b`） |

两个 boot 变体的内核与 DTB 载荷相同，仅内嵌 UEFI FD 不同（分别沿用 `boot_b` / `boot_a` 原值），不能用一个文件覆盖两槽。

## 上一基线校验和（r235-s2idle）

| 文件 | SHA256 | 用途 |
|---|---|---|
| `kernel/Image` 的 r235 版 | `48653467aba03e34fa750ee298193c250ddc45d42c767c964127eed490b17cca` | 已被 r238 覆盖，哈希仅作对照 |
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
> 当前发布基线为 r239-uefi-ab，`scripts/release.txt`、`output/SHA256SUMS` 与 `make check`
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

> r221 只保留引导侧产物作回滚。`modules/` 目录已整体更新到 r243-dvfsrc-start（内核模块与 r238 相同）；r221 的旧模块
> 备份在仓库外 `tmp/audit-fix/output-backup-20261202/`，若要整套回到 r221，需连同旧模块一起部署。

## VCP/VDEC 产物（r223-iommu 调试基线）

| 文件 | SHA256 | 用途 |
|---|---|---|
| `images/boot-r223-iommu.img` | `1a6d8b838376b3613cb2a194b69e6413403b2ad7d90e4a1fe5caeb105407a271` | 刷 `boot_b`；内置 r221 DTB，VCP/VDEC iommus 为 `0x50560` |
| `modules/vcp/mtk-vcp-vdec.ko` | `d9e40fb1ccc11cb4cb07d34be80e420bcfa9dcf9a644f686f0328051fe6b0206` | 装到 `/lib/modules/7.3.4/kernel/drivers/media/platform/mediatek/vcodec/vcp/`；2026-12-08 只公布有回归矩阵的 codec（H.264/HEVC/VP9，AV1/VP8/MPEG-2/4/H.263 需 `enable_unverified_codecs=1`）+ teardown 重试 9 次后停手；**2026-12-09 修回属性表双键（`layout.debug 1` + `layout.mode 0`），缺任一键固件会输出 HyFBC 压缩帧、出图是绿色雪花**；**同日加入 10-bit（MT2R）支持：H.264 High 10 解码到 P010，亮度与软件解码逐像素相等、色度差 ≤3（不是错误的绿色雪花），并修掉 10-bit 旧路径「一次 `-EOPNOTSUPP` 就 orphan 整个 boot」的楔死**；沿用 2026-12-06 的 teardown 延迟重试、最后会话释放 PM 引用与 H.265/VP9/4K START 参数顺序修复 |
| `modules/vcp/mtk-vcp-venc.ko` | `a6ad96e4d8d9c6dcf9d468438a4b783c4d8b9d69748ea53b4dc6262f91fb220d` | 同上目录；编码前端（H.264/HEVC），带 VENC→EMI ICC 带宽请求 |
| `modules/vcp/mtk_vcp.ko` | `eb5b617447276ccf16f1b99018615d518cbf00161675716214c4994d788b45d8` | 装到 `/lib/modules/7.3.4/kernel/drivers/remoteproc/` |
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
- `./scripts/build-kernel.sh /path/to/linux-7.3.4 [release]`：先重建 initramfs，再编译内核与内树模块，`Image` 输出到 `output/kernel/Image`，DTB 输出到 `output/dtb/opd2407-<release>.dtb`（`release` 默认取 `scripts/release.txt`，当前 `r238-flash`）。
- `./scripts/build-modules.sh /path/to/linux-7.3.4`：编译树外驱动模块与内树模块（LVTS、DVFSRC、zram/zsmalloc），更新 `output/modules/` 下的对应 `.ko` 文件（含 `thermal/lvts_thermal.ko` 与 `core/mtk-dvfsrc.ko`）。
- `./scripts/pack-boot.sh`：基于现有 `boot` 底包重新打包 `Image` 与 `DTB`，生成新的 64 MiB 启动镜像；底包决定保留哪一份 UEFI FD。

上述脚本在生成产物后都会调用 `scripts/update-sums.sh` 把结果写回本目录的 `SHA256SUMS`，因此 **`SHA256SUMS` 不再需要手工维护**；需要单独补记时用 `make sums`。`make check` 本身**只校验、不改写**：先 `sha256sum -c` 逐条比对，再断言 `kernel/Image`、当次 `RELEASE` 的 DTB 与 `modules/thermal/lvts_thermal.ko` 都已入清单且哈希匹配——被篡改或过期的产物会直接报错，而不是被“自动批准”。

历史版本的构建镜像请留存在仓库外或通过 GitHub Releases 分发，不要直接提交到 Git 历史中。
