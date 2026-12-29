# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Tests of the lip reading worker that need neither the model nor a camera.

    <lips runtime>\\python.exe -I tests\\lips\\test_lips.py <folder with worker.py, as the build stages it>

The faces are drawn: landmarks that move like lips, over noise for a picture.
"""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

APP = Path(sys.argv.pop(1)).resolve()
sys.path.insert(0, str(APP))

import numpy as np
import torch

import reading
import session
import takes
from hush.flare import face_crops
from hush.roi import mouth_crops, resample_to_25fps

REF = np.load(APP / "pipelines/detectors/retinaface/20words_mean_face.npy").astype(np.float64)
RNG = np.random.default_rng(7)
PICTURE = RNG.integers(0, 255, (360, 480), dtype=np.uint8)


def marks(t, open_by=0.0, inner_only=False):
    """A face that sways a little, with the lower lip `open_by` of a mouth width down."""
    m = REF[:68] * 0.8 + (120 + 3 * np.sin(t), 60 + 2 * np.cos(1.3 * t))
    width = np.linalg.norm(m[54] - m[48])
    if not inner_only:
        m[55:60, 1] += open_by * width
    m[65:68, 1] += open_by * width
    return m


def talk(t):
    return 0.25 * abs(np.sin(2 * np.pi * 2.5 * t))


def quiet(i):
    """A six-pixel opening at 30 frames per second."""
    return 6 * abs(np.sin(2 * np.pi * 2.5 * i / 30))


class Clip:
    """Plays speech and silence to a Splitter and keeps what it said."""

    def __init__(self, pause=1.0, fps=30):
        self.said, self.sentences = [], []
        self.splitter = takes.Splitter(pause, self.heard)
        self.fps = fps
        self.n = 0

    def heard(self, kind, sentence, reason):
        if kind != "cropped":
            self.said.append((kind, reason) if reason else kind)
        if kind == "ended":
            self.sentences.append(sentence)

    def play(self, seconds, speaking=False, face=True):
        for _ in range(round(seconds * self.fps)):
            t = self.n / self.fps
            picture = np.roll(PICTURE, self.n % 40, 1)
            self.splitter.frame(t, picture, marks(0, talk(t) if speaking else 0) if face else None)
            self.n += 1
        return self

    def mouth(self, seconds, opening, noise=0, inner_only=False):
        """A mouth 100 pixels wide. Opening and tracking noise are in pixels."""
        rng = np.random.default_rng(13)
        for _ in range(round(seconds * self.fps)):
            m = marks(0, opening(self.n) / 100, inner_only)
            m = (m - m[51]) * (100 / np.linalg.norm(m[54] - m[48])) + (240, 180)
            if noise:
                m[48:68] += rng.normal(0, noise, (20, 2))
            self.splitter.frame(self.n / self.fps, PICTURE, m)
            self.n += 1
        return self


class SplitterTest(unittest.TestCase):
    def test_two_sentences(self):
        c = Clip().play(1).play(2, True).play(1.5).play(3, True).play(1.5)
        self.assertEqual(c.said, ["started", "ended"] * 2)
        first, second = [len(s.snapshot[1]) / 25 for s in c.sentences]
        self.assertAlmostEqual(first, 2 + takes.BEFORE + takes.AFTER, delta=.3)
        self.assertAlmostEqual(second, 3 + takes.BEFORE + takes.AFTER, delta=.3)

    def test_short_pause_stays_in_the_sentence(self):
        c = Clip().play(1).play(1.5, True).play(.7).play(1.5, True).play(1.5)
        self.assertEqual(c.said, ["started", "ended"])
        self.assertGreater(len(c.sentences[0].snapshot[1]) / 25, 3.7)

    def test_the_pause_is_the_setting(self):
        c = Clip(pause=.5).play(1).play(1.5, True).play(.8).play(1.5, True).play(1.5)
        self.assertEqual(c.said, ["started", "ended"] * 2)

    def test_nothing_for_still_lips_or_a_twitch(self):
        self.assertEqual(Clip().play(4).said, [])
        c = Clip().play(1).play(.2, True).play(2)
        self.assertIn(c.said, ([], ["started", ("dropped", "short")]))

    def test_one_pixel_wobble_does_not_restart_the_pause(self):
        for pause in (.5, .8, 1., 1.5, 2., 3.):
            with self.subTest(pause=pause):
                c = Clip(pause).mouth(2, lambda i: 100 * talk(i / 30))
                c.mouth(pause - .1, lambda i: i % 2)
                self.assertEqual(c.said, ["started"])
                c.mouth(.4, lambda i: i % 2)
                self.assertEqual(c.said, ["started", "ended"])
                self.assertLess(len(c.sentences[0].snapshot[1]) / 25, 2.6)

    def test_noisy_tracking_at_rest_before_and_after_speaking(self):
        c = Clip().mouth(4, lambda i: 0, noise=.37)
        self.assertEqual(c.said, [])
        c.mouth(2, lambda i: 100 * talk(i / 30), noise=.37)
        c.mouth(1.4, lambda i: 0, noise=.37)
        self.assertEqual(c.said, ["started", "ended"])

    def assert_pause_after_motion(self, c, opening=lambda i: 0, noise=0):
        """Time the end event from the first still frame, including the detector's smoothing."""
        self.assertEqual(c.said, ["started"])
        rest = c.n / c.fps
        c.mouth(3, opening, noise)
        self.assertEqual(c.said, ["started", "ended"])
        sentence, = c.sentences
        self.assertEqual(sentence.end_reason, "pause")
        # The last camera timestamp is the end event. The model gets a shorter clip.
        ended = sentence.crops.times[-1]
        last_motion = sentence.snapshot[0] - takes.AFTER
        self.assertGreaterEqual(ended - rest, 1.5)
        self.assertLessEqual(ended - rest, 1.8)
        self.assertGreaterEqual(ended - last_motion, 1.5)
        self.assertLessEqual(ended - last_motion, 1.5 + 1 / c.fps + 1e-6)
        self.assertGreaterEqual(sentence.snapshot[0], rest)

    def test_rest_does_not_keep_resetting_a_1500_ms_pause(self):
        for name, opening, noise in (("still", lambda i: 0, 0),
                                     ("independent errors", lambda i: 0, .6),
                                     ("alternating lower lip", lambda i: 2 * (i % 2) - 1, 0),
                                     ("both", lambda i: 2 * (i % 2) - 1, .8)):
            with self.subTest(name=name):
                c = Clip(1.5).mouth(2, lambda i: 100 * talk(i / 30))
                self.assert_pause_after_motion(c, opening, noise)

    def test_brief_quiet_speech_after_noisy_rest(self):
        c = Clip(1.5).mouth(4, lambda i: 0, noise=.6)
        self.assertEqual(c.said, [])
        c.mouth(.7, quiet, noise=.6)
        self.assert_pause_after_motion(c, noise=.6)

    def test_inner_lip_can_move_without_the_outer_edge(self):
        for fps in (30, 60):
            with self.subTest(fps=fps):
                c = Clip(1.5, fps).mouth(1, lambda i: 0)
                c.mouth(1, lambda i: 7 * abs(np.sin(2 * np.pi * 2 * i / fps)), inner_only=True)
                self.assert_pause_after_motion(c)

    def test_noisy_pause_separates_two_sentences(self):
        c = Clip(1.5).mouth(1, lambda i: 0, noise=.7)
        c.mouth(2, lambda i: 100 * talk(i / 30), noise=.7)
        c.mouth(2, lambda i: 0, noise=.7)
        self.assertEqual(c.said, ["started", "ended"])
        c.mouth(.7, quiet, noise=.7)
        c.mouth(3, lambda i: 0, noise=.7)
        self.assertEqual(c.said, ["started", "ended"] * 2)

    def test_small_movements_continue_or_resume_the_sentence(self):
        for fps in (30, 60):
            for gap, duration in ((0, 3), (1.3, .2)):
                with self.subTest(fps=fps, gap=gap):
                    c = Clip(1.5, fps).mouth(2, lambda i: 100 * talk(i / fps))
                    c.mouth(gap, lambda i: 0)
                    c.mouth(duration, lambda i: 3 * abs(np.sin(2 * np.pi * 2 * i / fps)))
                    self.assert_pause_after_motion(c)

    def test_fast_camera_keeps_every_frame_for_cropping(self):
        c = Clip(1.5, fps=60).mouth(2, lambda i: 100 * talk(i / 60))
        self.assertEqual(c.splitter.current.crops.times, [i / 60 for i in range(120)])
        self.assert_pause_after_motion(c, noise=.7)

    def test_small_repeated_movements_still_make_one_sentence(self):
        c = Clip(.5).mouth(1, lambda i: 0)
        c.mouth(3, lambda i: 6 * abs(np.sin(2 * np.pi * 2 * i / 30)))
        c.mouth(1, lambda i: 0)
        self.assertEqual(c.said, ["started", "ended"])
        self.assertGreater(len(c.sentences[0].snapshot[1]) / 25, 3)

    def test_face_gone(self):
        # What was said before is read, and the face coming back is not a word.
        for fps in (30, 60):
            with self.subTest(fps=fps):
                c = Clip(fps=fps).play(1).play(1, True).play(3, face=False).play(2)
                self.assertEqual(c.said, ["started", "ended"])

    def test_long_speech_is_cut_not_lost(self):
        c = Clip().play(1).play(24, True).play(1.5)
        self.assertEqual(c.said, ["started", "ended"] * 2)
        lengths = [len(s.snapshot[1]) / 25 for s in c.sentences]
        self.assertTrue(all(n <= takes.LONGEST for n in lengths), lengths)
        self.assertAlmostEqual(sum(lengths), 24 + takes.BEFORE + takes.AFTER, delta=.4)

    def test_finish_in_the_middle(self):
        c = Clip().play(1).play(2, True)
        c.splitter.finish(c.n / 30)
        self.assertEqual(c.said, ["started", "ended"])
        c.splitter.finish(c.n / 30)
        self.assertEqual(len(c.sentences), 1)

    def test_pictures_are_let_go(self):
        c = Clip().play(1).play(10, True)
        kept = sum(g is not None for g in c.splitter.current.crops.grays)
        self.assertLess(kept, 45)


class CropsTest(unittest.TestCase):
    def test_early_crops_equal_one_pass(self):
        """The reason early work is allowed at all. Uneven frame times, and tracking lost twice."""
        times = np.cumsum(RNG.uniform(.028, .040, 200))
        frames = [(float(t), np.roll(PICTURE, i % 50, 1), None if i in (0, 1, 60, 61, 62, 130) else marks(t, talk(t)))
                  for i, t in enumerate(times)]
        crops = takes.Crops()
        for i, f in enumerate(frames):
            crops.add(*f)
            if i % 4 == 0:
                crops.advance(f[0])
            if i == 150:
                crops.whole(f[0])           # an early guess that turns out wrong changes nothing
        until = frames[190][0]
        early = takes.Crops()
        for f in frames:
            early.add(*f)
            early.advance(min(f[0], until))
        used = frames[:191]
        index = resample_to_25fps([f[0] for f in used])
        pictures, points = [used[i][1] for i in index], [used[i][2] for i in index]
        lips, faces = early.whole(until)
        np.testing.assert_array_equal(lips, mouth_crops(pictures, points))
        np.testing.assert_array_equal(faces, face_crops(pictures, points))
        everything = crops.whole(frames[-1][0])
        index = resample_to_25fps([f[0] for f in frames])
        np.testing.assert_array_equal(everything[1], face_crops([frames[i][1] for i in index], [frames[i][2] for i in index]))

    def test_no_face_at_all(self):
        crops = takes.Crops()
        for i in range(40):
            crops.add(i / 30, PICTURE, None)
            crops.advance(i / 30)
        self.assertIsNone(crops.whole(2))


class FakeModel:
    """Adds up what it is shown, so a picture that is missing or read twice changes the text."""

    def __init__(self):
        self.reads = 0

    def look(self, crops, a, b):
        return torch.tensor(crops[a:b].reshape(b - a, -1).astype(np.int64).sum(1)).view(1, -1, 1)

    def read(self, lips, faces):
        self.reads += 1
        return f"{lips.shape[1]}:{int(lips.sum())}:{int(faces.sum())}", -0.1


class ReaderTest(unittest.TestCase):
    def test_each_sentence_once_and_in_order(self):
        read, model = [], FakeModel()
        reader = reading.Reader(model, lambda w: read.append(w.guess[1]), self.fail)
        reader.start()
        c = Clip()
        remember = c.heard

        def heard(kind, sentence, reason):
            remember(kind, sentence, reason)
            {"started": reader.add, "dropped": reader.drop}.get(kind, lambda _: reader.nudge())(sentence)
        c.splitter.say = heard
        c.play(1).play(2, True).play(.6).play(1, True).play(1.5).play(3, True).play(1.5).play(4, True)
        c.splitter.finish(c.n / 30)
        self.assertTrue(reader.wait_until_read(20))
        self.assertEqual(len(c.sentences), 3)
        self.assertEqual(read, [f"{len(s.snapshot[1])}:{s.snapshot[1].sum(dtype=np.int64)}:{s.snapshot[2].sum(dtype=np.int64)}"
                                for s in c.sentences])

    def test_clear_lets_go(self):
        reader = reading.Reader(FakeModel(), self.fail, self.fail)
        reader.add(takes.Sentence(1))
        reader.clear()
        self.assertTrue(reader.wait_until_read(1))


class SessionTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name) / "one"
        self.pixels = np.zeros((10, 96, 96), dtype=np.uint8)
        self.stats = dict(seconds=2., fps=30., tracked=1., gap=.03)

    def test_plan_and_resume(self):
        self.assertEqual(len(set(map(session.normalise_text, session.LINES))), 80)
        self.assertEqual((len(session.TRAIN), len(session.TEST)), (60, 20))
        self.assertFalse(set(session.TRAIN) & session.TEST)
        self.assertEqual(session.open_session(self.path, "Whisper"), 0)
        session.save(self.path, 0, self.pixels, self.pixels, self.stats)
        self.assertEqual(session.open_session(self.path, "Whisper"), 1)
        with self.assertRaises(ValueError):
            session.open_session(self.path, "Read aloud")
        with self.assertRaises(ValueError):
            session.tune(self.path, "no model", None)

    def test_the_answers_stay_out_of_the_readings(self):
        session.open_session(self.path, "Read aloud")
        for i in range(80):
            session.save(self.path, i, self.pixels + i, self.pixels + i, self.stats)
        calls = []

        def predict(lips, faces):
            i = int(faces[0, 0, 0])
            self.assertIn(i, session.TEST)
            calls.append(i)
            return session.LINES[i] if len(calls) > 20 else ""

        def train(clips):
            self.assertEqual(calls, sorted(session.TEST))
            self.assertEqual([int(face[0, 0, 0]) for _, face, _ in clips], list(session.TRAIN))

        report = session.compare(self.path, predict, train, lambda *_: None)
        score = report["score"]
        self.assertEqual((score["exact_before"], score["exact_after"]), (0, 20))
        self.assertEqual((score["words"], score["after"]), (score["before"], 0))
        session.write_json(self.path / "results.json", report)
        self.assertEqual(session.tune(self.path, "no model", None), report)
        with self.assertRaises(ValueError):
            session.save(self.path, 0, self.pixels, self.pixels, self.stats)

    def test_bad_takes(self):
        session.check_take(self.stats)
        for change, words in ((dict(seconds=.5), "short"), (dict(tracked=.9), "out of view"),
                              (dict(fps=15.), "slowed"), (dict(gap=.3), "slowed")):
            with self.assertRaisesRegex(session.Again, words):
                session.check_take({**self.stats, **change})


class TimingTest(unittest.TestCase):
    def setUp(self):
        import worker
        self.server = worker.Server()
        self.server.reader = Mock()
        self.lines = []
        self.enterContext(patch.object(worker, "note", self.lines.append))
        self.emit = self.enterContext(patch.object(worker, "emit"))
        self.server.do_listen(.5)
        self.frame = 0

    def play(self, seconds, speaking=False, face=True):
        for _ in range(round(seconds * 30)):
            t = self.frame / 30
            self.server.last_frame = 30 + t   # camera time need not start at zero
            m = marks(0, talk(t) if speaking else 0) if face else None
            self.server.splitter.frame(self.server.last_frame, PICTURE, m)
            self.frame += 1

    def test_pause_and_result_use_the_same_number_even_after_reopening(self):
        self.play(1)
        self.play(2, True)
        self.play(1)
        self.assertEqual(self.lines[0], "watching, pause_ms=500")
        self.assertRegex(self.lines[1], r"sentence 1 movement detected, start_ms=1\d{3}$")
        self.assertRegex(self.lines[2], r"sentence 1 ended \(pause\), last_motion_ms=3\d{3} still_ms=5[0-3]\d$")
        first = self.server.reader.add.call_args.args[0]
        self.server.stop_watching(cancel=False)
        self.server.do_listen(1.5)
        self.play(1, True)
        self.assertIn("sentence 2 movement detected", self.lines[-1])
        work = reading.Work(first)
        work.guess = (1.2, "private phrase", -0.5, 1.2)
        with patch("worker.time.monotonic", return_value=first.ended_at + .125):
            self.server.read(work)
        self.assertEqual(self.lines[-1], "sentence 1 text returned, after_end_ms=125")
        self.assertEqual(self.emit.call_args.kwargs["text"], "private phrase")
        self.assertNotIn("private phrase", " ".join(self.lines))
        self.server.stop_watching(cancel=True)
        self.assertIn("sentence 2 cancelled", self.lines[-1])

    def test_camera_stop_and_empty_reading(self):
        self.play(1, True)
        self.server.stop_watching(cancel=False)
        self.assertIn("ended (camera closed)", self.lines[-1])
        work = reading.Work(self.server.reader.add.call_args.args[0])
        work.guess = (1.2, "", -.5, 1.2)
        self.server.read(work)
        self.assertIn("sentence 1 empty result", self.lines[-1])

    def test_nothing_to_read(self):
        self.play(2)
        self.server.stop_watching(cancel=True)
        self.assertIn("without detected movement, watched_ms=1967", self.lines[-1])
        self.server.do_listen(.5)
        self.play(.17, True)
        self.play(1)
        self.assertIn("too short", self.lines[-1])
        self.server.stop_watching(cancel=False)
        self.server.do_listen(.5)
        self.play(.6, True)
        self.play(1, face=False)
        self.assertIn("face lost", self.lines[-1])


class SavingTest(unittest.TestCase):
    """What a dictation leaves on disk: nothing, unless the app asked for it."""

    def setUp(self):
        import worker
        self.server = worker.Server()
        self.told, worker.emit = [], lambda event, **values: self.told.append((event, values))
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.folder = Path(self.temp.name) / "Müller"
        self.folder.mkdir()

    def reads(self, text, n=30):
        s = takes.Sentence(1)
        s.snapshot = (1.2, np.full((n, 96, 96), 7, np.uint8), np.full((n, 96, 96), 9, np.uint8))
        work = reading.Work(s)
        work.guess = (1.2, text, -0.5, n / 25)
        self.server.read(work)

    def files(self):
        return sorted(p.name for p in self.folder.iterdir())

    def test_nothing_without_being_asked(self):
        self.server.do_begin()
        self.reads("open the window")
        self.assertEqual(self.files(), [])
        self.assertEqual(self.told[0][1]["text"], "open the window")

    def test_the_numbers_are_those_of_the_texts(self):
        self.server.do_begin()
        self.reads("not saved yet")
        self.server.do_save(str(self.folder))
        self.reads("second")
        self.reads("")                      # nothing was read, so the app counts nothing
        self.reads("third")
        self.assertEqual(self.files(), ["sentence-02.npz", "sentence-03.npz"])
        with np.load(self.folder / "sentence-03.npz", allow_pickle=False) as clip:
            self.assertEqual(str(clip["text"]), "third")
            self.assertEqual((clip["lip"].shape, clip["face"].dtype), ((30, 96, 96), np.uint8))
        self.server.do_begin()              # the next dictation has to be asked for again
        self.reads("fourth")
        self.assertEqual(len(self.files()), 2)

    def test_thrown_away(self):
        self.server.do_begin()
        self.server.do_save(str(self.folder))
        self.reads("one")
        (self.folder / "events.jsonl").write_text("{}")
        self.server.do_unsave()
        self.reads("two")
        self.assertEqual(self.files(), ["events.jsonl"])

    def test_lips_only_omits_the_face_and_preserves_the_text(self):
        self.server.do_begin()
        for index, include_face in enumerate((True, False), start=1):
            self.server.command({"do": "save", "folder": str(self.folder), "include_face": include_face})
            self.reads("the window", n=25)
            path = self.folder / f"sentence-{index:02}.npz"
            with np.load(path, allow_pickle=False) as clip:
                self.assertEqual("face" in clip.files, include_face)
                self.assertEqual(str(clip["text"]), "the window")
                self.assertTrue(np.all(clip["lip"] == 7))
                if include_face:
                    self.assertTrue(np.all(clip["face"] == 9))
                size = sum(clip[k].nbytes for k in ("lip", "face") if k in clip.files)
                self.assertEqual(round(size * 60 / 1e6), 28 if include_face else 14)
        self.server.do_save("", include_face=False)
        self.reads("not saved")
        self.assertEqual(self.files(), ["sentence-01.npz", "sentence-02.npz"])

    def test_a_folder_that_is_gone_does_not_stop_the_reading(self):
        self.server.do_begin()
        self.server.do_save(str(self.folder / "gone"))
        self.reads("one")
        self.reads("two")
        self.assertEqual([v["text"] for _, v in self.told], ["one", "two"])


class WorkerTest(unittest.TestCase):
    def test_a_guided_take_without_a_face(self):
        """The real process: commands and frames in, events out, and it ends with its input."""
        with tempfile.TemporaryDirectory() as folder:
            messages = [b"J" + json.dumps(m).encode() for m in (
                dict(do="open", folder=folder + "/s", mode="Whisper"), dict(do="nonsense"))]
            data = b"".join(struct.pack("<I", len(m) - 1) + m for m in messages)
            done = subprocess.run([sys.executable, "-I", "-B", str(APP / "worker.py"), "serve"],
                                  input=data, capture_output=True, timeout=60)
            events = [json.loads(line) for line in done.stdout.splitlines()]
            self.assertEqual([e["event"] for e in events], ["session", "error"], done.stderr)
            self.assertEqual(events[0]["line"], 0)
            self.assertEqual(done.returncode, 0)


if __name__ == "__main__":
    unittest.main()
