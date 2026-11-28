# 状态与验收

更新：2026-11-28 · 基线 r220 / 内核 7.3.4 r206 / UEFI FD r214。

## 功能矩阵

| 子系统 | 状态 | 验收方式 / 证据 |
|---|---|---|
| UEFI | 可用 | 枚举 UFS/GOP/输入，LinuxBoot 读当前槽 OPDL；`dmidecode`、`hostnamectl` 正确 |
| 显示 | 可用 | `mediatek-drm` 接管 2800×2000，120 Hz；KWin Wayland `gl2`/panthor |
| 触摸 | 可用 | NT36532 多点；面板 prepare 后重下固件；`libinput` 事件正常 |
| 背光 | 可用 | 双 KTZ8866，`dual=1` 均匀；重启后亮度恢复 |
| WiFi | 基本可用 | 2.4G/5G、WPA2、DHCP、ping；单跳 4 流 654/519 Mbps |
| 蓝牙 | 可用 | BLE 键鼠；A2DP 音响出声；HFP SCO 未验 |
| 音频 | 可用 | 四扬声器、两路麦；PipeWire/UCM |
| GPU | 可用 | panthor + GPUEB；56 档 OPP；空闲 443 MHz / 负载 1.4 GHz |
| 手写笔 | 可用 | BLE 配对、电量、侧键 → uinput |
| 相机 | 可用（单流） | 前后摄 3264×2448@30；AF 锁定；libcamera/plasma-camera |
| USB-C 坞 | 部分 | source+host 键鼠/NVMe；PD 电源下 USB2 失效 |
| 充电 | 部分 | 原厂 5 V；PD 9 V / SuperVOOC 不可用 |
| 电量计 | 可用 | 原厂 ZCV + IR 补偿 + 库仑计数 |
| 关机 | 可用 | PSCI 真掉电；VBUS 在位会被充电开机 |
| suspend | 不可用 | `mtu3` 返回 `-EBUSY`，会触发看门狗；已 mask |
| 硬件视频解码 | 未完成 | VDEC 注册；VCP 固件需 UEFI 预载 |
| 双摄并发 | 不支持 | libcamera simple pipeline 单实例 |

## 当前基线产物

| 文件 | SHA256 |
|---|---|
| `output/images/boot-r220-larb29.img` | `7c030d2e0e3aa1de19ac77e61ffc50812bc3ab5b675c640b4341cf190885c354` |
| `output/images/Image-r206` | `e45fc25f202df5cc085bb428d619951e6357a5fd7af95bc658a4c05a10326a34` |
| `output/dtb/opd2407-r220.dtb` | `efec29b26694b9548d7bc268342be63fea6f35da1901235cd93feb14a5f36f30` |
| `output/images/SILICIUM_UEFI-opd2407-r214.fd` | `4d2ecd02a2e3bffcb70a03b1e04ac0d6c966fe8973a9d9fec9375ab305bf3f52` |
| 相机 `mtk-camsv.ko` | `202e0ff74963ba9991b99dcf0a08ee385780bc7ce6b8be4823c75498b8e46201` |
| 相机 `mtk-seninf.ko` | `2688e04746faef9312ca4733ae2bb15041b4051454f470baac191d8023513b9f` |
| 相机 `gt9779.ko` | `8ba1078622e42987e7a56f006bff0c73a92b4980c08e20016b9fefb52dc00ec9` |
| 相机 `hi846.ko` | `a7d475219a0270d23c4018e1367b94b59870f6aae5e6fff00610e59bf6dd6af7` |
| `cam-libcamera.sh` | `a55d4b95e9b8b70de03d193f2408a4a12206b76eddf8001b5b0d6f9152604947` |

设备上当前 WiFi 模块是 `mt7921soc fdc3db53…`（回滚目录是 `480d20b9…`）；
音频、GPU、BT 模块的校验和见 `output/SHA256SUMS`。

## 已验证的关键结论

- **槽位**：UEFI 从 `misc` 的 `bootloader_control` 读 `slot_suffix`，两个槽刷同一镜像。
  旧的“boot_a 是 UEFI、boot_b 是内核”模型自 r214 起作废。
- **UFS**：`D0b` 让内核接管 6 个门控时钟和 3 个复位；5/5 冷启动首 probe 干净。
- **内存**：`reserved-memory` 用本机 43 个 mblock 重建后，逐页写 / tmpfs / 全盘 sha256
  压测通过；`MemTotal 6.22 GiB` 是预期值。
- **相机**：mdp IOMMU 的 larb 列表不能包含 disp 的 larb13/14；否则 mdp master 永久
  deferred，larb29 的 `mmu` 为 NULL，CAMSV C resume 时 oops。r220 已改 DTB。
- **GPU**：GPUEB 的 OPP 索引是压缩索引（0=1.4 GHz、55=443 MHz）；`CMD_COMMIT(8)`
  返回成功但不生效，必须用 `CMD_FIX_TARGET_OPPIDX`。
- **WiFi**：DMA 窗口只有 20 MiB，环必须减半并封顶 TCP 队列；扫描 done 丢失后 30 s
  自愈，否则只能重启。
- **触摸**：面板每次 prepare/reset 都会清掉 NT36532 固件；必须在 modeset 之后重下。
- **关机**：`pm_power_off` 来自 PSCI，不是缺 MT6363 驱动；VBUS 在位时会被 PMIC
  充电开机，看起来像重启。

## 已知问题与临时处置

### WiFi 偶发 auth 无 ACK（P0）

约 12% 的启动出现 `wlan0` 和固件正常、扫描正常，但 2.4G/5G auth 都无 ACK。
当前由 `opd-wifi-doctor.service` 做一次关联，仍失败则按
`chip_reset → 克隆 MAC → 重载模块` 逐级恢复（每个 boot 一次）。根因调查见
工作记录 §0 第 41 条；下一步是改 `MT7921_SOC_DBDC_AUTO_BAND` 和 PHY action 校准。

### 坞 USB2（P0）

插上坞的 PD 电源时 USB 角色变成 sink+host，xHCI 被拆掉重建，USB2 端口停在
Polling。临时处置：拔掉坞电源，或用 USB3 设备。长期方案是按角色创建/销毁 xhci
子设备，并移植厂商的 PHY 断电重来流程。

### suspend（P0）

`systemctl suspend` 会让 `mtu3` 返回 `-EBUSY`，随后看门狗复位。rootfs 已 mask
`sleep/suspend/hibernate`，`logind IdleAction=ignore`。修 suspend 之前不要启用。

### 相机

- 颜色偏绿：缺 `hi846.yaml`，走未标定 AWB/CCM。
- 双流：libcamera simple pipeline 单实例，第二路 EBUSY。
- CAMSV A（disp larb14）仍然坏，已用 CAMSV C 绕开。
- `mtk_smi_larb_config_port_gen2_general()` 还没有 `larb->mmu == NULL` 保护，
  需要重编 Image；当前靠正确 DTB 避免。

### 电量与充电

PD 9 V 在原厂 Android 下可用，Linux 侧 TCPC 轮询拿不到合约；不要继续盲调寄存器，
需要原厂抓包。SuperVOOC 是私有协议，未实现。

## 回归检查

每次换 boot 镜像后至少跑：

```bash
/root/opd-boot-check.sh          # GPU/WiFi/BT/相机/DRM/触摸/音频/背光
systemctl --failed
dmesg -l err,crit,alert
```

连续重启验收用 `rootfs/overlay/root/opd-boot-check.sh`，历史上 10/10 通过
（2026-11-28，12% WiFi 失败率下置信度约 72%）。
