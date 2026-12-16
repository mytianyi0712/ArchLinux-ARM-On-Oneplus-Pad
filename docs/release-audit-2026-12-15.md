# OPD2407 发布就绪审计 · 2026-12-15

**结论：公开可安装版本门禁仍为 NO-GO；开发候选 r254 已通过本机双槽核心验收。** 2026-12-16 设备已从 r252 更新到 `7.3.4-r254-audit-fixes`，新 UEFI 槽位 token、A/B 写入切换/自动成功标记/回滚及 Wi-Fi、蓝牙、充电、GPU、相机、热区均实测通过（§8）。冻结候选包（`release/r254-audit-fixes.json`）已通过空 staging 发布门并在 GitHub Releases 预发布（tag `r254-audit-fixes`），但全新 rootfs 基础安装与权限校验已复验（§RC-02），桌面首次启动和完整硬件/故障矩阵仍未完成，因此不能把它宣传为普通用户可直接安装的成品；尤其不要按现有文档推荐 r220 回滚，或把 `opd-ota` 的未测试故障路径当作已验证的无人值守更新器。

**范围与口径。** 已提交源码 `9640b5c`（与当时本地 `origin/main` 一致）、既有未提交工作树、本地 `output/`、经 SSH 只读观察的一台 OPD2407 分开取证。下文源码路径相对 Git 根 `main/`，默认行号为当时工作树；涉及既有未提交改动时另注。**P0**＝发布路径存在严重安全/设备风险，须先撤掉该路径或修复；**P1**＝公开安装/回滚或所宣称功能的阻断；**P2 / 待验**＝边界、诊断或覆盖矩阵，不能把没有复测当作故障已复现。源码缺陷不等于这台机器已经受影响。初审未写设备。随后经授权分阶段验证：先部署用户态修复（§6），再构建并尝试上机 r254（§7）；首次 r254 因模块混装导致 Wi-Fi/蓝牙初始化失败并回退至 r252，修复打包后重新构建唯一 `kernelrelease` 并在本机 a/b 槽完成验收（§8）。以下区分历史结果与当前状态。


## 0. 本轮修复进展（2026-12-15 工作树；2026-12-16 实机更新）

> **公开安装结论仍为 NO-GO；开发候选 r254 已通过本机双槽核心验收。** 使用唯一 `kernelrelease` `7.3.4-r254-audit-fixes` 重建模块包，修掉 RC-15 及实机暴露的 RC-16～RC-19。设备 a/b 槽均已冷启，新 UEFI 的 `opd.boot_slot=a/b`、`opd-ota write` 切换、自动成功标记和手动回滚实测通过（§8）。冻结候选包与匿名下载链已于 2026-12-16 建立（GitHub Releases 预发布 `r254-audit-fixes`）；全新 rootfs 基础安装（ArchLinuxARM 底包 + overlay + r254 模块 + 离线 enable + 权限门禁）已复验，桌面首次启动、睡醒/硬复位/快充/故障注入矩阵仍未完成。

| ID | 当前状态 | 已完成与验证 |
|---|---|---|
| RC-01 | **已撤销危险推荐；产物已隔离（2026-12-16）** | `docs/install.md` 删除 r220 回滚步骤并标注 r251 以前须用 `scripts/check-boot-init.py` 验证；`flash-boot.sh` 默认比对当前 `initramfs/init`，旧 init 镜像直接被拒绝。旧的未登记 r220/r221 等归档已从 `output/` 移入仓库外 `../归档/隔离-危险旧init镜像-20261216/`（含 r222/r223、r253 及配套 DTB/test 件，清单条目已移除），仍需轮换曾用设备凭据。 |
| RC-02 | **已修并复验（2026-12-16）** | 新增 `scripts/install-rootfs.sh`（临时 staging 显式 `chown 0:0`/0755/0644/符号链接、`tar --no-overwrite-dir` 写入、离线 `systemctl --root enable`、`--fresh` 解官方底包、`--modules` 解包并 `depmod`）与 `scripts/check-rootfs-perms.py`（属主、组/其他写位、overlay 缺件/类型/符号链接、unit `Exec*` 可执行、`/etc/pam.d` 与共享目录检查）；`rootfs/README.md`、`docs/install.md`、`docs/wifi-calibration-cache.md` 改用它，不再推荐 `rsync`。已在平板全新 rootfs 实装：底包 49,306 文件，enable 23 个 unit 共 42 个符号链接，`check-rootfs-perms: OK (118 dirs, 741 files)`；升级重跑幂等，篡改属主/组写位（含 0775）/缺 overlay 文件/符号链接被替换成普通文件/共享目录组写均被检查器或安装门禁拒绝（rc=1、无部分写入），重跑安装修复后恢复通过；`--modules` 实装 r254 模块包 1701 条 `modules.dep`，经 `/lib -> usr/lib` 正确落到 `/usr/lib/modules/7.3.4-r254-audit-fixes`。全新 rootfs 的桌面包安装与首次启动仍未验。 |
| RC-03 | **新门禁已上机验证默认降级；矩阵未跑** | `opd-sc8547a.conf` 默认 `opd_vooc_svooc_authorized=0` 与 `opd_vooc_auto_chg_en=0`；驱动把安全许可门放在线上授权前，停泵失败/错误路径不再盲目交接主充，增加 `.shutdown`，补互斥与错误处理。r254 新模块实机参数两值均为 0，普通 5 V 充电工作（USB 约 5.16 V/1.40 A，电池 Charging），适配器 VOOC 握手仍周期性报 stall/重启但泵未被授权。**2026-12-16 修复：**新增 `vooc_denied` 终止态：识别为 SVOOC 且未授权时在首个 ASK_FASTCHG 后停止本次 attach 的握手并交回 DPDM，不再每 5 s `protocol stalled` 重启（`restart_session`、mid-session `0xa8` re-probe、自动开泵门均加守卫；`ONLINE` 由自身 DPDM 切换引起的短暂 blink 2 s 内不清拒绝，真实拔出或开启授权才重新试探；debugfs `start` 可显式清除）。回放：parked 用例改为静默 poll + 新帧解除停放；新增默认拒绝回归用例，全部 PASS。严格编译（`W=1 -Werror`）零警告，新模块 sha256 `c6ac066ecc76cd64d805209845482a08a1ee59a0769daebcfe4143c965d7c940` 已装入平板，`modprobe` 后一次握手即打印 `SuperVOOC refused by policy, stopping handshake for this attach`，随后观察 38 s 无 `protocol stalled`、无重启，电池 5 V 主充 1.99 A / Charging，参数仍为 0/0。**2026-12-16 电池温度修复：**`opd-mt6375.c` 无电芯 NTC 时 `POWER_SUPPLY_PROP_TEMP` 改用 TEMPJC（夹 -20..100 °C，无采样前回退 `batt_temp_c`）作保守电池温度估值；`mt6375-charger` 热区改为 `thermal_zone_device_register_with_trips` 并启用（之前是 disabled 的 tripless zone）：80 °C passive（hyst 5 °C）+ 110 °C critical，passive 绑定新增 `mt6375-charger` cooling device（max_state=1，第三路 suspend 投票，超温挂起主充）。严格编译零警告，新模块 sha256 `c6343e25a3efd386374cf1d2a679316f770ca1a5f73f61b6bdaafb15aaa2d1b0` 已装入平板重启验证：zone1 `mode=enabled`、trip 齐全、battery TEMP 250→350 随 TEMPJC 变化；`emul_temp=85000` 时 cooling cur=1、`charger: CHG_EN=0 (thermal=1)`，Charging→Not charging、USB 输入 1.398→0.923 A；清除后 cur=0、CHG_EN=1 恢复 Charging。critical trip 未在真机注入（避免临界关机测试）；真电芯温度仍需硬件 NTC。多适配器、热态、温升和故障注入矩阵未跑。 |
| RC-04 | **已修并实机验收** | `opd-slot-successful.timer` + service 后置健康确认，不再让 oneshot 等待 `graphical.target` 自阻塞。新 UEFI 在 a/b 槽分别传递 `opd.boot_slot=a/b`；b 槽启动后由 timer 自动健康检查并标记成功，回滚到 a 后正常 running。 |
| RC-05 | **A→B 写入/切换/自动成功与 B→A 回滚已实机验证；掉电/坏槽自动回退未测** | `opd-ota` 增加运行槽 token 校验、锁与事务状态，写前撤销目标成功标记、保留已知好槽，拒绝用不明槽位作当前槽；实机暴露并修复分区大小校验对块设备返回 0 的 RC-16。真机验证 `opd-ota write` 从 a 写 b 并切 b，b 启动后自动标记 `successful=1`；`opd-ota rollback` 从 b 切回 a 并正常启动。两槽均已刷入含新 UEFI/Image/DTB 的干净镜像；未验证故意写坏目标、掉电或 tries 耗尽后的自动回退。 |
| RC-06 | **已修：发布门、冻结候选包与公开预发布（2026-12-16）** | `scripts/check-sums.sh --release` 要求所有清单项存在并匹配；新增 `release/r254-audit-fixes.json`（必需件、大小/SHA256、source_commit、固件/工具链、build_inputs 哈希）与 `scripts/check-release.py`/`scripts/freeze-release.py`；`make freeze-release STAGING=...` 在空目录重建 staging，`make check-release STAGING=...` 校验 staging 无多余/缺件/哈希不符、内嵌 kernel/DTB/init/FD 与模块包；r254 在空 staging 通过，缺件/多件/同尺寸篡改均按预期失败；补登 r254 FD 后本地 143 项校验全部通过。候选包已作为 GitHub 预发布 `r254-audit-fixes` 匿名公开，公开安装仍因桌面首次启动与故障矩阵保持 NO-GO。 |
| RC-07 | **已修门禁与命名；r253 实验件已隔离** | `scripts/release.txt` 改用新标签 `r254-audit-fixes`；`build-kernel.sh` 禁止覆盖已有同名但内容不同的 DTB；`mk-boot.py` 与 `flash-boot.sh` 改用实测 65,376 B 安全门。未重建发布包，r253 实验件已于 2026-12-16 移入仓库外隔离区（RC-01 同批）。 |
| RC-08 | **唯一 release 构建、干净模块包与全新 rootfs 模块实装已验；首次启动未验** | `build-modules.sh` 显式打包树外模块并生成/校验随包 `modules.dep`、`modules.alias`，不再依赖主机搜索顺序；`build-kernel.sh` 设置 `CONFIG_LOCALVERSION=-r254-audit-fixes`、关闭 `LOCALVERSION_AUTO`。模块包 1701 个模块、11 个 extra，含旧副本注入自检会失败；`check-modules-package.py` 放行最终包。实机 `/lib/modules/7.3.4-r254-audit-fixes` 中 GPU、相机、充电、Wi-Fi 均解析到包内规范路径。全新 rootfs（公开底包）上经 `scripts/install-rootfs.sh --root /mnt/freshroot --modules ...` 实装并 `depmod` 通过（1701 条 `modules.dep`，含 `lvts_thermal.ko`、`extra/core/opd-sc8547a.ko`、`extra/gpu/opd_gpu_pwr.ko`）；完整首次启动未验。 |
| RC-09 | **已修并改默认；实机桥验证通过** | `opdface.service`/`opdface-fprint.service` 默认不 enable；CLI/PAM 去除 `.secret` 口令存取并在启动时清理旧文件；D-Bus 桥的 Claim/验证/登记/删除绑定原连接，断线撤销并冻结异步请求。`pam_face selftest` 11/11、Python 编译检查通过；实机部署后确认旧 `.secret` 被清理、独占 Claim 被拒、其他连接 Release 被拒、原连接断开后可重新 Claim/Release。当前实机旧 enable 符号仍保留，公测安装包默认停用需另行确认。 |
| RC-10 | **已修；实机钩子验证通过，完整睡醒待测** | 新增 `systemd-sleep` pre/post 钩子；旧 `opd-usb-sleep.service` 变兼容 no-op，文档改为钩子方案。实机部署钩子后执行 pre/post，UDC 按预期解绑并恢复；待连续两次完整睡醒及 ACM/UMS/Wi-Fi/图形恢复复测。 |
| RC-11 | **发布边界已写清** | `docs/install.md` 明示解锁、关闭 AVB、无 Secure Boot/lockdown，救援 shell 不属于安全模型；未新增签名链，发行镜像仍必须区分开发救援模式。 |
| RC-12 | **已编译；待独立实机验证与故障注入** | CAMSV 加入 kref 延续设备对象至 V4L2 最后释放，并在停流/启动错误路径以 `hw_stop` + 两次 reset 成功作为 DMA 隔离硬门槛；GPU GPUEB 注册失败补 PM domain 回滚；MT6375 温度区注册后改为 devm 注销。r254 模块编译通过；未验收相关回收路径或真机故障注入。 |
| RC-13 | **依赖环已修并上机；矩阵未跑** | `opd-journal-persist.service` 删除与 `systemd-tmpfiles-setup.service` 的冲突排序，避免与 journald 成环；实机已启用，`/var/log/journal` 存在且 `system.journal`/`user-1001.journal` 已生成。硬复位/pstore/睡醒/充电/相机矩阵尚未完成。 |
| RC-14 | **已修（2026-12-16 工作树）；待部署与冷启复验** | 平板 UX 已入覆盖层：Noctalia `opd-tablet` 插件与 `config.toml` 收录到 `rootfs/overlay/etc/opd/user-config/noctalia/`，由新脚本 `usr/local/bin/opd-seed-user-config` 在 `niri-session-delayed.sh` 中按当前登录用户 `$HOME` 补齐缺失配置/插件（不硬编码用户名，已存在则不覆盖，`--force` 才覆盖；原 `etc/tmpfiles.d/opd-user-config.conf` 已删除）。`opd-rootfix.sh` 每次启动把桌面账号加入专用 `uinput` 组（组不存在则创建），干净系统不装手写笔 OSK 也能写 `/dev/uinput`，规则仍只给 `root:uinput 0660` 并清 ACL。桌面用户名可由 `/etc/opd/desktop-user` 或 `OPD_DESKTOP_USER` 指定（默认 `mytianyi`），`opd-rootfix.sh`、`opd-firstboot-passwd`、`userspace/stylus/install.sh`（service/desktop 模板按真实 `$HOME` 重写）、`userspace/powerkey/install.sh` 均按此解析。wvkbd 3 个补丁与 `wvkbd-mobintl` 二进制已在 HEAD。待上机部署后冷启验证插件/OSK。 |
| RC-15 | **已修并实机验收通过** | 唯一 release 干净模块包，显式树外列表，删除 `build/source` 链接，门禁检查按 ELF 名去重和随包索引。r254 在设备 a/b 两槽干净启动：`spmi_mtk_pmif`、PMIC/regulator、CONNSYS、`mt7921soc`、蓝牙、GPU/相机/充电/热区全部绑定规范路径，Wi-Fi 关联、DHCP `10.0.0.202`、SSH 正常。包 SHA256 `d1f08cc2904d06bb16c534cc20dc7982b4acbbdb11aac97531a536687d005c18`，干净 boot 镜像 SHA256 `4663ee06c7ff222d531cde973017529368beea28db2194dc30cf48757ed290b2`。 |
| RC-16 | **已修并实机验收** | `opd-ota write` 用 `os.path.getsize()` 检查 `/dev/disk/by-partlabel/boot_b`；块设备 `stat.st_size` 为 0，导致真实设备上 OTA 直接拒绝写入。新增 `storage_size()`：普通文件读 `st_size`，块设备用 `blockdev --getsize64`（`rootfs/overlay/usr/local/sbin/opd-ota:83-98,542-544`）。离线测试覆盖该分支；实机 `opd-ota write` 写入并激活 b 成功。 |
| RC-17 | **已修并实机验收** | `opd-gpu.service` 原先直接 `insmod` 固定路径；干净模块索引使 udev 自动加载 `opd_gpu_pwr` 后，服务再次 `insmod` 报 `File exists` 失败，阻塞槽位成功标记。改为先 `modprobe -q opd_gpu_pwr`，失败再回退旧路径 `insmod`（`rootfs/overlay/etc/systemd/system/opd-gpu.service:13`）。实机 a/b 冷启 GPU 服务均为 active，panthor 正常。 |
| RC-18 | **已修并实机验收** | `wifi-boot-diag.service` 和 `bt-boot-check.service` 原为 oneshot 且固定休眠 40+110 s / 45 s，阻塞 `multi-user.target`/`graphical.target` 2.5 分钟和 45–60 秒，间接拖住槽位健康检查。改为 `Type=simple` 异步诊断（`rootfs/overlay/etc/systemd/system/wifi-boot-diag.service:7-8`、`bt-boot-check.service:10`）；另修复 `wifi-boot-diag` 依赖设备未安装的 `iw` 导致误判未连接并每 boot 写日志：`connected()` 优先用 `nmcli` 并保留 `iw` 回退（`rootfs/overlay/usr/local/sbin/wifi-boot-diag:21-28,50-68`）。重启实测系统快速达到 `running`，b 槽自动成功标记在约 20 s 内完成。 |
| RC-19 | **已修并实机验收** | `opd-camera.service` 的 ExecStartPre 中 `stat -c %s` 被 systemd 当作 `%s` 说明符展开成 `/bin/bash`，且日志不存在时条件落空返回 1；改为转义 `%%s` 并用 `if` 显式收尾（`rootfs/overlay/etc/systemd/system/opd-camera.service:15`）。实机重启服务确认 ExecStartPre 与主脚本均 `status=0/SUCCESS`，相机链路 ready。 |

**本轮离线验证：** `bash -n`（修改的 shell）、`python3 -m py_compile`（修改的 Python）、`scripts/check-units.py -q`、`rootfs/src/pam_face make selftest`（11 cases）、`scripts/test-opd-ota.py`（含新增块设备 `storage_size()` 分支）、`scripts/check-patches.sh`、`scripts/check-modules-package.py`（最终包及旧副本注入自检）、`git diff --check` 均通过；`make check-release` 按预期因本地清单缺件/不一致失败。§6 与 §8 所列部署文件已逐一核对设备与仓库 SHA256 一致。未提交。

## 1. 实机与产物不是同一版本

| 检查项 | 2026-12-15 SSH / 本地证据 |
|---|---|
| OS、启动槽和固件 | Arch Linux ARM `aarch64`、`7.3.4 #1 SMP PREEMPT`（构建 `2026-12-11 07:49:16`，clang/LLD 23.1.5）。两块 boot 分区的整块 SHA256 **均为** `2d0c5fb3d4f56d87de1b66b8d79c9cfe6e40963fb92678c97ac13ec5b21570dd`（r252）。BCB CRC 正常，suffix `_b`、a/b 均 `tries=7, successful=1`；本次启动日志和 `OpdVcpImage` 也报告 b。BCB 本身不是不可变的本次运行槽证明。UEFI DMI 版本 `2026-12-08T20:21:38`，与 r249 基线一致。 |
| 用户空间与媒体 | Btrfs `/cleanroot` 可写；取证时 `systemctl --failed` 为 0，但日志中曾有 OTA 成功标记失败。默认图形目标，实际 greeter 为 `greetd`；`/dev/video0`–`/dev/video3` 存在，三只 VCP 模块已加载，对应磁盘文件与清单哈希相符。未重新验收摄像或编解码。现场 `opd-ota` 是尚未提交的单调时钟版本；另存在若干未入库的平板 UX 文件。 |
| 快充身份与现场上限 | 设备 `opd-sc8547a.ko` SHA256 `15f4aee01801bbe6a9540574a5edfd98dcc635ef97f31a7313d182bec25984b0`，与 12-14 记录的修复构建相符；现场 `opd_vooc_move_mode=1`、`opd_vooc_auto_chg_en=1`、`opd_vooc_exit_soc=93`。与本地 `output/` 和清单中的 SC8547A 均不同。现场 SOC 100%、`Full`，主充 USB 约 5.22 V/0.51 A，只能确认满电现场，不能证明本轮高功率或退场稳定。 |
| 取证链 | 本 boot dmesg：`pstore: Registered ramoops as persistent store backend`，随后 **`pstore: backend 'ramoops' already in use: ignoring 'efi_pstore'`**；`/sys/fs/pstore/console-ramoops-0` 为 95,673 B，启动时已复制进 `/var/log/opd-crash/…/pstore/`，expdb 摘要 0 行。结论是 **ramoops 导出有实证、EFI 后端本次未启用**；不能由此声称 EFI 持久化、硬复位/断电取证或双后端已验收。`/sys/power/mem_sleep` 只提供 `[s2idle]`；未主动睡眠测试。 |

## 2. P0：在继续分发前处理

### RC-01 · 停止推荐旧回滚镜像：历史 initramfs 恢复了未认证的正常启动 USB root shell

- **证据：实际镜像静态解包。** `docs/install.md:148-155` 仍推荐 r220；本地 r220、两种 r221 boot 整镜像均与 `output/SHA256SUMS:37-39` 对应，OPDL 内核里的 cpio `init` SHA256 均为 `da276432d3cf36e733ddd86a55646f4f18e9254a63f6c3ed29bf1f3b1a28bc0a`。这个归档也对应 `output/arch-initramfs.cpio`（归档内 `init:366-375,465-483`）：会覆盖串口脚本，正常启动仍有未认证 root 交互；新增账户路径还携带固定初始口令。未启动这些历史镜像，不声称它们目前托管在公开站点。
- **不适用于初审时 r252 的正常启动。** 本地 r251/r252 boot 实际内嵌 init 与 `initramfs/init` 字节相同（`6f642714…`），正常启动不开放交互 root；救援分支见 RC-11。初审时设备两个分区都是 r252；2026-12-16 已更新到 r254，见 §8。对本地 47 个镜像的静态扩查另发现 4 个 r222 实验镜像和 1 个 r223 共用危险旧 init；其余 39 个与当前 init 一致。
- **关门条件：** 撤掉 r220/r221 等未审计旧件的公开回滚推荐并隔离开发归档；回滚白名单按**镜像解包后的 init**核查，不只按文件名或整镜像哈希。曾用危险旧件的设备需恢复正式脚本并检查、按需轮换遗留凭据。退回 Android 也另验 AVB：`docs/install.md:184-192` 仍对备份 vbmeta 使用禁校验选项，系统能开机不等于恢复了原厂校验；清除用户数据须独立确认。

### RC-02 · 覆盖层安装没有规范化 root 所有权

- **证据：源码与文件属主实测。** `rootfs/README.md:39-43` 推荐从普通用户 checkout 用 `rsync -aHAX` 向远端根目录同步；归档模式会保留属主/组与目录属性。源 `rootfs/overlay/`、`etc/`、`usr/` 及 `opd-rootfix.sh` 在常规检出均由普通账户所有。远端存在可映射的普通账户时，照此部署可能让关键目录、unit/PAM 或 root 开机脚本变为普通用户可写；`initramfs/init:358-376` 以 root 执行该脚本。
- **现场未发现该状态。** 本机 SSH 抽查 `/`、`/etc`、`/usr`、`/usr/local/sbin`、systemd unit 目录、rootfix、sudo PAM 文件均为 `root:root`；没有运行有风险的同步方式。
- **关门条件：** 使用带明确 owner/group/mode 的安装包或受控 staging；不从 Git 工作树覆盖共享顶层目录属性。全新与升级安装都校验 root 执行链及 PAM/unit 不可由普通账户写入。
- **2026-12-16 处理与复验：** 新增受控安装入口 `scripts/install-rootfs.sh` 与门禁 `scripts/check-rootfs-perms.py`：overlay 先在临时目录 staging（显式 `chown 0:0`、目录 0755、文件 0644、脚本保留执行位、符号链接原样），`tar --no-overwrite-dir` 写入目标根；`--fresh` 只在空目录解官方底包；`--modules` 同批解包并 `depmod`；离线启用 unit 后跑完整检查，任何失败非零退出。在平板全新 rootfs 与升级路径实装通过，篡改属主/组写/缺件/符号链接被替换/共享目录组写均被正确拒绝；仓库中两个缺执行位脚本（`rootfs/overlay/usr/local/bin/opd-wvkbd.sh`、`rootfs/overlay/usr/local/lib/opd/niri-session-delayed.sh`）已补。另记：检查器对现场 `/` 报 `opdface.py`、`opdface-fprint.py`、`cam-libcamera.sh` 缺执行位（设备上为 0644、脚本由 `python3`/`/bin/sh` 调用，实际可运行，但说明现场 overlay 有漂移、下次用安装脚本重部署即可归位）。

### RC-03 · SuperVOOC 默认授权缺失安全门，停泵失败路径未闭合

- **证据：源码确认，现场自动泵已启用。** `rootfs/overlay/etc/modprobe.d/opd-sc8547a.conf:13` 默认开启自动泵。`kernel/drivers/charger/opd-sc8547a.c:1403-1406,2454-2456,2479-2480,2756-2771` 的线上 allow 未受完整电源许可控制，授权帧先发，再在 `kernel/drivers/charger/opd-sc8547a.c:2290-2323` 申请主充票和配置电荷泵；仅改 `auto_chg_en=0` 不能作为「不会发升压许可」的证明。低电流 park 分支忽略停泵/释放主充返回值便将软件视作已停（`kernel/drivers/charger/opd-sc8547a.c:3614-3619`），没有闭合正常停泵路径里的互斥条件（`kernel/drivers/charger/opd-sc8547a.c:1955-1971`）。卸载的双重 quiesce 失败支路也会强行释放主充，关机路径没有独立 `.shutdown`（`kernel/drivers/charger/opd-sc8547a.c:4195-4200,4255-4264`）。故障可留下未确认的电源交接；未向真机注入故障或观测到危险事件。
- **电池温度缺口。** `kernel/drivers/charger/opd-mt6375.c:1342-1349,3039-3040,3449-3462,3718-3724` 区分 TEMPJC 结温监测与电池温度：后者是 25 °C 的估值，不是电芯传感器；TEMPJC 热区无 trip。实机读数与此一致，不能当作电池过温保护已验收。
  - **2026-12-16 处理与复验：** 电池 NTC 开路硬件限制不变；`opd-mt6375.c` 把 `POWER_SUPPLY_PROP_TEMP` 从静态 25 °C 改为 TEMPJC 估值（`mt6375_batt_temp_est_c()`，夹 -20..100 °C，无 TEMPJC 采样前回退 `batt_temp_c` 参数并继续用于 OCV 表）。`mt6375-charger` 热区改用 `thermal_zone_device_register_with_trips` 并 `thermal_zone_device_enable()`（旧 tripless 注册后实机 `mode=disabled`，`thermal_zone_device_update()` 实际被 core 早退）：passive 80 °C/hyst 5 °C + critical 110 °C，passive 经 `should_bind` 绑定 `mt6375-charger` cooling device（state 1 通过新增 thermal suspend 投票挂起主充，与 manual/fastchg 投票并列）。实机重启后 `thermal_zone1 mode=enabled`、trip 文件齐全、cooling cur=0/1/0 随 `emul_temp=85000`→0 变化，battery status Charging→Not charging→Charging、USB 输入 1.398→0.923→1.398 A、battery TEMP 250→350 随 TEMPJC 变化；驱动日志 `charger: CHG_EN=0 (manual=0 fastchg=0 thermal=1)` → 恢复 `CHG_EN=1 ... thermal=0`。`opd-mt6375.ko` sha256 `c6343e25…`，严格编译（`W=1 -Werror`）零警告。critical trip 未注入真机（避免临界关机）；真电芯温度保护仍受硬件无 NTC 限制，但 PMU 结温代理过温挂起已实机验证。
- **关门条件：** 公测先以已验证的保守充电路径发布，明确禁止未经许可的 SVOOC 授权，而非只关自动泵。若默认开放，安全许可必须先于线上授权、测量失效默认拒绝（或有独立硬件保护的可审计证据）；停泵失败不能盲目把主充/泵状态当作已交接。先用离线协议数据和电源控制替身验证拒绝、掉线、失败和关机，最后由有监护条件的真机跑多适配器、热态与 SOC 区间。12-14 的 `90ef037` 确实解决过指定适配器的高功率周期性断流，不等于这条安全验收已通过。

## 3. P1：安装、回滚与正常运行阻断

| ID | 证据与影响 | 验收条件 |
|---|---|---|
| **RC-04 · 开机成功标记与目标互等** | `rootfs/overlay/etc/systemd/system/opd-slot-successful.service:8-18` 是 `graphical.target` 拉入的 oneshot；实机 target 的 `Wants`、`After` 都含该 unit，而脚本等待 target active（工作树 `rootfs/overlay/usr/local/sbin/opd-ota:230-241,283-299`，HEAD 对应 `:228-239,281-297`）。journal 单调时间：`+9.288 s` 开始、`+48.813 s` 报 `graphical.target did not reach active in 180 s`、`+160.700 s` 图形目标到达、`+9521.713 s` 再次启动服务后标记 b 成功；不据 `180 s` 文案反推实际等待时长。现场脚本已是 `time.monotonic()` 的工作树版本，不证明该文件在首次失败时也已安装；单调时钟并未移除依赖。健康的新槽可能持续 pending、耗尽 tries 被误回滚。 | 用不阻塞目标的后置健康确认，区分目标 active 与显示管理器实际就绪；健康冷启自动成功，失败启动只能保持 pending；先在隔离系统验证。 |
| **RC-05 · OTA 把下次启动槽当成当前运行槽；回滚不是完整事务** | `rootfs/overlay/usr/local/sbin/opd-ota:125-150,195-201,292-299,340-374` 读写可变 BCB suffix，把它同时当作当前运行槽和下次启动槽；跨未重启的连续更新可选错目标，成功标记也可能写到未运行槽。普通写入前不撤销目标既有成功标记，且流程可能把未验证对端置成功，掉电/写失败时不能保证 fallback 可信。`docs/install.md:109-113` 及实机基线还限定实际 FD 来自 a，写 a 的整槽会触及共享第一阶段；两个槽也共用模块/rootfs。固件的尝试计数不能保证恢复共享 FD、模块和数据。自算 SHA 后读回只验证写入一致（`rootfs/overlay/usr/local/sbin/opd-ota:170-179,351-367`），不证明来源或可启动。 | 固件/启动链传递不可变的本次运行槽；不明时拒绝写入，串行化事务，写前撤销目标可回退资格并保留真实已知好槽；普通 OTA 保留 a 的共享 FD，FD 更新单列带外恢复；为 Image/DTB/内外模块配套回退。沙箱事务测试后，备用机验证 A→B、B→A、写/校验失败及受控回滚。 |
| **RC-06 · 没有可获取的冻结发布包，现用检查可空过** | `docs/install.md:53-68` 只列 `output/`，而 `.gitignore:2-5` 仅例外纳入 README + 两份清单；复核时[公开 Releases](https://github.com/mytianyi0712/ArchLinux-ARM-On-Oneplus-Pad/releases) 显示无 releases。源码替代流程 `docs/build.md:275-295` 还依赖静态 ARM64 BusyBox 和预先可得的 boot 底包。干净 HEAD 的 `make check` **0 verified / 155 missing，退出 0**（`.github/workflows/ci.yml:56-63`、`Makefile:56-60`、`scripts/check-sums.sh:45-57,69-94`）。本地目录反过来 **144 匹配，11 个模块哈希不符，3 个镜像/DTB 未登记，退出 1**；这不是 r252 整镜像损坏，也不是可接受的发包库存。 | 保留轻量源码 CI，另设从空 staging 校验的发布门：版本清单固定必需件、来源 SHA、构建输入/工具链与校验值；缺件、混装、文件不符都失败。公开安装须能匿名下载对应包，或从明确固定的独立底包路线生成，不循环依赖待发布文件。 |
| **RC-07 · 老版本名被新源码复用；主清单混入不能当回滚件的 r253** | `scripts/release.txt:1` 仍是 `r252-vcp-deps`；`scripts/build-kernel.sh:139-170` 会用该名字写 DTB 并重记哈希。隔离重建 HEAD 的 DTB 是 **65,358 B / `bd1b63f7bbb3f43c82753aca27078b4fa37fafc47dda60d7d349af5b4621d11e`**，而 r252 内嵌 **65,374 B / `6f587a21…`**。`output/SHA256SUMS:77` 的 r253 boot 哈希匹配，但实际嵌入 DTB **65,410 B**，正是 `scripts/check-dts.py:36-43,238-245` 记载未能启动的尺寸，超过 **65,376 B** 的实测安全门；`kernel/dts/mk-boot.py:19-21,33-38` 仍按 64 KiB 打包。未刷 r253。 | 每版绑定不可变 tag 与独立目录；实验件从公开白名单移开；打包与验收都检查**实际嵌入的** DTB 使用同一安全门槛，给固件 fixup 留出余量。HEAD 距实测安全门只有 **18 B**，不是默认 64 KiB 算出的 178 B。 |
| **RC-08 · 干净模块构建与全新安装不能闭环** | `kernel/config/opd2407-7.3.4.config:6264` 启用 `CONFIG_DRM_MEDIATEK=m`，`scripts/build-modules.sh:313-321` 将其复制到没有创建的 `output/modules/display/`；旧本地目录会掩盖。`output/modules/install/modules-7.3.4.tar` 哈希匹配且正确包含三只内树 VCP 模块，仍携带绝对构建链接 `lib/modules/7.3.4/build -> /tmp/k7f`，不是跨构建路径可复现的干净包；也不是树外驱动安装包（`scripts/build-modules.sh:403-424`）。例如 `rootfs/overlay/etc/systemd/system/opd-gpu.service:5,10-13` 需要特定树外 GPU 模块路径，`docs/install.md:167-178` 没给出完整配套安装和首次凭据准备。 | 空目录跑全链路，关键工具缺失即失败；内外模块、rootfs、FD 和 boot 各有明确配对关系。构建链接剥离或声明单独 headers 包；全新 rootfs 解析关键模块，确认 render node、VCP、桌面首次登录及所有者；另验升级与回退。 |
| **RC-09 · 人脸桥授权缺失；CLI 默认把登录密码另存为明文** | 实机 `opdface-fprint.service` 和引擎都 active/enabled，三份桥/引擎/总线规则与源码哈希匹配。`rootfs/overlay/etc/dbus-1/system.d/net.reactivated.Fprint.conf:12-14` 允许本地调用；`rootfs/overlay/usr/lib/opdface/opdface-fprint.py:125-132,183-188,237-321` 只在 Claim 核 UID，后续操作没有绑定原调用方，异步任务又使用共享用户状态；认证模板/登记操作缺少跨本地客户端隔离。CLI 把密码原文写入 root `0600` 文件（`rootfs/overlay/usr/lib/opdface/opdface.py:481-486,665-683`）；图形登记本身不要求输入密码。实机只数文件，发现 1 个 `.secret`，未读取内容。启动后首次用密码、72 h 和 `sudo` 不挂人脸均保留；这些不修总线授权，也不等同正在发生 sudo 绕过。 | 公测先用纯密码默认并停用桥；若保留人脸，对每个方法绑定并校验 D-Bus 唯一连接、冻结异步对象、断线撤销；登记不要求或落盘系统密码，升级处理老 `.secret`，不要在日志/包中包含秘密。 |
| **RC-10 · USB 睡眠 unit 的启动/结束不是一对** | `rootfs/README.md:43-51` 建议 `enable --now`，可立刻执行解绑；`rootfs/overlay/etc/systemd/system/opd-usb-sleep.service:6-16` 启用 `RemainAfterExit`，却无随 sleep 结束停止的关系，恢复动作只在 `ExecStop`（`rootfs/overlay/usr/local/sbin/opd-usb-sleep.sh:21-34`）。实机 unit 哈希匹配、已启用、无 drop-in，`PartOf` 空、`StopWhenUnneeded=no`；本 boot 无相关日志，未声称已实机复现恢复失败。 | 安装只 enable 不 start；完整睡眠事务收尾，即使失败/取消也恢复，连续两次睡醒验证 ACM/UMS 的解绑/重绑、Wi-Fi 及图形恢复。 |

**RC-05 补充：早期失败不一定会推进重试。** r252 镜像实查未启用 `CONFIG_CMDLINE_FORCE`；内嵌 DTB 和实机 `/proc/cmdline` 均含 `panic=0`（`kernel/dts/opd2407-frontrear.dts:2240-2242`），而实机读到 `kernel.panic=10` 是系统进入用户空间后的值（`rootfs/overlay/etc/sysctl.d/91-opd-debug.conf:9-11`）。早期 panic 不能靠该 sysctl 保证自动复位；initramfs 的循环超时也不能中断卡住的同步挂载（`initramfs/init:216-245,252-274`）。硬件 watchdog 是否能覆盖未测。若声称全自动回滚，须对最终镜像验证早期失败能在有限时间内重新到达 UEFI；否则注明需要人工重启的边界。

## 4. 驱动生命周期与发布边界

- **RC-11 · P1/P2，开发救援与公测安全承诺须分离。** `initramfs/init:290-310,327-347,467-501` 的当前正常开机已收口，但根分区不能挂载/只能只读等救援路径仍可提供未认证 shell；串口正常路径仍可输出诊断日志。实机存在 `iomem=relaxed`、`ignore_loglevel`、`efi=debug`，`kernel/config/opd2407-7.3.4.config:975,3895,11394,11947-11949,12113` 没有模块签名/lockdown、允许 debugfs、未限制 `/dev/mem` 访问范围；实机 `/dev/mem` 为 `0640 root:kmem`、debugfs 为 `0700 root:root`，**不是**任意用户可直接读写。安装仍要求解锁与放宽 AVB（`docs/install.md:7-14,96-105`），固件构建明确 `ENABLE_SECUREBOOT=0`（`firmware/tools/build_opd.sh:56-57`），不能把本移植宣称为 Secure Boot/原厂安全等价。发行镜像区分默认日志与显式、物理授权的开发救援；如声明验证启动，另证明完整签名链。
- **RC-12 · P1，驱动 teardown 和错误回收。** 源码审计，未运行触发路径：CAMSV 的设备对象嵌在 devm 私有体内，V4L2 release 为空（`kernel/drivers/camera/mtk-camsv.c:372,2165-2172,2320-2346,2368-2376,2998,3171-3198`），解绑时可能早于最后一个 V4L2 句柄释放；启动失败/停流路径也没有确认 DMA 已停止才交还缓冲的硬门槛（`kernel/drivers/camera/mtk-camsv.c:944-957,1815-1843,1926-1963`）。GPU 正常退出的 PM domain 恢复已补，但 GPUEB driver 注册失败支路仍遗漏（`kernel/drivers/gpu/opd_gpu_pwr.c:854-897`）；MT6375 probe 在非 devm 温度 zone 注册后可能直接报错返回，只有正常 remove 才注销（`kernel/drivers/charger/opd-mt6375.c:3454-3460,3718-3748,3801-3814`）。验收：从注册起统一回滚、对象至少活至最后句柄、确认 DMA 隔离后再回收；先审查修复与模块测试替身，不在日用平板注入故障。
- **RC-13 · 待验，取证与日用矩阵。** `rootfs/overlay/usr/local/sbin/opd-crash-report:31-65` 能复制现有 ramoops；需要明确暖重启可达、硬挂/断电何种情形可取证，以及是否由发行系统的 `systemd-pstore` 先归档（本机该服务禁用）。现场确认 `opd-journal-persist` 启用且 `After=systemd-tmpfiles-setup.service`、`Before=systemd-journald.service`，而 tmpfiles 又在 journald 之后；依赖构成环（`rootfs/overlay/etc/systemd/system/opd-journal-persist.service:7-9`），本次没有观察到实际丢日志。发行版应只保留一条持久化/归档路径。EFI pstore 要作为独立候选后端验证，不能仅看配置项。再在同一候选包上覆盖多次冷启/挂起及唤醒、带坞开机与插拔/PD 角色、不同电量及温度下充电、相机/VCP/GPU/手写笔和输入回归；没有矩阵证据的能力不要标成发行承诺。
- **RC-14 · 仅工作树：平板 UX 尚未纳入发布。** 现场有 `opd-tabletctl`、`opd-wvkbd.sh` 和新增背光规则，不代表 HEAD 可安装。`rootfs/overlay/etc/tmpfiles.d/opd-user-config.conf:3-12` 是固定用户/home 的配置种子；`userspace/wvkbd/README.md:15-17` 声称 active seat 可用，但 OSK 需写 `/dev/uinput`（`userspace/wvkbd/0001-opd-uinput-virtual-keyboard.patch:21-27,51-62`），既有 `rootfs/overlay/etc/udev/rules.d/99-uinput-perms.rules:4` 清 ACL，仅 `root:uinput 0660`，授权又依赖单独的 stylus 安装路径（`userspace/stylus/install.sh:34-41`）。若列入发行目标，打包会话、固定补丁/依赖、去掉固定用户假设；干净系统不装笔也要能用 OSK 提交英文和拼音，不用放宽为全局可写。否则本轮发行不承诺该工作树功能。

  > **2026-12-16 进展**：文档层面已将当前桌面栈统一为 niri-tablet + Noctalia（新增 `docs/desktop.md`，同步 `README.md`、`docs/status.md`、`docs/install.md`、`rootfs/README.md` 与 `docs/sensors.md`）；RC-14 的剩余功能项（纳入发布打包、wvkbd 补丁与二进制提交、去固定用户、干净系统 uinput 授权）仍开放，归入第二阶段。
  > **2026-12-16 第二阶段修复**：配置种子改为按登录用户 `$HOME` 布置的 `opd-seed-user-config`（`niri-session-delayed.sh` 在 niri 启动前调用），删除硬编码 `mytianyi` 的 `tmpfiles.d/opd-user-config.conf`；Noctalia `opd-tablet` 插件及 `config.toml` 收入 `etc/opd/user-config/noctalia/`；`opd-rootfix.sh` 自动把桌面账号加入专用 `uinput` 组，OSK 不再依赖手写笔安装路径；`userspace/stylus/install.sh` 与 `powerkey/install.sh` 解析 `OPD_DESKTOP_USER` → `/etc/opd/desktop-user` → `mytianyi`，模板路径按真实 `$HOME` 重写。仍待在设备上部署并复验冷启后插件与 OSK。

## 5. 已通过、未复测、以及收敛顺序

- **本轮通过：** 干净 `git archive HEAD` 静态 `make check`（仅源码/有文件才校验语义）、75 个 shell / 222 个 Python 语法检查（本次筛选规则）、31 个 unit 静态检查、scheduler 69 项（1 跳过）、PAM parser 11 项零失败且本机 `.so` 编译通过。用本机只读的干净 Linux 7.3.4 源码作为输入，隔离 `git am` 重放 **HEAD 与既有工作树均 25/25**；独立重建 HEAD DTB 通过，576 节点、186 phandle、0 悬空引用、392 条 dtc warning。结构检查通过不等于可刷机。
- **旧审计不重复记账：** 25 个补丁的 format-patch 与重放已修；CI 已存在；Git 跟踪的 OTA/USB 睡眠脚本已有执行位；旧 sudo 人脸和旧正常启动的默认 root shell 已在当前源码/r252 收口；`4d46ef0` 已给相机寄存器窗口加边界，`e0df52f` 已移除 CAMSV 强制 DMA 地址/物理测试路径并修 GPU 正常退出，不应把上述旧问题原样复报。生产 raw MMIO debugfs 仍应单独隔离，见 RC-11/12。
- **明确未通过或未完成：** 本地实际发布库存校验失败；没有完成空缓存全量 Image/模块/UEFI 构建、公开下载后的全新安装和真机切槽/故障回退；未验证 100% SOC 之外的快充、重复睡醒及硬复位的完整诊断链。SSH 读到了当前状态，不是这些验收的替代。
- **建议顺序：** ① 先撤下不安全回滚推荐，规范 rootfs 安装权限，并用保守的快充/认证默认值；② 修 OTA 运行槽、事务和健康门禁，核对 USB 睡眠与驱动回收；③ 冻结新版本、分隔实验产物、做独立发布门；④ 备用机走公开安装、冷启动、双向回退及硬件矩阵，结果与同一 SHA256 套件一起记录。


## 6. 2026-12-15 晚间实机部署与验证补充（首阶段历史记录）

**口径。** 经用户授权在 `archpad`（`7.3.4`, `aarch64`）上部署用户态修复并执行只读/低风险测试；未刷机、未重启、未切换 BCB、未更新 UEFI、未改变充电条件，也未重建内核模块。结论仍为 **NO-GO**，但以下项目已从“仅源码”提升为“实机用户态证据”。

| 项目 | 部署文件（仓库与设备 SHA256 一致） | 实机结果 |
|---|---|---|
| `opd-ota` | `rootfs/overlay/usr/local/sbin/opd-ota` = `fed63fbb695ce870dc6e95ee412e24c447a45fee491d149802e710c082905a8e` | 部署后修复 `status` parser 缺 `func` 与槽位枚举越界；`opd-ota status` 能报告 BCB `suffix=_b`、a/b 均 successful，并因 cmdline 无 token 报告 `running slot: unknown`。`mark-successful --wait 2` 正确拒绝：`kernel command line has 0 opd.boot_slot tokens; need exactly one (update UEFI first)`。已停用 `opd-slot-successful.timer` 防旧固件下失败。 |
| 人脸服务 | `opdface.py` = `95df410a2d59120124a4327429515e0e967aba8915e7269a6779fa15274043d2`；`opdface-fprint.py` = `a188213adaaf8d878d46427e1660dfb26426a079e0b4b3ac74032c44dee54218` | 两个服务部署后 active；日志确认清理旧 `/var/lib/opdface/mytianyi.secret`，目录只剩 `.auth`/`.json`。用独立 D-Bus 连接验证：c1 Claim 成功；c2 Claim 返回 `AlreadyInUse`；c2 Release 返回 `PermissionDenied`；c1 断开后 c2 可 Claim/Release。 |
| USB 睡眠钩子 | `/usr/lib/systemd/system-sleep/opd-usb-sleep` = `ffa04bff384143a504d0b3e35c82cdf61f35c9973e092368db962e2780c77a1c` | `pre suspend` 后 `/sys/kernel/config/usb_gadget/opd/UDC` 解绑为空，`post suspend` 恢复 `11201000.usb`。未做真正 suspend/resume 循环。 |
| 日志持久化 | `opd-journal-persist.service` | 已 enabled/active；`/var/log/journal` 存在并生成 `system.journal`、`user-1001.journal`。 |
| 充电模块降级 | 设备 `/etc/modprobe.d/opd-sc8547a.conf` 为 `options opd_sc8547a opd_vooc_auto_chg_en=0`，运行参数 `opd_vooc_auto_chg_en=0` | 设备仍是旧 `opd-sc8547a.ko`，没有 `opd_vooc_svooc_authorized` 参数；新安全门尚未进入实机模块。原配置与旧服务已备份到 `/root/fix-backup-20261215/`。 |

**本阶段尚未验证：** 驱动构建、故障注入和 UEFI `opd.boot_slot`；随后工程构建成功，但上机结果见 §7。公测默认停用人脸仍待与安装体验同步；完整睡醒、硬复位/pstore、充电多适配器与温升矩阵未验收。

## 7. RC-15 · r254 模块混装令 Wi-Fi 与蓝牙无法初始化（P1）

**确认的故障点是 SPMI 主控 `spmi-mtk-pmif.ko`，不是 `mt7921soc.ko` 的扫描逻辑。** 初次 r254 启动（journal `-10`，内核构建 `2026-12-14 10:56:42`）加载 `spmi_mtk_pmif` 后，MT6363/MT6368（`0-04`/`0-05`）报 `mtk-spmi-pmic: Cannot get IRQ`；`18001000.consys` 等待 `…/pmic@4/regulators@30/VCN13`，`18000000.wifi` 报 `mt7921soc: no connsys`，`18800000.bluetooth` 也报 `btmtkbeif: no connsys`。仅把 boot 恢复为 r252、仍共用新模块的启动 `-8` 复现同一链条。恢复旧模块树及 boot/misc 后，PMIC/CONNSYS/Wi-Fi/蓝牙均重新绑定，`wlan0` 已关联并恢复 SSH。`regulatory.db` 缺失在正常启动也存在，不是这次退化的解释；新 UEFI 槽 token 与救援 ACM 仍是独立待验项。

**为什么旧副本能加载，却不能工作：** `kernel/dts/opd2407-frontrear.dts:1309-1327,1347-1358` 的主控首选 `mediatek,mt6897-spmi`，允许回退匹配 `mediatek,mt8195-spmi`。旧副本只有后者；这条匹配不会为此板建立 SPMI 2.0 RCS 中断域。正确版本由 `kernel/patches/14-spmi-mt6897.patch:22-47` 加入 MT6897 专用匹配和 `.spmi_ver = 2`。因此旧版仍能注册 SPMI 总线、枚举 PMIC，PMIC 查询父 IRQ 时才卡住（`kernel/patches/11-drivers-other.patch:1958-1971`），其子 regulator 无法供给 CONNSYS，Wi-Fi 未注册 PHY，而不是已初始化的射频扫描返回零结果。

**覆盖顺序与离线复现：** 当批 `modules-7.3.4.tar` 已含正确的 `kernel/drivers/spmi/spmi-mtk-pmif.ko`（SHA256 `fe00095c41713e5690dfd2ecb68aabbc634487ddecbe12ddf37d4f690392c27a`）。当晚部署先解包，并把当批模块同步到旧同名路径，最后又把整个 `output/modules/wifi/*.ko` 复制到 `extra/wifi/`，覆盖了它；设备暂存目录确认普通文件为旧 SHA256 `1cac084d0483dabe8bd3abe4411bee84263a5d9b21651ce18d77e8fd67664726`，没有 MT6897 alias。同批目录还复制了 `spmi-mtk-pmif-r232-spmi.ko`（`0d1f2f26517453419da3bc46ac97216824a1e55968d3fa7cde25bfa258f0b3ac`），它虽有正确 alias、与恢复后使用的旧好副本同哈希，但 ELF 模块名仍是 `spmi_mtk_pmif`，不是独立备用驱动。用设备原始备份在本机 Btrfs 重放覆盖与 `depmod`：按名加载命中 `extra/wifi/spmi-mtk-pmif.ko`（坏哈希）；删除两个额外副本后命中 `kernel/drivers/spmi/spmi-mtk-pmif.ko`（当批正确哈希和 MT6897 alias）。同样操作在 tmpfs 可能选中另一副本；不能依赖副本搜索顺序，也不能只验 SHA256 是否在总库存清单里。`kernel/drivers/wifi/Makefile:1` 的树外产物仅 `opd-wifi-dump.ko`，目录中的旧内树文件不是此次构建的产物。

**下一步与验收：**

1. **先修打包与升级，不改扫描或供电逻辑。** 从空暂存根用当批 `modules_install` 输出内树模块，显式列出真正的树外模块；不再用 `output/modules/<分类>/*.ko` 安装、也不按 basename 全树互相覆盖。历史带尾缀文件留归档，不入可安装树。以唯一 `kernelrelease` 隔离新旧模块树并保留 r252 树，避免两个 boot 槽共享同一个正在被覆盖的 `7.3.4` 目录。
2. **发布门检查最终解析结果。** 库存按 ELF 模块名去重（不能只比文件名）；在空根与从 r252 升级的 Btrfs 根 `depmod`，按模块名及设备 OF modalias 确认 PMIF 只解析到同批、含 MT6897 alias 的一份模块。校验 PMIC、两个 regulator、CONNSYS、Wi-Fi/蓝牙模块同批，并绑定 Image/DTB/模块包哈希。放回旧普通名或 `-r232-spmi` 副本都必须使门禁失败。
3. **分开做真机回归。** 保留可独立恢复的 r252 boot/misc/模块树，先确认不依赖 Wi-Fi 的带外恢复可用；然后保留已知可用 UEFI，只试干净的新 Image/DTB/模块组合。至少连续两次冷启动检查 PMIC/CONNSYS/Wi-Fi/蓝牙绑定，无上述 deferred probe，验证 Wi-Fi 能扫到 AP、关联、DHCP 和 SSH，蓝牙控制器出现且能扫描。通过后才单独验证新 UEFI 的 `opd.boot_slot` 和 OTA 回滚；不在日用机热替换 SPMI/PMIC 或整套 Wi-Fi，不把这次手工救援当作 OTA 自动回滚已通过。

## 8. 2026-12-16 开发候选 r254 实机验收与新增修复（历史记录；公开安装仍 NO-GO）

**口径。** 经用户明确授权通过 SSH + `dd` 刷入分区并重启，在 `archpad` 上完成干净唯一 release 候选的双槽冷启动、OTA 写入/激活/自动成功与手动回滚验收。当前设备运行 `7.3.4-r254-audit-fixes`、a 槽；a/b 两槽均已 `dd` 写入同一份含新 UEFI、Image、DTB 的 `boot-r254-audit-fixes-clean-a.img`，均能冷启。所有操作可回退到本轮之前的备份；代码与文档改动提交在 `cb07cbc`。

**最终产物（本地 `output/`；镜像内文件与设备核对一致）：**

| 项目 | 路径 | SHA256 |
|---|---|---|
| 内核 Image | `output/kernel/Image` | `d401fc9860ef164e50ac9ed79c8f9e556d3fcc81d874e4a492bf60941d768f71` |
| DTB | `output/dtb/opd2407-r254-audit-fixes.dtb` | `bd1b63f7bbb3f43c82753aca27078b4fa37fafc47dda60d7d349af5b4621d11e` |
| 干净模块包 | `output/modules/install/modules-7.3.4-r254-audit-fixes.tar` | `d1f08cc2904d06bb16c534cc20dc7982b4acbbdb11aac97531a536687d005c18` |
| 干净启动镜像 | `output/images/boot-r254-audit-fixes-clean-a.img` | `4663ee06c7ff222d531cde973017529368beea28db2194dc30cf48757ed290b2` |
| UEFI FD（镜像内） | `Build/degasPkg/DEBUG_CLANGPDB/FV/FD.fd` 打包入 boot | `76a9d81e61162a2e51a36b55d3bb0ccbe238b1ad13a8922d1b3531398f16a4d5` |

**修复与实现：**

1. **RC-15 打包根因全修。** 使用唯一 release（`scripts/build-kernel.sh:113-120` 设置 `CONFIG_LOCALVERSION=-r254-audit-fixes`、`CONFIG_LOCALVERSION_AUTO=n`）；`scripts/build-modules.sh:472-498` 在 tar 前执行 `depmod -b "$stage" "$rel"`，使随包 `modules.dep`/`modules.alias` 包含 11 个 `extra/*` 模块，并只显式复制声明的树外模块；`scripts/check-modules-package.py` 新增随包索引完整性检查（`modules.dep` 必须列出全部 extra 与必需模块，`modules.alias` 对设备 modalias 必须唯一命中预期模块名），旧副本注入自检仍失败。最终包 1701 模块 / 11 extra。首次部署包缺随包索引导致 `modprobe` 找不到 `extra/*`；设备手工 `depmod -a -b / 7.3.4-r254-audit-fixes` 恢复后，最终包已重打并带索引，门禁验证通过，设备当前 `modules.dep` 列出全部 11 个 extra。相机脚本也改为从当前 release 包内解析 `mtk_seninf`/`mtk_camsv`/`gt9779` 三件套，r252 回滚时才回退 `/root/cam-app/`。
2. **RC-16 块设备大小校验。** `rootfs/overlay/usr/local/sbin/opd-ota:83-98` 新增 `storage_size()`：普通文件用 `st_size`，块设备改用 `blockdev --getsize64`，替换 `write` 路径 `:542-544` 对 `/dev/disk/by-partlabel/boot_b` 的 `getsize`。原逻辑在真实块设备恒为 0，必然误拒绝写入；`scripts/test-opd-ota.py` 新增 fake `blockdev` 分支测试。
3. **RC-17 GPU 服务加载。** 干净模块索引使 udev 自动加载 `opd_gpu_pwr` 后，旧服务固定路径 `insmod` 报 `File exists` 并拖垮槽位健康检查。`rootfs/overlay/etc/systemd/system/opd-gpu.service:13` 改为先 `modprobe -q opd_gpu_pwr`，失败再按 `modinfo -F filename` 回退旧 `/usr/local/lib/opd-gpu/opd_gpu_pwr.ko`。
4. **RC-18 启动阻塞与诊断误报。** `wifi-boot-diag.service`（原 oneshot 40+110 s 扫描）和 `bt-boot-check.service`（原 oneshot 45 s 等待）分别改为 `Type=simple` 异步执行（`rootfs/overlay/etc/systemd/system/wifi-boot-diag.service:7-8`、`bt-boot-check.service:10`），不再拖住 `multi-user.target`/`graphical.target` 和槽位健康确认。`wifi-boot-diag` 的 `connected()` 优先使用设备已有的 `nmcli` 判断 `wlan0:connected`，`iw` 仅作回退（`rootfs/overlay/usr/local/sbin/wifi-boot-diag:21-28,50-68`），修复设备无 `iw` 导致每 boot 误记未连接。
5. **RC-19 相机服务单元转义。** `rootfs/overlay/etc/systemd/system/opd-camera.service:15` 将 `stat -c %s` 改为 `%%s`，并用显式 `if ... then mv ...; fi` 让日志文件不存在时 ExecStartPre 正常返回 0；实机重启服务验证 ExecStartPre 与主脚本均 `status=0/SUCCESS`。
6. **RC-03 配置匹配。** 设备 `/etc/modprobe.d/opd-sc8547a.conf` 已与仓库一致：`options opd_sc8547a opd_vooc_svooc_authorized=0 opd_vooc_auto_chg_en=0`（旧文件备份在 `/root/fix-backup-20261215/`）。运行参数和电源状态见下；握手周期 stall 仍存在，但泵未授权，属仍需清理/矩阵验证的残余噪声。

**实机结果（最终状态）：**

- 启动：`uname -r` = `7.3.4-r254-audit-fixes`；`/proc/cmdline` 含 `opd.boot_slot=a`（b 槽验证时含 `opd.boot_slot=b`）；`systemctl is-system-running` = `running`，`multi-user.target`、`graphical.target`、`greetd.service` 均 active，`systemctl --failed` 为空。
- 模块与服务：`spmi_mtk_pmif`、`mtk_spmi_pmic`、`mt6363_regulator`、`mt6368_regulator`、`mtk_connsys`、`mt7921soc`、`btmtkbeif`、`opd_mt6375`、`opd_sc8547a`、`opd_gpu_pwr`、`panthor`、`mtk_seninf`、`mtk_camsv`、`gt9779`、`lvts_thermal` 均从 `/lib/modules/7.3.4-r254-audit-fixes` 规范路径加载；`opd-charger`、`opd-camera`、`opd-thermal`、`opd-gpu`、`opd-wifi`、`opd-vcp`、`opd-slot-successful.timer` 全部 active。
- 网络/蓝牙：`wlan0` 拿到 `10.0.0.202/24`，SSH 通过 Wi-Fi 正常；蓝牙控制器存在（`hciconfig`/`bluetoothctl` 可见）；`wifi-boot-diag` 重启后 40 s 正常退出 0 且不再追加误报日志。
- 充电：`mt6375-usb online=1`，`mt6375-battery status=Charging`；USB 输入约 5.16 V / 1.40 A，电池约 4.42 V / 0.45 A，处于 5 V 普通充电路径；`opd_vooc_svooc_authorized=0`、`opd_vooc_auto_chg_en=0`。
- 相机：重启服务后 `opd-camera.service` 成功，日志 `camera ready: rear + front hi846/seninf/camsv linked, media0 + video0/video1, 1280x720`。
- GPU：a/b 冷启后 `opd-gpu.service` 均 active，`panthor` 等模块正常，无旧 `File exists` 失败。
- OTA 双向：`opd-ota status` 初始 a 活动（suffix `_a`，a 15/7/1、b 14/0/1）。在 a 上执行 `opd-ota write /root/boot-r254-audit-fixes-clean-a.img` 写 b 并激活，重启进入 b（`opd.boot_slot=b`），timer 约 20 s 内把 b 标为 `successful=1`（b 优先级 15、tries=7、successful=1）；随后 `opd-ota rollback` 切回 a，重启进入 a、自动健康检查通过并运行 `slot a already successful`。最终当前状态：`running slot: a`，slot 0 (a) `active=yes prio=15 tries=7 successful=1`，slot 1 (b) `active=no prio=14 tries=0 successful=1`。
- 备份：设备 `/root/boot-r254-audit-fixes-clean-a.img`（与本地一致）；`/root/boot_b-before-ota-20261216.img`；本地 `backup/2026-12-15-before-r254/` 保留 r252 boot/misc 镜像；`/root/fix-backup-20261215/` 保留旧用户态文件与 modprobe 配置。

**仍未达公开安装标准的项目：**

1. ~~仍未生成/上传冻结公开候选包与匿名下载链；`make check-release` 的本地清单缺件/不一致问题未清零~~ **2026-12-16 已关闭：** r254 冻结清单与 5 个产物经空 staging 发布门通过，并已上传 GitHub Releases 预发布（tag `r254-audit-fixes`）；发布文档旧哈希/版本说明同步更新。
2. ~~未在全新 rootfs 上用公开底包按文档完整安装复验~~ **基础安装已复验（2026-12-16）：** 在平板对官方 `ArchLinuxARM-aarch64-latest.tar.gz` 解出的全新 rootfs 用 `scripts/install-rootfs.sh --fresh` 安装 overlay（权限门禁 `OK (118 dirs, 741 files)`，23 个 unit 离线 enable），再用 `--modules` 实装 r254 模块包并 `depmod`；升级重跑、篡改检测/拒绝与修复均已实测。**未完成部分：** chroot 内安装桌面包（niri 等）后的首次启动整链路。另：2026-12-16 已在现有实机冷启验证 greeter → `niri.desktop` → `niri-session-delayed.sh` → niri 会话整链路（`wait-boot-25.sh` 使 greetd 等到启动后 25 s，`niri.service` active、DSI-1 输出存在）。
3. `opd-ota` 未验证目标槽写坏、掉电中断、tries 耗尽后自动回退，以及 `rollback` 的故障分支；自动成功仅走健康 timer 的正常路径。
4. 快充仍只验证保守默认降级与 5 V 主充 PMU 结温过热挂起（80 °C passive/110 °C critical）；未跑多适配器/异常适配器、热态/低温、温升和故障注入矩阵；电池温度仍无电芯 NTC，仅由 TEMPJC 估值与代理保护，critical trip 未实机注入。
5. 未做真正 suspend/resume 循环、硬复位/pstore 跨复位保留、显示/触控/音频/摄像头实时取流等完整硬件矩阵；DTB 与 UEFI 的 OTA 边界仅用同版镜像验证，未测跨版本升级。
6. 发布文档中历史 r220 回滚警告仍需随最终公开包重新审校；本轮没有提交 Git，最终发布前需按项目规范生成提交。

**结论。** 本机开发候选的启动、模块、Wi-Fi/蓝牙、GPU、相机、普通充电、双槽 OTA 写入/切换/自动成功/回滚路径已从“未验”提升为实机通过；冻结候选包已预发布；公开可安装版本仍因桌面首次启动与故障矩阵缺失保持 **NO-GO**（全新 rootfs 基础安装与权限门禁已实机复验）。
