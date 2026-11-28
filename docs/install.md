# 安装、刷写与回滚

> 刷写会改写启动分区。**先备份**，再确认镜像 SHA256，再确认设备当前槽位。
> 本机原厂 Android 的完整分区备份在仓库外的 `备份/partitions/`，清单是
> `备份/manifest.tsv`。

## 0. 风险与前提

- bootloader 已解锁（`secure:no`）。设备不支持 `fastboot boot` / `fastboot fetch`，
  只能 `flash`。
- 不要执行 `fastboot reboot recovery`：它会把 `misc` 的 BCB 写成 `boot-recovery`，
  而 Linux 不消费该标志，LK 又会先处理 BCB，最终 fastboot 入口会永久消失。
- 不要在没有带内通道（UMS / 串口 / SSH）时写 `misc`。
- 不要把 `userdata`、`super`、`metadata`、`vbmeta` 当作普通分区反复重刷；
  每次写之前确认分区名、大小和镜像 SHA256。
- 两个槽必须刷同一份完整镜像。UEFI 按当前槽读 OPDL/Image/DTB。

## 1. 主机准备

```bash
# Arch Linux
sudo pacman -S android-tools git python clang lld llvm aarch64-linux-gnu-binutils \
               dtc bc flex bison openssl
```

需要能访问设备的 `adb` / `fastboot`。如果 `ssh pad` 报
`Bad owner or permissions on /etc/ssh/ssh_config.d/...`，用：

```bash
ssh -F /dev/null -i ~/.ssh/opd2407_ed25519 -o StrictHostKeyChecking=no root@10.0.0.202
```

## 2. 备份原厂分区（第一次刷机前必做）

设备运行原厂 Android、已 root（SukiSU）时：

```bash
# 在仓库目录外准备一个备份目录
./scripts/backup-partitions.sh ~/opd2407-backup
```

脚本会：

1. 用 `adb shell su -c dd` 逐个 dump 分区；
2. 记录 `name / size / sha256 / device_size / status` 到 `manifest.tsv`；
3. 失败自动重试 3 次，已完成的文件跳过。

至少要确认以下分区是 `ok`：

```text
boot_a boot_b vbmeta_a vbmeta_b init_boot_a init_boot_b dtbo_a dtbo_b
misc boot_para super userdata
```

`super` 和 `userdata` 很大（约 12 GB + 240 GB），如果不打算回 Android 可以只备份
前 9 个；但 `boot_a`/`boot_b`/`vbmeta_*` 必须完整。

没有 root 时，用 UMS：UEFI 的 initramfs 会建一个 UMS gadget，主机上出现
`/dev/sdX`，用 `dd` 读整个分区并记录 SHA256。两种方式都要保留 `manifest.tsv`。

## 3. 获取或构建镜像

当前版本产物在 `output/images/`：

```text
boot-r220-larb29.img                 # 完整 boot 镜像（A/B 通用）
SILICIUM_UEFI-opd2407-r214.fd        # 仅 UEFI FD，调试用
Image-r206                           # 内核
opd2407-r220.dtb                     # DTB
```

自己构建见 [`build.md`](build.md)。刷之前核对：

```bash
sha256sum output/images/boot-r220-larb29.img
# 7c030d2e0e3aa1de19ac77e61ffc50812bc3ab5b675c640b4341cf190885c354
```

## 4. 进入 fastboot

```bash
adb reboot bootloader
# 或关机后按住音量键 + 电源，具体组合随固件版本变化
fastboot devices
fastboot getvar current-slot   # 只读，用于记录；切换槽位用 misc，不靠 set-active
```

正常启动用 `fastboot reboot`，不要 `fastboot reboot recovery`。

## 5. 首次安装：处理 vbmeta

原厂 `vbmeta_a` 的 flags 可能为 0（校验开启），而我们的 boot 镜像没有对应的
AVB 签名，会触发复位循环。本项目设备上的做法是用 `vbmeta_b` 的内容覆盖
`vbmeta_a`（flags=`0x3`，关闭校验和哈希树）：

```bash
# 只有在你已经备份 vbmeta_a 的前提下执行
fastboot --disable-verity --disable-verification flash vbmeta_a 备份/partitions/vbmeta_b.img
```

这一步因设备状态而异；如果设备本来就已经关闭校验，不要重复写。写之前用
`fastboot getvar` 和 `备份/manifest.tsv` 核对原厂哈希。

## 6. 刷 boot（两个槽）

```bash
IMG=output/images/boot-r220-larb29.img
fastboot flash boot_a "$IMG"
fastboot flash boot_b "$IMG"
fastboot reboot
```

写完可以读回校验：

```bash
# 主机 fastboot 没有直接读回命令时，启动 Linux 后用 UMS/dd
sha256sum /dev/disk/by-partlabel/boot_a
sha256sum /dev/disk/by-partlabel/boot_b
```

首次启动会进入自定义 initramfs：

1. 建 USB ACM 串口和 UMS 盘（带内通道优先）；
2. 清掉 `misc` 里残留的 BCB；
3. 等 UFS attach，按 label `archroot` 找根；
4. 挂 `userdata`（btrfs，`nodiscard`），`switch_root` 到 systemd。

如果根挂载失败，initramfs 会每 20 s 重试，并在串口打印原因。

## 7. 安装 rootfs

仓库不附带 12 GB 的 rootfs 镜像。两种方式：

**A. 复用已有镜像**：把 `archroot-host.btrfs.img`（btrfs，label `archroot`）
用 UMS/dd 写到 `userdata`，再 `btrfs filesystem resize max`。镜像的历史 SHA256
在工作记录附录 B。

**B. 从 Arch Linux ARM 安装**：

```bash
# 主机侧解压到 userdata（可以是镜像文件或 UMS 块设备）
sudo mount /dev/sdX /mnt
sudo tar -xpf ArchLinuxARM-aarch64-latest.tar.gz -C /mnt
# 然后 chroot 或首次启动后安装基础包
```

再把 `rootfs/overlay/` 覆盖到根文件系统，安装 KDE、NetworkManager、BlueZ、
PipeWire、libcamera 等包。设备首次启动后通过 SSH 继续配置：

```bash
ssh -F /dev/null -i ~/.ssh/opd2407_ed25519 root@10.0.0.202
```

## 8. 回到 Android

```bash
fastboot flash boot_a 备份/partitions/boot_a.img
fastboot flash boot_b 备份/partitions/boot_b.img
fastboot --disable-verity --disable-verification flash vbmeta_a 备份/partitions/vbmeta_a.img
fastboot flash vbmeta_b 备份/partitions/vbmeta_b.img
fastboot erase userdata     # Android 会重新格式化 /data
fastboot reboot
```

`userdata` 现在是 Arch 的 btrfs，Android 首次启动会要求格式化，这是预期行为。
如果原厂 `vbmeta_a` 的 flags 本身有问题，按备份原样写回；不要用空 vbmeta 替代。

## 9. 绝对不要做

- 不要 `fastboot reboot recovery`。
- 不要在没有备份时写 `misc`、`vbmeta`、`dtbo`、`vendor_boot`、`init_boot`。
- 不要在只验证了一个槽的情况下重启；两个槽要么都刷，要么都不刷。
- 不要用 `/dev/mem` 读写物理寄存器；读错一次就可能整机挂死。
- 不要在 `mtu3` suspend 未修好时启用 `sleep.target`。
- 不要在构建时漏掉 `ARCH=arm64 LLVM=1`，否则会按 x86 重写 `.config`。
