# Guided lip reading

The app has this session built in, under **Settings → Lip reading → Fine-tune on
my lips…**, and needs none of the setup below. See
[Dictating by lip reading](../../docs/lip-reading.md). This tool is the version
for experiments, where you can change the recipe and choose the folder.

This separate Windows tool measures whether personal training helps FLARE read
new sentences from a webcam. It uses the camera selected in Kvit Dictate and
leaves ordinary dictation unchanged. It doesn't open a microphone or send
images to a server. It does save identifiable face images on disk.

## Setup

Use Python 3.12 with Tk on Windows. The tested environment uses a local
[Hush checkout](https://github.com/sam-siavoshian/hush/tree/0b6487db3a4559404b1e36639d6e3e2e7c5af7cf)
in `build-hush-research` at the project root. To use another location, set
`HUSH_DIR` to that directory. Install the following packages in its own
virtual environment. A CPU build of PyTorch suffices.

```powershell
python -m pip install torch==2.8.0 numpy==1.26.4 opencv-contrib-python==4.11.0.86 mediapipe==0.10.21 pillow==13.0.0 cv2-enumerate-cameras==1.4.0 sentencepiece==0.2.3
```

In the Hush directory, follow its [setup script](https://github.com/sam-siavoshian/hush/blob/0b6487db3a4559404b1e36639d6e3e2e7c5af7cf/setup_hush.sh)
for `models/face_landmarker.task`. Run `python -m hush.flare_get large --to models/flare`
there to fetch and verify FLARE Large. Both files must be present before
recording. The model files are separate from the Kvit installer.

From the Kvit project root, use the same Python environment for these commands.

```powershell
python -m unittest discover -s tools/lipreading
python tools/lipreading/session.py --folder bench/corpus/lipreading/session-01
```

## Session

Start with **Read aloud** for a controlled trial. Use **Whisper** or
**Mouth silently** in a separate folder to study either delivery. Put the
prompt close to the camera and face a steady light. Once the preview opens,
look for **Good view**. The width and contrast suggestions are approximate.
The app requests 720p at 30 fps. For compatible USB cameras it temporarily
disables slower automatic exposures, as in the main recorder.

Tap Space before reading each line and again after finishing. Esc discards
the current line. Backspace repeats the previous one. If a word comes out
wrong, repeat the line. The prompt is the reference and the tool cannot
check what was actually said. Pause closes the camera. Use the same folder
to resume after closing the window.

The tool keeps a short buffer around each take, requires a second of footage
and limits takes to 15 seconds. It asks for a retry below 23 fps, with a gap
over 200 ms, or if it tracks the face in less than 95% of frames. The preview
shows measured delivery speed. Lighting and frame rate can vary during a take.

## Comparison

Select **Train and compare** to run on the CPU. The tool uses every fourth
sentence for evaluation, giving 20 test sentences across the session. FLARE
reads these clips before training. Hush then adjusts FLARE's visual input
layers, projections and normalization parameters for five passes over the
other 60 clips, with a peak learning rate of 0.0001. The decoder stays fixed.
Both runs use face and mouth inputs and keep up to 20 candidate readings at
each decoding step. The decoder never receives the prompts.

The results compare word errors and exact sentences on the same test clips.
A positive improvement in percentage points means fewer errors after training.
The interval in the results covers the middle 95% of 5,000 paired resamples
of the 20 sentences. It reflects variation across those sentences only.
If it includes zero, the direction is uncertain. Reusing these prompts after
changing the training recipe can bias the comparison. A promising result
still needs confirmation on fresh notes in the intended speaking style.

Keep the folder private. Its files remain until you remove them.

| File | Contents |
|---|---|
| `plan.json` | Fixed prompts, mode, zero-based test indices and training settings. |
| `take-01.npz` through `take-80.npz` | Aligned 96 × 96 grayscale face and mouth images at 25 fps, plus recording statistics. |
| `personal.pt` | Parameters updated by training. The base model stays intact. |
| `results.json` | Scores and both readings of every test sentence. |

If interrupted, run the session again with the same folder. Training restarts
from the original weights. To run without the window after recording all 80
sentences, use `python tools/lipreading/experiment.py bench/corpus/lipreading/session-01`.
