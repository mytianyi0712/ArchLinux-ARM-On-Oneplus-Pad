# A/B slot 与 OTA

OPD2407 的启动链分两个物理槽：`boot_a` 与 `boot_b`。一块 64 MiB 的槽里同时装着
该槽的 UEFI FD（前 1 MiB 的 Android boot v4 头加 gzip 载荷）和 OPDL 尾部
（`0x700000` 起，描述内核 Image 与 DTB）。槽位由 `misc` 分区偏移 2048 的
`bootloader_control` 决定，首级 bootloader 挑选分区，UEFI 的 `CheckpointDxe` 再从
同一个槽读 OPDL 表；实际启动的 UEFI FD 仍只来自 **a 槽**。

`CheckpointDxe` 在每个启动尝试读取同一个控制块，递减待启动槽的 `tries_remaining`，
计数耗尽后把 `slot_suffix` 切到另一个 `successful=1` 的槽，并在本次启动直接从该槽的
OPDL 加载内核；同时向 `/chosen/bootargs` 追加唯一的 `opd.boot_slot=a|b`，告诉用户态
本次真正从哪个槽启动。`opd-ota` 只认这个内核命令行 token，不从 BCB 猜测运行槽。

`opd-ota` 负责写非活动槽、校验完整镜像和维护控制块；`opd-slot-successful.timer`
在开机 30 s 后启动 `opd-slot-successful.service`，等待 `graphical.target` 与真实的
`display-manager.service`，再运行健康检查并标记当前槽成功。健康检查不是挂在
`graphical.target` 上，因此不会自己阻塞自己要等待的目标。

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
# 查看实际运行槽（opd.boot_slot token）、BCB 槽位与未决事务
sudo opd-ota status

# 把 64 MiB 镜像写到非活动槽，校验读回后切换过去（下次启动生效）
sudo opd-ota write output/images/boot-r254-audit-fixes-clean-a.img

# 只写不切换
sudo opd-ota write IMAGE --slot b --no-activate

# 手动切到某个槽（该槽必须已经写入并校验过）
sudo opd-ota activate b

# 立即重新执行健康检查 / 标记当前槽成功
sudo opd-ota health-check --wait 180
sudo opd-ota mark-successful --wait 180

# 切回另一个已标记 successful 的槽
sudo opd-ota rollback

# 中断后核对事务状态，不猜测未完成的写入是否成功
sudo opd-ota recover
```

安全约束：

- 运行槽（由 `opd.boot_slot` 确认）永远不能作为 `write` 目标；
- 已有一个未决 OTA 事务时拒绝再开新事务，先 `opd-ota recover`；
- 写目标前先在 BCB 中撤销其 `successful`，保留当前已知好槽；
- `write` 读取块设备真实容量（`blockdev --getsize64`），校验 64 MiB 镜像的
  `ANDROID!`、OPDL、ARM64 Image、DTB 安全尺寸和完整复合 SHA-256；
- 激活前目标必须已写入并校验；**只写 OPDL/内核/DTB 尾部，目标槽自己的 UEFI FD
  前缀原样保留**。需要同时更新两槽 UEFI FD 时，必须走 fastboot 分别写 `boot_a`/`boot_b`；
- 所有状态变化由 `/var/lib/opd-ota/lock` 串行化，并在改 BCB 前写入
  `/var/lib/opd-ota/transaction.json`，供 `recover` 核对。

正常 OTA 流程：

1. `opd-ota write IMAGE`：确认运行槽和事务状态，撤销目标成功标记，写非活动槽并
   整分区校验，再设为待启动（`tries=7`）。
2. 重启。新槽启动后由定时器等待图形会话与显示管理器，健康通过则自动标记
   `successful=1`。
3. 若新槽不能启动，装有新 UEFI FD 的机器由 `CheckpointDxe` 递减 tries，耗尽后
   自动回到上一个 successful 槽；正常启动到系统但健康检查失败时，也可在仍有
   tries 的情况下重启，或手动执行 `opd-ota rollback` 回退（需要能进入系统）。

## 自动回滚（UEFI CheckpointDxe）

首级 bootloader 仍只读取槽后缀，不会递减 `tries_remaining`；自动回滚由 UEFI 的
`CheckpointDxe` 完成。它在每次启动读到 `misc+2048` 的 `bootloader_control` 后：

1. 只有当前槽 `successful=0`、对端 `successful=1` 时才处理；
2. 当前槽 `tries_remaining>0` 时减 1，重算 CRC，写回 `misc` 的 4 KiB 块并读回校验；
3. 减到 0 时把 `slot_suffix` 切到对端，对端设 `priority=15/tries=7/successful=1`，
   当前槽设 `priority=14/tries=0`，重算 CRC 并读回校验；
4. 切换成功后，本次启动直接改用对端 `boot_x` 的 OPDL 加载内核与 DTB，并追加
   对应 `opd.boot_slot=a/b`。

写失败或读回失败只记录日志并保持当前槽，不会盲目切换。OS 侧
`UfsBioWrite()` 仍返回 `EFI_WRITE_PROTECTED`，UEFI 内部也只写 `misc` 的 BCB
块，不碰 `boot_a`/`boot_b` 镜像。`opd-ota pending N` 可把当前槽的尝试次数
缩短到 N（仅测试用）。

## 2026-12-16 r254 实机验证

- 设备 a/b 两槽均刷入含 r254 UEFI FD、`7.3.4-r254-audit-fixes` Image 与 DTB 的
  `boot-r254-audit-fixes-clean-a.img`（`4663ee06…`），两槽都能冷启动；新 UEFI
  正确追加 `opd.boot_slot=a` / `opd.boot_slot=b`。
- a 运行执行 `opd-ota write` 写入 b：块设备容量校验通过，整分区读回一致，切到 b
  重启后健康检查自动把 b 标为 `successful=1`。
- b 运行执行 `opd-ota rollback` 切回 a，重启正常；最终 a 槽运行 r254，a/b 均
  successful，`systemctl --failed` 为空。
- 本轮还实测了 Wi-Fi/蓝牙/GPU/相机/普通充电/热区在干净模块树下的冷启；见审计
  §8。一次早期失败（首次 r254 模块混装导致 Wi-Fi/蓝牙失败）回退到 r252 时，使用
  了保留的旧 boot/模块树和 fastboot/misc 备份，不应当作 OTA 自动回滚已验证。

## 边界与未验证项

- **未验证故障注入**：故意写坏目标镜像、写入/激活中掉电、tries 耗尽后的自动
  换槽、坏槽无法启动、健康检查失败后的自动退场。现有成功路径不等于无人值守
  更新器已通过。
- 新槽的 UEFI FD 本身损坏时，首级 bootloader 可能连 UEFI 都进不去；本机制
  无法恢复，仍需串口或 fastboot。
- 内核早期挂死且没有复位时，UEFI 没有下一次启动机会；tries 只在每次 UEFI
  启动时递减。早期 panic 自动复位、硬件 watchdog 覆盖未实测（`panic=0` 与
  `kernel.panic=10` 的用户态配置不能替代启动链验证）。
- 本机 UEFI 变量在重启后不持久（已实测 NON_VOLATILE 变量重启即消失），所以
  尝试计数只能放在 `misc`，不能放 efivarfs。
- 健康门禁等待图形目标和显示管理器，但不等于桌面每个应用完全健康；更细的
  健康检查仍待补。
- 旧 UEFI（没有 `opd.boot_slot` token）上 `opd-ota` 会拒绝操作，必须先通过
  fastboot 更新 a 槽 UEFI FD。

## 恢复通道

- 设备能进系统：优先用 `opd-ota rollback` 或 `opd-ota recover`；旧 UEFI 缺
  token 时，使用 fastboot 写回已备份的 boot/misc 镜像。
- 设备不能进系统：串口（`console=ttyAMA0`）、initramfs 救援 shell（紧急时
  可传 `OPD_ROOT_TRIES=0`）或 fastboot。写 `misc` 或 UEFI 之前确认至少有一条
  带外通道；`boot_a`/`boot_b` 都是 64 MiB，写坏一个槽不影响另一个，但两槽都
  写坏（包括同时写错 UEFI FD）仍需要外部恢复手段。
- 发布/回滚备份：设备 `/root/boot-r254-audit-fixes-clean-a.img`、本地
  `backup/2026-12-15-before-r254/` 保留 r252 boot/misc 镜像；r254 产物哈希见
  `output/SHA256SUMS`。
