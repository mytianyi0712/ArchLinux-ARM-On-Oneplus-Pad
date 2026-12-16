# 安装、刷写与回滚

> **发布状态（2026-12-16）**：开发候选 `r254-audit-fixes` 已在本机 a/b 双槽完成冷启、模块、Wi-Fi/蓝牙、GPU/相机、充电、热区和 OTA 写入/切换/回滚验收，冻结产物与清单（`release/r254-audit-fixes.json`、`release/r254-audit-fixes.sha256`）已在 GitHub Releases 预发布，可从公开仓库匿名下载（<https://github.com/mytianyi0712/ArchLinux-ARM-On-Oneplus-Pad/releases/tag/r254-audit-fixes>）；但公开可安装版本**仍为 NO-GO**（全新 rootfs 基础安装与权限门禁已复验，桌面首次启动与完整故障矩阵尚未完成），`output/` 中的历史镜像不能在全新设备或普通用户机器上视为安全基线。本文描述的是开发与验收流程；旧版 r220/r221 等回滚推荐已撤销，因为其内嵌 initramfs 会恢复未认证 root shell。刷写会解锁 Bootloader、关闭 AVB 校验且不支持 Secure Boot/lockdown；请勿把本移植与保留原厂安全属性的系统等同。
>
刷写过程会改写设备的启动分区。在动手之前，请务必完成三项准备：**完整备份原厂分区**、**核对目标镜像的 SHA256**、**确认目标槽位与运行槽位/应急通道**（`flash-boot.sh` 会拒绝写当前运行的槽）。

---

## 刷写前须知

- **Bootloader 状态**：需要已解锁 Bootloader（`secure:no`）。OPD2407 的 fastboot **不支持** `fastboot boot` 或 `fastboot fetch`，只能通过 `fastboot flash` 写入分区。
- **切勿执行 `fastboot reboot recovery`**：该命令会在 `misc` 分区写入 `boot-recovery` BCB 标志；Linux 系统启动后不会清除这一标志，而原厂 LK 会优先解析它，最终导致设备每次重启都尝试进 recovery 并丢失正常的 fastboot 入口。
- **谨慎操作 `misc` 分区**：在没有串口、UMS 或 SSH 等有效应急通道的情况下，不要主动修改 `misc`。
- **双槽载荷一致、UEFI 来自 a 槽**：UEFI 会读取 `misc` 中记录的当前活动槽位并从对应分区加载内核和 DTB，因此两槽的 `Image`/`DTB` 必须相同。r252 起使用统一 boot 镜像，不再维护 `-a`/`-b` 两种内核变体；但实际启动的 UEFI FD 仍来自 **boot_a**（2026-12-06 实测），`boot_b` 里的 UEFI FD 不参与启动，更新 UEFI 必须写 a 槽。若两槽都要换成含新 UEFI FD 的完整镜像，可分两次分别写非活动槽并重启（本机 r254 验收即这样做）。
- **`misc` 只在必要时动**：`flash-boot.sh` 不读写 `misc`；`opd-ota` 会按需修改 `misc` 的 BCB，并用内核命令行 `opd.boot_slot=a/b` 确认运行槽。没有该 token 的旧 UEFI 上 `opd-ota` 会拒绝操作；涉及 `misc` 的操作前必须确保有串口/UMS/fastboot 等应急通道。
- **切勿随意覆盖关键原厂分区**：`vbmeta`、`dtbo`、`init_boot`、`vendor_boot` 与 `super` 等分区在刷写前请反复核对名称与大小。

---

## 1. 主机环境准备

在 Arch Linux 主机上安装 `adb` 与 `fastboot`（如需自行编译内核/固件，也可一并安装编译链）：

```bash
sudo pacman -S android-tools git python clang lld llvm aarch64-linux-gnu-binutils \
               dtc bc flex bison openssl
```

---

## 2. 备份原厂分区（首次刷机必做）

如果平板仍运行原厂 Android 且已获取 root 权限（例如 SukiSU），可以通过 USB 调试直接导出原厂分区镜像（请将备份目录放在仓库之外，例如 `~/opd2407-backup`）：

```bash
./scripts/backup-partitions.sh ~/opd2407-backup
```

脚本会通过 `adb exec-out` 逐个读取分区并生成 `manifest.tsv` 记录大小与 SHA256（失败会自动重试 3 次，已完整备份的分区会校验 SHA256 后自动跳过）。**任何分区失败都会写入 manifest（状态为 `fail-*`）并以非零退出码结束**，不会再"失败仍 exit 0"；回滚前务必确认清单中没有非 `ok` 行。`--full` 会先检查备份盘剩余空间是否足够 `super + userdata`，不足则拒绝开始，避免备份到一半把盘写满。若希望同时备份约 12 GB 的 `super` 与 240 GB 的 `userdata` 以便日后无损还原完整 Android 系统，可加上 `--full` 参数：

```bash
./scripts/backup-partitions.sh ~/opd2407-backup --full
```

至少应确保以下核心分区在 `manifest.tsv` 中的状态全部为 `ok`：

```text
boot_a boot_b vbmeta_a vbmeta_b init_boot_a init_boot_b dtbo_a dtbo_b misc boot_para
```

> 若 Android 侧没有 root 权限，也可先保留一份可进系统的环境，在进入 Linux initramfs 后通过暴露出来的 USB UMS 块设备（`/dev/sdX`）用 `dd` 读出整盘或分区镜像并计算 SHA256。无论采用哪种方式，请妥善保存 `manifest.tsv`。

---

## 3. 准备并校验镜像

开发机上的历史产物位于 `output/images/` 与 `output/dtb/`（冻结候选包只按 `release/r254-audit-fixes.json` 由空 staging 校验，`make freeze-release`/`make check-release STAGING=...`；开发机 output/ 中的其他历史镜像不属于公开发布包）：

```text
output/images/boot-r254-audit-fixes-clean-a.img        # 完整干净 boot 镜像（64 MiB，含 r254 UEFI FD/Image/DTB）
output/images/SILICIUM_UEFI-opd2407-r254-audit-fixes.fd  # UEFI FD（2 MiB），与干净 boot 镜像里的 FD 一致
output/kernel/Image                                    # 内核 Image（两槽相同）
output/dtb/opd2407-r254-audit-fixes.dtb                # 设备树 DTB
output/modules/install/modules-7.3.4-r254-audit-fixes.tar  # 唯一 release 干净安装包（内树 + 声明的树外模块）
```

如需从源码自行构建，请先参考 [`build.md`](build.md)。刷机前核对基线产物的校验和：

```bash
sha256sum output/images/boot-r254-audit-fixes-clean-a.img output/kernel/Image \
          output/dtb/opd2407-r254-audit-fixes.dtb \
          output/modules/install/modules-7.3.4-r254-audit-fixes.tar
# 4663ee06c7ff222d531cde973017529368beea28db2194dc30cf48757ed290b2  boot-r254-audit-fixes-clean-a.img
# d401fc9860ef164e50ac9ed79c8f9e556d3fcc81d874e4a492bf60941d768f71  output/kernel/Image
# bd1b63f7bbb3f43c82753aca27078b4fa37fafc47dda60d7d349af5b4621d11e  opd2407-r254-audit-fixes.dtb
# d1f08cc2904d06bb16c534cc20dc7982b4acbbdb11aac97531a536687d005c18  modules-7.3.4-r254-audit-fixes.tar
```

> 当前开发候选基线是 r254-audit-fixes（内核 `7.3.4-r254-audit-fixes`，Image `d401fc98…`，DTB `bd1b63f7…`，
> UEFI FD `76a9d81e…`，模块包 `d1f08cc2…`）。完整镜像只有一个统一文件，`flash-boot.sh` 按槽位写同一文件即可；
> 实际启动的 UEFI FD 仍来自 a 槽。换 Image 时必须同批安装唯一的 `/lib/modules/7.3.4-r254-audit-fixes`：
> `rel="$(uname -r)"; tar -xf "modules-$rel.tar" -C /; depmod "$rel"`；不要往旧 `7.3.4/extra/` 手工复制
> `output/modules/*/*.ko`，否则旧模块可能遮蔽规范模块（发布审计 RC-15，见 [`build.md`](build.md) 2.0 节）。
> **不要**从 r251 及更早镜像中随意挑一个回滚：回滚前必须用 `python3 scripts/check-boot-init.py <boot.img>` 确认内嵌 init 是已审计版本；r220/r221、4 个 r222 实验镜像与 r223 使用会开放未认证 root shell 的旧 init，已于 2026-12-16 从 `output/` 移入仓库外 `../归档/隔离-危险旧init镜像-20261216/`（连同超 65,376 B 门限的 r253 实验件），不得分发或推荐。r252 是上一版可用回退（`2d0c5fb3…`），但仍需按同一方式核对 init。
> 匿名下载冻结候选（GitHub 预发布）：<https://github.com/mytianyi0712/ArchLinux-ARM-On-Oneplus-Pad/releases/tag/r254-audit-fixes>，资产即上述 5 个文件加 `r254-audit-fixes.json`/`r254-audit-fixes.sha256`；下载后在文件所在目录跑 `sha256sum -c r254-audit-fixes.sha256`。
> 公开安装仍为 NO-GO：冻结候选包已预发布，全新 rootfs 基础安装与权限门禁已复验（`scripts/install-rootfs.sh` 实装官方底包、overlay 与模块包），但桌面首次启动复验与完整故障矩阵尚未完成，详见 [`release-audit-2026-12-15.md`](release-audit-2026-12-15.md)。

---

## 4. 进入 fastboot 模式

```bash
adb reboot bootloader
# 也可在关机状态下通过物理按键组合进入 bootloader
fastboot devices
fastboot getvar current-slot   # 仅查看当前槽位；不要用 fastboot set_active 依赖单槽切换
```

---

## 5. 首次安装：关闭 AVB 校验（`vbmeta_a`）

原厂 `vbmeta_a` 默认的 flags 可能为 `0`（启用 AVB 校验），直接刷入未签名的自制 `boot` 镜像会触发校验失败并导致设备反复重启。在确认已备份 `vbmeta_a` 与 `vbmeta_b` 的前提下，可以使用原厂 `vbmeta_b`（flags 为 `0x3`，已禁用 verity 与校验）覆盖 `vbmeta_a`：

```bash
# 请确保已提前备份 ~/opd2407-backup/partitions/vbmeta_a.img
fastboot --disable-verity --disable-verification flash vbmeta_a ~/opd2407-backup/partitions/vbmeta_b.img
```

如果设备当前已经关闭校验，则不需要重复写入；刷写前建议先核对备份清单中的原厂哈希。

---

## 6. 刷写 boot 镜像（按槽位写对应变体）

**实际参与启动的 UEFI FD 来自 a 槽**，b 槽的 FD 区不会被用到（b 只提供内核/DTB 回滚）。因此：换 UEFI 要写 a 槽；写 b 槽只更新内核/DTB。

`flash-boot.sh` 会先读 `fastboot getvar current-slot`，**拒绝改写正在运行的槽**（与设备侧 `opd-ota` 要求 `--force` 同一理由：改写运行中的槽没有 A/B 兜底）——真的需要时设 `OPD_FORCE_ACTIVE=1`。常规做法是「写非活动槽 → 重启进新槽 → 再写另一槽」：

```bash
./scripts/flash-boot.sh output/images/boot-r254-audit-fixes-clean-a.img b   # 当前 a 运行
fastboot reboot
./scripts/flash-boot.sh output/images/boot-r254-audit-fixes-clean-a.img a
fastboot reboot
```

脚本会校验镜像大小是否为完整的 64 MiB（67,108,864 字节），并校验内容：`ANDROID!`
头、`0x1000` 处的 gzip 载荷（UEFI arena）、`0x700000` 处的 OPDL 描述表（magic/version/
header size/Image 与 DTB 的页对齐与范围，与固件 `Checkpoint.c` 的判据逐条一致）、arm64
`Image` 的 `ARMd` 标记与 PE `0xaa64`、DTB 的 FDT magic 与 64 KiB 上限；任一不符直接拒绝，
不会写入。槽位必须显式给 `a` 或 `b`；已取消一次写两槽的 `--both` 路径，避免把一个槽的 UEFI FD 写到另一个槽。它只写指定的
`boot_*` 分区，不碰 `misc`、`vbmeta` 与 `userdata`。2026-12-16 验收设备的 a/b 两槽均已刷入同一份 r254 干净镜像，当前从 a 槽运行；两槽的 `Image`/`DTB` 一致，新 UEFI 通过 `opd.boot_slot=a/b` 报告实际槽位。

进入系统后，可以通过 Linux 下的分区节点再次读取校验，确认两个槽位写入无误：

```bash
sha256sum /dev/disk/by-partlabel/boot_a /dev/disk/by-partlabel/boot_b
# 对比 output/SHA256SUMS 里对应 images/boot-*.img 的哈希（别信文档里的旧哈希，
# 每一版都会变）
```

首次启动会先进入内嵌的 initramfs，其执行流程为：
1. 优先初始化 USB ACM 串口与 UMS 大容量存储（即使后续挂根失败，也保留了应急调试通道）；
2. 清理 `misc` 分区中可能残留的 BCB 启动标志；
3. 等待板载 UFS 完成枚举，按 `PARTNAME=userdata` 或 `LABEL=archroot` 查找根分区；
4. 以 `nodiscard` 选项挂载 Btrfs 根文件系统并执行 `switch_root` 进入 systemd。

根挂载失败时，initramfs **每秒重试一次、最长 120 次（约 2 分钟）**，总时长由 `OPD_ROOT_TIMEOUT`（默认 300 秒）封顶；此时会在屏幕和 `/dev/ttyGS0` 串口给出具体原因。超过重试/超时上限后进入**救援模式**：在 `tty0` 与（插上 USB 时）`ttyGS0` 各开一个 root shell，并在 `OPD_ROOT_TIMEOUT` 到期后 `reboot -f`，不会无限挂死。调试时可在内核命令行传 `OPD_ROOT_TRIES=0` 立即进入救援分支；正常启动不会开放未认证 root shell。

> 注意：早期文档描述的“用户态 repair 分块脚本 / `opd-repair.done` 标记”在当前发布版 `initramfs/init` 中**并不存在**（审计 §2.9）。现在只有上面这套“重试 + 救援 shell + 超时重启”机制；`/run/opd-rescue` 是本次进入救援的标记文件，供 `userspace/opd-ttygs0-shell.sh` 识别，不是修复完成标志。若需从旧文迁移修复流程，请直接改 `initramfs/init` 并重新走 `make initramfs` + 重编内核。

### 6.1 回滚边界

不存在“一键回到任意旧版”的安全推荐。正常 OTA 回滚只允许回到**写入前真实已知成功、且其共享第一阶段/模块/rootfs 配套仍有效**的槽位；详见 `docs/ota.md` 与发布审计 RC-05/RC-11。若必须用 `flash-boot.sh` 手工回退，先核对镜像内嵌 init（`scripts/check-boot-init.py`）、DTB 是否在 65,376 B 门限内，并确保不覆写唯一可启动槽或活动 UEFI FD。r220/r221 单镜像 `--both` 路径仅保留为隔离开发工具，禁止作为公开发布回滚步骤。

---

## 7. 部署 Arch Linux ARM 根文件系统

由于体积较大（超过 10 GB），仓库不直接附带完整的 rootfs 镜像。你可以通过以下方式在 `userdata` 分区部署系统：

1. 将设备启动至 `initramfs`（或借助 UMS 模式将 `userdata` 暴露到主机为 `/dev/sdX`）；
2. 将 `userdata` 格式化为 Btrfs（标签设为 `archroot`），或直接将现成的 `btrfs` 根镜像写入后扩容至分区上限（`btrfs filesystem resize max /mnt`）；
3. 安装 rootfs 覆盖层与内核模块：用 `scripts/install-rootfs.sh` 作为受控安装入口（root 运行），它把 `rootfs/overlay/` 复制到临时 staging、显式 `chown 0:0` 并按类型设 `0755/0644`（脚本保留执行位，符号链接原样），再以 `tar --no-overwrite-dir` 写入目标根（不覆盖 `/etc`、`/usr` 等共享顶层目录的属主与属性），离线启用 unit 列表，最后用 `scripts/check-rootfs-perms.py` 校验 root 执行链、unit `Exec*` 与 `/etc/pam.d`、`/etc/systemd/system` 等不可被普通账户写入，任何一项失败即非零退出：
   ```bash
   # 全新 rootfs：先解压官方底包（目标目录须为空，如已挂载到 /mnt）
   sudo ./scripts/install-rootfs.sh --root /mnt --fresh /path/to/ArchLinuxARM-aarch64-latest.tar.gz
   # 已有系统升级（含实机 /，可加 --modules 同批解包模块并 depmod）
   sudo ./scripts/install-rootfs.sh --root /
   sudo ./scripts/install-rootfs.sh --root / --modules output/modules/install/modules-$(uname -r).tar
   # 只检查不写入（普通用户可用）
   ./scripts/install-rootfs.sh --root / --check-only
   ```
   不要从普通用户检出工作树用 `rsync -aHAX` 或不带 `--no-overwrite-dir` 的方式直接覆盖（会把目录和 PAM/unit 文件一起保留为普通用户可写）；详见 `rootfs/README.md`。全新底包安装后仍需在 chroot 内安装下方第 4–5 步的桌面包与用户，再首次启动；
4. 首次启动进入系统或 `chroot` 后，安装桌面及常用依赖包（当前 niri 栈：`niri-tablet`、`noctalia`、`fcitx5`、`fcitx5-chinese-addons`、`xwayland-satellite`、`greetd`、`xorg-xwayland`、`networkmanager`、`bluez`、`pipewire`、`wireplumber`、`libcamera`、`alsa-ucm-conf` 等，完整列表见 [`../rootfs/README.md`](../rootfs/README.md)）。当前内核已启用 Landlock（`CONFIG_SECURITY_LANDLOCK=y`），**不需要**再给 pacman 加 `DisableSandbox`；只有运行旧镜像时临时可用。
5. 创建桌面用户：默认账号名为 `mytianyi`（`opd-rootfix.sh` 首次启动时创建并锁定口令）；想用别的名字可在首次启动前把用户名写入 `/etc/opd/desktop-user`（一行），`opd-rootfix.sh`、`opd-firstboot-passwd` 与 `userspace/*/install.sh` 都按它解析，桌面配置种子（`opd-seed-user-config`）则直接写当前登录用户的 `$HOME`、不含用户名。先在本机终端/串口用 `opd-firstboot-passwd` 设置登录密码，再启用图形登录；SSH 只允许密钥登录，不要先把系统锁在无可用凭据的状态。greeter 采用 `greetd`（当前设备用 Noctalia greeter，`/etc/greetd/config.toml` 中 `command = "/usr/bin/noctalia-greeter-session -- --session niri"`，详见 [`desktop.md`](desktop.md)）。
6. 安装设备专属模块与服务：新构建只需把唯一 release 的干净安装包解到 `/` 并 `depmod`（推荐用上述 `install-rootfs.sh --modules output/modules/install/modules-$(uname -r).tar` 一并完成并校验），包内同时包含内树模块（含规范路径的 `lvts_thermal`、`zram`/`zsmalloc`、VCP/VDEC）和声明的树外模块（`extra/{camera,gpu,core,thermal,sensors,wifi,leds}/`）；手工等价命令为 `rel="$(uname -r)"; tar -xf "output/modules/install/modules-$rel.tar" -C /; depmod "$rel"`（包名与内核 `uname -r` 必须一致；构建脚本已运行 `scripts/check-modules-package.py` 门禁）。随后启用 `opd-thermal.service` 与 `opd-zram.service`；`opd-sensors` 由 `etc/modules-load.d/opd-sensors.conf` 开机加载；`opd-sched` 用 `userspace/opd-sched/install.sh` 安装（详见 [`build.md`](build.md) 的 2.1 / 2.3 节）；`opd-powerkey` 用 `userspace/powerkey/install.sh` 安装。`opd-gpu.service` 会先 `modprobe -q opd_gpu_pwr`，失败再按 `modinfo` 回退旧路径，按 [`build.md`](build.md) 的 GPU 安装步骤布置并保持依赖同批，不要与旧 `extra/` 混合复制。`opdface.service`/`opdface-fprint.service` 默认不启用，需要人脸时按 [`face-unlock.md`](face-unlock.md) 手动启用。屏幕键盘 `wvkbd-uinput` 需要 `/dev/uinput` 写权限，`opd-rootfix.sh` 已把桌面账号加入专用 `uinput` 组，不必先装手写笔。
7. `install-rootfs.sh` 已按 [`../rootfs/README.md`](../rootfs/README.md) 的 enable 列表离线启用 23 个 unit（含 `opd-zram.service`；`--no-enable` 可跳过）；如手工部署，按该列表用 `systemctl enable` 启用。内屏默认 60 Hz 在 niri 配置 `etc/opd/user-config/niri/config.kdl` 的 `output "DSI-1" { mode "2800x2000@60" }` 中固化，`opd-tabletctl` 可切 120 Hz；覆盖层还包含 `etc/xdg/autostart/opd-display-refresh.desktop`（旧 KDE 桌面的 `kscreen-doctor` 路径，niri 下不生效）。本机**不要**启用任何走 DPMS 的空闲息屏（会停 DSI 并打死 TDDI 触摸核），息屏走 `opd-powerkey` 的 `bl_power`。

日常维护时通过 SSH 登录平板即可（例如 `ssh root@<tablet-ip>`）。

---

## 8. 恢复回原厂 Android

如果需要恢复到原厂 Android 系统，在 fastboot 模式下刷回此前备份的原厂镜像，并擦除已改为 Btrfs 的 `userdata` 分区：

```bash
fastboot flash boot_a ~/opd2407-backup/partitions/boot_a.img
fastboot flash boot_b ~/opd2407-backup/partitions/boot_b.img
fastboot --disable-verity --disable-verification flash vbmeta_a ~/opd2407-backup/partitions/vbmeta_a.img
fastboot flash vbmeta_b ~/opd2407-backup/partitions/vbmeta_b.img
fastboot erase userdata     # Android 首次启动时会重新初始化 /data
fastboot reboot
```

---

## 刷写与使用禁忌

- 不要执行 `fastboot reboot recovery`。
- 救援 initramfs 在根挂载失败时会开放 root shell；调试结束后应恢复正式镜像并检查凭据，不要把开发救援通道当作发行版安全模型。
- 不要在没有完整备份时修改 `misc`、`vbmeta`、`dtbo`、`vendor_boot` 或 `init_boot`。
- 不要把「刷机」当成「OTA」：`opd-ota write` 走的是单槽 + 重启 + 自动成功的正常升级路径；`flash-boot.sh`/fastboot 直接覆写分区时才有「两槽都要一致 / 别写运行中的槽」的要求（脚本已强制）。
- 不要在用户态通过 `/dev/mem` 直接读写未知的物理寄存器地址，误读安全保留区会导致整机立即挂死。
- 系统挂起（s2idle）默认可用，但依赖两处配套：`/usr/lib/systemd/system-sleep/opd-usb-sleep` 钩子必须存在且可执行（睡眠前解绑 gadget UDC，唤醒后重绑，否则 `mtu3` 返回 `-EBUSY`）；不要 enable 旧的 `opd-usb-sleep.service`，以及 `systemd-*.service.d/99-opd-s2idle-watchdog.conf` 里的 `WatchdogSec=0`（sleep 超过 3 分钟时 systemd 会误杀 logind/journald）。这两项都在 `rootfs` 覆盖层里，不要单独删除。
- 手动编译内核时切勿遗漏 `ARCH=arm64 LLVM=1`。
