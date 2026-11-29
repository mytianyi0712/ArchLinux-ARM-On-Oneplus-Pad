# VCP / 硬件视频解码预载方案

> VCP 实验基线：r220（`boot-r220-larb29.img`、`Image-r206`、`opd2407-r220.dtb`、`SILICIUM_UEFI-opd2407-r214.fd`）。
> 2026-11-29 18:00 后系统已升级到 r221 热管理基线（两槽 `boot-r221-thermal*.img`），
> 本文 §0 的槽位描述仅代表 VCP 实验当时；r220 回滚镜像仍在 `output/images/boot-r220-larb29.img`。
> 本文只记录静态结论、已落地的只读代码和待上机的实验设计；**默认构建不会访问 VCP 安全保留块**。

## 0. 当前状态（2026-11-29 收尾，待后续处理）

- **设备可正常启动（VCP 实验当时）**：活动槽 `_a`，`boot_a` 是 diag 镜像
  `a5e938bc…`（每次启动发布 `OpdVcpBoot`/`OpdVcpImage`/`OpdVcpProbe`），
  `boot_b` 当时仍是 r220 基线 `7c030d2e…`；回滚就是把 `boot_b` dd 回 `boot_a`。r221 之后两槽都已换成 `boot-r221-thermal*`。
- **H1（镜像缺失）不成立**：`region_info` 用当前 `vcp_a` 填好，
  `TCM[0x2000:]` 却全 0 → 核没执行 stub。细节见 §4.1。
- **平台没有存储块驱动**：UEFI 读 `vcp_a` 不可行（除非补 UFS DXE 栈）。
- **DXE 与 Linux 都能安全读 TCM**（结果一致），保留块（`0xbe300000`）Linux 侧读取会复位，
  DXE 侧未验证，`DEGAS_VCP_PROBE_RESV` 保持关闭。
- 收尾记录（现场、产物 SHA、下一步、踩过的坑）：`归档/工作区/vcp-uefi-20261129/README.md`。

## 1. 结论摘要

1. UEFI 已经可以按活动槽找到 `vcp_a` / `vcp_b`，读出镜像并校验两段 payload；这部分是只读的，可以安全进入基线。
2. 当前 FD 的内存图**没有**映射 `0xbe300000` 起的 VCP 保留块，也没有映射 `0x1ea00000` 的 TCM。任何预载写入前必须动态建立 MMIO 映射。
3. 现有记录存在一个尚未解释的矛盾：M0 观察到 LK 已启动 VCP、`region_info` 有效；M1 在 Linux 触发 `RESET_SET/RELEASE` 后却看到 `TCM[0x2000] == 0`、stub 在拷贝前就进入异常循环。**因此“UEFI 预载”还不是已证实的修法**，必须先用只读探针区分下面三个假设。

## 2. 地址与镜像事实

### 2.1 分区布局

`vcp_a.img` 为 6 MiB（`0x600000`），容器格式为 `0x200` 字节头 + payload，按 `0x10` 对齐：

| 区段 | 文件偏移 | 长度 | FNV-1a64 |
|---|---:|---:|---|
| `tinysys-vcp-RV55_A`（固件本体） | `0x200` | `0x30a00` | `0x3c9c128e4ae8d91a` |
| `tinysys-vcp-RV55_A_dram` | `0x31cc0` | `0x1aa58d` | `0xe24228eb028c1fdf` |

主机侧解析测试（`DegasVcpDxe/test`）已核对这两个长度和校验和。

### 2.2 加载后的内存布局

LK 的 `vcp_region_info`（TCM 偏移 `0x4`，MT6897 结构长 `0x50`）给出：

| 字段 | packed 值 | PA |
|---|---|---|
| `loader_start` | `0x06c00001` | `0xbe500000` |
| `firmware_start` | `0x06c02001` | `0xbe502000` |
| `dram_start` | `0x06e00001` | `0xbe700000` |
| `backup_start` | `0x06faa801` | `0xbe7aa800` |
| `ap_loader_start_pa` | — | `0xbe500000` |
| `coredump_offset` | — | `0x600000`（→ `0xbe900000`） |

对应关系：

```text
TCM 0x1ea00000 + 0x0000 : loader = part0[0x0000:0x2000]
TCM 0x1ea00000 + 0x2000 : firmware 本体，由 stub 从 DRAM 搬入
DRAM 0xbe500000 + 0x0000 : loader = part0[0x0000:0x2000]
DRAM 0xbe500000 + 0x2000 : firmware = part0[0x0000:0x30a00]  （0xbe502000）
DRAM 0xbe700000          : dram payload（0x1aa58d）
```

即 DRAM 里 `0xbe500000` 起是一段 `0x32a00` 的连续镜像（loader + firmware），
`0xbe700000` 起是运行期 DRAM 镜像。`0xbe300000` 是这段代码窗的基址，
`0xbe900000` 是 coredump。

### 2.3 region_info 需要填的值

若 UEFI 重写 loader，就必须同时恢复 LK 填过的字段（不写则 stub 无法找到固件）：

| TCM 偏移 | 值 | 含义 |
|---:|---:|---|
| `0x04` | `0x06c00001` | loader_start |
| `0x08` | `0x00002000` | loader_size |
| `0x0c` | `0x06c02001` | firmware_start |
| `0x10` | `0x00030a00` | firmware_size |
| `0x14` | `0x06e00001` | dram_start |
| `0x18` | `0x001aa58d` | dram_size |
| `0x1c` | `0x06faa801` | backup_start |
| `0x20` | `0x00000050` | struct_size |
| `0x28` | `0x00030060` | task_context |
| `0x30` | `0x1ec00000` | regdump_start |
| `0x34` | `0x00100000` | regdump_size |
| `0x48` | `0xbe500000` | ap_loader_start_pa |
| `0x4c` | `0x00600000` | coredump_offset |

## 3. 已落地：`DegasVcpDxe`（只读）

源码在 `firmware/degasPkg/Drivers/DegasVcpDxe/`：

- `VcpImage.h`：容器解析器，定位两段 payload、检查长度、计算 FNV-1a64；同时可在主机侧编译（`test/`）。
- `DegasVcp.c`：
  - 先从 `misc` 分区的 `bootloader_control`（偏移 2048，校验魔数与 CRC32）读出活动槽，再按 GPT 名 `vcp_a` 或 `vcp_b` 查找；读取失败才回退另一槽；
  - 通过 `gEfiBlockIoProtocolGuid` 读取 `0x1e0000` 字节（足以覆盖到 `0x1dd110`）；
  - 校验两段长度与 FNV；
  - 输出 `DEGAS VCP slot=... part=... parsed=... fw=... sum=... match=...`；
  - 发布运行期变量 `OpdVcpImage`（GUID `ea5ce692-d667-4b07-a2ad-df82078dd6dc`）；
  - **默认不访问 `0xbe300000`，也不访问 TCM**。
- `DegasVcpDxe.inf`：DXE_DRIVER。**本平台没有存储块驱动**：`degas.fdf` 里只有
  `DiskIoDxe` / `PartitionDxe` / `FatPkg` 这些消费者，没有任何 UFS/SCSI/NVMe 生产者，
  `EFI_BLOCK_IO_PROTOCOL` 在 DXE 阶段根本不存在。原来的 Depex
  `gEfiBlockIoProtocolGuid AND gEfiPartitionInfoProtocolGuid` 因此永远不满足
  （2026-11-29 上机：驱动没有派发，efivarfs 里没有任何 `OpdVcp*`）。现改为只依赖
  变量 Arch 协议，入口先发布 `OpdVcpBoot=dxe=1 blockio=<n> part=<n>`，无 BlockIo 时
  发布 `OpdVcpImage=part=no-blockio`，不再默默等待。
- `test/`：主机侧解析测试。

已登记到：

- `degas.dsc` 的 `[Components]`；
- `degas.fdf` 的 DXE INF 列表（`CheckpointDxe` 之后、`BdsDxe` 之前）；
- `degas.dsc` 的 `DEGAS_VCP_PROBE` 开关（默认 0）；
- `tools/build_opd.sh` 的 `-D DEGAS_VCP_PROBE=...` 转发。

构建结果（DEBUG，非基线；FD 的 SHA 会随构建时间变化，以当前产物为准）：
| 产物 | 大小 | SHA256 |
|---|---:|---|
| `SILICIUM_UEFI.fd`（只读） | 2 MiB | `61f5e7bc3ba454bf9511cb6a03b0d8b08e95bb21cff0277c0a4adc3f22a64c4b` |
| `SILICIUM_UEFI.fd`（探针） | 2 MiB | `0be0dcbe4380c6006efe668b2323063bd50ac463cada860a23420222f0301fa8` |
| `DegasVcpDxe.efi` | 53,760 B | `ac6daec14c26b820771cc6621a062d5bc7c3d5f86feb448f358ba46359cfe153` |

实验产物已放在 `output/test/`：`SILICIUM_UEFI-opd2407-vcp-readonly.fd`
（`61f5e7bc…`）、`SILICIUM_UEFI-opd2407-vcp-probe.fd`（`0be0dcbe…`）以及可直接刷入的
`boot-opd2407-vcp-probe.img`（`e6335bc4…`），用途与回滚说明见 `output/test/README.md`。

FVMAIN 使用 92%，剩余 `0x28158`（约 160 KiB），空间充足。

主机测试：

```bash
make -C firmware/degasPkg/Drivers/DegasVcpDxe/test run
# parsed=1 fw=199168@0x200 sum=3c9c128e4ae8d91a dram=1746317@0x31cc0 sum=e24228eb028c1fdf
# PASS
```

## 4. 只读探针：`DEGAS_VCP_PROBE=1`（默认关闭）

探针分两段，先安全、后危险：

1. **TCM（Linux 侧安全，DXE 侧致命——见 §4.1）**：`MapMemoryRegion(0x1ea00000, 0x40000, EfiMemoryMappedIO)`，读取
   - `TCM[0]`，期望 `0x0001a891`（loader 第一条指令 `c.j 0x54`）；
   - `TCM[4..0x24]` 的 `region_info`；
   - `TCM[0x2000]`，固件搬运完成后应为 `0x0001a891`。
2. **保留块（可能硬复位）**：`MapMemoryRegion(0xbe300000, 0x800000, EfiMemoryMappedIO)`，逐字读取
   `0xbe300000`、`0xbe500000`、`0xbe502000`、`0xbe502000+0x2000`、`0xbe700000`。
   每读一个字前打印上一条日志，硬复位后仍能从 ramoops / 串口看到最后一个有效值。

构建：

```bash
DEGAS_VCP_PROBE=1 ./firmware/tools/build_opd.sh
```

注意：EDK2 不会因为 `BuildOptions` 变化而自动重编模块。在 `0` / `1` 之间切换后，
先 `touch firmware/degasPkg/Drivers/DegasVcpDxe/DegasVcp.c`，或删除
`mu/Build/degasPkg/DEBUG_CLANGPDB/AARCH64/degasPkg/Drivers/DegasVcpDxe/` 后再构建，
否则可能复用上一轮的探针对象。

该产物**不要**直接替换基线 FD；它只用于一次受控实验。

### 4.1 2026-11-29 上机结果（当时都只写 `boot_a`，`boot_b` 保持 r220）

1. **第一次**（`boot-opd2407-vcp-probe.img`，Depex 仍是 BlockIo）：设备回网，
   `/sys/firmware/efi/efivars` 里**没有任何 `OpdVcp*`**。原因：Depex 要的
   `BlockIo`/`PartitionInfo` 在本平台不存在，驱动从未派发。
2. **第二次**（`boot-opd2407-vcp-diag.img`，Depex 改为变量服务、入口先发布 `OpdVcpBoot`
   再读 TCM）：刷入后 7 分钟拿不到网络，一度误判成“DXE 读 TCM 卡死”。实际是
   **`mt7921s` 初始化失败**（本项目已知偶发），用户重启后 WiFi 恢复，变量和 TCM 数据都在。
   **教训：没有网络 ≠ 设备卡死**，判死之前先等一次重试或看串口/USB。
3. **第三次**（同一份 diag 镜像再启动）读到的变量：

```text
OpdVcpBoot  = dxe=1 blockio=0 part=0
OpdVcpImage = part=no-blockio
OpdVcpProbe = tcm0=0001A891 loader=06C00001/00002000 fw=06C02001/00030A00
              dram=06E00001/001AA58D struct=00000050 pa=BE500000 body2000=00000000
```

结论：

- **DXE 阶段读 TCM 是安全的**，而且能读到真实数据：`TCM[0]=0x0001a891`、`region_info`
  完整。Linux 侧 `vcp_dump.ko`（`ioremap` 0x40000）读到的 `0x1a891 0x6c00001` 与之一致，
  全量 dump 存于 `output/test/tcm-20261129.bin`（`22d24a4f…`）。
- **`region_info` 是用当前 `vcp_a` 填的**：`dram_size=0x1aa58d` 正好等于现分区的
  `_dram` 长度 → LK 确实读了分区并填了 boot params，**H1（镜像缺失）不成立**。
- **`TCM[0x2000:]` 全为 0**，而固件本体首指令应为 `0x02410113`（`vcp_a` 偏移 `0x2200`）
  → stub 从未把固件搬进 TCM。这与 m1 §13.8「`RESET_RELEASE` 后核从未从 TCM 取指」一致。
- `TCM[0:0x2000]` 与 `vcp_a[0x200:0x2200]` 只差 23 字节，且全部落在 `0x4`–`0x4e`
  （即 `region_info` 区）→ LK 只覆盖了 `region_info`，loader 代码与分区镜像逐字节相同。
- 平台没有 UFS/BlockIo（`blockio=0`），所以“UEFI 读 `vcp_a` 校验”要么先补一整套 UFS DXE
  栈，要么放弃——同样的校验在 Linux 下读 `/dev/disk/by-partlabel/vcp_a` 一秒就能做完。
- 保留块（`0xbe300000`/`0xbe500000`/`0xbe700000`）在 Linux 侧读取会硬复位（m1 §15.5），
  DXE 侧尚未验证；`DEGAS_VCP_PROBE_RESV` 仍保持关闭，要试必须单独一次并准备物理恢复。

### 4.2 设备分区的意外发现（会影响任何 `match=` 判据）

同一台设备上：

| 分区 | SHA256 | 容器大小 | 与 `备份/partitions` 的关系 |
|---|---|---|---|
| `vcp_a`（活动槽） | `176a3fec95ab826ab67fcedd85c5676eb24920f5272742304a80b5b667e10286` | fw `0x30a00` / dram `0x1aa58d` | 与备份 `de0ff21b…` **不同** |
| `vcp_b` | `531b372da6c41c98542cd47152e85f8172554f655897c27716ffb9f528c039ce` | fw `0x30a00` / dram `0x1a26c5` | 与备份 `531b372d…` 相同 |

`vcp_a` 当前内容的 FNV 是 `fw=f67f391021ed437e dram=fc003058bd256f31`，**不是**
`VcpImage.h` 里钉死的 `3c9c128e4ae8d91a` / `e24228eb028c1fdf`。逐区比较（对 `vcp_a` 备份）：
头部 512 B 完全相同、loader 只有 9 B 不同、fw 41.1% 字节不同、dram 46.6% 字节不同，
异或值熵 7.8 bit → 这是**同一版本的另一份构建**，不是补丁也不是加密。

所以：

- 设备现在跑的就是这份“另一份构建”（`region_info` 的 `dram_size=0x1aa58d` 与它一致）。
- `VcpImage.h` 的 FNV 常量只对应 11-13 的备份，**不能当作本机验收判据**；驱动里应发布
  实测值，比较用运行时配置或只记录。
- 历史结论（M0/M1 的反汇编、m1 的 loader patch）都基于**旧构建**的镜像，比较时要记住这点。
- 这份 `vcp_a` 的来源尚未查清（原厂恢复/OTA/某次实验刷入），需要时可以再读一次确认
  它是否每次启动都会被改写（两次启动 SHA 相同即排除运行时改写）。

## 5. 三个假设与判定

| 假设 | 探针观察 | 结论 | 下一步 |
|---|---|---|---|
| **H1 镜像不在 DRAM** | `0xbe502000` 读回 `0` 或不是 `0x0001a891` | UEFI/LK 没有把固件写进保留块 | 预载写入（第 6 节） |
| **H2 镜像在，但指针/映射错** | `0xbe502000` 有 `0x0001a891`，但 `region_info.firmware_start` 不是 `0x06c02001`，或 release 后 `TCM[0x2000]` 仍为 0 | ATF/MMuP 把 region 指到别处，或清零了 TCM | 修 `region_info`、DRAM remap 寄存器或 SMMU 窗口，不要盲目重写镜像 |
| **H3 release 没真正起核** | 镜像在、`region_info` 正确，但 `STATUS`/`MON_PC` 没有变化 | `RESET_RELEASE` 未生效或核被别的逻辑停住 | 查 ATF SMC 返回值、电源域/时钟、GIC/看门狗 |

补充判据：M0 的冷启动记录里 `TCM[0] == 0x0001a891`、`region_info` 有效、`DDREN_REQ != 0`，
说明 LK 至少启动过 VCP；若 UEFI 阶段 TCM 仍是这套值，则 LK 的预载路径本身是工作的，
问题更可能在 Linux 的 reset 序列（H2/H3），而不是缺镜像（H1）。

## 6. 预载写入设计（尚未实现，默认关闭）

只有在 H1 被探针证实后才启用。顺序必须与 vendor 一致：**先停核，再关 MMuP，再写，最后开 MMuP 并 release**。

```text
1. 从 vcp_a/vcp_b 读取并校验 part0、dram
2. SMC 0xC200052C, op=2（RESET_SET）, arg=1       # 停核
3. SMC 0xC200052E, arg=0                          # 关 MMuP/DAPC 保护
4. MapMemoryRegion(0x1ea00000, 0x40000, EfiMemoryMappedIO)
   MapMemoryRegion(0xbe300000, 0x800000, EfiMemoryMappedIO)
5. TCM:
     memcpy(TCM + 0x0000, part0, 0x2000)
     填写 region_info（第 2.3 节）
6. DRAM:
     memcpy(0xbe500000, part0, 0x2000)            # loader
     memcpy(0xbe502000, part0, 0x30a00)           # firmware
     memcpy(0xbe700000, dram,  0x1aa58d)          # 运行期 DRAM 镜像
7. DSB / cache clean（写入区按 UC 映射，仍需屏障）
8. SMC 0xC200052E, arg=1                          # 恢复 MMuP/DAPC
9. SMC 0xC200052C, op=3（RESET_RELEASE）, arg=1   # 起核
```

要点：

- **不能只写 TCM**：stub 会用 `region_info.firmware_start` 从 DRAM 重新拷贝，覆盖 TCM 的 `+0x2000`。
- **不能写超过 `0xbeafffff`**：`0xc0000000` 起是普通 RAM；映射长度用 `0x800000`。
- **写活核会挂死**：第 2 步必须在第 5/6 步之前；vendor 的 `vcp_disable_dapc()` 也是先 `RESET_SET` 再关 MMuP。
- **TCM 写是安全的**：Linux 侧 `vcp->sram` 就是直接写这块；风险集中在 `0xbe300000` 保留块。
- **`RESET_RELEASE` 后 VCP 会自己跑 stub**；UEFI 不应再碰 TCM，直到 Linux 以 attach 方式接管。

## 7. 触发方式与回滚

UEFI 变量是**内存模拟**的（`SiliciumPkg.dsc.inc` 中 `PcdEmuVariableNvModeEnable|TRUE`），
跨重启不持久，因此不能用 `OpdVcpImage` 或自定义变量做“一次性 arm”开关，也不能依赖它做 boot-loop 防护。

可用方式，按风险从低到高：

1. **专用实验 FD + fastboot 回滚**：保留 r214 基线 FD，实验 FD 单独命名；刷入前记录 SHA256，失败可立即刷回。
2. **按键保持触发**：在 DXE 读 PMIC/GPIO，只有组合键按住时才执行预载；需要先确认按键在 UEFI 阶段可读。
3. **UEFI 菜单项**：适合多次实验，但 Bds 菜单本身也要改，工作量更大。

在获得明确授权前，不连接设备、不刷机、不重启。

## 8. 与 Linux 驱动的衔接

- 若 UEFI 预载后**保持核运行**（模仿 LK），Linux 必须走 attach：不要再 `RESET_SET/RELEASE`，只登记邮箱、映射窗口、等待 READY。
- 若 UEFI 只写不 release，Linux 可以执行一次 `RESET_RELEASE`；但不能再写镜像。
- 现有 `mtk_vcp.c` 的 `attach`、`no_set`、`resv_load` 等模块参数是实验开关，正式方案确定后应收敛，避免两处都写。
- Linux 的 `vcp_assert_reset()` 已经使用 `RESET_SET` + `DAPC off`；若 H2/H3 成立，优先修这里的时序/参数，而不是再加一层 UEFI 写入。

## 9. 验收标准

| 阶段 | 通过条件 |
|---|---|
| 只读驱动 | 启动日志出现 `DEGAS VCP slot=<a\|b> part=vcp_<a\|b> parsed=1 ... match=1`；`efivarfs` 中 `OpdVcpImage` 可读 |
| 探针 | TCM 段日志完整；保留块段至少读到 `0xbe500000` 的值，且设备可回滚 |
| 预载 | `RESET_RELEASE` 后 VCP 进入 READY；Linux 侧 `/dev/video0` 可打开并完成一次 H.264/H.265 解码 |
| 回归 | 冷启动 10 次无额外硬复位；相机、Wi-Fi、GPU 不受影响 |

## 10. 风险清单

- 读/写 `0xbe300000` 可能在非安全世界直接触发整机复位；失败后 10–60 s 才恢复。
- 关 MMuP 后若写入地址或长度错误，可能把普通 RAM 当成 VCP 窗口写坏。
- 向仍在运行的核写 TCM 会挂死总线。
- 重写 loader 会清掉 LK 填的 `region_info`；漏填字段会让 stub 读 `0x0`。
- A/B 槽的 `vcp_a` / `vcp_b` 可能不是同一版本；预载前必须校验长度与 FNV，不要跨槽混用。
- 预载 FD 与基线 FD 必须能明确区分，避免误刷。

## 11. 相关文件

- 驱动：`firmware/degasPkg/Drivers/DegasVcpDxe/`
- 构建：`firmware/degasPkg/degas.dsc`、`degas.fdf`、`firmware/tools/build_opd.sh`
- 内存图：`firmware/degasPkg/Include/ExpandedRam.inc`、`Library/MemoryMapLib/MemoryMapLib.c`
- 历史证据：`归档/工作区/vcodec-m0-20261125/M0-RESULTS.md`、`归档/工作区/vcodec-m1-20261125/notes/vcp-bringup.md`、`归档/工作区/vcodec-m1-20261125/fw/README.md`
- 已归档结论：`归档/工作区/vcodec-static-20261128/REPORT.md`
