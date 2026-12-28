"""Mouth ROI extraction matched to Auto-AVSR's training preprocessing
(8 stable points similarity alignment to the mean face, temporal smoothing, 96x96 crop centred on lips)."""
import os
import cv2
import numpy as np

REF = np.load(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                           'pipelines', 'detectors', 'retinaface', '20words_mean_face.npy'))
STABLE = (28, 33, 36, 39, 42, 45, 48, 54)
STABLE_REF = np.vstack([REF[i] for i in STABLE]).astype(np.float64)


def interpolate(landmarks):
    lm = list(landmarks)
    valid = [i for i, l in enumerate(lm) if l is not None]
    if not valid:
        return None
    for a, b in zip(valid[:-1], valid[1:]):
        for k in range(1, b - a):
            lm[a + k] = lm[a] + (lm[b] - lm[a]) * k / (b - a)
    for i in range(valid[0]):
        lm[i] = lm[valid[0]]
    for i in range(valid[-1] + 1, len(lm)):
        lm[i] = lm[valid[-1]]
    return lm


def mouth_crops(frames_gray, landmarks, window_margin=12, crop=96):
    """frames_gray: list of HxW uint8; landmarks: list of 68x2 or None. Returns (T,96,96) uint8 or None."""
    lm = interpolate(landmarks)
    if lm is None:
        return None
    lm = np.stack(lm)
    T = len(frames_gray)
    return np.stack([crop_mouth(frame, smoothed_landmarks(lm, i, window_margin, T), crop)
                     for i, frame in enumerate(frames_gray)])


def smoothed_landmarks(lm, i, window_margin=12, T=None):
    """Landmarks of frame i averaged over up to window_margin // 2 frames on each side (fewer near the ends of
    the take, which has T frames; default len(lm)), re-centred on frame i. lm: (n, 68, 2) after interpolate().
    Frame i needs lm[i - 6 : i + 7] only, so hush/stream.py can call it on the take so far with the final T."""
    T = len(lm) if T is None else T
    m = min(window_margin // 2, i, T - 1 - i)
    smoothed = lm[i - m:i + m + 1].mean(0)
    smoothed += lm[i].mean(0) - smoothed.mean(0)
    return smoothed


def crop_mouth(frame, smoothed, crop=96):
    """One frame: align the face to the mean face by its stable points and cut the crop x crop square on the lips.
    Depends only on the frame and its smoothed landmarks (OpenCV's LMEDS is seeded the same on every call)."""
    M = cv2.estimateAffinePartial2D(smoothed[list(STABLE)], STABLE_REF, method=cv2.LMEDS)[0]
    if M is None:
        M = cv2.estimateAffinePartial2D(smoothed[list(STABLE)], STABLE_REF)[0]
    warped = cv2.warpAffine(frame, M, (256, 256), flags=cv2.INTER_LINEAR, borderMode=cv2.BORDER_CONSTANT, borderValue=0)
    tl = smoothed @ M[:, :2].T + M[:, 2]
    cx, cy = tl[48:68].mean(0)
    h = crop // 2
    x0 = int(round(np.clip(cx - h, 0, 256 - crop))); y0 = int(round(np.clip(cy - h, 0, 256 - crop)))
    return warped[y0:y0 + crop, x0:x0 + crop]


def resample_to_25fps(timestamps, n_out=None, fps=25.0):
    """Given frame timestamps in seconds, return indices of the nearest source frame for each 25 fps tick."""
    ts = np.asarray(timestamps, dtype=np.float64)
    ts = ts - ts[0]
    if n_out is None:
        n_out = int(np.floor(ts[-1] * fps)) + 1
    ticks = np.arange(n_out) / fps
    idx = np.searchsorted(ts, ticks)
    idx = np.clip(idx, 1, len(ts) - 1)
    left = ts[idx - 1]; right = ts[idx]
    idx = np.where(np.abs(ticks - left) <= np.abs(right - ticks), idx - 1, idx)
    return idx


def capture_fps(timestamps):
    """Frames per second the camera really delivered during a take (from the median gap between frames, so a
    few dropped frames do not count). Webcams quietly fall to 15-20 fps in dim light; see eval/roi_results.log
    for what that costs."""
    ts = np.asarray(timestamps, dtype=np.float64)
    if len(ts) < 3:
        return 0.0
    gap = float(np.median(np.diff(ts)))
    return 1.0 / gap if gap > 0 else 0.0


def steady_fps(timestamps, pictures=None):
    """The steady frame rate that would hurt reading as much as this take's timing did: total time / sum of squared gaps
    between new pictures. A camera that freezes for 0.2 s once a second has a median rate of 30 and a mean of 24, but
    reads like a steady 12.5 fps camera (+8 points of word errors; docs/research/r6_frames.md). pictures: the frames, to
    also catch cameras that send the last picture again under a new time."""
    ts = np.asarray(timestamps, dtype=np.float64)
    if pictures is not None:
        ts = ts[[i in (0, len(ts) - 1) or not np.array_equal(pictures[i], pictures[i - 1]) for i in range(len(ts))]]
    if len(ts) < 2:
        return 0.0
    gaps = np.diff(ts)
    return float(gaps.sum() / (gaps ** 2).sum()) if gaps.sum() > 0 else 0.0
