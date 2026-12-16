# 用户态应用与诊断工具

本目录包含面向 OPD2407 的用户态应用（OnePlus Pencil 手写笔支持、CPU 调度守护进程）以及一组主机/设备侧的只读诊断工具。

## `opd-sched/` — CPU 亲和性与调频策略

`opd-sched` 是一个不依赖第三方库的 Python 守护进程，按 TOML 白名单把指定进程绑定到
CPU 簇，并对该簇的 `scaling_min_freq` / `scaling_max_freq`、governor、nice、
ioprio 与调度类施加限制。默认 `whitelist_only = true`：未命中规则的进程不会被改动，
规则消失或守护进程退出时会恢复原值。

```bash
# 设备上（root）
./userspace/opd-sched/install.sh
systemctl status opd-sched
opd-sched --check --config /etc/opd/sched.toml
```

配置模板为 `/etc/opd/sched.toml`（仓库内 `userspace/opd-sched/sched.toml`），默认所有
示例规则均为 `enabled = false`，需要按程序显式开启。支持的匹配字段：`name`（comm）、
`exe`、`cmdline`、`uid`；动作：`cpus`（支持 `little`/`medium`/`big`/`all` 别名）、
`[rules.freq].<cluster>`、`nice`、`ioprio`、`sched`。详见
[`opd-sched/README.md`](opd-sched/README.md)。

## `stylus/` — OnePlus Pencil 手写笔支持

为 OnePlus Pencil 提供 BLE 配对管理、电量上报以及侧键自定义映射功能（不依赖 Android 框架）：

```text
stylus/
├── oplus-pen-daemon.py       后台守护进程（BLE 配对、电量读取、侧键转 uinput 按键）
├── oplus-pen-config.py       GTK4 图形化配置界面
├── systemd/                  systemd user service 定义
├── extension/                早期 GNOME Shell 顶栏扩展（当前桌面栈无需安装）
├── default-config.json       默认按键映射配置
└── install.sh                设备端安装脚本
```

### 安装方式

在设备端以 root 权限运行安装脚本（桌面账号按 `OPD_DESKTOP_USER` → `/etc/opd/desktop-user` → `mytianyi` 的顺序解析，不再需要改脚本；service/desktop 模板里的 `/home/mytianyi` 会按实际 `$HOME` 重写）：

```bash
./userspace/stylus/install.sh
```

`uinput` 由安装脚本用 `modprobe uinput` 加载——内核配置里它是 `CONFIG_INPUT_UINPUT=m`——本目录**不再附带** `uinput.ko`（`*.ko` 被 `.gitignore` 排除，干净检出里本来也不存在）。若 `modprobe` 失败，脚本会给出可读的报错并中止，而不是留下装了一半的系统。

`opd-rootfix.sh` 已把桌面账号加入 `uinput` 组（屏幕键盘也需要），本脚本的 `usermod -aG uinput` 保留为幂等补齐。手写笔侧键在内核与守护进程侧默认映射为 `KEY_F21`，并由守护进程按配置转换为组合键发送至 `uinput`。`extension/` 目录仅为早期 GNOME 环境遗留代码，在当前 niri 桌面栈下只需使用 `oplus-pen-daemon.py` 与 GTK4 配置工具即可。

## `powerkey/` — 电源键只开关背光

短按 PMIC 电源键只翻转 KTZ8866 背光（`bl_power`），不休眠、不锁屏、不弹关机
对话框，**也不使用 DPMS**：本机是 TDDI，DSI 一停触摸核就死，随后 IRQ 风暴会把
整机硬复位。守护进程以 root 系统服务运行，独占 `mtk-spmi-keys` 输入设备，避免
旧 KDE 栈的 KWin/ksmserver 把 `KEY_POWER` 变成关机动作（当前 niri 栈下则避免合成器/会话接管电源键），并把同设备的其它按键经 uinput 转发：

```bash
# 设备上（root）
./userspace/powerkey/install.sh
```

同时安装 `/etc/modprobe.d/opd-powerkey.conf`，把驱动参数设为
`power_keycode=143`（`KEY_WAKEUP`；247 是 `KEY_RFKILL`，不能用），并关闭旧 KDE
PowerDevil 的空闲息屏/自动休眠（它默认走 DPMS，同样会触发 TDDI 复位；该步骤仅对 KDE 栈生效）。
详见 [`powerkey/README.md`](powerkey/README.md)。

---

## `tools/` — 诊断与辅助脚本

| 文件 | 用途 |
|---|---|
| `opdterm2.py` | 主机侧串口控制台工具（通过 `systemd-run` 脱离 user namespace 限制打开串口）。控制目录与日志现在默认在自己的私有 `$XDG_STATE_HOME/opdterm2/`（0700），不再使用全局可写的 `/tmp/opd-ctrl`；可用 `OPDTERM_CTRL` / `OPDTERM_LOG` 覆盖 |
| `chk_size.py` | 设备侧按 `pacman` 的 mtree 清单核对已安装包的文件大小完整性 |
| `chk_elf.py` | 检查 ELF 可执行文件与共享库是否存在异常截断 |
| `usb-watch.sh` | 主机侧实时观察 USB 设备枚举与掉线事件 |

这里收录的工具均为只读或诊断性质，不涉及分区写入或底层寄存器修改。
