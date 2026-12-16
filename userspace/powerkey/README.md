# 电源键开关屏（OPD2407）

> **2026-12-16 注**：当前桌面栈为 niri-tablet + Noctalia（见 [`../../docs/desktop.md`](../../docs/desktop.md)）。
> 本文成稿于旧 KDE Plasma 时期；涉及 KWin、PowerDevil、`kscreen-doctor`、`plasmalogin` 的段落
> 是旧栈的历史说明，当前栈下以 `opd-powerkey` 的 `bl_power` 息屏与设备上的用户级 `opd-idle-watch`
> 为准，不再有 PowerDevil 空闲息屏设置步骤。

让 PMIC 电源键短按**只开关背光**：按一次黑屏，再按一次点亮；不休眠、不锁屏、
不弹关机对话框、也不走 DPMS。第二颗 PMIC 键（`KEY_VOLUMEUP`）继续原样转发。

## 现象与根因（三次都被实机证实）

1. **KDE 关机路径**：`mtk-spmi-keys` 把电源键报成 `KEY_POWER`，KWin/ksmserver
   收到后弹出 KDE 关机确认框，框在无人操作后执行关机；本机插 USB 时 PMIC 约
   1 分钟后“充电开机”，看起来就是“短按电源键，过一会儿自动重启”。
   logind 的 `HandlePowerKey=ignore` 只挡住 logind 自己，挡不住合成器/桌面。
2. **键码写错**：第一次安装把驱动参数写成 `power_keycode=247`。**247 是
   `KEY_RFKILL`，`KEY_WAKEUP` 是 143**。结果每次按键内核 `rfkill` 处理器会把
   Wi-Fi/蓝牙 soft-block，守护进程还会把 247 当普通键转发给 KWin。
   现已改为 143，守护进程同时接受 116/143/247，且都不转发。
3. **DPMS 会弄死触摸（最容易被忽略的一条）**：NT36532 是 TDDI，触摸和显示同
   die。`kscreen-doctor --dpms off` 停掉 DSI 后触摸核死，`opd-touch-p1` 的 IRQ
   线程在死线上疯狂读坏帧，CPU 打满后整机**硬复位**（journal 没有任何
   shutdown/panic 记录）。2026-11-30 17:42 的“按电源键后重启”就是这条：日志里
   `17:42:41 dpms off -> on`，`17:42:43 opd_tp_spi: panel prepare: firmware
   reloaded`，然后 `17:43:48` journal 直接结束。工作记录第 40 条（11-23 息屏
   实验）已经踩过同一个坑。

## 方案

`opd-powerkey.py` 是一个 **root 系统服务**（只碰输入设备和 `bl_power`，不依赖
桌面会话）：

1. 用 `EVIOCGRAB` 独占 `mtk-spmi-keys`，KWin、ksmserver、logind 都收不到电源键；
2. 电源键按下时翻转
   `/sys/class/backlight/opd-ktz8866/bl_power`（`1`=背光关，`0`=开）。
   **不调用 `kscreen-doctor`、不设置 DPMS**，DSI 一直扫描，TDDI 触摸核不会死；
3. 设备上的其它按键（`KEY_VOLUMEUP`）经 uinput 转发设备照常发出；
4. 背光关着时，按任意键或触摸屏幕都会先点亮背光（`NVTCapacitive`）；
5. 不做 suspend/hibernate，不调用锁屏接口。

### 息屏时暂停桌面 shell

背光关掉后桌面并没有停：`quickshell` 仍按刷新率重绘，实测 `panthor-job`
中断约 **1200/s**，`arch_timer`/`IPI1` 也居高不下，CPU 因此进不了深 idle。
守护进程在关背光后对 `quickshell` 发 `SIGSTOP`，亮屏前再 `SIGCONT`：

- 关屏期间 `panthor-job` 降到 **0/s**，`arch_timer` 从 ~1080/s 降到 ~240/s，
  `IPI1` 从 ~1720/s 降到 ~330/s；
- 亮屏时先 `SIGCONT` 再开背光，shell 立即恢复绘制；
- `--no-pause-shell` 或 `OPD_POWERKEY_SHELL=""` 可关闭；进程名可用
  `OPD_POWERKEY_SHELL` 覆盖（默认 `quickshell`）。

### 翻盖（霍尔开关）

`opd-sensors.ko` 把 MHA100KN 霍尔开关（GPIO 513，低有效）注册成名为 `opd-hall`
的输入设备，上报 `EV_SW` / `SW_LID`。守护进程会 `EVIOCGRAB` 这个设备，因此
logind 不会把合盖变成 suspend，而是由守护进程执行：

- `SW_LID=1`（磁铁靠近/合盖）→ `bl_power=1`（关背光）；
- `SW_LID=0`（开盖）→ `bl_power=0`（亮屏）。

和电源键一样只动背光，不 DPMS。没有霍尔设备时守护进程照常只处理电源键。

`/etc/modprobe.d/opd-powerkey.conf` 把模块参数设为 `power_keycode=143`
（`KEY_WAKEUP`；247 是 `KEY_RFKILL`，不能用）。这样即使守护进程还没启动
（例如登录界面），桌面也不会把电源键当成关机键。

### 还必须关掉 KDE 的空闲息屏

Plasma 6.8 在平板上的默认值是：电池 2 分钟、AC 10 分钟关屏，5/15 分钟自动休眠
（`ProfileDefaults::defaultTurnOffDisplayIdleTimeoutSec()`）。它走的就是 DPMS，
会把上面的第 3 条重新触发。`install.sh` 会把三个 profile 的
`TurnOffDisplayWhenIdle` 和 `AutoSuspendAction` 写进 `~/.config/powerdevilrc`：

```ini
[AC][Display]
TurnOffDisplayWhenIdle=false
[AC][SuspendAndShutdown]
AutoSuspendAction=0
AutoSuspendIdleTimeoutSec=0
```

`Battery`、`LowBattery` 同理。

### 空闲息屏（不依赖 DPMS，尊重保持唤醒）

KDE 的 `TurnOffDisplayWhenIdle` 走 DPMS，会重新触发上面的触摸核死路径，所以
`install.sh` 把它显式设为 `false`。为了避免"屏幕常亮空载数瓦"，守护进程自己
带一个**空闲息屏**计时：`--idle-secs`（systemd 单元里 `OPD_POWERKEY_IDLE_SECS=90`）
内既没有输入、也没有进程持有保持唤醒时，写 `bl_power=1` 关背光；任意按键或
触摸立即点亮。手动按电源键关掉的屏幕不会被计时器干扰（计时器只关"当前亮着"
的屏幕）。

这台机器上的保持唤醒有三条互不覆盖的路径，守护进程都查：

1. **合成器侧**（`zwp_idle_inhibit_manager_v1`）：Caelestia 的 KeepAwake、
   mpv/游戏等直接对 KWin 建抑制，KWin 的空闲计时器会停表，但 PowerDevil
   `PolicyAgent` 看不到它。守护进程用 `ext_idle_notifier_v1` 向 KWin 要一个
   `idle-secs` 的通知，收到 `idled` 才认为真的空闲；鼠标移动也会让 KWin
   重新计时（电源键被守护进程独占，所以唤醒时会重建通知）。
2. **会话侧**（PowerDevil `PolicyAgent.HasInhibition(4)`）：logind 的
   `systemd-inhibit --what=idle`、portal 的 Idle 抑制走这里，KWin 不知道。
   守护进程通过 logind 找到活动 Wayland 会话，以该用户身份查询。
3. **旧接口侧**（`org.freedesktop.ScreenSaver.Inhibit`）：KWin 6.8.3 对这条
   接口只回 cookie，既不进 PolicyAgent 也不停 IdleDetector；VLC、旧版
   Firefox 等只走这条接口的程序本来会被漏掉。用户级服务 `opd-idle-watch`
   在会话总线上监听 `Inhibit`/`UnInhibit`，按发送者计数并写到
   `/run/user/<uid>/opd-idle-watch`，守护进程读到非零就顺延。文件每 5 s
   心跳一次，超过 20 s 没更新就当作监视器没运行，退回旧行为。

抑制期间不关屏；抑制解除后重新计满一个完整周期，不会在视频刚停的瞬间黑屏。
没有 Wayland 会话、协议缺失或连接断开时退回"本地输入静默计时"，与旧行为一致。

注意 PowerDevil 对新增抑制有 **5 秒宽限**：刚 `systemd-inhibit` 的最初 5 秒
里 `HasInhibition(4)` 仍返回 false，这段时间内到点的空闲可能照常关屏。

已知边界：KWin 的 `org.freedesktop.ScreenSaver.Inhibit` 是 stub，由
`opd-idle-watch` 补上；X11 的 `XResetScreenSaver` / `XScreenSaverSuspend`
不经过 D-Bus，XWayland 老程序仍无法覆盖。

调参：给 `opd-powerkey.service` 加 drop-in
`Environment=OPD_POWERKEY_IDLE_SECS=<秒>`；设为 `0` 表示禁用空闲息屏
（只保留手动电源键）。`--no-idle-inhibit` 可关掉两条抑制查询，回到纯本地
计时。

## 刷新率与息屏约束

- **默认 60 Hz**：`rootfs/overlay/etc/xdg/autostart/opd-display-refresh.desktop` 在桌面用户首次登录时调用 `opd-display-refresh`，把内屏设为原生分辨率 @ 60 Hz，并写 `~/.config/opd/display-refresh.applied`；之后不再干预，用户在系统设置里切 120 Hz 会保留。`OPD_DISPLAY_REFRESH=120` 可改默认目标，`rm ~/.config/opd/display-refresh.applied` 可让下次登录重新应用。
- **本机禁止 DPMS 息屏**：NT36532 是 TDDI，`kscreen-doctor --dpms off` / KDE 的 `TurnOffDisplayWhenIdle` 会停 DSI，触摸核随之死亡并可能整机硬复位。息屏一律走 `opd-powerkey` 的 `bl_power`（DSI 持续扫描）。KDE 升级后若重新打开 DPMS 空闲息屏，重新执行 `install.sh` 即可写回 `false`。

## 安装

```bash
# 设备上，root
./userspace/powerkey/install.sh
systemctl status opd-powerkey
```

安装后：

- 可执行文件：`/usr/local/bin/opd-powerkey`、`/usr/local/bin/opd-idle-watch`
- 系统服务：`/etc/systemd/system/opd-powerkey.service`（enabled、active）
- 用户服务：`~/.config/systemd/user/opd-idle-watch.service`（enabled，随桌面用户启动）
- 文档/自测：`/usr/local/share/opd-powerkey/`
- modprobe 配置：`/etc/modprobe.d/opd-powerkey.conf`

`opd-idle-watch` 依赖 `python-dbus` 与 `python-gobject`；缺包时 `install.sh` 会
打印警告，空闲息屏继续工作，只是看不到旧接口的抑制。

## 验证

```bash
journalctl -u opd-powerkey -f
# 启动时：grabbing /dev/input/event0 (mtk-spmi-keys) ... / backlight ...: on
# 按电源键：power key: backlight off (ok) / on (ok)
# 空闲到点：idle: backlight off (ok) [90s idle]
# 被会话抑制：idle: blank deferred by session inhibitor
# 被旧接口抑制：idle: blank deferred by legacy ScreenSaver inhibitor

systemctl --user status opd-idle-watch
cat /run/user/$(id -u)/opd-idle-watch   # 当前持有的旧接口抑制数
```

- 屏幕变黑/点亮，Wi-Fi 与蓝牙不断，不出现关机框，不重启；
- `rfkill list` 不应出现新的 soft block；
- 转发设备 `/proc/bus/input/devices` 里 `opd-powerkey-forward` 只剩
  `KEY_VOLUMEUP`（`KEY=` 一行只有 bit 115）；
- 开着 KeepAwake（或 `systemd-inhibit --what=idle ...`）时超过 90 s 不黑屏，
  解除后约 90 s 才黑屏；日志里 `idle: compositor idle tracking on ...` 表示
  KWin 通知已建立。
- 用 VLC 或 `/usr/local/share/opd-powerkey/test-hold-inhibit.py 30` 这类只走
  `org.freedesktop.ScreenSaver.Inhibit` 的程序时同样不黑屏，
  `/run/user/<uid>/opd-idle-watch` 在 1 与 0 之间变化。

### 不按实体键的自测

`test-fake-key.py` 会创建 `mtk-spmi-keys-test` 假设备和临时 `bl_power` 文件，
按真实路径拉起守护进程，检查背光翻转、247 不当普通键转发、音量键转发：

```bash
/usr/local/share/opd-powerkey/test-fake-key.py
# RESULT: PASS
```

## 回滚

```bash
systemctl disable --now opd-powerkey
rm -f /etc/modprobe.d/opd-powerkey.conf
rm -f /usr/local/bin/opd-powerkey /etc/systemd/system/opd-powerkey.service
runuser -u mytianyi -- env XDG_RUNTIME_DIR=/run/user/1001 \
    DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1001/bus \
    systemctl --user disable --now opd-idle-watch
rm -f /usr/local/bin/opd-idle-watch
rm -f ~mytianyi/.config/systemd/user/opd-idle-watch.service
# 桌面空闲息屏按需恢复：删掉 ~/.config/powerdevilrc 里对应的 false/0
```

下一次重启后驱动恢复 `KEY_POWER`。

## 说明

- “关屏”只关 KTZ8866 背光，面板仍在扫描。这是本机 TDDI 唯一安全的息屏方式；
  代价是面板本身仍耗电。
- 守护进程以 root 运行，才能直接写 `bl_power`；平时不碰会话，只在空闲到点
  或重连时通过 logind 找活动 Wayland 会话，并以该用户身份查一次 PolicyAgent，
  再读一次 `opd-idle-watch` 的状态文件。两者都只在到点/复查时发生，不常驻
  D-Bus 轮询。
- 旧的 GNOME 时代脚本 `/usr/local/bin/opd-power`、`opd-keys-load` 仍在设备上，
  对应服务 `opd-power.service`、`opd-keys.service` 都是 disabled；`opd-keys-load`
  里的 247 已一并改成 143，避免以后再被误启用。
