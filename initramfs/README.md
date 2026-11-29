# initramfs

`initramfs/init` 是直接内嵌到内核 `Image` 中的启动脚本（基于静态链接的 `busybox` 运行）。它的职责很纯粹：在进入真正的 Arch Linux ARM 根文件系统之前，建立好应急通信通道、清理可能导致启动异常的状态标志，并安全挂载 `userdata` 分区。

## 设计思路

1. **优先建立带内调试通道**：在探测和挂载存储设备前，先初始化 USB ACM 串口（`/dev/ttyGS0`）与 UMS 大容量存储 gadget。即便后续根文件系统损坏或挂载失败，主机侧依然能保留可靠的调试与救援通道。
2. **清理残留 BCB 标志**：启动早期清除 `misc` 分区中残留的 `boot-recovery` 等标记，防止原厂 LK 误判并锁定设备进入 recovery 导致无法使用 fastboot。
3. **适配异步 UFS 探测**：板载 UFS 控制器完成初始化的时间可能晚于 initramfs 启动，`find_root` 会按分段递增间隔重试查找 `PARTNAME=userdata`（或 `LABEL=archroot`）分区，必要时尝试兜底唤醒。
4. **零外部依赖**：完全依赖静态 `busybox` 与 `/sys` 接口，不依赖完整的 `udev` 或外部动态库。
5. **保留修复机会**：仅在确认根分区正常且关键修复逻辑执行成功后才标记完成状态，避免因中途出错导致后续无法再次触发修复。

---

## 重新打包与编译

如果修改了 `initramfs/init`，需要重新生成 `output/arch-initramfs.cpio` 并重新编译内核 `Image`（仅重新打包 `boot` 镜像不会更新已内嵌在 `Image` 里的 initramfs）：

```bash
mkdir -p /tmp/opd-initramfs/{bin,dev,proc,sys,tmp}
cp initramfs/init /tmp/opd-initramfs/init
cp /path/to/aarch64-static-busybox /tmp/opd-initramfs/bin/busybox
( cd /tmp/opd-initramfs && find . -print0 | cpio --null -o -H newc ) > output/arch-initramfs.cpio
```

在内核 `.config` 中需确保启用以下两项（`scripts/build-kernel.sh` 会自动更新路径）：

```text
CONFIG_INITRAMFS_SOURCE="/绝对路径/output/arch-initramfs.cpio"
CONFIG_INITRAMFS_COMPRESSION_GZIP=y
```

---

## 串口日志与排查

UEFI 将控制权移交给内核后，可通过主机端连接 `/dev/ttyACM0`（波特率 `115200`）查看 initramfs 输出：

- `opd-bcb:` 开头的 BCB 清理状态；
- UFS 设备探测与根分区查找进度；
- `switch_root` 失败时的具体错误提示。

如果卡在根挂载阶段，重点核对 `userdata` 分区是否已格式化为 Btrfs 并设置了 `archroot` 标签，以及挂载参数是否包含 `nodiscard`。
