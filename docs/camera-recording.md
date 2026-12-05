# 相机录像：全画幅、平滑的 H.264 输出

## 现象

`kamoso` 录制出来的文件扩展名是 `.mkv`，容器其实是 Ogg/Theora，视频流只有
**1 个 Theora 包**，`duration` 是 `2147483647` 秒。修好之后又暴露出两个问题：
低分辨率录像是**中心裁切**而不是整幅缩放；每次按下录制，文件开头有约 **2 秒**
的空洞或卡顿。

## 链路

这块板子的 CAMSV 不是可用的 V4L2 capture 节点，所以
`/etc/wireplumber/wireplumber.conf.d/90-opd2407-camera.conf` 关掉了 v4l2 监控，
只保留 libcamera 监控：

```text
wireplumber.profiles = { main = { monitor.v4l2 = disabled; monitor.libcamera = required } }
```

`GstDeviceMonitor` 因此返回 **pipewiresrc**（WirePlumber 用
`pipewire-libcamera` 创建的节点），不是 `libcamerasrc`。`kamoso` 的
`webcamcontrol.cpp` 用 `gst_device_create_element()` 拿到这个元素，再交给
`wrappercamerabinsrc` + `camerabin`，自己并不设置任何 caps。

## 根因

### 1. 节点不报帧率

`pipewire-libcamera`（SPA 插件 `spa/plugins/libcamera/libcamera-source.cpp`）
在构建 `EnumFormat` 时只写 `format`、`size` 和颜色属性，**从不写
`SPA_FORMAT_VIDEO_framerate`**。`camerabin` 的采集分支拿不到源的真实帧率，
编码器的 caps 被 fixate 到支持范围的最小值 `1/2147483647`；每帧 duration 因此
是 `INT32_MAX` 秒，第二帧 PTS 回绕成负数，编码器只写出第一帧。

### 2. CAMSV / 软件 ISP 不会缩放

`hi846` 的 `supported_modes[]` 里，640x480 与 1280x720 都是**裁剪窗口**：

| 模式 | 读出窗口 | 是否全画幅 |
| --- | --- | --- |
| 640x480 | 2560x1920 @ (0x58,0x148) | 否 |
| 1280x720 | 2560x1440 @ (0xb0,0x238) | 否 |
| 1632x1224 | 3264x2448 @ (0,0)，2x2 binning | 是 |
| 3264x2448 | 3264x2448，8 MP 原生 | 是（本板当前不可用，见下）|

libcamera 的 simple pipeline 只挑“能装下请求尺寸的最小传感器模式”，软件 ISP 的
`DebayerCpu` 对小于输入的输出是**中心裁剪**而不是缩放。请求 640x480 时，链路
拿 1280x720 或 1632x1224 的窗口再裁中心，画面只剩约 78% 的视野。

### 3. 录制开始时重连了 PipeWire 流

`camerabin` 在 `start-capture` 时把视频分支接到 tee 上，`pipewiresrc` 会收到一次
caps 重协商。它当时只比较“新 caps 是否与当前 caps 完全相等”，而新的 caps 仍是
范围（width/height 未固定），永远不相等，于是**无条件断开并重连** PipeWire 流。
libcamera 重新起流要约 1.8 秒，这就是文件开头空洞/卡顿的来源。

## 修复

三个补丁：

1. `rootfs/patches/pipewire-libcamera/0001-libcamera-source-full-fov.patch`
   - 补上 `SPA_FORMAT_VIDEO_framerate = 24/1`；
   - `EnumFormat` 只列出两个全画幅尺寸：**1632x1224**（默认，流畅录像）与
     **3260x2448**（8 MP 原生；传感器输出 3264 列，软件 debayer 保留 2 像素
     插值边界，所以最大输出是 3260x2448，仍是完整视野）。不再列出任何会被
     裁切的尺寸。需要 640x480/816x612 的程序由客户端从这两个尺寸缩小。
2. `rootfs/patches/pipewire-libcamera/0002-gstpipewiresrc-skip-redundant-renegotiation.patch`
   - 只要当前 caps 仍然满足新的约束（`gst_caps_is_subset`），就跳过断开重连。
     格式差异交给下游的 `videoconvert`。
3. `rootfs/patches/gst-camerabin/0001-camerabin-full-fov-h264.patch`
   - 默认录像 profile 改为 **Matroska + H.264（x264enc ultrafast、zerolatency）
     + Vorbis**，并设 variable-framerate；
   - 默认输出 **1920x1080、16:9、30 fps**：采集分支先钉住全画幅
     1632x1224@24 的源，再 `videocrop` 把 4:3 裁成 16:9、`videoscale` 缩放到
     目标尺寸、`videorate` 补到 30 fps。不向源要 1080p，避免 libcamera 选
     裁剪模式；
   - `start-capture` 不再把源 caps 重置为 ANY、也不再查询 allowed caps
     （那次查询会阻塞流线程直到编码分支就绪）；
   - 仅在模式真正变化时要求重协商。

另外 `rootfs/overlay/etc/environment.d/90-opd-gst-rank.conf` 把
`v4l2h264enc` 的 rank 降到 0：`mtk-vcp-venc` 的 V4L2 M2M 前端在 GStreamer 的
`v4l2h264enc` 里 `REQBUFS` 返回 0 个 buffer（ffmpeg 的 `h264_v4l2m2m` 正常），
降级后 camerabin 会选 `x264enc`。

## 分辨率档位

`camerabin` 的 `video-capture-caps` 决定输出尺寸，任何客户端（kamoso、
`gst-launch`、自己的 GStreamer 程序）都可以设：

| 请求 | 输出 | 说明 |
| --- | --- | --- |
| 不设置 | 1920x1080 @ 30 | 默认值，16:9，全画幅缩放 |
| `video/x-raw,width=1280,height=720,framerate=30/1` | 1280x720 @ 30 | 常见 720p |
| `video/x-raw,width=2560,height=1440,framerate=30/1` | 2560x1440 @ 30 | 2K；源仍是 1632x1224，属于放大 |

采集用的是 1632x1224 的 2x2 binning 模式，画面是完整 4:3 视野；16:9 的上下
裁剪和缩放都在 GStreamer 里完成，所以降低分辨率不会改变视野，只是重采样。
2K 目前从 1632 源放大，细节不如 8 MP 直采；要原生 2K 需要让采集分支改用
3260x2448 源，属于后续优化。

## 构建与安装

在目标机上执行，版本需与已安装的包一致（pipewire 1.6.11、gst-plugins-bad
1.28.9）：

```sh
# PipeWire 的 SPA 节点与 GStreamer 源插件
curl -LO https://gitlab.freedesktop.org/pipewire/pipewire/-/archive/1.6.11/pipewire-1.6.11.tar.gz
tar xzf pipewire-1.6.11.tar.gz
./scripts/build-pipewire-libcamera.sh pipewire-1.6.11 --install

# camerabin
curl -LO https://gstreamer.freedesktop.org/src/gst-plugins-bad/gst-plugins-bad-1.28.9.tar.xz
tar xf gst-plugins-bad-1.28.9.tar.xz
./scripts/build-gst-camerabin.sh gst-plugins-bad-1.28.9 --install

# WirePlumber 是用户服务
systemctl --user restart wireplumber
```

脚本会先把发行版原来的 `.so` 备份为 `.dist`。升级 pipewire 或
gst-plugins-bad 后需要按新版本重新编译，否则 ABI 不匹配。

## 验证

```sh
# 节点应只列出 1632x1224，且带 24/1
pw-cli enum-params <camera-node-id> EnumFormat | head -12

# kamoso 录 8 秒后
ffprobe -v error -count_frames -select_streams v \
	-show_entries stream=codec_name,width,height,r_frame_rate,nb_read_frames \
	-of default=nw=1 out.mkv
```

修复后默认输出 `h264`、1920x1080、`30/1`，8 秒约 210 帧（源 24 fps，不足的
帧由 `videorate` 复制）；帧间隔最大 34 ms，第一帧 PTS 为 0，按下录制那一刻的
画面就在文件里。`video-capture-caps` 设成 1280x720 或 2560x1440 时同样输出
30/1。

## 已知限制

- 8 MP 模式对外是 3260x2448：传感器本身输出 3264x2448，libcamera 的
  `DebayerCpu` 为保证边缘插值会保留 2 像素边界，最大输出宽度是 3264-4=3260。
  画面仍是完整视野，只少了每侧 2 列的插值边界。直接向 `libcamerasrc` 请求
  3264x2448 会因 caps 不匹配返回 `not-negotiated (-4)`，请按 3260x2448 请求。
- 软 ISP + x264 在 1632x1224 下约 26 fps；3260x2448 约 14 fps（debayer 单帧
  ~53 ms，x264 也接近上限）。节点对外统一报 24 fps，高分辨率下实际帧率更低。
- 2K（2560x1440）和 1080p 都从 1632x1224 源缩放，2K 属于放大；帧率靠
  `videorate` 复制补到 30，实际采集仍约 24 fps。
- `opd-record` 仍可用于 1080p30 的快速录制。
