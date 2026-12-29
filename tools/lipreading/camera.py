# Copyright 2026 Kvit
# Licensed under the Apache License, Version 2.0. See LICENSE-APACHE.
"""Keep a short memory buffer. Publish previews without sending the camera view to disk."""
from collections import deque
from contextlib import contextmanager
import ctypes
import json
import os
from pathlib import Path
import queue
import struct
import threading
import time
import uuid

import cv2
import numpy as np

import experiment as exp


def configured_camera():
    from cv2_enumerate_cameras import enumerate_cameras
    path = Path(os.environ["LOCALAPPDATA"]) / "kvit-dictate/settings.json"
    settings = json.loads(path.read_text(encoding="utf-8-sig"))
    selected = (settings.get("lips", {}).get("camera_id")
                or settings.get("privacy", {}).get("corpus", {}).get("video_device_id"))
    # DirectShow and Media Foundation use different interface GUIDs on the same USB device.
    def physical_id(p):
        return p.casefold().split("#{", 1)[0]
    matches = [c for c in enumerate_cameras(cv2.CAP_DSHOW)
               if selected and c.path and physical_id(c.path) == physical_id(selected)]
    if len(matches) != 1:
        raise ValueError("Choose a connected webcam in Kvit Dictate first.")
    return matches[0], selected


@contextmanager
def steady_rate(path):
    """Same optional USB exposure preference as src/webcam.cpp. Leave manual exposure alone."""
    if not path.lower().startswith("\\\\?\\usb#"):
        yield
        return
    kernel = ctypes.WinDLL("kernel32")
    create = kernel.CreateFileW
    create.restype = ctypes.c_void_p
    handle = ctypes.c_void_p(create(path, 0, 3, None, 3, 0, None))
    if handle.value in (None, ctypes.c_void_p(-1).value):
        yield
        return

    def prop(number, value=None):
        # KSPROPERTY_CAMERACONTROL_S. GET = 1, SET = 2.
        data = struct.pack("<16sIIiII4x", uuid.UUID("c6e13370-30ac-11d0-a18c-00a0c9118956").bytes_le,
                           number, 1 if value is None else 2, value or 0, 0, 0)
        out = ctypes.create_string_buffer(len(data))
        count = ctypes.c_ulong()
        ok = kernel.DeviceIoControl(handle, 0x002f0003, data, len(data), out,
                                    len(out), ctypes.byref(count), None)
        if value is not None:
            return bool(ok)
        return struct.unpack_from("<iI", out, 24) if ok and count.value >= 32 else (None, 0)

    restore = False
    try:
        if prop(4)[1] & 1 and prop(19)[0] == 1:
            restore = prop(19, 0)
        yield
    finally:
        restored = not restore or prop(19, 1)
        kernel.CloseHandle(handle)
        if not restored:
            raise RuntimeError("The camera did not restore low-light compensation.")


def start_device(device):
    cap = cv2.VideoCapture(device.index, cv2.CAP_DSHOW)
    if not cap.isOpened():
        raise RuntimeError("Camera unavailable. Close other camera previews and retry.")
    cap.set(cv2.CAP_PROP_FRAME_WIDTH, 1280)
    cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 720)
    cap.set(cv2.CAP_PROP_FPS, 30)
    # DirectShow can reset the format to uncompressed YUY2 on every size
    # or rate change. Ask for MJPEG last to avoid saturating the USB link.
    cap.set(cv2.CAP_PROP_FOURCC, cv2.VideoWriter_fourcc(*"MJPG"))
    return cap


def quality(gray, points):
    if points is None:
        return 0, 0
    a, b = points[48], points[54]
    width = np.linalg.norm(a-b)
    x, y = (a+b)/2
    patch = gray[max(0, int(y-.45*width)):int(y+.45*width),
                 max(0, int(x-.65*width)):int(x+.65*width)]
    if not patch.size:
        return 0, 0
    low, high = np.percentile(patch, [10, 90])
    return round(width), round(high-low)


def advice(fps, width, contrast):
    if not width:
        return "Face the camera and keep your mouth in view."
    if not fps:
        return "Waiting for a steady picture…"
    if fps < 23:
        return "Check the front light and camera connection. Aim for 30 fps."
    if width < 75:
        return "Move a little closer to the camera."
    if contrast < 55:
        return "Try more even light on your face."
    return "Ready"


def prepare(frames):
    from hush.roi import mouth_crops, resample_to_25fps
    from hush.flare import face_crops
    times = np.array([f[0] for f in frames])
    if len(times) < 2 or times[-1]-times[0] < 1:
        raise ValueError("That was very short. Read the whole line again.")
    gaps = np.diff(times)
    fps = len(gaps) / gaps.sum()
    tracked = sum(p is not None for _, _, p in frames) / len(frames)
    if tracked < .95:
        raise ValueError("Your face moved out of view. Try the line again.")
    if fps < 23 or gaps.max() > .20:
        raise ValueError("The camera slowed down. Check the light and try again.")
    indices = resample_to_25fps(times)
    images = [frames[k][1] for k in indices]
    marks = [frames[k][2] for k in indices]
    lip, face = mouth_crops(images, marks), face_crops(images, marks)
    return lip, face, dict(seconds=times[-1]-times[0], fps=fps, tracked=tracked)


class Camera(threading.Thread):
    def __init__(self, folder, events):
        super().__init__(daemon=True)
        self.folder, self.events = folder, events
        self.commands = queue.SimpleQueue()
        self.stopping = threading.Event()
        self.preview = None

    def run(self):
        cap = detector = None
        try:
            from hush.landmarks import FaceLandmarks68
            from hush import flare  # Load before capture so first save does not stall the camera.
            cv2.setNumThreads(1)
            detector = FaceLandmarks68()
            detector.stay = True
            if not self.stopping.is_set():
                device, path = configured_camera()
                cap = start_device(device)
                with steady_rate(path):
                    self.capture(cap, detector)
        except Exception as exc:
            self.events.put(("error", str(exc)))
        finally:
            if cap is not None:
                cap.release()
            if detector is not None:
                detector.close()
            self.preview = None
            self.events.put(("closed", None))

    def capture(self, cap, detector):
        recent = deque(maxlen=7)
        times = deque(maxlen=30)
        take = None
        last_preview = 0
        stop_at = None
        while not self.stopping.is_set():
            ok, frame = cap.read()
            if not ok:
                raise RuntimeError("Lost the camera. Reconnect it and resume this session.")
            now = time.monotonic()
            points, _ = detector.track(cv2.cvtColor(frame, cv2.COLOR_BGR2RGB), round(now*1000))
            gray = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
            times.append(now)
            recent.append((now, gray, points))
            if now-last_preview >= .029:
                last_preview = now
                fps = (len(times)-1)/(now-times[0]) if len(times) >= 16 else 0
                width, contrast = quality(gray, points)
                preview = cv2.flip(cv2.resize(frame, (416, 234), interpolation=cv2.INTER_AREA), 1)
                self.preview = (now, cv2.cvtColor(preview, cv2.COLOR_BGR2RGB), fps, width, contrast)
            if take is not None:
                take.append(recent[-1])
            while not self.commands.empty():
                cmd, index = self.commands.get()
                if cmd == "start" and take is None:
                    take = list(recent)
                    stop_at = None
                elif cmd == "finish" and take is not None:
                    stop_at = now + .20
                elif cmd == "discard":
                    take = None
                    self.events.put(("again", "Take discarded. Read the same line again."))
            if take is None:
                continue
            if now - take[0][0] > 15:
                take = None
                self.events.put(("again", "Time limit reached. Read this line in one take."))
            elif stop_at is not None and now >= stop_at:
                try:
                    lip, face, stats = prepare(take)
                    if self.stopping.is_set():
                        return
                    exp.save(self.folder, index, lip, face, **stats)
                    self.events.put(("saved", index))
                except ValueError as exc:
                    self.events.put(("again", str(exc)))
                take = None
                recent.clear()
                times.clear()
