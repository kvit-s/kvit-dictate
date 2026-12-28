# Copyright 2026 Kvit
# Licensed under the Apache License, Version 2.0. See LICENSE-APACHE.
"""Record a fixed set of sentences, then compare FLARE before and after training."""
import json
import os
from pathlib import Path
import sys

import numpy as np

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[1]
HUSH = Path(os.environ.get("HUSH_DIR", PROJECT / "build-hush-research")).resolve()
WEIGHTS = HUSH / "models/flare/large/flare.pt"
sys.path.insert(0, str(HUSH))
sys.path.insert(0, str(PROJECT / "bench"))
from metrics import normalise_text, word_error_ops

MODES = ("Read aloud", "Whisper", "Mouth silently")
LINES = (PROJECT / "src/lips/sentences.txt").read_text(encoding="utf-8").splitlines()
# Spread evaluation throughout the sitting. Never choose a split based on a prediction.
TEST = frozenset(range(3, len(LINES), 4))
TRAIN = tuple(i for i in range(len(LINES)) if i not in TEST)
RECIPE = dict(mode="front", epochs=5, lr=0.0001, seed=42)
BEAM = 20


def write_json(path, obj):
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(obj, ensure_ascii=False, indent=2), encoding="utf-8")
    tmp.replace(path)


def plan(mode):
    if mode not in MODES or len(set(map(normalise_text, LINES))) != 80 or len(LINES) != 80:
        raise ValueError("Check the reading mode and the 80 unique sentences.")
    return {"mode": mode, "sentences": LINES, "test_indices": sorted(TEST),
            "training": RECIPE, "model": "FLARE large, mouth and face", "beam": BEAM}


def open_session(folder, mode):
    folder.mkdir(exist_ok=True, parents=True)
    path = folder / "plan.json"
    if path.exists():
        if json.loads(path.read_text(encoding="utf-8")) != plan(mode):
            raise ValueError("The reading mode or sentence list changed. Choose a new folder.")
    else:
        if any(folder.iterdir()):
            raise ValueError("Choose an empty session folder.")
        write_json(path, plan(mode))
    return next((i for i in range(len(LINES)) if not clip_path(folder, i).exists()), len(LINES))


def clip_path(folder, i):
    return folder / f"take-{i+1:02}.npz"


def save(folder, i, lip, face, **stats):
    if (folder / "results.json").exists():
        raise ValueError("This comparison is complete. Start a new session.")
    path = clip_path(folder, i)
    tmp = path.with_suffix(".tmp")
    with tmp.open("wb") as f:
        np.savez(f, lip=lip, face=face, index=i, **stats)
    tmp.replace(path)


def read(folder, i):
    with np.load(clip_path(folder, i), allow_pickle=False) as data:
        lip, face = data["lip"], data["face"]
        if (int(data["index"]) != i or lip.shape != face.shape or lip.shape[1:] != (96, 96)
                or len(lip) < 10 or lip.dtype != np.uint8 or face.dtype != np.uint8):
            raise ValueError(f"Check the recording for sentence {i+1}.")
        return lip, face


def score(pairs):
    """Paired resampling gives each selected sentence the same weight in both runs."""
    errors = []
    for row in pairs:
        a, b = [word_error_ops(row["prompt"], row[key], normalised=True)
                for key in ("before", "after")]
        errors.append((a.ref_len, a.errors, b.errors))
    counts = np.array(errors)
    words, before, after = counts.sum(axis=0).tolist()
    samples = np.random.default_rng(42).choice(counts, (5000, len(pairs)), axis=0).sum(axis=1)
    change = 100 * (samples[:, 1] - samples[:, 2]) / samples[:, 0]
    return dict(words=words, before=before, after=after,
                exact_before=int((counts[:, 1] == 0).sum()), exact_after=int((counts[:, 2] == 0).sum()),
                improvement_points=100*(before-after)/words,
                interval=np.percentile(change, [2.5, 97.5]).tolist())


def compare(folder, predict, train, log):
    # Predict accepts arrays only. Keep the reference text out of both decodes.
    indices = sorted(TEST)
    def decode(phase):
        guesses = []
        for n, i in enumerate(indices, 1):
            log(f"{phase} training   ·   Sentence {n} of {len(indices)}")
            guesses.append(predict(*read(folder, i)))
        return guesses
    before = decode("Before")
    log("Preparing the training recordings")
    train([(*read(folder, i), normalise_text(LINES[i])) for i in TRAIN])
    after = decode("After")
    rows = [dict(number=i+1, prompt=LINES[i], before=a, after=b)
            for i, a, b in zip(indices, before, after)]
    return {"score": score(rows), "sentences": rows}


def run(folder, log=print):
    """One fixed recipe. Reopening a finished session never trains on the tests."""
    results = folder / "results.json"
    if results.exists():
        return json.loads(results.read_text(encoding="utf-8"))
    mode = json.loads((folder / "plan.json").read_text(encoding="utf-8"))["mode"]
    if open_session(folder, mode) != len(LINES):
        raise ValueError("Complete all sentences before training.")
    import torch
    from hush import flare_train
    from hush.flare import Flare
    torch.set_num_threads(5)
    log("Loading FLARE on the CPU")
    model = Flare.load(str(WEIGHTS))

    @torch.no_grad()
    def predict(lip, face):
        features = model.encode(model.normalize(lip), model.normalize(face))
        candidates = model.beam(features, BEAM, nbest=1)
        return model.text(candidates[0][1]) if candidates else ""

    def train(examples):
        log("Training on the 60 practice sentences")
        learned = flare_train.train(model, examples, **RECIPE, log=log)
        tmp = folder / "personal.tmp"
        torch.save(learned, tmp)
        tmp.replace(folder / "personal.pt")

    report = compare(folder, predict, train, log)
    write_json(results, report)
    return report


if __name__ == "__main__":
    print(run(Path(sys.argv[1]))["score"])
