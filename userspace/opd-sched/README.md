# opd-sched — CPU 亲和性与调频策略守护进程

`opd-sched` 为 OPD2407（MT6897）提供系统侧的进程调度策略：按白名单把进程绑定到指定
CPU 簇、调整该簇的 `scaling_min_freq` / `scaling_max_freq` 与 governor，并可设置
`nice`、`ioprio` 以及 `SCHED_BATCH` / `SCHED_IDLE`。实现只依赖 Python 3.11+ 标准库
（`tomllib`），不修改内核。

核心原则：**只接管配置中显式命中的进程**。`whitelist_only` 默认开启，未匹配进程的
亲和性、优先级、频率都不会被改动；规则消失或守护进程退出时，已改动的亲和性、nice、
频率会恢复到接管前的值。

## 目录

```text
userspace/opd-sched/
├── opd-sched                 启动器（安装到 /usr/local/sbin/opd-sched）
├── opd_sched/
│   ├── config.py             TOML 解析/校验（含行号）、规则与 profile
│   ├── cpulist.py            CPU 列表与 little/medium/big/all 别名
│   ├── matcher.py            name/exe/cmdline/uid 匹配与优先级
│   ├── procfs.py             /proc 读取
│   ├── actions.py            nice/ioprio/sched/affinity 及恢复
│   ├── freq.py               per-policy 频率聚合、写入校验、恢复
│   ├── cgroup.py             cgroup v2 cpuset 管理
│   ├── engine.py             匹配 → 应用 → 状态汇总
│   ├── connector.py          proc connector（CN_IDX_PROC）
│   ├── inotify.py            配置热加载
│   ├── daemon.py             事件循环、SIGHUP、状态文件
│   └── cli.py                --check / --status / --once / 默认 daemon
├── sched.toml                示例配置（同时作为 /etc/opd/sched.toml 默认值）
├── tests/                    unittest 单元测试
├── install.sh                设备端安装脚本
└── README.md
```

系统集成文件：

- `rootfs/overlay/etc/systemd/system/opd-sched.service`
- `rootfs/overlay/etc/opd/sched.toml`

## 配置

默认路径 `/etc/opd/sched.toml`，可用 `--config` 或 `OPD_SCHED_CONFIG` 覆盖。完整示例
见 [`sched.toml`](sched.toml)。

```toml
[global]
whitelist_only = true        # 未匹配进程绝不改动
poll_interval = 1.0          # 无 proc connector 时的轮询周期
reconcile_interval = 5.0     # 有事件源时的兜底全量扫描周期
use_cgroup = true            # 优先 cgroup v2 cpuset
cgroup_root = "/sys/fs/cgroup/opd-sched"
state_dir = "/run/opd-sched"
log_level = "info"
active_profiles = []         # 例如 ["throughput"]

[clusters]
little = "0-3"
medium = "4-6"
big = "7"
all = "0-7"

# 所有规则继承的默认动作（可省略）；whitelist_only=false 时也用于未匹配进程。
# [global.defaults]
# nice = 0

[[rules]]
id = "game"
enabled = true
priority = 20
exe = "^/usr/bin/(gamescope|wine|proton)$"
cpus = "big"                 # 或 "0-3"、"0-1,4"、"little,7"
nice = -10
ioprio = "be:4"              # none / rt:N / be:N / idle / 原始整数
sched = "batch"              # batch / idle / other
[rules.freq]
big = { min = 2000000, max = 3350000 }

[profiles.throughput]
[[profiles.throughput.rules]]
id = "compile"
name = "^(cc1|clang|rustc|ld)$"
cpus = "0-6"
[profiles.throughput.rules.freq]
little = { min = 1400000 }
medium = { max = 3200000 }
```

### 匹配

单条规则可选 `name`（`/proc/pid/comm`，最长 15 字符）、`exe`（`/proc/pid/exe`）、
`cmdline`（NUL 已替换为空格）、`uid`（整数或整数数组），四者同时存在时需全部满足。
读不到的数据（权限不足、僵尸进程、内核线程无 `exe`）视为不匹配。

多条规则同时命中时：**priority 大者获胜；priority 相同则配置文件/激活顺序靠前者获胜**
（全局 `[[rules]]` 在前，随后是 `active_profiles` 中各 profile 的规则，profile 规则
的 `id` 自动加 `profile:` 前缀）。

### cpus / 频率语义

- `cpus` 支持数字、范围、逗号组合以及 `[clusters]` 中的别名；别名可引用别名（带环检测）。
- 频率按**硬件 policy** 聚合，而不是按规则各自写入。对每个
  `/sys/devices/system/cpu/cpufreq/policyN`，所有覆盖其 CPU 的活跃规则取交集：

  ```text
  effective_min = max(所有请求的 min)     # 最严格的下界
  effective_max = min(所有请求的 max)     # 最严格的上界
  ```

- 若交集为空（例如 A 要求 min=2.0 GHz、B 要求 max=1.0 GHz），记录警告并**钉到最严格的
  下界**（上例为 2.0 GHz），保证请求 `min` 的规则优先。
- 写入前用 `scaling_available_frequencies`（缺失时用 `cpuinfo_min/max_freq`）校验：
  min 向上取到最近的可用频率，max 向下取到最近的可用频率；区间内没有可用频率时钉到
  最近的表项。`scaling_min_freq` 与 `scaling_max_freq` 的写入顺序保证任意时刻
  `max >= min`。
- 某 policy 不再被任何活跃规则约束时，恢复规则生效前读取到的原值。若期间被外部程序
  改动（当前值不等于 opd-sched 写入的值），则保留外部值、只恢复仍然属于自己的那一侧，
  并记录警告。
- governor 同样按 policy 聚合；同一 policy 上多个规则给出不同 governor 时，优先级最高/
  顺序最靠前的规则获胜。配置中写错 governor 会对照 `scaling_available_governors`
  检查后跳过并记录，不会崩溃。

### 绑定实现

1. 优先 cgroup v2 cpuset：自动创建 `/sys/fs/cgroup/opd-sched/<rule>`，写入
   `cpuset.mems` / `cpuset.cpus`，再把进程写入 `cgroup.procs`。线程随之迁移，后续
   子进程继承 cpuset，因此新线程/子进程同样受约束。
2. cgroup 不可用（未挂载、无 cpuset 控制器、无权限）时回退到 `sched_setaffinity`，
   对进程当前所有线程逐线程设置；新线程从创建者继承掩码。
3. 释放进程时写回它原先所在的 cgroup（通常是 systemd 的 `user.slice`），不会把进程
   丢到 root cgroup。

### 事件与重载

- 优先订阅 proc connector（`NETLINK_CONNECTOR` + `CN_IDX_PROC`），处理 exec、fork
  （含线程）、exit。
- 内核未开启 `CONFIG_CONNECTOR` / `CONFIG_PROC_EVENTS` 时自动回退到
  `poll_interval` 轮询（本机 7.3.4 内核即如此，日志会打印
  `proc connector unavailable (...); falling back to polling`）。
- 配置变更通过 inotify（监听目录，兼容编辑器原子替换）自动重载；`SIGHUP` 同样触发
  重载。新配置解析失败时保留旧配置继续运行，并把 `path:line` 错误写入日志。
- 重载/退出时先恢复旧引擎接管的进程与频率，再按新配置重新应用。

## CLI

```bash
opd-sched --config /etc/opd/sched.toml --check    # 校验配置，失败退出码 2 并报行号
opd-sched --status                               # 输出 JSON 状态
opd-sched --once                                 # 前台扫描并应用一次，输出 JSON 后退出
opd-sched --profile throughput                    # 额外激活 profile
opd-sched                                        # 守护进程（systemd 使用）
```

其他参数：`--json`、`--dry-run`（只记录不写入）、`-v/--verbose`、`--log-level`、
`--state-file`、`--pid-file`。

`--check` 遇到非法配置会拒绝并输出行号，例如：

```text
$ opd-sched --check --config /tmp/bad.toml
opd-sched: /tmp/bad.toml:2: invalid name regex '([x': unterminated character set at position 1
```

`--status` 读取 `<state_dir>/state.json`（默认 `/run/opd-sched/state.json`），包含：
规则与命中的 pid、每个进程的 `comm/exe/uid/affinity/cgroup`、每个 policy 的
当前值/原值/来源规则/是否降级、event source（`proc-connector` 或 `poll`）、
cgroup 模式以及最近错误。守护进程停止后会留下 `running: false` 的最终状态。

`--once` 会应用策略但**不**在退出时恢复，便于人工验证；随后可重启守护进程或等待
规则重新计算。

## 安装与运行

```bash
# 设备上（root）
./userspace/opd-sched/install.sh
systemctl status opd-sched
journalctl -u opd-sched -f

# 或手动
install -Dm755 opd-sched /usr/local/sbin/opd-sched
install -Dm644 opd_sched/*.py /usr/local/lib/opd-sched/opd_sched/
install -Dm644 sched.toml /etc/opd/sched.toml
install -Dm644 rootfs/overlay/etc/systemd/system/opd-sched.service \
    /etc/systemd/system/opd-sched.service
systemctl daemon-reload && systemctl enable --now opd-sched
```

systemd 单元使用 `Restart=on-failure`、`RestartPreventExitStatus=2`（配置错误不进入
重启风暴）、`ExecReload=kill -HUP`、`RuntimeDirectory=opd-sched`。

### 权限与降级

- root：cgroup cpuset 与 cpufreq 均可写。
- 非 root：cgroup 创建失败会回退到 `sched_setaffinity`（只能操作自己的进程）；频率
  写入 `EACCES` 时把对应 policy 标记为 degraded 并记录一次警告，继续运行。
- degraded 只是**限速**：该 policy 暂时跳过写入并指数退避（0.5 s 起，最长 60 s），
  之后的 reconcile 会继续重试；一旦写入成功自动清除 degraded。**退出时的
  `restore_all` 不受 degraded 或退避影响**，一定会尝试把原值写回，避免守护退出后
  CPU 频率被钉在规则值上（缺陷报告 §16.1）。

## 测试

```bash
cd userspace/opd-sched
python3 -m unittest discover -s tests -t . -v
# 或
pytest tests
```

覆盖：TOML 解析与行号错误、默认值/profile 继承、匹配优先级、CPU 列表/别名解析、
频率交集聚合、冲突钉值、频率表取整、频率恢复、外部改动不覆盖、proc connector
报文解析、nice/affinity 恢复。

### 主机侧白名单验证

在主机以普通用户运行 `--once`（cgroup 不可用，走 `sched_setaffinity`），只匹配
`cmdline = "target"` 的进程：

```text
matched {'matched': 1, 'managed': 1, 'duration_ms': 29}
target 832510 ('Cpus_allowed_list:\t0', '10')
other  832511 ('Cpus_allowed_list:\t0-15', '0')
```

命中规则的目标进程亲和性变为 CPU 0、nice 变为 10；未命中的同 comm 进程保持
`0-15` 与 nice 0，证明白名单隔离生效。

## 实机验证（OPD2407，Linux 7.3.4，root）

测试使用 `/tmp` 副本，未安装到 `/etc`。目标进程为两个
`python3 -c 'while True: pass' spinner-A|B`；规则分别要求 little 簇
1.0–1.5 GHz 与 1.2–1.4 GHz，并绑定 CPU 0-1。

初始状态：

```text
$ cat /sys/devices/system/cpu/cpufreq/policy0/scaling_{min,max}_freq
480000 2200000
```

守护进程运行后（两个规则同时活跃，取交集）：

```text
$ grep Cpus_allowed_list /proc/<A>/status
Cpus_allowed_list:  0-1
$ cat /proc/<A>/cgroup
0::/opd-sched/spinner-a
$ cat /sys/devices/system/cpu/cpufreq/policy0/scaling_{min,max}_freq
1200000 1400000
$ ps -o ni= -p <A>
5
$ ./opd-sched --status --config test.toml | ...
"event_source": "poll"
"policies": [("little", 1200000, 1400000, ["spinner-a", "spinner-b"]), ...]
```

结束 spinner-B（规则消失，聚合放宽到 A 的请求）：

```text
min=1000000 max=1500000
cgroups: /sys/fs/cgroup/opd-sched/spinner-a/
policies [('little', 1000000, 1500000, ['spinner-a']), ...]
```

修改配置中的 `cpus = "0-1"` 为 `"2-3"`（inotify 自动重载）以及手动 `SIGHUP`：

```text
INFO  reloading configuration /tmp/opd-sched-src/userspace/opd-sched/reload.toml
INFO  configuration reloaded (1 rules)
after config edit: Cpus_allowed_list: 2-3   freq=1000000/1500000
```

`SIGTERM` 停止守护进程后完全恢复：

```text
freq: min=480000 max=2200000
A affinity: Cpus_allowed_list: 0-7
A cgroup: 0::/user.slice/user-0.slice/session-216.scope
A nice: 0
cgroup root: ls: cannot access '/sys/fs/cgroup/opd-sched': No such file or directory
```

`--once` 前台一次：

```text
$ ./opd-sched --once --config reload.toml
mode once matched {'matched': 1, 'managed': 1, 'duration_ms': 54}
procs [(21195, '0-1', 'spinner')]
policies [('little', 1000000, 1500000), ('medium', 400000, 3200000), ('big', 400000, 3350000)]
```

注意：`mtk-cpufreq-hw` 的 `scaling_min_freq` / `scaling_max_freq` 读回存在约
100–200 ms 的异步滞后（写入已生效，但立即读取可能仍是旧值）。因此频率写入采用
“写入后轮询校验”，并以目标值记账；否则会出现状态误报和退出时不恢复的问题。

## 已知限制

- 本机内核未启用 proc connector 时只能 1 s 轮询，进程生命周期极短且恰好落在两次
  扫描之间的任务不会被接管。
- `name` 匹配基于 `comm`，内核会截断到 15 字节；长进程名请用 `exe`/`cmdline`。
- 频率/亲和性/优先级只有 root 能可靠修改；非 root 时按上文降级。
- 不在规则中的进程，以及规则不再命中后的恢复，均依赖记录的原始值；若进程在接管期间
  自行修改了同一属性，恢复会保留其新值并记录警告。
- 正常 `SIGTERM`/`SIGINT`/SIGHUP 重载与退出都会恢复；被 `SIGKILL` 或掉电时退出钩子
  不会执行，重启后守护进程会以当时的值作为新基线（README 与代码均不做持久化基线）。
