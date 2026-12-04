#!/bin/sh
# 下载 opdface 需要的三个 ONNX 模型到 /usr/lib/opdface/models。
# 模型体积合计约 38 MiB，不放进仓库；校验和固定，改动模型时同步更新本文件。
set -eu

DEST="${1:-/usr/lib/opdface/models}"
mkdir -p "$DEST"

fetch() {
    url="$1"; name="$2"; want="$3"
    out="$DEST/$name"
    if [ -f "$out" ] && [ "$(sha256sum "$out" | cut -d' ' -f1)" = "$want" ]; then
        echo "$name: 已存在且校验通过"
        return 0
    fi
    tmp="$out.part"
    echo "$name: 下载 $url"
    curl -fL --retry 3 -o "$tmp" "$url"
    got="$(sha256sum "$tmp" | cut -d' ' -f1)"
    if [ "$got" != "$want" ]; then
        rm -f "$tmp"
        echo "$name: 校验失败（期望 $want，实际 $got）" >&2
        exit 1
    fi
    mv "$tmp" "$out"
    chmod 644 "$out"
}

fetch "https://github.com/opencv/opencv_zoo/raw/main/models/face_detection_yunet/face_detection_yunet_2023mar.onnx" \
      yunet.onnx 8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4
fetch "https://github.com/opencv/opencv_zoo/raw/main/models/face_recognition_sface/face_recognition_sface_2021dec.onnx" \
      sface.onnx 0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79
fetch "https://github.com/PINTO0309/OCEC/releases/download/onnx/ocec_s.onnx" \
      ocec_s.onnx 9a346a08b256ad70725044cd2aa582858e108c6f45d42a9c3415afc604ba9b64

echo "模型已就绪：$DEST"
