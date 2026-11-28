#!/usr/bin/env python3
"""Contrast autofocus for the OPD2407 GT9779 VCM.

Runs as the desktop user.  It watches PipeWire for a camera consumer (Kamoso,
browser, ...), taps the libcamera source at a low resolution, measures
sharpness, and moves the VCM through /dev/v4l-subdev3.

The kernel camera driver only exposes focus_absolute; the "simple" libcamera
IPA has no AF algorithm, so this userspace loop supplies one.
"""

import json
import os
import subprocess
import sys
import threading
import time

import gi

gi.require_version("Gst", "1.0")
gi.require_version("GstVideo", "1.0")
from gi.repository import GLib, Gst, GstVideo  # noqa: E402

Gst.init(None)

POLL_SEC = 2.0
FRAME_W, FRAME_H = 480, 360
FOCUS_MIN, FOCUS_MAX = 0, 1023

# Coarse positions: 0 is infinity, 1023 is closest focus.
COARSE = [0, 128, 256, 384, 512, 640, 768, 896, 1023]
FINE_STEP = 32
FINE_SPAN = 96


def log(msg):
    print(msg, flush=True)


def run(cmd, timeout=3):
    try:
        return subprocess.run(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            timeout=timeout, text=True,
        )
    except (OSError, subprocess.TimeoutExpired):
        return None


def discover_camera():
    """Return (pipewire node name, vcm device) or (None, None)."""
    dump = run(["pw-dump"], timeout=5)
    node = None
    if dump and dump.returncode == 0:
        try:
            objs = json.loads(dump.stdout)
        except json.JSONDecodeError:
            objs = []
        for obj in objs:
            if obj.get("type") != "PipeWire:Interface:Node":
                continue
            props = obj.get("info", {}).get("props", {})
            path = props.get("object.path", "")
            if path.startswith("libcamera:") and props.get("media.class") == "Video/Source":
                node = props.get("node.name")
                break
    if not node:
        node = "libcamera_input._base_soc_0_i2c_11b71000_camera_20"

    dev = "/dev/v4l-subdev3"
    e = run(["media-ctl", "-d", "/dev/media0", "-e", "gt9779 13-000c"], timeout=3)
    if e and e.returncode == 0 and e.stdout.strip():
        dev = e.stdout.strip()
    return node, dev


def camera_is_busy(our_pid):
    """True if some other process has a running video capture stream."""
    dump = run(["pw-dump"], timeout=5)
    if not dump or dump.returncode != 0:
        return False
    try:
        objs = json.loads(dump.stdout)
    except json.JSONDecodeError:
        return False
    for obj in objs:
        if obj.get("type") != "PipeWire:Interface:Node":
            continue
        info = obj.get("info", {})
        props = info.get("props", {})
        if props.get("media.class") != "Stream/Input/Video":
            continue
        if info.get("state") != "running":
            continue
        try:
            pid = int(props.get("application.process.id", "0"))
        except ValueError:
            pid = 0
        if pid == our_pid:
            continue
        return True
    return False


class Af:
    def __init__(self, vcm):
        self.vcm = vcm
        self.cond = threading.Condition()
        self.seq = 0
        self.metric = None
        self.metrics = []
        self.sink = None
        self.pipeline = None
        self.last_best = 0.0

    def set_focus(self, pos):
        pos = max(FOCUS_MIN, min(FOCUS_MAX, int(pos)))
        run(["v4l2-ctl", "-d", self.vcm, "--set-ctrl",
             f"focus_absolute={pos}"], timeout=2)
        return pos

    def _on_sample(self, sink):
        sample = sink.emit("pull-sample")
        if sample is None:
            return Gst.FlowReturn.OK
        buf = sample.get_buffer()
        caps = sample.get_caps()
        vinfo = GstVideo.VideoInfo.new()
        vinfo.from_caps(caps)
        ok, mapinfo = buf.map(Gst.MapFlags.READ)
        if not ok:
            return Gst.FlowReturn.OK
        try:
            data = bytes(mapinfo.data)
            w, h, stride = vinfo.width, vinfo.height, vinfo.stride[0]
            # Central 70%, sample every other pixel: cheap gradient metric.
            x0, x1 = w * 15 // 100, w * 85 // 100
            y0, y1 = h * 15 // 100, h * 85 // 100
            total = 0
            count = 0
            for y in range(y0, y1 - 1, 2):
                row = y * stride
                nxt = row + stride
                for x in range(x0, x1 - 1, 2):
                    i = row + x
                    total += abs(data[i] - data[i + 1]) + abs(data[i] - data[nxt + x])
                    count += 2
            m = total / count if count else 0.0
        finally:
            buf.unmap(mapinfo)
        with self.cond:
            self.metric = m
            self.seq += 1
            self.metrics.append(m)
            del self.metrics[:-8]
            self.cond.notify_all()
        return Gst.FlowReturn.OK

    def start(self, node):
        if self.pipeline:
            return
        desc = (
            f"pipewiresrc path={node} ! videoconvert ! videoscale ! "
            f"video/x-raw,format=GRAY8,width={FRAME_W},height={FRAME_H},"
            "framerate=5/1 ! appsink name=sink max-buffers=1 drop=true "
            "sync=false emit-signals=true"
        )
        try:
            self.pipeline = Gst.parse_launch(desc)
        except GLib.Error as e:
            log(f"pipeline parse failed: {e}")
            self.pipeline = None
            return False
        self.sink = self.pipeline.get_by_name("sink")
        self.sink.connect("new-sample", self._on_sample)
        self.pipeline.set_state(Gst.State.PLAYING)
        log("AF tap started")
        return True

    def stop(self):
        if self.pipeline:
            self.pipeline.set_state(Gst.State.NULL)
            self.pipeline = None
            self.sink = None
            log("AF tap stopped")
        self.last_best = 0.0
        with self.cond:
            self.metric = None
            self.metrics.clear()

    def measure(self, pos, settle_frames=2, timeout=2.0):
        self.set_focus(pos)
        with self.cond:
            start = self.seq
            deadline = time.monotonic() + timeout
            while self.seq < start + settle_frames and time.monotonic() < deadline:
                self.cond.wait(0.2)
            vals = list(self.metrics[-settle_frames:]) if self.metrics else []
        if not vals:
            return 0.0
        return sum(vals) / len(vals)

    def search(self, positions):
        best_pos, best_val = None, -1.0
        results = []
        for p in positions:
            v = self.measure(p)
            results.append((p, v))
            log(f"  focus {p:4d}: {v:.3f}")
            if v > best_val:
                best_pos, best_val = p, v
        if best_pos is None:
            return None, 0.0
        self.set_focus(best_pos)
        return best_pos, best_val

    def autofocus_once(self):
        log("AF coarse sweep")
        pos, val = self.search(COARSE)
        if pos is None:
            return
        lo = max(FOCUS_MIN, pos - FINE_SPAN)
        hi = min(FOCUS_MAX, pos + FINE_SPAN)
        fine = list(range(lo, hi + 1, FINE_STEP))
        if pos not in fine:
            fine.append(pos)
        log(f"AF fine sweep around {pos}")
        pos2, val2 = self.search(fine)
        if pos2 is not None and val2 >= val:
            pos, val = pos2, val2
        self.set_focus(pos)
        self.last_best = val
        log(f"AF locked at {pos} metric {val:.3f}")

    def track(self):
        # Re-measure current focus; only hunt again when the scene changed.
        cur = self.measure(self._current, settle_frames=2, timeout=1.5)
        if cur >= self.last_best * 0.85:
            self.last_best = max(cur, self.last_best * 0.97)
            return
        log(f"AF sharpness dropped {self.last_best:.3f} -> {cur:.3f}, re-hunting")
        lo = max(FOCUS_MIN, self._current - 64)
        hi = min(FOCUS_MAX, self._current + 64)
        pos, val = self.search(list(range(lo, hi + 1, FINE_STEP)))
        if pos is not None and val > cur:
            self._current = pos
            self.last_best = val
            log(f"AF moved to {pos} metric {val:.3f}")


def main():
    our_pid = os.getpid()
    node, vcm = discover_camera()
    log(f"camera node={node} vcm={vcm} pid={our_pid}")
    af = Af(vcm)
    af._current = 512
    first = True
    active_since = None
    idle_since = None

    while True:
        busy = camera_is_busy(our_pid)
        if busy:
            idle_since = None
            if active_since is None:
                active_since = time.monotonic()
            if af.pipeline is None:
                # The node name can change after a camera re-enumeration.
                n, v = discover_camera()
                if n:
                    node, vcm = n, v
                    af.vcm = vcm
                if af.start(node):
                    time.sleep(0.5)
                    if first:
                        af.autofocus_once()
                        first = False
                    else:
                        af.search([max(FOCUS_MIN, af._current - 32),
                                   af._current,
                                   min(FOCUS_MAX, af._current + 32)])
            else:
                af.track()
        else:
            active_since = None
            if af.pipeline is not None:
                if idle_since is None:
                    idle_since = time.monotonic()
                elif time.monotonic() - idle_since > 3.0:
                    af.stop()
                    first = True
        time.sleep(POLL_SEC)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(0)
