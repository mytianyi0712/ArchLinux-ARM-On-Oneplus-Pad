# opd2407 DTB 结构分析与重建（2026-12-09）

对象：`kernel/dts/base/opd2407-r215.dts`（冻结基线）→ `kernel/dts/opd2407-frontrear.dts`
（由 `patch-dts.py` 生成）→ `opd2407-frontrear.dtb` → UEFI checkpoint → `/sys/firmware/fdt`。

参照物：官方 `vendor_boot_b.dtb`（403,366 B，FDT 头在 offset 0x40）
反编译得到的 1,718 节点 / 799 个 distinct compatible 的 vendor 树，
以及 `vendor_boot_b_dtbo001_merged.dtb` 与 `dtbo_b/000..019.dtbo`。

## 1. 为什么不能照搬 vendor 结构

| | vendor | ours |
|---|---|---|
| 节点数 | 1718 | 577（改后 576） |
| distinct compatible | 799 | 131 |
| 顶层子节点 | 322 | 39 |
| 路径完全相同的节点 | — | 97 |

UEFI `CheckpointDxe/Checkpoint.c:479` 拒绝 `DtbSize > 0x10000` 的镜像
（`EFI_COMPROMISED_DATA`），而 struct 段实测只需要「有驱动可绑定」的 152 个种子
节点 + 引用闭包 + 祖先（293 节点）就要 72,481 B，**超过 64 KiB**。
所以这次做的是「按 vendor 的语义组织已有节点」，不是整树复制：保留我们真正
需要的子树，按 vendor 的父子关系、命名规则和属性语义摆放。

## 2. 已经改掉的错误

改前 `dtc` 直编得 65,535 B（恰好顶到 `0xFFFF`，一个字节都不能加），改后 65,374 B，
留 162 B 余量。struct 段 61,284 → 61,104，strings 4,223 → 4,214。

| # | 问题（改前） | 依据 | 改法 |
|---|---|---|---|
| 1 | `/soc@0`：有 unit address 却没有 `reg`/`ranges`，`dtc` 报 `unit_address_vs_reg` | vendor 与 mainline 都是 `soc`（无 unit address） | 改名为 `/soc`，同步 `aliases`、`__symbols__`、`chosen/stdout-path` 共 25 处 |
| 2 | `soc` 缺 `dma-ranges`，所有 soc 子设备默认按 32 位 DMA 掩码配置 | vendor `soc` 有 `dma-ranges = <0 0 0 0 0x10 0>`（40 位） | 补上同样一行 |
| 3 | `/soc/power-controller@13f91000`：`status = "disabled"`、无 phandle、无任何消费者，却与 `syscon@13f91000` 撞同一个 unit address | 节点本身不可达（没有 phandle 就没人能引用），vendor 在这个地址只有一个节点 | 删除该节点；保留 `syscon@13f91000`（phandle 0x0d，GPU EB RPC 寄存器块） |
| 4 | `pmic@4/regulators`、`second_pmic@5/regulators` 的 `reg = <0x30>` 只有 4 B，而父节点隐式 `#address-cells = 2 #size-cells = 1` → `reg_format` + 「有 reg 却没有 unit name」 | `mt6363-regulator.c:809` 的 `device_property_read_u32(dev, "reg", &base)` 说明这个 reg 是**寄存器基址**，不是地址空间 | 给 `pmic@4`/`second_pmic@5` 补 `#address-cells = <1>; #size-cells = <0>;`，节点改名 `regulators@30`。驱动读到的仍是 0x30 |
| 5 | `mt6685_mfd` 有 `reg = <0x09 0x00>` 却没有 unit name | — | 改名 `mt6685_mfd@9`，同步 `__symbols__/dcxo` |
| 6 | `reserved-memory/consys-emi@8cc00000` 的 reg 是 `0x8ca00000`；`wifi-emi@8d900000` 的 reg 是 `0x8d700000` | 名字里的地址必须等于 reg 首地址 | 改名 `consys-emi@8ca00000`、`wifi-emi@8d700000`（两个区间首尾相接，8ca00000+d00000 = 8d700000，无重叠） |
| 7 | `reserved-memory/framebuffer@fc16f000` 与根 `framebuffer@fc16f000` 的 reg 都是 `0xf93af000` | 同上 | 两处都改名 `framebuffer@f93af000` |
| 8 | `/soc/usb-phy@11e40000` 的 reg 是 `0x11e43000`；子节点 `usb3-phy0@11e43000` 的 reg 是 `0x11e43400` | vendor 同样错位（`usb-phy0@11e40000` / `usb3-phy0@11e43000`），但 unit address 应当等于 reg | 改名 `usb-phy@11e43000`、`usb3-phy0@11e43400`；`usb2-phy0@11e40000`（reg 0x11e40000）本来就对 |
| 9 | `/soc/consys@18000000` 的 reg 是 `0x18001000`（vendor 写 `0x10001000`，与名字差 0x8000000，是 vendor 笔误） | 驱动以 reg 为准绑定成功 | 改名 `consys@18001000`，`__symbols__/consys` 同步 |
| 10 | `/soc/vcp@1ec00000` 的 reg 首地址是 `0x1ea00000` | vendor 继承来的错位 | 改名 `vcp@1ea00000` |
| 11 | `connfem`、`clock-pmif-sys`、`clock-pmif-tmr`、`clock-spmimst-mux`、`vcp-vdec-dma`、`vdec-ube-dma` 六个**不可寻址**节点直接挂在 `simple-bus` 下 → `simple_bus_reg: missing or empty reg/ranges` | vendor 把 `connfem` 放在根节点；另外五个是我们自己加的虚拟设备 | 全部移到根节点（`connfem` 及其 7 个子节点随之移动）。功能不变：根节点同样会被 `of_platform_populate` 填充 |
| 12 | `syscon@1c001000` 上的 `#address-cells/#size-cells` 无任何用处（唯一子节点 `power-controller` 没有 reg） | — | 删除这两个属性 |

## 3. 查过但**不是**错误的项

- **`power-domain@16` 里套 `power-domain@17`**：看着像嵌套错误，其实合法。
  `mtk-pm-domains.c:1074` 的 `scpsys_add_subdomain()` 会递归下钻，父域 id 取自
  父节点自己的 `reg`（0x10），子域 0x11 由 `pm_domain_add_subdomain` 挂上去；
  设备上 `seninf-top`/`camsv`/`smi-cam-*` 都在用 `<&scpsys 0x11>`，而且真的绑定了。
  唯一的问题是子节点没有声明 cells，`reg = <0x11>` 被按默认的 2/1 解释 → 给
  `power-domain@16` 补 `#address-cells = <1>; #size-cells = <0>;` 即可。
- **410（现 392）条 `clocks_property` / `iommus_property` / `power_domains_property` 之类**：
  dtc 对**源码里手写的数字 phandle**存在检查盲区。最小用例
  （`phandle = <0x34>` + `clocks = <0x34 0x1a>`）同样报警，而写成
  `clocks = <&clk 0x1a>` 零警告；vendor 原样重编也会产生 2,375 条同类警告。
  这些警告不代表 phandle 表错乱——见下一条。
- **phandle 完整性**：按「提供方 `#*-cells` 跳格」的 pair-aware 遍历，
  改后 576 节点 / 186 个 phandle / **悬空引用 0**。这是 `scripts/check-dts.py`
  每次都会重算的硬指标，不依赖 dtc。
- **`i2c-pio` 的 `mediatek,scl-gpio = <0x93>`**：`<0x93>` 是裸 GPIO 号 147，
  `i2c-mtk-pio.c:547` 用 `of_property_read_u32()` 读，不是 phandle。
  改成 `<&pio ...>` 反而会读错。
- **`wifi@18000000` / `bt@18000000` 撞 unit address**：两个节点是同一个 connsys
  块的两个视角，vendor 树里同样是这一对，且两边都有各自的驱动按 compatible 绑定。
  保留。
- **`reserved-memory/framebuffer` 占 0x6c50000（113 MB）**：不是笔误。
  `firmware/degasPkg/Include/DegasDisplay.h:11` 与 `MemoryMapLib.c:47` 写的
  LK mblock 就是 `start 0xf93af000, size 0x6c50000`，与官方分区表一致；
  设备 `/proc/iomem` 里也是 `f93af000-ffffefff : reserved`。只错名字，不改大小。
- **`memory@40000000` 写 8 GiB 而 vendor 写 1 GiB**：vendor 那份是占位值，
  由 bootloader 改写；设备实际 `MemTotal` 7.28 GiB，运行 FDT 里也是 8 GiB。
- **`dsi@1420d000` 的 `avoid_unnecessary_addr_size`**：该节点只有一个子节点
  `ports`，`ports` 自己不带 reg，但它下面的 `port@0/port@1` 都有 reg。
  dtc 只看一层，属启发式误报。

## 4. 设备侧需要同步的四处

改名 `/soc@0` → `/soc` 会打断所有把路径写死的代码，这些都已改好，但必须重新部署：

| 文件 | 改动 |
|---|---|
| `kernel/drivers/camera/mtk-camsv.c:1490` | 新增 `camsv_soc_node()`：先找 `/soc`，找不到再退回 `/soc@0`；`camsv_pdev_by_addr()` 与 `mtk_camsv_map_phys()` 都走它 |
| `kernel/drivers/backlight/opd-ktz8866-bl.c:62` | `node_path` 之外新增 `node_path_alt`（旧的 `/soc@0/...`），`opd_bus_lookup()` 二级回退 |
| `rootfs/overlay/usr/lib/opdface/opdface.py:31` | 新增 `_dt_camera_name()`：看 `/sys/firmware/devicetree/base/soc` 是否存在，在 `soc` 与 `soc@0` 之间自动选；`OPDFACE_CAMERA` 环境变量仍可覆盖 |
| `rootfs/overlay/usr/bin/opd-record:29-30` | 同样的判定挑 `/base/soc` 或 `/base/soc@0`，不再写死（`opdface.py` 之外唯一的 shell 消费者） |

两个模块已在本机重新编译通过（`make -C tmp/linux-7.3.4-r236 ARCH=arm64 LLVM=1
M=... modules`），新 DTB 必须和新模块一起上机：只刷 DTB 会让背光与前摄找不到节点。
`opdface.py` 在 rootfs overlay 里，改完要重新打包 initramfs/rootfs。

两个脚本刻意做成自适应而不是单向改名：镜像与 DTB 的版本一旦错开，前摄路径仍然
能落到正确的那个节点，回退 DTB 也不必再改脚本。

另外（上机前的观察）：设备当时的 `/sys/firmware/fdt`（65,657 B）比仓库里的 DTB 旧——它缺
`soc/i2c@11cc2000/sc8547a@6f` 的 `switch-ctrl-gpios`/`dpdm-switch-gpios` 两个属性，
其余节点集完全相同。也就是说 sc8547a 的这两根线到现在还没真正上过机。

## 5. 上机结果（2026-12-09 17:22）

镜像 `output/images/boot-r250-dtb-soc.img`（`ad3de892…`，内核字节未变）由 ssh +
`dd` 写入 `boot_a`，`boot_b` 保持 r249；`/root/boot_a.r249.img` 是回退副本。重启后：

| 检查 | 结果 |
|---|---|
| `/sys/firmware/fdt` | 65,580 B（UEFI 往 `chosen` 里补了几个属性），根节点是 `soc`，`connfem` 在根上 |
| dmesg 路径 | 全部 `/soc/...`；`probe with driver ... failed` 只剩既有的 `efi-framebuffer -16` |
| 背光 | `opd-bl: i2c6: /soc/i2c@11280000 -> adapter 6`、`i2c11: /soc/i2c@11b73000 -> adapter 11`，`opd-ktz8866` 就绪 |
| 相机 | `mtk-camsv` 开机即加载，`1a101000/1a102000.camsv` probe 成功，larb/sub-comm 基址来自 DTB，`/dev/video0..3` 齐全 |
| 采集 | `opd-record 1 1280x720 前` 出片 1.1 MB，libcamera 报的 camera 名正是 `/base/soc/i2c@11cc1000/camera@21` |
| 保留内存 | `consys-emi@8ca00000`、`wifi-emi@8d700000`、`framebuffer@f93af000` 都按新名字映射，`/proc/iomem` 的 `f93af000-ffffefff reserved` 不变 |

发布的 DTB 落在 `output/dtb/opd2407-r250-dtb-soc.dtb`（`6f587a21…`，65,374 B），
已进 `output/SHA256SUMS`。

## 6. 校验方法

```
kernel/dts/patch-dts.py          # 由 base 生成 frontrear.dts + .dtb
scripts/check-dts.py [-v]        # 尺寸上限 / phandle 完整性 / 结构化 dtc 警告
```

当前结果：

```
total 65374 B (struct 61104 + strings 4214 + header 56), limit 65536, headroom 162
nodes 576, phandles 186, dangling references 0
dtc warnings: 392 total        (全部是数字 phandle 检查盲区)
OK
```

`check-dts.py` 的 `STRUCTURAL` 集合刻意只保留 dtc 能证明的类别
（`reg_format` / `unit_address_vs_reg` / `simple_bus_reg` /
`avoid_default_addr_size`），另外三类误报的排除理由写在脚本注释里。
