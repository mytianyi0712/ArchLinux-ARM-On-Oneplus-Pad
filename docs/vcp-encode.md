# 用户态如何调用 VCP/VENC 硬编

本文记录 MT6897（OPD2407）VCP 编码器的用户态调用方式、部署文件、规格上限与
已知限制。解码路径见 [`vcp-decode.md`](vcp-decode.md)，VCP 冷启动见
[`vcp-preload.md`](vcp-preload.md)；一手验证记录见
`归档/工作区/vcp-venc-20261130/README.md`。

## 0. 一句话状态

`/dev/videoN`（`mtk-vcp-enc`，V4L2 M2M H.264/HEVC；节点号由 probe 顺序决定）
已经能被 **ffmpeg（`h264_v4l2m2m` / `hevc_v4l2m2m`）与 GStreamer
（`v4l2h264enc`）** 直接使用；1080p30 与 4K 均实测可解。下文的 `/dev/video3`
是早期 boot 的示例，当前 boot 可能是 `/dev/video0`，请先用
`v4l2-ctl --list-devices` 查 `mtk-vcp-enc` 对应的节点。固件只输出裸 slice，
SPS/PPS 由驱动生成。

VENC 的 `dvfsrc-vcore-supply` 现在指向 DVFSRC 的 VCORE regulator（不是原来的
固定 800 mV `dvfsrc_vcore`）。`opd-vcp-up.sh` 会在 `mtk-vcp-venc` 前加载
`mtk-dvfsrc` 和 `mtk-dvfsrc-regulator`；如果这两个模块缺失，VENC 会停在
`-EPROBE_DEFER`，但不影响解码。DVFSRC 本身仍是 INIT-only，不发送 `START`。VENC 还通过 `interconnects =
<&emi 12 &emi 0>`（`venc-ddr`）向 EMI provider 报带宽：1080p60 实测
`interconnect_summary` 中 VENC 为 avg 186624 kBps / peak 279936 kBps，
编码结束回 0。该路径依赖 `icc-emi.ko` 与 `mt8196.ko`（`extra/core/`），
缺少时 `devm_of_icc_get()` 返回 `-ENODEV`，VENC 仍可编码，只是不报带宽。

## 1. 已实测可用的调用路径

| 软件 | 调用方式 | 实测结果 |
|---|---|---|
| ffmpeg | `ffmpeg -f lavfi -i testsrc2=size=1920x1080:rate=30 -frames:v 30 -pix_fmt nv12 -c:v h264_v4l2m2m -b:v 4M out.mp4` | 30 帧 ≈ 0.39 s，High/level 4.0，解码 0 错误 |
| ffmpeg | 同上，`-c:v hevc_v4l2m2m` | 30 帧 1080p，HEVC Main |
| ffmpeg | `-vf scale=3840:2160` + 5 帧 | H.264 level 5.1 与 HEVC 均 4K 可解 |
| GStreamer | `gst-launch-1.0 -e videotestsrc num-buffers=30 ! video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1 ! v4l2h264enc ! h264parse ! mp4mux ! filesink location=out.mp4` | 30 帧 Baseline |

ffmpeg 的 `h264_v4l2m2m` 要求显式 `-pix_fmt nv12`（默认的 `yuv420p` 会被
ffmpeg 自己以 “Encoder requires nv12 pixel format” 拒绝，与驱动无关）。

## 2. 部署文件

| 文件 | 作用 |
|---|---|
| `/lib/modules/<release>/kernel/drivers/media/platform/mediatek/vcodec/vcp/mtk-vcp-venc.ko` | VENC V4L2 M2M 前端；注册 `/dev/videoN`（probe 顺序决定） |
| `/lib/modules/<release>/kernel/drivers/remoteproc/mtk_vcp.ko` | VCP 冷启动与 IPI（编码走 `MTK_VCP_ENCODER`，mbox2/service 3） |
| `/lib/modules/<release>/extra/core/mtk-dvfsrc.ko` | DVFSRC provider；VENC 的 `dvfsrc-vcore` 由它提供 |
| `/lib/modules/<release>/extra/core/mtk-dvfsrc-regulator.ko` | DVFSRC VCORE regulator（575–800 mV） |
| `/lib/modules/<release>/extra/core/icc-emi.ko`、`mt8196.ko` | EMI interconnect provider；VENC 的 `venc-ddr` 带宽由它转发给 DVFSRC |
| `/lib/modules/<release>/extra/core/mtk-dvfsrc-regulator.ko` | `dvfsrc-vcore` regulator（575/600/650/725/750/800 mV） |
| `/etc/systemd/system/opd-vcp.service` → `/usr/local/sbin/opd-vcp-up.sh` | 冷启动 VCP、加载 `mtk-vcp-vdec`、`mtk-dvfsrc`、`mtk-dvfsrc-regulator`，再尝试 `modprobe mtk-vcp-venc`（缺文件只告警，不影响解码） |

源码位置：`kernel/patches/17-venc-frontend.patch` 在 `04-media-camera.patch`
之后应用，替换 venc 后端（`mtk_vcp_venc*.c/h`）并新增
`mtk_vcp_venc_drv.c`、`mtk_vcp_venc_h264.c/h`、`mtk_vcp_venc_hevc.c/h`；
`mtk_vcp_vdec*` 与 `mtk_vcp` 核心不受影响。

单独构建（config 里 `CONFIG_VIDEO_MEDIATEK_VCP` 默认未启用，用命令行覆盖）：

```sh
make -C <linux-7.3.4> ARCH=arm64 LLVM=1 \
  M=drivers/media/platform/mediatek/vcodec/vcp \
  CONFIG_VIDEO_MEDIATEK_VCP=m CONFIG_VIDEO_MEDIATEK_VCP_DEC=m modules
```

## 3. 规格与限制

- **H.264 宽度上限 4096**、HEVC **3840**；高度两者都可到 4320。超过上限时
  `TRY_FMT` 会夹取，`SET_FMT` 直接返回 `-EINVAL`（避免客户端按超限尺寸填
  buffer）。HEVC ≥ 3872 宽会让 VCP 固件看门狗重启，3840 正常。
- 输入像素格式：NV12/NV12M/NV21/NV21M（422 会返回 `-EINVAL`）；CAPTURE 为
  `H264` 或 `HEVC` 裸流。
- 控件：bitrate、GOP、I-period、profile、level、repeat-header、force-key；
  `V4L2_ENC_CMD_STOP` 用空 flush 出一帧 0 字节 LAST。
- Profile：Baseline/Main/High（H.264）、Main（HEVC）均实测可解。
- 编码与解码共用 VCP 核：解码会话挂着时再开编码会争用固件，建议不要同时跑
  4K 解码 + 4K 编码。

## 4. 验证命令

```sh
v4l2-ctl --list-devices | grep -A1 "VCP encoder"
ffprobe -v error -show_entries stream=codec_name,profile,level,width,height,nb_frames \
  -of default=nw=1 out.mp4
```

`mtk-vcp-enc 17020000.venc: VCP encoder registered as /dev/video3` 出现在
dmesg 即注册成功；没有该行时先确认 `opd-vcp.service` 已加载 `mtk_vcp`，
再 `modprobe mtk-vcp-venc`。
