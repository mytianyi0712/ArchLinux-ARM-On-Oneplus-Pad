# 前摄人脸解锁

OPD2407 没有指纹，也没有 TPM。这里用前摄做一套人脸认证，覆盖两个入口：

> **2026-12-15 状态**：公测镜像默认**停用** `opdface.service` 与 `opdface-fprint.service`，发行默认走纯密码。本版同时移除 CLI 与 PAM 对 `<user>.secret` 明文口令的依赖（升级后启动引擎会清理遗留文件），并把 D-Bus 桥的 Claim、登记、验证和异步结果绑定到同一个调用连接；单张 RGB 照片仍可绕过人脸，因此人脸只作为可选便利层，不能替代密码或作为安全边界。手动启用方法与边界见下文。
>
> **2026-12-11 状态**：安全边界改为“密码为底、人脸为辅”。`sudo` 不再挂人脸（提权必须输密码）；锁屏与登录界面保留人脸，但由模块自行门禁：**开机后第一次解锁必须用密码**，**每 72 小时必须重新输入一次密码**。不引入活体检测——眨眼/转头会把认证拉长数秒，正好抵消“快速解锁”的目的（决定见 `待办-审计-2026-12-11.md` 的 A-02/A-10/A-11）。
>
> 同一天定位并修好了“前摄不出帧”：根因是引擎把 libcamera 的相机名拼成 `/soc/i2c@11cc1000/camera@21`（少了 `/base` 前缀），前摄从未被打开；另有关流直接 `set_state(NULL)` 导致 libcamera 0.7.2 撞 `queuedRequests_.empty()` 断言崩溃、崩溃残留让后续开流报 `still no frame`。两处都改了，上机 `opdface verify` 3/3 `match`、PAM 端到端 3.8 s 通过。详见 `status.md` 与 `工作记录.md` §138。
>
> 2026-12-04 的整机硬复位（`sudo` 刷脸时 CAMSV `dma_en` 之后）已加 `hi846` 开流防护与 `trace_stream` 阶段日志，之后未再复现。密码路径始终兜底。

覆盖范围（当前桌面栈为 niri-tablet + Noctalia，见 [`desktop.md`](desktop.md)）：

- 登录界面：`greetd`/`login` 的 PAM 接线；
- `etc/pam.d/kde-face`、`etc/pam.d/plasmalogin` 是旧 KDE 桌面栈（kscreenlocker / plasmalogin）的入口，当前 niri/Noctalia 会话锁屏尚未接入人脸 PAM。

`sudo` 与其它提权不再接受人脸：前摄是 RGB、无活体，照片即可骗过，而 sudo 背后是 root。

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
| `usr/lib/systemd/system/opdface.service` | 常驻引擎，监听 `/run/opdface/ctl.sock`（0600）；默认不 enable |
| `usr/lib/systemd/system/opdface-fprint.service` | D-Bus 兼容层；默认不 enable |
| `src/pam_face/pam_face.c` | PAM 模块：连引擎、命中后把口令放进 `PAM_AUTHTOK` |
| `etc/pam.d/kde-face`、`etc/pam.d/plasmalogin` | 锁屏与登录界面人脸入口的 PAM 接线（`sudo` 未接入） |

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

**1. 命令行（推荐）**

```bash
sudo opdface enroll mytianyi
```

只采集人脸模板，不再要求输入或保存登录口令。引擎启动或重新登记时会删除遗留的 `/var/lib/opdface/<user>.secret`。采集到的睁眼/闭眼基准和极性一起写进档案，所以 OCEC 输出方向反过来也能自适应。

**2. KDE 系统设置（可被桌面自动发现）**

“系统设置 → 用户 → 指纹”会通过 `net.reactivated.Fprint` 枚举设备，看到
“OPD2407 front camera”；点“添加指纹”时它走 `Claim` + `EnrollStart`，引擎采 4 秒
人脸后回 `enroll-completed`。D-Bus 桥会检查每个方法来自同一 Claim 连接；验证或登记中途断线会撤销 Claim，旧异步结果不会发给新连接。

登记只写 `/var/lib/opdface/<user>.json`。`pam_face` 认证成功只给 `PAM_AUTHTOK` 一个随机占位值，不保存、也不恢复登录口令；钱包需自行打开。删掉登记会删除模板文件；`opdface status` 可以看已登记用户。

## PAM 接线

锁屏与登录界面各一行，都是“先人脸、失败落回密码”：

```text
# /etc/pam.d/kde-face
auth       sufficient                  pam_face.so timeout=20 max_age=259200
auth       include                     system-local-login

# /etc/pam.d/plasmalogin
auth        sufficient  pam_face.so timeout=15 max_age=259200
auth        include     system-login
```

`sufficient` 只有在模块返回 `PAM_SUCCESS` 时才短路；模块在“门禁不允许”“没登记”“引擎不可用”时返回 `PAM_IGNORE`，于是继续走 `pam_unix`，密码永远可用。

`/etc/pam.d/sudo` 与发行版一致，没有 `pam_face` 行。

## 门禁：开机首次与每 72 小时

门禁状态记录在 `/var/lib/opdface/<user>.auth`（root:root 0600，两行）：

```text
<boot_id>          # /proc/sys/kernel/random/boot_id，本次启动的标识
<epoch seconds>    # 最近一次“密码”认证的时间
```

写入方是 session 阶段的一个小脚本，不是 `pam_face` 自己：

```text
session optional pam_exec.so quiet /usr/local/sbin/opdface-note-session
```

为什么要放 session 阶段（`rootfs/overlay/usr/local/sbin/opdface-note-session` 的注释里也写了）：

- session 栈只在认证**已经成功**之后才跑，跑到它就是“密码通过”的证据；
- `pam_face` 成功时设置 `OPDFACE_METHOD=face`，脚本看到这个变量就什么都不写，所以刷脸**不会**刷新 72 小时计时——否则计时永远不到期，等于没有这条限制；
- `pam_face` 不能自己刷新计时：它就是“放行者”，自己给自己续期没有意义。

`pam_face` 在认证前读这个文件，按以下顺序判断（`policy_allows()`）：

| 情况 | 结果 | 日志 |
|---|---|---|
| 文件不存在 / 不可读 / 属主或权限不对 | 拒绝，落回密码 | `has no password record, failing closed` |
| `boot_id` 与本次启动不同 | 拒绝，落回密码 | `first unlock of this boot, password required` |
| 时间戳早于 `max_age`（默认 259200 s） | 拒绝，落回密码 | `password older than N s, password required` |
| 都通过 | 开摄像头认证 | 命中则 `PAM_SUCCESS`，不命中落回密码 |

`max_age=0` 关闭 72 小时限制，`no_policy` 关闭整条门禁（只用于排障，不要写进 pam.d）。

### KDE 锁屏的人脸服务

KScreenLocker 6.8 在解锁时会并行拉起三个 PAM 服务：`kde`（密码框）、
`kde-fingerprint`、`kde-face`。后两个是它内置的认证类型，但发行版只随包提供了
前两个（`kde-face` 只有二进制里的名字）。这里补上 `etc/pam.d/kde-face`，锁屏的
“人脸”入口就会自动出现，并在锁屏后自动尝试前摄认证；`kde` 与 `kde-fingerprint`
保持发行版原样，密码解锁不会去开摄像头。

### 登录界面

`etc/pam.d/plasmalogin` 在 `auth include system-login` 之前加了一行
`auth sufficient pam_face.so timeout=15 max_age=259200`，所以注销/开机后的登录界面也能刷脸；
没命中、超时或门禁不允许时落回密码。开机后第一次登录必然走密码，因为那之前还没有密码记录。
发行版原文件在 `/usr/lib/pam.d/plasmalogin`，要撤掉就删掉 `/etc/pam.d/plasmalogin`。

## fprintd 兼容接口

`opdface-fprint` 占用 `net.reactivated.Fprint`，实现：

- Manager：`GetDevices`、`GetDefaultDevice`；
- Device：`Claim`/`Release`、`VerifyStart`/`VerifyStop`、`ListEnrolledFingers`、`DeleteEnrolledFingers*`，属性 `name`/`num-enroll-stages`/`scan-type`/`finger-present`/`finger-needed`；
- 信号：`VerifyStatus(result, done)`（`verify-match`、`verify-no-match`、`verify-retry-scan`、`verify-unknown-error`）、`VerifyFingerSelected`、`VerifyFingerMatched`。

登记（`EnrollStart`）走 `enroll_quick`，只采集人脸模板，不要求或保存登录口令；需要命令行查看采集过程时可使用 `opdface enroll --quick`。

如果以后装了真正的 `fprintd`，两者会抢同一个总线名，需要二选一。

## 安全边界

- 这是 RGB 前摄，不是结构光/ToF，也**不做**活体检测（2026-12-11 明确决定）：打印的照片、手机里的照片、对着屏幕播放的本人视频都能骗过它。它只是“免输密码的便利入口”，不能当成强认证。
- 这个缺口用两条硬约束压住：开机后第一次解锁必须密码（`boot_id` 比对），每 72 小时必须重新输入密码（`max_age`）；`sudo` 不接受人脸。`pam_unix` 兜底必须保留。
- 认证过程有硬超时：引擎卡死时 `pam_face` 在 `timeout+8` 秒内放弃并落回密码，不会把锁屏卡住；引擎侧还有每个请求的 `SIGALRM` 截止与相机熔断（连续两次开流失败后 60 秒内直接返回“无相机”）。
- 不再保存登录口令；升级会清理遗留的 `<user>.secret`。D-Bus 桥仅接受同一连接完成 Claim 后的操作，断线自动释放，避免本地其他会话冒用。
- 发行镜像默认不启用两个服务；需要人脸时执行 `systemctl enable --now opdface.service opdface-fprint.service`，停用时执行 `systemctl disable --now opdface-fprint.service opdface.service`。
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
