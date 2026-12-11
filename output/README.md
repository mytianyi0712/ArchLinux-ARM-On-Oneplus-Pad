# output（本地预编译产物）

本目录存放**当前基线**的预编译产物（镜像、DTB、内核与模块），用于直接刷机、校验与回滚。
除本说明与 `SHA256SUMS` 外，其余文件均已 `.gitignore`，不进 Git。

## 当前基线：r252-vcp-deps（2026-12-11）

相对 r251 只动 Kconfig，代码与 DTB 未变：`MTK_VCP` / `VIDEO_MEDIATEK_VCP_DEC` 的 `depends on` 改为
`(MTK_IOMMU || MTK_IOMMU_MT6895)`（只认 `MTK_IOMMU` 时，关掉上游 IOMMU 后 `olddefconfig` 会静默丢弃
整套 VCP 配置，树里不产出 `mtk_vcp*.ko`），`MTK_IOMMU_MT6895` 改内建（它 `select MTK_SMI`，取 `=m`
会把 SMI 压成 `=m`，设备没有 `mtk-smi.ko`，`mtk_vcp` 永久 `-EPROBE_DEFER`）。

| 项 | 文件 | SHA256 |
|---|---|---|
| boot 镜像（两槽同用） | `images/boot-r252-vcp-deps.img`（64 MiB） | `2d0c5fb3d4f56d87de1b66b8d79c9cfe6e40963fb92678c97ac13ec5b21570dd` |
| 内核 Image | `kernel/Image`（45,525,504 B） | `235a425f37a66cfbb55cc406d7b85f42b64720b61edc9e5f14c506aa728af200` |
| DTB | `dtb/opd2407-r252-vcp-deps.dtb`（65,374 B，与 r251 逐字节相同） | `6f587a21c70afd22564b860e94367f2631d42b2163714f969d7c72ef1b3662f1` |
| 内树模块安装包（与 Image 同批） | `modules/install/modules-7.3.4.tar`（92 MB，`modules_install` + strip） | `361cedf27e0f2944f36c43132ee12629e74641857ece747abc5b0a609eff431c` |
| UEFI FD（两槽实际来自 a 槽） | `images/SILICIUM_UEFI-opd2407-r249-auditround3.fd`（2 MiB） | `54dad5331f89fd29c304ac887e82212b0aa0c541ea13b107581c5e58621e5614` |
| 回退镜像 | `images/boot-r251-tcpm-quiet.img` | `144c6c330a3f61f72508761ac9c8c4cc3e623536721dda213bbea5c758c2d731` |

上机验证（b 槽，Image `235a425f…` + 新三件套）：`/dev/video0-3` 齐全、`dmesg` 0 条 deferred probe、
1080p 3 帧与 4K 2 帧硬解可见区与软解逐字节一致；a 槽老 Image + 新模块同样正常，两槽 `successful=1`。

> 换 Image 必须同批换 `/lib/modules`（解包 `modules/install/modules-7.3.4.tar` 到 `/` 后 `depmod`），
> 否则 VENC/VDEC 不注册、`/dev/video2` `video3` 消失。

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
├── images/      boot 镜像（r220…r252）、UEFI FD（r214/r239…r249）、历史 Image
├── dtb/         opd2407-r220…r252 DTB（含 r229/r230/r232/r233/r234 实验 DTB）
├── kernel/Image 当前内核（r252-vcp-deps）
├── modules/     audio bt camera core display gpu install leds sensors thermal vcp vaapi wifi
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
  `scripts/release.txt`；**当前是 `r252-vcp-deps`**，改它会改变下一次无参构建的 DTB 名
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