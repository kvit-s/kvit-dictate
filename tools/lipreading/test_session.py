# Copyright 2026 Kvit
# Licensed under the Apache License, Version 2.0. See LICENSE-APACHE.
"""Run with the research Python environment. No camera or microphone is opened."""
import json
from pathlib import Path
import queue
import tempfile
import time
import tkinter as tk
import unittest
from unittest.mock import patch

import numpy as np

import camera
import experiment as exp
import session


class FolderTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name)
        self.pixels = np.zeros((10, 96, 96), dtype=np.uint8)

    def test_plan_and_resume(self):
        self.assertEqual(exp.open_session(self.path, "Whisper"), 0)
        self.assertEqual(len(exp.TRAIN), 60)
        self.assertEqual(len(exp.TEST), 20)
        self.assertFalse(set(exp.TRAIN) & exp.TEST)
        exp.save(self.path, 0, self.pixels, self.pixels)
        self.assertEqual(exp.open_session(self.path, "Whisper"), 1)
        with self.assertRaises(ValueError):
            exp.open_session(self.path, "Read aloud")
        with self.assertRaises(ValueError):
            exp.run(self.path)
        with patch.object(exp, "LINES", [exp.LINES[1]] + exp.LINES[1:]):
            with self.assertRaises(ValueError):
                exp.plan("Whisper")

    def test_before_after_separation(self):
        exp.open_session(self.path, "Read aloud")
        for i in range(80):
            exp.save(self.path, i, self.pixels+i, self.pixels+i)
        calls = []

        def predict(mouth, face):
            i = int(face[0, 0, 0])
            self.assertIn(i, exp.TEST)
            self.assertTrue(np.array_equal(mouth, face))
            calls.append(i)
            return exp.LINES[i] if len(calls) > 20 else ""

        def train(records):
            self.assertEqual(calls, sorted(exp.TEST))
            self.assertEqual([int(face[0, 0, 0]) for _, face, _ in records], list(exp.TRAIN))
            self.assertEqual([ref for _, _, ref in records],
                             [exp.normalise_text(exp.LINES[i]) for i in exp.TRAIN])

        results = exp.compare(self.path, predict, train, lambda _: None)
        self.assertEqual(calls, sorted(exp.TEST)*2)
        score = results["score"]
        self.assertEqual(score["exact_after"], 20)
        self.assertEqual(score["exact_before"], 0)
        self.assertEqual(score["words"], score["before"])
        self.assertEqual(score["interval"], [100., 100.])
        exp.write_json(self.path/"results.json", results)
        self.assertEqual(exp.run(self.path), results)
        with self.assertRaises(ValueError):
            exp.save(self.path, 0, self.pixels, self.pixels)

    def test_reject_bad_takes(self):
        with self.assertRaisesRegex(ValueError, "short"):
            camera.prepare([(0, None, None)])
        with self.assertRaisesRegex(ValueError, "out of view"):
            camera.prepare([(k/30, None, None) for k in range(40)])
        with self.assertRaisesRegex(ValueError, "slowed"):
            camera.prepare([(k/15, None, True) for k in range(40)])
        self.assertEqual(camera.advice(30, 86, 80), "Ready")
        self.assertNotEqual(camera.advice(30, 0, 0), "Ready")

    def test_camera_requests_mjpeg_after_size_and_rate(self):
        cv = camera.cv2
        with patch("camera.cv2.VideoCapture") as capture:
            device = type("Device", (), {"index": 2})()
            camera.start_device(device)
            capture.assert_called_once_with(2, cv.CAP_DSHOW)
            settings = [call.args for call in capture.return_value.set.call_args_list]
            self.assertEqual(settings[-1], (cv.CAP_PROP_FOURCC, cv.VideoWriter_fourcc(*"MJPG")))
            self.assertIn((cv.CAP_PROP_FRAME_WIDTH, 1280), settings)
            self.assertIn((cv.CAP_PROP_FRAME_HEIGHT, 720), settings)
            self.assertIn((cv.CAP_PROP_FPS, 30), settings)

    def test_frame_buffer(self):
        # Read from a fake device, with real command ordering, pre-roll and post-roll.
        events = queue.SimpleQueue()
        worker = camera.Camera(self.path, events)
        gray = np.zeros((60, 80, 3), dtype=np.uint8)

        class Stream:
            count = 0
            def read(self):
                self.count += 1
                if self.count == 10:
                    worker.commands.put(("start", 0))
                if self.count == 46:
                    worker.commands.put(("finish", 0))
                if self.count == 60:
                    worker.stopping.set()
                return True, gray

            def track(self, *_):
                return None, None

        stream = Stream()
        with patch("camera.time.monotonic", side_effect=lambda: stream.count/30), \
                patch("camera.prepare", return_value=(self.pixels, self.pixels, {})) as prep:
            worker.capture(stream, stream)
        self.assertEqual(events.get_nowait(), ("saved", 0))
        frames = prep.call_args.args[0]
        self.assertLess(frames[0][0], 10/30)
        self.assertGreaterEqual(frames[-1][0], 46/30+.2)

    def test_controls(self):
        root = tk.Tk()
        root.withdraw()
        self.addCleanup(root.destroy)
        window = session.Session(root, self.path)
        with patch("session.Camera") as fake:
            cam = fake.return_value
            cam.preview = None
            window.action()
            self.assertEqual(str(window.primary["state"]), "disabled")
            window.show_frame((time.monotonic(), np.zeros((234, 416, 3), np.uint8), 30, 90, 85))
            window.press(None)
            window.press(None)
            self.assertEqual(window.state, "recording")
            window.release(None)
            window.discard()
            cam.commands.put.assert_called_with(("discard", 0))
            window.events.put(("again", "Try again."))
            window.tick()
            self.assertEqual(window.i, 0)
            window.events.put(("saved", 0))
            window.tick()
            self.assertEqual(window.i, 1)
            window.redo()
            self.assertEqual(window.i, 0)
            window.pause()
            cam.stopping.set.assert_called_once()
            window.events.put(("closed", None))
            window.tick()
            self.assertIsNone(window.camera)
            self.assertEqual(window.state, "intro")
            plan = json.loads((self.path / "plan.json").read_text())
            self.assertEqual(plan["mode"], "Read aloud")


if __name__ == "__main__":
    unittest.main()
