# 用户态如何调用 VCP/VDEC 硬解

本文记录 MT6897（OPD2407）VCP 解码器在 Linux 用户态的可用调用路径、部署文件、
驱动契约与已知缺口。VCP 冷启动、UEFI 预载与 VDEC 协议细节见
[`vcp-preload.md`](vcp-preload.md)；一手实验记录见
`归档/工作区/vcp-vdec-20261129/README.md`。

## 0. 一句话状态

`/dev/videoN`（`mtk-vcp-dec`，stateful M2M H.264/HEVC/VP9；节点号由 probe
顺序决定）已经能被 **ffmpeg（v4l2m2m / VA-API 两种方式）、GStreamer
（`v4l2h264dec`）、Chromium（V4L2 后端）** 直接使用；1080p H.264 实测稳定。
下文的 `/dev/video2` 是早期 boot 的示例，当前 boot 可能是 `/dev/video3`，请先用
`v4l2-ctl --list-devices` 查 `mtk-vcp-dec` 对应的节点。2026-12-06 已修掉 HEVC
首帧失败与 4K 不出帧的根因（START 消息 `data[0]`/`data[1]` 顺序反了），
HEVC 320×240 与 3840×2160 均连续解码通过；2026-12-09 起 8-bit 出图与软件
解码逐字节一致，并新增 10-bit（H.264 High 10 / HEVC Main10）到 P010 的转换，
见 §1.1。硬件编码见 [`vcp-encode.md`](vcp-encode.md)。

## 1. 已实测可用的调用路径

| 软件 | 调用方式 | 实测结果 |
|---|---|---|
| ffmpeg | `ffmpeg -c:v h264_v4l2m2m -i in.mp4 -f null -` | 1080p 450 帧，约 47 fps，0 decode error |
| ffmpeg | `ffmpeg -c:v hevc_v4l2m2m -i in.h265 -f null -` | 320×240 10/10、3840×1920/2160 30 帧 3/3，0 IOMMU fault |
| ffmpeg | `ffmpeg -c:v vp9_v4l2m2m -i in.ivf -f null -` | 320×240 3/3，0 decode error |
| ffmpeg | `ffmpeg -hwaccel vaapi -vaapi_device /dev/dri/renderD128 ...` | 1080p 450 帧（经 VA-API 桥，约 22 fps） |
| GStreamer | `gst-launch-1.0 filesrc location=in.mp4 ! qtdemux ! h264parse ! v4l2h264dec ! fakesink` | 1080p 正常 preroll/播放，输出 `video/x-raw(memory:DMABuf)` NV12 |
| Chromium | 默认 V4L2 后端 + feature flags | 1080p 选中 `V4L2VideoDecoder`（`chrome://media-internals`），450 帧/7 dropped |
| Qt Multimedia / KDE（haruna、clapper 等） | 走 GStreamer `v4l2h264dec` | 随 GStreamer 生效 |
| mpv | `--hwdec=v4l2m2m`（或 `--hwdec=vaapi` 经桥） | 未单独实测，路径与 ffmpeg 相同 |

浏览器侧的关键事实：Arch Linux ARM 的 Chromium（158.x）**只编译了 V4L2 后端，
没有 VA-API 后端**（二进制里没有 `libva`/`VaapiWrapper`），因此不能靠
`VaapiVideoDecoder` 打开硬解；Linux 硬解的 feature 名是
`AcceleratedVideoDecoder`（不是 `VaapiVideoDecoder`），Wayland + GL 合成还需要
`AcceleratedVideoDecodeLinuxGL`。

### 1.1 10-bit（MT2T / MT2R → P010）

固件对 10-bit 序列返回两种 10-bit tile 布局：`MT2T`（vendor
`V4L2_PIX_FMT_MT2110T`，样本低 2 bit 按列打包）与 `MT2R`（`V4L2_PIX_FMT_MT2110R`，
低 2 bit 按光栅行打包）。两者几何完全相同（16×32 亮度 tile、16×16 色度 tile，
每 tile 640 字节 = 8 个 80 字节分区，每 4 个样本 5 字节），所以驱动共用
`vcp_vdec_layout_ok()` 的尺寸校验，只在取帧时按 `raster` 标志选低 2 bit 的排布；
客户端要 `P010`（非直通）时统一转成 `V4L2_PIX_FMT_P010`。

已实测（1920×1080 H.264 High 10，30 个 AU）：

| 项 | 结果 |
|---|---|
| 图片校验 | 固件报 `MT2R`，`header parsed: 1920x1080 dpb=8 surfaces=11`，不再 `unsupported picture` |
| 亮度 | 与 ffmpeg 软件解码（`-pix_fmt p010le`）**逐像素相等**（26 帧全 0 差） |
| 色度 | 26 帧 U/V 最大差 3（10-bit 满量程 1023），属固件与软件解码的舍入差 |
| 直通 | 预置 `MT2R` 直接拿到固件 tile，27 帧 × 3916800 字节；预置 `P010` 得到 26 帧 × 6266880 字节 |
| 会话收尾 | `stop_streaming` 后 `teardown: complete`、refcnt 归 0，节点可重复打开 |

客户端要注意两点：

1. **ffmpeg 的 v4l2m2m 不认识 P010**：`libavcodec/v4l2_fmt.c` 的格式表没有
   `V4L2_PIX_FMT_P010` 映射，即使驱动出图正确，ffmpeg 也会每条包报一次
   `An invalid frame was output by a decoder`（`frame->format` 被映射成
   `AV_PIX_FMT_NONE`）。10-bit 需要自己在 `SOURCE_CHANGE` 后收 P010，或走
   GStreamer；8-bit 路径不受影响。
2. **CAPTURE 缓冲要在 STREAMON 前按对齐尺寸申请**：驱动在 header 解析前就按
   `ALIGN(width,32) × ALIGN(height,64)` 回报 `sizeimage`（1920×1080 的 P010 是
   6266880 字节）。若客户端按未对齐尺寸分配并一直沿用，header 解析后
   `capture_fits()` 全部不通过，作业永不运行（表现为客户端无输出地挂住）。

## 2. 部署文件

| 文件 | 作用 |
|---|---|
| `/lib/modules/<release>/kernel/drivers/media/platform/mediatek/vcodec/vcp/mtk-vcp-vdec.ko` | VDEC V4L2 前端；注册 `/dev/videoN`（节点号由 probe 顺序决定，用 `v4l2-ctl --list-devices` 查） |
| `/lib/modules/<release>/kernel/drivers/remoteproc/mtk_vcp.ko` | VCP 冷启动与 IPI |
| `/etc/modprobe.d/90-opd-vcp.conf` | `mtk_vcp` 启动参数（`tcm_load=1 ack_s0=1 assume_ready=1 no_thread=1 gipc_clear=1 stop_ms=0`；`wdt_off/no_reset/dump_fail/manual_release/pm_reinit` 为调试开关，已移到 `zz-opd-vcp-debug.conf.example`，**默认不启用**） |
| `/etc/modprobe.d/zz-vcp-noload.conf` | 关闭 udev 自动加载，改由 `opd-vcp.service` 按顺序加载 |
| `/etc/systemd/system/opd-vcp.service` | 启动 VCP、等待 `remoteproc0` running，再加载 `mtk-vcp-vdec` |
| `/usr/lib/dri/v4l2_drv_video.so` | libva-v4l2 桥（VA-API on V4L2 stateful M2M），世界可读 |
| `/etc/environment.d/90-opd-vaapi.conf` | `LIBVA_DRIVER_NAME=v4l2`（systemd 用户单元） |
| `/etc/environment` | 同上，覆盖 PAM 登录会话（greetd/login → niri）；两处取值必须一致 |
| `/etc/chromium-flags.conf` | Chromium 的 Wayland/输入法与硬解 feature flags |

**不要启用 `manual_release=1`**。它只写 `SW_RSTN_CLR` 把核放出来，跳过 ATF
`RESET_RELEASE` 在安全窗口里的初始化（`0x1eca5004=1`、SHM addr/size、
`0x1eca5080=0xdd`、`0x1eca5088=1`、`0x1ec30000=1`）。后果很隐蔽：固件会跑进
WFI idle、`remoteproc0` 显示 running，但邮箱完全不通——不会发 READY，也不会取
AP 发来的消息，VDEC 初始化一律 `-110`。开机日志里如果同时出现
`start: firmware idle (...), marking READY`，说明那次 READY 是 `assume_ready`
合成的，不是固件真的发出来的。

### 系统挂起之后

系统挂起默认可用：`opd-rootfix.sh` 不再屏蔽 `sleep.target`/`suspend.target`（只保留 hibernate 系列），`opd-usb-sleep.service` 负责在睡眠前后解绑/绑回 gadget UDC。唤醒之后 VCP 能自己回来，不需要重启。

固件不是「一直跑着等门铃」的模型。默认 `pm_halt=1` 会在挂起前主动把核 halt 掉、
关掉 VCP 时钟并让电源域下落，和厂商非 `vcp_ao` 模式在 `PM_SUSPEND_PREPARE` 里做
的事一致；唤醒时 `pm_reinit=2` 重新取时钟和电源，用 `RESET_SET(1)` 把 MMUP 的
复位态清掉（这是 ATF 放行的条件），重载 TCM 里的 loader 与固件，再用
`RESET_RELEASE(1)` 放核。日志大致是这样：

```
suspend: core halted, clocks off
resume: release form 2, core04=0xff01 shm=...
resume: reset accepted, core04=0xff00
resume: TCM reloaded, copy60=...
VCP READY_1, TCM 0x40000
resume: firmware READY after the suspend release
```

看到 `VCP READY_1`、并且 `mbox3` 的中断计数加一，就说明固件真的回来了；这时
`ffmpeg -c:v h264_v4l2m2m` 和冷启动一样正常出帧。

两个不能省的前提：

- **挂起前必须 halt**。把核留在运行状态过 s2idle（`pm_halt=0`）时，固件会自己
  park 进停机循环，ATF 之后以 `mmup not reset set !` 拒绝释放；即使先用
  `RESET_SET` 过了这道门，核的时钟和电源也没断过，固件不会重新启动，唤醒后只能
  停在 `status=0`、一条 mailbox 中断都不发。
- **必须重载 TCM**。`tcm_load` 写的那块 bootloader loader 窗口在运行期会被固件当
  scratch 覆盖，不重载就放核，等于让核跑一段被清掉的 loader。`tcm_load=0` 时驱动
  会打印 `resume: no TCM copy to reload` 提示这一点。

唤醒仍然失败时，驱动会把 VCP 标记为离线：`/dev/videoN` 还在，但
`VIDIOC_STREAMON` 直接返回 `-ENODEV`，浏览器/播放器据此回落软解，不会再出现
IPI 超时、`crashed` 或 `-EHOSTDOWN` 刷屏；离线状态到下一次重启才清除。
`pm_reinit=0/1` 保留给对比测试，分别对应 vendor 的 `RESET_RELEASE(0)` 与
`RESET_RELEASE(1)`。

会话 teardown 失败现在会自动重试：`vdec_release()` 在 `session_stop()` 失败后
1 s 调度 `recover_work`，之后每 10 s 重试同一个 retained ctx；成功后释放
ctx/DMA，`ctx_list` 清空，suspend 不再被永久挡住。`vdec_remove()` 会先置
`stopping` 并取消延迟工作。旧 r238 日志中的
`decoder shutdown uncertain; retaining session and DMA` 是触发条件；重试现在有上限
（9 次后只留一条 `VDEC cleanup gave up after 9 attempts; session retained until
reboot`，不再每 10 s 刷屏），永久坏固件仍会拒绝 suspend，此时只能重启。真正的
止血是「不公布未验证 codec」，见 §3。

2026-12-06 还修掉了首次解码后 `mtk_vcp_vdec` 的 `refcnt` 停在 1 的问题。
根因是 `opd-vcp.service` 在启动时主动启动并保持 VCP，`mtk_vcp_shutdown()` 只减少
VDEC 自己的 boot 引用，`mtk_vcp_is_offline()` 仍为假；旧代码把“VCP offline”
当作“最后一个 VDEC 会话”的条件，于是跳过 `hw_stop()`，`hw->pm_ref` 和模块引用
就留了下来。现在改为按 `ctx_list` 是否只剩当前会话决定是否调用 `hw_stop()`，
单路/两路解码后 `refcnt` 均回到 0，模块可以正常卸载。

对应仓库位置：`rootfs/overlay/etc/`、`output/modules/vcp/`、`output/modules/vaapi/`。
`v4l2_drv_video.so` 必须放在世界可读路径；放在 `/root` 下时普通用户
`vaInitialize` 会失败。

### 只公布有回归矩阵的 codec

`VIDIOC_ENUM_FMT` 的 OUTPUT 侧默认只列 `H264`、`HEVC`、`VP9` 三项。AV1、VP8、
MPEG-2/4、H.263 仍在驱动的 codec 表里（保留 fourcc→`codec_id` 映射），但
`vdec_codecs[]` 的 `stable` 位为 0：既不枚举、`S_FMT` 也直接 `-EINVAL`。原因是
这颗固件的 AV1 会把 session 收下再 `job_abort`，而 abort 过的 session 无法
destroy，驱动只能保留会话与 DMA，`VCP` 从此不下电、`s2idle` 失效（第 3 轮审计
r3-C1）。要试验未验证 codec 时显式打开：

```sh
echo Y > /sys/module/mtk_vcp_vdec/parameters/enable_unverified_codecs   # 或 insmod ... enable_unverified_codecs=1
v4l2-ctl --list-formats-out -d /dev/video3
```

反过来，`trust_caps` 默认 `true` 是**必需**的：`trust_caps=0` 会让驱动去查固件
能力表，而这颗固件对 `VCP_VDEC_CAP_SUPPORTED_FORMATS` 返回全 0 空表，连 H.264
都会被判为不支持（实测日志 `VDEC format H264 little-endian (0x34363248) is not
in the firmware format table`）。teardown 失败的重试现在是 1 s 起、每 10 s 一次、
累计 9 次后停手并只打一条 `VDEC cleanup gave up after 9 attempts; session
retained until reboot`，不再每 10 s 刷一行。

## 3. 驱动对客户端暴露的契约

stateful 解码器除了 `VIDIOC_ENUM_FMT` 里的 `H264` 之外，还要满足以下条件，
客户端才会真正选用它：

- **profile/level 菜单控制**：`V4L2_CID_MPEG_VIDEO_H264_PROFILE`（Baseline/
  ConstrainedBaseline/Main/High）与 `H264_LEVEL`（≤ 5.1）。Chromium 的
  `v4l2_video_decoder.cc` 与 libva-v4l2 的 `vav4l2_stateful_usable()` 都把
  这些控制的存在当作“该节点支持该编码”的判据。固件从码流自行识别 profile，
  这些控制只是声明能力。HEVC/VP9 的 profile 控制默认不注册，只有
  `insmod ... experimental_profiles=1` 时才出现；HEVC/VP9 解码已在 2026-12-06
  修好，但默认仍保持关闭，避免浏览器在未做完整回归的规格上自动选硬解。
- **`VIDIOC_ENUM_FRAMESIZES` 的步长必须是 2**：coded 4:2:0 帧只要求偶数，
  1080 不是 16 的倍数。步长写成 16 时 GStreamer 会把所有 1080 行码流判为
  不支持（`not-negotiated`）。
- **首个 header 一定要发 `SOURCE_CHANGE`**：遵循 stateful 契约的客户端
  （Chromium）先提交一个访问单元，然后等事件再分配 CAPTURE 缓冲。首帧几何
  与默认 CAPTURE 格式一致时若省略事件，客户端会永远等待。后续 header 只在
  几何真的变化时重发，避免反复重协商。

## 4. 验证命令

```bash
# 设备节点与能力
v4l2-ctl --list-devices
v4l2-ctl -d /dev/video2 --list-formats-out
v4l2-ctl -d /dev/video2 --list-ctrls | grep -E 'h264_(profile|level)'

# ffmpeg 直用 V4L2（最直接）
ffmpeg -hide_banner -loglevel info -c:v h264_v4l2m2m -i in.mp4 -f null -

# GStreamer（KDE/Qt Multimedia 同路径）
gst-launch-1.0 filesrc location=in.mp4 ! qtdemux ! h264parse ! v4l2h264dec ! fakesink

# VA-API 桥
LIBVA_DRIVER_NAME=v4l2 vainfo --display drm --device /dev/dri/renderD128
ffmpeg -hwaccel vaapi -hwaccel_output_format vaapi \
  -vaapi_device /dev/dri/renderD128 -i in.mp4 -f null -

# Chromium：打开 chrome://media-internals，播放视频后应看到
#   kVideoDecoderName = V4L2VideoDecoder，kIsPlatformVideoDecoder = true
```

`dmesg` 里的 `mtk-vcp-dec ...: header parsed: 1920x1088 dpb=5 surfaces=8` 表示
码流已进固件解析；`decode failed` 出现说明会话出错。2026-12-06 修复后，
HEVC/VP9/4K 的正常路径不再触发 `mtk-iommu ... fault` 或首帧 `-110`。

## 5. libva-v4l2 桥

- 上游：`https://github.com/Halhadus/va-v4l2`，版本 `0.1.0`，构建于 commit
  `7b951e4021b2623bc884d72f7552f33e0f3391e6`（2026-11-07）。
- 许可 GPL-3.0-or-later；产物 `v4l2_drv_video.so`（623 784 B）见
  `output/modules/vaapi/`，源码/构建说明见
  `归档/工作区/vcp-vdec-20261129/va-v4l2/`。
- 构建：

  ```bash
  meson setup build --prefix=/usr --buildtype=release \
    -Dtests=false -Dhardware_tests=disabled -Dgpu_copy=disabled
  ninja -C build
  install -m755 build/v4l2_drv_video.so /usr/lib/dri/
  ```

- 桥按 `VIDIOC_ENUM_FMT` + profile 控制 + request API 自动发现节点；本机探测结果：
  H.264/HEVC/VP9 可用；AV1/VP8/MPEG-2/4/H.263 固件不支持。节点号按 probe 顺序
  变（2026-12-08 的 boot 是 VDEC `/dev/video3`、VENC `/dev/video2`），别写死，
  用 `v4l2-ctl --list-devices` 查。

## 6. 已知缺口与回归边界

1. **HEVC / VP9 / 4K 首帧失败（已修复 2026-12-06）**：根因是 START 消息把
   `data[0]` 写成缓冲区容量、`data[1]` 写成实际码流长度，而 vendor
   `mtk_vcodec_mem` 的语义是 `size`=bytesused、`length`=capacity。HEVC 固件
   把 `data[0]` 当已用长度，从 64 KiB 缓冲区读满 64 KiB，正好越过末尾触发
   IOMMU fault（`bs.dma + 0x10000`），随后 `-110`。交换为
   `data[0]=bytes`、`data[1]=capacity` 后，H.265 320×240 10/10、
   3840×2160 30 帧 3/3、VP9 320×240 3/3 均 `rc=0`，无 fault、无
   `decode failed`。仍需补更大分辨率/更长片源的矩阵。
2. **VP9 规格覆盖**：目前只验证 320×240 Profile 0 的 3 次完整解码；
   更高分辨率、Profile 2/10-bit 与长片源未测。
3. **4K 规格覆盖**：HEVC 3840×2160 已通过，H.264 4K、VP9 4K 与
   3840×1920 等中间分辨率尚未逐一回归。
4. **10-bit 规格覆盖**：H.264 High 10 1080p 已验证（见 §1.1）；HEVC Main10
   与 VP9 Profile 2 未测（设备上的 libx265 只输出 8-bit，需换片源）。旧版驱动
   遇到 10-bit 的 `MT2R` 会直接 `-EOPNOTSUPP`，错误路径又把会话 retain 成
   orphan，导致整个 boot 的硬解都打不开（`open` 报 `EIO`，要重启才恢复）；
   2026-12-09 已修：`MT2R` 现在被接受，且 header 前失败的会话也能正常
   RESET+DEINIT 回收。
5. **硬件编码**：2026-12-05 起已接入 V4L2 M2M 编码前端
   （`17-venc-frontend.patch`），`/dev/video3` 支持 H.264/HEVC，
   ffmpeg `h264_v4l2m2m`/`hevc_v4l2m2m` 与 GStreamer `v4l2h264enc`
   均可直接调用，详见 [`vcp-encode.md`](vcp-encode.md)。编码与解码共用
   VCP 核，不要同时跑满 4K。

## 7. 相关文件

- 驱动源码：`归档/工作区/vcodec-m1-20261125/linux/drivers/media/platform/mediatek/vcodec/vcp/`
  （已同步进 `main/kernel/patches/04-media-camera.patch`）
- 产物：`output/modules/vcp/mtk-vcp-vdec.ko`、`output/modules/vaapi/v4l2_drv_video.so`
- 一手记录：`归档/工作区/vcp-vdec-20261129/README.md`
