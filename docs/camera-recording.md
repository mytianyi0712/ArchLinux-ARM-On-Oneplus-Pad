# 相机录像：PipeWire libcamera 节点的帧率与画幅

## 现象

`kamoso` 录制出来的文件扩展名是 `.mkv`，容器其实是 Ogg/Theora，视频流只有
**1 个 Theora 包**，`duration` 是 `2147483647` 秒；普通播放器打开后立即结束。
同一块板子上 `opd-record`（`libcamerasrc` 直接取流）却能正常录 1080p。

修好帧率之后又暴露出第二个问题：`kamoso` / `camerabin` 录制 640x480 时画面
是**中心裁切**，不是整幅缩放。用户拿到的取景范围比预览窄了一圈。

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

## 根因一：节点不报帧率

`pipewire-libcamera`（SPA 插件 `spa/plugins/libcamera/libcamera-source.cpp`）
在构建 `EnumFormat` 时只写 `format`、`size` 和颜色属性，**从不写
`SPA_FORMAT_VIDEO_framerate`**。

`camerabin` 的采集分支拿不到源的真实帧率，编码器（`theoraenc`）的 caps
被 fixate 到支持范围的最小值 `1/2147483647`；每帧 duration 因此是
`INT32_MAX` 秒，第二帧 PTS 回绕成负数，编码器只写出第一帧。

## 根因二：CAMSV / 软件 ISP 不会缩放

`hi846` 的 `supported_modes[]` 里，640x480 与 1280x720 都是**裁剪窗口**：

| 模式 | 读出窗口 | 是否全画幅 |
| --- | --- | --- |
| 640x480 | 2560x1920 @ (0x58,0x148) | 否 |
| 1280x720 | 2560x1440 @ (0xb0,0x238) | 否 |
| 1632x1224 | 3264x2448 @ (0,0)，2x2 binning | 是 |
| 3264x2448 | 3264x2448，8 MP 原生 | 是（本板当前不可用，见下）|

libcamera 的 simple pipeline 只会挑“能装下请求尺寸的最小传感器模式”，
软件 ISP 的 `DebayerCpu` 对小于输入的输出是**中心裁剪**而不是缩放。
于是请求 640x480 时，链路拿 1632x1224 的全幅帧、先 2x2 binning 到
816x612，再裁中心 640x480 输出——画面只剩约 78% 的视野。实测把 640x480
的录像与 1632x1224 的整帧做特征匹配，尺度为 0.50，正好对应 1280x960 的
中心窗口。

## 修复

补丁 `main/rootfs/patches/pipewire-libcamera/0001-libcamera-source-full-fov.patch`：

1. 每种格式补上 `SPA_FORMAT_VIDEO_framerate = 30/1`；
2. `EnumFormat` 只列出**全画幅**尺寸：816x612（首选）、1632x1224、408x306；
   不再列出 640x480、1280x720 等会被裁切的尺寸。

这样标准客户端拿到的都是全画幅画面；需要 640x480 的程序由 GStreamer
（`videoscale`，camerabin 的 digitalzoom 里就有）从 816x612 自行缩小，
是真正的降采样而不是裁切。

代价是 kamoso 现在录 816x612（全画幅），不再有 640x480 这个被裁切的选项。
816x612 实测能跑满 30 fps（camerabin 录制 7.8 秒 234 个视频包）。

## 构建与安装

在目标机上执行，版本需与已安装的 pipewire 一致（当前为 1.6.11）：

```sh
curl -LO https://gitlab.freedesktop.org/pipewire/pipewire/-/archive/1.6.11/pipewire-1.6.11.tar.gz
tar xzf pipewire-1.6.11.tar.gz

./scripts/build-pipewire-libcamera.sh pipewire-1.6.11 --install
systemctl --user restart wireplumber
```

脚本会先备份发行版原来的 `libspa-libcamera.so` 为 `.dist`，再用本地编译的
版本覆盖。升级 pipewire 包后需要按新版本重新编译，否则 ABI 不匹配。

## 验证

```sh
# 节点应只列出 816x612 / 1632x1224 / 408x306，且带 30/1
pw-cli enum-params <camera-node-id> EnumFormat | head -12

# 用 kamoso 的同款管线（camerabin + pipewiresrc）录 8 秒
ffprobe -v error -count_packets -select_streams v \
	-show_entries stream=nb_read_packets,width,height,r_frame_rate,duration \
	-of default=nw=1 out.mkv
```

修复后输出 816x612、`r_frame_rate=30/1`，8 秒约 234 个视频包，画面与
1632x1224 直出帧缩放后的整幅一致（RMSE 约 7%，只差曝光/白平衡）。

## 已知限制

- 3264x2448（8 MP 原生）模式目前申请会立刻失败（`flow-return -4`），
  原生分辨率还不能用；可用上限是 1632x1224 的 2x2 binning 全幅。
- 软 ISP + 软件编码仍是性能上限：816x612 可跑 30 fps，1632x1224 约 5 fps；
  高分辨率请用 `opd-record`（`libcamerasrc` + `x264enc`，1080p30）。
