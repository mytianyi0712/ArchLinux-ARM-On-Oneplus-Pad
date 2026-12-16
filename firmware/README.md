# UEFI 固件（基于 Mu-Silicium / degas 移植）

OPD2407 所使用的 UEFI 固件基于 [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) 中的 Xiaomi 14T（`degas`）平台包改造而来，针对 OnePlus Pad 的硬件规格、内存布局与引导流程做了适配。

| 项目 | 规格与基线 |
|---|---|
| 上游仓库 | `https://github.com/Project-Silicium/Mu-Silicium` |
| 上游基线 Commit | `964a886f3d1ad3f35137435b11287c8d6827437b` |
| 平台包路径 | `Platforms/Xiaomi/degasPkg` |
| 构建目标 | `CLANGPDB` / `AARCH64`，2 MiB FD，基址 `0x40200000` |
| 当前预编译 FD | r254-audit-fixes（SHA256: `76a9d81e61162a2e51a36b55d3bb0ccbe238b1ad13a8922d1b3531398f16a4d5`） |

---

## 相对上游 `degasPkg` 的主要改动

### 1. 设备 SMBIOS 与 ACPI 身份（`Drivers/DegasSmbiosDxe/DegasSmbios.c`）

- 将原 Xiaomi 14T 识别信息替换为 **OnePlus / OnePlus Pad (OPD2407) / OP615AL1**；
- BIOS 版本字段改为 `OnePlus Pad (OPD2407) UEFI`，处理器标识改为 `MediaTek Dimensity 8350`；
- 修正 SMBIOS Type 16/17/19 内存容量为真实 **8 GiB**（扩展结束地址 `0x23fffffff`）；
- ACPI OEMID 与 TableID 调整为 `OPLUS` / `OPD2407`。

### 2. 物理内存布局（`Include/ExpandedRam.inc`、`Library/MemoryMapLib/MemoryMapLib.c`）

- 按照本机实际可用物理内存段重新定义 `ExpandedRam.inc`（共 17 段，总计 7671 MiB）；
- 修正显示帧缓冲保留区 `Display Reserved` 为 `0xf93af000 + 0x6c50000`；
- 严格排除 SMMU `protpgd`、TEE、ADSP、connsys EMI 等安全世界及固件保留区域，避免操作系统将其当作普通 RAM 分配（否则会引发相机 IOMMU 错误或系统静默挂死）。

### 3. A/B 槽位感知启动（`Drivers/CheckpointDxe/`）

- GPT 扫描阶段同时索引 `boot_a`、`boot_b` 与 `misc` 分区；
- 从 `misc` 分区偏移 `2048` 字节处读取 Android `bootloader_control` 结构（验证魔数 `0x42414342` 与 CRC32），提取 `slot_suffix`；
- 当槽位信息无效或为空时自动回落至 `_a`，与原厂 LK 行为保持一致；
- `LinuxBoot` 统一从当前活动槽位读取 OPDL 描述表、内核 `Image` 与 `DTB`，使得双槽均能独立且完整地引导系统。

### 4. VCP 分区只读校验（`Drivers/DegasVcpDxe/`）

- 先从 `misc` 的 `bootloader_control` 读出活动槽，再按 GPT 名 `vcp_a` / `vcp_b` 找到对应分区，经 `BlockIo` 读取容器；
- 校验 `tinysys-vcp-RV55_A`（`0x30a00`）与 `tinysys-vcp-RV55_A_dram`（`0x1aa58d`）的长度和 FNV-1a64；
- 通过运行期变量 `OpdVcpImage` 把结果交给 Linux；
- **默认不访问** `0xbe300000` 保留块或 `0x1ea00000` TCM，不会改变 VCP 状态；
- `DEGAS_VCP_PROBE=1` 时追加 TCM 只读探针。2026-11-29 上机验证：DXE 阶段读 TCM 安全且
  有效（`OpdVcpProbe` 变量给出 loader/region_info/body 状态，与 Linux `ioremap` 一致）；
  保留块探针（`DEGAS_VCP_PROBE_RESV`）在 Linux 侧会硬复位，DXE 侧未验证，保持关闭。
  结论见 `main/docs/vcp-preload.md` §4.1。
- 本平台没有存储块驱动（无 UFS/SCSI），`EFI_BLOCK_IO_PROTOCOL` 不存在，因此驱动不再依赖
  `BlockIo` 派发；入口会发布 `OpdVcpBoot=dxe=1 blockio=<n> part=<n>`，无 BlockIo 时给出
  `OpdVcpImage=part=no-blockio`。

地址布局、三个待验证假设和预载写入序列见 [`../docs/vcp-preload.md`](../docs/vcp-preload.md)。

---

## 目录结构

```text
firmware/
├── degasPkg/           适配后的 OPD2407 UEFI 平台包源码
├── mu/                 Mu-Silicium 构建树（由上游 clone + 本地补丁生成，不入库）
├── diagnostic/         CheckpointDxe 触控诊断头文件（与 mu/ 同级）
├── patches/            上游 Mu-Silicium 补丁记录与元数据
├── source-patches/     Mu_Basecore 本地补丁及新增头文件
├── tools/              UEFI 构建、ACPI 生成与镜像打包辅助脚本
├── source-snapshot.json
└── LICENSE             BSD-2-Clause-Patent 许可证
```

---

## 从源码构建

```bash
# 在 firmware/ 目录下执行；最终布局为 firmware/mu + firmware/diagnostic + firmware/degasPkg
git clone https://github.com/Project-Silicium/Mu-Silicium.git mu
cd mu
git checkout 964a886f3d1ad3f35137435b11287c8d6827437b
git submodule update --init --recursive

# 1. 合入 Mu_Basecore 本地修改（使用已打过补丁的源码树时可跳过）
patch -p1 < ../source-patches/Mu_Basecore/current-working-tree.patch
cp -a ../source-patches/Mu_Basecore/new-files/. Mu_Basecore/

# 2. 用本仓库的 OPD2407 平台包替换上游 degasPkg
rm -rf Platforms/Xiaomi/degasPkg
cp -a ../degasPkg Platforms/Xiaomi/degasPkg

# 3. 准备 Python 虚拟环境并安装 EDK2 工具链依赖
python3 -m venv /tmp/venv-mu
/tmp/venv-mu/bin/pip install -r pip-requirements.txt

# 4. 执行构建
../tools/build_opd.sh
```

`CheckpointDxe/TouchSpi.h` 还会以相对路径包含 `diagnostic/degas/touch/*.h`，因此
`diagnostic/` 必须与 `mu/` 同级（即 `firmware/diagnostic/`）。缺少时先补齐该目录，否则
`CheckpointDxe` 会报 `mtk_spi_fifo.h file not found`。

编译成功后，生成的固件镜像位于：

```text
mu/Build/degasPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd
```

后续需将生成的 `SILICIUM_UEFI.fd` 重新打包进 Android Boot v4 容器的 payload 中（或直接复用 `output/images/` 中的预编译基线镜像，日常仅更换内核与设备树时不必重编 UEFI）。

### 编译提示

- `Mu_Basecore` 源码树必须保持 LF 行尾格式，CRLF 会导致 EDK2 BaseTools 解析失败。
- 使用较新的 GCC / Clang 工具链编译 `BaseTools` 时，如遇警告被视为错误，建议移除对应编译参数中的 `-Werror`。
- 若在 Arch Linux 下缺少 `aarch64-linux-gnu-` 交叉工具，可安装 `aarch64-linux-gnu-binutils`。
- 固件默认以 `0x40200000` 为基址、大小 2 MiB；若开启串口或内存控制台，部分早期输出会保留在 `ramoops`（`/sys/fs/pstore/console-ramoops-0`）中。

---

## 已知构建限制

上游顶层 Mu 仓库在开发快照中曾包含三项针对显示与 SEC 阶段的改动（SEC 栈基址交接、独立 framebuffer `PixelsPerScanLine` 步长支持、以及保留 SEC 显示区域不清屏），它们的作用与元数据已记录在 [`patches/README.md`](patches/README.md) 中，但本仓库未附带对应的 `.patch` 源码文件。在全新的 `Mu-Silicium` 源码树上完整构建时，建议对照 [`patches/README.md`](patches/README.md) 的说明确认这三处行为，以免显示或 SEC 阶段行为出现差异。

---

## 刷写后验证

启动进入 Linux 后，可以通过以下命令核对 UEFI 提供的设备身份与槽位状态：

```bash
hostnamectl
dmidecode -t 1 -t 4 -t 16 -t 17 -t 19
cat /sys/class/dmi/id/board_name
```

正常情况下应输出 `OnePlus`、`OPD2407`、`MediaTek Dimensity 8350` 与 `8 GiB` 内存容量。若需查看 `misc` 分区中的槽位标志，可执行：

```bash
dd if=/dev/disk/by-partlabel/misc bs=1 skip=2048 count=16 2>/dev/null | hexdump -C
```

## 许可证

本目录下 UEFI 相关代码沿用上游 Project Mu / EDK2 与 Mu-Silicium 的 **BSD-2-Clause-Patent** 许可证，详见 [`LICENSE`](LICENSE)。
