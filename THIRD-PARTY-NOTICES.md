# Third-party notices

Kvit Dictate's own code is under the licences named in [`README.md`](README.md#licensing). This file
lists what other people wrote.

## In the installer

| Part | Where | Licence |
|---|---|---|
| onnxruntime-genai and onnxruntime, by Microsoft | `nemotron\` | MIT. Their licence and notice files are in the same folder. |
| Visual C++ runtime libraries, by Microsoft | `nemotron\` | Microsoft Visual Studio redistributable terms |

## Optional lip reader

Dictate downloads the reader from the matching GitHub release into
`%LOCALAPPDATA%\kvit-dictate\lips\reader`. The licence files are in that folder.

| Part | Where | Licence |
|---|---|---|
| Visual C++ runtime libraries, by Microsoft | Reader folder | Microsoft Visual Studio redistributable terms |
| LibTorch 2.8.0 CPU and its dependencies | Reader folder | BSD-3-Clause and the notices in `LibTorch-LICENSE.txt` |
| OpenCV 4.11.0 | `opencv_world4110.dll` | Apache-2.0, in `OpenCV-LICENSE.txt` |
| MediaPipe 0.10.32 | `libmediapipe.dll` | Apache-2.0, in `MediaPipe-LICENSE.txt` |
| miniz 3.0.2 | compiled into `kvit-lips.exe` | MIT, in `miniz-LICENSE.txt` |
| FLARE implementation and alignment reference from Hush, by Sam Siavoshian and others, based on Chaplin by Amanvir Parhar | adapted in `tools/lip-reader` | MIT, in `Hush-LICENSE.txt` |

The C++ implementation follows [Hush at commit 0b6487d](https://github.com/sam-siavoshian/hush/tree/0b6487db3a4559404b1e36639d6e3e2e7c5af7cf).
It uses eight positions from `20words_mean_face.npy` to align the mouth.
Auto-AVSR also publishes this reference face under Apache-2.0.

## Downloaded when you ask for the speech model

| Part | From | Licence |
|---|---|---|
| Nemotron speech model, by NVIDIA | Microsoft's model catalog | See `LICENSE` and `NOTICES` in the downloaded model folder. |

The model folder is `%LOCALAPPDATA%\kvit-dictate\models\nemotron-speech-streaming-en-0.6b-v3`.

## Downloaded when you ask for lip reading

Kvit Dictate doesn't contain these files or offer copies of them. Your PC gets each from the page of
the people who publish it.

| Part | Version | From | Licence |
|---|---|---|---|
| FLARE Large | revision `4274a85` | [huggingface.co/Anony94/FLARE-checkpoints](https://huggingface.co/Anony94/FLARE-checkpoints) | marked MIT, with open questions, see below |
| MediaPipe Face Landmarker model | float16, 1 | storage.googleapis.com | Apache-2.0 |

**FLARE Large.** The revision that Kvit Dictate downloads is marked MIT. An
[earlier one](https://huggingface.co/Anony94/FLARE-checkpoints/blob/6187ad650dc1786a8efc8b6bfbee37bbf62c4b2e/README.md)
with the same model file was marked CC BY-NC 4.0, which forbids commercial use. Part of the video the
model learned from is available for non-commercial use only. Whether that limits the use of the model
is not settled, and this file is not legal advice.
