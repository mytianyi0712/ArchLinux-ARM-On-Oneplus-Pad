# 离散传感器（IMU / ALS / 磁力计）接入

本文记录 OPD2407 上加速度计、陀螺仪、环境光与磁力计的总线定位、驱动实现和验证方法。
闪光灯仍未接入，见文末「未完成」。

## 1. 总线定位结论

原厂把这三颗传感器挂在 **SCP（sensor hub）** 的控制器上，而不是 AP 的 I2C/SPI。
mainline 没有 SCP 客户端，因此 AP 侧直接把同一组引脚当 GPIO 用，软件模拟总线。
引脚编号是 pinctrl 编号；Linux GPIO 全局号 = **512 + pinctrl 编号**。

| 传感器 | 型号 | 总线 | 引脚（pinctrl / 全局 GPIO） | 地址/模式 | 实测 |
|---|---|---|---|---|---|
| 加速度计 + 陀螺仪 | BMI3xy（BMI323 兼容变体） | SCP SPI1 | 54/55/56/57（566/567/568/569） | SPI mode 0，CS0 | 芯片 ID `0x41`，ACC_CONF `0x28`、GYRO_CONF `0x48` 均与 BMI323 默认值一致 |
| 环境光 / 色温 | STK37660 | SCP I2C3 | 171/172（683/684） | `0x48` | PDT_ID `0x25`（`0x3e`），ALS 数据正常 |
| 磁力计 | MXG4300 | SCP I2C0 | 165/166（677/678） | `0x0c` | 芯片 ID `0x0043`（`0x50`），三轴数据正常，合矢量约 39 µT |
| 环境光（未贴装） | TCS3408 | SCP I2C3 | 171/172 | `0x39` | 无 ACK |

被排除的总线：SCP i2c1（167/168）、i2c2（169/170）、i2c4（141/142）、i2c5（135/136）、
i2c6（50/51），AP i2c0（137/138，实为 SC8547 充电从机）、AP i2c1（139/140）。
vendor devinfo（`dtbo_a-e01-id1-rev0.dts`）里的 `i2c_num` 是 SCP 总线编号，不是 AP 的。

## 2. 为什么用 bit-bang

- SCP 的 I2C/SPI 控制器属于 SCP 子系统，AP 无法直接访问；SCP 固件（`scp.elf`）里才有
  `bmi3xy` / `stk37600` / `i2c-mtk` / `spi-mtk` 驱动。
- DTB 只剩 265 B（UEFI 硬限制 64 KiB），不能为 AP 侧再扩控制器节点。
- 这些引脚在 mainline 下默认就是 GPIO 功能，直接读写 PIO 寄存器即可。

驱动把引脚和地址做成模块参数，默认值就是上表；换板/换脚时 `insmod opd-sensors.ko spi_ck=... als_scl=...` 即可。

## 3. 驱动实现

源码：`kernel/drivers/sensors/opd-sensors.c`，产物：`output/modules/sensors/opd-sensors.ko`，
开机由 `rootfs/overlay/etc/modules-load.d/opd-sensors.conf` 加载。

- **SPI**：mode 0，`0x80|reg` + 1 个 dummy + 数据；BMI3xy 复位（`CMD=0xdeaf`）后需要一次
  dummy 读才会切到 SPI 协议。
- **BMI3xy**：只实现 direct mode 需要的寄存器子集，ACC/GYRO 配置为 high-performance、
  100 Hz、±2 g / ±125 dps。芯片 ID 低字节本机为 `0x41`（Bosch 社区称其为与 BMI323
  同封装但未公开的型号），寄存器映射与 BMI323 一致，因此按 `0x41`/`0x43` 都接受。
- **I2C**：约 100 kHz 软件时序；STK37660 先读 `FLAG(0x10)` 的 `FLG_ALS_DR` 再突发读
  `0x13..0x1c`（F/R/G/B/C，16 位大端）。
- **MXG4300**：I2C0 `0x0c`，初始化按原厂 SCP 驱动顺序：写 `0x11=1`（自清零）、
  `0x10=0x40`（power-down）、`0x10=0x46`（连续约 20 Hz）。每次读突发 `0x01..0x08`，
  前 6 字节为 X/Y/Z 的 **16 位大端有符号数**，后 2 字节丢弃。
- **IIO 通道**：
  - `bmi3xy`：`in_accel_{x,y,z}`、`in_anglvel_{x,y,z}`、`in_temp`
  - `stk37660`：`in_illuminance`、`in_intensity_{red,green,blue,clear}`
  - `mxg4300`：`in_magn_{x,y,z}`（单位 Gauss，scale `0.0015`）

标定常数：

- 加速度 ±2 g：`598 µ m/s²/LSB`；陀螺 ±125 dps：`66 µ rad/s/LSB`。
- 温度：`T = raw/512 + 23 °C`（offset 11776，scale 0.001953125）。
- 环境光：ALSCTRL1=`0x05`（x1 增益、100 ms 积分），绿色通道 `28.4416 mLux/LSB`。

## 4. 上机验证

```bash
modprobe opd-sensors
dmesg | grep opd-sensors            # bmi3xy: chip id 0x41
cat /sys/bus/iio/devices/iio:device*/name
cat /sys/bus/iio/devices/iio:device0/in_accel_x_raw
cat /sys/bus/iio/devices/iio:device1/in_illuminance_raw
systemctl start iio-sensor-proxy
monitor-sensor                      # 应出现 accelerometer 与 ambient light
```

2026-12-02 实测：加速度三轴合矢量约 1 g；环境光随遮挡变化；`iio-sensor-proxy` 的
poll 模式能持续上报 `Light changed`。

## 5. 引脚配置的坑

- `gpio_request(165)` 返回 `-517` 不是引脚忙，而是编号越界：必须用 `512 + 165 = 677`。
- `gpiod_set_config(PIN_CONFIG_BIAS_PULL_UP)` 在本平台返回 `-524 ENOTSUPP`；
  驱动直接写 iocfg 的上拉/下拉位（`pinctrl-mt6897.c` 的 PU/PD 表）。
- 171/172、165/166 等引脚的 PD 位在偏移 `0xb0`，而 167/168 在 `0xa0`，不能统一。
- 部分总线 `i2cdetect -y -r` 会挂住；排查只用短超时的单地址读。

## 6. 霍尔开关与翻盖

翻盖检测用的是独立的 **MHA100KN 霍尔开关**，不是 MXG4300 磁力计：

| 项目 | 值 |
|---|---|
| 引脚 | pinctrl pin 1 / 全局 GPIO 513（`pinmux=0x100`，func 0） |
| 极性 | 低有效：磁铁靠近（合盖）拉低 |
| 中断 | `mt-eint` 1，双边沿 |
| 驱动 | `opd-sensors.ko` 内的 `opd-hall` 输入设备，上报 `EV_SW` / `SW_LID` |

`userspace/powerkey/opd-powerkey.py` 会 grab `opd-hall`，因此 logind 不会把合盖
变成 suspend；它把 `SW_LID=1` 映射为 `bl_power=1`（关背光），`SW_LID=0` 映射为
`bl_power=0`（亮屏）。这与电源键的“只关背光、不 DPMS”策略一致，避免停 DSI 打死
TDDI 触摸核。

验证：

```bash
grep opd-hall /proc/bus/input/devices
cat /proc/interrupts | grep opd-hall
journalctl -u opd-powerkey -f     # 合盖/开盖应打印 lid closed / wake by lid open
```

## 7. 磁力计 MXG4300

MXG4300 是海奇（Haechitech）的电子罗盘，和翻盖霍尔开关是两颗独立的器件：
**翻盖靠 MHA100KN 霍尔开关，指南针才用 MXG4300**。原厂没有公开 datasheet，
寄存器映射是从 SCP 固件 `scp.elf` 的 `oplus_mxg4300` 驱动反推、再在板上逐项验证的：

| 地址 | 含义 |
|---|---|
| `0x00` | 状态：bit0 数据就绪，bit1 数据溢出 |
| `0x01..0x06` | X/Y/Z，16 位大端有符号，`0.15 µT/LSB` |
| `0x07..0x08` | 附加字，目前恒为 0；按原厂做法一起读出后丢弃 |
| `0x10` | 控制：bit6 恒置位，其余为 OPMODE。`0x40` power-down、`0x41` 单次、`0x42/0x44/0x46/0x48/0x4c/0x4e` 连续（约 5/10/20/50/100/200 Hz）、`0x4a` 自检 |
| `0x11` | 原厂初始化写 `1`（自清零），按软复位处理 |
| `0x50` | 芯片 ID，首字节 `0x43` |
| `0x53` | 3 字节 Fuse-ROM 修调值（驱动未用，保留原始数据） |

上电默认是 power-down；切换模式前要保持在 power-down ≥100 µs，所以驱动初始化里
`0x40` 与 `0x46` 之间加了延时。实测连续模式下状态位持续为 `0x03`，数据随姿态变化，
三轴合矢量约 39 µT，符合地磁场量级。

> 数据是 **大端**。按小端解析会得到几千 µT 的假值；这一点在写驱动时最容易弄反。

```bash
cat /sys/bus/iio/devices/iio:device2/name          # mxg4300
cat /sys/bus/iio/devices/iio:device2/in_magn_x_raw
cat /sys/bus/iio/devices/iio:device2/in_magn_x_scale  # 0.001500 (Gauss/LSB)
```

`iio-sensor-proxy` 目前不上报磁力计，KDE 也没有内置指南针；该设备主要留给后续
指南针/AR 类应用，翻盖亮息屏不依赖它。

## 8. 自动旋转与自动亮度（KDE）

传感器本身正常，但 KWin 的输出配置里有两项默认关闭：

- `autoRotation` 默认是 `InTabletMode`。本机没有 `SW_TABLET_MODE`（可拆卸键盘），
  KWin 永远认为“不在平板模式”，所以屏幕不旋转。改为 `Always` 即可。
- `automaticBrightness` 默认 `false`，所以环境光只被 `iio-sensor-proxy` 读到，
  KWin 不会调亮度。改为 `true`。

配置在 `~/.config/kwinoutputconfig.json` 的 `outputs[].data[]` 里（每输出一项），
修改后重启会话生效。`iio-sensor-proxy` 必须处于运行状态（udev 会在 IIO 设备出现时
启动它）。

BMI3xy 的安装方向比 iio-sensor-proxy 假设的坐标架转了 90°：面板原生是横向
（2800×2000），传感器 +X 指向屏幕的“下方”。不加矩阵时代理会把横向持握报成
`left-up`，KWin 就把屏幕转成竖屏。用 udev 属性修正：

```
# /etc/udev/rules.d/61-opd-accel-mount-matrix.rules
ACTION=="add|change", SUBSYSTEM=="iio", ATTR{name}=="bmi3xy", \
  ENV{ACCEL_MOUNT_MATRIX}="0,1,0;-1,0,0;0,0,1"
```

`0,1,0;-1,0,0;0,0,1` 把 sensor X 映射到 device -Y、sensor Y 映射到 device +X。
加上后横向持握时代理报 `normal`，KWin 保持原生横向；转到竖屏时正常切换。

### 自动亮度的学习曲线

Plasma 6.8 的自动亮度是**学习式**的：`autoBrightnessCurve` 是一组
`[照度(lux), 亮度(0–1)]` 采样点，KWin 在你手动拖亮度滑块时，把“当前照度 → 你选的亮度”
记成一个点，再用这些点插值。所以：

- **只有一两个点时，亮度几乎不随光照变化**——这不是驱动问题，而是曲线还没长出来。
- 训练方法：在几种明显不同的光照下（全黑房间、室内、窗边、强光下）各手动调一次到舒服的
  亮度。每次调整都会新增/更新一个点，之后就会自己跟。
- 想重来：停掉 KWin，删掉 `~/.config/kwinoutputconfig.json` 里该输出的
  `autoBrightnessCurve`（或整个 `data[]` 项），再启动会话。

本机 2026-12-02 实测：`iio-sensor-proxy` 报 `ambient light 4.15 lux`，
`autoBrightnessCurve` 已有 4 个点
`[0.085, 0] [0.28, 0.45] [3.95, 0.6] [252, 1]`，自动亮度在跟。整条链路
（STK37660 → `opd-sensors` → `iio-sensor-proxy` → KWin）是通的；
如果哪天又“不跟”，先看 `monitor-sensor` 有没有 `Has ambient light sensor`。

## 9. 未完成

- **闪光灯 `flashlights_dunhuang`**：vendor 是 PWM + GPIO 的 V4L2 subdev（引脚 GPIO16 EN、
  GPIO120 FLASH/PWM），mainline 无源码；需要按 vendor ko 的行为重写成 LED class 或
  V4L2 flash，并补 PWM 通道描述。
- **电源管理**：传感器挂在 PMIC 常开轨上，驱动未做 runtime PM；suspend 后是否掉电待测。
