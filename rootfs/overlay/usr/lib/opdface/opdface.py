#!/usr/bin/env python3
"""OPD2407 前摄人脸认证引擎。

结构：
  opdface serve            —— 常驻进程，监听 /run/opdface/ctl.sock，按需开前摄
  opdface enroll <user>    —— 采集人脸模板与登录口令，写入 /var/lib/opdface
  opdface verify <user>    —— 直接做一次认证，打印结果（调试用）
  opdface status           —— 列出已登记用户

识别链：YuNet 检测 + SFace 128 维特征比对。不做活体（2026-12-11 决定：
眨眼/转头会把认证拉长数秒，抵消“快速解锁”的目的），安全性由 PAM 侧的
门禁承担——开机首次必须密码、每 72 小时必须重输密码、`sudo` 不挂人脸。
整个链路只依赖 OpenCV（cv2.FaceDetectorYN / cv2.FaceRecognizerSF），不
引入 dlib 绑定。
"""

import argparse
import getpass
import json
import os
import re
import signal
import socket
import subprocess
import sys
import threading
import time

import cv2
import numpy as np

MODELS = os.environ.get("OPDFACE_MODELS", "/usr/lib/opdface/models")
STATE = os.environ.get("OPDFACE_STATE", "/var/lib/opdface")
SOCKET = os.environ.get("OPDFACE_SOCKET", "/run/opdface/ctl.sock")


def _dt_sensor_node():
    """前摄在内核设备树里的位置（soc 节点名随 DTB 版本变）。"""
    for path in ("/sys/firmware/devicetree/base/soc",
                 "/sys/firmware/devicetree/base/soc@0"):
        if os.path.isdir(path):
            return path.replace("/sys/firmware/devicetree/base", "") + \
                "/i2c@11cc1000/camera@21"
    return "/soc/i2c@11cc1000/camera@21"


def _libcamera_id(suffix):
    """按设备树路径后缀问 libcamera 要它实际使用的相机 id。

    libcamera 给平台设备加 `/base` 前缀（`/base/soc/...`），但过去主机
    侧的 `opd-record` 是手拼的、`opdface` 漏了这个前缀，导致
    `libcamerasrc camera-name=/soc/...` 永远找不到相机（2026-12-11 定位）。
    这里直接枚举，前缀怎么变都不会再错。
    """
    for tool in ("/usr/bin/cam", "cam"):
        try:
            out = subprocess.run([tool, "-l"], capture_output=True,
                                 text=True, timeout=8).stdout
        except (OSError, subprocess.SubprocessError):
            continue
        if "Available cameras" in out:
            break
    else:
        return None
    for cid in re.findall(r"\((/[^()]*)\)\s*$", out, re.M):
        if cid.endswith(suffix):
            return cid
    return None


def _dt_camera_name():
    """libcamerasrc 的 camera-name 取自内核设备树路径，跟着 DTB 走。"""
    suffix = _dt_sensor_node()
    return _libcamera_id(suffix) or "/base" + suffix


CAMERA = os.environ.get("OPDFACE_CAMERA") or _dt_camera_name()
WIDTH, HEIGHT = 1280, 720
MATCH_THRESHOLD = 0.40      # SFace 余弦相似度（OpenCV 默认 0.363）
BLINK_CLOSED = 0.35         # 归一化后“闭眼”概率上限
BLINK_OPEN = 0.60           # 归一化后“睁眼”概率下限


def log(msg):
    sys.stderr.write("opdface: %s\n" % msg)
    sys.stderr.flush()


def model(name):
    return os.path.join(MODELS, name)


def profile_path(user):
    return os.path.join(STATE, user + ".json")


def secret_path(user):
    return os.path.join(STATE, user + ".secret")


def valid_user(user):
    return bool(user) and all(c.isalnum() or c in "-_." for c in user)


def load_profile(user):
    with open(profile_path(user), "r", encoding="utf-8") as fh:
        data = json.load(fh)
    data["embedding"] = np.asarray(data["embedding"], dtype=np.float32)
    return data


def save_profile(user, data):
    os.makedirs(STATE, exist_ok=True)
    os.chmod(STATE, 0o700)
    out = dict(data)
    out["embedding"] = [float(v) for v in np.asarray(data["embedding"]).ravel()]
    path = profile_path(user)
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fh:
        json.dump(out, fh, indent=2)
    os.chmod(tmp, 0o600)
    os.replace(tmp, path)


def cosine(a, b):
    a = np.asarray(a, dtype=np.float32).ravel()
    b = np.asarray(b, dtype=np.float32).ravel()
    na, nb = np.linalg.norm(a), np.linalg.norm(b)
    if na == 0 or nb == 0:
        return 0.0
    return float(np.dot(a, b) / (na * nb))


# ---------------------------------------------------------------- camera ----

class Camera:
    """libcamerasrc 抓帧；OpenCV 只拿到 BGR 帧，不关心 ISP 细节。"""

    # When the sensor/CAMSV path is down (V4L2 queue errors that need a driver
    # fix), every PAM request would otherwise wait seconds before falling back
    # to the password.  After two consecutive open failures, answer "no camera"
    # immediately for a minute.
    _fail_until = 0.0
    _fail_count = 0

    def __init__(self):
        import gi

        gi.require_version("Gst", "1.0")
        from gi.repository import Gst

        Gst.init(None)
        desc = (
            "libcamerasrc camera-name=%s ! "
            "video/x-raw,format=RGB,width=%d,height=%d ! "
            "videoconvert ! video/x-raw,format=BGR ! "
            "appsink name=sink max-buffers=2 drop=true sync=false"
            % (CAMERA, WIDTH, HEIGHT)
        )
        self._pipeline = Gst.parse_launch(desc)
        self._sink = self._pipeline.get_by_name("sink")
        self._gst = Gst

    def open(self):
        if time.time() < Camera._fail_until:
            raise RuntimeError("camera marked unavailable after recent errors")
        self._pipeline.set_state(self._gst.State.PLAYING)
        # set_state() is asynchronous; a broken sensor shows up as a pipeline
        # that never reaches PLAYING.  Waiting here (bounded) turns "black
        # frames forever" into an error the caller can report.
        _ret, state, _pending = self._pipeline.get_state(3 * self._gst.SECOND)
        if state != self._gst.State.PLAYING:
            Camera._fail_count += 1
            if Camera._fail_count >= 2:
                Camera._fail_until = time.time() + 60
                Camera._fail_count = 0
            raise RuntimeError("camera did not reach PLAYING (%s)" % state)
        Camera._fail_count = 0
        Camera._fail_until = 0.0

    def close(self):
        # Bounded: after a V4L2 I/O error the streaming thread can sit in a
        # driver ioctl, and an unbounded state change would block the PAM
        # request that is waiting for its answer (seen on 2026-12-11: the
        # engine stopped answering for minutes).
        try:
            # EOS 先让 libcamera 把在途请求跑完。直接 set_state(NULL) 时
            # libcamera 0.7.2 会在 PipelineHandler::stop() 里撞上
            # "queuedRequests_.empty()" 断言并 SIGABRT（2026-12-11 实测，
            # 崩溃后的残留在流状态还会让下一次开流报 no frame）。
            bus = self._pipeline.get_bus()
            self._pipeline.send_event(self._gst.Event.new_eos())
            bus.timed_pop_filtered(
                1 * self._gst.SECOND,
                self._gst.MessageType.EOS | self._gst.MessageType.ERROR)
        except Exception:
            pass
        try:
            self._pipeline.set_state(self._gst.State.NULL)
            self._pipeline.get_state(1 * self._gst.SECOND)
        except Exception:
            pass

    def close_async(self):
        """Tear down in the background: the driver may hold the streaming
        thread until its own timeouts expire, and the caller is a PAM stack."""
        threading.Thread(target=self.close, daemon=True).start()

    def frame(self, timeout_ms=1500):
        sample = self._sink.emit("try-pull-sample", timeout_ms * 1000 * 1000)
        if sample is None:
            return None
        buf = sample.get_buffer()
        raw = buf.extract_dup(0, buf.get_size())
        if len(raw) != WIDTH * HEIGHT * 3:
            return None
        return np.frombuffer(raw, np.uint8).reshape(HEIGHT, WIDTH, 3)


# ---------------------------------------------------------------- models ----

class Models:
    def __init__(self):
        self.detector = cv2.FaceDetectorYN.create(
            model("yunet.onnx"), "", (WIDTH, HEIGHT), 0.7, 0.3, 5000
        )
        self.sface = cv2.FaceRecognizerSF.create(model("sface.onnx"), "")
        self.ocec = cv2.dnn.readNet(model("ocec_s.onnx"))

    def detect(self, frame):
        _, faces = self.detector.detect(frame)
        if faces is None or len(faces) == 0:
            return None
        # 取面积最大的人脸，避免背景小脸干扰
        areas = faces[:, 2] * faces[:, 3]
        return faces[int(np.argmax(areas))]

    def embedding(self, frame, face):
        row = np.asarray(face[:14], dtype=np.float32).reshape(1, 14)
        aligned = self.sface.alignCrop(frame, row)
        feat = self.sface.feature(aligned)
        return np.asarray(feat, dtype=np.float32).ravel()

    def eye_open(self, frame, face):
        """返回左右眼“睁眼”概率，OCEC 输入 40x24。

        眼框按瞳距缩放（而不是脸宽）：脸宽会随头发/下巴变化，实测在
        眼镜+侧转时会框到眉毛，闭眼被判成睁眼。0.45×0.30 的瞳距比例
        在闭眼/睁眼样本上分离最干净，中心略上移到眼睑。
        """
        eyes = np.asarray(face[4:14], dtype=np.float32).reshape(5, 2)[:2]
        dist = float(np.linalg.norm(eyes[1] - eyes[0]))
        ew, eh = max(8, int(dist * 0.45)), max(6, int(dist * 0.30))
        dy = int(-dist * 0.08)
        out = []
        for cx, cy in eyes:
            x0 = max(0, int(cx) - ew // 2)
            y0 = max(0, int(cy) + dy - eh // 2)
            crop = frame[y0:y0 + eh, x0:x0 + ew]
            if crop.size == 0:
                out.append(0.5)
                continue
            blob = cv2.dnn.blobFromImage(
                cv2.resize(crop, (40, 24)), 1.0 / 255.0, (40, 24), swapRB=True
            )
            self.ocec.setInput(blob)
            out.append(float(self.ocec.forward().ravel()[0]))
        return out


# --------------------------------------------------------------- verify ----

class Blink:
    """先闭后睁才算一次眨眼。

    必须先在本次会话里看到连续的睁眼帧，再出现连续两帧闭眼，然后重新
    睁眼——开机时第一帧恰好是闭眼、或单帧误判，都不会被当成活体。
    """

    def __init__(self, polarity=1.0):
        self.polarity = polarity
        self.open_run = 0
        self.closed_run = 0
        self.seen = False

    def phone(self, probs, open_ref, close_ref):
        # 把模型原始输出映射成 0..1 的“睁眼”概率；两眼的基准可以不同
        hi_ref = open_ref if isinstance(open_ref, (list, tuple)) else [open_ref]
        lo_ref = close_ref if isinstance(close_ref, (list, tuple)) else [close_ref]
        out = []
        for i, p in enumerate(probs):
            value = p if self.polarity > 0 else 1.0 - p
            hi = max(float(hi_ref[i % len(hi_ref)]), 0.05)
            lo = min(float(lo_ref[i % len(lo_ref)]), hi - 0.05)
            span = max(0.05, hi - lo)
            out.append(float(np.clip((value - lo) / span, 0.0, 1.0)))
        return out

    def update(self, probs, open_ref, close_ref):
        norm = self.phone(probs, open_ref, close_ref)
        both_open = min(norm) >= BLINK_OPEN
        both_closed = max(norm) <= BLINK_CLOSED
        if both_open:
            if self.closed_run >= 2 and self.open_run >= 3:
                self.seen = True
            self.open_run += 1
            self.closed_run = 0
        elif both_closed:
            self.open_run = 0
            self.closed_run += 1
        return self.seen


def verify(user, timeout=8.0, need_blink=False, models=None, warmup=True):
    prof = load_profile(user)
    if models is None:
        models = Models()
    # The deadline counts from the moment the caller asked, including the
    # camera start: on this tablet the first frame can take seconds after a
    # suspend, and a "3 s" request that takes 15 s is not a 3 s request.
    deadline = time.time() + timeout
    cam = None
    # mtk-camsv answers a start with no frames by returning -EIO and expects
    # the next open to try again (docs/status.md: “零帧启动（已加自愈）”), so one
    # failed open is not a verdict.  A fresh pipeline is built per attempt:
    # after an error the old one stays in ERROR/PAUSED and never recovers.
    attempts = 0
    while attempts < 2 and time.time() < deadline:
        if time.time() < Camera._fail_until:
            log("camera is marked unavailable, not retrying")
            break
        attempts += 1
        cam = Camera()
        try:
            cam.open()
            break
        except Exception as exc:
            log("camera open failed (attempt %d): %r" % (attempts, exc))
            cam.close_async()
            cam = None
            time.sleep(0.2)
    if cam is None:
        return {"ok": False, "reason": "camera"}
    blink = Blink(prof.get("polarity", 1.0))
    open_ref = prof.get("open_ref", 0.95)
    close_ref = prof.get("close_ref", 0.05)
    best = 0.0
    frames = 0
    try:
        if warmup:
            # 前摄自动曝光需要若干帧才稳定
            t = min(time.time() + 1.2, deadline)
            while time.time() < t:
                cam.frame(400)
        while time.time() < deadline:
            frame = cam.frame(800)
            if frame is None:
                continue
            face = models.detect(frame)
            if face is None:
                continue
            frames += 1
            score = cosine(prof["embedding"], models.embedding(frame, face))
            best = max(best, score)
            live = False
            if need_blink:
                probs = models.eye_open(frame, face)
                live = blink.update(probs, open_ref, close_ref)
            if score >= MATCH_THRESHOLD and (live or not need_blink):
                return {
                    "ok": True,
                    "score": round(score, 4),
                    "liveness": live,
                    "frames": frames,
                    "reason": "match",
                }
        if best >= MATCH_THRESHOLD:
            reason = "no-blink" if need_blink else "match"
        elif frames == 0:
            reason = "no-face"
        else:
            reason = "no-match"
        return {
            "ok": False,
            "score": round(best, 4),
            "liveness": blink.seen,
            "frames": frames,
            "reason": reason,
        }
    finally:
        cam.close()


# --------------------------------------------------------------- enroll ----

def enroll(user):
    if os.geteuid() != 0:
        log("需要 root 运行（写入 /var/lib/opdface）")
        return 1
    if not valid_user(user):
        log("用户名不合法")
        return 1
    models = Models()
    cam = Camera()
    cam.open()
    embs, opens = [], []
    print("请正对前摄、睁眼看向镜头（约 3 秒）…", flush=True)
    deadline = time.time() + 12
    try:
        t = time.time() + 1.2
        while time.time() < t:
            cam.frame(400)
        while len(embs) < 24 and time.time() < deadline:
            frame = cam.frame(800)
            if frame is None:
                continue
            face = models.detect(frame)
            if face is None:
                continue
            embs.append(models.embedding(frame, face))
            opens.append(models.eye_open(frame, face))
    finally:
        cam.close()
    if len(embs) < 8:
        log("有效人脸帧只有 %d 帧，太少了，请靠近一点重试" % len(embs))
        return 1

    print("请眨两下眼（保持 10 秒）…", flush=True)
    closed = []
    cam.open()
    t = time.time() + 1.0
    while time.time() < t:
        cam.frame(400)
    deadline = time.time() + 10
    try:
        while time.time() < deadline:
            frame = cam.frame(800)
            if frame is None:
                continue
            face = models.detect(frame)
            if face is None:
                continue
            p = models.eye_open(frame, face)
            hi = float(np.mean(opens, axis=0).min())
            if max(p) < hi - 0.25:
                closed.append(p)
    finally:
        cam.close()

    emb = np.mean(np.stack(embs), axis=0)
    emb /= np.linalg.norm(emb)
    open_ref = [float(v) for v in np.mean(np.stack(opens), axis=0)]
    open_hi = min(open_ref)
    if closed:
        close_ref = [float(v) for v in np.mean(np.stack(closed), axis=0)]
    else:
        close_ref = [open_hi - 0.5, open_hi - 0.5]
    # OCEC 输出“睁眼”为高时 polarity=1；若闭眼帧数值更高则反转
    polarity = 1.0 if float(np.mean(close_ref)) < float(np.mean(open_ref)) else -1.0
    print("睁眼基准 %.2f / %.2f，眨眼样本 %d 帧" %
          (open_ref[0], open_ref[1], len(closed)), flush=True)

    pw1 = getpass.getpass("请输入 %s 的登录口令（用于解锁密钥环，不会显示）：" % user)
    pw2 = getpass.getpass("再输入一次：" )
    if pw1 != pw2:
        log("两次口令不一致")
        return 1
    if not pw1:
        log("口令为空，放弃")
        return 1

    save_profile(user, {
        "embedding": emb,
        "open_ref": open_ref,
        "close_ref": close_ref,
        "polarity": polarity,
        "threshold": MATCH_THRESHOLD,
        "created": int(time.time()),
        "camera": CAMERA,
    })
    path = secret_path(user)
    tmp = path + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as fh:
        fh.write(pw1 + "\n")
    os.replace(tmp, path)
    print("已登记 %s：%s" % (user, profile_path(user)))
    return 0


# ---------------------------------------------------------------- serve ----

def enroll_quick(user, models=None, seconds=4.0, min_frames=8):
    """D-Bus 登记路径：只采人脸模板，不要求眨眼、不读口令。

    KDE 的“用户→指纹”向导没有命令行交互，也没有地方输入登录口令；它调
    EnrollStart 时我们就走这条路径。睁闭眼基准用默认值（OCEC 实测高=睁眼），
    之后可以用 `opdface set-secret` 补上口令，钱包才会跟着解锁。
    """
    models = models or Models()
    cam = Camera()
    cam.open()
    embs, opens = [], []
    try:
        warm = time.time() + 1.2
        while time.time() < warm:
            cam.frame(400)
        deadline = time.time() + seconds
        while time.time() < deadline and len(embs) < 30:
            frame = cam.frame(800)
            if frame is None:
                continue
            face = models.detect(frame)
            if face is None:
                continue
            embs.append(models.embedding(frame, face))
            opens.append(models.eye_open(frame, face))
    finally:
        cam.close()
    if len(embs) < min_frames:
        return None, len(embs)
    emb = np.mean(np.stack(embs), axis=0)
    emb /= np.linalg.norm(emb)
    open_ref = [float(v) for v in np.mean(np.stack(opens), axis=0)]
    save_profile(user, {
        "embedding": emb,
        "open_ref": open_ref,
        "close_ref": [max(0.0, v - 0.5) for v in open_ref],
        "polarity": 1.0,
        "threshold": MATCH_THRESHOLD,
        "created": int(time.time()),
        "camera": CAMERA,
        "source": "dbus-enroll",
    })
    return {"open_ref": open_ref, "frames": len(embs)}, len(embs)


class AuthTimeout(Exception):
    """A request exceeded its deadline (wedged camera, ISP error, ...)."""


def _on_alarm(_signum, _frame):
    raise AuthTimeout()


def serve(socket_path=SOCKET):
    if os.geteuid() != 0:
        log("需要 root 运行")
        return 1
    os.makedirs(os.path.dirname(socket_path), exist_ok=True)
    try:
        os.unlink(socket_path)
    except FileNotFoundError:
        pass
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(socket_path)
    os.chmod(socket_path, 0o600)
    srv.listen(8)
    log("listening on %s" % socket_path)
    lock = threading.Lock()
    models = None

    # One hard deadline per request.  The camera stack can block inside a
    # driver ioctl (V4L2 "Failed to queue buffer: Input/output error" on
    # 2026-12-11 left the engine silent for minutes), and PAM waits
    # synchronously for this answer, so no timeout that lives below this point
    # is enough.  SIGALRM is delivered to the main thread, which is the thread
    # that handles every request here.
    signal.signal(signal.SIGALRM, _on_alarm)

    while True:
        conn, _ = srv.accept()
        try:
            data = conn.makefile("rwb", buffering=0)
            line = data.readline(65536)
            if not line:
                continue
            req = json.loads(line.decode("utf-8", "replace"))
            cmd = req.get("cmd")
            user = str(req.get("user", ""))
            try:
                timeout = float(req.get("timeout", 8.0))
            except (TypeError, ValueError):
                timeout = 8.0
            timeout = min(max(timeout, 1.0), 60.0)

            if not valid_user(user) or cmd not in ("verify", "enroll"):
                resp = {"ok": False, "reason": "bad-request"}
            elif not lock.acquire(blocking=False):
                # 摄像头同时只能给一个请求用；旧的请求已经卡住时不要排队。
                resp = {"ok": False, "reason": "busy"}
            else:
                signal.setitimer(signal.ITIMER_REAL, timeout + 6.0)
                try:
                    if cmd == "enroll":
                        if models is None:
                            models = Models()
                        try:
                            info, frames = enroll_quick(
                                user, models=models, seconds=timeout,
                            )
                        except Exception as exc:
                            log("enroll failed: %r" % (exc,))
                            info, frames = None, 0
                        resp = ({"ok": True, "frames": frames,
                                 "open_ref": info["open_ref"]} if info else
                                {"ok": False, "reason": "no-face",
                                 "frames": frames})
                    elif not os.path.exists(profile_path(user)):
                        resp = {"ok": False, "reason": "not-enrolled"}
                    else:
                        if models is None:
                            models = Models()
                        try:
                            resp = verify(
                                user,
                                timeout=timeout,
                                need_blink=bool(req.get("liveness", False)),
                                models=models,
                                warmup=False,
                            )
                        except Exception as exc:  # 相机异常不应卡住调用方
                            log("verify failed: %r" % (exc,))
                            resp = {"ok": False, "reason": "error"}
                except AuthTimeout:
                    log("request for %s timed out after %.0f s"
                        % (user, timeout + 6.0))
                    resp = {"ok": False, "reason": "timeout"}
                finally:
                    signal.setitimer(signal.ITIMER_REAL, 0)
                    lock.release()
            data.write((json.dumps(resp) + "\n").encode("utf-8"))
        except Exception as exc:
            log("request failed: %r" % (exc,))
        finally:
            try:
                conn.close()
            except Exception:
                pass


def verify_image(user, path, models=None):
    """离线调试：用一张图片跑检测、特征与眼状态，不开摄像头。"""
    prof = load_profile(user)
    models = models or Models()
    frame = cv2.imread(path)
    if frame is None:
        return {"ok": False, "reason": "bad-image"}
    face = models.detect(frame)
    if face is None:
        return {"ok": False, "reason": "no-face"}
    score = cosine(prof["embedding"], models.embedding(frame, face))
    probs = models.eye_open(frame, face)
    norm = Blink(prof.get("polarity", 1.0)).phone(
        probs, prof.get("open_ref", 0.95), prof.get("close_ref", 0.05)
    )
    return {
        "ok": score >= MATCH_THRESHOLD,
        "score": round(score, 4),
        "eye_open": [round(v, 3) for v in norm],
        "reason": "offline",
    }


def set_secret(user):
    """单独设置登录口令；D-Bus/图形界面登记后用它补齐 KWallet 解锁。"""
    if os.geteuid() != 0:
        log("需要 root 运行")
        return 1
    if not valid_user(user) or not os.path.exists(profile_path(user)):
        log("用户未登记")
        return 1
    pw1 = getpass.getpass("请输入 %s 的登录口令（用于解锁密钥环）：" % user)
    pw2 = getpass.getpass("再输入一次：")
    if pw1 != pw2 or not pw1:
        log("两次口令不一致或为空")
        return 1
    path = secret_path(user)
    tmp = path + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as fh:
        fh.write(pw1 + "\n")
    os.replace(tmp, path)
    print("已保存 %s 的口令" % user)
    return 0


def main(argv):
    ap = argparse.ArgumentParser(prog="opdface")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("serve")
    p = sub.add_parser("enroll")
    p.add_argument("user")
    p = sub.add_parser("set-secret")
    p.add_argument("user")
    p = sub.add_parser("verify")
    p.add_argument("user")
    p.add_argument("--timeout", type=float, default=8.0)
    p.add_argument("--liveness", action="store_true",
                   help="要求眨眼活体（默认关闭）")
    p.add_argument("--image", help="离线调试：用图片代替摄像头")
    sub.add_parser("status")
    args = ap.parse_args(argv)

    if args.cmd == "serve":
        return serve()
    if args.cmd == "enroll":
        return enroll(args.user)
    if args.cmd == "set-secret":
        return set_secret(args.user)
    if args.cmd == "verify":
        if args.image:
            result = verify_image(args.user, args.image)
        else:
            result = verify(
                args.user, timeout=args.timeout, need_blink=args.liveness
            )
        print(json.dumps(result, ensure_ascii=False))
        return 0 if result["ok"] else 2
    if args.cmd == "status":
        if not os.path.isdir(STATE):
            return 0
        for name in sorted(os.listdir(STATE)):
            if name.endswith(".json"):
                print(name[:-5])
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
