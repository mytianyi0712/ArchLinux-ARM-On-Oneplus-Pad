# initramfs

`initramfs/init` 是直接内嵌到内核 `Image` 中的启动脚本（基于静态链接的 `busybox` 运行）。它的职责很纯粹：在进入真正的 Arch Linux ARM 根文件系统之前，建立好应急通信通道、清理可能导致启动异常的状态标志，并安全挂载 `userdata` 分区。

## 设计思路

1. **优先建立带内调试通道**：在探测和挂载存储设备前，先初始化 USB ACM 串口（`/dev/ttyGS0`）与 UMS 大容量存储 gadget。即便后续根文件系统损坏或挂载失败，主机侧依然能保留可靠的调试与救援通道。
2. **清理残留 BCB 标志**：启动早期清除 `misc` 分区中残留的 `boot-recovery` 等标记，防止原厂 LK 误判并锁定设备进入 recovery 导致无法使用 fastboot。
3. **适配异步 UFS 探测**：板载 UFS 控制器完成初始化的时间可能晚于 initramfs 启动，`mount_root` 会**每秒重试一次、最长 `OPD_ROOT_TRIES=120` 次（约 2 分钟）**，总时长由 `OPD_ROOT_TIMEOUT=300` 秒封顶；期间按 `PARTNAME=userdata`、旧布局 `/dev/sd?87`、`LABEL=archroot` 三路依次尝试，并在需要时 rebind UFS 主机。
4. **零外部依赖**：完全依赖静态 `busybox` 与 `/sys` 接口，不依赖完整的 `udev` 或外部动态库。
5. **失败不挂死**：根挂载超过重试/超时上限后进入**救援模式**——`tty0` 与串口各起一个 root shell，并在 `OPD_ROOT_TIMEOUT` 到期后 `reboot -f`；只读挂载且无法 remount rw 也走同一路径，不再带着只读根进 `switch_root` 然后 PID1 死亡。`/run/opd-rescue` 只是"本次进入救援"的标记，会被转发到新根的 `/run`，供 `opd-ttygs0-shell.sh` 识别（该脚本只有救援模式才给 root shell，正常启动只输出日志）。
6. **镜像内容自检**：`scripts/flash-boot.sh` 在写设备前校验 Android/OPDL/Image/DTB 各 magic、OPDL 版本与 DTB 的 64 KiB 上限；UMS 的 8 GB btrfs 存储只有在 `mkfs.btrfs` 成功后才暴露给主机。
7. **脚本单一来源**：`opd-rootfix.sh` 与 `opd-ttygs0-shell.sh` 的正式版本在 `rootfs/overlay/usr/local/sbin/`，initramfs 只在根文件系统**缺少**该文件时才写一个最小 fallback（并在日志里注明）。早期 initramfs 每次启动用内嵌 heredoc 覆盖 overlay 版本，导致 overlay 改动永远不生效、两份脚本漂移（审计 §3.1/§16.2）；现在 overlay 始终优先。

> 早期设计里的“用户态 repair 分块脚本 + `opd-repair.done` 完成标记”在当前 `initramfs/init` 中**已不存在**（审计 §2.9 指出文档与实现脱节）；现在没有自动修复 rootfs 的逻辑，需要修复时用救援 shell 手工完成。

---

## 重新打包与编译

如果修改了 `initramfs/init`，用仓库脚本重建归档（它会校验归档内 `init` 与源码 sha256 一致），再重新编译内核 `Image`（仅重新打包 `boot` 镜像不会更新已内嵌在 `Image` 里的 initramfs）：

```bash
./scripts/build-initramfs.sh            # 或 make initramfs；默认写 build/arch-initramfs.cpio
```

在内核 `.config` 中需确保启用以下两项（`scripts/build-kernel.sh` 会自动更新路径）：

```text
CONFIG_INITRAMFS_SOURCE="/绝对路径/build/arch-initramfs.cpio"
CONFIG_INITRAMFS_COMPRESSION_GZIP=y
```

---

## 串口日志与排查

UEFI 将控制权移交给内核后，可通过主机端连接 `/dev/ttyACM0`（波特率 `115200`）查看 initramfs 输出：

- `opd-bcb:` 开头的 BCB 清理状态；
- UFS 设备探测与根分区查找进度；
- `switch_root` 失败时的具体错误提示。

如果卡在根挂载阶段，重点核对 `userdata` 分区是否已格式化为 Btrfs 并设置了 `archroot` 标签，以及挂载参数是否包含 `nodiscard`。
