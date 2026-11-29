# OPD2407 (MT6897) CPU / GPU 频率表与调频、热管理现状

本文数值全部来自设备实读（只读命令）或标注行号的 DTS / 内核源码，未读到的值不写入。
机器可读版本见 [`docs/data/freq-tables.json`](data/freq-tables.json)（由本文同一份数据生成）。

| 项 | 值 | 来源 |
|---|---|---|
| 机型 | OnePlus Pad (OPD2407) | `cat /proc/device-tree/model` |
| compatible | `oneplus,opd2407` / `mediatek,mt6897` | `tr -d '\0' < /proc/device-tree/compatible` |
| 内核 | 7.3.4 | `uname -r` |
| 采集时间 | 2026-11-29T17:22:35+08:00 | `date -Is` |
| 采集方式 | `ssh -F /dev/null -o BatchMode=yes -i ~/.ssh/opd2407_ed25519 root@10.0.0.202 '<cmd>'`，全部只读 | — |

单位约定：cpufreq 的 `scaling_available_frequencies` / `cpuinfo_*_freq` 为 **kHz**；GPU devfreq 的 `available_frequencies` 为 **Hz**，devfreq 的 `cur/min/max_freq` 也是 **Hz**；`gpueb-status` 的 `*_khz` 为 kHz、`*_uv` 为 µV。本文表格统一用 MHz / mV 显示，JSON 统一用 Hz / µV。

---

## 1. CPU

### 1.1 三簇总览

| policy | CPUs (affected = related) | 簇 | DTS `capacity-dmips-mhz` | 实测 `cpu_capacity` | scaling_driver | governor | 频率范围 | LUT 条目 |
|---|---|---|---|---:|---|---|---|---:|
| policy0 | 0 1 2 3 | Cortex-A510 | 338 (`0x152`) | 220 | mtk-cpufreq-hw | schedutil | 480–2200 MHz | 18 |
| policy4 | 4 5 6 | Cortex-A715 | 1080 (`0x438`) | 1024 | mtk-cpufreq-hw | schedutil | 400–3200 MHz | 30 |
| policy7 | 7 | Cortex-A715 | 1024 (`0x400`) | 1016 | mtk-cpufreq-hw | schedutil | 400–3350 MHz | 31 |

来源：`/sys/devices/system/cpu/cpufreq/policy{0,4,7}/{affected_cpus,related_cpus,scaling_driver,scaling_governor,cpuinfo_min_freq,cpuinfo_max_freq,scaling_available_frequencies}`；
`/proc/device-tree/cpus/cpu@{0,100,200}/capacity-dmips-mhz`（对应 `kernel/dts/base/opd2407-r215.dts:140,180,210`，与 vendor `mt6897.dts:203-287` 的 338/1080/1024 一致）；
`/sys/devices/system/cpu/cpu{0,4,7}/cpu_capacity`。

补充实读值：三个 policy 的 `cpuinfo_transition_latency` 均为 `1000000` ns；`related_cpus` 与 `affected_cpus` 完全相同（无跨簇共享 policy，即 LUT 与 policy 一一对应）。

`cpu_capacity` 可由 DTS 值复算：`capacity = dmips × f_max / max(dmips × f_max) × 1024`，
分母为 cpu4 的 `1080 × 3200 MHz = 3 456 000`；cpu0 = `338 × 2200 / 3 456 000 × 1024 ≈ 220`，
cpu4 = 1024，cpu7 = `1024 × 3350 / 3 456 000 × 1024 ≈ 1016`，与实测逐项相同。注意后果：单核 A715（cpu7，3.35 GHz）算出的容量 1016 反而略低于 3×A715 簇（cpu4，1024），因为 DTS 给 mid 簇的 dmips 更高（1080 vs 1024）——EAS 负载均衡会因此把大核当次大核用，后续若做 EAS 校准需要重点看这一对。

### 1.2 policy0 — Cortex-A510，CPU 0-3（18 档）

| LUT 序号 | 频率 (MHz) | EM 功耗 (mW) | EM cost |
|---:|---:|---:|---:|
| 0 | 2200 | 228.6 | 10390 |
| 1 | 2100 | 211.5 | 10069 |
| 2 | 2000 | 194.9 | 9743 |
| 3 | 1900 | 178.8 | 9411 |
| 4 | 1800 | 161.0 | 8943 |
| 5 | 1700 | 146.3 | 8603 |
| 6 | 1600 | 131.9 | 8245 |
| 7 | 1500 | 118.5 | 7899 |
| 8 | 1400 | 105.7 | 7550 |
| 9 | 1300 | 95.2 | 7323 |
| 10 | 1200 | 85.1 | 7093 |
| 11 | 1100 | 73.9 | 6722 |
| 12 | 1000 | 64.9 | 6485 |
| 13 | 900 | 56.2 | 6245 |
| 14 | 800 | 48.0 | 6002 |
| 15 | 700 | 40.3 | 5756 |
| 16 | 600 | 32.4 | 5393 |
| 17 | 480 | 24.2 | 5036 |

来源：`cat /sys/devices/system/cpu/cpufreq/policy0/scaling_available_frequencies`（降序 18 项，2200000…480000 kHz）；
EM 列取自 `/sys/kernel/debug/energy_model/cpu0/ps:<kHz>/{power,cost}`（power 单位 µW，cost 为 debugfs 原值）。

### 1.3 policy4 — Cortex-A715，CPU 4-6（30 档）

| LUT 序号 | 频率 (MHz) | EM 功耗 (mW) | EM cost |
|---:|---:|---:|---:|
| 0 | 3200 | 1176.7 | 11491 |
| 1 | 3100 | 1105.8 | 11147 |
| 2 | 3000 | 1037.4 | 10806 |
| 3 | 2900 | 960.2 | 10346 |
| 4 | 2850 | 933.3 | 10233 |
| 5 | 2800 | 897.3 | 10014 |
| 6 | 2660 | 805.6 | 9466 |
| 7 | 2600 | 769.1 | 9244 |
| 8 | 2500 | 712.9 | 8911 |
| 9 | 2400 | 651.6 | 8484 |
| 10 | 2300 | 601.7 | 8174 |
| 11 | 2200 | 554.1 | 7870 |
| 12 | 2100 | 501.6 | 7463 |
| 13 | 2000 | 458.9 | 7169 |
| 14 | 1900 | 418.3 | 6879 |
| 15 | 1800 | 373.5 | 6483 |
| 16 | 1700 | 337.6 | 6205 |
| 17 | 1600 | 298.9 | 5838 |
| 18 | 1500 | 267.4 | 5571 |
| 19 | 1400 | 237.9 | 5310 |
| 20 | 1300 | 210.2 | 5054 |
| 21 | 1200 | 184.4 | 4803 |
| 22 | 1100 | 160.1 | 4547 |
| 23 | 1000 | 137.8 | 4307 |
| 24 | 900 | 117.3 | 4073 |
| 25 | 800 | 98.4 | 3844 |
| 26 | 700 | 81.1 | 3621 |
| 27 | 600 | 65.4 | 3404 |
| 28 | 500 | 51.1 | 3193 |
| 29 | 400 | 37.3 | 2914 |

来源：`cat /sys/devices/system/cpu/cpufreq/policy4/scaling_available_frequencies`；
EM 列取自 `/sys/kernel/debug/energy_model/cpu4/ps:<kHz>/{power,cost}`。
注意中段存在非 100 MHz 步进：`2660000`、`2850000` kHz。

### 1.4 policy7 — Cortex-A715，CPU 7（31 档）

| LUT 序号 | 频率 (MHz) | EM 功耗 (mW) | EM cost |
|---:|---:|---:|---:|
| 0 | 3350 | 1497.3 | 14737 |
| 1 | 3200 | 1349.8 | 13915 |
| 2 | 3100 | 1270.3 | 13513 |
| 3 | 3050 | 1225.3 | 13246 |
| 4 | 3000 | 1179.7 | 12978 |
| 5 | 2900 | 1093.2 | 12436 |
| 6 | 2800 | 1022.9 | 12048 |
| 7 | 2700 | 943.5 | 11534 |
| 8 | 2600 | 879.0 | 11154 |
| 9 | 2500 | 806.6 | 10641 |
| 10 | 2400 | 737.9 | 10150 |
| 11 | 2300 | 682.2 | 9786 |
| 12 | 2200 | 620.2 | 9297 |
| 13 | 2100 | 569.8 | 8959 |
| 14 | 2000 | 514.3 | 8486 |
| 15 | 1900 | 462.2 | 8023 |
| 16 | 1800 | 419.8 | 7703 |
| 17 | 1700 | 373.8 | 7258 |
| 18 | 1600 | 331.0 | 6823 |
| 19 | 1500 | 296.2 | 6523 |
| 20 | 1400 | 263.5 | 6215 |
| 21 | 1300 | 232.9 | 5911 |
| 22 | 1200 | 204.3 | 5629 |
| 23 | 1100 | 177.7 | 5337 |
| 24 | 1000 | 153.1 | 5051 |
| 25 | 900 | 130.3 | 4788 |
| 26 | 800 | 109.3 | 4515 |
| 27 | 700 | 90.0 | 4247 |
| 28 | 600 | 72.5 | 4007 |
| 29 | 500 | 56.7 | 3753 |
| 30 | 400 | 42.4 | 3504 |

来源：`cat /sys/devices/system/cpu/cpufreq/policy7/scaling_available_frequencies`；
EM 列取自 `/sys/kernel/debug/energy_model/cpu7/ps:<kHz>/{power,cost}`。
非 100 MHz 步进：`3050000`、`3350000` kHz。

### 1.5 频率表的来源：CSRAM 里的硬件 LUT

三张表都不是 DTS 写的，而是驱动在 probe 时从 SoC 的 CSRAM 频率 LUT 读出：

- `drivers/cpufreq/mediatek-cpufreq-hw.c:19-21`：`LUT_MAX_ENTRIES 32`、`LUT_FREQ GENMASK(11,0)`、`LUT_ROW_SIZE 0x4`。
- 同文件 `:186-216`（`mtk_cpu_create_freq_table`）：逐行 `readl_relaxed(base + i*4)`，`freq = FIELD_GET(LUT_FREQ, temp) * 1000`（kHz），**遇到与上一行相同的频率即停止**，`nr_opp = i`。
- 同文件 `:236`：用 `performance-domains` phandle + `#performance-domain-cells` 找到本 policy 对应的 domain，`:254-262` 用该 domain 的 MMIO 资源当 LUT 基址。

因此每张 LUT 的一行是 4 字节，低 12 bit 是频率（MHz），表长上限 32 行，驱动实际读到的行数 = 1.1 表中的 18/30/31。序号 0 是**最高**频。

对应寄存器（设备 DT 与 repo DTS 一致，`kernel/dts/base/opd2407-r215.dts:2627-2633`，`/proc/device-tree/performance-controller@11bc00/reg` 实读）：

| reg-name | 基址 | 长度 | 对应 policy | LUT 行数 |
|---|---|---|---:|---:|
| performance-domain0 | `0x11bc10` | `0x120` | policy0 (0-3) | 18 |
| performance-domain1 | `0x11bd30` | `0x120` | policy4 (4-6) | 30 |
| performance-domain2 | `0x11be50` | `0x120` | policy7 (7) | 31 |

CSRAM 基址是 `0x11bc00`，三段正好以 `0x120` 为步长；每段 `0x120 = 288` 字节可容纳 32 行 × 4 字节（128 字节），与 `LUT_MAX_ENTRIES` 自洽。

### 1.6 vendor DTS 的 cpuhvfs / performance-controller 与 `tbl-off` 的关系

vendor 参考：`arch/arm64/boot/dts/mediatek/mt6897.dts:1176-1202`（`cpuhvfs: cpuhvfs@114400`，compatible `mediatek,cpufreq-hybrid`）、`:5126-5135`（`performance-controller@11bc00`，compatible `mediatek,cpufreq-hw`）。

`tbl-off = <4>, <76>, <148>, <220>`（`mt6897.dts:1184`）。按 **32 位字索引**换算到 CSRAM 基址 `0x11bc00`：

| # | tbl-off（字） | 字节偏移 | CSRAM 地址 | 对应簇 | 设备 LUT 行数 |
|---:|---:|---:|---|---|---:|
| 0 | 4 | `0x010` | `0x11bc10` | L（policy0，A510 0-3） | 18 |
| 1 | 76 | `0x130` | `0x11bd30` | M（policy4，A715 4-6） | 30 |
| 2 | 148 | `0x250` | `0x11be50` | B（policy7，A715 7） | 31 |
| 3 | 220 | `0x370` | `0x11bf70` | CCI / DSU | 设备 DT 未暴露 |

前三个地址与 `performance-domain0/1/2` 的 reg 基址逐一相同，步长同为 `0x120`（72 字），第 4 张表落在 `0x11bf70`（`0x11be50 + 0x120`），对应 DSU/CCI（vendor 同一节点用 `proc4-supply` 描述 DSU，`:1197`；`eas-info` 的顺序注释也是 `L, M, B, CCI`，`:5140`）。

关于单位：若把 `tbl-off` 当字节偏移，会得到 `0x11bc04/0x11bc4c/0x11bc94/0x11bcdc`，既不等于三个 performance domain 的基址，且 72 字节的间距装不下 30/31 行的表；按字索引解释是唯一与寄存器布局自洽的读法（*vendor 的 `cpufreq-hybrid` 驱动源码不在参考树中，此结论由地址对齐推出，见第 5 节*）。

由此得到硬件 LUT 与 vendor SRAM 表的关系：**同一块 CSRAM、同一套 4 字节行格式**，vendor 用 `tbl-off` 定位 4 张表（含 DSU）并由 cpuhvfs 做 per-OPP 调压（`proc1..proc4` = `mt6319_6_vbuck3` / `mt6319_7_vbuck1` / `mt6319_6_vbuck4` / `mt6319_6_vbuck3`，`:1194-1197`）；本设备没有 `cpuhvfs` 节点（`/proc/device-tree` 下无 `cpuhvfs`，也无 `mediatek,cpufreq-hybrid` 设备），走的是主线 `mediatek,cpufreq-hw`，只使用前 3 张表的频率字段、**不读也不写**电压/ESRAM 部分。

### 1.7 EAS 与调压现状

设备侧（实读）：

- `/proc/config.gz`：`CONFIG_ENERGY_MODEL=y`、`CONFIG_CPU_FREQ_GOV_SCHEDUTIL=y`；未设 `CONFIG_MTK_EAS`、`CONFIG_MTK_CPUFREQ_SUGOV_EXT`（主线 EAS，不是 vendor EAS）。
- `/sys/kernel/debug/energy_model/{cpu0,cpu4,cpu7}` 存在，`cpus` 分别为 `0-3`、`4-6`、`7`，`flags = 0x1`，每个 OPP 一个 `ps:<kHz>` 目录，含 `power`（µW）与 `cost`——即 1.2–1.4 表里的两列。
- 这些功耗值来自硬件表：`mediatek-cpufreq-hw.c:96-120`（`mtk_cpufreq_get_cpu_power`）读 `REG_EM_POWER_TBL`（variant 表里偏移 `0x90`）`+ i*4`，i 为 LUT 行号。
- DTS 侧没有 `dynamic-power-coefficient`（`kernel/dts/base/opd2407-r215.dts:140-210` 只有 `capacity-dmips-mhz`），功耗模型完全依赖上面这张硬件表。

vendor 侧（参考）：

- `arch/arm64/configs/mgk_64_k61_defconfig:579,587`：`CONFIG_MTK_EAS=y`、`CONFIG_MTK_CPUFREQ_SUGOV_EXT=m`。
- `mt6897.dts:5137-5145`（`eas_info: eas-info`）：`csram-base = <0x0011bc00>`、`offs-thermal-limit = <0x1208 0x120c 0x1210 0x1214>`（L/M/B/CCI 的温控封顶寄存器）、`offs-cap = <0xfa0>`、`version = <600>`（EAS_6_1）。
- vendor EAS 的 capacity 表就是本设备 DT 沿用的 338/1080/1024；但 thermal-limit / cap 这些偏移依赖 cpuhvfs 的 CSRAM 布局，主线路径不读它们。

调压：vendor 的 CPU 电压由 cpuhvfs 通过 `proc1..proc4`（mt6319 buck）逐 OPP 设置；本设备 `/sys/kernel/debug/regulator` 里只有 `mt6363`（SPMI 0-04）、`mt6368`（0-05）、`mt6685`（0-09）以及 CPU SRAM LDO `vsram-cpu{l,m,b}`，**没有 mt6319 实例**。主线 `mediatek-cpufreq-hw` 只写 `REG_FREQ_PERF_STATE`（`:136-146`，`mtk_cpufreq_hw_target_index` 写 `0x88`），不做 per-OPP 调压，所以 CPU 电压路径目前不在内核手里（*推断，见第 5 节*）。这一点在后续接 LVTS/温控时很关键：降频不等于降压。

---

## 2. GPU

### 2.1 现状

| 项 | 值 | 来源 |
|---|---|---|
| devfreq 设备 | `13000000.gpu` | `/sys/class/devfreq/13000000.gpu/name` |
| 驱动 | panthor（DT `compatible = "arm,mali-valhall-csf"`） | `kernel/dts/base/opd2407-r215.dts:1443-1444` |
| governor | `simple_ondemand`（可选 `userspace simple_ondemand`） | `.../governor`、`.../available_governors` |
| 当前频率（快照） | 443000000 Hz | `.../cur_freq`（2026-11-29T17:27:32+08:00） |
| min / max | 443000000 / 1400000000 Hz | `.../min_freq`、`.../max_freq` |
| OPP 数 | 56 | `gpueb num_opps`、`available_frequencies` 条目数 |
| GPUEB magic | `0xbabadada` | `/sys/kernel/debug/opd-gpu/gpueb-status` |
| 当前 OPP 索引（快照） | `cur_oppidx 55`（`cur_freq_khz 443000`，`cur_volt_uv 537500`，`last_req_hz`/`last_set_hz` 均为 443000000） | 同上，同一时刻 |
| IPI 统计（快照） | `ipi_count 20554`，`ipi_errors 0` | 同上，同一时刻 |

2.1 的 `cur_freq` / `cur_oppidx` / `ipi_count` 是**同一时刻**（17:27:32）的一次快照：governor 为 `simple_ondemand`，空载时停在 443 MHz，有负载会升到 1400 MHz；两次读取之间 `cur_oppidx` 曾在 55 与 45（641 MHz / 562500 µV，与 2.3 表逐档一致）之间变化。2.3 的 56 档 OPP 表、`available_frequencies` 与 DT OPP 表是静态数据，多次读取不变。

### 2.2 56 档压缩索引

`gpueb-status` 的 `opp` 行是 **oppidx 0 = 1400 MHz（最快），oppidx 55 = 443 MHz（最慢）**，频率降序，电压以 6250 µV 为分辨率（825000 → 537500，个别相邻档同压，56 档实测值见 2.3）。

与之相反的排序出现在 `available_frequencies`：它以 `443000000` 开头、`1400000000` 结尾（升序），共 56 项，与 `gpueb-status` 的频率集合逐项相同（生成 JSON 时已断言 `sorted(available) == sorted(gpueb opp freq)`）。

**冷却状态**：`/sys/class/thermal/cooling_device0` 的 `max_state = 55 = 56 - 1`，`cur_state = 0`；devfreq cooling 的 state 0 = 不限制（最高频 1.4 GHz），state 55 = 最低档（443 MHz），数值上与本表的 oppidx 对齐（端点已核，逐档对应见第 5 节）。

### 2.3 56 档频率 / 电压表

| oppidx | 频率 (MHz) | 电压 (mV) | 电压 (µV) | cooling state |
|---:|---:|---:|---:|---:|
| 0 | 1400 | 825.0 | 825000 | 0 |
| 1 | 1383 | 818.8 | 818750 | 1 |
| 2 | 1367 | 812.5 | 812500 | 2 |
| 3 | 1351 | 812.5 | 812500 | 3 |
| 4 | 1335 | 806.2 | 806250 | 4 |
| 5 | 1319 | 800.0 | 800000 | 5 |
| 6 | 1303 | 793.8 | 793750 | 6 |
| 7 | 1287 | 787.5 | 787500 | 7 |
| 8 | 1271 | 787.5 | 787500 | 8 |
| 9 | 1255 | 781.2 | 781250 | 9 |
| 10 | 1238 | 775.0 | 775000 | 10 |
| 11 | 1222 | 768.8 | 768750 | 11 |
| 12 | 1206 | 768.8 | 768750 | 12 |
| 13 | 1190 | 762.5 | 762500 | 13 |
| 14 | 1174 | 756.2 | 756250 | 14 |
| 15 | 1158 | 750.0 | 750000 | 15 |
| 16 | 1142 | 750.0 | 750000 | 16 |
| 17 | 1126 | 743.8 | 743750 | 17 |
| 18 | 1110 | 737.5 | 737500 | 18 |
| 19 | 1093 | 731.2 | 731250 | 19 |
| 20 | 1077 | 725.0 | 725000 | 20 |
| 21 | 1061 | 725.0 | 725000 | 21 |
| 22 | 1045 | 718.8 | 718750 | 22 |
| 23 | 1029 | 712.5 | 712500 | 23 |
| 24 | 1013 | 706.2 | 706250 | 24 |
| 25 | 997 | 706.2 | 706250 | 25 |
| 26 | 981 | 700.0 | 700000 | 26 |
| 27 | 965 | 693.8 | 693750 | 27 |
| 28 | 948 | 687.5 | 687500 | 28 |
| 29 | 932 | 681.2 | 681250 | 29 |
| 30 | 916 | 681.2 | 681250 | 30 |
| 31 | 900 | 675.0 | 675000 | 31 |
| 32 | 884 | 668.8 | 668750 | 32 |
| 33 | 868 | 662.5 | 662500 | 33 |
| 34 | 852 | 662.5 | 662500 | 34 |
| 35 | 836 | 656.2 | 656250 | 35 |
| 36 | 820 | 650.0 | 650000 | 36 |
| 37 | 800 | 643.8 | 643750 | 37 |
| 38 | 780 | 637.5 | 637500 | 38 |
| 39 | 760 | 631.2 | 631250 | 39 |
| 40 | 740 | 625.0 | 625000 | 40 |
| 41 | 720 | 618.8 | 618750 | 41 |
| 42 | 701 | 612.5 | 612500 | 42 |
| 43 | 681 | 606.2 | 606250 | 43 |
| 44 | 661 | 600.0 | 600000 | 44 |
| 45 | 641 | 600.0 | 600000 | 45 |
| 46 | 621 | 593.8 | 593750 | 46 |
| 47 | 601 | 587.5 | 587500 | 47 |
| 48 | 582 | 581.2 | 581250 | 48 |
| 49 | 562 | 575.0 | 575000 | 49 |
| 50 | 542 | 568.8 | 568750 | 50 |
| 51 | 522 | 562.5 | 562500 | 51 |
| 52 | 502 | 556.2 | 556250 | 52 |
| 53 | 483 | 550.0 | 550000 | 53 |
| 54 | 463 | 543.8 | 543750 | 54 |
| 55 | 443 | 537.5 | 537500 | 55 |

来源：`/sys/kernel/debug/opd-gpu/gpueb-status`（`opp <idx> <freq_khz> <volt_uv>` 行，共 56 行，2026-11-29T17:22:35 采集并复核；
该 debugfs 由 `kernel/drivers/gpu/opd_gpu_pwr.c:325-341` 生成，频率/电压读自 GPUEB 共享内存，
`:74` `GF_OPP_ENTRY_SIZE 24`，`:241-246` 频率按 kHz、电压按 10 mV 换算）。
`available_frequencies` 为同一组频率的升序排列（`/sys/class/devfreq/13000000.gpu/available_frequencies`）。
表中 `cooling state` 列 = `oppidx`（推导，见 2.2 与第 5 节）。

### 2.4 与 DTS `opp-table-gpu` 核对

设备 DT（`/proc/device-tree/opp-table-gpu/opp-*`，56 个节点，逐字节实读）：

- `opp-hz` 与 2.3 表的频率**逐项相同**（节点名即频率，如 `opp-1400000000` … `opp-0443000000`）；
- 56 个 `opp-microvolt` 全部是 `0x000b71b0` = **750000 µV**，即固定值；
- `opp-0443000000` 带 `opp-suspend`。

repo DTS（`kernel/dts/base/opd2407-r215.dts`）：

- GPU 节点 `:1443-1453`：`compatible = "arm,mali-valhall-csf"`、`clocks = core/coregroup/stacks`、`mali-supply`、`operating-points-v2 = <0x1d>`；**没有 `#cooling-cells`**。
- `opp-table-gpu` `:2341-2625`：56 档、`opp-hz` 与设备 2.3 表频率逐项相同、`opp-microvolt = <0xb71b0>`（750000 µV）全档相同、最低档 `:2620-2624` 带 `opp-suspend`。与设备 DT 完全对应。

所以三处要区分开：

| 数据 | 频率/电压 | 角色 |
|---|---|---|
| DT `opp-table-gpu`（repo + 设备） | 56 档频率；统一 750 mv | 给 panthor/devfreq 建 OPP 表，750 mv 是 regulator 约束值，不是逐档电压 |
| `/sys/kernel/debug/opd-gpu/gpueb-status` | 56 档频率 + 825–537.5 mv 逐档电压 | GPUEB 固件实际使用的 OPP 表（2.3 表） |
| vendor `mt6897.dts:7675-7937` `opp-table0` | **65 档**，265–1400 MHz，电压 931.25–500 mv（6250 µV 分辨率） | 参考平台的表，与本设备的 56 档/电压不同，**不可直接搬用** |

vendor 的 GPU 节点（`mt6897.dts:7649` 起）`operating-points-v2 = <&gpu_mali_opp>`（`:7667`）、`#cooling-cells = <2>`（`:7668`），compatible 是 `"mediatek,mali","arm,mali-valhall"`（`:7649`），与设备用的 `arm,mali-valhall-csf` 不是同一代绑定。

---

## 3. 热管理现状（r221 已接入 LVTS）

> 本节数据来自 2026-11-29 的 r221 实机（当前从 `boot_b` 启动，`misc` slot=b，`uname -r` = 7.3.4）。传感器由 `lvts_thermal.ko` 提供，温区与 cooling-map 由 r221 DTB 描述。

### 3.1 温区与冷却设备

`/sys/class/thermal` 下共 31 个温区：30 个 LVTS + 1 个电池。

| 分类 | 数量 | zone 类型名 | `polling-delay` | 空闲/轻载读数 |
|---|---:|---|---:|---|
| CPU / DSU（MCU 域） | 16 | `cpu-medium-core4-1/2`、`cpu-medium-core5-1/2`、`cpu-little-core2`、`cpu-little-core3`、`cpu-medium-core6-1/2`、`cpu-dsu1`、`cpu-little-core0/1`、`cpu-dsu2`、`cpu-big-core7-1/2`、`cpu-dsu3/4` | 0（IRQ 265） | 33–41 °C |
| SoC / MD（AP 域） | 12 | `soc-top1..4`、`soc-bot1..4`、`md1..4` | 1000 ms（无 IRQ） | 33–41 °C |
| GPU | 2 | `gpu1`、`gpu2` | 0（IRQ 592） | 33–41 °C |
| 电池 | 1 | `mt6375-battery` | 原有轮询 | 25.0 °C |

冷却设备共 4 个，通过 DT 给 `cpu0`/`cpu4`/`cpu7` 与 `gpu@13000000` 补 `#cooling-cells` 后由主线框架注册：

| 设备 | 类型 | 说明 |
|---|---|---|
| `cooling_device0` | `cpufreq-cpu0` | policy0（CPU 0–3），18 档频率表 |
| `cooling_device1` | `cpufreq-cpu4` | policy4（CPU 4–6），30 档频率表 |
| `cooling_device2` | `cpufreq-cpu7` | policy7（CPU 7），31 档频率表 |
| `cooling_device3` | `devfreq-13000000.gpu` | GPU 56 档，`max_state=55`（state 0 = 1.4 GHz，55 = 443 MHz） |

### 3.2 trip 与 cooling 映射

30 个 LVTS 温区都带 119 °C critical trip（`hysteresis = 2000`）。其中 12 个 CPU 温区（little 4 / medium 6 / big 2）与 2 个 GPU 温区另有 75 / 85 / 95 °C 三档 passive trip 与 cooling-map，共 42 条 `cooling-device` 映射；4 个 DSU 温区与 12 个 SoC/MD 温区只有 critical。

| 温区组 | 温区 | cooling device | 75 / 85 / 95 °C 的 `cur_state` |
|---|---|---|---:|
| little | `cpu-little-core0/1/2/3` | `cooling_device0` | 2 / 7 / 12 |
| medium | `cpu-medium-core4-1/2`、`core5-1/2`、`core6-1/2` | `cooling_device1` | 6 / 13 / 20 |
| big | `cpu-big-core7-1/2` | `cooling_device2` | 7 / 14 / 21 |
| GPU | `gpu1`、`gpu2` | `cooling_device3` | 10 / 22 / 34 |
| DSU / SoC / MD | `cpu-dsu1..4`、`soc-top1..4`、`soc-bot1..4`、`md1..4` | — | 仅 critical，无 passive trip |

state 0 表示不节流，state 越大频率越低。DTB 没有给温区设置 `policy` 属性，因此使用 thermal 框架默认策略，按 trip 的 `cur_state` 直接写入对应 cooling device。

### 3.3 实测降频

- 把 `cpu-little-core0` 的 75 °C trip 临时改成 30 °C：`cooling_device0` 的 `cur_state` 变为 2，policy0 的 `scaling_max_freq` 落到 `2000000`（2.0 GHz，即 1.2 表中的第 3 档）；恢复 75 °C 后 `cur_state=0`、`scaling_max_freq=2200000`。
- 把 `cooling_device3` 的 `cur_state` 置为 10：`13000000.gpu` 的 devfreq `max_freq` 变为 `1238000000`；置回 0 后恢复 `1400000000`。
- 空闲与轻载下 30 个 LVTS 温区读数 33–41 °C、电池 25 °C；运行期间没有 `-EAGAIN`，也没有 oops。

### 3.4 GPU cooling 设备的来源与语义

- 注册点：`drivers/gpu/drm/panthor/panthor_devfreq.c:259` `devfreq_cooling_em_register(pdevfreq->devfreq, NULL)`。OPP 表没有 `opp-microwatt`，所以功耗模型为空（设备名因此是 `devfreq-13000000.gpu`，`max_state = 55`）。
- state 语义：OPP 表按频率降序建立，state 0 = 不节流（1.4 GHz），state 55 = 最低 OPP（443 MHz）；`max_state = 55 = 56 - 1`。
- r221 DTB 已给 `gpu@13000000` 补上 `#cooling-cells = <2>`，并由 `gpu1` / `gpu2` 的 75/85/95 °C cooling-map 引用（state 10/22/34，见 3.2），因此该设备现在已绑定到温区，`cur_state` 由 trip 驱动。

### 3.5 仍待完善

1. **频率表已接入**：CPU 三簇共 18/30/31 档、GPU 56 档，均已作为 cooling state 的来源；cdev0 的 state 2（2.0 GHz）与 cdev3 的 state 10（1.238 GHz）有实测对应，其余档位按框架的“state 越大频率越低”规则推定。
2. **CPU cooling 设备来自 DT**：给 `cpu0`/`cpu4`/`cpu7` 节点补 `#cooling-cells` 后，主线 `cpufreq_cooling` 才注册 `cpufreq-cpu0/4/7`；`max_state` 等于该 policy 的 OPP 档数。若改用 `power_allocator`，还需要为每个 policy 配置 `sustainable_power` 预算，当前 DTB 未设置 `policy` 属性。
3. **EM 已有可用功耗**：`/sys/kernel/debug/energy_model/{cpu0,cpu4,cpu7}` 提供每 OPP 的 `power`(µW) 与 `cost`，来自 `REG_EM_POWER_TBL`；GPU 的 EM 功耗为空（OPP 无 `opp-microwatt`），GPU IPA 接入前需要补功耗模型。
4. **没有风扇类冷却设备**：设备无风扇，`/sys/class/thermal` 下也没有 `pwm-fan`/`fan` 条目，散热完全依赖被动降频；`kernel/drivers/thermal-probe/opd_lvts_probe.c` 仍保留为只读寄存器探针，用于复核 LVTS 原始值，不参与生产加载。
5. **降频 ≠ 降压**：CPU 电压不经内核（无 mt6319 regulator、无 cpuhvfs），GPU 电压由 GPUEB 按 2.3 表自行设置；做热预算评估时不要假设线性电压缩放。

---

## 4. JSON 数据文件

`docs/data/freq-tables.json`，结构：

- `device`：机型、compatible、内核、采集时间。
- `cpu.clusters[]`：每个簇的 `policy` / `domain_index` / `core` / `affected_cpus` / `related_cpus` / `scaling_driver` / `scaling_governor` / `cpuinfo_min_hz` / `cpuinfo_max_hz` / `transition_latency_ns` / `lut_entries` / `opps[]`，`opps[]` 每项含 `index`、`freq_hz`、`em_power_uw`、`em_cost`。
- `gpu`：`devfreq`、`driver`、`governor`、`cur_hz`、`min_hz`、`max_hz`、`num_opps`、`index_semantics`、`gpueb_shared_status`（gpueb-status 的头部字段）、`available_frequencies_hz`（升序）、`opps[]`（`oppidx`、`freq_hz`、`volt_uv`、`cooling_state`）、`dts_opp_table`。
- `thermal`：`zones[]`、`cooling_devices[]`，为 2026-11-29 18:19 的 r221 实机快照（`status = implemented (r221)`），含 31 个温区、4 个 cooling device、每个温区的 trip 列表以及 `cdevN` 到 `cooling_deviceN` 的 trip/weight 绑定。
- 频率统一为 Hz、电压为 µV、功耗为 µW，便于脚本直接使用。

校验：`python3 -m json.tool docs/data/freq-tables.json > /dev/null`。

---

## 5. 未验证项与风险

1. **`tbl-off` 的单位**：按 32 位字索引解释（`0x11bc10/0x11bd30/0x11be50/0x11bf70`）与 performance domain 寄存器基址、`0x120` 步长、32 行上限三点自洽，但 vendor `cpufreq-hybrid` 驱动源码不在参考树中，未读到代码中 `tbl_off` 的实际用法。
2. **cooling state ↔ 频率逐档对应**：GPU 端点（0 = 1.4 GHz，55 = 443 MHz）与 state 10 = 1.238 GHz、CPU little 的 state 2 = 2.0 GHz 已实测；其余中间档未逐档写入核对，按“state 越大频率越低”的框架规则属推断。
3. **CPU 电压路径**：设备上没有 mt6319 regulator 设备、没有 cpuhvfs 节点，主线驱动不碰电压，因此推断 CPU 电压不由内核管理；未读 SPMI 原始寄存器确认 mt6319 是否被固件/引导链配置。
4. **DT 与 repo DTS 一致性**：只逐项比对 GPU OPP 表（频率 + 750000 µV）与 CPU capacity-dmips，其他节点未比对；设备 DTB 是否由该 DTS 编译而来未验证。
5. **GPU 电压差异**：vendor 表的 65 档/931.25 mV 与设备 56 档/825 mV 不一致，推测是平台/GPU bin 或固件版本差异，未取证。
6. **热策略与稳态**：温区未显式设置 `policy`（使用 thermal 框架默认策略），未验证 `power_allocator`；也没有做长时间满载的稳态温度与降频幅度测试，75/85/95 °C 三档 trip 是否合适需后续压测确认。

---

## 附：采集命令（原样）

```sh
# CPU
for p in 0 4 7; do
  for f in scaling_available_frequencies affected_cpus related_cpus \
           cpuinfo_max_freq cpuinfo_min_freq scaling_max_freq scaling_min_freq \
           scaling_governor scaling_driver cpuinfo_transition_latency; do
    echo "$f=$(cat /sys/devices/system/cpu/cpufreq/policy$p/$f)"
  done
done
cat /sys/devices/system/cpu/cpu{0,4,7}/cpu_capacity
od -An -tx1 /proc/device-tree/cpus/cpu@{0,100,200}/capacity-dmips-mhz

# EAS
for d in cpu0 cpu4 cpu7; do
  for p in /sys/kernel/debug/energy_model/$d/ps:*; do
    echo "${p##*ps:} $(cat $p/power) $(cat $p/cost)"
  done
done
cat /sys/kernel/debug/energy_model/{cpu0,cpu4,cpu7}/{cpus,flags,id}

# GPU
cat /sys/class/devfreq/13000000.gpu/{cur_freq,min_freq,max_freq,governor,available_governors}
cat /sys/class/devfreq/13000000.gpu/available_frequencies
cat /sys/kernel/debug/opd-gpu/gpueb-status
for d in /proc/device-tree/opp-table-gpu/opp-*; do
  echo "$(basename $d) $(od -An -tx1 $d/opp-hz) $(od -An -tx1 $d/opp-microvolt)"
done

# 热
for z in /sys/class/thermal/thermal_zone*; do echo "$z $(cat $z/type) $(cat $z/temp)"; done
for c in /sys/class/thermal/cooling_device*; do echo "$c $(cat $c/type) $(cat $c/max_state) $(cat $c/cur_state)"; done
zcat /proc/config.gz | grep -E "MTK_EAS|MTK_LVTS|ENERGY_MODEL|DEVFREQ_THERMAL|MTK_THERMAL"
```

参考源码路径：ksrc = `归档/工作区/ksrc/linux-7.3.4`，vendor = `归档/参考源码/kernel_modules_mt6897/kernel/kernel_device_modules-6.1`。
