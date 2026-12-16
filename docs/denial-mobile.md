# Denial Mobile 桌面环境评估

> **2026-12-15 评估结论（仅入档，未装机）**：Denial 与本项目（OPD2407 / MT6897）的
> 兼容性高，但正确用法是「只换用户态合成器会话」，不是刷 Denial Mobile 官方镜像。
> 官方镜像走 Android 原厂 LK 启动链 + Perpetua 内核，与本机已验收的 Mu-Silicium
> UEFI + OPDL A/B 双槽 + `opd-ota` 整链互不兼容。只装 Denial 的 aarch64 包、增加
> 两个登录会话入口（桌面模式 / 触控模式），即可在不卸载 KDE 的前提下随时切回，
> 工程量以小时计，主要风险在 KDE 共存冲突与 Mali 渲染回退路径未验证。

## Denial 是什么

Denial 是一个 GPL-3.0-or-later 的 Wayland 桌面环境：自研 Smithay 合成器
（DRM/KMS/输入/直扫）`deniald` + Flutter 外壳插件，设置走原生 GPUI。
官方维护中的设备是联想 Idea Tab Pro（TB373FU）等，移动版主打：

- 分页主屏、最近任务、整片玻璃下拉通知+快捷设置、锁屏、内置多布局屏幕键盘；
- 普通窗口触控手势（顶部拖动移动、双指捏合缩放、双指下扫最小化、三触点关闭）；
- 硬件能力按存在才出现：蜂窝（ModemManager）、指纹（fprintd，需先设 6 位锁屏
  PIN）、IIO 自动旋转、振动、旁路充电。

## 「桌面 + 触控切换」的真相：会话级，不是运行时热切

模式由环境变量 `DENIAL_SHELL_PROFILE=mobile|desktop` 在会话启动时读一次决定
（启动脚本 `denial-session` 读取 `/etc/denial/session.conf`，默认 `desktop`）。
没有运行时热切换 API，切模式等于退出后在登录界面选另一个会话。因此实现方式是
两个 `.desktop` 会话入口（见下文试用方案）。

一个特例对平板加外显有价值：**Phone+Monitor 融合**。mobile 外壳下，内置面板
（DSI-/eDP-/LVDS-）恒为手机外壳、外接屏为桌面外壳，窗口按所在屏的策略自动在
两种形态间转换。本机内屏是 `DSI-1`，能命中此策略。平板单独使用时，整机即
mobile 的 phone 策略（窗口铺满、最小化暂停）。

## 天玑 8300 设备核实

用户指的设备是联想 Idea Tab Pro **TB373FU**：

- SoC 为 MT6897 = Dimensity 8300，Mali-G615 MC6（946 MHz–1.4 GHz 档位说法
  不一；本机 MT6897 为 Dimensity 8350，Mali-G615 MC6，1.4 GHz，**同代同 SoC**
  家族）；
- Denial 官网设备表 TB373FU 达 8/9 项（触控/WiFi/蓝牙/扬声器/快充/麦克风/
  相机/指纹有，移动数据在 WiFi 版必然缺）；
- Perpetua 内核（`linux-perpetua`，Denial 官方内核线）含
  `devices/tb373fu/device`（mediatek-lk 启动）与
  `config/arch/arm64/kernel/mt6897.config`，板级碎片与本机高度重叠：同 MT6375
  充电 IC、同 NT36532 面板家族、同 MM8013 电量计、AW88395 四喇叭家族；
  差异在面板（本机双 DSI 2800×2000 CSOT）、双 KTZ8866 背光、AW88261×4、
  hi846 摄像头（Perpetua 无现成驱动）、TDDI 触摸固件下载时序（本机由
  `opd-touch-bringup` 强绑定时序）。

## 两条路线对比

| | 路线 A：刷官方镜像（已否决） | 路线 B：只换用户态会话（推荐试用） |
|---|---|---|
| 启动链 | Android 原厂 LK + GKI/内建 DTB + FDT handoff，镜像只写 `boot`/`init_boot` 与 userdata 的 denial 分区，固件分区须原厂保留 | 不变：Mu-Silicium UEFI + OPDL A/B 槽 |
| 内核 | Perpetua 7.3 线（mt6897.config） | 本机 `7.3.4-r254-audit-fixes` 基线不变 |
| rootfs | Denial 官方镜像 | 本机 Arch ARM rootfs + `denial 0.7.3-1`（aarch64，官方仓 `packages.denialwm.org/arch/aarch64`，实查含 `denial-flutter-engine` Slimpeller 构建） |
| 与现有资产关系 | 推倒已验收的 A/B 槽、UEFI 回滚、opd-ota、充电/VCP/相机适配，等于另起炉灶 | 全部 `opd-*` 硬件服务（GPU/触摸预热/相机/WiFi/热控/VCP/s2idle）与合成器无关，原样保留 |
| KDE | 消失 | 不卸载，随时在登录界面切回 |

结论：路线 A 否决。路线 B 可行性高、成本低（装包 + 会话入口 + 处理共存冲突）。

## 路线 B 落地要点（未执行，备查）

1. 装包：`denial` 0.7.3-1 aarch64（依赖含 mesa/vulkan、seatd、libinput、
   xorg-xwayland、xdg-desktop-portal[-gtk/-wlr]、polkit、rtkit；optdepends 含
   sddm/networkmanager/fprintd）。本机包栈见
   `../rootfs/README.md:98-105`（plasma-meta/kwin/plasmalogin）。
2. 两个会话入口：复制 `/usr/share/wayland-sessions/denial.desktop` 为
   `denial-mobile.desktop`，Exec 经 wrapper 写入
   `DENIAL_SHELL_PROFILE=mobile` 后再 exec `denial-session`；桌面版不设变量。
   plasmalogin 会话选择器即得「触控模式 / 桌面模式」切换。
3. 建议先用独立用户/新 home 试，KDE 不动。

## 兼容性与风险

| 项 | 判断 | 依据 |
|---|---|---|
| GPU | 低–中风险 | Denial 渲染为 Stagecraft Vulkan 直绘 + Impeller GLES 回退双路径（`DENIAL_DRM_DEVICE`/`DENIAL_RENDER_DEVICE` 可分离指定），panthor 同支持 Vulkan 与 GLES3/EGL；但 Mali-G615 上两条路径均未验证，矩阵需上机补 |
| 显示 | 低风险 | 本机 `mediatek-drm` + `DSI-1` 2800×2000 已在 niri/panthor 下正常合成（见 `status.md:23`）；60 Hz 由 niri `config.kdl` 固化，120 Hz 由 `opd-tabletctl` 切换 |
| 触摸/背光/传感器 | 低风险 | NT36532、双 KTZ8866、IIO IMU/ALS 均为内核/系统服务层，与合成器无关；Denial 的旋转走 iio-sensor-proxy，本机已接入（旋转/亮度现由 `opd-rotate`/`opd-autobright` 负责，见 [`desktop.md`](desktop.md)、[`sensors.md`](sensors.md)） |
| 指纹/蜂窝/振动 | 不适用但无害 | 本机无指纹（`face-unlock.md:3`）、无 haptic/NFC（`status.md:38`），Denial 对应项自动隐藏，PIN/密码解锁始终可用；人脸解锁 `opdface` 提供 `net.reactivated.Fprint` 兼容层（session 侧），与 Denial 期望的真 fprintd 的互操作性**未验证** |
| 与现行桌面栈共存 | 中风险 | 官方声明不保证与预装桌面兼容。预期的硬冲突：xdg-desktop-portal 后端（wlr vs gnome/gtk）、secret-service、greetd 会话选择；建议 Denial 与 niri（niri-tablet）不同时抢占 portal |
| 旧 KDE 绑定项（历史） | Denial 会话下无需再处理 | `etc/xdg/autostart/opd-display-refresh.desktop:6`（`OnlyShowIn=KDE`，niri 下不生效）；`etc/pam.d/kde-face`、`etc/pam.d/plasmalogin` 人脸挂载（旧 KDE 栈入口）；`etc/environment:2` 的 `XDG_CURRENT_DESKTOP`、`etc/opd/sched.toml:41` 的 `kwin_wayland` 规则；KWin 的 `autoRotation`/`automaticBrightness` 已由 `opd-rotate`/`opd-autobright` 取代 |
| 成熟度 | 注意 | Denial 0.7.x 仍 public beta，单人维护，配置接口在 1.0 前可变；长期采用需接受跟随上游 breaking change 的成本 |

## 与现行 niri-tablet 方案的比较

本机现行桌面栈已是 niri-tablet + Noctalia（会话、手势、配置见 [`desktop.md`](desktop.md)）：`rootfs/overlay/usr/local/bin/niri-osk.sh:2-7`
（wvkbd 自绘 OSK）、`opd-tabletctl`/`opd-rotate`/`opd-autobright`（全绑 niri
IPC）。Denial mobile 的键盘、手势、玻璃下拉、锁屏是一体化原生实现，工程重心
可从「拼外壳」转到「维护 `opd-*` 硬件服务与 Denial 的接口层」。但 niri 路线
的现有投入（脚本、配置）只有在正式切换后才产生沉没成本，本评估不预判去留。

> **2026-12-16 注**：本文成稿于 KDE Plasma 桌面栈时期；当前实际栈为 niri-tablet + Noctalia，下表中的 KDE/KWin 路径（`kwinoutputconfig.json`、`opd-display-refresh.desktop`、`plasmalogin` 等）已不再生效或仅作历史保留。若日后尝试 Denial 会话，应以 niri 会话为当前基线（`docs/desktop.md`），不需卸载任何 KDE。

## Perpetua 的长期价值

即便不上 Denial，Perpetua 的 `mt6897.config` 与 tb373fu DTS 可作本机上游化的
对拍基线（同 SoC 主线驱动相互印证）。不建议为 Denial 切换内核：本机 r254 基线
已含 VCP/充电等大量自研修复（见 `status.md:3-15`），换内核的收益不抵回归风险。

## 决策记录

- 2026-12-15：用户选定「只写评估文档入档」，路线 A（官方镜像）与路线 B
  （装机试用）均暂不执行。
- 若日后启动路线 B，按上文「落地要点」与「兼容性与风险」表逐项上机验证；
  验证矩阵至少含：冷启动进会话、触控手势、OSK 弹收、锁屏解锁、传感器旋转、
  亮度、60/120 Hz、外显 Phone+Monitor 融合、suspend/resume（s2idle）、
  PipeWire 音频、Chromium（XWayland）。
