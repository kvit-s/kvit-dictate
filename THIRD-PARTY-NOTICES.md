# Third-party notices

Kvit Dictate's own code is under the licences named in [`README.md`](README.md#licensing). This file
lists what other people wrote.

## In the installer

| Part | Where | Licence |
|---|---|---|
| onnxruntime-genai and onnxruntime, by Microsoft | `nemotron\` | MIT. Their licence and notice files are in the same folder. |
| Visual C++ runtime libraries, by Microsoft | `nemotron\` | Microsoft Visual Studio redistributable terms |
| Part of Hush, by Sam Siavoshian and others, which is built on Chaplin by Amanvir Parhar | `lips\hush`, and `third_party/hush` in the source | MIT, in `lips\LICENSE` |
| `20words_mean_face.npy`, the positions of an average face. It is also in the published code of Auto-AVSR (Apache-2.0). | `lips\pipelines` | as Hush |

The Hush files are unchanged copies from
[commit 0b6487d](https://github.com/sam-siavoshian/hush/tree/0b6487db3a4559404b1e36639d6e3e2e7c5af7cf).

## Downloaded when you ask for the speech model

| Part | From | Licence |
|---|---|---|
| Nemotron speech model, by NVIDIA | Microsoft's model catalog | See `LICENSE` and `NOTICES` in the downloaded model folder. |

The model folder is `%LOCALAPPDATA%\kvit-dictate\models\nemotron-speech-streaming-en-0.6b-v3`.

## Downloaded when you ask for lip reading

Kvit Dictate doesn't contain these files or offer copies of them. Your PC gets each from the page of
the people who publish it. The licence files of the Python packages are in
`%LOCALAPPDATA%\kvit-dictate\lips\runtime\Lib\site-packages` afterwards.

| Part | Version | From | Licence |
|---|---|---|---|
| FLARE Large | revision `4274a85` | [huggingface.co/Anony94/FLARE-checkpoints](https://huggingface.co/Anony94/FLARE-checkpoints) | marked MIT, with open questions, see below |
| Python, embeddable package | 3.12.10 | python.org | PSF License |
| PyTorch | 2.8.0 | pypi.org | BSD-3-Clause |
| NumPy | 1.26.4 | pypi.org | BSD-3-Clause |
| MediaPipe | 0.10.21 | pypi.org | Apache-2.0 |
| MediaPipe Face Landmarker model | float16, 1 | storage.googleapis.com | Apache-2.0 |
| OpenCV for Python, headless | 4.11.0.86 | pypi.org | Apache-2.0 |
| SentencePiece | 0.2.0 | pypi.org | Apache-2.0 |
| Protocol Buffers | 4.25.9 | pypi.org | BSD-3-Clause |
| Abseil for Python | 2.5.1 | pypi.org | Apache-2.0 |
| attrs | 26.1.0 | pypi.org | MIT |
| FlatBuffers | 26.12.11 | pypi.org | Apache-2.0 |
| typing_extensions | 4.16.0 | pypi.org | PSF-2.0 |
| SymPy | 1.14.0 | pypi.org | BSD |
| mpmath | 1.3.0 | pypi.org | BSD |

**FLARE Large.** The revision that Kvit Dictate downloads is marked MIT. An
[earlier one](https://huggingface.co/Anony94/FLARE-checkpoints/blob/6187ad650dc1786a8efc8b6bfbee37bbf62c4b2e/README.md)
with the same model file was marked CC BY-NC 4.0, which forbids commercial use. Part of the video the
model learned from is available for non-commercial use only. Whether that limits the use of the model
is not settled, and this file is not legal advice.
