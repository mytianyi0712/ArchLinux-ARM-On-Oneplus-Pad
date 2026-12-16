# output（本地预编译产物）

本目录存放**当前基线**的预编译产物（镜像、DTB、内核与模块），用于直接刷机、校验与回滚。
除本说明、`SHA256SUMS` 与 `SHA256SUMS.history` 外，其余文件均已 `.gitignore`，不进 Git。
2026-12-16 起，旧 init 危险镜像（r220–r223）、超安全门限的 r253 实验件及配套实验产物已移出本目录，
归档在仓库外 `../归档/隔离-危险旧init镜像-20261216/`（见其 README 与 SHA256SUMS），不得分发或推荐。

## 当前基线：r254-audit-fixes（2026-12-16）

开发候选 `r254-audit-fixes` 基于 Linux 7.3.4，修复发布审计 RC-01～RC-19 的可发布范围项，并把
内核/树外模块统一到唯一 `kernelrelease` `7.3.4-r254-audit-fixes`。2026-12-16 已在设备 a/b 双槽冷启，
验证新 UEFI `opd.boot_slot=a/b`、`opd-ota write` A→B 自动成功与手动回滚，以及 Wi-Fi/蓝牙/GPU/相机/
充电/热区；冻结候选包与清单已通过空 staging 发布门并在 GitHub 预发布；全新 rootfs 基础安装与权限门禁已复验（`scripts/install-rootfs.sh`/`scripts/check-rootfs-perms.py`），公开可安装版本仍为 **NO-GO**（桌面首次启动和故障矩阵未完成，见
`../docs/release-audit-2026-12-15.md`）。

| 项 | 文件 | SHA256 |
|---|---|---|
| boot 镜像（统一文件，两槽可用） | `images/boot-r254-audit-fixes-clean-a.img`（64 MiB） | `4663ee06c7ff222d531cde973017529368beea28db2194dc30cf48757ed290b2` |
| 内核 Image | `kernel/Image`（45,525,504 B） | `d401fc9860ef164e50ac9ed79c8f9e556d3fcc81d874e4a492bf60941d768f71` |
| DTB | `dtb/opd2407-r254-audit-fixes.dtb`（65,358 B） | `bd1b63f7bbb3f43c82753aca27078b4fa37fafc47dda60d7d349af5b4621d11e` |
| 模块安装包（与 Image 同批） | `modules/install/modules-7.3.4-r254-audit-fixes.tar`（92,620,800 B，唯一 release，内树 + 树外） | `d1f08cc2904d06bb16c534cc20dc7982b4acbbdb11aac97531a536687d005c18` |
| UEFI FD（两槽实际来自 a 槽） | `images/SILICIUM_UEFI-opd2407-r254-audit-fixes.fd`（2 MiB） | `76a9d81e61162a2e51a36b55d3bb0ccbe238b1ad13a8922d1b3531398f16a4d5` |
| 上一版回退镜像 | `images/boot-r252-vcp-deps.img` | `2d0c5fb3d4f56d87de1b66b8d79c9cfe6e40963fb92678c97ac13ec5b21570dd` |

> 换 Image 必须同批换 `/lib/modules/7.3.4-r254-audit-fixes`（`rel="$(uname -r)"; tar -xf "modules-$rel.tar" -C /; depmod "$rel"`），
> 不要手工复制 `output/modules/*/*.ko` 到旧 `/lib/modules/7.3.4/extra/`；否则可能重名遮蔽规范模块或被旧模块污染。

### 历史记录：r252 日志噪声整改（只换 wifi 模块）

- `modules/wifi/mt7921-common.ko` `ed697640379b0d91b1cf2556145f88d5cbdfa7e19d63dd6e111a85a9ff813d9a`
  （3,022,616 B）：`mt7921_mcu_debug_msg_event()` 的固件日志转发默认关闭，由模块参数
  `mt7921_fwlog`（`/sys/module/mt7921_common/parameters/mt7921_fwlog`，运行时可翻转）控制。
  已热替换进设备 `/lib/modules/7.3.4/extra/wifi/`（`modprobe -r mt7921soc` → 换文件 → `modprobe`，
  带自动回滚，wifi 与 ssh 全程未断）；实测 `ieee80211 phy0: PWR TINFO/RATIO/SINFO` 由约 14k 行/天降为 0，
  置 1 可在 40 s 内复现原输出。其余 wifi 模块仍是 r250 构建，只有这一个文件与旧集不同。
- 设备侧删除 `/etc/systemd/system/opd-powerkey.service.d/debug.conf`（11-30 遗留的
  `OPD_POWERKEY_DEBUG=1`），`opd-powerkey` 不再周期性写 `idle: no active wayland session`。

### 目录内容

```text
output/
├── images/      boot 镜像（r224…r254，r220–r223/r253 已隔离）、UEFI FD（r239…r254）、历史 Image
├── dtb/         opd2407-r224…r254 DTB（r220/r221/r222/r253 已隔离）
├── kernel/Image 当前内核（7.3.4-r254-audit-fixes）
├── modules/     audio bt camera core display gpu install leds sensors thermal vcp vaapi wifi
├── SHA256SUMS  校验和清单（全量）
└── test/       r238 flash-ab 调试样本（VCP 样本已隔离）
```

## 回滚基线

| 版本 | 镜像 | 备注 |
|---|---|---|
| r254-audit-fixes | `images/boot-r254-audit-fixes-clean-a.img` `4663ee06…` | 当前验收基线，a/b 双槽均验证 |
| r252-vcp-deps | `images/boot-r252-vcp-deps.img` `2d0c5fb3…` | 上一版可用回退（需同批旧模块） |
| r250-dtb-soc | `images/boot-r250-dtb-soc.img` `ad3de892…` | DTB 结构重建（`/soc` + `dma-ranges`） |
| r249-uefi-auditround3 | `images/boot-r249-uefi-auditround3.img` `05e7f912…` | 第 3 轮 UEFI 审计修复（历史回滚基线） |
| r247-builddate | `images/boot-r247-uefi-builddate.img` `7fef433d…` | BIOS 日期改为构建期生成 |
| r246-uefi-auditfix | `images/boot-r246-uefi-auditfix.img` `55eb968e…` | P1-B 13 条 UEFI 修复 |
| r245-thermal-poll | `images/boot-r245-thermal-poll-a.img` `5e534a83…` | LVTS 热区 polling 1000 ms |
| r244-vdec-opp | `images/boot-r244-vdec-opp-a.img` | VDEC OPP + dvfsrc-vcore（仅 a 槽变体） |
| r243-dvfsrc-start | `images/boot-r243-dvfsrc-start*.img` `3bec60de…` | DVFSRC 延迟 START |
| r242 / r241 / r240 / r239 | `images/boot-r24{2,1,0,9}-*.img` | display ICC / VENC ICC / DVFSRC / UEFI A/B |
| r238…r235 | `images/boot-r23{8,7,6,5}-*.img` | 闪光灯 / 生产 cmdline / 坞 9 V / s2idle |
| r234-wfi / r233-spmi / r232-spmi / r230-teo / r229-cpuidle | `images/boot-r23*.img` | 续航与 SPMI 实验，成套使用 |
| r224-audit | `images/boot-r224-audit*.img` | 早期回滚基线（r220/r221/r222/r223 已隔离，不推荐） |

逐文件哈希一律以 `SHA256SUMS` 为准（`sha256sum -c output/SHA256SUMS`），本表只列用途。

## 校验与重新生成

- `make check`：`sha256sum -c` 逐条比对，再断言 `kernel/Image`、当次 `RELEASE` 的 DTB 与
  `modules/thermal/lvts_thermal.ko` 都在清单中且哈希匹配；只校验、不改写。
- `./scripts/build-initramfs.sh`：从 `initramfs/` 重建 `build/arch-initramfs.cpio`；busybox 取自
  `--busybox`/`$OPD_BUSYBOX`/`build/arch-initramfs.cpio`（旧 `output/arch-initramfs.cpio` 已隔离，
  其内 busybox 可从隔离区 `busybox-aarch64-static` 提供）。
- `./scripts/build-kernel.sh /path/to/linux-7.3.4 [release]`：重建 initramfs 并编译内核，输出
  `output/kernel/Image` 与 `output/dtb/opd2407-<release>.dtb`。`release` 默认取
  `scripts/release.txt`；**当前是 `r254-audit-fixes`**。脚本把 release 写入唯一 `CONFIG_LOCALVERSION`
  （`7.3.4-r254-audit-fixes`）；重建旧版请用 `RELEASE=` 显式传名，不要改 `release.txt` 覆盖已发布 DTB 名。
- `./scripts/build-modules.sh /path/to/linux-7.3.4`：编译树外驱动与内树模块（LVTS、DVFSRC、zram/zsmalloc）。
- `./scripts/pack-boot.sh`：以现有 boot 底包重打包 `Image` 与 DTB，镜像内的 UEFI FD 来自底包（决定保留哪一份）。

脚本产物统一由 `scripts/update-sums.sh` 写回 `SHA256SUMS`；需要单独补记时用 `make sums`。

## 硬解产物（r223-iommu 调试产物，实验镜像已隔离）

`modules/vcp/mtk-vcp-vdec.ko` `d9e40fb1…`（1,106,768 B）：只公布有回归矩阵的 codec
（H.264/HEVC/VP9；其余需 `enable_unverified_codecs=1`），双键属性表（`layout.debug 1` + `layout.mode 0`）
修掉绿色雪花，10-bit（`MT2R`）解码到 P010；teardown 失败重试 9 次后停手。
`modules/vcp/mtk-vcp-venc.ko` `a6ad96e4…`（H.264/HEVC，接 EMI ICC）、`modules/vcp/mtk_vcp.ko`
`eb5b6174…`、`modules/vaapi/v4l2_drv_video.so` `701e108f…`。调用方式见
[`../docs/vcp-decode.md`](../docs/vcp-decode.md)。