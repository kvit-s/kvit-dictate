# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""The lip reading half of Kvit Dictate. The app starts it, sends it camera frames and gets text back.

    python -I -B worker.py serve                  frames and commands on stdin, one JSON object per line on stdout
    python -I -B worker.py convert SOURCE TARGET  keep only what reading needs of the authors' checkpoint
    python -I -B worker.py check MODEL FACE       load everything once, to see that the download works

It opens no camera, no microphone and no network connection. It writes files only in a fine-tuning
session, or after a `save`, which the app sends when the person has turned on saving lip reading
dictations, and only in the folder the app names. What was said never goes to stderr, which is logged.

A message on stdin is a 4-byte length, a kind byte and that many bytes:
  J  a command, as JSON
  V  a frame: time in seconds (f64), width, height, bytes per row (u32 each), then BGRX rows, top first
"""
import json
import os
from pathlib import Path
import struct
import sys
import threading
import time
import types

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
os.environ.setdefault("OMP_WAIT_POLICY", "PASSIVE")

FRAME = struct.Struct("<dIII")
VIEW_EVERY = 0.2
BLURRED_SECONDS = 1.0       # the frame rate is measured over this long

# stdout belongs to the app. Anything a library prints goes to the log instead.
OUT = os.fdopen(os.dup(1), "wb", buffering=0)
os.dup2(2, 1)
OUT_LOCK = threading.Lock()


def emit(event, **values):
    line = json.dumps({"event": event, **values}).encode("ascii") + b"\n"
    with OUT_LOCK:
        OUT.write(line)


def note(*words):
    print(*words, file=sys.stderr, flush=True)


class Absent(types.ModuleType):
    """MediaPipe imports drawing, audio and conversion code this never uses. This stands in for the
    packages behind it, which are 200 MB, and fails loudly if one is used after all."""

    def __getattr__(self, name):
        if name.startswith("__"):
            raise AttributeError(name)
        return Absent(self.__name__ + "." + name)

    def __call__(self, *_, **__):
        raise RuntimeError(self.__name__ + " is not part of this install")


def prepare_imports():
    for name in ("matplotlib", "matplotlib.pyplot", "sounddevice", "jax", "jax.numpy"):
        sys.modules.setdefault(name, Absent(name))
    # The Visual C++ runtime comes with the app, not with Windows. Loaded once by full path, it is
    # found by every library that asks for it by name.
    folder = os.environ.get("KVIT_VC_RUNTIME", "")
    if folder:
        import ctypes
        for name in ("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll", "msvcp140_1.dll",
                     "msvcp140_atomic_wait.dll"):
            path = Path(folder) / name
            if path.exists():
                ctypes.WinDLL(str(path))


def face_finder(path):
    """MediaPipe cannot open a file whose path has letters outside the system's code page, and a user
    name can have some. So it gets the contents."""
    from hush import landmarks
    tasks = landmarks.mp_python

    def options(model_asset_path):
        return tasks.BaseOptions(model_asset_buffer=Path(model_asset_path).read_bytes())
    landmarks.mp_python = types.SimpleNamespace(BaseOptions=options)
    try:
        return landmarks.FaceLandmarks68(path)
    finally:
        landmarks.mp_python = tasks


class Server:
    def __init__(self):
        self.landmarks = self.reader = self.splitter = None
        self.detected = 0     # unique within this process, even if an earlier reading is still pending
        self.last_frame = 0.0
        self.times, self.last_view = [], 0.0
        self.recent = []
        self.folder, self.take = None, None     # a guided session: its folder and the line being said
        self.moved = False
        self.said, self.keep = 0, None          # a dictation: sentences with text, and where to save them
        self.include_face = False
        self.saving = threading.Lock()          # held while a sentence is handed out and saved

    # ── Commands ────────────────────────────────────────────────────────────────────────────────

    def command(self, message):
        name = message.pop("do")
        getattr(self, "do_" + name)(**message)

    def do_load(self, face, model="", personal=""):
        """Get ready to read. Without a model only the camera half loads, for a guided session."""
        begun = time.monotonic()
        import cv2
        import numpy as np
        cv2.setNumThreads(1)
        self.landmarks = face_finder(face)
        self.landmarks.stay = True
        self.landmarks.track(np.zeros((720, 1280, 3), np.uint8), 0)
        if model:
            import reading
            reading.use_threads()
            loaded = reading.Model(model, personal or None)
            reading.warm_up(loaded)
            self.reader = reading.Reader(loaded, self.read, self.reader_failed)
            self.reader.start()
        emit("ready", seconds=round(time.monotonic() - begun, 2), personal=bool(personal))

    def do_begin(self):
        """A new dictation. Nothing of it is saved unless `save` follows."""
        with self.saving:
            self.said, self.keep = 0, None

    def do_save(self, folder, include_face=True):
        """From now on, keep the pictures of each sentence the model has read."""
        with self.saving:
            self.keep = Path(folder) if folder else None
            self.include_face = include_face

    def do_unsave(self):
        """Delete what this dictation saved, and save no more of it."""
        with self.saving:
            folder, self.keep = self.keep, None
            if folder is None:
                return
            for path in folder.glob("sentence-*"):
                path.unlink(missing_ok=True)
            try:
                folder.rmdir()              # only if the app has emptied it: nothing is to be kept
            except OSError:
                pass

    def do_listen(self, pause=1.0):
        # Sentences from before a break may still be unread. They stay in the queue.
        from takes import Splitter
        self.splitter = Splitter(pause, self.heard)
        self.forget_camera()
        note(f"watching, pause_ms={round(pause * 1000)}")

    def stop_watching(self, cancel):
        splitter = self.splitter
        if splitter is None:
            return
        if splitter.first_frame is None:
            note("camera closed before the first frame")
        elif not splitter.count:
            elapsed = round((self.last_frame - splitter.first_frame) * 1000)
            note(f"camera closed without detected movement, watched_ms={elapsed}")
        elif cancel and splitter.current is not None:
            self.log_stop(splitter.current, "cancelled")
        if not cancel:
            splitter.finish(self.last_frame)
        self.splitter = None

    def do_finish(self, id=0):
        """No more frames count. Whatever is still unread gets read, and then `finished` follows."""
        self.stop_watching(cancel=False)

        def wait():
            self.reader.wait_until_read()
            emit("finished", id=id)
        threading.Thread(target=wait, daemon=True).start()

    def do_halt(self):
        self.stop_watching(cancel=True)
        self.take = None
        if self.reader is not None:
            self.reader.clear()
        emit("halted")

    def do_open(self, folder, mode):
        import session
        self.folder = Path(folder)
        self.take = None
        self.forget_camera()
        line = session.open_session(self.folder, mode)
        emit("session", line=line, lines=session.LINES, finished=(self.folder / "results.json").exists())

    def do_take(self, line):
        from takes import Crops
        self.take = Take(int(line), Crops())
        for f in self.recent:
            self.take.crops.add(*f)

    def do_keep(self):
        if self.take is not None:
            import session
            self.take.until = self.last_frame + session.AFTER

    def do_discard(self):
        self.take = None
        emit("again", reason="")

    def do_tune(self, folder, model):
        import session
        begun = time.monotonic()
        report = session.tune(Path(folder), model,
                              lambda phase, n, of: emit("progress", phase=phase, done=n, total=of))
        emit("tuned", seconds=round(time.monotonic() - begun), score=report["score"])

    # ── Frames ──────────────────────────────────────────────────────────────────────────────────

    def forget_camera(self):
        self.times, self.recent, self.last_view, self.moved = [], [], 0.0, False

    def frame(self, payload):
        if self.landmarks is None:
            return
        import cv2
        import numpy as np
        t, width, height, stride = FRAME.unpack_from(payload)
        image = np.frombuffer(payload, np.uint8, height * stride, FRAME.size)
        image = image.reshape(height, stride)[:, :width * 4].reshape(height, width, 4)
        marks, _ = self.landmarks.track(cv2.cvtColor(image, cv2.COLOR_BGRA2RGB), round(t * 1000))
        gray = cv2.cvtColor(image, cv2.COLOR_BGRA2GRAY)
        self.last_frame = t
        self.times = [x for x in self.times if x > t - BLURRED_SECONDS] + [t]
        if self.splitter is not None:
            self.splitter.frame(t, gray, marks)
        elif self.folder is not None:
            self.guided(t, gray, marks)
        if t - self.last_view >= VIEW_EVERY:
            self.last_view = t
            from takes import quality
            mouth, contrast = quality(gray, marks)
            n = len(self.times)
            fps = (n - 1) / (t - self.times[0]) if n >= 10 else 0.0
            emit("view", face=marks is not None, mouth=mouth, contrast=contrast, fps=round(fps, 1),
                 moving=self.splitter is not None and self.splitter.current is not None)

    def guided(self, t, gray, marks):
        import session
        self.recent = (self.recent + [(t, gray, marks)])[-session.BEFORE_FRAMES:]
        take = self.take
        if take is None:
            return
        crops = take.crops
        crops.add(t, gray, marks)
        if take.until is not None and t >= take.until:
            self.take = None
            stats = crops.stats(t)
            try:
                session.check_take(stats)
                session.save(self.folder, take.line, *crops.whole(t), stats)
            except session.Again as problem:
                emit("again", reason=str(problem))
            else:
                emit("saved", line=take.line, next=session.next_line(self.folder))
            self.forget_camera()
        elif t - crops.times[0] > session.LONGEST_TAKE:
            self.take = None
            emit("again", reason="That took too long. Say the line in one go.")
        elif len(crops.times) % 8 == 0:
            crops.advance(t)

    # ── Sentences ───────────────────────────────────────────────────────────────────────────────

    def log_stop(self, sentence, reason):
        # Camera timestamps measure movement and stillness. Wall time can include
        # delays processing frames and would overstate the pause.
        watch = self.splitter.watch
        last = round((watch.t_last_active - self.splitter.first_frame) * 1000)
        still = round((self.last_frame - watch.t_last_active) * 1000)
        note(f"sentence {sentence.log_id} {reason}, last_motion_ms={last} still_ms={still}")

    def heard(self, kind, sentence, reason):
        if kind == "started":
            self.detected += 1
            sentence.log_id = self.detected
            watch = self.splitter.watch
            start = round((watch.t_start - self.splitter.first_frame) * 1000)
            event = "continued" if self.splitter.count > 1 and watch.t_start < self.last_frame else "movement detected"
            note(f"sentence {sentence.log_id} {event}, start_ms={start}")
            self.reader.add(sentence)
        elif kind == "dropped":
            self.log_stop(sentence, "too short" if reason == "short" else "face lost")
            self.reader.drop(sentence)
        else:
            if kind == "ended":
                self.log_stop(sentence, "ended (" + sentence.end_reason + ")")
            self.reader.nudge()
        if kind != "cropped":
            emit("sentence", number=sentence.number, state=kind, reason=reason)

    def read(self, work):
        _, text, score, seconds = work.guess
        with self.saving:
            emit("text", number=work.sentence.number, text=text, score=round(score, 3), seconds=round(seconds, 2))
            if work.sentence.ended_at is not None:
                wait = round((time.monotonic() - work.sentence.ended_at) * 1000)
                result = "text returned" if text.strip() else "empty result"
                note(f"sentence {work.sentence.log_id} {result}, after_end_ms={wait}")
            if not text.strip():
                return
            self.said += 1                  # the app counts the same way, and logs the text beside it
            if self.keep is None:
                return
            import session
            try:
                _, lips, faces = work.sentence.snapshot
                session.write_clip(self.keep / f"sentence-{self.said:02}.npz", lips,
                                   faces if self.include_face else None, text=text)
            except OSError as problem:      # a full disk must not stop the dictation
                note("could not save the pictures of a sentence:", type(problem).__name__)

    def reader_failed(self, problem):
        fail(problem)
        os._exit(3)


class Take:
    def __init__(self, line, crops):
        self.line, self.crops, self.until = line, crops, None


def fail(problem):
    import traceback
    traceback.print_exception(problem, file=sys.stderr)
    # A ValueError here was written for the person. Anything else is a fault, and only its kind helps.
    text = str(problem) if type(problem) is ValueError else type(problem).__name__
    emit("error", text=text, memory=isinstance(problem, MemoryError) or "allocate memory" in str(problem))


def serve():
    prepare_imports()
    server = Server()
    source = sys.stdin.buffer
    while True:
        head = source.read(5)
        if len(head) < 5:
            os._exit(0)                     # the app is gone, or wants this process gone
        size, kind = struct.unpack("<Ic", head)
        payload = source.read(size)
        if len(payload) < size:
            os._exit(0)
        try:
            if kind == b"V":
                server.frame(payload)
            elif kind == b"J":
                server.command(json.loads(payload))
        except Exception as problem:
            fail(problem)


def convert(source, target):
    import hashlib
    import torch
    from hush.flare import convert as keep_model
    tmp = target + ".new"
    keep_model(source, tmp, torch.float16)
    # Over names, shapes and numbers rather than the file, whose bytes depend on the PyTorch version.
    kept = torch.load(tmp, map_location="cpu", weights_only=True, mmap=True)
    digest = hashlib.sha256("\n".join(kept["symbols"]).encode())
    for name in sorted(kept["model"]):
        v = kept["model"][name]
        digest.update(f"{name} {tuple(v.shape)} {v.dtype}".encode())
        digest.update(v.contiguous().view(torch.uint8).numpy() if v.dim() else v.numpy().tobytes())
    del kept
    if digest.hexdigest() != "0317b8170866b25ec0e2b5d9151924324fd53a85556fde6137f87534c00d8c7f":
        os.remove(tmp)
        raise ValueError("The converted model is not the one this version was tested with.")
    os.replace(tmp, target)


def main(arguments):
    if arguments[:1] == ["serve"]:
        serve()
    try:
        prepare_imports()
        if arguments[0] == "convert":
            convert(*arguments[1:])
        elif arguments[0] == "check":
            Server().do_load(face=arguments[2], model=arguments[1])
        else:
            raise ValueError("Unknown command.")
        emit("done")
    except Exception as problem:
        fail(problem)
        sys.exit(1)


if __name__ == "__main__":
    main(sys.argv[1:])
