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
- **缺少 `bc` 时的替代方案**：极简构建环境中如果无法安装 `bc`，可以放一个只负责生成 `timeconst.h` 的兼容脚本到 `PATH` 最前方；`build-kernel.sh` 与 `build-modules.sh` 在需要重建内核模块符号表时会先检查 `bc`，缺失时直接报错而不是在 Kbuild 深处失败。

### 常见构建注意事项

- **`Module.symvers` 必须包含内树模块导出**：外部模块（`opd-flash`、`mtk-vcp-vdec`）链接时只读内核树顶层的 `Module.symvers`。增量 `make Image` 可能把它重写成只有 `vmlinux` 导出的版本；如果内树模块已是最新，随后的 `make modules` 会跳过 `modpost`，符号表里就没有 `v4l2_flash_init`、`v4l2_device_register` 等条目，外部模块会报 `undefined!`。`build-kernel.sh` 在 `make Image modules` 前删除旧符号表，强制完整 `modpost`；`build-modules.sh` 也会检查 `modules.order` 与符号表，缺失时自动补一次 `make modules`。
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

1. 先把 `initramfs/init` 重新打包成 `build/arch-initramfs.cpio`（见 4. 节），并校验归档里的 `init` 与源码 sha256 一致；`build/` 是构建产物目录，已发布基线里的 `output/arch-initramfs.cpio` 不会被改写；
2. 将 `kernel/config/opd2407-7.3.4.config` 复制为内核目录的 `.config`；
3. 将 `CONFIG_INITRAMFS_SOURCE` 指向刚重建的 `build/arch-initramfs.cpio`，并把本次 `RELEASE` 写成 `CONFIG_LOCALVERSION="-$RELEASE"`、关闭 `CONFIG_LOCALVERSION_AUTO`，使 `kernelrelease` 唯一（如 `7.3.4-r254-audit-fixes`）；
4. 按 `scripts/patch-order.txt` 的显式顺序打入 `kernel/patches/` 下的全部补丁（以清单为准；检测到已应用的补丁会自动跳过，并在 `build/stamps/<内核树绝对路径哈希>` 记一份幂等戳，避免二次运行时被后续本地修改干扰；戳记不写进内核树，拷贝出去的树不会继承"已打过"的假象）；
5. 执行 `make ARCH=arm64 LLVM=1 olddefconfig` 后运行 `prepare` 同步 `auto.conf`，核对 `kernelrelease` 等于 `7.3.4-<RELEASE>`，再编译 `Image` 与内树模块；
6. 重新生成设备树：`Image` 复制到 `output/kernel/Image`，DTB 复制到 `output/dtb/opd2407-<RELEASE>.dtb`（`RELEASE` 来自 `scripts/release.txt`，当前 `r254-audit-fixes`，可用第二个参数或 `RELEASE=` 覆盖；重建旧基线时用 `RELEASE=` 显式传名，不要为此改 `release.txt`——改了会让下一次无参构建覆盖已发布的 DTB 名）；
7. 用 `scripts/update-sums.sh`（或 `make sums`）把本次重建的 `kernel/Image` 与 DTB 写回 `output/SHA256SUMS`。`make check` 只校验不改写，所以过期/被改的产物会直接失败。清单分两份：`output/SHA256SUMS` 是当前基线，`output/SHA256SUMS.history` 收调试产物与旧基线；两者都会被校验，“产物在盘上但两份清单都没登记”会直接报错。

> **补丁顺序**：不要再用 `for p in kernel/patches/*.patch`。glob 的排序受 locale 影响，在 `zh_CN.UTF-8` 下 `05b-...` 会排在 `05-net-wireless.patch` 之前，而 `05b` 依赖 `05` 用 `/dev/null ->` 新建的 `soc.c/soc.h`，干净树必然失败。唯一事实来源是 `scripts/patch-order.txt`。补丁建立在更早补丁之上时，行尾用 `# needs: 更早的补丁` 声明；`scripts/check-order-deps.py` 会找出"两个补丁改同一文件却没声明依赖"的情况并报错，把顺序改坏时它直接指出是哪个文件、该补到谁后面。`make check-patches` 会检查清单与目录一致。`make check-patches TREE=/path/to/clean-7.3.4` 还会在临时 overlay 上建一个一次性 git 仓库，用 `git am` 按顺序把全系列重放成 25 个 commit，并核对 commit 数与工作区干净。

### 可复现构建

两次全新构建能否得到逐字节相同的 `Image`，取决于构建脚本给 kbuild 喂了什么。`build-kernel.sh` 与 `build-modules.sh` 都会导出下列变量（`SOURCE_DATE_EPOCH` 取当前提交时间，没有 git 时回退到一个固定值）：

```bash
export SOURCE_DATE_EPOCH="$(git log -1 --pretty=%ct 2>/dev/null || echo 1765339200)"
export KBUILD_BUILD_TIMESTAMP="$(date -u -d "@$SOURCE_DATE_EPOCH" '+%Y-%m-%d %H:%M:%S UTC' 2>/dev/null)"
export KBUILD_BUILD_USER=opd2407 KBUILD_BUILD_HOST=opd2407
export KCFLAGS="-ffile-prefix-map=$KDIR=."
```

实测（Linux 7.3.4 + 本地 LLVM 工具链）：

| 场景 | 结果 |
|---|---|
| 同一路径连续两次全新构建 | `Image` 逐字节相同（`80f931dd…`） |
| 不同路径两次全新构建 | 只差 4 段共 80 字节，全部位于 GNU build-id note（`lld` 对输入路径取哈希）；其余字节完全相同 |

所以**同机同路径重建得同字节**是能做到且必须保住的；**换路径不能**。要复现别人的 `Image`，除工具链版本外还要用同一个源码路径。发布时记录的是编译机与工具链版本（`clang --version`、`ld.lld --version`），路径这一项写进本节即可。

> 注意 `KBUILD_BUILD_TIMESTAMP` 之前由内核自己取当前时间、且继承调用者的 `KCFLAGS`，导致两次构建必然不同、还会把外部编译参数混进来。

### 内核补丁系列概览

所有补丁都是 `git format-patch` 邮件（`From` / `Subject: [PATCH nn/25]` / `Signed-off-by`，新文件 `new file mode` + `--- /dev/null`），共 25 个，基于干净的 Linux 7.3.4 源码树可直接用 `git am` 顺序重放。不要用 `patch(1)`：它会对上下文做模糊匹配，基线一偏移就会半途错位地“成功”；`git apply` / `git am` 不做模糊匹配。如果未来需要升级内核大版本，请先按子系统逐个 rebase，不要直接强行套用。

| 补丁文件 | 主要改动内容 |
|---|---|
| `01-arch-arm64.patch` | 通过 `/proc/cpuinfo` 导出 DMI 处理器型号名，供系统设置读取 |
| `02-clk.patch` | MT6897 `topckgen`、`apmixedsys`、`mmsys`、`ufs` 与 `vcodec` 等时钟驱动 |
| `03-display.patch` | `mediatek-drm`、DSI、DSC、面板与背光相关改动（120 Hz） |
| `04-media-camera.patch` | HI846 传感器、CAMSV、SENINF 及相机 IOMMU/SMI 适配 |
| `05-net-wireless.patch` | `mt76` / `mt7921soc` legacy CE 命令层、扫描超时与吞吐修复 |
| `05b-wifi-calibration-cache.patch` | Wi-Fi 校准缓存：保存并复用完整 176128 字节 EMI 校准负载（缓存文件魔数 `CAL1`，恢复用 `USE_BACKUP 0x02`，ROM `RECAL` 兜底），debugfs `mt7921soc/cal_cache`；同一补丁还带 `mt7921soc` 的 TX/RX 停顿看门狗与 WF 重启上限（R3 修正 RX 判据与“先断电再拒绝”）。操作记录见 [`wifi-calibration-cache.md`](wifi-calibration-cache.md) |
| `06-bluetooth.patch` | `btmtkbeif` HCI、RFCOMM 与 HID 支持 |
| `07-audio.patch` | MT6897 AFE、MT6368 编解码器、AW88261 功放及声卡 machine 驱动 |
| `08-iommu-memory.patch` | `mtk-iommu`、`mtk-smi` 与 `reserved-memory` 适配 |
| `09-include.patch` | 设备树 binding 头文件与 UAPI 定义 |
| `10-docs.patch` | 设备树 binding 文档补充 |
| `11-drivers-other.patch` | Regulator、MFD、USB/PHY、firmware 与 SoC 等其余外设支持 |
| `12-thermal-dvfs.patch` | MT6897 LVTS 热传感器：三域 data/ops（MCU `0x10316000` / AP `0x10315000` / GPU `0x13ff0000`）、EDATA 校准（golden=57）、v2 温度公式、AP 域跳过 IRQ 264 改为轮询 |
| `13-rtc-pm-relax.patch` | RTC 唤醒闹钟中断后调 `pm_relax()`，否则系统停在“无法挂起”状态 |
| `14-spmi-mt6897.patch` | MT6897 是 SPMI 2.0，PMIF/SPMI master 寄存器布局与 MT8195/MT8196 相同；与之不同的是它只有一条总线，节点上带 MMIO 范围 |
| `15-spmi-keys-irq.patch` | MT6363 无 mainline `mtk-pmic-keys` 入口且 DT 未接 PMIC 中断线，默认轮询去抖后的状态寄存器，DT 给了中断时改用 IRQ |
| `16-camera-hi846-stream-guard.patch` | HI846 忽略重复的 stream on/off 并跟踪电源轨阶段，避免陈旧帧中断把管线卡死 |
| `17-venc-frontend.patch` | VCP VENC 前端（`mtk_vcp_venc` 与硬件 ops） |
| `18-dvfsrc-mt6897.patch` | DVFSRC 的 MT6983 式寄存器表与 OPP 描述，带可选 `no_start` 模式 |
| `19-dvfsrc-regulator-mt6897.patch` | VCORE / VCORE_SSHUB / VGPU 三个经 DVFSRC 的稳压器 |
| `20-interconnect-mt6897.patch` | 按 mt8196 写法补 MT6897 的 interconnect provider |
| `21-venc-icc-consumer.patch` | VENC 改为 ICC consumer 投票带宽，不再直接写 EMI 寄存器 |
| `22-display-icc-consumer.patch` | 显示控制器改为 ICC consumer 投票带宽 |
| `23-dvfsrc-delayed-start.patch` | DVFS 投票推迟到 `delayed_work`，等稳压器与 consumer 注册完再启动 |
| `24-dvfsrc-vote-start-panic.patch` | 首次投票前经 SMC 暂停 VCOREFS，并注册 panic notifier，让“初始化前投票”干净报错而不是 panic |

### 手动编译参考

如果需要手动微调内核配置，可以按如下步骤执行：

```bash
cp kernel/config/opd2407-7.3.4.config linux-7.3.4/.config
# 顺序必须读 scripts/patch-order.txt，不要用 glob（见上文“补丁顺序”）
# git apply 不做模糊匹配：基线偏移会直接失败，而不是半途“成功”
sed -e 's/#.*//' -e 's/[[:space:]]//g' -e '/^$/d' scripts/patch-order.txt \
  | while read -r p; do git -C linux-7.3.4 apply -p1 "kernel/patches/$p"; done
sed -i -e 's#^CONFIG_LOCALVERSION=.*#CONFIG_LOCALVERSION="-r254-audit-fixes"#' \
    -e 's#^CONFIG_LOCALVERSION_AUTO=.*#CONFIG_LOCALVERSION_AUTO=n#' linux-7.3.4/.config
make -C linux-7.3.4 ARCH=arm64 LLVM=1 olddefconfig
make -C linux-7.3.4 ARCH=arm64 LLVM=1 prepare
# 删掉旧符号表，确保这次 modpost 同时写入 vmlinux 与内树模块导出
rm -f linux-7.3.4/Module.symvers linux-7.3.4/vmlinux.symvers
make -C linux-7.3.4 ARCH=arm64 LLVM=1 -j12 Image modules
```

生成的 `Image` 体积约为 45 MB（已包含内建驱动与压缩后的 initramfs）。手工流程同样要先按 4. 节重建 `build/arch-initramfs.cpio` 并把 `CONFIG_INITRAMFS_SOURCE` 指过去，否则 `Image` 里嵌的是旧 init。

---

## 2. 编译树外驱动模块

```bash
./scripts/build-modules.sh /path/to/linux-7.3.4
# 或：make modules KDIR=/path/to/linux-7.3.4
```

树外模块必须使用与目标内核完全同源且配置一致的源码树编译，否则加载时会因为 `vermagic` 不匹配而失败。产物会收集至 `output/modules/` 下对应的子目录：

| 源码目录 | 编译产物 | 说明 |
|---|---|---|
| `kernel/drivers/camera` | `mtk-seninf.ko`、`mtk-camsv.ko`、`gt9779.ko` | 相机链路模块（`hi846.ko` 在内核树内编译，需在设备端由模块加载流程提供） |
| `kernel/drivers/gpu` | `opd_gpu_pwr.ko` | MFG 时钟控制与 GPUEB 上电管理 |
| `kernel/drivers/backlight` | `opd-ktz8866-bl.ko` | 双 KTZ8866 硬件 I2C 背光驱动（产物收到 `output/modules/core/`） |
| `kernel/drivers/charger` | `opd-mt6375.ko`、`opd-sc8547a.ko` | MT6375 充电与电量计、SC8547A SuperVOOC 驱动（产物收到 `output/modules/core/`） |
| `kernel/drivers/thermal-probe` | `opd_lvts_probe.ko` | LVTS 只读寄存器探针（调试用，产物收到 `output/modules/thermal/`） |
| `kernel/drivers/sensors` | `opd-sensors.ko` | BMI3xy IMU + STK37660 ALS 传感器驱动 |
| `kernel/drivers/wifi` | `opd-wifi-dump.ko` | Wi-Fi 调试采集辅助模块 |
| `kernel/drivers/flash` | `opd-flash.ko` | PWM LED flash class + V4L2 flash 驱动（产物收到 `output/modules/leds/`） |

脚本对模块目录的处理（审计 §2.9）：

- **目录缺失不再静默跳过**：任一 `kernel/drivers/<d>/Makefile` 不存在就报错退出；确实要跳过的临时场景可加 `--lenient`（或 `MODULES_LENIENT=1`）。
- **构建前清理旧 `.ko`**：源码目录与 `output/modules/<sub>/` 里该目录声明过的 `.ko` 先删除，重命名/删除的模块不会残留下来被误装。
- **构建后逐个校验**：每个 `obj-m` 声明的 `.ko` 都必须存在，若有 `modinfo` 还会核对 `vermagic` 与内核树 `kernelrelease` 一致。
- `touch` **不在此列表**：`kernel/drivers/touch/` 是 r215 旧副本，现役触摸驱动随 `03-display.patch` 走面板驱动；该目录的 `Makefile` 只有一句 `$(error ...)`，防止 `make M=... modules` 重新产出可被误装的旧 `.ko`（审计 §2.4）。

### 2.0 Image 与全部模块必须按唯一 kernelrelease 同批安装

`build-kernel.sh` 会把本次 `RELEASE` 写入 `CONFIG_LOCALVERSION="-<RELEASE>"`（同时关闭 `LOCALVERSION_AUTO`），例如 `7.3.4-r254-audit-fixes`。模块目录必须随内核版本变化；继续复用 `7.3.4` 会让旧 r252 的 `extra/wifi/` 等模块与新包并存，`modprobe` 可能选中旧模块并导致 Wi-Fi/probe 失败（发布审计 RC-15）。`build-modules.sh` 因此拒绝打包没有 localversion 后缀的裸 `7.3.4`。

`CONFIG_MTK_VCP=m` 的三个模块（`mtk_vcp.ko`、`mtk-vcp-vdec.ko`、`mtk-vcp-venc.ko`）属于内树模块；`build-modules.sh` 默认会把它们与全部树外模块装进同一份干净安装包（`--no-install-pkg` 可跳过）：

```bash
./scripts/build-modules.sh /path/to/linux-7.3.4
# -> output/modules/install/modules-7.3.4-<RELEASE>.tar
#    干净 stage：modules_install + strip 内树模块；声明的树外模块装到 extra/<分类>/

# 包内成员是 lib/modules/7.3.4-<RELEASE>/…，直接解到 /，再 depmod
rel="7.3.4-<RELEASE>"
tar -xf "output/modules/install/modules-$rel.tar" -C /
depmod "$rel"
```

打包前脚本会运行安全门 `scripts/check-modules-package.py`：检查 tar 只含 `lib/modules/<release>/` 下的普通文件/目录且无 `build`/`source` 链接，拒绝同名模块和未声明的 `extra/` 残留，确认设备关键模块的规范路径、`vermagic`、设备 modalias alias 唯一性，并用离线 `depmod -b <root> <release>` + `modprobe --show-depends` 验证解析到规范路径。设置 `OPD_BASELINE_MODULES_TAR=/path/to/modules-7.3.4.tar.gz` 可先在旧模块根上叠加新包再检查；`make check-package-selftest` 会额外注入两个旧 Wi-Fi PMIF 模块验证门禁拒绝它们。

脚本还会核对包里确实有 `modules.builtin`、`modules.order` 与 `mtk_vcp.ko`，缺任何一项就失败——这三种文件正是一次手工 `cp` 最容易漏掉的。**不要**再把 `output/modules/*/*.ko` 手工复制到 `/lib/modules/<release>/extra/`；发布安装只从干净 tar 包解出并 `depmod`。

两个容易踩的坑（`f6e1ba6` 修的就是这两个）：

- `MTK_VCP` 与 `VIDEO_MEDIATEK_VCP_DEC` 的 `depends on` 必须写成 `(MTK_IOMMU || MTK_IOMMU_MT6895)`。只写 `MTK_IOMMU` 时，`olddefconfig` 会静默丢掉整套 VCP 配置，树里根本不产出这三个 `.ko`，看起来像“模块没装上”，实际是没编。
- `MTK_IOMMU_MT6895` 是 tristate 且 `select MTK_SMI`。它取 `=m` 会把 `CONFIG_MTK_SMI=y` 压成 `=m`，而设备上没有 `mtk-smi.ko`，SMI 设备全部不绑定，`mtk_vcp` 的 probe 在 `device_is_bound()` 处永久 `-EPROBE_DEFER`。配置里保持 `CONFIG_MTK_IOMMU_MT6895=y`。

手工 `cp` 三个 `.ko` 而不跑 `modules_install` 时，`/lib/modules/<release>/` 缺 `modules.builtin` 与 `modules.order`，`depmod` 会报三条 warning；模块仍能加载，但这种目录结构不能当作发布形态。

### 2.1 LVTS 热传感器模块（内树，单独编译）

`scripts/build-modules.sh` 还会检查内核树中是否存在 `drivers/thermal/mediatek/lvts_thermal.c`，并用 `M=` 单独编译这个内树模块（要求配置里 `CONFIG_MTK_LVTS_THERMAL=m`，补丁 `12` 已打入）：

```bash
make -C /path/to/linux-7.3.4 M=/path/to/linux-7.3.4/drivers/thermal/mediatek \
     ARCH=arm64 LLVM=1 -j12 modules
mkdir -p output/modules/thermal
cp /path/to/linux-7.3.4/drivers/thermal/mediatek/lvts_thermal.ko output/modules/thermal/
```

发布安装包已把 LVTS 放在规范路径 `/lib/modules/<release>/kernel/drivers/thermal/mediatek/lvts_thermal.ko`，`opd-thermal.service` 的 `ConditionPathExists` 也指向该路径，不需要再复制到 `extra/thermal/`。仅在临时调试单个模块时使用：

```bash
rel="$(uname -r)"
install -Dm644 output/modules/thermal/lvts_thermal.ko \
    "/lib/modules/$rel/kernel/drivers/thermal/mediatek/lvts_thermal.ko"
depmod -a "$rel"
systemctl restart opd-thermal.service     # 未安装服务时直接 modprobe lvts_thermal
```

顺序要点：udev 会在开机早期按 OF modalias 自动加载 `lvts_thermal`，此时 GPUEB 尚未给 MFG 域上电，GPU 域 probe 返回 `-EIO`，只有 CPU/SoC 温区注册。`opd-thermal.service` 必须 `After=opd-gpu.service`，并在 `ExecStartPre` 里 `modprobe -r lvts_thermal`，再 `modprobe lvts_thermal`，GPU 域才能成功；判断依据是 `dmesg | grep lvts` 出现三个域的 probe 记录、`/sys/class/thermal` 下有 31 个温区。

### 2.2 zram/zsmalloc（内树，交换设备）

`opd-zram.service` 依赖内树模块 `zram.ko` 与 `zsmalloc.ko`（配置 `CONFIG_ZRAM=m` / `CONFIG_ZSMALLOC=m`）。`scripts/build-modules.sh` 会从同一棵内核树用 `M=` 编译它们，并发布到 `output/modules/core/`：

```bash
make -C /path/to/linux-7.3.4 M=/path/to/linux-7.3.4/mm ARCH=arm64 LLVM=1 -j12 modules
make -C /path/to/linux-7.3.4 M=/path/to/linux-7.3.4/drivers/block/zram \
     ARCH=arm64 LLVM=1 -j12 modules
```

发布安装包同样已包含规范路径 `/lib/modules/<release>/kernel/mm/zsmalloc.ko` 与 `kernel/drivers/block/zram/zram.ko`，无需手工复制。临时调试时：

```bash
rel="$(uname -r)"
install -Dm644 output/modules/core/zsmalloc.ko "/lib/modules/$rel/kernel/mm/zsmalloc.ko"
install -Dm644 output/modules/core/zram.ko \
    "/lib/modules/$rel/kernel/drivers/block/zram/zram.ko"
depmod -a "$rel"
systemctl restart opd-zram.service
swapon --show                 # 期望 /dev/zram0 4G PRIO 100
```

模块缺失不会阻塞启动：`opd-zram.service` 只记录 `zram module unavailable` 后退出，平板继续以无 swap 状态运行。用 `journalctl -u opd-zram` 与 `modinfo zram` 定位。

### 2.3 opd-sched（Python 守护进程，无编译步骤）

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

`kernel/dts/base/opd2407-r215.dts` 是冻结的基线源文件，`patch-dts.py` 在此基础上以脚本化方式完成前后摄端点配置、CAMSV C（`camsv@1a102000` / larb29）接入、`mdp` IOMMU larb 列表修正（改为 `<0x54 0x55 0x77>`，避免与显示 IOMMU 争抢 larb13/14）、288 MHz 链路频率，以及 3 个 `lvts` 节点、30 个温区与 42 条 cooling-map 的生成。`build-kernel.sh` 会把结果复制为 `output/dtb/opd2407-<RELEASE>.dtb`（`RELEASE` 取自 `scripts/release.txt`，当前 `r254-audit-fixes`，或用第二个参数 / `RELEASE=` 指定；`make dtb` 同样使用该变量）。

生成后跑一次校验，再往下走：

```bash
cd ../.. && scripts/check-dts.py       # 尺寸上限 / phandle 完整性 / 结构化 dtc 警告
```

它守三件事：DTB 不超过 UEFI `CheckpointDxe` 的 `0x10000` 上限（现在 65,374 B，余量 162 B）、
每个 phandle 引用都能解析（dtc 对源码里手写的数字 phandle 是盲的）、没有 reg 与 unit address
不符这类结构化错误。`dtc` 报的 `clocks_property`/`iommus_property` 一类警告属于数字 phandle
盲区，不算失败。结构对照与逐条修法见 `kernel/dts/DTB-结构分析.md`。

只调整设备树时无需重编整个内核，重新生成 DTB 后直接以现有 `boot` 镜像为底包重新打包即可。

---

## 4. 重新打包 initramfs

initramfs 归档**只能由脚本从 `initramfs/` 生成**，不允许手工改归档 —— 否则源码与编进 `Image` 的 init 会悄悄分叉（审计 §2.9 的 r34 旧 init 事故）：

```bash
./scripts/build-initramfs.sh            # 默认写 build/arch-initramfs.cpio；或 make initramfs
```

脚本会：

1. 从 `initramfs/` 准备 `{bin,dev,proc,sys,tmp}` 与 `init`；
2. 找到静态 aarch64 `busybox`：依次用 `--busybox PATH`、`$OPD_BUSYBOX`、以及 `build/arch-initramfs.cpio` 或旧 `output/arch-initramfs.cpio` 里的 `bin/busybox`（仓库从不跟踪 bin/busybox；后者已于 2026-12-16 隔离，其 busybox 提取保存在 `../归档/隔离-危险旧init镜像-20261216/busybox-aarch64-static`），都找不到时报错并给出获取方式；
3. 用 `cpio -H newc` 打包到 `build/arch-initramfs.cpio`（`build/` 是构建产物，已 gitignore），并**校验归档内 `./init` 的 sha256 与 `initramfs/init` 相同**，不一致直接失败；
4. `SOURCE_DATE_EPOCH=...` 时产出逐字节可复现的归档。

旧的 `output/arch-initramfs.cpio`（内嵌危险旧 init `da276432…`）已于 2026-12-16 移入隔离区，不再作为基线；当前 initramfs 内嵌于 `output/kernel/Image`，可用 `build/arch-initramfs.cpio` 或 `OPD_BUSYBOX` 提供 busybox。

`build-kernel.sh` 每次都会先重新生成 `build/arch-initramfs.cpio` 并把它设为 `CONFIG_INITRAMFS_SOURCE`，所以“改了 init 再编内核，编进去的还是旧 init”不再可能。只重打 `boot` 镜像不会更新 `Image` 里已内嵌的 initramfs，仍需重编内核。

---

## 5. 打包 64 MiB boot 镜像

```bash
./scripts/pack-boot.sh \
  --base  output/images/boot-r254-audit-fixes-clean-a.img \
  --image output/kernel/Image \
  --dtb   output/dtb/opd2407-r254-audit-fixes.dtb \
  --out   output/images/boot-custom.img
```

`base` 决定镜像里保留的 UEFI FD：r254 底包含 r254 UEFI FD；实际启动的 UEFI FD 来自 a 槽，b 槽里的 FD 不参与启动；更新 UEFI 需写 a 槽（见 `docs/ota.md`）。`pack-boot.sh` 调用 `kernel/dts/mk-boot.py`，将新的 `Image` 与 `DTB` 写入 64 MiB 镜像的固定偏移并更新 `0x700000` 处的 OPDL 描述表，同时校验各区域不会越界：

```text
0x0000000  Android Boot v4 头部 + gzip 压缩的 UEFI FD（从 base 镜像保留）
0x0700000  OPDL 描述表（magic "OPDL"，记录 Image 与 DTB 的偏移和长度）
0x0800000  ARM64 Linux Image（最大可用空间至 0x3400000）
0x3400000  DTB
0x4000000  镜像结束（总计 64 MiB）
```

输出位于 `output/` 下时，`pack-boot.sh` 会把新镜像自动写进 `output/SHA256SUMS`（`make check` 随即覆盖它）；输出在 `output/` 之外时只打印哈希，不写清单。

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
# 主机侧核对 output/SHA256SUMS（含 r254 当前基线、r252/r251 等历史回滚基线及 VCP/VDEC 产物）
make check                 # 源码检查（干净检出可无产物）
make check-release         # 本地发布门：清单每项必须存在且匹配，任何缺件/混装失败
make check-release STAGING=/path/to/empty-dir  # 冻结候选 staging 发布门（见下）

# 主机侧确认自建镜像哈希
sha256sum output/images/boot-custom.img

# 设备启动后检查内核版本、启动参数与相机 IOMMU 绑定状态
uname -r
cat /proc/cmdline
dmesg | grep -E '1e810000.iommu: bound|mtk-camsv|larb29'
cam -l
```

当前预编译基线（r254-audit-fixes）的 SHA256 校验和：

```text
boot-r254-audit-fixes-clean-a.img  4663ee06c7ff222d531cde973017529368beea28db2194dc30cf48757ed290b2   (两槽同用，64 MiB)
SILICIUM_UEFI-opd2407-r254-audit-fixes.fd  76a9d81e61162a2e51a36b55d3bb0ccbe238b1ad13a8922d1b3531398f16a4d5   (UEFI FD，2 MiB)
kernel/Image                      d401fc9860ef164e50ac9ed79c8f9e556d3fcc81d874e4a492bf60941d768f71   (45,525,504 B)
opd2407-r254-audit-fixes.dtb      bd1b63f7bbb3f43c82753aca27078b4fa37fafc47dda60d7d349af5b4621d11e   (65,358 B)
modules-7.3.4-r254-audit-fixes.tar  d1f08cc2904d06bb16c534cc20dc7982b4acbbdb11aac97531a536687d005c18   (92,620,800 B，与 Image 同批)
boot-r252-vcp-deps.img (回退)       2d0c5fb3d4f56d87de1b66b8d79c9cfe6e40963fb92678c97ac13ec5b21570dd
```

`output/SHA256SUMS` 覆盖当前基线与历史产物（r224–r254 回滚基线、实验镜像与 VCP/VDEC；r220–r223/r253 已于 2026-12-16 隔离），`output/SHA256SUMS.history` 收仍留在 output/ 的调试件（r238 flash-ab 测试镜像等）；`make check` 两份都校验。

> `dtb/opd244-vdec-opp.dtb`、`test/boot-r238-flash-uefi-ab*.img` 等调试产物记在 `output/SHA256SUMS.history`（r222/r253 等已隔离件条目已移除）；`kernel/Image`、当次 `RELEASE` 的 DTB 与 `lvts_thermal.ko` 在 `SHA256SUMS` 中。`build-kernel.sh` 会写回 `kernel/Image` 与 DTB，`make check` 额外断言这三项都在清单中且哈希匹配。

### rootfs 覆盖层新增项校验

覆盖层里有两个与内核无关、但会改变设备行为的一次性组件，部署后可按下面命令确认（详见 [`../rootfs/README.md`](../rootfs/README.md)）：

```bash
# zram：4 GiB（或 RAM 75%）lz4、priority 100；失败不阻塞启动
systemctl status opd-zram --no-pager
zramctl; cat /proc/swaps; cat /sys/block/zram0/mm_stat

# 刷新率：niri 下 60 Hz 由 config.kdl 固化，opd-tabletctl 手动切 120 Hz
opd-tabletctl status; niri msg outputs
# 旧 KDE 脚本只在旧栈生效（一次性写入 ~/.config/opd/display-refresh.applied）
ls ~/.config/opd/display-refresh.applied 2>/dev/null
```

`opd-zram.service` 会在 `/etc/systemd/zram-generator.conf` 存在时自动让位；旧 KDE 的 `opd-display-refresh` 仅在 `kscreen-doctor` 存在时执行，niri 桌面栈由 `etc/opd/user-config/niri/config.kdl` 固定 60 Hz。

### 候选冻结与空 staging 发布门

唯一版本清单在 `release/<RELEASE>.json`：固定必需件（boot、Image、DTB、模块安装包、UEFI FD）的平铺文件名、大小、SHA256，`source_commit`、固件上游与校验、工具链，以及构建输入源码（内核配置、补丁、DTS 生成脚本、树外驱动、initramfs、固件覆盖层等）的 SHA256。生成空 staging 并校验：

```bash
make freeze-release STAGING=/path/to/empty-dir   # 从 output/ 复制清单产物并逐个复核
make check-release STAGING=/path/to/empty-dir    # 冻结候选发布门
```

`freeze-release.py` 要求目标目录不存在或为空，只复制清单列出的文件并核对大小与哈希；`check-release.py` 要求 staging 内只含清单文件，验证 boot 镜像 OPDL 描述符与内嵌 kernel/DTB/init 哈希、DTB ≤ 65,376 B、gzip 负载中含与独立 FD 逐字节一致的 UEFI FD，模块包通过 `check-modules-package.py`，并对照当前检出核对 `build_inputs` 与 `initramfs/init`。缺件、多余文件、混装或任何哈希不符都失败（退出 1）；`--skip-build-inputs` 只用于没有源码检出的下载机。

### 干净树构建验证

每次发布前至少要在一个**空 staging 目录**放入完整候选包后跑 `make check-release STAGING=...`；源码检出上的 `make check` 通过不代表生成物齐全或可发布：

```bash
# 1) 在全新解压的 7.3.4 上按 patch-order.txt 回放全部补丁（临时 overlay，不动原树）
make check-patches TREE=/path/to/clean-7.3.4

# 2) 用干净树完整编一遍，再对比产物
make kernel KDIR=/path/to/clean-7.3.4 RELEASE=r254-audit-fixes
make modules KDIR=/path/to/clean-7.3.4
make check
```

`check-patches --tree` 会先把树里“补丁声明会新建的文件”查一遍：若已存在（说明树其实打过补丁）就报错而不是假通过。历史事故里出现过“发布的是新二进制 + 旧源码”，干净树构建 + `make check` 是唯一能挡住它的门。

## 8. 内核试跑：本机 `kexec` 不可用（2026-12-01 实测）

在这台 OPD2407 上不要用 `kexec` 代替刷机验证内核：

- `kexec -l Image --dtb=... --reuse-cmdline` 能成功，`/sys/kernel/kexec_loaded`
  也变为 1，但 `kexec -e` 后设备黑屏失联，只能长按电源重启。
- 用 `boot_b` 里**原厂**的 Image + DTB 做同样操作，结果一致，因此不是新内核
  的问题，而是本机 kexec 路径不可用。
- 试跑新内核请用 `scripts/flash-boot.sh ... b` 写 `boot_b`，保留 `boot_a` 与
  `misc`；失败时用 `fastboot flash boot_b <备份>` 恢复。刷写前先备份
  `boot_a`/`boot_b`/`misc`，并确认 USB fastboot 可用。
