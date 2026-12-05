# A/B slot 与 OTA

OPD2407 的启动链分两个物理槽：`boot_a` 与 `boot_b`。一块 64 MiB 的槽里同时装着
该槽的 UEFI FD（前 1 MiB 的 Android boot v4 头加 gzip 载荷）和 OPDL 尾部
（`0x700000` 起，描述内核 Image 与 DTB）。槽位由 `misc` 分区偏移 2048 的
`bootloader_control` 决定，首级 bootloader 挑选分区，UEFI 的 `CheckpointDxe` 再从
同一个槽读 OPDL 表。

`opd-ota` 负责写镜像和维护这个控制块；`opd-slot-successful.service` 在进入
multi-user 后把当前槽标记为已成功启动。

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
3. 失败时执行 `opd-ota rollback` 回到上一个 successful 的槽。

## 自动回滚的限制（实测）

本机的启动链只在 `misc` 里读取槽后缀，**不会递减 tries_remaining**。用
`opd-ota pending 1` 把当前槽置为 tries=1、successful=0 后重启，`misc` 里的
tries 仍为 1，说明首级 bootloader 没有实现 Android 的“尝试计数 + 失败换槽”。
因此：

- 新槽能启动但系统有问题时，可在系统内 `opd-ota rollback` 手动回退。
- 新槽的 OPDL 无效（UEFI 校验失败）或内核早期就挂死时，设备不会自动回退，
  需要串口或用另一台机器走 fastboot 恢复。

要让失败自动换槽，需要在首级 bootloader 或 UEFI 侧实现 tries 递减与换槽逻辑；
当前 UEFI 的 UFS BlockIo 是只读的，且本仓库还没有可用的 UEFI 构建/刷写环境，
所以暂未做。本文档与 `docs/status.md` 都按“手动回滚”描述能力。

## 实测记录（2026-12-05）

- 把 r238 的 b 槽镜像写完并切到 `_b`，重启正常，`opd-slot-successful.service`
  把 b 标成 successful=1。
- `opd-ota pending 1` 后重启，tries 仍为 1，确认无自动递减。
- `opd-ota rollback` 后重启回到 `_a`，系统 `systemctl --failed` 为空。

## 恢复通道

- 设备能进系统：直接用 `opd-ota activate` / `rollback` 改回可用槽。
- 设备不能进系统：串口（`console=ttyAMA0`）或 fastboot。写 `misc` 之前确认
  至少有一条带外通道可用；`boot_a`/`boot_b` 都是 64 MiB，写坏一个槽不影响另一个。
