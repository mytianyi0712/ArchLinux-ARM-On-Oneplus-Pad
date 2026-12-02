# WiFi/BT 掉线现场采集（`scripts/wifi-capture`）

在设备出现“扫描正常但认证一直无 ACK / 连上无 IP / 掉线”时，把射频前端供电、
PMIC RC 寄存器、固件功率/队列状态、驱动与 NetworkManager 日志**只读**落到
持久分区，并继续重启循环直到复现。失败轮次可以随时重启，下一次启动后由主机
取回证据，不需要手动转储。

这套工具就是 §21.7 定位“BT 先给共享 connsys 上电 → WiFi 走 `add_radio` →
约 17% 冷启动 TX 无 ACK”时使用的采集器；修复本身在
`rootfs/overlay/etc/modprobe.d/zz-opd-wifi-first.conf`。

> 采集器只读，不改驱动状态；它唯一的“动作”是在 NetworkManager 空闲时执行一次
> `nmcli connection up`，复现正常激活刺激。campaign 期间会临时停掉
> `opd-wifi-doctor`，否则 doctor 的 chip_reset/换 MAC/重载会把现场毁掉。

## 目录

```text
scripts/wifi-capture/
├── README.md
├── rootfs/                                 部署到设备的 payload
│   ├── usr/local/sbin/opd-wifi-capture
│   └── etc/systemd/system/
│       ├── opd-wifi-capture.service
│       └── opd-wifi-doctor.service.d/10-campaign.conf
└── tests/
    ├── deploy.sh              部署 + 备份 + 当前 boot 冒烟测试（不重启）
    ├── reboot_capture.sh      重启循环，逐轮取回现场，失败即停
    ├── collect.sh             随时取回设备上的全部 capture
    ├── wait_and_fetch.sh      等设备重新上线后取回，并自动对比失败/健康 boot
    ├── stop_campaign.sh       结束 campaign，恢复 doctor
    ├── setup_wifi_first.sh    安装正式的 WiFi-先于-BT 软依赖
    ├── setup_bt_delayed.sh    BT 实验：blacklist，等关联后再加载
    ├── order-report.py        逐 boot 核对 radio 3/0、PHY 校准与关联顺序
    └── summarize.py           单个或对比两个 boot 目录的关键状态
```

`opd-wifi-capture` 每个 boot 写 `/var/log/opd-wifi-capture/<boot_id>/`：

- `meta`、`verdict`、`timeline`；
- `snap/*.txt`：NM/link/addr、VANT18/VCN33 等 regulator、MT6368 RC 寄存器、
  `0x1C00D004`（RC 模式位）、扫描缓存、xmit-queues、tx_stats、station dump、dmesg；
- `kernel-boot.log.gz`、`journal-full.log.gz`、`cal-boot.bin` + `cal-info`、
  `pmic-0-04-regulator.txt` / `pmic-0-05-regulator.txt`；
- 判定：`connected` / `failed`（认证超时）/ `no_ip`（关联 60 s 无 IPv4）/
  `no_wlan0`。

## 使用

脚本默认连接 `root@10.0.0.202`，使用 `~/.ssh/opd2407_ed25519`。在仓库根目录：

```bash
scripts/wifi-capture/tests/deploy.sh          # 部署并冒烟测试当前 boot
scripts/wifi-capture/tests/reboot_capture.sh 30
RM_CAL=1 scripts/wifi-capture/tests/reboot_capture.sh 10   # 每轮删校准缓存
scripts/wifi-capture/tests/collect.sh         # 任何时候取回全部现场
scripts/wifi-capture/tests/stop_campaign.sh   # 结束并恢复 doctor
```

`reboot_capture.sh` 会在首次失败时停下并保留现场；设备保持失败状态，直接重启
即可，下一次启动后用 `collect.sh` 取回。默认日志写到本目录的 `logs/`
（已 gitignore），可用 `OPD_WIFI_CAPTURE_LOGS` 覆盖。

## 分析

```bash
python3 scripts/wifi-capture/tests/summarize.py <failed-boot> <healthy-boot>
python3 scripts/wifi-capture/tests/order-report.py logs/capture-2026*
```

对照四组值：

1. `verdict` / `timeline`：是否 `failed`，token 序列与每次 `send auth` 的先后；
2. `regulators` + MT6368 `0x1bfa/0x1c97/0x1ca5`（SW_OP_EN）与 `0x1bf8/0x1bf9`
   （RC OP_EN）：失败时射频前端供电是否还在；
3. `info` 的 `txpower` 与 `scan_cache`：失败时是否变成 64 dBm / 掉到 0；
4. `kernel-boot` 里的 `PHY action`、`calibration data`、`firmware running` 与
   `channel privilege` / `send auth` 时序，与健康 boot 是否不同。

### 掉线原因判读（WiFi auth vs 内核 hang）

- 只有 `failed` / `no_ip`，但内核日志持续、SSH 或串口仍能响应 → 偏 WiFi 认证/关联；
- `no_wlan0` 且 `journal-full.log.gz` 在掉线前突然截断、无新内核行 → 偏内核 hang /
  整机复位，应同时检查 `/sys/fs/pstore` 与上一次 boot 的 `dmesg`；
- `timeline` 里出现 `TX stalled` / `WF restart` → 驱动看门狗路径，直接看
  `kernel-boot.log.gz` 的 `mt7921` 段。

## 回滚

```bash
scripts/wifi-capture/tests/stop_campaign.sh
# 完全移除设备侧文件：
ssh ... 'rm -f /usr/local/sbin/opd-wifi-capture \
  /etc/systemd/system/opd-wifi-capture.service \
  /etc/systemd/system/opd-wifi-doctor.service.d/10-campaign.conf; systemctl daemon-reload'
```

部署前备份在设备 `/root/opd-wifi-capture-backup-<timestamp>.tar`。

## 2026-12-02 结论（摘要）

`RM_CAL=1` 冷启动矩阵：

| 条件 | 轮数 | 失败 |
|---|---|---|
| 正常（BT 先） | 12 | 2（16.7%） |
| BT 不加载（WiFi 唯一） | 20 | 0 |
| WiFi 关联后再加载 BT | 20 | 0 |
| `softdep btmtkbeif pre: mt7921soc` | 20 | 0 |

关键不是“BT 必须晚于 PHY 校准”，而是 **WiFi 必须先走 `first_power_on`**；BT 先
上电时 WiFi 作为第二个 radio 走 `add_radio`，约 17% 会留下 TX 无 ACK 的状态。
完整证据见 `审计-代码缺陷.md` §21.7 与
`tmp/audit-fix/reports/wifi-auth-r3.md`；历史日志在
`归档/工作区/wifi-txcap-20261128/`。
