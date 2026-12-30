# Dictating by lip reading

Kvit Dictate can read lips from a webcam instead of listening to a microphone. Everything after
that is the same: the text appears in the pill, you correct it there, and Enter types it. Voice and
lip reading have a hotkey each. A dictation uses one of them, not both.

Lip reading is less accurate than speech recognition. Expect to correct words, and more of them
when you make no sound. [Accuracy](#accuracy) has the numbers.

## Setup

1. Open **Settings → Lip reading** and press **Download lip reading**. The button
   becomes a progress bar. Click the bar to cancel and press Download again to resume.
   Dictate checks the reader and both models before the button changes to **Delete download…**.
2. Choose the webcam on the same page.
3. Press **OK**.

The first download is about 1.77 GB. If you already have the two models, you need
only the reader (about 113 MB). After upgrading from a version that used Python,
press **Download lip reading** once to enable the shortcut again. Dictate keeps
your recordings and fine-tuned models. Later app updates reuse the reader while
its source and libraries are unchanged.

During a per-user upgrade the installer offers to remove Dictate's private Python
installation. Clear the checkbox to keep it. Silent updates remove that copy after
installation succeeds. Neither option changes a system installation of Python.

The hotkey is **Win+J**, or **Win+Y** if you use Win+J for voice. You can choose another one under
**Hotkey for lip reading** on the first page of Settings. Until lip reading is downloaded and has a
webcam, the app leaves that key alone. The tray icon's menu starts either kind of dictation too.

The model stays in memory so that lip reading starts at once. If you clear
**Keep the model loaded, so that it starts at once** on the Lip reading page, the app loads the model
when you press the hotkey and frees the memory
after ten minutes without lip reading.

## Dictation

Press **Win+J**. The webcam opens, the microphone stays closed, and the pill shows a camera sign.
Say a sentence, with or without sound, and rest your lips. The text appears in the pill.

**By default, a sentence ends after one second of still lips.** Open **Settings → Lip reading**.
Under **A pause this long ends a sentence**, choose 0.5, 0.8, 1, 1.5, 2 or 3 seconds. Choose a
shorter pause to see the text sooner or a longer one if Dictate splits a sentence while you think.
The pause under **Advanced settings → Voice dictation** applies only to the microphone.

The camera stays open for the next sentence. **Watching your lips •** means a sentence is in
progress, including the pause at the end. **Reading…** means Dictate is finishing the text.
When **Watching your lips** appears without a dot, Dictate is waiting for movement.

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

## Pause timings

If the text takes a long time to appear, **Settings → Advanced settings → Keep a diagnostic log
for bug reports** lets you see where the wait occurred. In the **Logs** folder shown on that page,
open `kvit-dictate.log` and look for lines marked `lips:`.

Each time the camera opens, `pause_ms` gives the selected pause in milliseconds. For each sentence,
`start_ms` and `last_motion_ms` give the first and last detected movement since the first camera
frame. `still_ms` is the time since the last movement when Dictate ended or discarded the sentence.
After the sentence ends, `after_end_ms` measures the wait until the reader returns text or an empty
result. If you close the camera before Dictate detects movement, the log says so.

These entries omit words and pictures. Other entries can include window titles and service
addresses. Review the log before sharing it.

## Fine-tuning on your lips

The model works for anybody, but it makes fewer mistakes after it has seen how you move your lips.
Press **Fine-tune** on the Lip reading page. A window shows 80 short sentences and
records you saying them, in about ten minutes. You can pause, close the window and go on another
day. The model then learns from 60 of the sentences on this PC's processor. It never learns from the
other 20. It reads them before and after, and the window ends with both numbers of wrong words.

Choose the way you will really dictate: **Read aloud**, **Whisper** or **Mouth silently**. Lips move
differently in each, so a model that learned from one is not measured for another.

Allow about 6.5 GB of free memory for training. The window estimates the remaining time
once the first few sentences have been processed.

Under **Fine-tuning**, Settings shows the word error rate before and after fine-tuning on the
same test sentences. It lists the number of sentences and words used for training separately.
By default, dictation uses the newest finished model. To keep using a particular model, choose
its date and time under **Use fine-tuned model** and press **OK**. The error rates and training
counts follow your selection. Training or importing another model leaves your choice in place.

Choose **Always use the newest** to switch automatically as you finish new sessions. Clear
**Use fine-tuned model** to return to the original model without losing your choice. If your
chosen session is missing, Settings shows a warning and dictation uses the original model.

### Session backups

You can use a personal model trained by an earlier version of Dictate. To open a
newly trained model on another PC, use a version with the C++ lip reader there too.

Choose **Export fine-tuned model…** and select a destination folder. Under **Fine-tuning session**,
choose a date and time. The newest finished session is selected by default. Exporting an older
session leaves the model you use for dictation unchanged.

Each backup includes the model, sentence list and results. Leave **Include face and mouth
recordings** unchecked to omit the pictures. The model still works without them. If you want
a copy of the recordings too, check the box and choose a private destination.

Press **Export** to save the backup in a dated subfolder. If the subfolder already exists,
choose another destination. Save backups outside the app's lip reading folders.

To restore a backup, choose **Import fine-tuned model…** and select the subfolder containing
`plan.json`. The app copies the model, results and any recordings, leaving the backup intact.
You can also import a finished session from another PC or from `tools/lipreading`.

### Deleting sessions

Choose **Delete fine-tuning sessions…**. The menu marks the model selected for dictation as
**(current model)**. If you use the original model, none of the sessions has this label.
Pick a date and time, then confirm to remove the session's recordings, results and model.
You can also delete an unfinished session. To remove
every session, choose **All fine-tuning sessions…**. You keep the download, exported copies
and saved dictations.

If you delete the model you selected by date, dictation returns to the original model.
If you chose **Always use the newest**, dictation uses the newest finished session left on
this PC, or the original model if none remain.

## Privacy

- The camera is open only between the hotkey and Enter or Esc, and during a fine-tuning session.
- While you dictate, the pictures are only in memory, unless you turn on
  [saving them](#saving-dictations). Saving voice dictations doesn't turn that on.
- Fine-tuning saves 96 × 96 grey pictures of your face and mouth. Your face can be recognized
  in them. The app keeps them in `%LOCALAPPDATA%\kvit-dictate\lips\sessions` until you delete
  them. If you include recordings in a backup, delete the exported copy separately.
- Kvit Dictate processes lip reading on this PC. If you export recordings to a shared or synced
  folder, anyone with access to that folder may see them.

## Saving dictations

Under **Settings → Advanced settings → Lip reading recordings**, choose **Off** (the default),
**Lips only** (about 14 MB per minute of speech) or **Lips and full face** (about 28 MB per minute).
Both recording options save text. Dictate still uses both views to read your lips in all three modes.
The choice doesn't affect voice recordings or guided fine-tuning.

When you save a lip reading dictation, Dictate creates a session folder under **Recordings**.

| File | Contents |
|---|---|
| `events.jsonl` | When and into which app you dictated, the model's text of each sentence, and in the last line, under `delivered`, the whole text as you corrected it. |
| `sentence-01.npz`, … | Each file contains 25 gray pictures per second, 96 × 96 pixels each, of the mouth (`lip`). **Lips and full face** adds a second set for the face (`face`). The number matches the sentence in `events.jsonl`. |

Voice and lip reading recordings share the **Recording limit** in **Advanced settings**,
initially 8 GiB. If they exceed the limit, Dictate removes the oldest sessions of either kind
first when you next record.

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

Settings downloads the reader and two models. Dictate checks the size and SHA-256 of the reader ZIP, the face model
and each downloaded part of FLARE Large. See `src/lip_setup.cpp` and `src/lip_model_ranges.inc`.

| Part | From | Licence |
|---|---|---|
| FLARE Large, the lip reading model | [its authors' page](https://huggingface.co/Anony94/FLARE-checkpoints) | see below |
| The model that finds a face | Google's MediaPipe storage | Apache-2.0 |

The [C++ lip reader](../tools/lip-reader/README.md) and its libraries come from
the matching GitHub release. Voice dictation doesn't download them.
It runs FLARE on the CPU through LibTorch. See [third-party notices](../THIRD-PARTY-NOTICES.md).

**The model's licence is not entirely clear.** Its authors' page says MIT since December 2026. An
earlier release with the same file said CC BY-NC 4.0, which forbids commercial use, and part of the
video it learned from is available for non-commercial use only. The app doesn't contain the model or
offer a copy. Your PC downloads it from the authors. Before using lip reading in a business, check
the terms yourself.

## How it works

Dictate opens the camera and sends pictures through a pipe to `lips\reader\kvit-lips.exe`.
The helper runs locally without Python. It finds 68 points on the face and cuts out
the mouth and the face. It doesn't open the camera, microphone or a network connection.

To measure movement, the worker compares the opening and shape of the mouth using groups of
points along both lips and at the corners. At 60 frames per second, it averages pairs of frames
so the same lip movement covers about the same distance between measurements as at 30 frames
per second. It smooths the last four measurements to reduce the chance that small tracking
errors will restart the pause. The worker still uses the original points and camera timestamps
to cut the pictures for the model.

When the lips start moving, a sentence begins. When the lips have been still for the selected
pause, the helper reads the completed sentence while continuing to track movement.

The app then treats the text like the text of the voice recognizer. `src/lip_reader.h` answers the
same messages that `kvit-asrd.exe` sends for voice, but inside the app: [`protocol.md`](protocol.md)
describes a connection for sound and has no place for pictures.

Files under `%LOCALAPPDATA%\kvit-dictate\lips`:

| Folder | Contents | Removed by |
|---|---|---|
| `model` | The face and lip reading models. On NTFS the two files use about 1.66 GB. Windows can show a larger file size because the unused parts of FLARE stay empty. | **Delete download…** |
| `reader` | The optional reader, its libraries and licences (about 359 MB). | **Delete download…** |
| `runtime` | A private copy of Python from earlier versions. Dictate no longer uses it. | The installer or updater. |
| `parts` | A download that isn't complete. | Finishing the download. |
| `sessions` | Each fine-tuning folder contains the sentences, pictures, model updates (69 MB) and results. | **Delete fine-tuning sessions…** |

## Earlier measurements

These measurements used the earlier Python helper on a 20-core Intel processor
with a Debug build and saved clips in place of a live camera. Timings and memory
use can differ with the C++ helper.

| What | Result |
|---|---|
| From the end of a sentence to its text, 80 sentences in real time | median 0.6 s, slowest 1.3 s. The one-second pause comes before that. |
| Sentences found | 80 of 80, none split or lost |
| Memory while reading | 2.2 GB, 2.6 GB at the peak |
| Fine-tuning on 60 sentences, with the test before and after | 10 minutes with nothing else running, 26 minutes beside heavy work, up to 6.4 GB of memory |

`kd_lip_check` in `tools/lip-check` repeats these with a video file in place of the camera.

## Limits

- English only.
- One face at a time.
- Punctuation is a full stop at the end. Of the names, only days, months and "English" get a capital.
- It doesn't combine sound and picture. [`webcam-dictation.md`](webcam-dictation.md) discusses that.
