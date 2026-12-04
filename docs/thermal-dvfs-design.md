# MT6897 / OPD2407 LVTS 热管理调研与设计

> **实现状态：已落地（r221）**
>
> - **内核补丁**：`kernel/patches/12-thermal-dvfs.patch` 只改 `drivers/thermal/mediatek/lvts_thermal.c`，为 MT6897 新增三域 data/ops、EDATA 校准（golden=57）与 v2 温度公式；模块 `lvts_thermal.ko`（`vermagic` 7.3.4）输出到 `output/modules/thermal/`。
> - **设备树**：r221 DTB（`opd2407-r221.dtb`）相对 r220 只增不改，加入 3 个 `lvts` 节点、`cpu0/4/7` 与 GPU 的 `#cooling-cells`、30 个 thermal-zone 与 42 条 cooling-device 映射；AP 的 12 个温区 1000 ms 轮询，其余走中断。
> - **服务**：`opd-thermal.service` 排在 `opd-gpu.service` 之后，先 `modprobe -r` 再 `modprobe`，解决 udev 早加载导致 GPU 域 `-EIO` 的问题。
> - **实测**：31 个温区（30 LVTS + 电池）全部注册，空闲/轻载 33–41 °C、电池 25 °C，无 `-EAGAIN`、无 oops；`cpu-little-core0` 的 75 °C trip 改 30 °C 时 `cooling_device0` 进入 state 2、policy0 上限 2.0 GHz；GPU `cooling_device3` state 10 时 devfreq 上限 1.238 GHz。
>
> 下文保留原始调研与设计推导，未按实现结果回改；与实现不一致处以上述段落和 [`docs/status.md`](status.md)、[`docs/freq-tables.md`](freq-tables.md) 为准。

本文只做调研与设计，不修改任何已有源码。目标是把 MT6897 的 LVTS 温度传感器接入 Linux 7.3.4 热框架，并为 `little / medium / big / GPU / SoC` 给出可执行的 trip、cooling-map 与验证路径。文中方案与 KernelThermal 当前在 `drivers/thermal/mediatek/lvts_thermal.c` 中的 mt6897 实现对齐（3 个域节点、EDATA 校准、golden=57）。

文中所有“实机”数据均来自 2026-11-29 对 OPD2407（`root@10.0.0.202`，Linux 7.3.4）的只读寄存器读取（`busybox devmem`）或现场 sysfs；没有向设备写入任何寄存器。

---

## 0. 结论摘要

1. **窗口顺序不是 enum 顺序**：vendor DTS 的 `reg` 顺序是
   `0x10315000 (AP) / 0x10316000 (MCU) / 0x19004000 (APU) / 0x13ff0000 (GPU)`，
   对应 IRQ `264 / 265 / 635 / 592`。实测 `0x10315000` 的 ID 为 `0x85`（全局 tc index 4，AP_CTRL0），`0x10316000` 的 ID 为 `0x81`（tc index 0，MCU_CTRL0）。
2. **启动链已经初始化过 LVTS**：AP/MCU/GPU 的 `CLKEN=1`、`TSSEL=0x13121110`、`CALSCALE=0x300`、`EDATA` 已填、`MSR` bit16 有效；主线上没有任何 mt6897 LVTS 驱动，故这些状态来自更早的 bootloader（XBL/LK，非本仓库 EDK2 UEFI 代码）。APU `0x19004000` 未上电（ID/CLKEN 均为 0）。
3. **公式不兼容主线 ops**：vendor v2 是 `temp = (a<<14)/raw + golden*500 - a`，`a` 由每传感器 `count_r` 算出；主线是 `raw*factor>>14 + golden*500 + offset`。前者对 `raw` 是倒数关系，后者是线性关系，不能用现有 `lvts_platform_ops` 表达，必须新增可选校准 ops。
4. **采用方案 A（扩展 mainline `lvts_thermal.c`，按域拆 3 个节点）**：MT6897 的 4 个窗口/9 个控制器拆成 MCU(`0x10316000`, 4 ctrl)、AP(`0x10315000`, 3 ctrl)、GPU(`0x13ff0000`, 1 ctrl) 三个兼容实例，每个实例仍是 1 reg/1 IRQ，正好复用 mainline probe 模型；APU 未上电，暂不建节点。只需新增 mt6897 data/ops、EDATA 校准和 v2 公式，不改 mainline 的多窗口支持，长期可上游。
5. **实机 golden 采用 57**：`0x11e80310` word0 原始值 `0x39033926`，按 32-bit 字节序交换后为 `0x26390339`，`cali_mode=0`、NT golden=`0x39=57`；HT 字段为 3（不可用）。按 57 计算，电池 25.0 °C 时全 SoC 28.6–30.2 °C，合理。`38` 是未交换解读的产物，不作为本机结论。
6. **CPU 频率表不在 DTS**：它由 bootloader 写入 CSRAM 的硬件 LUT 提供，主线 `mediatek-cpufreq-hw` 直接读 `0x11bc10/0x11bd30/0x11be50` 三个域；vendor `cpuhvfs` 使用同一片 CSRAM（基址 `0x11bc00`）和 `tbl-off` 视图。GPU 当前 DTS 启用 vendor 表的前 56 档（1.4 GHz–443 MHz），但把电压统一写成了 750 mV。

---

## 1. MT6897 LVTS 硬件与寄存器

### 1.1 窗口、域、控制器

vendor 数据 `mt6897_lvts_data` 定义 4 个域、9 个控制器（`soc_temp_lvts.c:4317-4348`）。vendor DTS 的 `reg` 顺序就是域下标顺序（`soc_temp_lvts.c:1198-1235`；`mt6897.dts:5426-5437`），但 enum 顺序是 AP=0、MCU=1、APU=2、GPU=3（`soc_temp_lvts.c:4004-4010`），控制器的 `domain_index` 因此分别是 1/0/2/3。

| DT reg 下标 | 物理基址 | 域 | 控制器 | 全局 tc index | 控制器内 offset | 期望 ID |
|---|---|---|---|---|---|---|
| 0 | `0x10315000` | AP | AP_CTRL0/1/2 | 4/5/6 | `0x000/0x100/0x200` | `0x85/0x86/0x87` |
| 1 | `0x10316000` | MCU | MCU_CTRL0/1/2/3 | 0/1/2/3 | `0x000/0x100/0x200/0x300` | `0x81/0x82/0x83/0x84` |
| 2 | `0x19004000` | APU | APU_CTRL0 | 7 | `0x000` | `0x88`（实测 0，未上电） |
| 3 | `0x13ff0000` | GPU | GPU_CTRL0 | 8 | `0x000` | `0x89` |

控制器到传感器的映射（`soc_temp_lvts.c:4179-4315`）：

| 控制器 | 传感器枚举 | 物理 index |
|---|---|---|
| MCU_CTRL0 | TS1_0..TS1_3 | 0–3 |
| MCU_CTRL1 | TS2_0..TS2_3 | 4–7 |
| MCU_CTRL2 | TS3_0..TS3_3 | 8–11 |
| MCU_CTRL3 | TS4_0..TS4_3 | 12–15 |
| AP_CTRL0 | TS5_0..TS5_3 | 16–19 |
| AP_CTRL1 | TS6_0..TS6_3 | 20–23 |
| AP_CTRL2 | TS7_0..TS7_3 | 24–27 |
| APU_CTRL0 | TS8_0..TS8_1 | 28–29 |
| GPU_CTRL0 | TS9_0..TS9_1 | 30–31 |

> 注意：`0x10315000 + 0x300` 不是 MCU_CTRL3，而是 AP 域不存在的第 4 个控制器；真正的 MCU_CTRL3 在 `0x10316300`。实机已确认后者 `id=0x84`、`EDATA0..3=0x3943/0x3946/0x3959/0x3947`、`MSR0..3` 有效。

### 1.2 IRQ

vendor DTS：`interrupts = <GIC_SPI 264 ...>, <GIC_SPI 265 ...>, <GIC_SPI 635 ...>, <GIC_SPI 592 ...>`，顺序与 reg 一致（`mt6897.dts:5430-5437`）。vendor 驱动按域申请 IRQ（`soc_temp_lvts.c:1426-1435`），但对 MT6897 有一个 workaround：`i == 0 && FEATURE_MT6897_SOC_LVTS_THERMAL_REBOOT_WA` 时跳过 domain 0 的 IRQ（`soc_temp_lvts.c:1427-1428`），也就是 **AP 的 IRQ 264 不申请**，只申请 265/635/592。设计上应保留这个 quirk：AP 域用轮询，避免 vendor 已知的热复位 WA 问题；或者先用轮询，后续实机确认后再打开 264。

### 1.3 控制器寄存器

vendor 头文件 `soc_temp_lvts.h`：

| 偏移 | 名称 | 说明 |
|---|---|---|
| `0x000` | `LVTSMONCTL0_0` | 使能 sensing point；bit9 = single sense，bit0–3 = sensor0–3 |
| `0x004` | `LVTSMONCTL1_0` | period unit（bit9:0）、group interval（bit29:20） |
| `0x008` | `LVTSMONCTL2_0` | filter interval（bit25:16）、sensor interval（bit9:0） |
| `0x00C` | `LVTSMONINT_0` | 中断使能 |
| `0x010` | `LVTSMONINTSTS_0` | 中断状态（W1C） |
| `0x024/0x028/0x02C` | `LVTSH2NTHRE/LVTSHTHRE/LVTSCTHRE` | hot-to-normal / hot / cold 阈值 |
| `0x030/0x034` | `LVTSOFFSETH/L` | 高/低 offset 阈值 |
| `0x038` | `LVTSMSRCTL0_0` | 每传感器 HW filter（bit0–2/3–5/6–8/9–11） |
| `0x03C` | `LVTSMSRCTL1_0` | immediate 模式控制 |
| `0x040` | `LVTSTSSEL_0` | sensing point 编号，固定 `0x13121110` |
| `0x048` | `LVTSCALSCALE_0` | ADC 取整，固定 `0x300` |
| `0x04C` | `LVTS_ID_0` | 低 8 位设备 ID；bit7 表示连接有效 |
| `0x050` | `LVTS_CONFIG_0` | device 访问命令/状态 |
| `0x054/0x058/0x05C/0x060` | `LVTSEDATA00..03` | 每传感器校准 count_r（16 位） |
| `0x06C` | `LVTSMSROFT` | MSR 常量偏移（MT6897 不使用） |
| `0x070..0x07C` | `LVTSATP0..3` | ATP 模式结果 |
| `0x090/0x094/0x098/0x09C` | `LVTSMSR0..3` | filtered 模式原始值；bit15:0 raw，bit16 valid |
| `0x0A0..0x0AC` | `LVTSIMMD0..3` | immediate 模式 |
| `0x0B0..0x0BC` | `LVTSRDATA0..3` | RCK 结果 |
| `0x0C0` | `LVTSPROTCTL` | 保护控制 |
| `0x0E4` | `LVTSCLKEN` | 控制器时钟使能 |
| 域基址 + `0xF04` | `THERMINTST` | 域级中断状态 |

来源：`soc_temp_lvts.h:315-410`（控制器寄存器）、`soc_temp_lvts.h:288-396`（设备寄存器与 MSR 位定义）。

### 1.4 设备寄存器与访问协议

LVTS 的“device”寄存器通过 `LVTS_CONFIG` 间接访问，`lvts_write_device()` 先写 `LVTS_CONFIG`，再轮询 `DEVICE_ACCESS_STARTUS`（bit24）清零，超时 200 us（`soc_temp_lvts.c:249-270`）。关键 device 寄存器：

| 偏移 | 名称 |
|---|---|
| `0x00–0x02` | `RG_TSFM_DATA_0..2` |
| `0x03–0x07` | `RG_TSFM_CTRL_0..4` |
| `0x08–0x0E` | `RG_TSV2F_CTRL_0..6` |
| `0x10–0x13` | `RG_TEMP_DATA_0..3` |
| `0x14–0x17` | `RG_RC_DATA_0..3` |
| `0x18–0x1B` | `RG_DIV_DATA_0..3` |
| `0x70–0x73` | `RG_TST_DATA_0..2` / `RG_TST_CTRL` |
| `0xFC/0xFD/0xFF` | `RG_DID_LVTS` / `RG_DID_REV` / `RG_TSFM_RST` |

来源：`soc_temp_lvts.h:250-313`。

命令字构造（`soc_temp_lvts.h:360-380`）：

- `DEVICE_WRITE = BIT31|BIT30|BIT24|BIT17|BIT16 = 0xC1030000`
- `DEVICE_READ = BIT31|BIT30|BIT24|BIT17 = 0xC1020000`
- `RESET_ALL_DEVICES = DEVICE_WRITE | 0xFF<<8 | 0xFF = 0xC103FFFF`
- `READ_BACK_DEVICE_ID = ... | 0xFC<<8 | 0x55 = 0xC502FC55`
- `READ_DEVICE_REG(reg) = DEVICE_READ | reg<<8`

### 1.5 vendor 初始化序列

`mt6897_lvts_data` 选用的回调（`soc_temp_lvts.c:4317-4348`）：

```
device_identification = device_identification_v2
efuse_to_cal_data     = mt6897_efuse_to_cal_data
device_enable_and_init= device_enable_and_init_v6
device_enable_auto_rck= device_enable_auto_rck_v4
device_read_count_rc_n= device_read_count_rc_n_v6
set_cal_data          = set_calibration_data_v4
init_controller       = init_controller_v5
lvts_temp_to_raw      = lvts_temp_to_raw_v2
lvts_raw_to_temp      = lvts_raw_to_temp_v2
check_cal_data        = mt6897_check_cal_data
update_coef_data      = update_coef_data_v1
```

**(a) 设备识别**（`soc_temp_lvts.c:3607-3640`）：

1. `writel(1, LVTSCLKEN_0 + base)`；
2. `lvts_write_device(RESET_ALL_DEVICES)`；
3. `lvts_write_device(READ_BACK_DEVICE_ID | 0x55)`；
4. 读 `LVTS_ID_0 & 0xFF`，期望 `0x81 + i`（i 为全局 tc index）。

这一步会 **reset 所有 device**。实机 bootloader 已初始化，生产驱动不应在 probe 时无条件执行；否则会干扰 MCU/GPU 正在使用的 LVTS。

**(b) v6 模拟前端初始化**（`device_enable_and_init_v6`，`soc_temp_lvts.c:3390-3405`）：

对每个控制器依次写：

| 命令 | 值 | 作用 |
|---|---|---|
| `STOP_COUNTING_V4` | `0xC1030300` | 停止计数 |
| `SET_RG_TSFM_LPDLY_V4` | `0xC10307A6` | loop delay |
| `SET_COUNTING_WINDOW_20US1_V4` | `0xC1030500` | 计数窗口 |
| `SET_COUNTING_WINDOW_47US2` | `0xC1030447` | 计数窗口 |
| `TSV2F_CHOP_CKSEL_AND_TSV2F_EN_V6_1` | `0xC1030A30` | chop/使能 |
| `TSV2F_CHOP_CKSEL_AND_TSV2F_EN_V6_2` | `0xC1030B03` | chop/使能 |
| `TSBG_DEM_CKSEL_X_TSBG_CHOP_EN_V6` | `0xC1030CFF` | bandgap/chop |
| `SET_TS_RSV_V6` | `0xC1030995` | TS 保留位 |
| `SET_TS_CHOP_CTRL_V6` | `0xC10308F1` | TS chop 控制 |

最后 `counting_window_us = 20`。宏定义见 `soc_temp_lvts.c:3373-3388`、`soc_temp_lvts.c:1591-1609`、`soc_temp_lvts.c:2775`。

**(c) 控制器初始化**（`init_controller_v5`，`soc_temp_lvts.c:1933-1948`）：

1. `SET_DEVICE_SINGLE_MODE_V5 = 0xC10306F8`；
2. `writel(0x13121110, LVTSTSSEL_0)`；
3. `writel(0x300, LVTSCALSCALE_0)`；
4. `set_polling_speed()` 写 `LVTSMONCTL1/2`；
5. `set_hw_filter()` 写 `LVTSMSRCTL0`。

**(d) 校准值写入**（`set_calibration_data_v4`，`soc_temp_lvts.c:1890-1914`）：对每个有效传感器把 `count_r[s_index]` 写到 `LVTSEDATA00 + 4*j`。注意写的是 `count_r`，不是 `count_rc`。

**(e) auto RCK**：`device_enable_auto_rck_v4` 对每个控制器写 `SET_LVTS_AUTO_RCK_V4`（`0xC1030E01`，`RG_TSV2F_CTRL_6`）；MT6897 的 `FEATURE_DEVICE_AUTO_RCK` 已置位（`soc_temp_lvts.c:4340-4341`）。

**(f) RCK 测量**：`device_read_count_rc_n_v6` 只在 `init_done == false` 时做完整测量（`soc_temp_lvts.c:3409-3423`），逐传感器选择、kick、读 `LVTS_CONFIG` 返回的 24 位 RC 值，计算 `count_rc_delta`，并在偏差 > 1061‰ 时标记 refine；最后把 `count_rc_now * count_r >> 14` 存到 `efuse_data`（`soc_temp_lvts.c:3440-3520`）。生产驱动可以跳过这一步，因为温度公式不用 `count_rc`。

### 1.6 polling / filter 设置

`SET_TC_SPEED_IN_US(pu, gd, fd, sd)` 的换算（`soc_temp_lvts.h:39-44`，`CLOCK_26MHZ_CYCLE_NS=38`）：

```
period_unit          = (pu*1000) / (256*38)
group_interval_delay = gd / pu
filter_interval_delay= fd / pu
sensor_interval_delay= sd / pu
```

`set_polling_speed()` 把 group 放 `MONCTL1[29:20]`、period 放 `MONCTL1[9:0]`，filter 放 `MONCTL2[25:16]`、sensor 放 `MONCTL2[9:0]`（`soc_temp_lvts.c:708-747`）。`set_hw_filter()` 把同一个 3 位 filter 值复制到 4 个传感器字段（`soc_temp_lvts.c:749-768`）。

vendor 为 MT6897 设的值（`soc_temp_lvts.c:4179-4315`，整数除法后）：

| 控制器 | 参数 (pu,gd,fd,sd) | period | group | filter | sensor | hw_filter |
|---|---|---|---|---|---|---|
| MCU0 | 10,1440,10,10 | 1 | 144 | 1 | 1 | 0 (`FILTER_1`) |
| MCU1 | 10,2460,10,10 | 1 | 246 | 1 | 1 | 0 |
| MCU2 | 10,2460,10,10 | 1 | 246 | 1 | 1 | 0 |
| MCU3 | 10,10,10,10 | 1 | 1 | 1 | 1 | 0 |
| AP0 | 30,180,90,90 | 3 | 6 | 3 | 3 | 0 |
| AP1 | 10,860,30,40 | 1 | 86 | 3 | 4 | 0 |
| AP2 | 253,60720,759,60720 | 26 | 240 | 3 | 240 | 0 |
| APU0 | 10,860,30,40 | 1 | 86 | 3 | 4 | 0 |
| GPU0 | 253,60720,759,60720 | 26 | 240 | 3 | 240 | 0 |

实机 bootloader 留下的值与 vendor 内核值 **不完全一致**：

- AP 三个控制器：`MONCTL1=0x3FF00001`（group=1023，period=1），`MONCTL2=0x0001020F`（filter=1，sensor=527）。
- MCU0/1：`MONCTL1=0x0F600001`（group=246，period=1），`MONCTL2=0x00010001`（filter=1，sensor=1）。
- MCU2：`MONCTL1=0x0FF00001`（group=255，period=1）。
- MCU3：`MONCTL1=0x00100001`（group=1，period=1）。
- GPU：`MONCTL1=0x3FF00001`，`MONCTL2=0x00010001`。
- 所有 `MSRCTL0=0`，即单样本；与 `LVTS_FILTER_1` 一致。

结论：bootloader 使用了一套更保守的轮询参数，但滤波仍是单样本。只读探针不需要改这些；正式驱动若要复现 vendor，应在 probe 时写 vendor 表，但必须先确认不会影响 MCU 侧。

### 1.7 LK/UEFI 是否已经初始化

**是。** 实机只读证据（无任何内核 LVTS 驱动、无 DTS 节点）：

| 检查项 | AP `0x10315000` | MCU `0x10316000` | GPU `0x13ff0000` | APU `0x19004000` |
|---|---|---|---|---|
| `LVTS_ID` | `0x85/0x86/0x87` | `0x81/0x82/0x83/0x84` | `0x89` | `0x00` |
| `CLKEN (0xE4)` | 1 | 1 | 1 | 0 |
| `MONCTL0` | `0x20F` | `0x20F` | `0x203` | 0 |
| `TSSEL` | `0x13121110` | `0x13121110` | `0x13121110` | 0 |
| `CALSCALE` | `0x300` | `0x300` | `0x300` | 0 |
| `EDATA0..3` | 非零 | 非零 | 非零 | 0 |
| `MSR` bit16 | 有效 | 有效 | 有效 | 0 |

`MONCTL0=0x20F` 正好等于 `BIT(9)|0xF`，即“single sense + 使能 4 个 sensor”；`0x203` 是 2 个 sensor。这与 `init_controller_v5`/sensor enable 的结果一致。本仓库 `firmware/degasPkg` 中没有 LVTS 代码（只有 SMBIOS 的 `ThermalState` 字段），因此初始化应来自 UEFI 之前的 XBL/LK 阶段；这一点属于推断，需 bootloader 源码确认。

**对设计的含义：**

- 只读探针可以直接读 `MSR0..3`，不需要 init。
- 正式驱动 probe 时不要执行 `device_identification_v2` 的 `RESET_ALL_DEVICES`，也不要在 APU 未上电时强行写 `CLKEN`。
- 如果将来 suspend/resume 会丢失 LVTS 状态，才需要在 resume 中重放 v6/v5 序列；当前 vendor suspend 是 no-op（`soc_temp_lvts.c:1570-1600` 附近的 `lvts_suspend_noirq`）。

### 1.8 主线 mt8196 对照

主线 `mt8196_lvts_mcu_data` / `mt8196_lvts_ap_data` 没有 `.init_cmd`、`.conn_cmd` 字段（`lvts_thermal.c:2163-2185`），因此 `lvts_ctrl_connect()`/`lvts_ctrl_initialize()` 不写任何 device 寄存器（`lvts_thermal.c:1108-1142`），完全依赖固件留下的状态。MT6897 的实机状态也允许这种“零 init”路径；但 MT6897 的温度公式和校准与 mt8196 不同，不能直接复用 mt8196 的 data/ops。

---

## 2. efuse 校准数据

### 2.1 devinfo 物理布局

vendor `mt6897.dts` 的 devinfo 节点在 `0x11e80000`（`mt6897.dts:1931`），LVTS 使用 4 个 nvmem cell：

| cell | devinfo 内偏移 | 长度 | word 数 | 逻辑 word 范围 |
|---|---|---|---|---|
| `e_data1` | `0x310` | `0x38` | 14 | 0–13 |
| `e_data2` | `0x2d4` | `0x28` | 10 | 14–23 |
| `e_data3` | `0x364` | `0x04` | 1 | 24 |
| `e_data4` | `0x2fc` | `0x10` | 4 | 25–28 |

来源：`mt6897.dts:1966-1980`；`num_efuse_addr=29`、`num_efuse_block=4`（`soc_temp_lvts.c:4342-4343`）。vendor `get_calibration_data()` 按 `e_data1..e_data4` 的名字顺序读 cell 并拼接成 29 个 u32（`soc_temp_lvts.c:1133-1175`），所以“逻辑 word 序号”不等于 devinfo 物理地址顺序：`e_data2` 在 `0x2d4`，`e_data4` 在 `0x2fc`，`e_data1` 在 `0x310`，`e_data3` 在 `0x364`。

总长度：`0x38 + 0x28 + 0x04 + 0x10 = 0x74 = 116` 字节 = 29 个 u32。

### 2.2 每传感器 count_r 的 word/byte 偏移

vendor `mt6897_efuse_to_cal_data()`（`soc_temp_lvts.c:4060-4130`）的完整映射如下。byte offset 是相对 29-word 逻辑流的偏移（word * 4）；物理地址见 2.1 的换算。

| 逻辑 word | byte 范围 | 字段 |
|---|---|---|
| 0 | `0x00–0x03` | `cali_mode=bit31`，`golden_temp_ht=bits15:8`，`golden_temp=bits7:0` |
| 1 | `0x04–0x07` | TS1_0 `[31:16]`，TS1_1 `[15:0]` |
| 2 | `0x08–0x0B` | TS1_2 `[31:16]`，TS1_3 `[15:0]` |
| 3 | `0x0C–0x0F` | TS2_0 `[31:16]`，TS2_1 `[15:0]` |
| 4 | `0x10–0x13` | TS2_2 `[31:16]`，TS2_3 `[15:0]` |
| 5 | `0x14–0x17` | TS3_0 `[31:16]`，TS3_1 `[15:0]` |
| 6 | `0x18–0x1B` | TS3_2 `[31:16]`，TS3_3 `[15:0]` |
| 7 | `0x1C–0x1F` | TS4_0 `[31:16]`，TS4_1 `[15:0]` |
| 8 | `0x20–0x23` | TS4_2 `[31:16]`，TS4_3 `[15:0]` |
| 9 | `0x24–0x27` | TS5_0 `[31:16]`，TS5_1 `[15:0]` |
| 10 | `0x28–0x2B` | TS5_2 `[31:16]`，TS5_3 `[15:0]` |
| 11 | `0x2C–0x2F` | TS6_0 `[31:16]`，TS6_1 `[15:0]` |
| 12 | `0x30–0x33` | TS6_2 `[31:16]`，TS6_3 `[15:0]` |
| 13 | `0x34–0x37` | TS7_0 `[31:16]`，TS7_1 `[15:0]` |
| 14 | `0x38–0x3B` | TS7_2 `[31:16]`，TS7_3 `[15:0]` |
| 15 | `0x3C–0x3F` | 未使用 |
| 16 | `0x40–0x43` | 未使用 |
| 17 | `0x44–0x47` | TS8_0 `[31:16]`，TS8_1 `[15:0]` |
| 18 | `0x48–0x4B` | TS9_0 `[31:16]`，TS9_1 `[15:0]` |
| 19 | `0x4C–0x4F` | count_rc MCU0 `[23:0]` |
| 20 | `0x50–0x53` | count_rc MCU1 `[23:0]` |
| 21 | `0x54–0x57` | count_rc MCU2 `[23:0]` |
| 22 | `0x58–0x5B` | count_rc MCU3 `[23:0]` |
| 23 | `0x5C–0x5F` | count_rc AP0 `[23:0]` |
| 24 | `0x60–0x63` | count_rc AP1 `[23:0]` |
| 25 | `0x64–0x67` | count_rc AP2 `[23:0]` |
| 26 | `0x68–0x6B` | 未使用 |
| 27 | `0x6C–0x6F` | count_rc APU0 `[23:0]` |
| 28 | `0x70–0x73` | count_rc GPU0 `[23:0]` |

每个 16 位 count_r 在 word 中的位置：

- `[31:16]`：低字节在 word byte+2，高字节在 byte+3；例如 word1 的 TS1_0 在逻辑 byte `0x06/0x07`。
- `[15:0]`：低字节在 byte+0，高字节在 byte+1；例如 word1 的 TS1_1 在 `0x04/0x05`。

### 2.3 golden_temp / HT / cali_mode

vendor 位域（`soc_temp_lvts.c:4066-4068`）：

- `cali_mode = GET_CAL_DATA_BIT(0, 31)`：0 = 只用 NT 校准，1 = MCU 的 HT 控制器可切到 HT 校准。
- `golden_temp_ht = GET_CAL_DATA_BITMASK(0, 15, 8)`：HT golden，单位 °C。
- `golden_temp = GET_CAL_DATA_BITMASK(0, 7, 0)`：NT golden，单位 °C。

vendor 先让所有控制器用 NT golden（`soc_temp_lvts.c:4071-4072`）；若 `cali_mode == 1`，则把 `coeff.cali_mode == CALI_HT` 的控制器改成 HT golden（`soc_temp_lvts.c:4074-4078`）。MT6897 的 MCU0–3 是 `CALI_HT`，AP/APU/GPU 是 `CALI_NT`（`soc_temp_lvts.c:4179-4315`）。但 **HT 常量只在 `cali_mode==1 && 控制器为 CALI_HT` 时使用**；`update_coef_data_v1()` 的条件是 `tc[i].coeff.cali_mode == CALI_HT && cal_data->cali_mode == 1`（`soc_temp_lvts.c:3766-3777`）。本机 `cali_mode=0`，所以 MCU 也用 NT 常量。

默认值（efuse 全 0 时）：NT golden 60、HT golden 170、默认 count_r 14698、默认 count_rc 13349（`soc_temp_lvts.c:4344-4349`）。`mt6897_check_cal_data()` 用 golden/count_r/count_rc 是否全 0 判断“未校准”，全 0 时套默认值（`soc_temp_lvts.c:4132-4177`）。

### 2.4 count_rc 的用途

`count_rc` 是每个控制器（不是每个传感器）的 RC 校准参考值，24 位。它 **不进入温度公式**，用途是：

1. `check_cal_data` 判断 efuse 是否全 0（`soc_temp_lvts.c:4146-4155`）。
2. `device_read_count_rc_n_v6` 测量当前 RC 值 `count_rc_now`，与 efuse `count_rc[i]` 比较；偏差超过 1061‰ 时标记该传感器需要 refine，并把 `count_rc_now * count_r >> 14` 作为将来写回 efuse 的候选值（`soc_temp_lvts.c:3440-3520`）。
3. 调试日志 `[COUNT_RC_NOW]`（`soc_temp_lvts.c:3522-3530`）。

`set_calibration_data_v4` 写硬件的是 `count_r`，不是 `count_rc`（`soc_temp_lvts.c:1905-1912`）。因此若走 EDATA 路径，count_rc 可以完全不解析。

### 2.5 当前设备 DTB 没有 efuse 节点

实机 `/proc/device-tree/soc@0/` 下没有 `efuse@11e80000`，也没有 `lvts`/`thermal-zones`（只读 `ls` 确认）。当前 `kernel/dts/base/opd2407-r215.dts` 也没有 `efuse@`、`lvts@`、`thermal-zones` 节点（全文 grep 无匹配）。这意味着：

- 不能依赖 `nvmem-cells` 读校准；主线 `lvts_calibration_read()` 在没有 cell 时 `calib` 为 NULL、`calib_len=0`，随后 `lvts_golden_temp_init()` 会解引用空指针（`lvts_thermal.c:890-938`）。上主线前必须先补 efuse 节点。
- 当前可用的校准值是 bootloader 已经写入的 `EDATA0..3`。这也是推荐“EDATA 作为 count_r”的直接原因。

### 2.6 主线 `cal_offsets/golden_temp/msr_offset` 能否直接表达

**count_r：可以。** 主线 `lvts_sensor_data.cal_offsets[]` 最多 3 个字节偏移，`lvts_decode_sensor_calibration()` 按 `efuse[offset0] | efuse[offset1]<<8` 拼 16 位（`lvts_thermal.c:718-737`）。取 `[31:16]` 时用 `{4w+2, 4w+3}`，取 `[15:0]` 时用 `{4w, 4w+1}`；`num_cal_offsets=2` 即可。`lvts_ctrl_calibrate()` 会把 `calibration[i]` 写到 `LVTS_EDATA00+4*i`（`lvts_thermal.c:1146-1175`），与 vendor 写 EDATA 的行为一致。

**golden/HT/cali_mode：不能。** 主线只有一个 `gt_calib_bit_offset`，只取一个 8 位 golden（`lvts_thermal.c:920-938`），没有 HT golden、没有 `cali_mode` bit31、没有“MCU 用 HT、AP 用 NT”的控制器属性。`golden_temp_offset` 还是全局变量（`lvts_thermal.c:111-112`），无法按控制器切换。

**msr_offset：不适用。** 主线把 `msr_offset` 写到 `LVTS_MSROFT (0x06C)`（`lvts_thermal.c:1166-1175`）；MT6897 vendor 不使用 MSROFT（`mt6897_lvts_data` 没有该字段，`soc_temp_lvts.c:4317-4348`），应保持 0。

**默认校准：** 主线 `def_calibration` 是单值；MT6897 的默认 count_r 是 14698（`soc_temp_lvts.c:4346`），可设为 14698。但默认 golden 60/170 与实机 57 不同，仍需新增字段。

### 2.7 最小扩展点（mainline 方案 A 的实际实现）

当前 `lvts_thermal.c` 已经按下面的方式扩展（`skip_efuse` 路径）：

1. `struct lvts_platform_ops` 增加两个可选回调（`lvts_thermal.c:144-152`）：
   ```c
   int (*calibrated_raw_to_temp)(u32 raw_temp, u32 calibration);
   u32 (*calibrated_temp_to_raw)(int temperature, u32 calibration);
   ```
2. `struct lvts_data` 增加（`lvts_thermal.c:157-171`）：
   ```c
   bool skip_efuse;            /* MT6897: 不读 efuse，使用 EDATA */
   bool preserve_monctl;       /* 保留 bootloader 的 MONCTL 设置 */
   bool accept_raw_on_timeout; /* valid bit 暂未置位时仍接受合理 raw */
   int default_golden_temp;    /* MT6897: 57 */
   ```
3. `lvts_ctrl_calibrate()`（`lvts_thermal.c:1240-1290`）：`skip_efuse` 时从 `LVTSEDATA00..03` 读 count_r，0 时回退 `def_calibration=14698`，**不写 EDATA**。
4. `lvts_get_temp()`（`lvts_thermal.c:366-465`）和 `lvts_set_trips()`：优先调用 `calibrated_*`，把 `calibration[id]` 传进去；旧 ops 保留给其他 SoC。
5. `lvts_domain_init()`（`lvts_thermal.c:1030-1060`）：`skip_efuse` 时不做 `lvts_calibration_read()`/`lvts_golden_temp_init()`，直接用 `default_golden_temp` 设置 `golden_temp` 和 `golden_temp_offset`。
6. `.mode = LVTS_MSR_FILTERED_MODE` 写在三个 `mt6897_lvts_*_data_ctrl[]` 里，读 `0x90+4*j`。
7. `lvts_probe()` 用 `devm_clk_get_optional_enabled()`、`platform_get_irq_optional()`；AP 节点没有 IRQ 时只轮询（`lvts_thermal.c:1567-1640`）。
8. `lvts_remove()` 对 `skip_efuse` 的控制器**不 disable CLKEN**，保持 bootloader 状态（`lvts_thermal.c:1649-1668`）。

这套实现不需要 HT 字段：本机 `cali_mode=0`，所有控制器（包括 MCU）都用 NT 常量；vendor 的 HT 分支只作为参考保留。

### 2.8 实机 efuse / EDATA 观测

只读读取（`0x11e80000 + 偏移`）：

- `0x11e80310`（`e_data1` word0）= `0x39033926`。
- 按 vendor 逻辑直接取 `bits7:0` 得 NT=38、`bits15:8` 得 HT=57；按 32-bit bswap 后为 `0x26390339`，得 NT=57、HT=3。
- 本机采用 **NT golden=57、cali_mode=0**；HT 字段 3 不可用，`cali_mode=0` 时 MCU 也走 NT 常量。是否应对所有 OPD2407 都做 bswap，需要更多样机/efuse 文档确认。

bootloader 已经写入各控制器 `EDATA0..3`（16 位 count_r）：

| 控制器 | EDATA0 | EDATA1 | EDATA2 | EDATA3 |
|---|---:|---:|---:|---:|
| AP0 (TS5) | `0x3989` | `0x3985` | `0x393C` | `0x394B` |
| AP1 (TS6) | `0x38BB` | `0x3934` | `0x38D2` | `0x3893` |
| AP2 (TS7) | `0x3926` | `0x3927` | `0x3915` | `0x38E5` |
| MCU0 (TS1) | `0x38E6` | `0x3909` | `0x3933` | `0x3937` |
| MCU1 (TS2) | `0x399A` | `0x398F` | `0x395E` | `0x393F` |
| MCU2 (TS3) | `0x392E` | `0x38F3` | `0x38E9` | `0x38DC` |
| MCU3 (TS4) | `0x3943` | `0x3946` | `0x3959` | `0x3947` |
| GPU0 (TS9) | `0x3903` | `0x3926` | 0 | 0 |
| APU0 (TS8) | 0 | 0 | 0 | 0（未上电） |

这些 EDATA 值与 vendor efuse 逻辑序解出的 count_r 并非逐项一致（例如按 vendor word1 会得到一半为 0 的 count_r）。因此正式驱动采用 **“EDATA 优先，0 时回退 14698”**；efuse 解析只作为交叉校验，不作为唯一来源。这样也不依赖当前 DTB 缺失的 efuse 节点。

---

## 3. 温度公式

### 3.1 vendor v2

`update_coef_data_v1()` 先算每传感器 `a`（`soc_temp_lvts.c:3757-3779`）：

```
NT: a = 55720 + 280000 * count_r / 14698
      = 280000 * count_r / 14698 - 55720
HT: a = 109280 + 170000 * count_r / 18302
      = 279280 * count_r / 18302 - 109280
```

常数来自 `soc_temp_lvts.c:3383-3389`：

```
COF_A_T_SLP_GLD_V6      = 224280
COF_A_COUNT_R_GLD_V6    = 14698
COF_A_CONST_OFS_V6      = 280000
COF_A_OFS_V6            = 224280-280000 = -55720
COF_A_T_SLP_GLD_HT_V6   = 279280
COF_A_COUNT_R_GLD_HT_V6 = 18302
COF_A_CONST_OFS_HT_V6   = 170000
COF_A_OFS_HT_V6         = 279280-170000 = 109280
```

温度公式 `lvts_raw_to_temp_v2()`（`soc_temp_lvts.c:122-133`）：

```
temp = (a << 14) / raw + golden * 500 - a      // 单位 mC
```

反函数 `lvts_temp_to_raw_v2()`（`soc_temp_lvts.c:135-145`）：

```
raw = (a << 14) / (temp - golden*500 + a)
```

选择规则（`soc_temp_lvts.c:3766-3777` 与 `soc_temp_lvts.c:4071-4078`）：

```
if (ctrl->cali_mode == CALI_HT && efuse_cali_mode == 1)
    a = a_ht; golden = golden_ht;
else
    a = a_nt; golden = golden_nt;
```

`a` 是 32 位有符号量，`a << 14` 会超过 32 位，必须用 `s64`/`long long`；vendor 已经这样做了。

### 3.2 主线 SOps

主线 `lvts_platform_ops` 原本只有两个函数（`lvts_thermal.c:144-147`）；MT6897 扩展后增加两个 optional cal 回调（见 3.4）。

```c
int (*lvts_raw_to_temp)(u32 raw_temp, int temp_factor);
u32 (*lvts_temp_to_raw)(int temperature, int temp_factor);
```

mt7988 实现（`lvts_thermal.c:313-330`）：

```
temp = (raw & 0xffff) * temp_factor >> 14
temp += golden_temp * 500 + temp_offset
```

mt8196 的 `temp_factor=391460`、`temp_offset=-391460`（`lvts_thermal.c:2163-2185`），即：

```
temp = raw * 391460 >> 14 + golden*500 - 391460
```

`lvts_golden_temp_init()` 把 `golden_temp_offset = golden_temp*500 + temp_offset` 存成全局（`lvts_thermal.c:920-938`），之后所有传感器共用。

### 3.3 差异

| 项目 | vendor v2 (MT6897) | mainline SOps |
|---|---|---|
| raw 关系 | `a / raw`（倒数） | `raw * factor`（线性） |
| 每传感器系数 | `a` 由该传感器 `count_r` 算 | 只有一个全局 `temp_factor` |
| golden | `golden*500 - a`，可按 HT/NT 切换 | `golden*500 + temp_offset`，全局 |
| 校准来源 | efuse count_r，或 EDATA | efuse cal_offsets |
| 单位 | mC | mC |

两者 **不是同一函数族**；把 MT6897 的 `a` 塞进 `temp_factor` 无法得到正确温度（`raw` 的幂次不同）。因此必须新增 ops。

### 3.4 最小改动方案（已落地）

mainline 已经采用“带校准参数”的可选 ops，但不改现有两个函数签名：

```c
struct lvts_platform_ops {
    int (*lvts_raw_to_temp)(u32 raw_temp, int temp_factor);
    u32 (*lvts_temp_to_raw)(int temperature, int temp_factor);
    /* optional for EDATA-calibrated SoCs */
    int (*calibrated_raw_to_temp)(u32 raw_temp, u32 calibration);
    u32 (*calibrated_temp_to_raw)(int temperature, u32 calibration);
};
```

MT6897 实现（`lvts_thermal.c:366-400`）：

```c
static int lvts_raw_to_temp_mt6897(u32 raw, u32 count_r)
{
    s64 a;
    if (!raw || raw == 0xFFFF)
        return -EAGAIN;
    if (!count_r)
        count_r = 14698;
    a = -55720 + (s64)280000 * count_r / 14698;
    return div_s64(a << 14, (s32)raw) + golden_temp * 500 - a;
}
```

`golden_temp` 由 `default_golden_temp=57` 在 `skip_efuse` 分支设置（`lvts_thermal.c:1030-1050`）；`count_r` 来自 `lvts_ctrl_calibrate()` 读 EDATA（`lvts_thermal.c:1240-1290`）。

需要改的函数/结构体（均已实现）：

| 位置 | 改动 |
|---|---|
| `struct lvts_platform_ops` (`lvts_thermal.c:144-153`) | 增加两个可选 cal ops |
| `struct lvts_data` (`lvts_thermal.c:157-171`) | 增加 `skip_efuse`、`preserve_monctl`、`accept_raw_on_timeout`、`default_golden_temp` |
| `lvts_domain_init()` (`lvts_thermal.c:1030`) | `skip_efuse` 时不读 efuse，直接用 57 |
| `lvts_ctrl_calibrate()` (`lvts_thermal.c:1240`) | 从 EDATA 读 count_r，0 回退 14698，不回写 |
| `lvts_get_temp()` (`lvts_thermal.c:366`) | 走 `calibrated_raw_to_temp` |
| `lvts_set_trips()` | 走 `calibrated_temp_to_raw` |
| `lvts_probe()` (`lvts_thermal.c:1567`) | optional clock/IRQ，AP 可只轮询 |
| `lvts_remove()` (`lvts_thermal.c:1649`) | `skip_efuse` 控制器不 disable CLKEN |

不需要 `ht_cali` 字段：本机 `cali_mode=0`，MCU 也用 NT 常量；vendor 的 HT 分支只作为参考。

### 3.5 实机数值

用 EDATA 作为 count_r、golden=57、NT 常量，实测样本（电池 25.0 °C，loadavg 约 3）：

| 控制器 | count_r (EDATA) | raw (MSR) | 温度 |
|---|---|---|---|
| AP0 TS5_0 | 0x3989 | 0x3D72 | 约 37.8 °C |
| AP1 TS6_0 | 0x38BB | 0x3DF3 | 约 35.8 °C |
| AP2 TS7_0 | 0x3926 | 0x3E02 | 约 36.2 °C |
| MCU0 TS1_0 | 0x38E6 | 0x3CD6 | 约 40.0 °C |
| MCU3 TS4_0 | 0x3943 | 0x3EF3 | 约 29.7 °C |
| GPU TS9_0 | 0x3903 | 0x3D13 | 约 40.3 °C |

不同负载/时刻 raw 会变；探针实测全局范围 28.6–30.2 °C（MCU3 更新后的读数）。这些值用于判断“数量级正确”，不是校准基准。

---

## 4. 集成方案

### 4.1 选择 A：扩展 mainline `lvts_thermal.c`，按域拆 3 个节点

**方案：** 不新增独立驱动，而是在 mainline `drivers/thermal/mediatek/lvts_thermal.c` 中增加 MT6897 的 data/ops，并把 4 个硬件窗口拆成 3 个兼容实例：

| DT 节点 | compatible | reg | IRQ | 控制器 |
|---|---|---|---|---|
| `lvts_mcu` | `mediatek,mt6897-lvts-mcu` | `0x10316000` | 265 | MCU_CTRL0..3（4 个） |
| `lvts_ap` | `mediatek,mt6897-lvts-ap` | `0x10315000` | 264 | AP_CTRL0..2（3 个） |
| `lvts_gpu` | `mediatek,mt6897-lvts-gpu` | `0x13ff0000` | 592 | GPU_CTRL0（1 个） |

APU `0x19004000` 当前未上电（ID/CLKEN=0），暂不建节点，IRQ 635 暂不使用；等 APU genpd 可用后再加 `mediatek,mt6897-lvts-apu`。

**为什么选 A：**

1. mainline probe 是“1 个 reg + 1 个 IRQ + 1 个 compatible”（`lvts_thermal.c:1445-1512`）。把 MT6897 拆成 3 个域节点后，每个节点正好符合这个模型，**不需要把 mainline 改成多窗口/多 IRQ**，回归面最小。
2. 复用 mainline 的 thermal zone 注册、trip 中断、debugfs、hwmon、suspend/resume 框架；MT6897 只需增加 data、`LVTS_MSR_FILTERED_MODE`、EDATA 校准和 v2 公式。
3. 改动是加法式的：新增 `mt6897_lvts_*_data` 和 `lvts_platform_ops_mt6897`，用 compatible 隔离，不影响 mt7988/mt8196 等现有 SoC。
4. 便于上游：3 个域节点与 mainline 现有 mt8196 “mcu/ap 两个 compatible” 的写法一致，后续可把 `-mcu/-ap/-gpu` 作为正式 compatible 提交。
5. 先用 DT overlay 加载 3 个节点做实机验证，验证通过后再写入生产 DTS；overlay 可随时移除，满足“可回滚”。

方案 B（独立 `opd-lvts`）只在“必须完全不动 mainline”时才有优势；本项目的目标是长期可维护/可上游，因此选 A。

### 4.2 文件级改动清单（方案 A）

修改 mainline：

| 文件 | 内容 |
|---|---|
| `drivers/thermal/mediatek/lvts_thermal.c` | 新增 `mt6897_lvts_mcu/ap/gpu_data`、`lvts_platform_ops_mt6897`；EDATA 优先校准；`LVTS_MSR_FILTERED_MODE`；可选 clock；新增带 `count_r/golden/ht` 的 cal ops（第 3.4 节）；APU 暂不建 data |
| `include/dt-bindings/thermal/mediatek,lvts-thermal.h` | 增加 MT6897 的 dt_id 常量（0=max 之外的 1..32 与物理 index 对应） |
| `Documentation/devicetree/bindings/thermal/mediatek,lvts-thermal.yaml` | 增加 `mediatek,mt6897-lvts-mcu/ap/gpu` compatible 与 nvmem 名称 |

仓库内：

| 文件 | 内容 |
|---|---|
| `kernel/patches/12-thermal-lvts-mt6897.patch` | 把上述 mainline 改动打成项目 patch（编号按现有序列顺延） |
| `kernel/dts/` 下的 LVTS overlay（具体文件名按 KernelThermal 实现） | 实机验证用 overlay：3 个 LVTS 节点 + thermal-zones + cooling-cells；验证后可移除 |
| `kernel/dts/base/opd2407-r215.dts` | 验证通过后并入生产 DTS |
| `kernel/drivers/thermal-probe/opd_lvts_probe.c` | 保留为无 DTB 阶段的只读探针，不参与生产 |

不需要新增 Kconfig/Makefile；`CONFIG_MTK_LVTS_THERMAL` 已有，MT6897 只是新增 compatible/data。

### 4.3 DT 节点示例

以下片段按当前 decompiled DTS 的数值风格写（`interrupt-parent = <0x01>`、中断 cell 用 `<0 264 4 0>`），并假定可以用 `&{/soc@0}` 追加节点。三个 LVTS 节点分别对应 mainline 的三个 compatible。

**efuse：**

```dts
&{/soc@0} {
    efuse@11e80000 {
        compatible = "mediatek,efuse";
        reg = <0 0x11e80000 0 0x1000>;
        #address-cells = <1>;
        #size-cells = <1>;

        lvts_e_data1: lvts-calib@310 { reg = <0x310 0x38>; };
        lvts_e_data2: lvts-calib@2d4 { reg = <0x2d4 0x28>; };
        lvts_e_data3: lvts-calib@364 { reg = <0x364 0x04>; };
        lvts_e_data4: lvts-calib@2fc { reg = <0x2fc 0x10>; };
    };
};
```

`mediatek,efuse` 由主线 `drivers/nvmem/mtk-efuse.c:111-114` 匹配，generic pdata 直接按字节读，适合这 4 个 cell。树外阶段即使不加 efuse 节点，驱动也可以用 EDATA 路径工作。若以后走主线方案 A，mainline binding 期望的 cell 名是 `lvts-calib-data-1/2`，届时只需改 `nvmem-cell-names`，cell 内容不变。

**LVTS：**

```dts
&{/soc@0} {
    lvts_mcu: lvts@10316000 {
        compatible = "mediatek,mt6897-lvts-mcu";
        reg = <0 0x10316000 0 0x1000>;
        interrupts = <0 265 4 0>;
        #thermal-sensor-cells = <1>;
        nvmem-cells = <&lvts_e_data1 &lvts_e_data2
                       &lvts_e_data3 &lvts_e_data4>;
        nvmem-cell-names = "e_data1", "e_data2", "e_data3", "e_data4";
        status = "okay";
    };

    lvts_ap: lvts@10315000 {
        compatible = "mediatek,mt6897-lvts-ap";
        reg = <0 0x10315000 0 0x1000>;
        interrupts = <0 264 4 0>;
        #thermal-sensor-cells = <1>;
        nvmem-cells = <&lvts_e_data1 &lvts_e_data2
                       &lvts_e_data3 &lvts_e_data4>;
        nvmem-cell-names = "e_data1", "e_data2", "e_data3", "e_data4";
        status = "okay";
    };

    lvts_gpu: lvts@13ff0000 {
        compatible = "mediatek,mt6897-lvts-gpu";
        reg = <0 0x13ff0000 0 0x1000>;
        interrupts = <0 592 4 0>;
        #thermal-sensor-cells = <1>;
        nvmem-cells = <&lvts_e_data1 &lvts_e_data2
                       &lvts_e_data3 &lvts_e_data4>;
        nvmem-cell-names = "e_data1", "e_data2", "e_data3", "e_data4";
        status = "okay";
    };
};
```

说明：

- APU `0x19004000` 不建节点：实机 ID/CLKEN=0，IRQ 635 暂不使用；将来 APU genpd 可用后再加 `mediatek,mt6897-lvts-apu`。
- 三节点分别只覆盖 1 个窗口，正好复用 mainline 的单 reg/单 IRQ probe；不要再用一个节点写 4 个 reg。
- `clocks` 默认不写。mainline 现在用 `devm_clk_get_enabled()` 强制取时钟（`lvts_thermal.c:1460-1464`），MT6897 patch 必须改成 `devm_clk_get_optional_enabled()` 或在无时钟时跳过；vendor 数据 `clock_gate_no_need=true`（`soc_temp_lvts.c:4347`）。
- `resets` 不填；vendor `reset_no_need=true`（`soc_temp_lvts.c:4348`），且 reset 会干扰 MCU。
- nvmem 只用于交叉校验；MT6897 patch 的正式路径是 **EDATA 优先**。如果 DT 暂时没有 efuse 节点，patch 也必须能对“无 nvmem-cell”容错，不能解引用空 `calib`（mainline `lvts_thermal.c:890-938`）。
- mainline 默认按 little-endian 解 word0 会得到 golden=38；MT6897 patch 需要按 bswap 取 57，或直接用 EDATA 路径，避免继承 38。
- 兼容字符串：mainline match 表新增 `"mediatek,mt6897-lvts-mcu"`、`"-ap"`、`"-gpu"`；不需要 `opd,*` 前缀（上游友好）。

### 4.4 热区 id 映射（0..32）

vendor 语义（`soc_temp_lvts.c:234-247`）：`thermal-sensors = <&lvts N>` 中 **N=0 表示全传感器最大值**，`N=1..32` 表示物理 sensor index `N-1`。vendor zone 名与物理 index 的对应见下表；mainline 实际使用**每节点局部 dt_id**（0..15 / 0..11 / 0..1），不要直接把 vendor id 写进 `thermal-sensors`。

| zone id N | vendor zone 名 | 物理 index | 枚举 | 控制器 | 类别 |
|---|---|---|---|---|---|
| 0 | `soc_max` | — | 全部最大值 | — | SoC |
| 1 | `cpu-medium-core4-1` | 0 | TS1_0 | MCU0 | medium |
| 2 | `cpu-medium-core4-2` | 1 | TS1_1 | MCU0 | medium |
| 3 | `cpu-medium-core5-1` | 2 | TS1_2 | MCU0 | medium |
| 4 | `cpu-medium-core5-2` | 3 | TS1_3 | MCU0 | medium |
| 5 | `cpu-little-core2` | 4 | TS2_0 | MCU1 | little |
| 6 | `cpu-little-core3` | 5 | TS2_1 | MCU1 | little |
| 7 | `cpu-medium-core6-1` | 6 | TS2_2 | MCU1 | medium |
| 8 | `cpu-medium-core6-2` | 7 | TS2_3 | MCU1 | medium |
| 9 | `cpu-dsu1` | 8 | TS3_0 | MCU2 | DSU |
| 10 | `cpu-little-core0` | 9 | TS3_1 | MCU2 | little |
| 11 | `cpu-little-core1` | 10 | TS3_2 | MCU2 | little |
| 12 | `cpu-dsu2` | 11 | TS3_3 | MCU2 | DSU |
| 13 | `cpu-big-core7-1` | 12 | TS4_0 | MCU3 | big |
| 14 | `cpu-big-core7-2` | 13 | TS4_1 | MCU3 | big |
| 15 | `cpu-dsu3` | 14 | TS4_2 | MCU3 | DSU |
| 16 | `cpu-dsu4` | 15 | TS4_3 | MCU3 | DSU |
| 17 | `soc-top1` | 16 | TS5_0 | AP0 | SoC |
| 18 | `soc-top2` | 17 | TS5_1 | AP0 | SoC |
| 19 | `soc-top3` | 18 | TS5_2 | AP0 | SoC |
| 20 | `soc-top4` | 19 | TS5_3 | AP0 | SoC |
| 21 | `soc-bot1` | 20 | TS6_0 | AP1 | SoC |
| 22 | `soc-bot2` | 21 | TS6_1 | AP1 | SoC |
| 23 | `soc-bot3` | 22 | TS6_2 | AP1 | SoC |
| 24 | `soc-bot4` | 23 | TS6_3 | AP1 | SoC |
| 25 | `md1` | 24 | TS7_0 | AP2 | modem |
| 26 | `md2` | 25 | TS7_1 | AP2 | modem |
| 27 | `md3` | 26 | TS7_2 | AP2 | modem |
| 28 | `md4` | 27 | TS7_3 | AP2 | modem |
| 29 | `apu1` | 28 | TS8_0 | APU0 | APU（未上电） |
| 30 | `apu2` | 29 | TS8_1 | APU0 | APU（未上电） |
| 31 | `gpu1` | 30 | TS9_0 | GPU0 | GPU |
| 32 | `gpu2` | 31 | TS9_1 | GPU0 | GPU |

集群对应关系（用于 trip/cooling-map）：little = 物理 4/5/9/10；medium = 0/1/2/3/6/7；big = 12/13；DSU = 8/11/14/15；GPU = 30/31。

按 3 个 mainline 节点拆分：

| vendor zone id N | 引用节点 | 节点内局部 dt_id | 物理 index |
|---|---|---|---|
| 1–16 | `&lvts_mcu` | 0–15 | 0–15 |
| 17–28 | `&lvts_ap` | 0–11 | 16–27 |
| 29–30 | APU（未上电，暂不建节点） | — | 28–29 |
| 31–32 | `&lvts_gpu` | 0–1 | 30–31 |

mainline 的 `lvts_thermal.c` 只注册“物理 sensor”zone，没有 vendor 的 `id=0` 全传感器最大值聚合。生产 DTS 第一版可以不建 `soc_max`；如果需要，必须另加一个 virtual max zone 驱动（读取三个 LVTS 域的所有 sensor 取最大值），不要指望 mainline LVTS 自己提供。

### 4.5 驱动数据表与局部 dt_id

实现位于 `lvts_thermal.c:2170-2270`，三个数组的 `dt_id` 是**每个节点内的局部编号**，不是 vendor zone id。`thermal-sensors` 必须使用局部 dt_id：

| 节点 | 控制器 | offset | 局部 dt_id | 物理 index | vendor zone id |
|---|---|---|---|---|---|
| `lvts_mcu` | MCU0 | `0x000` | 0–3 | 0–3 | 1–4 |
| `lvts_mcu` | MCU1 | `0x100` | 4–7 | 4–7 | 5–8 |
| `lvts_mcu` | MCU2 | `0x200` | 8–11 | 8–11 | 9–12 |
| `lvts_mcu` | MCU3 | `0x300` | 12–15 | 12–15 | 13–16 |
| `lvts_ap` | AP0 | `0x000` | 0–3 | 16–19 | 17–20 |
| `lvts_ap` | AP1 | `0x100` | 4–7 | 20–23 | 21–24 |
| `lvts_ap` | AP2 | `0x200` | 8–11 | 24–27 | 25–28 |
| `lvts_gpu` | GPU0 | `0x000` | 0–1 | 30–31 | 31–32 |

所有控制器都设 `.mode = LVTS_MSR_FILTERED_MODE`，读 `0x90+4*j`；`.cal_offsets` 在 `skip_efuse=true` 时不参与运行，count_r 由 `lvts_ctrl_calibrate()` 从 EDATA 读回（`lvts_thermal.c:1240-1290`）。APU 没有节点/数组。

### 4.6 probe/remove/suspend 行为

**probe（每个域节点独立执行）：**

1. `devm_platform_get_and_ioremap_resource(pdev, 0, &res)` 取本域一个窗口；不再需要 `platform_get_resource_byname()`。
2. `platform_get_irq(pdev, 0)` 取本域 IRQ（MCU 265 / AP 264 / GPU 592）；APU 不建节点。
3. `devm_clk_get_optional_enabled(dev, NULL)`；MT6897 没有必须的 LVTS 时钟，mainline 需从 `devm_clk_get_enabled()` 改为 optional（`lvts_thermal.c:1460-1464`）。
4. `devm_reset_control_get_optional_exclusive()` 保持 optional；MT6897 不提供 reset，且不能 reset（会干扰 MCU）。
5. 校准：先读本域各控制器 `LVTSEDATA00..03` 作为 `count_r`；全 0 时用 `def_calibration=14698`。如果 nvmem 节点存在，可读 efuse 做交叉校验，但不要覆盖 EDATA。
6. golden：本机 57；`cali_mode=0`，MCU 也用 NT 常量。mainline 的默认 60/38 都不能直接用。
7. 每个控制器 `mode=LVTS_MSR_FILTERED_MODE`，读 `MSR0..3`（`0x90+4*j`）。
8. 注册本域的物理 sensor zone；局部 `dt_id` 为 MCU 0..15、AP 0..11、GPU 0..1（不是 vendor id），不注册 id=0/max。
9. `devm_request_threaded_irq()` 申请本域 IRQ；AP 域如果受 vendor WA 影响，可先只轮询，IRQ 仍保留在 DT。

**remove：**

- mainline `lvts_remove()` 对 `skip_efuse` 控制器跳过 `lvts_ctrl_set_enable()`，不清 CLKEN（`lvts_thermal.c:1649-1668`）；zone/IRQ 由 devm 释放。不要新增硬件写。
- 不 disable CLKEN、不复位；保持 bootloader/其他 MCU 的状态。

**suspend：**

- mainline `lvts_suspend()` 会 disable monitor + `clk_disable_unprepare()`（`lvts_thermal.c:1570-1586`）。MT6897 没有 clock 时，patch 需要判空；且 LVTS 由 MCU 共用，建议 MT6897 走 no-op（vendor `lvts_suspend_noirq` 也只打印日志）。
- 当前系统 suspend 本身不可用（`docs/status.md`），第一版不要为 LVTS 增加 suspend 硬件操作。

**AP 264 的 vendor WA：** vendor 在 `FEATURE_MT6897_SOC_LVTS_THERMAL_REBOOT_WA` 时跳过 domain0 的 IRQ（`soc_temp_lvts.c:1427-1428`）。mainline 每域独立节点，AP 节点仍可申请 264；若实机出现异常，改为只轮询即可，不影响温度读取。
---

## 5. 热管理策略

### 5.1 cooling device 与 `#cooling-cells`

- CPU cooling：`of_cpufreq_cooling_register()` 只在该 CPU 的 DT 节点存在 `#cooling-cells` 时注册（`drivers/thermal/cpufreq_cooling.c:648-673`）。当前 DTS 的 `cpu@0/cpu@100/cpu@200` 都没有该属性，所以现在只有 GPU 一个 cooling device。
- 需要给 `cpu@0`（policy0，little）、`cpu@100`（policy4，medium）、`cpu@200`（policy7，big）各加 `#cooling-cells = <2>;`。设备名会是 `cpufreq-cpu0`、`cpufreq-cpu4`、`cpufreq-cpu7`。
- GPU：panthor 在 `panthor_devfreq.c:259` 调用 `devfreq_cooling_em_register()` 自动注册；当前设备已有 `cooling_device0`，类型 `devfreq-13000000.gpu`，`max_state=55`。devfreq cooling 本身不检查 `#cooling-cells`，但 thermal core 解析 `cooling-device = <&gpu ...>` 时会从目标节点读取 `#cooling-cells` 来决定参数个数，所以 GPU 节点仍应加 `#cooling-cells = <2>;`；参考 mt8186 的写法（`mt8186.dtsi:2470`）与 GPU 节点的 `#cooling-cells`。
- 当前内核配置已满足：`CONFIG_THERMAL=y`、`CONFIG_THERMAL_GOV_STEP_WISE=y`、`CONFIG_CPU_THERMAL=y`、`CONFIG_CPU_FREQ_THERMAL=y`、`CONFIG_DEVFREQ_THERMAL=y`、`CONFIG_DEVFREQ_GOV_SIMPLE_ONDEMAND=y`（实机 `/proc/config.gz` 读取）。

### 5.2 trip 点

建议的初始值（后续按实机热特性调整；单位 mC）。mainline 只注册物理 sensor zone，`soc_max` 需要额外的 virtual max zone；第一版可以先只启用 little/medium/big/gpu，`soc_max` 标为可选：

| 策略 zone | 代表 sensor | passive1 | passive2 | critical | 说明 |
|---|---|---|---|---|---|
| `cpu-little` | N=10（TS3_1，cpu-little-core0） | 75000 | 85000 | 119000 | 4×A510，先轻降频 |
| `cpu-medium` | N=1（TS1_0，cpu-medium-core4-1） | 85000 | 95000 | 119000 | 3×A715 |
| `cpu-big` | N=13（TS4_0，cpu-big-core7-1） | 85000 | 95000 | 119000 | 1×A715 |
| `gpu` | N=31（TS9_0，gpu1） | 85000 | 95000 | 115000 | 先 GPU 降频，避免全局 critical |
| `soc_max`（可选） | 全传感器最大值 | 95000 | 105000 | 119000 | 需 virtual max zone，第一版可不建 |

- hysteresis：passive 用 2000，critical 用 0；与 vendor 的 `hysteresis = <2000>` 一致（`mt6897.dts:2739-2743`）。
- 表中 `N` 是 vendor zone id（物理 index 为 N-1）；DTS 的 `thermal-sensors` 用节点内局部 dt_id，见 4.5 的换算表。
- critical 119000 与 vendor `hw_reboot_trip_point=119000` 对齐（`soc_temp_lvts.c:4191-4192`）。内核 critical 触发 orderly shutdown；硬件 HW reboot 由 vendor 的 MONINT 阈值实现，本驱动不编程，先依赖内核 critical。
- `gpu` 的 critical 115000 是为了让 GPU 在 SoC 全局 critical 前先降频；如果实测发现 GPU 温度与 SoC 差较大，可再调。
- `soc_max` 的 passive 105000 只作为最后一级；正常情况下 little/medium/big/gpu 会先动作。

### 5.3 cooling-maps

| trip | cooling device | 说明 |
|---|---|---|
| little passive1/2 | `&cpu0` | little 全簇（policy0） |
| medium passive1/2 | `&cpu4` | medium 全簇（policy4） |
| big passive1/2 | `&cpu7` | big（policy7） |
| gpu passive1/2 | `&gpu` | devfreq cooling |
| soc_max passive1/2 | `&cpu0 &cpu4 &cpu7 &gpu` | 全局兜底 |

`THERMAL_NO_LIMIT` 让 step_wise 使用完整状态范围；如果希望限制最大降频档，可写具体 state 范围（little `0..17`、medium/big `0..29/30`、GPU `0..55`）。第一版建议 `THERMAL_NO_LIMIT`，便于观察。

### 5.4 DTS 片段

在 `opd2407-r215.dts` 中增加（或追加到 `&{/soc@0}`）：

```dts
#include <dt-bindings/thermal/thermal.h>

/* CPU cooling */
&{/cpus/cpu@0}   { #cooling-cells = <2>; };
&{/cpus/cpu@100} { #cooling-cells = <2>; };
&{/cpus/cpu@200} { #cooling-cells = <2>; };

/* GPU cooling */
&{/soc@0/gpu@13000000} { #cooling-cells = <2>; };

/ {
    thermal-zones {
        cpu_little: cpu-little {
            polling-delay = <1000>;
            polling-delay-passive = <100>;
            thermal-sensors = <&lvts_mcu 9>;   /* TS3_1, cpu-little-core0; 局部 dt_id 9 */

            trips {
                little_alert0: little-alert0 {
                    temperature = <75000>;
                    hysteresis = <2000>;
                    type = "passive";
                };
                little_alert1: little-alert1 {
                    temperature = <85000>;
                    hysteresis = <2000>;
                    type = "passive";
                };
                little_crit: little-crit {
                    temperature = <119000>;
                    hysteresis = <0>;
                    type = "critical";
                };
            };

            cooling-maps {
                map0 {
                    trip = <&little_alert0>;
                    cooling-device = <&cpu0 THERMAL_NO_LIMIT THERMAL_NO_LIMIT>;
                };
                map1 {
                    trip = <&little_alert1>;
                    cooling-device = <&cpu0 THERMAL_NO_LIMIT THERMAL_NO_LIMIT>;
                };
            };
        };

        cpu_medium: cpu-medium {
            polling-delay = <1000>;
            polling-delay-passive = <100>;
            thermal-sensors = <&lvts_mcu 0>;   /* TS1_0, cpu-medium-core4-1; 局部 dt_id 0 */

            trips {
                medium_alert0: medium-alert0 {
                    temperature = <85000>;
                    hysteresis = <2000>;
                    type = "passive";
                };
                medium_alert1: medium-alert1 {
                    temperature = <95000>;
                    hysteresis = <2000>;
                    type = "passive";
                };
                medium_crit: medium-crit {
                    temperature = <119000>;
                    hysteresis = <0>;
                    type = "critical";
                };
            };

            cooling-maps {
                map0 {
                    trip = <&medium_alert0>;
                    cooling-device = <&cpu4 THERMAL_NO_LIMIT THERMAL_NO_LIMIT>;
                };
                map1 {
                    trip = <&medium_alert1>;
                    cooling-device = <&cpu4 THERMAL_NO_LIMIT THERMAL_NO_LIMIT>;
                };
            };
        };

        cpu_big: cpu-big {
            polling-delay = <1000>;
            polling-delay-passive = <100>;
            thermal-sensors = <&lvts_mcu 12>;  /* TS4_0, cpu-big-core7-1; 局部 dt_id 12 */

            trips {
                big_alert0: big-alert0 {
                    temperature = <85000>;
                    hysteresis = <2000>;
                    type = "passive";
                };
                big_alert1: big-alert1 {
                    temperature = <95000>;
                    hysteresis = <2000>;
                    type = "passive";
                };
                big_crit: big-crit {
                    temperature = <119000>;
                    hysteresis = <0>;
                    type = "critical";
                };
            };

            cooling-maps {
                map0 {
                    trip = <&big_alert0>;
                    cooling-device = <&cpu7 THERMAL_NO_LIMIT THERMAL_NO_LIMIT>;
                };
                map1 {
                    trip = <&big_alert1>;
                    cooling-device = <&cpu7 THERMAL_NO_LIMIT THERMAL_NO_LIMIT>;
                };
            };
        };

        gpu_thermal: gpu-thermal {
            polling-delay = <1000>;
            polling-delay-passive = <100>;
            thermal-sensors = <&lvts_gpu 0>;   /* TS9_0, gpu1; 局部 dt_id 0 */

            trips {
                gpu_alert0: gpu-alert0 {
                    temperature = <85000>;
                    hysteresis = <2000>;
                    type = "passive";
                };
                gpu_alert1: gpu-alert1 {
                    temperature = <95000>;
                    hysteresis = <2000>;
                    type = "passive";
                };
                gpu_crit: gpu-crit {
                    temperature = <115000>;
                    hysteresis = <0>;
                    type = "critical";
                };
            };

            cooling-maps {
                map0 {
                    trip = <&gpu_alert0>;
                    cooling-device = <&gpu THERMAL_NO_LIMIT THERMAL_NO_LIMIT>;
                };
                map1 {
                    trip = <&gpu_alert1>;
                    cooling-device = <&gpu THERMAL_NO_LIMIT THERMAL_NO_LIMIT>;
                };
            };
        };

    };
};
```

注意：

- 当前 `opd2407-r215.dts` 是 decompiled 文件，没有 `cpus`/`cpu@` 标签，也没有 `GIC_SPI` 宏；实际落地时用 `&{/cpus/cpu@0}` 这种路径写法，或先给节点加 label。中断 cell 用 `<0 264 4 0>` 这种数值形式。
- `polling-delay-passive=100` 是为了在 AP IRQ 被跳过时仍能周期采样；如果后续确认 4 路 IRQ 都可用，可把 `polling-delay` 调大。
- `thermal-sensors` 的第二个参数是**节点内局部 dt_id**：little 用 `<&lvts_mcu 9>`（物理 9 / vendor id 10），medium 用 `<&lvts_mcu 0>`（物理 0 / vendor id 1），big 用 `<&lvts_mcu 12>`（物理 12 / vendor id 13），GPU 用 `<&lvts_gpu 0>`（物理 30 / vendor id 31）。
- `soc_max` 段未放入第一版：mainline 没有 id=0 聚合 zone；需要时另加 virtual max zone。

### 5.5 配置核对

实机：

```text
CONFIG_THERMAL=y
CONFIG_THERMAL_GOV_STEP_WISE=y
CONFIG_CPU_THERMAL=y
CONFIG_CPU_FREQ_THERMAL=y
CONFIG_DEVFREQ_THERMAL=y
CONFIG_DEVFREQ_GOV_SIMPLE_ONDEMAND=y
```

因此不需要改内核配置；只需要 DTS 的 `#cooling-cells` 和 thermal-zones。

---

## 6. 官方频率表

> 完整的 CPU 三簇/GPU 56 档表格与机器可读 JSON 已整理在 [`docs/freq-tables.md`](freq-tables.md)（及 `docs/data/freq-tables.json`）。本节只保留热设计需要的关系与校验点，不再重复展开整表。

### 6.1 CPU：硬件 LUT，不在 DTS

当前 DTS 的 `performance-controller@11bc00` 用 `mediatek,cpufreq-hw`，3 个 0x120 的域：

```dts
performance-controller@11bc00 {
    compatible = "mediatek,cpufreq-hw";
    reg = <0 0x11bc10 0 0x120>,
          <0 0x11bd30 0 0x120>,
          <0 0x11be50 0 0x120>;
    reg-names = "performance-domain0",
                "performance-domain1",
                "performance-domain2";
    #performance-domain-cells = <1>;
};
```

来源：`kernel/dts/base/opd2407-r215.dts:2627-2635`。主线驱动：

- `LUT_MAX_ENTRIES=32`、`LUT_FREQ=GENMASK(11,0)`、`LUT_ROW_SIZE=4`（`drivers/cpufreq/mediatek-cpufreq-hw.c:19-21`）。
- 每个域从 base 读 32 个 u32，`freq = FIELD_GET(LUT_FREQ, val) * 1000`；遇到重复频率终止（`mediatek-cpufreq-hw.c:186-215`）。
- `performance-domains` 的 index 选域（`mediatek-cpufreq-hw.c:236-260`）。

实机 LUT 原始值（只读）：

| 域 | 地址 | 条目 0 原始值 | 解码 |
|---|---|---|---|
| policy0 | `0x11bc10` | `0x144B5898` | `0x898` = 2200 MHz |
| policy4 | `0x11bd30` | `0x1A17BC80` | `0xC80` = 3200 MHz |
| policy7 | `0x11be50` | `0x18B82D16` | `0xD16` = 3350 MHz |

LUT 的高位不是频率，低频段会出现 `0x2E.../0x4D...` 等值，只有 bits11:0 参与频率解码；不要用整个 word 做比较。

### 6.2 CPU 三簇频率表

实机 `/sys/devices/system/cpu/cpufreq/policy*/scaling_available_frequencies`：

**policy0（cpu0–3，little，A510）18 档：**

```text
2200000 2100000 2000000 1900000 1800000 1700000 1600000 1500000
1400000 1300000 1200000 1100000 1000000 900000 800000 700000
600000 480000
```

**policy4（cpu4–6，medium，A715）30 档：**

```text
3200000 3100000 3000000 2900000 2850000 2800000 2660000 2600000
2500000 2400000 2300000 2200000 2100000 2000000 1900000 1800000
1700000 1600000 1500000 1400000 1300000 1200000 1100000 1000000
900000 800000 700000 600000 500000 400000
```

**policy7（cpu7，big，A715）31 档：**

```text
3350000 3200000 3100000 3050000 3000000 2900000 2800000 2700000
2600000 2500000 2400000 2300000 2200000 2100000 2000000 1900000
1800000 1700000 1600000 1500000 1400000 1300000 1200000 1100000
1000000 900000 800000 700000 600000 500000 400000
```

这三张表就是硬件 LUT 的内容，不是内核静态数组；换机/换 bin 可能不同，验收时以 sysfs 为准。

### 6.3 GPU 56 档（vendor 电压）

vendor `gpufreq_mt6897.h:247-312` 定义了 65 档（index 0–64）。当前 DTS 只启用前 56 档（0–55，1.4 GHz–443 MHz），与设备 `available_frequencies` 完全一致；所有 OPP 的 `opp-microvolt` 当前都写成 `750000`（750 mV），而 vendor 表有独立电压。下表频率单位 kHz，电压单位 mV（vendor 注释为 `mV x 100`，例如 90000 = 900.00 mV）：

| idx | kHz | mV | idx | kHz | mV |
|---:|---:|---:|---:|---:|---:|
| 0 | 1400000 | 900.00 | 28 | 948000 | 725.00 |
| 1 | 1383000 | 893.75 | 29 | 932000 | 718.75 |
| 2 | 1367000 | 887.50 | 30 | 916000 | 712.50 |
| 3 | 1351000 | 881.25 | 31 | 900000 | 706.25 |
| 4 | 1335000 | 875.00 | 32 | 884000 | 700.00 |
| 5 | 1319000 | 868.75 | 33 | 868000 | 693.75 |
| 6 | 1303000 | 862.50 | 34 | 852000 | 687.50 |
| 7 | 1287000 | 856.25 | 35 | 836000 | 681.25 |
| 8 | 1271000 | 850.00 | 36 | 820000 | 675.00 |
| 9 | 1255000 | 843.75 | 37 | 800000 | 668.75 |
| 10 | 1238000 | 837.50 | 38 | 780000 | 662.50 |
| 11 | 1222000 | 831.25 | 39 | 760000 | 656.25 |
| 12 | 1206000 | 825.00 | 40 | 740000 | 650.00 |
| 13 | 1190000 | 818.75 | 41 | 720000 | 643.75 |
| 14 | 1174000 | 812.50 | 42 | 701000 | 637.50 |
| 15 | 1158000 | 806.25 | 43 | 681000 | 631.25 |
| 16 | 1142000 | 800.00 | 44 | 661000 | 625.00 |
| 17 | 1126000 | 793.75 | 45 | 641000 | 618.75 |
| 18 | 1110000 | 787.50 | 46 | 621000 | 612.50 |
| 19 | 1093000 | 781.25 | 47 | 601000 | 606.25 |
| 20 | 1077000 | 775.00 | 48 | 582000 | 600.00 |
| 21 | 1061000 | 768.75 | 49 | 562000 | 593.75 |
| 22 | 1045000 | 762.50 | 50 | 542000 | 587.50 |
| 23 | 1029000 | 756.25 | 51 | 522000 | 581.25 |
| 24 | 1013000 | 750.00 | 52 | 502000 | 575.00 |
| 25 | 997000 | 743.75 | 53 | 483000 | 568.75 |
| 26 | 981000 | 737.50 | 54 | 463000 | 562.50 |
| 27 | 965000 | 731.25 | 55 | 443000 | 556.25 |

vendor 还有 56–64 档（423/403/383/364/344/324/304/284/265 MHz，电压 550.00→500.00 mV），当前 DTS 未启用。第 55 档带 `opp-suspend`（`kernel/dts/base/opd2407-r215.dts:2620-2624`）。

风险：devfreq cooling 用 OPP 电压估算功率（`drivers/thermal/devfreq_cooling.c`），当前全 750 mV 会让高压高频段的功耗模型偏低；如果要做精确的热预算，应把 vendor 电压补进 DTS，而不是继续用固定假稳压。GPU 的 GPUEB 接受压缩 OPP index（0=1.4 GHz，55=443 MHz），与 DTS 表顺序一致。

### 6.4 CPU 硬件 LUT 与 vendor cpuhvfs SRAM 表的关系

vendor `cpuhvfs@114400`（`mt6897.dts:1176-1206`）：

```dts
reg = <0 0x00114400 0 0xc00>,   /* USRAM */
      <0 0x0011bc00 0 0x1400>,  /* CSRAM */
      <0 0x00118000 0 0x800>,   /* ESRAM */
      <0 0x00114f40 0 0xc0>;
tbl-off = <4>, <76>, <148>, <220>;   /* 0x04, 0x4c, 0x94, 0xdc */
```

- 主线用的 `0x11bc10/0x11bd30/0x11be50` 都在 vendor 的 CSRAM 窗口 `0x11bc00 + 0x1400` 内；偏移分别是 `0x10/0x130/0x250`。
- vendor `mediatek-cpufreq-hw_main.c` 也把 CSRAM 作为 LUT 基址：`REG_FREQ_LUT_TABLE=0x0`（`mediatek-cpufreq-hw_main.c:60-64`），并用同样的 `LUT_FREQ=GENMASK(11,0)`、`LUT_ROW_SIZE=4`（`:30-32`）读表。
- vendor `tbl-off` 在 kernel 源码中没有被解析（全树 grep 只命中 DTS），推测由 LK/ATF 或 cpuhvfs 固件使用；它不是主线 `performance-domains` 的 reg offset。不要把 `tbl-off` 的值当成 `0x11bc10` 的替代。
- 两套视图的公共事实：CPU 频率表由 bootloader 写入 SRAM，内核不生成；因此“官方表”以实机 LUT/sysfs 为准，DTS 里没有可抄的 CPU OPP 表。

---

## 7. 实机验证路径

### 7.1 阶段 1：无 DTB 的只读探针

现有 `kernel/drivers/thermal-probe/opd_lvts_probe.c` 已按只读方式实现；注意它的窗口命名曾把 AP/MCU 写反，最新版已由 LvtsProbe 按本节修正。验证时先确认源码中窗口表是：

```c
{ "AP",  0x10315000 },   /* ID 0x85-0x87, 3 ctrl */
{ "MCU", 0x10316000 },   /* ID 0x81-0x84, 4 ctrl */
{ "APU", 0x19004000 },   /* 未上电 */
{ "GPU", 0x13ff0000 },   /* ID 0x89 */
```

每个传感器的读取就是：

```c
msr = readl(base + 0x90 + 4 * j);   /* LVTSMSR0..3 */
raw = msr & 0xffff;
valid = msr & BIT(16);
```

不需要写 `LVTS_CONFIG`，也不需要 init；`raw==0` 或 `valid==0` 时按失败处理（APU 除外）。

编译（与运行内核同一棵树、同一配置）：

```bash
export PATH=/tmp/bcshim/usr/bin:$PATH
make -C /home/mytianyi/Projects/efi/归档/工作区/ksrc/linux-7.3.4 \
     M=/home/mytianyi/Projects/efi/main/kernel/drivers/thermal-probe \
     ARCH=arm64 LLVM=1 modules
```

加载：

```bash
scp -F /dev/null -o BatchMode=yes -i ~/.ssh/opd2407_ed25519 \
    opd_lvts_probe.ko root@10.0.0.202:/tmp/
ssh -F /dev/null -o BatchMode=yes -i ~/.ssh/opd2407_ed25519 \
    root@10.0.0.202 'insmod /tmp/opd_lvts_probe.ko; dmesg | grep opd_lvts'
```

预期输出（实机基线）：

- `AP`：3 个控制器，ID `0x85/0x86/0x87`，`CLKEN=1`，`EDATA0..3` 非零，`MSR` bit16 有效。
- `MCU`：4 个控制器，ID `0x81/0x82/0x83/0x84`；MCU3 `0x10316300` 的 `EDATA0..3=0x3943/0x3946/0x3959/0x3947`，raw 约 `0x3EF3/0x3EEE/0x3EDE/0x3F07`。
- `GPU`：ID `0x89`，`EDATA0..1=0x3903/0x3926`，raw 有效。
- `APU`：ID `0`、`CLKEN=0`、全 0；这是预期，不要判定为故障。
- 温度：golden=57、EDATA 作 count_r 时，电池 25.0 °C 下全 SoC 约 28.6–30.2 °C；不同负载会变化。

失败判据：

1. `ioremap` 失败或读寄存器触发 oops。
2. AP/MCU/GPU 的 ID 不等于 `0x81+tc`（AP 从 `0x85` 起）。
3. AP/MCU/GPU 的 `CLKEN==0`。
4. `EDATA0..3` 全 0（说明 bootloader 没校准或控制器不在）。
5. `MSR` raw 全 0，或 bit16 一直不置位（超时 400 us/10 ms）。
6. 温度 < -40 °C 或 > 125 °C，或所有传感器长期完全相同。
7. 加载后系统负载/温度无响应（用 `stress-ng --cpu 8` 验证应上升）。

回滚：

```bash
ssh ... 'rmmod opd_lvts_probe'
```

探针只读；若某个版本临时写过 `CLKEN`，模块必须保存原值并在退出时恢复，回滚后用 `devmem` 确认 `CLKEN` 原值。不要复位、不要写 EDATA/TSSEL。

### 7.2 阶段 2：正式 DTB/内核上线后的验收命令

```bash
# 1) 驱动 probe
dmesg | grep -iE 'opd-lvts|lvts|thermal'
# 期望：3 个 LVTS 节点（MCU/AP/GPU）、30 个 sensor zone、APU 跳过

# 2) 热区
for z in /sys/class/thermal/thermal_zone*; do
    printf '%s %-28s %s\n' "$(basename "$z")" "$(cat "$z/type")" "$(cat "$z/temp")"
done
# 期望：30 个 LVTS zone（MCU 16 + AP 12 + GPU 2）+ mt6375-battery
# type 应包含 cpu-little、cpu-medium、cpu-big、gpu、soc-top*/soc-bot*/md*/...

# 3) trip 与 cooling
for z in /sys/class/thermal/thermal_zone*; do
    for t in "$z"/trip_point_*_temp; do
        [ -e "$t" ] && echo "$t $(cat "$t") $(cat "${t%_temp}_type")"
    done
done
for c in /sys/class/thermal/cooling_device*; do
    echo "$(basename "$c") $(cat "$c/type") max=$(cat "$c/max_state") cur=$(cat "$c/cur_state")"
done
# 期望 cooling：cpufreq-cpu0 / cpufreq-cpu4 / cpufreq-cpu7 /
#               devfreq-13000000.gpu

# 4) 动态验证
stress-ng --cpu 8 --timeout 60s &
watch -n 1 'for z in /sys/class/thermal/thermal_zone*; do \
  echo "$(cat $z/type) $(cat $z/temp)"; done'
# 观察温度上升、对应 cooling_device cur_state 增大、频率下降

# 5) 失败信号
dmesg | grep -iE 'failed|error|timeout|invalid|ENODATA'
```

验收标准：

- `dmesg` 无 LVTS probe 失败、无 `-EPROBE_DEFER` 死循环。
- 每个有效控制器至少 1 个 zone 的 `temp` 在合理范围，且随负载变化。
- `soc_max` 的 `temp` 等于所有有效传感器最大值（可与单 zone 对比）。
- CPU cooling 三个设备注册成功；`cur_state` 在高温 trip 时上升。
- GPU cooling 仍为 `devfreq-13000000.gpu`，`max_state=55`，高温时 `cur_state` 上升。
- 没有因 critical trip 误触发关机；119 °C 只在极端压力下出现。

---

## 8. 风险与待实机验证

1. **efuse 字节序/映射**：vendor 逻辑序 word0 直读得到 NT=38/HT=57，bswap 后得到 NT=57/HT=3。本文按 Main 决定与探针实测采用 57；HT 字段 3 不可用，`cali_mode=0`。正式驱动优先用 EDATA，efuse 只做交叉校验。**需实机/efuse 文档确认**。
2. **EDATA 与 vendor efuse count_r 不完全一致**：本机 EDATA 已由 bootloader 填好，直接用 EDATA 最稳；如果将来换机，必须重新比对 EDATA 与 efuse，不能假定两者相等。
3. **APU 未上电**：`0x19004000` ID/CLKEN 全 0，apu1/apu2 两个 zone 不能注册；需要 APU genpd 打开后再 probe/rebind。不要写 CLKEN 强行打开。
4. **AP IRQ 264**：vendor 有 MT6897 热复位 WA，跳过 domain0 IRQ；如果驱动申请 264，需实机确认不会触发异常。第一版用轮询更安全。
5. **不要 reset**：`device_identification_v2` 的 `RESET_ALL_DEVICES` 会影响 MCU/GPU 共用状态；生产 probe 不应无条件执行。
6. **GPU OPP 电压**：当前 DTS 全部 750 mV，vendor 表是 900→556.25 mV；devfreq cooling 的功耗模型会偏差。若要精确热预算，需补 vendor 电压。
7. **CPU cooling 尚未注册**：当前 `#cooling-cells` 缺失，加 DTS 后才会出现 `cpufreq-cpu*`；在加之前，thermal zone 的 CPU cooling-map 会注册失败或被忽略。
8. **suspend**：系统 s2idle 已默认可用（2026-12-03，`工作记录.md` §72），但 LVTS 驱动仍是 no-op、没有 suspend/resume 回调，休眠期间不要 disable CLKEN 去省电。
9. **公式与主线不兼容**：任何“把 MT6897 塞进现有 `lvts_platform_ops`”的做法都会得到错误温度；必须新增 cal ops 或独立驱动。

---

## 9. 参考来源索引

> 行号以当前 `/home/mytianyi/Projects/efi/归档/工作区/ksrc/linux-7.3.4` 工作树为准。`lvts_thermal.c` 正在由 KernelThermal 修改，行号会随补丁偏移；找代码时优先用函数名/结构体名，行号仅作当前快照参考。

### vendor 源码

- `soc_temp_lvts.h:39-44`：`SET_TC_SPEED_IN_US`。
- `soc_temp_lvts.h:250-313`：device 寄存器。
- `soc_temp_lvts.h:315-410`：控制器寄存器、MSR 位。
- `soc_temp_lvts.c:122-145`：v2 温度/raw 反函数。
- `soc_temp_lvts.c:197-247`：zone id 语义（id 0 = 全最大值，id-1 = 物理 index）。
- `soc_temp_lvts.c:249-270`：device 写协议。
- `soc_temp_lvts.c:708-768`：polling/filter。
- `soc_temp_lvts.c:1133-1175`：efuse cell 拼接。
- `soc_temp_lvts.c:1198-1235`：多窗口/IRQ 映射。
- `soc_temp_lvts.c:1363-1435`：IRQ handler 与 MT6897 WA。
- `soc_temp_lvts.c:1471-1500`：thermal zone 注册。
- `soc_temp_lvts.c:1890-1948`：校准写入、init_controller_v5。
- `soc_temp_lvts.c:3390-3405`：device_enable_and_init_v6。
- `soc_temp_lvts.c:3409-3530`：count_rc 测量。
- `soc_temp_lvts.c:3607-3640`：device_identification_v2。
- `soc_temp_lvts.c:3757-3779`：`a` 系数计算。
- `soc_temp_lvts.c:4004-4100`：MT6897 域/传感器/控制器 enum。
- `soc_temp_lvts.c:4060-4177`：efuse 解码与 check_cal_data。
- `soc_temp_lvts.c:4179-4348`：MT6897 tc 设置与 lvts_data。
- `soc_temp_lvts.c:6696`：`mediatek,mt6897-lvts` 匹配。
- `mt6897.dts:1931`、`1966-1980`：devinfo/LVTS efuse cell。
- `mt6897.dts:2733-3122`：vendor thermal zones。
- `mt6897.dts:5426-5440`：LVTS 节点。
- `mt6897.dts:1176-1206`：cpuhvfs/SRAM 节点。

### mainline 7.3.4

- `drivers/thermal/mediatek/lvts_thermal.c:111-163`：结构体/全局。
- `:303-340`：SOps 与 mt7988/mt8196 公式。
- `:341-440`：`lvts_get_temp`。
- `:441-520`：`lvts_set_trips`。
- `:633-706`：sensor init / MSR 模式。
- `:718-737`：cal_offsets 解码。
- `:831-870`：calibration init。
- `:920-938`：golden temp init。
- `:942-1040`：ctrl init。
- `:1137-1175`：connect/initialize/calibrate。
- `:1180-1285`：configure（TSSEL/CALSCALE/filter/polling）。
- `:1285-1370`：start/filtered 模式。
- `:1373-1440`：domain init。
- `:1445-1512`：probe（单 reg/单 IRQ）。
- `:1514-1600`：remove/suspend/resume。
- `:1608-1645`：default conn/init cmds。
- `:1925-2185`：mt8196 控制器与 data。
- `:2187-2198`：of_match。
- `drivers/cpufreq/mediatek-cpufreq-hw.c:19-21, 60-90, 186-215, 236-260`：LUT/域解析。
- `drivers/thermal/cpufreq_cooling.c:648-673`：CPU cooling 的 `#cooling-cells` 检查。
- `drivers/thermal/devfreq_cooling.c:457, 541`：devfreq cooling 注册。
- `drivers/gpu/drm/panthor/panthor_devfreq.c:259`：panthor 自动注册 cooling。
- `drivers/nvmem/mtk-efuse.c:111-114`：`mediatek,efuse` 匹配。

### 仓库内

- `kernel/dts/base/opd2407-r215.dts:205`：cpu@200。
- `:2341-2624`：GPU OPP 表（56 档、全 750 mV）。
- `:2627-2635`：performance-controller。
- `kernel/drivers/thermal-probe/opd_lvts_probe.c`：只读探针。
- `kernel/drivers/gpu/mediatek/gpufreq/v2/include/gpufreq_mt6897.h:247-312`：GPU 65 档 vendor 表（路径在参考源码树）。

### 实机只读观测

- `0x10315000`/`0x10316000`/`0x13ff0000` 的 ID/CLKEN/MONCTL/TSSEL/CALSCALE/EDATA/MSR。
- `0x10316300`：MCU3 ID `0x84`、EDATA `0x3943/0x3946/0x3959/0x3947`、MSR 有效。
- `0x19004000`：ID/CLKEN=0。
- `0x11e80310` word0 `0x39033926`（bswap `0x26390339`，golden=57、cali_mode=0）。
- `/sys/class/thermal/thermal_zone0` = `mt6375-battery`，25.0 °C。
- CPU policy0/4/7 的 `scaling_available_frequencies`。
- GPU devfreq `443000000..1400000000`，56 档，`max_state=55`。
- `/proc/config.gz` 的 THERMAL/CPU_FREQ_THERMAL/DEVFREQ_THERMAL/STEP_WISE。
