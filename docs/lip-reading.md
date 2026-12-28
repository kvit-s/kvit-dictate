# Dictating by lip reading

Kvit Dictate can read lips from a webcam instead of listening to a microphone. Everything after
that is the same: the text appears in the pill, you correct it there, and Enter types it. Voice and
lip reading have a hotkey each. A dictation uses one of them, not both.

Lip reading is less accurate than speech recognition. Expect to correct words, and more of them
when you make no sound. [Accuracy](#accuracy) has the numbers.

## Setup

1. Open **Settings → Lip reading** and press **Download lip reading (2025 MB)**. The page shows the
   progress. You can cancel, and the next press goes on from there. Afterwards it takes 1.5 GB on
   the disk. You don't need Python or any other program.
2. Choose the webcam on the same page.
3. Press **OK**.

The hotkey is **Win+J**, or **Win+Y** if you use Win+J for voice. You can choose another one under
**Hotkey for lip reading** on the first page of Settings. Until lip reading is downloaded and has a
webcam, the app leaves that key alone. The tray icon's menu starts either kind of dictation too.

The model stays in memory, so that lip reading starts at once. That takes about 2.2 GB. If you clear
**Keep the model loaded, so that it starts at once** on the Lip reading page, the app loads the model
when you press the hotkey, which takes about 6 seconds on a fast desktop PC, and frees the memory
after ten minutes without lip reading.

## Dictation

Press **Win+J**. The webcam opens, the microphone stays closed, and the pill shows a camera sign.
Say a sentence, with or without sound, and rest your lips. The text appears in the pill.

**A sentence ends when your lips have been still for one second.** There is no sound to detect a
pause from, so the app measures how far the lips move in the picture. If you set *A pause this long
ends a sentence* in Advanced settings to more than a second, lip reading uses that time as well.
The model needs the whole sentence, so words can't appear while you are still speaking.

| Key | Effect |
|---|---|
| **Enter** | Types the text. If the last sentence isn't read yet, the first Enter closes the camera and shows its text, and the second Enter types it. |
| **Esc** | Closes the camera and throws the text away. |
| An arrow key, Backspace or a click in the pill | Closes the camera, so that you can correct the text. |
| **Win+J** while correcting | Opens the camera again. New sentences go at the end. |
| The hotkey for voice | Nothing, except that the pill says to finish this dictation first. |

The pill also says what is wrong with the picture: your face is out of view, the camera is slow, you
are too far away, or it is too dark around your mouth. If your face was out of view for much of a
sentence, the app drops that sentence and says so.

## Fine-tuning on your lips

The model works for anybody, but it makes fewer mistakes after it has seen how you move your lips.
Press **Fine-tune on my lips…** on the Lip reading page. A window shows 80 short sentences and
records you saying them, in about ten minutes. You can pause, close the window and go on another
day. The model then learns from 60 of the sentences on this PC's processor. It never learns from the
other 20. It reads them before and after, and the window ends with both numbers of wrong words.

Choose the way you will really dictate: **Read aloud**, **Whisper** or **Mouth silently**. Lips move
differently in each, so a model that learned from one is not measured for another.

Fine-tuning took 10 minutes on a 20-core Intel desktop processor and used up to 6.4 GB of memory.
Expect longer on a laptop, or when other programs keep the processor busy.

Dictation uses your newest fine-tuned model. To go back to the original one, clear **Use the model
fine-tuned on my lips**. To do the session again, press **Fine-tune on my lips…** again: the old
model stays in use until the new one is ready. **Delete my recordings and models…** removes
everything that fine-tuning saved.

If you have a session in another folder, for example from another PC or from `tools/lipreading`, press
**Import a session from a folder…** and choose that folder. The app copies its pictures, its results
and its fine-tuned model, and leaves the folder as it is. The session has to be finished.

## Privacy

- The camera is open only between the hotkey and Enter or Esc, and during a fine-tuning session.
- While you dictate, the pictures are only in memory, unless you turn on
  [saving them](#saving-dictations). Saving voice dictations doesn't turn that on.
- A fine-tuning session does save pictures: grey ones of your face and mouth, 96 × 96 pixels each.
  Your face can be recognized in them. They are in
  `%LOCALAPPDATA%\kvit-dictate\lips\sessions` until you delete them.
- Nothing is sent anywhere. The download is the only network use, and it sends no information about
  you beyond what every download does.

## Saving dictations

Under **Settings → Advanced settings → Dictation recordings** are two boxes, both off at first. One
saves voice dictations. The other, **Save lip reading dictations: face pictures and text**, saves
each lip reading dictation in a folder of its own beside the voice ones:

| File | Contents |
|---|---|
| `events.jsonl` | When and into which app you dictated, the model's text of each sentence, and in the last line, under `delivered`, the whole text as you corrected it. |
| `sentence-01.npz`, … | The pictures of one sentence, as the model saw them: grey, 96 × 96 pixels, 25 a second, of the mouth (`lip`) and the face (`face`). The number is that of the sentence in `events.jsonl`. |

The files take 28 MB for each minute of speaking. They count towards the same 8 GB as the voice
recordings. When that is full, the app deletes the oldest dictations of either kind first.

Esc deletes the pictures and keeps the model's text, in the way that Esc keeps the sound of a voice
dictation. **Do not record this session** in the tray icon's menu deletes all of it. **Dictation
history** in the same menu lists these dictations and marks them as lip reading.

The pictures are meant for a later fine-tuning with the sentences you really dictate. The app can't
learn from them yet.

## Accuracy

Word errors count substituted, missing and extra words per 100 words. Lower is better.

| Test | Before fine-tuning | After |
|---|---:|---:|
| One person reading aloud with the microphone off, 20 test sentences (this project) | 16.3% | 7.5% |
| Another person mouthing silently, 28 test sentences ([Mindreader](https://github.com/cambaughn/mindreader/blob/main/docs/report.md)) | 64.7% | 36.3% |

Each row is one person, one camera and one kind of text. The same Mindreader report gives 25.5% aloud
against 72.2% silently for the original model. Poor light makes the result much worse.

## The parts

`src/lip_setup.cpp` lists every file with its size and SHA-256.

| Part | From | Licence |
|---|---|---|
| FLARE Large, the lip reading model | [its authors' page](https://huggingface.co/Anony94/FLARE-checkpoints) | see below |
| Python 3.12 for embedding, a private copy | python.org | PSF |
| PyTorch, MediaPipe, OpenCV, NumPy, SentencePiece and what they need | pypi.org | BSD, Apache-2.0, MIT, PSF |
| The model that finds a face | Google's MediaPipe storage | Apache-2.0 |

The code that runs FLARE is part of [Hush](https://github.com/sam-siavoshian/hush) (MIT) and comes
with the app, in `third_party/hush`. [`THIRD-PARTY-NOTICES.md`](../THIRD-PARTY-NOTICES.md) has the
full list.

**The model's licence is not entirely clear.** Its authors' page says MIT since December 2026. An
earlier release with the same file said CC BY-NC 4.0, which forbids commercial use, and part of the
video it learned from is available for non-commercial use only. The app doesn't contain the model or
offer a copy. Your PC downloads it from the authors. Before using lip reading in a business, check
the terms yourself.

## How it works

The app opens the camera and sends the pictures through a pipe to `lips\worker.py`, which runs in the
private Python. The worker opens no camera, no microphone and no network connection. For each
picture it finds 68 points of the face, cuts out the mouth and the face, and measures how open the
mouth is. When the lips start moving, a sentence begins. When they have been still for the pause, it
ends, and the model reads it. The model starts on the pictures while you are still speaking, so
after the pause only the last step is left.

The app then treats the text like the text of the voice recognizer. `src/lip_reader.h` answers the
same messages that `kvit-asrd.exe` sends for voice, but inside the app: [`protocol.md`](protocol.md)
describes a connection for sound and has no place for pictures.

Files under `%LOCALAPPDATA%\kvit-dictate\lips`:

| Folder | Contents | Removed by |
|---|---|---|
| `runtime`, `model` | The download, unpacked. | **Delete the download…** |
| `parts` | A download that isn't complete. | Finishing the download. |
| `sessions` | One folder for each fine-tuning session: the sentences, the small pictures, the learned part of the model (69 MB) and the results. | **Delete my recordings and models…** |

## Measurements

All on one desktop PC with a 20-core Intel processor and no graphics card in use, with a Debug build of the app
and saved clips in place of a live camera.

| What | Result |
|---|---|
| From the end of a sentence to its text, 80 sentences in real time | median 0.6 s, slowest 1.3 s. The one-second pause comes before that. |
| Sentences found | 80 of 80, none split or lost |
| Memory while reading | 2.2 GB, 2.6 GB at the peak |
| Download | 2025 MB, 1.5 GB on the disk afterwards, up to 3.3 GB while installing |
| Fine-tuning on 60 sentences, with the test before and after | 10 minutes with nothing else running, 26 minutes beside heavy work, up to 6.4 GB of memory |

`kd_lip_check` in `tools/lip-check` repeats these with a video file in place of the camera.

## Limits

- English only.
- One face at a time.
- Punctuation is a full stop at the end. Of the names, only days, months and "English" get a capital.
- It doesn't combine sound and picture. [`webcam-dictation.md`](webcam-dictation.md) discusses that.
