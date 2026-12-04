# 前摄人脸解锁

OPD2407 没有指纹，也没有 TPM。这里用前摄做一套人脸认证，覆盖三个入口：

- `sudo`（以及任何走 PAM 的提权）；
- KDE 锁屏（kscreenlocker）；
- KWallet 解锁——PAM 认证成功时把登录口令写进 `PAM_AUTHTOK`，`pam_kwallet5` 直接拿来开钱包。

对外还提供一层 **fprintd 兼容的 D-Bus 接口**（`net.reactivated.Fprint`），凡是支持“指纹解锁”的现有程序，不需要改代码就能把前摄当成生物识别设备使用。

## 组成

| 路径 | 作用 |
|---|---|
| `usr/lib/opdface/opdface.py` | 认证引擎：YuNet 检测、SFace 128 维特征、OCEC 睁闭眼分类；同时是 `serve`/`enroll`/`verify` 命令行 |
| `usr/lib/opdface/opdface-fprint.py` | `net.reactivated.Fprint` 的 D-Bus 实现，把 fprintd 的 Claim/VerifyStart 翻译成引擎请求 |
| `usr/lib/opdface/fetch-models.sh` | 下载并校验三个 ONNX 模型（合计约 38 MiB，不入仓库） |
| `usr/lib/systemd/system/opdface.service` | 常驻引擎，监听 `/run/opdface/ctl.sock`（0600） |
| `usr/lib/systemd/system/opdface-fprint.service` | D-Bus 兼容层 |
| `src/pam_face/pam_face.c` | PAM 模块：连引擎、命中后把口令放进 `PAM_AUTHTOK` |
| `etc/pam.d/sudo`、`etc/pam.d/kde`、`etc/pam.d/kde-fingerprint` | 三个入口的 PAM 接线 |

## 识别与活体

1. `libcamerasrc` 打开前摄 `/base/soc@0/i2c@11cc1000/camera@21`（前摄，`camera@20` 是后摄）。
2. YuNet 在 1280×720 帧上检测人脸，取面积最大的一张，同时得到两眼、鼻尖、嘴角五个关键点。
3. SFace `alignCrop` + `feature` 得到 128 维特征，与登记模板算余弦相似度，阈值 0.50。
4. 活体：按瞳距裁出两眼区域送 OCEC（输入 40×24），要求本次会话里先连续睁眼 ≥3 帧、再连续闭眼 ≥2 帧、然后重新睁眼。照片、屏幕上的静态脸都过不了这一关。

眼框不是按脸宽算的。实测脸宽会随头发、下巴、侧转变化，框到眉毛时闭眼会被判成睁眼；改成以瞳距为基准（宽 0.45×瞳距、高 0.30×瞳距、中心上移 0.08×瞳距）后，闭眼概率稳定落到 0.0x、睁眼 0.99。

## 登记

登记要同时采集人脸模板和登录口令（口令只用于 `pam_kwallet5` 解锁钱包，存在 `/var/lib/opdface/<user>.secret`，root 0600）：

```bash
sudo opdface enroll mytianyi
```

流程会提示两次：先正对前摄睁眼约 3 秒，再按要求眨两下眼；最后输入两遍登录口令。采集到的睁眼/闭眼基准和极性一起写进 `/var/lib/opdface/<user>.json`，所以 OCEC 输出方向反过来也能自适应。

删掉登记就是删除这两个文件；`opdface status` 可以看已登记用户。

## PAM 接线

`/etc/pam.d/sudo` 在 `include system-auth` 之前加一行：

```text
auth    sufficient    pam_face.so timeout=6
```

命中即 sufficient 短路，不再要求密码；没命中、超时或引擎不可用时返回 `PAM_IGNORE`/`PAM_AUTH_ERR`，继续走原来的密码路径，密码永远可用。`/etc/pam.d/kde` 与 `kde-fingerprint` 用同样的方式覆盖 kscreenlocker 的默认服务。

`/etc/pam.d/plasmalogin` 也已按同样思路覆盖（登录界面可直接刷脸），但这台机器日常用 plasmalogin 的密码登录，第一次改动后要确认还能正常登录再依赖它。

## fprintd 兼容接口

`opdface-fprint` 占用 `net.reactivated.Fprint`，实现：

- Manager：`GetDevices`、`GetDefaultDevice`；
- Device：`Claim`/`Release`、`VerifyStart`/`VerifyStop`、`ListEnrolledFingers`、`DeleteEnrolledFingers*`，属性 `name`/`num-enroll-stages`/`scan-type`/`finger-present`/`finger-needed`；
- 信号：`VerifyStatus(result, done)`（`verify-match`、`verify-no-match`、`verify-retry-scan`、`verify-unknown-error`）、`VerifyFingerSelected`、`VerifyFingerMatched`。

登记（`EnrollStart`）故意返回 `NotSupported`：登记要输入口令、要提示眨眼，不适合压在 D-Bus 调用里，统一用 `opdface enroll`。

如果以后装了真正的 `fprintd`，两者会抢同一个总线名，需要二选一。

## 安全边界

- 这是 RGB 前摄，不是结构光/ToF。眨眼活体能挡住照片，挡不住“对着屏幕播放的本人视频”。
- 口令以明文存在 root 0600 文件里，root 被攻破时它和 `/etc/shadow` 一样暴露；这是“无人值守也能解锁钱包”的代价。
- PAM 栈保留 `pam_unix` 兜底，人脸失败不会把用户锁在门外；`pam_faillock` 的锁定计数目前只统计密码失败。
- 引擎只在认证请求期间打开摄像头，服务本身不常驻占用设备。

## 排查

```bash
systemctl status opdface opdface-fprint
opdface verify mytianyi            # 直接跑一次认证，打印 score/帧数/失败原因
opdface verify mytianyi --image a.jpg   # 离线用图片调链路
journalctl -u opdface -b
journalctl -t sudo -b | grep pam_face
```

常见结果：`not-enrolled` 表示没登记；`no-face` 是没检测到脸；`no-blink` 是特征匹配了但没看到眨眼；`no-match` 是相似度不够（换个角度或光线重试）。
