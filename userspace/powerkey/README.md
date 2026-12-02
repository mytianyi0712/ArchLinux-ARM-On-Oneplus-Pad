# 电源键开关屏（OPD2407 / KDE Plasma）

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

### 空闲息屏（不依赖 DPMS）

KDE 的 `TurnOffDisplayWhenIdle` 走 DPMS，会重新触发上面的触摸核死路径，所以
`install.sh` 把它显式设为 `false`。为了避免"屏幕常亮空载数瓦"，守护进程自己
带一个**空闲息屏**计时：`--idle-secs`（systemd 单元里 `OPD_POWERKEY_IDLE_SECS=90`）
时间内完全没有按键/触摸时，直接写 `bl_power=1` 关背光；任意按键或触摸立即点亮。
手动按电源键关掉的屏幕不会被计时器干扰（计时器只关"当前亮着"的屏幕）。

调参：给 `opd-powerkey.service` 加 drop-in
`Environment=OPD_POWERKEY_IDLE_SECS=<秒>`；设为 `0` 表示禁用空闲息屏
（只保留手动电源键）。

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

- 可执行文件：`/usr/local/bin/opd-powerkey`
- 系统服务：`/etc/systemd/system/opd-powerkey.service`（enabled、active）
- 文档/自测：`/usr/local/share/opd-powerkey/`
- modprobe 配置：`/etc/modprobe.d/opd-powerkey.conf`

## 验证

```bash
journalctl -u opd-powerkey -f
# 启动时：grabbing /dev/input/event0 (mtk-spmi-keys) ... / backlight ...: on
# 按电源键：power key: backlight off (ok) / on (ok)
```

- 屏幕变黑/点亮，Wi-Fi 与蓝牙不断，不出现关机框，不重启；
- `rfkill list` 不应出现新的 soft block；
- 转发设备 `/proc/bus/input/devices` 里 `opd-powerkey-forward` 只剩
  `KEY_VOLUMEUP`（`KEY=` 一行只有 bit 115）。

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
# 桌面空闲息屏按需恢复：删掉 ~/.config/powerdevilrc 里对应的 false/0
```

下一次重启后驱动恢复 `KEY_POWER`。

## 说明

- “关屏”只关 KTZ8866 背光，面板仍在扫描。这是本机 TDDI 唯一安全的息屏方式；
  代价是面板本身仍耗电。
- 守护进程以 root 运行，才能直接写 `bl_power`；它不读会话、不调 DBus。
- 旧的 GNOME 时代脚本 `/usr/local/bin/opd-power`、`opd-keys-load` 仍在设备上，
  对应服务 `opd-power.service`、`opd-keys.service` 都是 disabled；`opd-keys-load`
  里的 247 已一并改成 143，避免以后再被误启用。
