# 用户态如何调用 VCP/VDEC 硬解

本文记录 MT6897（OPD2407）VCP 解码器在 Linux 用户态的可用调用路径、部署文件、
驱动契约与已知缺口。VCP 冷启动、UEFI 预载与 VDEC 协议细节见
[`vcp-preload.md`](vcp-preload.md)；一手实验记录见
`归档/工作区/vcp-vdec-20261129/README.md`。

## 0. 一句话状态

`/dev/video2`（`mtk-vcp-dec`，stateful M2M H.264）已经能被 **ffmpeg（v4l2m2m /
VA-API 两种方式）、GStreamer（`v4l2h264dec`）、Chromium（V4L2 后端）** 直接使用；
1080p H.264 实测稳定。HEVC、VP9、≥ 4K 与硬件编码仍未打通。

## 1. 已实测可用的调用路径

| 软件 | 调用方式 | 实测结果 |
|---|---|---|
| ffmpeg | `ffmpeg -c:v h264_v4l2m2m -i in.mp4 -f null -` | 1080p 450 帧，约 47 fps，0 decode error |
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

## 2. 部署文件

| 文件 | 作用 |
|---|---|
| `/lib/modules/7.3.4/kernel/drivers/media/platform/mediatek/vcodec/vcp/mtk-vcp-vdec.ko` | VDEC V4L2 前端；注册 `/dev/video2` |
| `/lib/modules/7.3.4/kernel/drivers/remoteproc/mtk_vcp.ko` | VCP 冷启动与 IPI |
| `/etc/modprobe.d/90-opd-vcp.conf` | `mtk_vcp` 启动参数（`tcm_load=1 ack_s0=1 assume_ready=1 no_thread=1 gipc_clear=1 stop_ms=0`；`wdt_off/no_reset/dump_fail/manual_release/pm_reinit` 为调试开关，已移到 `zz-opd-vcp-debug.conf.example`，**默认不启用**） |
| `/etc/modprobe.d/zz-vcp-noload.conf` | 关闭 udev 自动加载，改由 `opd-vcp.service` 按顺序加载 |
| `/etc/systemd/system/opd-vcp.service` | 启动 VCP、等待 `remoteproc0` running，再加载 `mtk-vcp-vdec` |
| `/usr/lib/dri/v4l2_drv_video.so` | libva-v4l2 桥（VA-API on V4L2 stateful M2M），世界可读 |
| `/etc/environment.d/90-opd-vaapi.conf` | `LIBVA_DRIVER_NAME=v4l2`（systemd 用户单元） |
| `/etc/environment` | 同上，覆盖 PAM 登录会话（SDDM → Plasma）；两处取值必须一致 |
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

唤醒仍然失败时，驱动会把 VCP 标记为离线：`/dev/video2` 还在，但
`VIDIOC_STREAMON` 直接返回 `-ENODEV`，浏览器/播放器据此回落软解，不会再出现
IPI 超时、`crashed` 或 `-EHOSTDOWN` 刷屏；离线状态到下一次重启才清除。
`pm_reinit=0/1` 保留给对比测试，分别对应 vendor 的 `RESET_RELEASE(0)` 与
`RESET_RELEASE(1)`。

对应仓库位置：`rootfs/overlay/etc/`、`output/modules/vcp/`、`output/modules/vaapi/`。
`v4l2_drv_video.so` 必须放在世界可读路径；放在 `/root` 下时普通用户
`vaInitialize` 会失败。

## 3. 驱动对客户端暴露的契约

stateful 解码器除了 `VIDIOC_ENUM_FMT` 里的 `H264` 之外，还要满足以下条件，
客户端才会真正选用它：

- **profile/level 菜单控制**：`V4L2_CID_MPEG_VIDEO_H264_PROFILE`（Baseline/
  ConstrainedBaseline/Main/High）与 `H264_LEVEL`（≤ 5.1）。Chromium 的
  `v4l2_video_decoder.cc` 与 libva-v4l2 的 `vav4l2_stateful_usable()` 都把
  这些控制的存在当作“该节点支持该编码”的判据。固件从码流自行识别 profile，
  这些控制只是声明能力。HEVC/VP9 的 profile 控制默认不注册，只有
  `insmod ... experimental_profiles=1` 时才出现——在 HEVC/VP9 修好之前，
  避免浏览器把流交给会超时、进而拖垮整个 VCP 会话的路径。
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
码流已进固件解析；`decode failed` 出现说明会话出错，HEVC 超时后需重启恢复。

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

- 桥按 `VIDIOC_ENUM_FMT` + profile 控制 + request API 自动发现节点；
  本机探测结果：H.264/HEVC/VP9 → `/dev/video2`，AV1/VP8/MPEG-2 → 无。

## 6. 已知缺口

1. **HEVC**：头解析通过（`320x240 dpb=8 surfaces=11`），首帧 5 s 超时 `-110`，
   会话失效且整个 VCP 需重启恢复。待查 `probe_surface()`、`dec_params` 与
   首包 SPS/PPS+IDR 的拼接。
2. **VP9**：能进固件并解析头，但只出 1 帧后停住。
3. **≥ 4K 分辨率**：3840×1808 与 2560×2160 正常；3840×1920、3840×2160
   只出 1 帧，固件不再发布 display 事件（无 `decode failed`）。按实测，
   单帧约 10.5 MiB 以内可靠，超过即失败。浏览器播放 4K 会选中硬解但画面
   停在首帧，这是当前固件限制，不是驱动崩溃。
4. **硬件编码（OBS 录屏）**：本树的 `mtk_vcp_venc` 只有 VCP RPC 后端
   （`drivers/media/platform/mediatek/vcodec/vcp/mtk_vcp_venc*.c`），
   `VIDEO_MEDIATEK_VCP` 的 Kconfig 也注明 “protocol backend only”，
   **没有注册 V4L2 M2M 编码前端**。要让 OBS/Sunshine 硬编，需要新写 stateful
   H.264 编码前端；前端就绪后 libva-v4l2 已支持 M2M 编码，可经 VA-API 直接
   给 OBS 使用。

## 7. 相关文件

- 驱动源码：`归档/工作区/vcodec-m1-20261125/linux/drivers/media/platform/mediatek/vcodec/vcp/`
  （已同步进 `main/kernel/patches/04-media-camera.patch`）
- 产物：`output/modules/vcp/mtk-vcp-vdec.ko`、`output/modules/vaapi/v4l2_drv_video.so`
- 一手记录：`归档/工作区/vcp-vdec-20261129/README.md`
