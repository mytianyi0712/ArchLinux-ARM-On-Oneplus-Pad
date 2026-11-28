# 构建

三个独立部分：UEFI、Linux 内核/模块、boot 镜像。rootfs 不在这个仓库里，
只提供覆盖层。

## 主机依赖

Arch Linux x86_64：

```bash
sudo pacman -S android-tools git python clang lld llvm aarch64-linux-gnu-binutils \
               dtc bc flex bison openssl cpio zstd
```

- 内核要求 `ARCH=arm64 LLVM=1`，否则 `make olddefconfig` 会按 x86 重写 `.config`。
- 主机没有 `bc` 时，用一个只生成 `timeconst.h` 的 shim 放到 `PATH` 前面。
- 构建至少给主机留 4 个线程：16 核用 `-j12`。

### 构建坑（已踩过）

- **复制 `O=` 构建树后清理 `built-in.a`**：某个驱动以前是 `=y`、后来改 `=m` 时，
  `build/<dir>/built-in.a` 和 `.built-in.a.cmd` 仍保留旧对象；重链 `vmlinux` 会继续
  把它内置，随后 `make modules` 的 modpost 报
  `symbol ... exported twice. Previous export was in vmlinux`。处理：删掉对应目录的
  `built-in.a`，跑 `make ... vmlinux` 重链，再 `make ... modules`。
- **单模块 `.ko` 目标会 modpost 失败**：用 `make modules`，不要只 `make path/foo.ko`。
- **Mu_Basecore 必须是 LF**：CRLF 会让 EDK2 BaseTools 解析失败；`BaseTools` 的
  `-Werror` 建议去掉。`aarch64-linux-gnu-` 前缀的工具可从 Arch `extra` 包提取。

## 1. Linux 内核

```bash
# 干净源码
curl -LO https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.3.4.tar.xz
tar -xf linux-7.3.4.tar.xz

./scripts/build-kernel.sh "$PWD/linux-7.3.4"
```

脚本执行：

1. 复制 `kernel/config/opd2407-7.3.4.config` 到 `.config`；
2. 把 `CONFIG_INITRAMFS_SOURCE` 指向 `output/arch-initramfs.cpio`；
3. 按文件名顺序应用 `kernel/patches/01..11`（已应用的会跳过）；
4. `make ARCH=arm64 LLVM=1 olddefconfig` + `Image modules`；
5. 生成 `output/kernel/Image` 和 `output/kernel/opd2407-r220.dtb`。

补丁系列：

| 文件 | 内容 |
|---|---|
| `01-arch-arm64` | `/proc/cpuinfo` 导出 DMI 型号名（设置→关于） |
| `02-clk` | MT6897 topckgen/apmixedsys/mmsys/ufs/vcodec 时钟 |
| `03-display` | mediatek-drm、DSI、DSC、面板、背光 |
| `04-media-camera` | HI846、CAMSV、SENINF、IOMMU/SMI 相关 |
| `05-net-wireless` | mt76 / mt7921soc legacy CE、吞吐修复 |
| `06-bluetooth` | btmtkbeif HCI |
| `07-audio` | MT6897 AFE、MT6368 codec、AW88261、machine |
| `08-iommu-memory` | mtk-iommu、mtk-smi、reserved-memory |
| `09-include` | DT bindings 头、UAPI |
| `10-docs` | 设备树 binding 文档 |
| `11-drivers-other` | regulator、MFD、USB/PHY、firmware、soc 等 |

补丁以 `a/`、`b/` 路径生成，可单独 `patch -p1` 应用。基线是 Linux 7.3.4；
换内核大版本时不要直接套用，先按子系统 rebase。

### 手动构建

```bash
cp kernel/config/opd2407-7.3.4.config linux-7.3.4/.config
for p in kernel/patches/*.patch; do patch -p1 -d linux-7.3.4 < "$p"; done
make -C linux-7.3.4 ARCH=arm64 LLVM=1 olddefconfig
make -C linux-7.3.4 ARCH=arm64 LLVM=1 -j12 Image modules
```

`Image` 约 45 MB，包含内核、内建驱动和内嵌 initramfs。

## 2. 树外模块

```bash
./scripts/build-modules.sh "$PWD/linux-7.3.4"
```

| 目录 | 模块 | 说明 |
|---|---|---|
| `kernel/drivers/camera` | `mtk-seninf`、`mtk-camsv`、`gt9779` | 相机链路；`hi846` 在树内编译 |
| `kernel/drivers/gpu` | `opd_gpu_pwr` | MFG 时钟 + GPUEB 上电 |
| `kernel/drivers/backlight` | `opd_ktz8866_bl` | 双 KTZ8866 |
| `kernel/drivers/charger` | `opd_mt6375` | MT6375 充电/电量 |
| `kernel/drivers/touch` | `opd-touch-p1` | 旧版 NT36532 独立触摸模块（现由面板驱动接管） |

模块必须和运行中的内核同源编译，否则 `insmod` 会报 version magic 不匹配。

## 3. DTB

```bash
cd kernel/dts
python3 patch-dts.py        # 生成 opd2407-frontrear.dts / .dtb
```

`base/opd2407-r215.dts` 是冻结的基线，`patch-dts.py` 做可复现的节点替换：

- SENINF 增加前摄 sink port 和第二个 source port；
- 增加 `camsv@1a102000`（CAMSV C / larb29）；
- 两路 sensor 的 `remote-endpoint` 与方向；
- mdp IOMMU 的 larb 列表改为 `<0x54 0x55 0x77>`，把 larb13/14 留给 disp；
- 288 MHz link frequency、8 MP 模式。

改 DTS 后必须重新生成 DTB 并和内核一起打包；只换 DTB 时可以直接用当前 boot
镜像作 base。

## 4. initramfs

`output/arch-initramfs.cpio` 是当前内核内嵌的 initramfs。源码是
`initramfs/init`（一个静态 busybox 脚本），它负责：

1. 建 USB ACM 串口和 UMS gadget；
2. 清理 `misc` 的 BCB；
3. 等 UFS attach，按 `archroot` label 找根；
4. 失败分段重试，成功 `switch_root`。

重新打包：

```bash
mkdir -p /tmp/initramfs/{bin,dev,proc,sys,tmp}
cp initramfs/init /tmp/initramfs/init
cp /path/to/busybox /tmp/initramfs/bin/busybox
( cd /tmp/initramfs && find . -print0 | cpio --null -o -H newc ) > output/arch-initramfs.cpio
```

内核构建时通过 `CONFIG_INITRAMFS_SOURCE` 嵌入；改完 initramfs 要重编 `Image`。

## 5. boot 镜像

```bash
./scripts/pack-boot.sh \
  --base  output/images/boot-r220-larb29.img \
  --image output/kernel/Image \
  --dtb   output/kernel/opd2407-r220.dtb \
  --out   output/images/boot-custom.img
```

布局：

```text
0x000000  Android boot v4 header + gzip UEFI FD
0x400000  OPDL: magic, Image offset/length, DTB offset/length
0x800000  Image
0x3400000 DTB
0x4000000 end (64 MiB)
```

`mk-boot.py` 会检查 Image/DTB 不越界，并回填 OPDL 表。UEFI FD 保持在
`0x200000`（解压后的 payload 内），打包脚本不改它。

## 6. UEFI

完整步骤见 [`../firmware/README.md`](../firmware/README.md)。要点：

```bash
git clone https://github.com/Project-Silicium/Mu-Silicium.git mu
cd mu && git checkout 964a886f3d1ad3f35137435b11287c8d6827437b
git submodule update --init --recursive

# Mu_Basecore 的本地修改
patch -p1 < ../firmware/source-patches/Mu_Basecore/current-working-tree.patch
cp -a ../firmware/source-patches/Mu_Basecore/new-files/. Mu_Basecore/

# 用 OPD2407 平台包覆盖
rm -rf Platforms/Xiaomi/degasPkg
cp -a ../firmware/degasPkg Platforms/Xiaomi/degasPkg

# Python 环境 + 构建
python3 -m venv /tmp/venv-mu && /tmp/venv-mu/bin/pip install -r pip-requirements.txt
firmware/tools/build_opd.sh control-fd
```

产物在 `mu/Build/degasPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd`。把它放回 boot 镜像
的 UEFI payload 需要重新打包 UEFI 容器；本仓库的 `output/images/*.img` 已经是
包含 UEFI + 内核 + DTB 的完整镜像，日常换内核不必重建 UEFI。

## 7. 验证

```bash
# 主机
sha256sum output/images/boot-custom.img

# 设备（启动后）
uname -r
cat /proc/cmdline
dmesg | grep -E '1e810000.iommu: bound|mtk-camsv|larb29'
cam -l
```

当前基线校验和：

```text
boot-r220-larb29.img       7c030d2e0e3aa1de19ac77e61ffc50812bc3ab5b675c640b4341cf190885c354
Image-r206                 e45fc25f202df5cc085bb428d619951e6357a5fd7af95bc658a4c05a10326a34
opd2407-r220.dtb           efec29b26694b9548d7bc268342be63fea6f35da1901235cd93feb14a5f36f30
SILICIUM_UEFI-...-r214.fd  4d2ecd02a2e3bffcb70a03b1e04ac0d6c966fe8973a9d9fec9375ab305bf3f52
```
