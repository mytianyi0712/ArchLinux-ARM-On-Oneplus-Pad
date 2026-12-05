# 相机录像：PipeWire libcamera 节点的帧率缺失

## 现象

`kamoso` 录制出来的文件扩展名是 `.mkv`，容器其实是 Ogg/Theora，视频流只有
**1 个 Theora 包**，`duration` 是 `2147483647` 秒；普通播放器打开后立即结束。
同一块板子上 `opd-record`（`libcamerasrc` 直接取流）却能正常录 1080p。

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

`pipewire-libcamera`（SPA 插件 `spa/plugins/libcamera/libcamera-source.cpp`）
在构建 `EnumFormat` 时只写 `format`、`size` 和颜色属性，**从不写
`SPA_FORMAT_VIDEO_framerate`**。

`camerabin` 的采集分支拿不到源的真实帧率，编码器（`theoraenc`）的 caps
被 fixate 到支持范围的最小值 `1/2147483647`；每帧 duration 因此是
`INT32_MAX` 秒，第二帧 PTS 回绕成负数，编码器只写出第一帧。录像文件里
自然就只有一个视频包。

内核与传感器侧没有问题：`hi846` 的各模式都是 30 fps，`libcamerasrc` 直接
取流可跑到 22 fps 以上，CAMSV 的 `frames` 计数也稳定在 30 fps。

## 修复

`main/rootfs/patches/pipewire-libcamera/0001-libcamera-source-advertise-framerate.patch`
为每种格式补上 `SPA_FORMAT_VIDEO_framerate = 30/1`。

首选尺寸仍然是 640x480：这是 hi846 的原生模式，也是本板“软件 ISP + 软件
编码器”能维持 30 fps 的唯一常用尺寸。实测同一 camerabin 管线（kamoso 的
同款结构）默认 640x480 时 12 秒录到 190 帧（约 16 fps），1280x720 只有
约 5 fps——软件 ISP 缩放和 Theora 软编都跟不上。需要高分辨率的场景用
`opd-record`（`libcamerasrc` + `x264enc`，1080p30）或显式请求更大的 caps。

构建与安装（在目标机上执行，版本需与已安装的 pipewire 一致，当前为 1.6.11）：

```sh
# 取得与发行版一致的源码树
curl -LO https://gitlab.freedesktop.org/pipewire/pipewire/-/archive/1.6.11/pipewire-1.6.11.tar.gz
tar xzf pipewire-1.6.11.tar.gz

./scripts/build-pipewire-libcamera.sh pipewire-1.6.11 --install
systemctl --user restart wireplumber
```

脚本会先备份发行版原来的 `libspa-libcamera.so` 为 `.dist`，再用本地编译的
版本覆盖。升级 pipewire 包后需要按新版本重新编译，否则 ABI 不匹配。

## 验证

```sh
# 节点首选项应为 640x480 且带 30/1
pw-cli enum-params <camera-node-id> EnumFormat | head -12

# 用 kamoso 的同款管线（camerabin + pipewiresrc）录 12 秒
ffprobe -v error -count_frames -select_streams v \
	-show_entries stream=nb_read_frames,width,height,r_frame_rate,duration \
	-of default=nw=1 out.mkv
```

修复后输出 640×480、`r_frame_rate=30/1`，视频包不再是 1 个，12 秒文件
约 190 帧。软 ISP 与软件编码仍是后续性能上限，但“只写 1 帧 / duration
溢出”的故障已经消除。
