# UEFI（Mu-Silicium / degas 移植）

OPD2407 的 UEFI 来自 [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium)
的 Xiaomi 14T `degas` 平台包，改造成 OnePlus Pad：

| 项 | 值 |
|---|---|
| 上游 | `https://github.com/Project-Silicium/Mu-Silicium` |
| 基线 commit | `964a886f3d1ad3f35137435b11287c8d6827437b` |
| 平台包 | `Platforms/Xiaomi/degasPkg` |
| 构建 | CLANGPDB / AARCH64，FD 2 MiB，基址 `0x40200000` |
| 当前 FD | r214，sha256 `4d2ecd02a2e3bffcb70a03b1e04ac0d6c966fe8973a9d9fec9375ab305bf3f52` |

## 本仓库对 degas 的修改

### 机型身份（`Drivers/DegasSmbiosDxe/DegasSmbios.c`）

- System：`OnePlus` / `OnePlus Pad (OPD2407)` / `OPD2407`
- BIOS：`OnePlus Pad (OPD2407) UEFI`
- CPU：`MediaTek Dimensity 8350`
- SMBIOS Type16/17/19：8 GiB，结束地址 `0x23fffffff`
- ACPI OEMID/TableID：`OPLUS` / `OPD2407`

### 内存图（`Include/ExpandedRam.inc`、`Library/MemoryMapLib/MemoryMapLib.c`）

- 17 条 RAM，共 7671 MiB，与本机真实可用内存逐值一致；
- `Display Reserved = 0xf93af000 + 0x6c50000`（本机 framebuffer）；
- 不把 SMMU protpgd、TEE、adsp、connsys EMI 等 secure/保留区当普通 RAM 发布。

改错会把 secure world 的页表暴露给 Linux，表现为相机 IOMMU fault 或静默冻结。

### 槽位选择（`Drivers/CheckpointDxe/`）

- GPT 扫描同时记录 `boot_a` / `boot_b` / `misc`；
- 从 `misc + 2048` 的 `bootloader_control` 读 `slot_suffix`（magic `0x42414342`，CRC32 校验）；
- 非法/空值时回落 `_a`，与 LK 行为一致；
- `UfsReadBootB()` 改名为 `UfsReadBoot()`，按当前槽读 OPDL/Image/DTB。

这样两个槽可以刷同一份镜像，也可以单独回滚一个槽。

## 目录

```text
firmware/
├── degasPkg/           平台包（Drivers/Include/Library/Applications/*.dsc/fdf）
├── patches/            顶层 Mu 的本地补丁说明与上游版本
├── source-patches/     Mu_Basecore 的 patch 与新增文件
├── tools/              构建、采集、打包脚本（build_opd.sh 等）
├── source-snapshot.json
└── upstream.json
```

## 构建

```bash
git clone https://github.com/Project-Silicium/Mu-Silicium.git mu
cd mu
git checkout 964a886f3d1ad3f35137435b11287c8d6827437b
git submodule update --init --recursive

# 1) Mu_Basecore 的本地修改
patch -p1 < ../firmware/source-patches/Mu_Basecore/current-working-tree.patch
cp -a ../firmware/source-patches/Mu_Basecore/new-files/. Mu_Basecore/

# 2) 用 OPD2407 平台包覆盖
rm -rf Platforms/Xiaomi/degasPkg
cp -a ../firmware/degasPkg Platforms/Xiaomi/degasPkg

# 3) Python 环境
python3 -m venv /tmp/venv-mu
/tmp/venv-mu/bin/pip install -r pip-requirements.txt

# 4) 构建
../firmware/tools/build_opd.sh control-fd
```

产物：

```text
mu/Build/degasPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd
```

把它放回 boot 镜像的 UEFI payload（`0x200000`，gzip 后回填 `kernel_size`），
或直接使用 `output/images/*.img`（已包含 UEFI + 内核 + DTB）。

### 构建提示

- `Mu_Basecore` 必须是 LF 行尾；CRLF 会让 BaseTools 解析失败。
- `BaseTools` 的 `-Werror` 建议去掉；`aarch64-linux-gnu-` 前缀工具可用 Arch
  `extra` 包里的 aarch64 binutils。
- FD 基址 `0x40200000`、大小 2 MiB；boot 镜像里的 UEFI console 可通过
  pstore/ramoops 读取（`/sys/fs/pstore/console-ramoops-0`）。
- 自建 shim 把 FD 放在 boot 镜像的 `0x200000`（解压后 payload 内）。

## 已知限制

顶层 Mu 的三个 donor 补丁——SEC 栈交接、framebuffer stride、SEC 显示区保留——
来自 Xiaomi 14T 工程快照，没有单独的 patch 文件随本仓库分发。`patches/README.md`
记录了它们的作用；在干净的 Mu-Silicium 上构建时，需要从同版本快照同步这三处
等价修改，否则显示/SEC 行为可能不同。`degasPkg` 与 Mu_Basecore 部分是完整的。

## 验证

设备启动后：

```bash
hostnamectl
dmidecode -t 1 -t 4 -t 16 -t 17 -t 19
cat /sys/class/dmi/id/board_name
```

应显示 OnePlus / OPD2407 / Dimensity 8350 / 8 GiB。槽位选择可以用
`dd if=/dev/disk/by-partlabel/misc bs=1 skip=2048 count=4 | hexdump -C` 检查
`bootloader_control`。

## License

BSD-2-Clause-Patent，见 `LICENSE`。原 Mu/EDK2 版权声明保留。
