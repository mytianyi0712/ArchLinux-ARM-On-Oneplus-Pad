# output（本地预编译产物）

本目录用于存放**当前基线版本**的最终预编译产物（镜像、DTB 与内核模块），方便直接刷机、校验或留作回滚基线。由于二进制文件体积较大，除本说明文件与校验清单外，其余产物均已加入 `.gitignore`，不进入 Git 仓库追踪。

当前基线为 **r224-audit**（2026-12-01/02 代码审计 R2/R3 + WiFi 冷启动顺序修复）：`Image`、DTB 与 `modules/` 下的驱动来自同一棵已上机验收的 7.3.4 树，boot 镜像按槽位分为保留各自 UEFI FD 的两个变体；r221（LVTS 热管理）与 r220 保留为回滚基线。

> 与 r221 的差异：WiFi 改用 `rx_seen` 软件计数看门狗并修掉“重启上限关死 WF”（§21.6），
> WiFi/BT 共享 connsys 由 rootfs 的 `softdep btmtkbeif pre: mt7921soc` 保证 WiFi 先上电（§21.7），
> 显示/触摸、USB-C/PMIC、相机/VDEC、热管理/IOMMU 等 R2 修复全部进入本基线；`output/modules/`
> 由 11-28 的旧版整体更新，并补上 `gpu/opd_gpu_pwr.ko`（`opd-gpu.service` 必需）与
> `thermal/opd_lvts_probe.ko`（只读探针）。`vcp/` 与 `vaapi/` 由 VENC 会话维护，本基线未改动。

```text
output/
├── images/
│   ├── boot-r224-audit.img               r224-audit boot 镜像（保留 boot_b 原 UEFI FD，64 MiB）
│   ├── boot-r224-audit-a.img             r224-audit boot 镜像（保留 boot_a 原 UEFI FD，64 MiB）
│   ├── Image-r224-audit                  r224-audit 内核 Image（两槽相同）
│   ├── boot-r221-thermal.img             r221 boot 镜像（保留 boot_b 原 UEFI FD，64 MiB）
│   ├── boot-r221-thermal-a.img           r221 boot 镜像（保留 boot_a 原 UEFI FD，64 MiB）
│   ├── boot-r220-larb29.img              r220 回滚 boot 镜像（A/B 通用，64 MiB）
│   ├── SILICIUM_UEFI-opd2407-r214.fd     UEFI FD 固件（2 MiB，调试参考）
│   └── Image-r206                        基线内核 Image（两槽相同）
├── arch-initramfs.cpio                   已发布基线的 initramfs 归档（构建时嵌入的是 build/ 下的重建版）
├── dtb/
│   ├── opd2407-r224-audit.dtb            r224-audit 设备树（64,487 B，含 R2/R3 全部 DTS 修复）
│   ├── opd2407-r221.dtb                  r221 设备树（含 30 个 LVTS 温区）
│   └── opd2407-r220.dtb                  r220 回滚设备树
├── modules/                              与当前内核配套的内核模块
│   ├── audio/  bt/  camera/  core/  display/  gpu/  wifi/
│   ├── sensors/opd-sensors.ko            BMI3xy + STK37660 + MXG4300 IIO 驱动（SCP 引脚 bit-bang）
│   ├── thermal/lvts_thermal.ko           LVTS 热传感器模块
│   ├── vcp/mtk-vcp-vdec.ko               VCP V4L2 stateful 解码前端（/dev/video2）
│   └── vaapi/v4l2_drv_video.so           libva-v4l2 桥（VA-API on V4L2 M2M）
└── SHA256SUMS                            校验和清单（含 r224-audit、r221/r220 与 VCP/VDEC 产物）
```

`SHA256SUMS` 已并入 r224-audit 基线、r221/r220 回滚基线以及 VCP/VDEC 相关产物（`vcp/`、`vaapi/` 与 `images/boot-r223-iommu.img`），`make check` 会一起校验。硬解的调用方式见 [`../docs/vcp-decode.md`](../docs/vcp-decode.md)。

## 当前基线校验和（r224-audit）

| 文件 | SHA256 | 用途 |
|---|---|---|
| `images/boot-r224-audit.img` | `7d67278572b5a84458989520db23483901d270f663ed6db92ade6388ff4b9567` | 刷 `boot_b` |
| `images/boot-r224-audit-a.img` | `4c7851d06a1c7c4bd68a941474d43d5e43390b27bf47ad0fad7c99fce1901db9` | 刷 `boot_a` |
| `images/Image-r224-audit` | `ab7acce55442a5d9e86be71ac99c53975dae745f052ca74c0b26dc4060689fd6` | 内核 Image（两槽相同，45,656,576 B） |
| `dtb/opd2407-r224-audit.dtb` | `86ae86d1a69d1b97190db6455fce350ef821c3f9180657d909ce34515ac4206f` | 64,487 B |
| `modules/gpu/opd_gpu_pwr.ko` | `1f6e1bbb6ee9b27ef6589314f12b6b6881aeeb42796d27525236bec1bef3d19c` | `opd-gpu.service` 必需（旧 output 缺失） |
| `modules/wifi/mt7921soc.ko` | `0bec373ad03f66a588d754f67f21d5e68d9e0fd96ff84a391b4010870143ebf1` | R3 RX 看门狗修复 |
| `modules/bt/btmtkbeif.ko` | `c6e9799bbb8c6e14a762a41c3c821006938454614752d62b2e9ecb2c7070fdee` | 与 `softdep` 配套 |
| `modules/core/zram.ko` | `3f36d0344a5b7e90431ef532bed742d3ea7db7bcc0a78d953616a09324c91a75` | zram 压缩交换 |
| `modules/core/zsmalloc.ko` | `3fad828bf71c0718df592c91146cb992e48b40984801dd334b0387f6b18a2df8` | zram 分配器 |
| `modules/sensors/opd-sensors.ko` | `e6064bf1d5a21c2c387fc58a53edbfc86154b230277e45746cf569820304c5ce` | BMI3xy IMU + STK37660 ALS + MXG4300 磁力计 |
| `modules/thermal/lvts_thermal.ko` | `6db00284a1cb2eb9e93abe04dea9f8ab5905cc8b8144aff05d3e48acf4a2d0f0` | 热管理 |
| `modules/thermal/opd_lvts_probe.ko` | `b50ab89ee86e95b716003198b58b1e306531a2a1d41d5208b952d0b5d2fbb6b3` | 只读寄存器探针（不参与生产加载） |

两个 boot 变体的内核与 DTB 载荷相同，仅内嵌 UEFI FD 不同（分别沿用 `boot_b` / `boot_a` 原值），不能用一个文件覆盖两槽。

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
