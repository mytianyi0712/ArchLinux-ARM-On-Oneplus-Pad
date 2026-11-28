# initramfs

`initramfs/init` 是内核内嵌的 initramfs 的 init 脚本（静态 busybox）。它不负责
桌面，只负责把设备安全地带到真正的 rootfs。

## 设计规则

1. **带内通道优先**：先建 USB ACM 串口和 UMS gadget，再挂根；设备挂死时至少还有
   一条可用的数据通道。
2. **清理 BCB**：启动早期清掉 `misc` 里残留的 `boot-recovery` 等标志，避免
   fastboot 入口永久消失。
3. **根挂载重试**：UFS attach 可能晚于 initramfs，`find_root` 分段递增重试，
   attach 后兜底一次。
4. **不依赖 udev**：只用 busybox 和 `/sys`，不加载完整 rootfs 的模块。
5. **可回滚**：挂根失败时不写 `opd-repair.done`，保留下一次启动的修复机会。

## 打包

```bash
mkdir -p /tmp/initramfs/{bin,dev,proc,sys,tmp}
cp initramfs/init /tmp/initramfs/init
cp /path/to/busybox /tmp/initramfs/bin/busybox
( cd /tmp/initramfs && find . -print0 | cpio --null -o -H newc ) > output/arch-initramfs.cpio
```

内核配置：

```text
CONFIG_INITRAMFS_SOURCE="/绝对路径/output/arch-initramfs.cpio"
CONFIG_INITRAMFS_COMPRESSION_GZIP=y
```

改完 initramfs 必须重编 `Image`；只换 boot 镜像不会更新它。

## 调试

串口：`screen /dev/ttyACM0 115200`（UEFI 之后由内核接管）。initramfs 会打印：

- `opd-bcb: cleared ...`
- UFS attach / 根设备查找
- `switch_root` 失败原因

如果根挂不上，先确认分区 label 是 `archroot`，再检查 btrfs 和 `nodiscard`。
