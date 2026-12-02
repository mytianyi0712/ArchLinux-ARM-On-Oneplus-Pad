# Wi-Fi 随机认证失败与校准缓存：操作记录

本文记录 2026-11-29 对 OPD2407 Wi-Fi「冷启动随机不可用」问题的定位、修复、上机验证与回滚方式。结论基于实机日志、官方 Android 驱动对照和本地 mt76/mt7921soc 代码审阅。

> **2026-12-02 更正**：本文当时把认证失败归因于「校准负载值错误」，这个结论已被后续 20+ 次冷启动采集推翻。失败与健康 boot 的 176 KB payload 差异（约 5 KB）小于健康 boot 之间的自然差异（6–7 KB），PMIC 全量寄存器也没有超出噪声；真正相关的是 **BT 先于 Wi-Fi 初始化共享 connsys**。
>
> 12 轮正常冷启动失败 2 次（16.7%）；BT 不加载 20/20、Wi-Fi 关联后再加载 BT 20/20、用 `softdep btmtkbeif pre: mt7921soc` 保证 Wi-Fi 先 probe 20/20，全部通过。修复见 `/etc/modprobe.d/zz-opd-wifi-first.conf`，数据见 `../tmp/audit-fix/reports/wifi-auth-r3.md`。
>
> 本文其余部分保留为**校准缓存功能本身**的实现与验证记录：缓存仍然有效，用于避免每次启动重复完整校准，但它不是认证失败的修复。

## 1. 现象与结论

**现象**：约 12% 的冷启动中，`wlan0`、固件和扫描都正常，但连接 AP 时认证帧收不到响应；某些启动能关联却拿不到 IPv4。表现上容易被误判为「信号强度归零」或「密码错误」。

**根因**（2026-11-29 当时的结论，已被 2026-12-02 的数据推翻，见文首更正）：ROM 每次启动重新执行 EMI 校准，返回的 176128 字节校准负载可能「结构完整但校准值错误」。旧驱动只校验 MCU 响应头（magic/version/tag/event/status/`emi_addr`/`emi_len`），不校验 EMI 里的负载，于是坏校准被当作成功结果启动固件，RF/TX 异常直到整机重启才恢复。

**关键区分**：密码错误和校准失败发生在不同阶段，不能用同一个 `auth` 关键字判断。

| 场景 | 802.11 auth | 关联 | 4 次握手 | 典型日志 |
|---|---|---|---|---|
| 健康启动 | 成功 | 成功 | 成功 | `authenticated` / `associated` / `CTRL-EVENT-CONNECTED` |
| 坏校准 | 发出 3 次，无响应 | 从不发生 | 从不发生 | `send auth ... (try 1/3..3/3)` → `authentication with ... timed out` |
| WPA2 密码错误 | 成功 | 成功 | 失败 | `authenticated` / `associated` → `Reason: 15=4WAY_HANDSHAKE_TIMEOUT`、`WRONG_KEY` |

因此，**WPA2-PSK 密码错误不会产生 auth timeout**：auth 帧本身是开放的，AP 会先回 auth response；密码错误死在后续 4 次握手。只有 WPA3-SAE/OWE/Enterprise 或安全配置不匹配时，密码类失败才可能出现在 auth 阶段，但仍应带有 auth/assoc 响应或 4 次握手证据，而不是「3 次 auth 全部静默超时」。

WPA2 密码错误的实测日志（2026-11-29）：

```text
wlan0: authenticate with 04:67:61:90:c8:bf
wlan0: send auth to ... (try 1/3)
wlan0: authenticated
wlan0: associate with ...
wlan0: RX AssocResp ... status=0
wlan0: associated
wlan0: deauthenticated ... (Reason: 15=4WAY_HANDSHAKE_TIMEOUT)

wpa_supplicant: WPA: 4-Way Handshake failed - pre-shared key may be incorrect
wpa_supplicant: CTRL-EVENT-SSID-TEMP-DISABLED ... reason=WRONG_KEY
```

坏校准启动 `67344443-c6ce-4884-878b-17f7af4cb988` 的日志：

```text
wlan0: send auth to 04:67:61:90:c8:bf (try 1/3)
wlan0: send auth to 04:67:61:90:c8:bf (try 2/3)
wlan0: send auth to 04:67:61:90:c8:bf (try 3/3)
wlan0: authentication with 04:67:61:90:c8:bf timed out
...
wlan0: authentication with 04:67:61:90:c8:be timed out
```

该启动中 `authenticated`、`associated`、4 次握手和 deauth 均未出现；`chip_reset` 重新校准后仍是同一坏负载。

## 2. 与官方 Android 驱动的对照

对照 MediaTek gen4m/mt6897 官方 WLAN 驱动（`connectivity/wlan/core/gen4m`）：

- **auth 无响应**：`saa_fsm.c:829-845` 产生 `STATUS_CODE_AUTH_TIMEOUT`，按 `TX_AUTH_ASSOCI_RETRY_LIMIT=2` 重试，AIS 约 7 s 后 `WLAN_STATUS_JOIN_FAILURE`；**不会**触发 FW reset、RF reset 或重新校准。
- **密码错误**：auth/assoc 正常完成，4 次握手由 supplicant 处理，AP 回 reason 15；vendor 记为 `DISCONNECT_REASON_CODE_DEAUTHENTICATED`，不是 `JOIN_FAILURE`。
- **预校准**：`pre_cal.c:723-745` 在固件启动前决定 `FORCE_CAL 0x01` 或 `USE_BACKUP 0x02`；完整 176 KB 结果只放内核 RAM，**不跨重启持久化**；跨重启只有 2 KB RF-CR 表交给 ATF。
- **校验**：`FORCE_CAL + SUCCESS` 被 vendor 无条件接受；只有 `USE_BACKUP` 返回 `RECAL` 才是 ROM 对缓存的校验。vendor 本身也存在「强制校准结果无法校验」的盲区。

本项目在 vendor 机制上做了扩展：把一次健康启动的完整负载持久化到 `/lib/firmware/mediatek/mt6897/opd-wifi-cal.bin`，下次启动用 `USE_BACKUP 0x02` 恢复；ROM 返回 `RECAL` 时回退到强制校准。**这不是 vendor 的原生行为**，安全性依赖 ROM 的 `USE_BACKUP`/`RECAL` 校验。

## 3. 改动清单

| 文件 | 改动 |
|---|---|
| `kernel/patches/05-net-wireless.patch` | 更新为测试用 live 基线 |
| `kernel/patches/05b-wifi-calibration-cache.patch` | 新增完整 176128 字节校准缓存；`CAL1` 容器（magic/version/ofs/len/crc/flags/payload）；`USE_BACKUP 0x02` 恢复；`0x82/0` 接受、`0x82/2 RECAL` 视为重新校准；debugfs `/sys/kernel/debug/mt7921soc/cal_cache` |
| `drivers/net/wireless/mediatek/mt76/mt7921/soc_mcu.c` | `mt7921_soc_cal_read()`、`mt7921_soc_cal_cache_load()`、`mt7921_soc_phy_action(dev, use_backup)`、debugfs read fop |
| `.../mt7921/soc.h` | `cal_blob`/`cal_cache_blob`/`cal_ofs`/`cal_cacheable`/`cal_mutex` 等字段 |
| `.../mt7921/soc.c` | 初始化/清理缓存；创建 `/sys/kernel/debug/mt7921soc/cal_cache` |
| `rootfs/overlay/usr/local/sbin/opd-wifi-doctor` | 健康 IPv4 + RSSI > -75 dBm 才保存缓存；失败时删除缓存并最多重启 2 次；新增 `security_suspected()`，识别 `Reason: 15`/`WRONG_KEY`/4 次握手失败并**不**删缓存、不重启 |
| `rootfs/overlay/etc/systemd/system/opd-wifi-doctor.service` | `TimeoutStartSec=600` |
| `.../opd-wifi-doctor.service.d/10-campaign.conf` | 用 `[Service] ExecCondition=` 只在 capture 服务真正运行时跳过 doctor；遗留 campaign 文件不再静默禁用 doctor |
| `docs/status.md`、`docs/troubleshooting.md`、`docs/build.md`、`kernel/README.md`、`README.md`、`rootfs/README.md` | 同步根因、操作方式、密码错误区分与构建说明 |

内核关键数据结构：

```c
struct mt7921_soc_cal_cache {
    __le32 magic;    /* 'CAL1' */
    __le32 version;
    __le32 ofs;      /* ROM 返回的 EMI 偏移 */
    __le32 len;      /* 176128 */
    __le32 crc;      /* crc32_le(~0, payload, len) */
    __le32 flags;
    u8 payload[];
} __packed;
```

## 4. 上机验证

| 验证 | 结果 |
|---|---|
| 新模块编译 | 5 个 `.ko`，0 warning / 0 error，vermagic 匹配 |
| 缓存恢复 | 8 次带缓存启动全部 `event 0x82, status 0`，0 次 auth timeout |
| 自动保存 | 首次无缓存启动后 doctor 自动保存 `176152` 字节（24 字节头 + 176128 负载），magic `CAL1` |
| 缓存损坏 | 破坏 magic 后被本地校验拒绝，回退强制校准，WiFi 正常 |
| 随机 auth 失败 | 抓到一次真实失败；doctor 删除缓存并重启，恢复成功 |
| 错误密码对照 | WPA2 错误 PSK 完成 auth/assoc，4 次握手失败（reason 15/WRONG_KEY），未触发 auth timeout |
| stale capture 标志 | capture 不活跃时 doctor 正常运行；capture 活跃时正确跳过 |
| 最终设备 | `wlan0 10.0.0.202/24`，RSSI 约 -39 dBm，网关 ping 4/4 |

## 5. 操作记录（时间线）

1. **复现**：在多启动循环中抓到 boot `67344443`；新驱动、auth 无响应、`chip_reset` 后仍失败。
2. **定位**：对比失败/健康启动的完整 176 KB 校准负载；`crc4k` 不足以区分（健康启动也可能出现同一前 4 KB 形态），必须看完整负载。
3. **格式**：对照 vendor `pre_cal.c`/`mt6897.c`，确认负载为 `{u32 cal_crc; u32 n_cr; {addr,value1,value2}[n_cr]; FW data}`，`USE_BACKUP`/`RECAL` 是 ROM 唯一的缓存校验路径。
4. **实现**：`05b` 完整缓存 + `USE_BACKUP`；首次启动无缓存时仍强制校准。
5. **用户态**：doctor 在健康 IPv4 + RSSI > -75 时保存；失败删缓存、最多重启 2 次；随后补充 `security_suspected()`，避免把密码错误当校准故障。
6. **落盘**：`05` 更新、`05b` 新增；doctor/service/drop-in/文档同步；设备上验证 auto-save、缓存恢复、损坏回退、stale flag 和错误密码对照。
7. **遗留**：干净 7.3.4 上 `11-drivers-other.patch` 的 `efi/libstub/fdt.c` hunk 已被上游包含，构建脚本会在 11 停下；与本次 Wi-Fi 改动无关，未修改。

## 6. 部署与回滚

部署：

```bash
# 1. 重新编译内核/模块（05b 随 05 一起应用）
./scripts/build-kernel.sh /path/to/linux-7.3.4
./scripts/build-modules.sh /path/to/linux-7.3.4

# 2. 同步 rootfs 覆盖层并重载 systemd
sudo rsync -aHAX rootfs/overlay/ root@<tablet-ip>:/
ssh root@<tablet-ip> 'systemctl daemon-reload && systemctl enable --now opd-wifi-doctor.service'
```

首次启动没有缓存，驱动会强制校准；健康连接（IPv4 且 RSSI > -75 dBm）后医生保存缓存。后续启动应看到：

```bash
journalctl -k -b | grep -E 'saved calibration cache|restore saved calibration|cal cacheable|PHY action|backup recalibrated'
cat /sys/kernel/debug/mt7921soc/cal_cache >/dev/null   # 可读即存在
ls -l /lib/firmware/mediatek/mt6897/opd-wifi-cal.bin
tail -n 50 /var/log/opd-wifi-doctor.log
```

回滚：

```bash
# 删除缓存，强制下一次启动重新校准
rm -f /lib/firmware/mediatek/mt6897/opd-wifi-cal.bin

# 回滚到旧内核模块（使用安装时的备份）
# 或从 main 中移除 05b 后重新编译
```

## 7. 残余风险

- **首次启动仍可能失败**：缓存尚未生成时，ROM 仍可能给出坏校准；doctor 最多重启 2 次，用尽后不再自动重启，避免开机循环。
- **缓存是设备专属**：`/lib/firmware/mediatek/mt6897/opd-wifi-cal.bin` 不应跨设备复制。
- **未绑定 manifest/温度**：当前缓存只校验 offset/len/CRC，不包含固件 manifest 或校准温度；ROM 的 `RECAL` 能兜住不可用缓存，但兜不住「CRC 有效但温度差异过大」的情况。
- **`RECAL` 未在硬件上实际出现**：测试中的坏 blob 先被本地 magic/CRC 拦截，ROM 级 `0x82/status 2` 未复现；代码按 vendor 语义处理。
- **credential guard 是 journal 级正则**：未绑定 `wlan0`/当前 BSS；同一次启动中别处若出现 `Reason: 15`，可能误抑制校准恢复。该情况在沙箱中已验证正常路径，但仍是残余风险。
- **`11-drivers-other.patch` 既有构建问题**：干净 7.3.4 上会因上游已包含 `fdt.c` 改动而报 “previously applied”；未在本次范围内修改。

## 8. 相关文档

- [硬件支持状态](status.md)
- [常见问题与排查](troubleshooting.md)
- [内核构建与补丁](build.md)
- [内核补丁说明](../kernel/README.md)
- [rootfs 覆盖层说明](../rootfs/README.md)
