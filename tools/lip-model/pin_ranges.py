# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Write src/lip_model_ranges.inc: which bytes of the lip reading model's checkpoint the app downloads.

    python -I tools/lip-model/pin_ranges.py WORK_FOLDER src/lip_model_ranges.inc

The authors publish one 4.8 GB PyTorch file, and about a third of it is the model. The rest is what
their training needed. A PyTorch file is a zip whose entries are stored uncompressed, so this reads
the zip's directory, finds the entries the model uses, and downloads only those, with neighbours
joined into requests of at most 32 MB. Each request becomes one line: offset, length, SHA-256.

Run it only to move to another version of the model. WORK_FOLDER receives `checkpoint.part`, a file
of the full length with only those bytes in it, which `worker.py convert` can read.
"""
import binascii
import hashlib
import io
import os
import pickletools
import sys
import time
import urllib.request
import zipfile

REVISION = "4274a85d71186eda7ac425e13e0de27596b3265a"
URL = ("https://huggingface.co/Anony94/FLARE-checkpoints/resolve/" + REVISION +
       "/exp_22_2_large/finetuned/checkpoints/checkpoint_last.pt")
MOST = 32 << 20
GAP = 1 << 16


def fetch(a, b):
    for attempt in range(5):
        try:
            request = urllib.request.Request(URL, headers={"Range": f"bytes={a}-{b - 1}"})
            with urllib.request.urlopen(request, timeout=120) as reply:
                data, total = reply.read(), int(reply.headers["Content-Range"].split("/")[1])
            if len(data) == b - a:
                return data, total
        except OSError as problem:
            print("retrying", problem)
        time.sleep(2 ** attempt)
    raise OSError("the download stopped short")


class Remote(io.RawIOBase):
    """The remote file, read in place. Only the zip's directory and its pickle go through here."""

    def __init__(self):
        self.at, self.size = 0, fetch(0, 1)[1]

    def seekable(self):
        return True

    def readable(self):
        return True

    def tell(self):
        return self.at

    def seek(self, offset, whence=0):
        self.at = offset + (0, self.at, self.size)[whence]
        return self.at

    def readinto(self, buffer):
        n = min(len(buffer), self.size - self.at)
        if n > 0:
            buffer[:n] = fetch(self.at, self.at + n)[0]
            self.at += n
        return max(n, 0)


def main(work, table):
    remote = Remote()
    archive = zipfile.ZipFile(io.BufferedReader(remote, 1 << 16))
    entries = {e.filename: e for e in archive.infolist()}
    pickle = next(n for n in entries if n.endswith("/data.pkl"))
    root = pickle[:-len("data.pkl")]
    needed = {pickle}
    # The pickle names the model's tensors first. Everything after this key is optimiser state.
    for _, argument, _ in pickletools.genops(archive.read(pickle)):
        if argument == "last_optimizer_state":
            break
        if isinstance(argument, str) and argument.isdigit():
            needed.add(f"{root}data/{argument}")
    needed |= {n for n, e in entries.items() if e.file_size < GAP}
    # An entry ends where the next one starts, and the last one where the directory starts.
    starts = sorted(e.header_offset for e in entries.values()) + [archive.start_dir]
    after = dict(zip(starts, starts[1:]))
    spans = sorted((entries[n].header_offset, after[entries[n].header_offset]) for n in needed & entries.keys())
    spans.append((archive.start_dir, remote.size))
    joined = []
    for a, b in spans:
        if joined and a - joined[-1][1] < GAP and b - joined[-1][0] <= MOST:
            joined[-1][1] = b
            continue
        while b - a > MOST:
            joined.append([a, a + MOST])
            a += MOST
        joined.append([a, b])
    lines = []
    with open(os.path.join(work, "checkpoint.part"), "wb") as out:
        out.truncate(remote.size)
        for a, b in joined:
            data = fetch(a, b)[0]
            out.seek(a)
            out.write(data)
            lines.append('    {%dull, %du, "%s"},\n' % (a, b - a, hashlib.sha256(data).hexdigest()))
            print(f"{len(lines)}/{len(joined)}", flush=True)
    with zipfile.ZipFile(os.path.join(work, "checkpoint.part")) as local:
        for name in needed & entries.keys():
            if binascii.crc32(local.read(name)) != entries[name].CRC:
                raise ValueError(name + " arrived damaged")
    with open(table, "w", encoding="utf-8", newline="\n") as out:
        out.write("// Written by tools/lip-model/pin_ranges.py. Do not edit by hand.\n"
                  "// Offset, length and SHA-256 of each part of the checkpoint the app downloads.\n"
                  f"// Revision {REVISION}, {sum(b - a for a, b in joined)} of {remote.size} bytes.\n")
        out.writelines(lines)


if __name__ == "__main__":
    main(*sys.argv[1:])
