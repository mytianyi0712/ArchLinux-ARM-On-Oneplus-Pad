# kernel/drivers/touch — 已停用的旧版触摸驱动（仅留档）

本目录**不参与构建**。当前发货的 NT36532 触摸驱动随 `03-display.patch`
编译，源码位置是集成树里的：

```text
drivers/gpu/drm/panel/opd-touch-p1.c   （合并版，含 pen/TDDI 固件缓存/probe 互斥）
drivers/gpu/drm/panel/opd-tddi.c
drivers/gpu/drm/panel/panel-novatek-nt36532-main.c
```

产物是和面板驱动一起编出来的 `opd-touch-p1.ko` 与
`panel-novatek-nt36532.ko`。

## 为什么停用

- 本目录里的 `opd-touch-p1.c.deprecated-r215` 是 r215 单摄版本地副本，比补丁里的合并版落后
  约 532 行：合并版新增的 pen input、TDDI 固件缓存/重载、probe 互斥、VOSEL
  双编码等内容它都没有。
- 两份都编的话会得到两个 `opd-touch-p1.ko`，加载后争抢同一个
  `spi:NVT-ts-spi` modalias，内核报 `Driver already registered`。旧副本没有
  TDDI 重载，误装后每次面板 `prepare` 清空固件就再也不会重新下发，直接表现
  为触摸失效。

## 现在的保护

- `scripts/build-modules.sh` 的目录列表里已经没有 `touch`。
- 本目录的 `Makefile` 只有一句 `$(error ...)`，`make M=kernel/drivers/touch
  modules` 会直接报错退出，不会产出一个可被误装到设备的 `.ko`。
- `opd-touch-p1.c.deprecated-r215` 与 `panel-main.diff` 只作为历史对照保留
  （后者是当年把触摸逻辑并入面板驱动的对比 diff）。

要改触摸驱动，请改集成树里 `drivers/gpu/drm/panel/` 下的合并版，然后由主会话
从集成树重新生成 `03-display.patch`；不要再改这个目录。