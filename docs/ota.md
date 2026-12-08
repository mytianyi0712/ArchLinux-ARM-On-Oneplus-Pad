# A/B slot 与 OTA

OPD2407 的启动链分两个物理槽：`boot_a` 与 `boot_b`。一块 64 MiB 的槽里同时装着
该槽的 UEFI FD（前 1 MiB 的 Android boot v4 头加 gzip 载荷）和 OPDL 尾部
（`0x700000` 起，描述内核 Image 与 DTB）。槽位由 `misc` 分区偏移 2048 的
`bootloader_control` 决定，首级 bootloader 挑选分区，UEFI 的 `CheckpointDxe` 再从
同一个槽读 OPDL 表。

`opd-ota` 负责写镜像和维护这个控制块；`opd-slot-successful.service` 在进入
multi-user 后把当前槽标记为已成功启动。UEFI 的 `CheckpointDxe` 在每个启动尝试
读取同一个控制块，递减待启动槽的 `tries_remaining`；计数耗尽后把 `slot_suffix`
切到另一个 `successful=1` 的槽，并在本次启动直接从该槽的 OPDL 加载内核。

## bootloader_control 布局

本机实际使用 32 字节布局（已对设备 `misc` 验证 CRC 与字段）：

| 偏移 | 长度 | 含义 |
| --- | --- | --- |
| 0 | 4 | 槽后缀，`_a` / `_b`，NUL 填充 |
| 4 | 4 | 魔数 `BCAB` |
| 8 | 1 | 版本，1 |
| 9 | 1 | 槽数，2 |
| 10 | 6 | recovery 计数与保留 |
| 16 | 12 | 每槽 3 字节：priority、tries_remaining、successful |
| 28 | 4 | 前 28 字节的 crc32_le |

## 用法

```bash
# 查看当前槽位与各槽状态
sudo opd-ota status

# 把 64 MiB 镜像写到非活动槽，校验读回后切换过去（下次启动生效）
sudo opd-ota write output/images/boot-r238-flash.img

# 只写不切换
sudo opd-ota write IMAGE --slot b --no-activate

# 手动切到某个槽（该槽内容必须已确认可用）
sudo opd-ota activate b

# 切回另一个已标记 successful 的槽
sudo opd-ota rollback
```

`write` 会检查镜像大小、`ANDROID!` 头与 `OPDL` 表，写完后整分区读回比对
SHA-256；不一致立即失败，不会改 `misc`。写活动槽需要显式 `--force`。

正常 OTA 流程：

1. `opd-ota write IMAGE`：写非活动槽、校验、把该槽设为待启动（tries=7）。
2. 重启。新槽启动成功后 `opd-slot-successful.service` 自动把该槽标为 successful。
3. 新槽启动失败时，装了新版 UEFI FD 的机器由 `CheckpointDxe` 递减 tries，
   耗尽后自动回到上一个 successful 槽；旧 UEFI 或自动回滚失效时仍可执行
   `opd-ota rollback` 手动回退。

## 自动回滚（UEFI CheckpointDxe）

首级 bootloader 仍只读取槽后缀，不会递减 `tries_remaining`；自动回滚由 UEFI 的
`CheckpointDxe` 完成。它在每次启动读到 `misc+2048` 的 `bootloader_control` 后：

1. 只有当前槽 `successful=0`、对端 `successful=1` 时才处理；
2. 当前槽 `tries_remaining>0` 时减 1，重算 CRC，写回 `misc` 的 4 KiB 块并读回校验；
3. 减到 0 时把 `slot_suffix` 切到对端，对端设 `priority=15/tries=7/successful=1`，
   当前槽设 `priority=14/tries=0`，重算 CRC 并读回校验；
4. 切换成功后，本次启动直接改用对端 `boot_x` 的 OPDL 加载内核与 DTB。

写失败或读回失败只记录日志并保持当前槽，不会盲目切换。OS 侧
`UfsBioWrite()` 仍返回 `EFI_WRITE_PROTECTED`，UEFI 内部也只写 `misc` 的 BCB
块，不碰 `boot_a`/`boot_b` 镜像。`opd-ota pending N` 可把当前槽的尝试次数
缩短到 N。

## 边界与未验证项

- 当前设备实际运行的 UEFI FD 来自 **a 槽**（2026-12-06 自建 FD，
  BIOS 日期 `12/06/2026`）。新的 `CheckpointDxe` 已编译为
  `SILICIUM_UEFI.fd`（`10d1b63a…`）；先试写 b 槽时 BIOS 日期仍是
  `11/27/2026`、tries 未递减，确认 **b 槽的 UEFI FD 不参与启动**，b 槽
  只能更新内核/DTB。随后在 b 槽运行时把同一候选写入 a 槽并切回 a，
  BIOS 日期变为 `12/06/2026`，自动回滚代码已实际运行。a 槽旧镜像备份在
  设备 `/root/boot_a-before-uefi-ab.img`（`8268ccbd…`），b 槽是原 r238
  镜像（`4540a640…`），两槽均 successful。发布包
  新 FD 已纳入 **r239-uefi-ab** 发布产物（`boot-r239-uefi-ab*.img`、
  `SILICIUM_UEFI-opd2407-r239-uefi-ab.fd`）；r238-flash 仍保留为回滚基线。
- `opd-slot-successful.service` 已从 `multi-user.target` 改挂到
  `graphical.target`（`After=local-fs.target graphical.target`）；到不了图形目标
  就不会标记成功。但 `graphical.target` 本身不保证显示管理器/桌面完全健康，
  更细的健康门禁仍待补。
- 新槽的 UEFI FD 本身损坏时，首级 bootloader 可能连 UEFI 都进不去；本机制
  无法恢复，仍需串口或 fastboot。
- 本机 UEFI 变量在重启后不持久（已实测 NON_VOLATILE 变量重启即消失），所以
  尝试计数只能放在 `misc`，不能放 efivarfs。
- 内核挂死但设备没有复位时，UEFI 没有下一次启动机会；tries 只在每次 UEFI
  启动时递减，仍需 panic/watchdog 把失败启动变成一次重启。

## 实测记录（2026-12-05）

- 把 r238 的 b 槽镜像写完并切到 `_b`，重启正常，`opd-slot-successful.service`
  把 b 标成 successful=1。
- `opd-ota pending 1` 后重启，tries 仍为 1，确认 r214 旧 FD 无自动递减；
  2026-12-06 自建 FD 已补上该行为。
- `opd-ota rollback` 后重启回到 `_a`，系统 `systemctl --failed` 为空。

## 实现与验证记录（2026-12-06）

- 源码：`firmware/degasPkg/Drivers/CheckpointDxe/UfsBlockIo.h` 的 `UfsSlotTick()`；
  `UfsCopy.h` 增加 uncached DMA 写；`UfsCapacity.h` 允许 SYNCHRONIZE CACHE(10)。
- Host 回归：`firmware/diagnostic/tests/test_degas_ufs_blockio.c` 覆盖
  read-only BlockIo、发布阶段和 BCB 递减/换槽/写失败保持原槽；
  `-fshort-wchar` 编译并运行通过。
- UEFI 构建：`firmware/tools/build_opd.sh` 成功，FV 使用率
  `FVMAIN 92%`、`FVMAIN_COMPACT 34%`；最终候选 `SILICIUM_UEFI.fd`
  SHA-256 为 `10d1b63acf815398b36da235071211bb66d2068272f725eb674e2b6142505e7e`。
- b 槽试刷：候选镜像 `0b632d49…` 写入 `boot_b` 并切到 `_b` 启动，系统正常，
  但 `bios_date` 仍为 `11/27/2026`、`tries` 仍为 7。由此确认实际 UEFI FD
  来自 a 槽，b 槽的新 FD 不参与启动；b 槽随后恢复原 r238 镜像。
- 恢复通道实测：设备进 fastboot 后 `fastboot devices` 返回
  `8PIRSSU465UCOZ5X`、`product: k6897v1_64`；`fastboot reboot` 能回到系统，
  确认 a 槽试写前有带外恢复路径。
- a 槽写入：切到 b 运行后，用 `opd-ota write output/test/boot-r238-flash-uefi-ab-a.img --slot a --no-activate`
  写入候选（`0b632d49…`，整分区读回校验通过），再 `opd-ota activate a`
  重启；启动后 `bios_date` 为 `12/06/2026`，确认新 UEFI 已运行。
- 递减实测：临时停用 `opd-slot-successful.service`，`opd-ota activate b` +
  `opd-ota pending 1` 后重启；b 正常启动，`opd-ota status` 显示
  b `tries=1→0`、仍为 `_b`。
- 换槽实测：不再改 BCB，直接再重启；UEFI 发现 b `tries=0`、a
  `successful=1`，自动切到 `_a` 并从 a 的 OPDL 启动，`opd-ota status`
  显示 `suffix=_a`、b `tries=0/successful=0`。随后恢复
  `opd-slot-successful.service`，把 b 重新标成 successful，并切回 a；
  当前两槽均 successful，a active。

## 恢复通道

- 设备能进系统：直接用 `opd-ota activate` / `rollback` 改回可用槽。
- 设备不能进系统：串口（`console=ttyAMA0`）或 fastboot。写 `misc` 之前确认
  至少有一条带外通道可用；`boot_a`/`boot_b` 都是 64 MiB，写坏一个槽不影响另一个。
