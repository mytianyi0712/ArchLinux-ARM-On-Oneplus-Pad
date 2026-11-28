# Linux 内核（7.3.4）

## 目录

```text
kernel/
├── config/opd2407-7.3.4.config   完整 .config（已含 OPD2407 驱动）
├── patches/                      按子系统拆分的补丁系列
│   ├── 01-arch-arm64.patch
│   ├── 02-clk.patch
│   ├── 03-display.patch
│   ├── 04-media-camera.patch
│   ├── 05-net-wireless.patch
│   ├── 06-bluetooth.patch
│   ├── 07-audio.patch
│   ├── 08-iommu-memory.patch
│   ├── 09-include.patch
│   ├── 10-docs.patch
│   └── 11-drivers-other.patch
├── drivers/                      树外模块源码
│   ├── camera/                   mtk-camsv、mtk-seninf、gt9779（hi846 在树内）
│   ├── gpu/                      opd_gpu_pwr（MFG + GPUEB）
│   ├── backlight/                opd_ktz8866_bl
│   ├── charger/                  opd_mt6375
│   └── touch/                    旧版 opd-touch-p1（已被面板驱动取代）
└── dts/
    ├── base/opd2407-r215.dts     冻结基线
    ├── patch-dts.py              生成 r220 DTS/DTB
    ├── opd2407-frontrear.dts
    └── mk-boot.py                打包 OPDL boot 镜像
```

## 应用与构建

```bash
./scripts/build-kernel.sh /path/to/linux-7.3.4
```

补丁基于 Linux 7.3.4 的干净源码，路径前缀是 `a/`、`b/`，可以单独应用：

```bash
patch -p1 -d linux-7.3.4 < kernel/patches/03-display.patch
```

### 配置要点

- `CONFIG_INITRAMFS_SOURCE` 指向 `output/arch-initramfs.cpio`，构建前由脚本改写；
- `CONFIG_MT7921_SOC=m`、`CONFIG_VIDEO_HI846=m`、`CONFIG_DRM_PANTHOR=m`、
  `CONFIG_SND_SOC_AW88261=m`；
- `CONFIG_ZRAM` 未启用（8 GiB zram 仍待评估）；
- `CONFIG_MTK_DVFSRC` / `CONFIG_INTERCONNECT_MTK` 未启用（功耗阶段 6）。

## 补丁系列内容

| 补丁 | 关键改动 |
|---|---|
| 01 | arm64 `cpuinfo.c` 导出 DMI Processor Version，修复设置→关于的 CPU 名 |
| 02 | MT6897 topckgen/apmixedsys/mmsys/ufs/vcodec/cam/peri_ao 时钟驱动 |
| 03 | mediatek-drm：OVL、DSC、DSI、PHY、panel；120 Hz；背光 |
| 04 | HI846、CAMSV、SENINF、IOMMU/SMI、MTK ISP 相关 |
| 05 | mt76/mt7921soc legacy CE、扫描超时、A-MSDU/BA、160 MHz、吞吐 |
| 06 | `btmtkbeif` HCI、RFCOMM、HID |
| 07 | MT6897 AFE、MT6368 codec、AW88261、machine driver |
| 08 | mtk-iommu 电源状态、mtk-smi、reserved-memory |
| 09/10 | DT binding 头与文档 |
| 11 | regulator、MFD、USB/PHY、firmware、soc、thermal、pinctrl 等 |

完整 diff 约 1.9 MB、253 个文件，基于 r206 内核树生成。

## 树外模块

```bash
./scripts/build-modules.sh /path/to/linux-7.3.4
```

模块必须和运行内核同源编译。相机模块与 DTB 的对应关系见 `docs/status.md`。

## 已知缺口

- `drivers/memory/mtk-smi.c` 的 `mtk_smi_larb_config_port_gen2_general()`
  没有 `larb->mmu == NULL` 保护；当前靠正确 DTB 避免，建议下一版补上。
- CAMSV A / disp larb14 仍不可用，前摄走 CAMSV C。
- VCP/VDEC 固件装载需要 UEFI 阶段预载，内核侧只完成了 rproc/mbox/heap。
- 相机颜色/白平衡未标定（缺 `hi846.yaml`）。

## DTB

```bash
cd dts && python3 patch-dts.py
```

输出 `opd2407-frontrear.dtb`，当前 sha256
`efec29b26694b9548d7bc268342be63fea6f35da1901235cd93feb14a5f36f30`。
`mk-boot.py` 把它和 Image 打进 64 MiB boot 镜像。
