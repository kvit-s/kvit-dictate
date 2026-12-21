#!/usr/bin/env python3
# Copyright 2026 Kvit
# Licensed under the Apache License, Version 2.0. See LICENSE-APACHE, or
# https://www.apache.org/licenses/LICENSE-2.0
# -*- coding: utf-8 -*-
"""Measure speaking habits from the dictation corpus: fillers, repeats, broken sentences, pace.

This answers "how do I speak when I dictate, and is it changing?" from the sessions that
`src/corpus.h` records (in the folder `privacy.corpus.dir` names in settings.json). It is the
measurement half of the speech-coaching idea in docs/speech-coaching.md; nothing in the app uses
it yet.

    python -I bench/speech_habits.py D:\\example\\corpus [--by month|week] [--examples N]

What it counts, per 100 spoken words, from the text the speech model returned (each utterance's
last `final` event):

  filled pauses     "um", "uh", "er", "hmm". Only meaningful when the model writes them down:
                    Nemotron does, Qwen3-ASR mostly does not, so a near-zero here under Qwen
                    means "not transcribed", not "not said".
  repeats           a word said twice or more in a row ("I I", "what what what"), punctuation
                    between the copies ignored; each extra copy counts once. Also two-word
                    phrases said twice ("I don't I don't").
  broken sentences  a sentence the model ended on a word that cannot end one ("with the.",
                    "if."). Qwen3-ASR closes a sentence at a long pause, so this is a pause in the
                    middle of a phrase, the kind listeners notice most.
  discourse fillers "you know", "I mean", "kind of", "sort of", "basically", "actually",
                    "literally", and "like" set off by commas.
  hedges            "I think", "I guess", "maybe", "probably", "I don't know", "I'm not sure".

and, from audio.wav, the speaking pace: words per minute of talking time, where talking time is
the recording minus silences of 3 s or longer (thinking before a sentence is not slow speech).

It prints aggregates only. `--examples` prints a few matched snippets to the terminal for
checking the patterns; they are never written to a file (plan.md §1.9: no corpus text in git).
"""
from __future__ import annotations

import argparse
import collections
import datetime as dt
import json
import re
import sys
import wave
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np

FILLED = {"um", "umm", "uh", "uhh", "er", "erm", "ah", "hmm", "mm", "mhm"}
# Words a sentence cannot end on. Conservative: "that.", "it.", "in.", "on." and "so." can all
# end a real sentence, so they are left out.
DANGLING = {"the", "a", "an", "of", "with", "and", "or", "but", "if", "for", "from", "to",
            "i", "we", "my", "your", "our", "their", "because", "which", "than", "whether"}
DISCOURSE = {
    "you know": r"\byou know\b(?! (?:what|how|that|why|where|when|who|if|the|it|about))",
    "i mean": r"\bi mean\b",
    "kind of": r"\bkind of\b",
    "sort of": r"\bsort of\b",
    "basically": r"\bbasically\b",
    "actually": r"\bactually\b",
    "literally": r"\bliterally\b",
    "like (comma)": r"(?:,\s*like\b|\blike,)",
}
HEDGES = {
    "i think": r"\bi think\b",
    "i guess": r"\bi guess\b",
    "maybe": r"\bmaybe\b",
    "probably": r"\bprobably\b",
    "i don't know": r"\bi (?:don't|do not) know\b",
    "i'm not sure": r"\bi'?m not sure\b",
}
WORD = re.compile(r"[A-Za-z][A-Za-z']*|\d+")
SENTENCE_END = re.compile(r"([A-Za-z']+)\s*[.?!]+(?=\s|$)")


@dataclass
class Tally:
    sessions: int = 0
    words: int = 0
    talk_ms: float = 0.0
    filled: int = 0
    repeats: int = 0
    phrase_repeats: int = 0
    dangling: int = 0
    sentences: int = 0
    discourse: collections.Counter = field(default_factory=collections.Counter)
    hedges: collections.Counter = field(default_factory=collections.Counter)
    repeated_words: collections.Counter = field(default_factory=collections.Counter)
    filled_words: collections.Counter = field(default_factory=collections.Counter)

    def add(self, o: "Tally") -> None:
        for name in ("sessions", "words", "talk_ms", "filled", "repeats", "phrase_repeats",
                     "dangling", "sentences"):
            setattr(self, name, getattr(self, name) + getattr(o, name))
        for name in ("discourse", "hedges", "repeated_words", "filled_words"):
            getattr(self, name).update(getattr(o, name))


def talk_ms(wav_path: Path, long_silence_ms: int = 3000) -> float | None:
    """Recording length minus silences of `long_silence_ms` or more, in ms."""
    try:
        with wave.open(str(wav_path), "rb") as w:
            if w.getsampwidth() != 2 or w.getnchannels() != 1:
                return None
            rate = w.getframerate()
            pcm = np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16)
    except (OSError, wave.Error, EOFError):
        return None
    frame = rate * 30 // 1000
    n = len(pcm) // frame
    if n == 0:
        return 0.0
    x = pcm[: n * frame].astype(np.float32).reshape(n, frame) / 32768.0
    db = 10 * np.log10(np.mean(x * x, axis=1) + 1e-12)
    voiced = db > -60.0  # the sidecar's gate writes digital zeros between words
    silent_frames, run = 0, 0
    for v in voiced:
        if v:
            if run * 30 >= long_silence_ms:
                silent_frames += run
            run = 0
        else:
            run += 1
    if run * 30 >= long_silence_ms:
        silent_frames += run
    return (n - silent_frames) * 30.0


def count_text(text: str, t: Tally, examples: list | None) -> None:
    words = [w.lower() for w in WORD.findall(text)]
    t.words += len(words)
    for w in words:
        if w in FILLED:
            t.filled += 1
            t.filled_words[w] += 1
    for i in range(1, len(words)):
        if words[i] == words[i - 1] and not words[i].isdigit() and words[i] not in FILLED:
            t.repeats += 1
            t.repeated_words[words[i]] += 1
            if examples is not None:
                examples.append(("repeat", " ".join(words[max(0, i - 4): i + 3])))
    for i in range(3, len(words)):
        if words[i - 1] == words[i - 3] and words[i] == words[i - 2] and words[i] != words[i - 1]:
            t.phrase_repeats += 1
            if examples is not None:
                examples.append(("phrase", " ".join(words[max(0, i - 5): i + 3])))
    for m in SENTENCE_END.finditer(text):
        t.sentences += 1
        if m.group(1).lower() in DANGLING and m.end() < len(text.rstrip()):
            t.dangling += 1
            if examples is not None:
                s = max(0, m.start() - 40)
                examples.append(("broken", text[s: m.end() + 40].replace("\n", " ")))
    low = text.lower()
    for name, rx in DISCOURSE.items():
        t.discourse[name] += len(re.findall(rx, low))
    for name, rx in HEDGES.items():
        t.hedges[name] += len(re.findall(rx, low))


def read_session(d: Path, examples: list | None) -> tuple[dt.datetime, str, Tally] | None:
    events = d / "events.jsonl"
    if not events.exists():
        return None
    start, model, finals = None, "?", {}
    for line in events.open(encoding="utf-8", errors="replace"):
        try:
            e = json.loads(line)
        except json.JSONDecodeError:
            continue
        if e.get("t") == "start":
            model = e.get("model") or "?"
            try:
                start = dt.datetime.fromisoformat(e.get("wall", ""))
            except ValueError:
                start = None
        elif e.get("t") == "final":
            finals[e.get("utt")] = e.get("text") or ""
    if start is None or not finals:
        return None
    t = Tally(sessions=1)
    text = " ".join(v.strip() for _, v in sorted(finals.items(), key=lambda kv: kv[0] or 0))
    count_text(text, t, examples)
    ms = talk_ms(d / "audio.wav")
    if ms is None or t.words == 0:
        return None
    t.talk_ms = ms
    return start, model, t


def per100(n: float, words: int) -> str:
    return f"{100.0 * n / words:5.2f}" if words else "  -  "


def report(label: str, t: Tally) -> str:
    wpm = t.words / (t.talk_ms / 60000.0) if t.talk_ms else 0.0
    disc = sum(t.discourse.values())
    hedge = sum(t.hedges.values())
    return (f"{label:<10} {t.sessions:5d} {t.words:7d} {t.talk_ms / 3.6e6:5.1f}h {wpm:5.0f}  "
            f"{per100(t.filled, t.words)}  {per100(t.repeats, t.words)}  "
            f"{per100(t.phrase_repeats, t.words)}  {per100(t.dangling, t.words)}  "
            f"{per100(disc, t.words)}  {per100(hedge, t.words)}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("corpus", type=Path)
    ap.add_argument("--by", choices=("month", "week"), default="month")
    ap.add_argument("--examples", type=int, default=0,
                    help="print N matched snippets per pattern to the terminal (never saved)")
    a = ap.parse_args()

    examples: list | None = [] if a.examples else None
    groups: dict[str, Tally] = collections.defaultdict(Tally)
    total, models = Tally(), collections.Counter()
    for d in sorted(p for p in a.corpus.iterdir() if p.is_dir() and p.name[:1].isdigit()):
        got = read_session(d, examples)
        if not got:
            continue
        start, model, t = got
        models[model] += 1
        if a.by == "month":
            key = start.strftime("%Y-%m")
        else:
            y, w, _ = start.isocalendar()
            key = f"{y}-W{w:02d}"
        groups[key].add(t)
        total.add(t)

    print("speech models:", dict(models))
    print("rates are per 100 words; wpm = words per minute of talking time\n")
    print(f"{'period':<10} {'sess':>5} {'words':>7} {'talk':>6} {'wpm':>5}  "
          f"filled repeat phrase broken  disc. hedge")
    for key in sorted(groups):
        print(report(key, groups[key]))
    print(report("all", total))
    print("\ndiscourse fillers per 100 words:",
          {k: round(100 * v / total.words, 2) for k, v in total.discourse.most_common()})
    print("hedges per 100 words:",
          {k: round(100 * v / total.words, 2) for k, v in total.hedges.most_common()})
    print("most repeated words:", total.repeated_words.most_common(15))
    print("filled pauses written:", dict(total.filled_words))
    if examples:
        by_kind = collections.defaultdict(list)
        for kind, s in examples:
            by_kind[kind].append(s)
        print("\n--- examples (terminal only) ---")
        for kind, items in by_kind.items():
            step = max(1, len(items) // a.examples)
            for s in items[::step][: a.examples]:
                print(f"[{kind}] …{s}…")
    return 0


if __name__ == "__main__":
    sys.exit(main())
