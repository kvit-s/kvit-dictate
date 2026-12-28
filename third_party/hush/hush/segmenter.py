"""Hands-free mode: detect when the user starts/stops mouthing from lip landmarks alone.
Uses an adaptive noise floor so it works across cameras, lighting and face sizes."""
import collections
import numpy as np


# Landmark jitter is about the same number of pixels whatever the size of the face, so on a small or distant face it
# is a larger share of the mouth width, the unit all thresholds here are in. On 480x360 video with mouths 35-55
# pixels wide, the resting lips of some speakers stayed above the stop threshold, and their takes ran on into the
# next sentence: 52 of 180 sentences had no take of their own, and one take lasted 17 s (eval/seg_hf.py).
# Movement of less than NOISE_PX pixels a frame is therefore not taken for lip movement when deciding that a
# sentence is over. On a mouth wider than 80 pixels (a face at a desk, 720p) this changes nothing: the usual stop
# threshold is already higher.
NOISE_PX = 0.4
# The start threshold is at least START_RATIO times the resting movement learned between takes. It was 4. With such
# a speaker's takes now ending, the floor gets learned, and 4 times it was more than their quiet sentences move:
# 3 of 84 sentences never started a take. With 2, none was missed and no take started without a sentence.
START_RATIO = 2.0


class MouthActivity:
    def __init__(self, start_min=0.010, start_ratio=START_RATIO, stop_after_s=0.8, min_len_s=0.5, smooth=5, noise_px=NOISE_PX):
        self.hist = collections.deque(maxlen=smooth)
        self.floor = None
        self.start_min, self.start_ratio = start_min, start_ratio
        self.stop_after_s, self.min_len_s = stop_after_s, min_len_s
        self.active = False; self.t_start = 0.0; self.t_last_active = 0.0
        self.prev = None; self.prev_open = 0.0
        self.noise_px = noise_px; self.width = None   # the mouth's width in pixels, smoothed

    @staticmethod
    def features(lm68):
        w = np.linalg.norm(lm68[54] - lm68[48]) + 1e-6
        inner_open = np.linalg.norm(lm68[66] - lm68[62]) / w
        lips = (lm68[48:68] - lm68[48:68].mean(0)) / w
        return inner_open, lips

    def update(self, lm68, t):
        """Feed one frame's landmarks (or None) with timestamp t (s). Returns 'start', 'stop', 'discard' or None.
        'stop' comes stop_after_s after the lips went still; t_last_active is the time of the last frame that still
        showed movement, and the app keeps only a short tail after it (hush/app.py TAIL_S). Measured on 180 sentences
        of continuous video (eval/bound_hf.py): 'start' came a median 0.24 s before the first sound and never after
        it had begun to matter, and the last movement a median 0.37 s after the last sound."""
        if lm68 is None:
            motion = 0.0
        else:
            openness, lips = self.features(lm68)
            w = float(np.linalg.norm(lm68[54] - lm68[48])) + 1e-6
            self.width = w if self.width is None else 0.95 * self.width + 0.05 * w
            motion = 0.0 if self.prev is None else float(np.abs(lips - self.prev).mean()) + 0.5 * abs(openness - self.prev_open)
            self.prev, self.prev_open = lips, openness
        self.hist.append(motion)
        e = float(np.mean(self.hist))
        if self.floor is None:
            self.floor = e
        if not self.active:  # track the resting noise level only while idle
            self.floor = 0.98 * self.floor + 0.02 * min(e, self.floor * 3 + 1e-4)
        thr_on = max(self.start_min, self.start_ratio * self.floor)
        thr_off = 0.5 * thr_on
        if self.width:  # never above the start threshold, so a take that has started can always go on
            thr_off = max(thr_off, min(thr_on, self.noise_px / self.width))
        if not self.active:
            if e > thr_on and len(self.hist) == self.hist.maxlen:
                self.active, self.t_start, self.t_last_active = True, t, t
                return 'start'
        else:
            if e > thr_off:
                self.t_last_active = t
            elif t - self.t_last_active > self.stop_after_s:
                self.active = False
                return 'stop' if self.t_last_active - self.t_start >= self.min_len_s else 'discard'
        return None
