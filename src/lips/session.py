# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""The fine-tuning session: a fixed set of sentences in one folder, and the comparison at the end.

Files in the folder: plan.json, take-NN.npz (mouth and face crops, 96 by 96 grey), personal.pt (what
the model learned) and results.json. tools/lipreading writes the same ones.
"""
import json
from pathlib import Path

import numpy as np

from metrics import normalise_text, word_error_ops

MODES = ("Read aloud", "Whisper", "Mouth silently")
LINES = (Path(__file__).resolve().parent / "sentences.txt").read_text(encoding="utf-8").splitlines()
# Spread over the whole sitting, and never chosen by how well the model reads them.
TEST = frozenset(range(3, len(LINES), 4))
TRAIN = tuple(i for i in range(len(LINES)) if i not in TEST)
RECIPE = dict(mode="front", epochs=5, lr=0.0001, seed=42)
BEAM = 20
LONGEST_TAKE = 15.0
BEFORE_FRAMES = 7
AFTER = 0.20


class Again(ValueError):
    """This take cannot be used. The message tells the person what to do."""


def write_json(path, obj):
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(obj, ensure_ascii=False, indent=2), encoding="utf-8")
    tmp.replace(path)


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def plan(mode):
    if mode not in MODES:
        raise ValueError("Choose how you will speak.")
    return {"mode": mode, "sentences": LINES, "test_indices": sorted(TEST),
            "training": RECIPE, "model": "FLARE large, mouth and face", "beam": BEAM}


def clip_path(folder, i):
    return folder / f"take-{i+1:02}.npz"


def next_line(folder):
    return next((i for i in range(len(LINES)) if not clip_path(folder, i).exists()), len(LINES))


def open_session(folder, mode):
    """Start a session in a new folder, or go on with one. Returns the line to record next."""
    path = folder / "plan.json"
    if path.exists():
        if read_json(path) != plan(mode):
            raise ValueError("This session was recorded with other sentences. Start a new one.")
    else:
        folder.mkdir(exist_ok=True, parents=True)
        if any(folder.iterdir()):
            raise ValueError("The folder for a new session is not empty.")
        write_json(path, plan(mode))
    return next_line(folder)


def check_take(stats):
    if stats["seconds"] < 1:
        raise Again("That was very short. Say the whole line again.")
    if stats["tracked"] < .95:
        raise Again("Your face moved out of view. Try the line again.")
    if stats["fps"] < 23 or stats["gap"] > .20:
        raise Again("The camera slowed down. Check the light and try again.")


def write_clip(path, lips, faces, **more):
    tmp = path.with_suffix(".tmp")
    try:
        with tmp.open("wb") as f:
            if faces is not None:
                more["face"] = faces
            np.savez(f, lip=lips, **more)
        tmp.replace(path)
    except OSError:
        tmp.unlink(missing_ok=True)
        raise


def save(folder, i, lips, faces, stats):
    if (folder / "results.json").exists():
        raise ValueError("This session is finished. Start a new one to record again.")
    write_clip(clip_path(folder, i), lips, faces, index=i,
               **{k: stats[k] for k in ("seconds", "fps", "tracked")})


def read(folder, i):
    with np.load(clip_path(folder, i), allow_pickle=False) as data:
        lips, faces = data["lip"], data["face"]
        if (int(data["index"]) != i or lips.shape != faces.shape or lips.shape[1:] != (96, 96)
                or len(lips) < 10 or lips.dtype != np.uint8 or faces.dtype != np.uint8):
            raise ValueError(f"The recording of line {i+1} is damaged. Record it again.")
        return lips, faces


def score(rows):
    """Word errors before and after. The interval says how far chance could move the difference."""
    counts = []
    for row in rows:
        a, b = [word_error_ops(row["prompt"], row[key], normalised=True) for key in ("before", "after")]
        counts.append((a.ref_len, a.errors, b.errors))
    counts = np.array(counts)
    words, before, after = counts.sum(axis=0).tolist()
    samples = np.random.default_rng(42).choice(counts, (5000, len(rows)), axis=0).sum(axis=1)
    change = 100 * (samples[:, 1] - samples[:, 2]) / samples[:, 0]
    return dict(words=words, before=before, after=after,
                exact_before=int((counts[:, 1] == 0).sum()), exact_after=int((counts[:, 2] == 0).sum()),
                improvement_points=100 * (before - after) / words,
                interval=np.percentile(change, [2.5, 97.5]).tolist())


def compare(folder, predict, train, progress):
    """Read the 20 test clips, learn from the other 60, read the 20 again.

    `predict` gets pictures only, so the right answers cannot reach either reading.
    """
    indices = sorted(TEST)

    def decode(phase):
        guesses = []
        for n, i in enumerate(indices):
            progress(phase, n, len(indices))
            guesses.append(predict(*read(folder, i)))
        return guesses

    before = decode("before")
    train([(*read(folder, i), normalise_text(LINES[i])) for i in TRAIN])
    after = decode("after")
    rows = [dict(number=i+1, prompt=LINES[i], before=a, after=b) for i, a, b in zip(indices, before, after)]
    return {"score": score(rows), "sentences": rows}


def tune(folder, weights, progress):
    """One fixed recipe. A finished session is never trained again, least of all on its own tests."""
    results = folder / "results.json"
    if results.exists():
        return read_json(results)
    if open_session(folder, read_json(folder / "plan.json")["mode"]) != len(LINES):
        raise ValueError("Record all the lines before fine-tuning.")
    import torch
    from hush import flare_train
    from reading import Model
    # The number of threads can change the last digits of the arithmetic, so it is fixed here.
    torch.set_num_threads(5)
    progress("loading", 0, 1)
    model = Model(weights)

    def train(clips):
        steps, done = RECIPE["epochs"] * len(clips), 0

        def step(*_):
            nonlocal done
            progress("training", done, steps)
            done += 1

        # The decoder runs once per training step, which makes it a place to count them from.
        counter = model.flare.decoder.register_forward_hook(step)
        try:
            learned = flare_train.train(model.flare, clips, **RECIPE, log=lambda _: None)
        finally:
            counter.remove()
        tmp = folder / "personal.tmp"
        torch.save(learned, tmp)
        tmp.replace(folder / "personal.pt")

    report = compare(folder, model.predict, train, progress)
    write_json(results, report)
    return report
