# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""The lip reading model on a thread of its own: FLARE Large, on the processor.

The model has three parts, and each takes about a third of the time. The first looks at the
pictures, a few neighbours at a time, so it runs while the person is still speaking. The other two
need the whole sentence. They start as soon as the lips have been still for a moment, and the
result is thrown away if the lips move again before the sentence counts as over.
"""
from collections import deque
import os
import threading
import time

import torch

from hush import flare_search, flare_train
from hush.flare import Flare

CHUNK = 16              # pictures per early run. Smaller ones cost more: each run repeats 4.
REACH = 2               # the first part of the model looks this many pictures to each side
BEAM = 20


def use_threads():
    # Two logical processors share one core on most PCs, and more threads than cores is slower.
    torch.set_num_threads(max(2, min(8, (os.cpu_count() or 4) // 2)))


class Model:
    def __init__(self, path, personal=None):
        self.flare = Flare.load(str(path))
        if personal:
            learned = torch.load(str(personal), map_location="cpu", weights_only=True)
            flare_train.check(self.flare, learned)
            flare_train.apply(self.flare, learned)
        self.net = flare_search.FlareNet(self.flare.decoder)

    @torch.no_grad()
    def look(self, crops, a, b):
        """The first part of the model, for pictures a to b of a clip."""
        x, y = max(0, a - REACH), min(len(crops), b + REACH)
        return self.flare.frontend(self.flare.normalize(crops[x:y]))[:, a - x:b - x]

    @torch.no_grad()
    def read(self, lips, faces):
        """(text, how sure the model is: the mean log-probability of a word piece)."""
        enc = self.flare.encode_features(lips, faces)
        found = flare_search.search(self.net, enc[0], BEAM, 1)
        return (self.flare.text(found[0][1]), found[0][0]) if found else ("", 0.0)

    def predict(self, lips, faces):
        n = len(lips)
        return self.read(self.look(lips, 0, n), self.look(faces, 0, n))[0]


class Work:
    """What the model has done so far on one sentence."""

    def __init__(self, sentence):
        self.sentence = sentence
        self.lips, self.faces, self.done = [], [], 0
        self.guess = None       # (until, text, score, seconds of video)


class Reader(threading.Thread):
    """Reads sentences in the order they were spoken. `tell(work, seconds)` gets each finished one."""

    def __init__(self, model, tell, failed):
        super().__init__(daemon=True, name="reader")
        self.model, self.tell, self.failed = model, tell, failed
        self.lock = threading.Condition()
        self.queue = deque()

    def add(self, sentence):
        with self.lock:
            self.queue.append(Work(sentence))

    def drop(self, sentence):
        with self.lock:
            self.queue = deque(w for w in self.queue if w.sentence is not sentence)
            self.lock.notify_all()

    def nudge(self):
        with self.lock:
            self.lock.notify_all()

    def clear(self):
        with self.lock:
            self.queue.clear()
            self.lock.notify_all()

    def wait_until_read(self, seconds=None):
        with self.lock:
            return self.lock.wait_for(lambda: not self.queue, seconds)

    def run(self):
        try:
            while True:
                with self.lock:
                    step = self._next()
                    while step is None:
                        self.lock.wait()
                        step = self._next()
                step()
        except Exception as problem:        # a dead reader would leave the app waiting for text
            self.failed(problem)

    def _next(self):
        """The next piece of work, or None. Holds the lock; the work itself does not."""
        if not self.queue:
            return None
        work = self.queue[0]
        s = work.sentence
        snapshot, over = s.snapshot, s.over
        if snapshot is not None:
            if work.guess is None or work.guess[0] != snapshot[0]:
                return lambda: self._read(work, snapshot)
            if over:
                return lambda: self._hand_out(work)
        elif len(s.crops.lips) - work.done >= CHUNK + REACH:
            a = max(0, work.done - REACH)
            crops = s.crops.lips[a:work.done + CHUNK + REACH], s.crops.faces[a:work.done + CHUNK + REACH]
            return lambda: self._look_ahead(work, crops, work.done - a)
        return None

    def _look_ahead(self, work, crops, skip):
        import numpy as np
        for kept, part in ((work.lips, crops[0]), (work.faces, crops[1])):
            kept.append(self.model.look(np.stack(part), skip, skip + CHUNK))
        work.done += CHUNK

    def _read(self, work, snapshot):
        until, lips, faces = snapshot
        n = len(lips)
        # Copies of the lists: these last pictures are only the last ones if the sentence ends here.
        looked = [torch.cat(kept + ([self.model.look(crops, work.done, n)] if n > work.done else []), 1)
                  for kept, crops in ((work.lips, lips), (work.faces, faces))]
        if work.sentence.snapshot is not snapshot:
            return                          # the lips moved on meanwhile
        text, score = self.model.read(*looked)
        work.guess = until, text, score, n / 25

    def _hand_out(self, work):
        with self.lock:
            if not self.queue or self.queue[0] is not work:
                return                      # thrown away meanwhile
        self.tell(work)
        with self.lock:
            if self.queue and self.queue[0] is work:
                self.queue.popleft()
            self.lock.notify_all()


def warm_up(model):
    """The first run of a model is slow, because PyTorch sets itself up. Do that before it matters."""
    import numpy as np
    blank = np.full((25, 96, 96), 110, np.uint8)
    begun = time.monotonic()
    model.predict(blank, blank)
    return time.monotonic() - begun
