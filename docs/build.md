# 从源码构建

本项目的构建分为三个相对独立的部分：**Linux 内核与模块**、**UEFI 固件**以及最终用于刷机的 **boot 镜像**。仓库不分发完整的 Arch Linux ARM rootfs 镜像，仅在 `rootfs/` 中提供设备专属的配置覆盖层。

## 主机环境与依赖

以 Arch Linux x86_64 作为交叉编译主机时，需要安装以下工具包：

```bash
sudo pacman -S android-tools git python clang lld llvm aarch64-linux-gnu-binutils \
               dtc bc flex bison openssl cpio zstd
```

编译前有几点需要注意：

- **必须指定 `ARCH=arm64 LLVM=1`**：手动调用 `make` 时如果漏掉这两个参数，`olddefconfig` 会按宿主机的 x86_64 架构重写 `.config`。
- **并发线程数**：默认脚本使用 `JOBS=12`（可根据主机核心数调整，建议为桌面保留 2–4 个空闲线程，例如 `JOBS=12 ./scripts/build-kernel.sh ...`）。
- **缺少 `bc` 时的替代方案**：极简构建环境中如果无法安装 `bc`，可以放一个只负责生成 `timeconst.h` 的兼容脚本到 `PATH` 最前方。

### 常见构建注意事项

- **复用构建树后清理残留的 `built-in.a`**：如果某个驱动之前配置为 `=y`（编入内核），后来改为 `=m`（独立模块），对应子目录下的 `built-in.a` 和 `.built-in.a.cmd` 可能仍保留着旧目标文件，导致重链 `vmlinux` 时把它再次打包进去，随后 `modpost` 会报错 `symbol ... exported twice. Previous export was in vmlinux`。遇到这种情况时，删除对应目录的 `built-in.a`，重新执行 `vmlinux` 链接后再编模块即可。
- **不要单独编译单个 `.ko` 目标**：使用 `make path/foo.ko` 往往会因为缺少完整的 `Module.symvers` 上下文而触发 `modpost` 失败，请统一使用 `make modules` 或仓库提供的 `./scripts/build-modules.sh`。
- **UEFI 编译环境要求**：`Mu_Basecore` 下的文件必须保持 LF 换行符（CRLF 会让 EDK2 BaseTools 解析失败）；部分较新编译器下建议去掉 `BaseTools` 的 `-Werror` 标志。

---

## 1. 编译 Linux 内核与内树模块

```bash
# 下载干净的 Linux 7.3.4 源码
curl -LO https://cdn.kernel.org/pub/linux/kernel/v7.x/linux-7.3.4.tar.xz
tar -xf linux-7.3.4.tar.xz

# 在仓库根目录执行（也可使用 make kernel KDIR=...）
./scripts/build-kernel.sh "$PWD/linux-7.3.4"
```

`build-kernel.sh` 会自动完成以下工作：

1. 将 `kernel/config/opd2407-7.3.4.config` 复制为内核目录的 `.config`；
2. 将 `CONFIG_INITRAMFS_SOURCE` 指向仓库中的 `output/arch-initramfs.cpio`；
3. 按编号顺序打入 `kernel/patches/01..12` 及 Wi-Fi 校准缓存补丁 `05b`（检测到已应用的补丁会自动跳过）；
4. 执行 `make ARCH=arm64 LLVM=1 olddefconfig` 并编译 `Image` 与内树模块；
5. 重新生成设备树：`Image` 复制到 `output/kernel/Image`，DTB 复制到 `output/dtb/opd2407-r221.dtb`。

### 内核补丁系列概览

所有补丁均以标准 `a/`、`b/` 前缀生成，针对干净的 Linux 7.3.4 源码树可直接用 `patch -p1` 应用。如果未来需要升级内核大版本，请先按子系统逐个 rebase，不要直接强行套用。

| 补丁文件 | 主要改动内容 |
|---|---|
| `01-arch-arm64.patch` | 通过 `/proc/cpuinfo` 导出 DMI 处理器型号名，供系统设置读取 |
| `02-clk.patch` | MT6897 `topckgen`、`apmixedsys`、`mmsys`、`ufs` 与 `vcodec` 等时钟驱动 |
| `03-display.patch` | `mediatek-drm`、DSI、DSC、面板与背光相关改动（120 Hz） |
| `04-media-camera.patch` | HI846 传感器、CAMSV、SENINF 及相机 IOMMU/SMI 适配 |
| `05-net-wireless.patch` | `mt76` / `mt7921soc` legacy CE 命令层、扫描超时与吞吐修复 |
| `05b-wifi-calibration-cache.patch` | Wi-Fi 校准缓存：保存并复用完整 176128 字节 EMI 校准负载（缓存文件魔数 `CAL1`，恢复用 `USE_BACKUP 0x02`，ROM `RECAL` 兜底），debugfs `mt7921soc/cal_cache`；操作记录见 [`wifi-calibration-cache.md`](wifi-calibration-cache.md) |
| `06-bluetooth.patch` | `btmtkbeif` HCI、RFCOMM 与 HID 支持 |
| `07-audio.patch` | MT6897 AFE、MT6368 编解码器、AW88261 功放及声卡 machine 驱动 |
| `08-iommu-memory.patch` | `mtk-iommu`、`mtk-smi` 与 `reserved-memory` 适配 |
| `09-include.patch` | 设备树 binding 头文件与 UAPI 定义 |
| `10-docs.patch` | 设备树 binding 文档补充 |
| `11-drivers-other.patch` | Regulator、MFD、USB/PHY、firmware 与 SoC 等其余外设支持 |
| `12-thermal-dvfs.patch` | MT6897 LVTS 热传感器：三域 data/ops（MCU `0x10316000` / AP `0x10315000` / GPU `0x13ff0000`）、EDATA 校准（golden=57）、v2 温度公式、AP 域跳过 IRQ 264 改为轮询 |

### 手动编译参考

如果需要手动微调内核配置，可以按如下步骤执行：

```bash
cp kernel/config/opd2407-7.3.4.config linux-7.3.4/.config
for p in kernel/patches/*.patch; do patch -p1 -d linux-7.3.4 < "$p"; done
make -C linux-7.3.4 ARCH=arm64 LLVM=1 olddefconfig
make -C linux-7.3.4 ARCH=arm64 LLVM=1 -j12 Image modules
```

生成的 `Image` 体积约为 45 MB（已包含内建驱动与压缩后的 initramfs）。

---

## 2. 编译树外驱动模块

```bash
./scripts/build-modules.sh /path/to/linux-7.3.4
# 或：make modules KDIR=/path/to/linux-7.3.4
```

树外模块必须使用与目标内核完全同源且配置一致的源码树编译，否则加载时会因为 `vermagic` 不匹配而失败。产物会收集至 `output/modules/` 下对应的子目录：

| 源码目录 | 编译产物 | 说明 |
|---|---|---|
| `kernel/drivers/camera` | `mtk-seninf.ko`、`mtk-camsv.ko`、`gt9779.ko` | 相机链路模块（`hi846.ko` 在内核树内编译） |
| `kernel/drivers/gpu` | `opd_gpu_pwr.ko` | MFG 时钟控制与 GPUEB 上电管理 |
| `kernel/drivers/backlight` | `opd-ktz8866-bl.ko` | 双 KTZ8866 硬件 I2C 背光驱动 |
| `kernel/drivers/charger` | `opd-mt6375.ko` | MT6375 充电与电量计驱动 |
| `kernel/drivers/touch` | `opd-touch-p1.ko` | 早期独立的 NT36532 触摸驱动（现已由面板驱动接管，仅留档） |

### 2.1 LVTS 热传感器模块（内树，单独编译）

`scripts/build-modules.sh` 还会检查内核树中是否存在 `drivers/thermal/mediatek/lvts_thermal.c`，并用 `M=` 单独编译这个内树模块（要求配置里 `CONFIG_MTK_LVTS_THERMAL=m`，补丁 `12` 已打入）：

```bash
make -C /path/to/linux-7.3.4 M=/path/to/linux-7.3.4/drivers/thermal/mediatek \
     ARCH=arm64 LLVM=1 -j12 modules
mkdir -p output/modules/thermal
cp /path/to/linux-7.3.4/drivers/thermal/mediatek/lvts_thermal.ko output/modules/thermal/
```

安装到设备：

```bash
install -Dm644 output/modules/thermal/lvts_thermal.ko \
    /lib/modules/7.3.4/extra/thermal/lvts_thermal.ko
depmod -a 7.3.4
systemctl restart opd-thermal.service     # 未安装服务时直接 modprobe lvts_thermal
```

顺序要点：udev 会在开机早期按 OF modalias 自动加载 `lvts_thermal`，此时 GPUEB 尚未给 MFG 域上电，GPU 域 probe 返回 `-EIO`，只有 CPU/SoC 温区注册。`opd-thermal.service` 必须 `After=opd-gpu.service`，并在 `ExecStartPre` 里 `modprobe -r lvts_thermal`，再 `modprobe lvts_thermal`，GPU 域才能成功；判断依据是 `dmesg | grep lvts` 出现三个域的 probe 记录、`/sys/class/thermal` 下有 31 个温区。

### 2.2 opd-sched（Python 守护进程，无编译步骤）

```bash
# 主机侧仅需 Python 3.11+ 做语法与单测校验
python3 -m unittest discover -s userspace/opd-sched/tests -v

# 设备侧安装（会写入 /usr/local/sbin、/usr/local/lib/opd-sched、
# /etc/opd/sched.toml 与 opd-sched.service，并 enable --now）
./userspace/opd-sched/install.sh
```

默认 `sched.toml` 中所有规则 `enabled=false`，安装后不会接管任何进程；编辑 `/etc/opd/sched.toml` 后由 inotify 自动重载，也可 `systemctl reload opd-sched`。配置校验与状态查看：

```bash
opd-sched --config /etc/opd/sched.toml --check
opd-sched --status
```

---

## 3. 生成设备树（DTB）

```bash
cd kernel/dts
python3 patch-dts.py        # 生成 opd2407-frontrear.dts 与 opd2407-frontrear.dtb
# 或在根目录直接执行：make dtb
```

`kernel/dts/base/opd2407-r215.dts` 是冻结的基线源文件，`patch-dts.py` 在此基础上以脚本化方式完成前后摄端点配置、CAMSV C（`camsv@1a102000` / larb29）接入、`mdp` IOMMU larb 列表修正（改为 `<0x54 0x55 0x77>`，避免与显示 IOMMU 争抢 larb13/14）、288 MHz 链路频率，以及 3 个 `lvts` 节点、30 个温区与 42 条 cooling-map 的生成。`build-kernel.sh` 会把结果复制为 `output/dtb/opd2407-r221.dtb`。

只调整设备树时无需重编整个内核，重新生成 DTB 后直接以现有 `boot` 镜像为底包重新打包即可。

---

## 4. 重新打包 initramfs（可选）

`output/arch-initramfs.cpio` 是当前随内核嵌入的 initramfs 归档。如果你修改了 `initramfs/init`，需要先重新打包 `.cpio`，再重新编译内核 `Image` 使其生效：

```bash
mkdir -p /tmp/opd-initramfs/{bin,dev,proc,sys,tmp}
cp initramfs/init /tmp/opd-initramfs/init
cp /path/to/aarch64-static-busybox /tmp/opd-initramfs/bin/busybox
( cd /tmp/opd-initramfs && find . -print0 | cpio --null -o -H newc ) > output/arch-initramfs.cpio
```

---

## 5. 打包 64 MiB boot 镜像

```bash
./scripts/pack-boot.sh \
  --base  output/images/boot-r221-thermal.img \
  --image output/kernel/Image \
  --dtb   output/dtb/opd2407-r221.dtb \
  --out   output/images/boot-custom.img
```

`base` 决定镜像里保留的 UEFI FD：刷 `boot_b` 用 `boot-r221-thermal.img`，刷 `boot_a` 用 `boot-r221-thermal-a.img`（两者只差这一块 UEFI FD，`Image`/`DTB` 载荷相同）。`pack-boot.sh` 调用 `kernel/dts/mk-boot.py`，将新的 `Image` 与 `DTB` 写入 64 MiB 镜像的固定偏移并更新 `0x700000` 处的 OPDL 描述表，同时校验各区域不会越界：

```text
0x0000000  Android Boot v4 头部 + gzip 压缩的 UEFI FD（从 base 镜像保留）
0x0700000  OPDL 描述表（magic "OPDL"，记录 Image 与 DTB 的偏移和长度）
0x0800000  ARM64 Linux Image（最大可用空间至 0x3400000）
0x3400000  DTB
0x4000000  镜像结束（总计 64 MiB）
```

---

## 6. 编译 UEFI（可选）

日常更换内核与设备树不需要重新编译 UEFI。如需修改 UEFI 平台代码，详细步骤请参考 [`../firmware/README.md`](../firmware/README.md)。简要流程如下：

```bash
git clone https://github.com/Project-Silicium/Mu-Silicium.git mu
cd mu && git checkout 964a886f3d1ad3f35137435b11287c8d6827437b
git submodule update --init --recursive

# 应用 Mu_Basecore 本地补丁并替换 degasPkg 平台包
patch -p1 < ../firmware/source-patches/Mu_Basecore/current-working-tree.patch
cp -a ../firmware/source-patches/Mu_Basecore/new-files/. Mu_Basecore/
rm -rf Platforms/Xiaomi/degasPkg
cp -a ../firmware/degasPkg Platforms/Xiaomi/degasPkg

# 安装 Python 构建依赖并编译 FD
python3 -m venv /tmp/venv-mu
/tmp/venv-mu/bin/pip install -r pip-requirements.txt
../firmware/tools/build_opd.sh
```

编译生成的固件位于 `mu/Build/degasPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd`。

---

## 7. 构建后校验

打包完镜像并在设备启动后，可按如下方式核对版本与关键链路：

```bash
# 主机侧核对 output/SHA256SUMS（含 r220 回滚基线与 r221 新增产物）
make check

# 主机侧确认自建镜像哈希
sha256sum output/images/boot-custom.img

# 设备启动后检查内核版本、启动参数与相机 IOMMU 绑定状态
uname -r
cat /proc/cmdline
dmesg | grep -E '1e810000.iommu: bound|mtk-camsv|larb29'
cam -l
```

当前预编译基线（r221）的 SHA256 校验和：

```text
boot-r221-thermal.img            02298b6f23cbdec9ea618485a2af92cf66e3b973cafdfb1fa1e4e22038435664   (boot_b)
boot-r221-thermal-a.img          cb66dd5e2c5c3b191d0d1de7756dd1a93f40d36ecc7b7c4c1293bcf414cc42dc   (boot_a)
Image-r206                       e45fc25f202df5cc085bb428d619951e6357a5fd7af95bc658a4c05a10326a34
opd2407-r221.dtb                 e2a7410493afb4d4442f4f12af2a3da1d98ba26640d17c0977fdbaf3e4b550c9
lvts_thermal.ko                  a6154318901d8f47a5b91a94258d5f44a1b612554f93d03e1f7d9a2e28095b51
opd2407-r220.dtb (回滚)           efec29b26694b9548d7bc268342be63fea6f35da1901235cd93feb14a5f36f30
```

`output/SHA256SUMS` 已包含 r220 回滚基线与 r221 新增产物（两个 boot 变体、r221 DTB、`lvts_thermal.ko`），`make check` 会一起校验。
