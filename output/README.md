# output（本地预编译产物）

本目录存放**当前基线**的预编译产物（镜像、DTB、内核与模块），用于直接刷机、校验与回滚。
除本说明与 `SHA256SUMS` 外，其余文件均已 `.gitignore`，不进 Git。

## 当前基线：r251-tcpm-quiet（2026-12-10）

设备 a 槽运行 `boot-r251-tcpm-quiet.img`，b 槽留 r249 可回退。r251 相对 r250 只换内核与 DTB：
在 r245 内核源码上只改 `_tcpm_log()`（logbuffer 写满后不再把 `overflow` 占位符镜像进内核日志），
DTB 与 r250-dtb-soc 逐字节相同（重新生成可复现）。

| 项 | 文件 | SHA256 |
|---|---|---|
| boot 镜像（a 槽） | `images/boot-r251-tcpm-quiet.img`（64 MiB） | `144c6c330a3f61f72508761ac9c8c4cc3e623536721dda213bbea5c758c2d731` |
| 内核 Image | `kernel/Image`（45,591,040 B） | `7983f722b4c18e7710faea2ae9ddfd16b461f17ac1f096eca2fb5668d455056` |
| DTB | `dtb/opd2407-r251-tcpm-quiet.dtb`（65,374 B） | `6f587a21c70afd22564b860e94367f2631d42b2163714f969d7c72ef1b3662f1` |
| UEFI FD（两槽实际来自 a 槽） | `images/SILICIUM_UEFI-opd2407-r249-auditround3.fd`（2 MiB） | `54dad5331f89fd29c304ac887e82212b0aa0c541ea13b107581c5e58621e5614` |
| b 槽回退镜像 | `images/boot-r249-uefi-auditround3.img` | `05e7f912…` |

上机验证：`dmesg | grep -c 'tcpm: overflow'` = 0；背光、两路 camsv、前摄录制复验通过。

`kernel/Image` 未随 r252 重新发布：同一源码树两次构建的 Image 因内嵌 initramfs 时间戳而哈希不同，
r252 的改动只落在模块里。

### r252 日志噪声整改（只换 wifi 模块）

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
├── images/      boot 镜像（r220…r251）、UEFI FD（r214/r239…r249）、历史 Image
├── dtb/         opd2407-r220…r251 DTB（含 r229/r230/r232/r233/r234 实验 DTB）
├── kernel/Image 当前内核（r251 的 tcpm 日志修复版）
├── modules/     audio bt camera core display gpu leds sensors thermal vcp vaapi wifi
├── arch-initramfs.cpio   已发布基线的 initramfs 归档
├── SHA256SUMS  校验和清单（全量）
└── test/       VCP TCM dump 等调试样本（不进清单）
```

## 回滚基线

| 版本 | 镜像 | 备注 |
|---|---|---|
| r250-dtb-soc | `images/boot-r250-dtb-soc.img` `ad3de892…` | DTB 结构重建（`/soc` + `dma-ranges`） |
| r249-uefi-auditround3 | `images/boot-r249-uefi-auditround3.img` `05e7f912…` | 第 3 轮 UEFI 审计修复，当前 b 槽 |
| r247-builddate | `images/boot-r247-uefi-builddate.img` `7fef433d…` | BIOS 日期改为构建期生成 |
| r246-uefi-auditfix | `images/boot-r246-uefi-auditfix.img` `55eb968e…` | P1-B 13 条 UEFI 修复 |
| r245-thermal-poll | `images/boot-r245-thermal-poll-a.img` `5e534a83…` | LVTS 热区 polling 1000 ms |
| r244-vdec-opp | `images/boot-r244-vdec-opp-a.img` | VDEC OPP + dvfsrc-vcore（仅 a 槽变体） |
| r243-dvfsrc-start | `images/boot-r243-dvfsrc-start*.img` `3bec60de…` | DVFSRC 延迟 START |
| r242 / r241 / r240 / r239 | `images/boot-r24{2,1,0,9}-*.img` | display ICC / VENC ICC / DVFSRC / UEFI A/B |
| r238…r235 | `images/boot-r23{8,7,6,5}-*.img` | 闪光灯 / 生产 cmdline / 坞 9 V / s2idle |
| r234-wfi / r233-spmi / r232-spmi / r230-teo / r229-cpuidle | `images/boot-r23*.img` | 续航与 SPMI 实验，成套使用 |
| r224-audit / r221-thermal / r220-larb29 | `images/boot-r224-audit*.img` 等 | 早期回滚基线 |

逐文件哈希一律以 `SHA256SUMS` 为准（`sha256sum -c output/SHA256SUMS`），本表只列用途。

## 校验与重新生成

- `make check`：`sha256sum -c` 逐条比对，再断言 `kernel/Image`、当次 `RELEASE` 的 DTB 与
  `modules/thermal/lvts_thermal.ko` 都在清单中且哈希匹配；只校验、不改写。
- `./scripts/build-initramfs.sh`：从 `initramfs/` 重建 `build/arch-initramfs.cpio`，
  已发布的 `output/arch-initramfs.cpio` 默认不被覆盖。
- `./scripts/build-kernel.sh /path/to/linux-7.3.4 [release]`：重建 initramfs 并编译内核，输出
  `output/kernel/Image` 与 `output/dtb/opd2407-<release>.dtb`。`release` 默认取
  `scripts/release.txt`；**该文件仍是 `r243-dvfsrc-start`**，所以 r250/r251 产物是显式传 `RELEASE=`
  生成的。直接改 `release.txt` 会让后续构建覆盖已发布 DTB 名，改之前先确认。
- `./scripts/build-modules.sh /path/to/linux-7.3.4`：编译树外驱动与内树模块（LVTS、DVFSRC、zram/zsmalloc）。
- `./scripts/pack-boot.sh`：以现有 boot 底包重打包 `Image` 与 DTB，镜像内的 UEFI FD 来自底包（决定保留哪一份）。

脚本产物统一由 `scripts/update-sums.sh` 写回 `SHA256SUMS`；需要单独补记时用 `make sums`。

## 硬解产物（r223-iommu 调试基线）

`modules/vcp/mtk-vcp-vdec.ko` `d9e40fb1…`（1,106,768 B）：只公布有回归矩阵的 codec
（H.264/HEVC/VP9；其余需 `enable_unverified_codecs=1`），双键属性表（`layout.debug 1` + `layout.mode 0`）
修掉绿色雪花，10-bit（`MT2R`）解码到 P010；teardown 失败重试 9 次后停手。
`modules/vcp/mtk-vcp-venc.ko` `a6ad96e4…`（H.264/HEVC，接 EMI ICC）、`modules/vcp/mtk_vcp.ko`
`eb5b6174…`、`modules/vaapi/v4l2_drv_video.so` `701e108f…`。调用方式见
[`../docs/vcp-decode.md`](../docs/vcp-decode.md)。