# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""From camera frames to sentences: find where the lips start and stop, and cut the crops the model reads.

The model reads a finished clip, so nothing here is a live guess. What can be done early is done
early: crops are cut while the person is still speaking, and the first half of the model runs on
them (reading.py), so that less is left to do once the lips stop.

Every number computed early equals the one a single pass over the finished clip gives. That is what
`LOOK` is for: a crop is smoothed over 6 pictures on each side, so it is cut only once those exist.
"""
from bisect import bisect_right
from collections import deque
import time

import cv2
import numpy as np

from hush.flare import face_crops
from hush.roi import crop_mouth, interpolate, resample_to_25fps, smoothed_landmarks
from hush.segmenter import MouthActivity

LOOK = 6                # pictures of smoothing on each side of a crop (hush/roi.py, hush/flare.py)
BEFORE = 0.40           # seconds kept from before the lips were seen to move
AFTER = 0.30            # seconds kept after the last movement
EARLY = 0.45            # lips still for this long: start reading, in case the sentence is over
LONGEST = 15.0          # the model learned from clips up to about this long
CUT_FROM = 12.0         # a sentence that reaches LONGEST is cut at the stillest moment after this
SHORTEST = 0.5
FACE_SHARE = 0.70       # below this share of pictures with a face, a sentence is not read
# Hush measures distance per sample. Allow timing variation at 30 fps and
# combine adjacent frames at 60 fps so the same movement covers the same distance.
MIN_SAMPLE_S = 1 / 36
# Even and odd samples have equal total weight, so alternating errors cancel.
# Give the middle samples more weight to keep brief movements detectable.
MOTION_WEIGHTS = (1, 3, 3, 1)
START_MIN = 0.008       # fraction of mouth width per sample, after smoothing


def quality(gray, marks):
    """(width of the mouth in pixels, contrast around it from 0 to 255), or zeros without a face."""
    if marks is None:
        return 0, 0
    a, b = marks[48], marks[54]
    width = np.linalg.norm(a - b)
    x, y = (a + b) / 2
    patch = gray[max(0, int(y - .45 * width)):max(0, int(y + .45 * width)),
                 max(0, int(x - .65 * width)):max(0, int(x + .65 * width))]
    if not patch.size:
        return 0, 0
    low, high = np.percentile(patch, [10, 90])
    return round(float(width)), round(float(high - low))


class Crops:
    """The mouth and face crops of one sentence, 25 a second, cut as its frames arrive."""

    def __init__(self):
        self.times, self.grays, self.marks = [], [], []
        self.lips, self.faces = [], []
        self._freed = 0

    def add(self, t, gray, marks):
        self.times.append(t)
        self.grays.append(gray)
        self.marks.append(marks)

    def _cut(self, until, final):
        """New crops from the first one not cut yet, for frames up to the time `until`."""
        nothing = [], [], self._freed
        n = bisect_right(self.times, until)
        if n < 2:
            return nothing
        index = resample_to_25fps(self.times[:n])
        marks = [self.marks[i] for i in index]
        seen = [i for i, m in enumerate(marks) if m is not None]
        if not seen:
            return nothing
        total, done = len(index), len(self.lips)
        # A gap in tracking is filled from both of its sides, so it waits for the far side.
        upto = total if final else min(total, seen[-1] + 1) - LOOK
        if upto <= done:
            return nothing
        marks = np.stack(interpolate(marks))
        lips = [crop_mouth(self.grays[index[i]], smoothed_landmarks(marks, i, 2 * LOOK, total))
                for i in range(done, upto)]
        a, b = max(0, done - LOOK), min(total, upto + LOOK)
        # The neighbours only lend their landmarks. Their pictures may be gone, so a blank stands in.
        blank = np.zeros((8, 8), np.uint8)
        pictures = [self.grays[index[i]] if done <= i < upto else blank for i in range(a, b)]
        faces = face_crops(pictures, list(marks[a:b]))[done - a:upto - a]
        return lips, list(faces), int(index[upto]) if upto < total else n

    def advance(self, until):
        """Cut what can no longer change, given that the sentence lasts at least to `until`."""
        lips, faces, needed_from = self._cut(until, False)
        if not lips:
            return False
        self.lips += lips
        self.faces += faces
        for i in range(self._freed, needed_from):
            self.grays[i] = None
        self._freed = max(self._freed, needed_from)
        return True

    def whole(self, until):
        """All crops as if the sentence ended at `until`. Changes nothing, so it can be asked early."""
        lips, faces, _ = self._cut(until, True)
        if not self.lips and not lips:
            return None
        return np.stack(self.lips + lips), np.stack(self.faces + faces)

    def stats(self, until):
        n = bisect_right(self.times, until)
        if n < 2:
            return dict(seconds=0.0, fps=0.0, tracked=0.0, gap=0.0)
        times = np.array(self.times[:n])
        gaps = np.diff(times)
        return dict(seconds=float(times[-1] - times[0]), fps=float(len(gaps) / gaps.sum()),
                    tracked=sum(m is not None for m in self.marks[:n]) / n, gap=float(gaps.max()))


class Sentence:
    """One sentence on its way through. The camera thread fills it, the model thread reads it."""

    def __init__(self, number):
        self.number = number
        self.log_id = number    # the worker assigns a number across camera restarts
        self.crops = Crops()
        self.snapshot = None    # (until, lips, faces) while the lips are still; final once `over`
        self.over = False
        self.end_reason = ""
        self.ended_at = None    # monotonic time, including any wait in the reader's queue


class WebcamActivity(MouthActivity):
    """Filter tracking errors only for sentence detection. Crops use the original points."""

    def __init__(self, pause):
        # Four positions and four successive differences span eight samples.
        # A longer average of the differences can hide a brief, quiet movement.
        super().__init__(start_min=START_MIN, stop_after_s=pause, min_len_s=SHORTEST, smooth=4)
        self.positions = deque(maxlen=len(MOTION_WEIGHTS))
        self.pending = []
        self.last_sample = None

    def update(self, marks, t):
        if marks is None:
            self.pending.clear()
            self.last_sample = None
            self.positions.clear()
            self.prev = None  # don't count a jump when the face comes back
        else:
            # Still check the pause on the first camera frame past the deadline.
            due = self.active and t - self.t_last_active > self.stop_after_s
            if not due and self.last_sample is not None and 0 < t - self.last_sample < MIN_SAMPLE_S:
                self.pending.append(marks)
                return None
            if self.pending:
                marks = np.mean([*self.pending, marks], axis=0)
                self.pending.clear()
            self.last_sample = t
            self.positions.append(marks)
            marks = np.average(self.positions, axis=0, weights=MOTION_WEIGHTS[-len(self.positions):])
        return super().update(marks, t)

    @staticmethod
    def features(marks):
        """Mouth opening and shape, in mouth widths, for Hush's movement detector."""
        # Average points that move together before Hush takes absolute differences.
        # Otherwise one noisy point at the centre can change the measured opening
        # every frame, and independent errors around the lips add up as movement.
        left, right = (marks[48] + marks[60]) / 2, (marks[54] + marks[64]) / 2
        inner_top, inner_bottom = marks[61:64].mean(0), marks[65:68].mean(0)
        outer_top, outer_bottom = marks[49:54].mean(0), marks[55:60].mean(0)
        width = np.linalg.norm(right - left) + 1e-6
        # The inner edges can part while the outer edges barely move.
        gap = (3 * (inner_bottom - inner_top) + (outer_bottom - outer_top)) / 4
        opening = np.linalg.norm(gap) / width
        regions = np.stack([left, right, inner_top, inner_bottom, outer_top, outer_bottom])
        return opening, (regions - regions.mean(0)) / width


class Splitter:
    """Watches the lips and hands out sentences. `say(kind, sentence, reason)` is told about each:
    started, cropped (there is more to read), ended, dropped."""

    def __init__(self, pause, say):
        self.say = say
        self.watch = WebcamActivity(pause)
        self.recent = deque()
        self.first_frame = None
        self.current, self.count = None, 0
        self.moves = deque(maxlen=240)      # (movement, time) of the last pictures

    def _open(self, frames):
        self.count += 1
        self.current = Sentence(self.count)
        for f in frames:
            self.current.crops.add(*f)
        self.say("started", self.current, "")

    def _drop(self, reason):
        s, self.current = self.current, None
        self.say("dropped", s, reason)

    def _close(self, until, reason):
        s = self.current
        s.end_reason = reason
        s.ended_at = time.monotonic()
        if s.crops.stats(until)["tracked"] < FACE_SHARE:
            return self._drop("face")
        if s.snapshot is None or s.snapshot[0] != until:
            crops = s.crops.whole(until)
            if crops is None:
                return self._drop("face")
            s.snapshot = (until, *crops)
        self.current = None
        s.crops.grays.clear()
        s.over = True
        self.say("ended", s, "")

    def frame(self, t, gray, marks):
        if self.first_frame is None:
            self.first_frame = t
        event = self.watch.update(marks, t)
        self.moves.append((float(np.mean(self.watch.hist)), t))
        self.recent.append((t, gray, marks))
        while self.recent[0][0] < t - BEFORE:
            self.recent.popleft()
        if event == "start":
            return self._open(self.recent)
        s = self.current
        if s is None:
            return
        s.crops.add(t, gray, marks)
        first, end = s.crops.times[0], self.watch.t_last_active + AFTER
        if event == "stop":
            return self._close(end, "pause")
        if event == "discard":
            return self._drop("short")
        if t - first >= LONGEST:
            return self._split(t)
        # Nothing after CUT_FROM is final until it is known where a long sentence will be cut.
        if len(s.crops.times) % 4 == 0 and s.crops.advance(min(t, end, first + CUT_FROM)):
            self.say("cropped", s, "")
        if s.snapshot is not None and s.snapshot[0] != end:
            s.snapshot = None                   # the lips moved on
        elif s.snapshot is None and t - self.watch.t_last_active >= EARLY:
            crops = s.crops.whole(end)
            if crops is not None:
                s.snapshot = (end, *crops)
                self.say("cropped", s, "")

    def _split(self, t):
        """Too long for the model: cut where the lips moved least, and go on in a new sentence."""
        c = self.current.crops
        choices = [m for m in self.moves if c.times[0] + CUT_FROM < m[1] < t - SHORTEST]
        cut = min(choices)[1] if choices else t
        rest = [f for f in zip(c.times, c.grays, c.marks) if f[0] > cut]
        self._close(cut, "length limit")
        self.watch.t_start = cut
        self._open(rest)

    def finish(self, t):
        """The person is done: what they are in the middle of saying is a sentence as it stands."""
        if self.current is None:
            return
        self.watch.active = False
        if self.watch.t_last_active - self.watch.t_start < SHORTEST:
            return self._drop("short")
        self._close(min(t, self.watch.t_last_active + AFTER), "camera closed")
