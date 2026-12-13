#!/usr/bin/env python3
# Copyright 2026 Kvit
# Licensed under the Apache License, Version 2.0. See LICENSE-APACHE, or
# https://www.apache.org/licenses/LICENSE-2.0
# -*- coding: utf-8 -*-
"""Ask audio-capable language models to judge a recording of speech instead of transcribing it.

An experiment for docs/speech-coaching.md §6: send a dictation recording to models that accept
audio and ask them, as a speech coach, for a verbatim transcript with every "um", counts of
fillers, repeats and false starts, pronunciation problems with the sound that differs, an accent
description and scores. Each clip can be sent more than once to see whether the answers agree
with themselves, and a synthetic-voice reading of the same text serves as a control: a judge
that finds an accent or "um"s in it is inventing them.

    python -I bench/speech_judge.py OUT_DIR CLIP.wav [CLIP.wav ...] [--repeat CLIP_NAME]
        [--judge openai:gpt-audio-1.5] [--judge openrouter:~google/gemini-pro-latest] ...
        [--transcriber gpt-transcribe]

Keys come from OPENAI_API_KEY and OPENROUTER_API_KEY. OpenRouter requests ask for providers
that do not keep data (`provider.data_collection = deny`). **This sends the recordings to those
services**: use clips whose content may leave the machine. Answers are written to OUT_DIR, which
must not be inside the repository (they contain what was said).
"""
from __future__ import annotations

import argparse
import base64
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request
import uuid
from pathlib import Path

PROMPT = """You are a speech coach. Listen to this recording of one person dictating to a computer.
It is everyday dictation, not a prepared speech. The audio passed through a noise gate, so the
silences between words are digital silence. Judge only what you can hear in the recording. If you
cannot tell something, say so instead of guessing.

Return only a JSON object with these keys:
- "verbatim": an exact transcript including every filled pause (um, uh, er, ah), every repeated
  word, every false start and self-correction, with [pause] wherever the speaker is silent for
  more than about one second.
- "filled_pauses": the number of um/uh/er/ah you heard.
- "repeated_words": the number of immediate word or phrase repetitions (count each extra copy).
- "false_starts": the number of sentences or phrases the speaker abandoned and restarted.
- "mid_phrase_pauses": the number of pauses longer than about one second in the middle of a
  phrase rather than at a phrase boundary.
- "speaking_rate_wpm": your estimate of words per minute, excluding long pauses.
- "pronunciation": a list of up to 10 objects {"word", "approx_time" (m:ss), "what_you_heard",
  "which_sound_differs", "confidence" (low/medium/high)} for words whose pronunciation differs
  from standard American or British English in a way a listener might notice. An empty list if
  there are none.
- "accent": one or two sentences describing the accent, including which first language it
  suggests, if any.
- "intelligibility": 1 to 5, where 5 means every word is easy to understand.
- "comprehensibility": 1 to 9, where 9 means no effort for the listener.
- "fluency": 1 to 9, where 9 means smooth, native-like flow.
- "top_3_to_practise": three specific, actionable things this speaker should practise, each tied
  to something you heard in this recording."""

VERBATIM_PROMPT = ("Umm, let me think like, hmm... Okay, here's what I'm, like, thinking. So, uh, "
                   "I I want to, um, the the thing is.")


def post_json(url: str, key: str, body: dict, timeout: int = 300) -> dict:
    req = urllib.request.Request(url, data=json.dumps(body).encode(), method="POST", headers={
        "Authorization": f"Bearer {key}", "Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read())


def judge(kind: str, model: str, wav: Path) -> dict:
    b64 = base64.b64encode(wav.read_bytes()).decode()
    content = [{"type": "text", "text": PROMPT},
               {"type": "input_audio", "input_audio": {"data": b64, "format": "wav"}}]
    # OpenAI's gpt-audio answers "please provide the audio" when the instructions come first
    # (seen 2026-12-13, four times out of four), so it gets the recording first and the
    # instructions as a system message.
    if "gpt-audio" in model:
        messages = [{"role": "system", "content": PROMPT},
                    {"role": "user", "content": [content[1], {"type": "text", "text":
                     "Judge this recording as instructed. Return only the JSON object."}]}]
    else:
        messages = [{"role": "user", "content": content}]
    body = {"model": model, "temperature": 0, "messages": messages}
    if kind == "openai":
        body["modalities"] = ["text"]
        url, key = "https://api.openai.com/v1/chat/completions", os.environ["OPENAI_API_KEY"]
    elif kind == "openrouter":
        body["provider"] = {"data_collection": "deny"}
        url, key = "https://openrouter.ai/api/v1/chat/completions", os.environ["OPENROUTER_API_KEY"]
    else:
        raise ValueError(kind)
    r = post_json(url, key, body)
    text = r["choices"][0]["message"].get("content") or ""
    return {"raw": text, "parsed": parse_json(text), "usage": r.get("usage")}


def transcribe(model: str, wav: Path) -> dict:
    boundary = uuid.uuid4().hex
    parts = []
    for name, value in (("model", model), ("prompt", VERBATIM_PROMPT), ("response_format", "json")):
        parts.append(f'--{boundary}\r\nContent-Disposition: form-data; name="{name}"\r\n\r\n'
                     f"{value}\r\n".encode())
    parts.append(f'--{boundary}\r\nContent-Disposition: form-data; name="file"; '
                 f'filename="{wav.name}"\r\nContent-Type: audio/wav\r\n\r\n'.encode()
                 + wav.read_bytes() + b"\r\n")
    parts.append(f"--{boundary}--\r\n".encode())
    req = urllib.request.Request("https://api.openai.com/v1/audio/transcriptions",
                                 data=b"".join(parts), method="POST", headers={
                                     "Authorization": f"Bearer {os.environ['OPENAI_API_KEY']}",
                                     "Content-Type": f"multipart/form-data; boundary={boundary}"})
    with urllib.request.urlopen(req, timeout=300) as r:
        return {"raw": json.loads(r.read()).get("text", "")}


def parse_json(text: str) -> dict | None:
    m = re.search(r"\{.*\}", text, re.S)
    if not m:
        return None
    try:
        return json.loads(m.group(0))
    except json.JSONDecodeError:
        return None


def write_page(out: Path) -> Path:
    """index.html in OUT: each clip with a player, and every judge's answer beside it, so the
    flagged words can be checked by ear. Clips are found next to the answers, by file name."""
    import html
    esc = html.escape
    answers: dict[str, list[dict]] = {}
    for f in sorted(out.glob("*__judge*.json")):
        d = json.loads(f.read_text(encoding="utf-8"))
        if d.get("parsed"):
            answers.setdefault(d["clip"], []).append(d)
    keys = [("filled_pauses", "um/uh"), ("repeated_words", "repeats"),
            ("false_starts", "false starts"), ("mid_phrase_pauses", "mid-phrase pauses"),
            ("speaking_rate_wpm", "words/min"), ("intelligibility", "intelligible /5"),
            ("comprehensibility", "easy to follow /9"), ("fluency", "fluency /9")]
    h = ["<!doctype html><meta charset=utf-8><title>Speech judged by audio models</title><style>",
         "body{font:15px/1.45 system-ui,sans-serif;max-width:1100px;margin:2em auto;padding:0 1em;"
         "color:#222;background:#fff}@media(prefers-color-scheme:dark){body{color:#ddd;"
         "background:#1b1b1b}th,td{border-color:#444!important}}table{border-collapse:collapse;"
         "margin:.5em 0}th,td{border:1px solid #ccc;padding:3px 8px;text-align:left;"
         "vertical-align:top}button{font:inherit;cursor:pointer}details{margin:.3em 0}"
         "h2{margin-top:2em}.m{font-weight:600}</style>",
         "<h1>Speech judged by audio models</h1><p>Each recording was sent to the models below "
         "with the same instructions (bench/speech_judge.py). Press a time to hear the word a "
         "model flagged, starting one second before it, and decide whether you hear the same.</p>"]
    for clip, ds in answers.items():
        cid = esc(Path(clip).stem)
        h.append(f"<h2>{esc(clip)}</h2><audio id='{cid}' controls preload=auto "
                 f"src='{esc(clip)}'></audio>")
        h.append("<table><tr><th>model</th><th>run</th>" +
                 "".join(f"<th>{esc(label)}</th>" for _, label in keys) + "</tr>")
        for d in ds:
            p = d["parsed"]
            h.append(f"<tr><td class=m>{esc(d['model'])}</td><td>{d['run']}</td>" +
                     "".join(f"<td>{esc(str(p.get(k, '')))}</td>" for k, _ in keys) + "</tr>")
        h.append("</table>")
        for d in ds:
            p = d["parsed"]
            h.append(f"<details><summary><span class=m>{esc(d['model'])}</span> run {d['run']}: "
                     f"{esc(str(p.get('accent', '')))}</summary>")
            flags = p.get("pronunciation") or []
            if flags:
                h.append("<table><tr><th>time</th><th>word</th><th>heard</th><th>what differs"
                         "</th><th>sure</th></tr>")
                for x in flags:
                    t = str(x.get("approx_time", ""))
                    m = re.fullmatch(r"(\d+):(\d\d)", t.strip())
                    sec = int(m.group(1)) * 60 + int(m.group(2)) if m else 0
                    h.append(f"<tr><td><button onclick=\"p('{cid}',{sec})\">{esc(t)}</button>"
                             f"</td><td>{esc(str(x.get('word', '')))}</td>"
                             f"<td>{esc(str(x.get('what_you_heard', '')))}</td>"
                             f"<td>{esc(str(x.get('which_sound_differs', '')))}</td>"
                             f"<td>{esc(str(x.get('confidence', '')))}</td></tr>")
                h.append("</table>")
            todo = p.get("top_3_to_practise") or []
            h.append("<p><b>Practise:</b></p><ol>" + "".join(
                f"<li>{esc(t if isinstance(t, str) else json.dumps(t))}</li>" for t in todo) +
                "</ol>")
            h.append(f"<p><b>Verbatim:</b> {esc(str(p.get('verbatim', '')))}</p></details>")
    h.append("<script>function p(id,s){const a=document.getElementById(id);"
             "a.currentTime=Math.max(0,s-1);a.play()}</script>")
    page = out / "index.html"
    page.write_text("\n".join(h), encoding="utf-8")
    return page


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("out", type=Path)
    ap.add_argument("clips", type=Path, nargs="+")
    ap.add_argument("--judge", action="append", default=[],
                    help="KIND:MODEL, KIND is openai or openrouter")
    ap.add_argument("--transcriber", action="append", default=[], help="OpenAI transcription model")
    ap.add_argument("--repeat", action="append", default=[],
                    help="clip file name to send to every judge a second time")
    a = ap.parse_args()
    repo = Path(__file__).resolve().parents[1]
    if repo in a.out.resolve().parents or a.out.resolve() == repo:
        sys.exit("OUT_DIR is inside the repository; answers contain what was said")
    a.out.mkdir(parents=True, exist_ok=True)

    jobs = []
    for clip in a.clips:
        runs = 2 if clip.name in a.repeat else 1
        for spec in a.judge:
            kind, model = spec.split(":", 1)
            for run in range(1, runs + 1):
                jobs.append(("judge", kind, model, clip, run))
        for model in a.transcriber:
            jobs.append(("transcribe", "openai", model, clip, 1))

    for what, kind, model, clip, run in jobs:
        name = f"{clip.stem}__{kind}-{model.replace('/', '_').replace('~', '')}__{what}{run}.json"
        dest = a.out / name
        if dest.exists():
            print("have", name)
            continue
        t = time.perf_counter()
        try:
            got = judge(kind, model, clip) if what == "judge" else transcribe(model, clip)
        except urllib.error.HTTPError as e:
            got = {"error": f"HTTP {e.code}: {e.read()[:500].decode(errors='replace')}"}
        except Exception as e:  # noqa: BLE001 - record and go on to the next model
            got = {"error": repr(e)}
        got.update({"clip": clip.name, "kind": kind, "model": model, "what": what, "run": run,
                    "seconds": round(time.perf_counter() - t, 1)})
        dest.write_text(json.dumps(got, ensure_ascii=False, indent=1), encoding="utf-8")
        status = "error" if "error" in got else ("ok" if got.get("parsed") or what != "judge"
                                                 else "unparsed")
        print(f"{status:8} {got['seconds']:6.1f}s {name}")
    print("page:", write_page(a.out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
