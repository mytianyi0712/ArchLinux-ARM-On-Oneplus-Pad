# 前摄人脸解锁

OPD2407 没有指纹，也没有 TPM。这里用前摄做一套人脸认证，覆盖三个入口：

> **2026-12-04 状态**：接上 PAM 后实测，前摄刚开流时（camsv `hw step 5: dma_en`、seninf 配好路由之后）出现过一次整机硬复位，发生在 `sudo` 刷脸时。已加 `hi846` 开流防护与 `trace_stream` 阶段日志，并恢复 `/etc/pam.d/{sudo,kde-face,plasmalogin}` 的 `pam_face` 行，边用边观察；若再次复位，ramoops 里会有调用栈（见 `status.md` 的“间歇开流硬复位”）。密码路径始终兜底。

- `sudo`（以及任何走 PAM 的提权）；
- KDE 锁屏（kscreenlocker 的 `kde-face`）；
- 登录界面（plasmalogin）。

密钥环暂不在这条链里：`pam_kwallet5` 的实现写死钱包名 `kdewallet`，而这台机器的
钱包叫 `Default Keyring`，创建时又是空密码（KWallet 自己就会打开），把口令塞进
`PAM_AUTHTOK` 并不会碰到它。真要接的话，见文末“密钥环”一节。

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
| `etc/pam.d/sudo`、`etc/pam.d/kde-face` | sudo 与 KDE 锁屏人脸入口的 PAM 接线 |

## 识别

1. `libcamerasrc` 打开前摄 `/base/soc/i2c@11cc1000/camera@21`（前摄，`camera@20` 是后摄）。
   这个名字由 libcamera 从内核设备树的路径生成，而 2026-12-09 起 soc 节点按上游写法
   从 `/soc@0` 改成了 `/soc`，所以 `opdface.py` 的 `_dt_camera_name()` 会先看
   `/sys/firmware/devicetree/base/soc` 是否存在、不存在再退回 `soc@0`；`opd-record`
   用同样的判定。这样镜像与 DTB 版本错开时也不会突然找不到前摄。
2. YuNet 在 1280×720 帧上检测人脸，取面积最大的一张，同时得到两眼、鼻尖、嘴角五个关键点。
3. SFace `alignCrop` + `feature` 得到 128 维特征，与登记模板算余弦相似度，阈值 0.40（OpenCV SFace 默认 0.363；0.50 在本机正常坐姿距离下会误拒，实测同人 0.46–0.47）。
4. 命中即返回，不再要求眨眼或其它动作，通常 1–2 秒完成（含约 1 秒开流）。

**默认不做活体。** 之前实现过 OCEC 眨眼检测（按瞳距裁眼、睁眼→闭眼→睁眼），但它挡不住对着屏幕播放的本人视频，还会让认证多等几秒、偶尔因为没眨眼而失败；按用户要求去掉，只保留人脸比对。命令行加 `--liveness`（PAM 参数 `liveness`）可以临时启用旧的眨眼检查。

眼框不是按脸宽算的：实测脸宽会随头发、下巴、侧转变化，框到眉毛时闭眼会被判成睁眼；以瞳距为基准（宽 0.45×瞳距、高 0.30×瞳距、中心上移 0.08×瞳距）后，闭眼概率稳定落到 0.0x、睁眼 0.99。这段保留给 `--liveness` 用。

## 登记

有两条路，写的是同一份 `/var/lib/opdface/<user>.json`：

**1. 命令行（推荐，能一次把钱包口令也存好）**

```bash
sudo opdface enroll mytianyi
```

会提示两次：先正对前摄睁眼约 3 秒，再按要求眨两下眼；最后输入两遍登录口令。口令存在 `/var/lib/opdface/<user>.secret`（root 0600），留给需要 `PAM_AUTHTOK` 的后续模块；当前的 sudo 与锁屏栈里没有这样的模块，所以这份文件可以删掉不影响刷脸。采集到的睁眼/闭眼基准和极性一起写进档案，所以 OCEC 输出方向反过来也能自适应。

**2. KDE 系统设置（可被桌面自动发现）**

“系统设置 → 用户 → 指纹”会通过 `net.reactivated.Fprint` 枚举设备，看到
“OPD2407 front camera”；点“添加指纹”时它走 `Claim` + `EnrollStart`，引擎采 4 秒
人脸后回 `enroll-completed`。这条路没有输入口令的地方，所以钱包不会自动解锁，
需要再执行一次：

```bash
sudo opdface set-secret mytianyi
```

只登记人脸、不设口令也完全可用：`pam_face` 会给 `PAM_AUTHTOK` 一个随机占位值，
`sufficient` 照样短路，`sudo` 和锁屏都能刷脸，只是钱包要手动开。

删掉登记就是删除这两个文件；`opdface status` 可以看已登记用户。

## PAM 接线

`/etc/pam.d/sudo` 在 `include system-auth` 之前加一行：

```text
auth    sufficient    pam_face.so timeout=6
```

命中即 sufficient 短路，不再要求密码；没命中、超时或引擎不可用时返回 `PAM_IGNORE`/`PAM_AUTH_ERR`，继续走原来的密码路径，密码永远可用。锁屏的人脸入口是单独的服务 `kde-face`，见下文。

### KDE 锁屏的人脸服务

KScreenLocker 6.8 在解锁时会并行拉起三个 PAM 服务：`kde`（密码框）、
`kde-fingerprint`、`kde-face`。后两个是它内置的认证类型，但发行版只随包提供了
前两个（`kde-face` 只有二进制里的名字）。这里补上 `etc/pam.d/kde-face`，锁屏的
“人脸”入口就会自动出现，并在锁屏后自动尝试前摄认证；`kde` 与 `kde-fingerprint`
保持发行版原样，密码解锁不会去开摄像头。

### 登录界面

`etc/pam.d/plasmalogin` 在 `auth include system-login` 之前加了一行
`auth sufficient pam_face.so timeout=10`，所以注销/开机后的登录界面也能刷脸；
没命中或超时会落回密码，和以前一样。发行版原文件在 `/usr/lib/pam.d/plasmalogin`，
要撤掉就删掉 `/etc/pam.d/plasmalogin`。

## fprintd 兼容接口

`opdface-fprint` 占用 `net.reactivated.Fprint`，实现：

- Manager：`GetDevices`、`GetDefaultDevice`；
- Device：`Claim`/`Release`、`VerifyStart`/`VerifyStop`、`ListEnrolledFingers`、`DeleteEnrolledFingers*`，属性 `name`/`num-enroll-stages`/`scan-type`/`finger-present`/`finger-needed`；
- 信号：`VerifyStatus(result, done)`（`verify-match`、`verify-no-match`、`verify-retry-scan`、`verify-unknown-error`）、`VerifyFingerSelected`、`VerifyFingerMatched`。

登记（`EnrollStart`）优先走 `opdface enroll`：它要提示用户看镜头、还要输入两遍登录口令，命令行交互更合适。KDE 的“用户→指纹”向导不带这些提示，所以走 `enroll_quick`（只采模板），口令再用 `opdface set-secret` 补。

如果以后装了真正的 `fprintd`，两者会抢同一个总线名，需要二选一。

## 安全边界

- 这是 RGB 前摄，不是结构光/ToF，也没有活体检测：打印的照片、手机里的照片、对着屏幕播放的本人视频都能骗过它。它只是“免输密码的便利入口”，不能当成强认证；锁屏和 sudo 的 `pam_unix` 兜底必须保留。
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

常见结果：`not-enrolled` 表示没登记；`no-face` 是没检测到脸；`no-match` 是相似度不够（换个角度、光线或重新登记）；`no-blink` 只在显式开了 `liveness` 时出现。

## 密钥环（默认不接）

`pam_kwallet5` 只认文件名 `kdewallet`（源码里写死 `kwalletd/kdewallet.salt`），所以
它无法解锁本机的 `Default Keyring`。如果以后确实想让刷脸连带解锁钱包，有两条路：

1. 把钱包换成 `kdewallet`、密码设成与登录口令一致，然后在 `kde-face` 的 session
   段加 `session optional pam_kwallet5.so auto_start`；
2. 或者保持 `Default Keyring`，另外写一个能指定钱包名的解锁小工具（kwalletd 的
   D-Bus 接口本身不接收口令，需要走 `PAM_KWALLET5_LOGIN` 那条 socket 协议，成本较高）。

空密码钱包不需要这一步：KWallet 在会话里会直接打开它。
