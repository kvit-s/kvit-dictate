# C++ lip reading for webcams and saved clips

Dictate runs `kvit-lips.exe` for model checks, live lip reading, guided
recording and personal training. It uses FLARE Large on the CPU. The
Windows build and installation work without Python or a checkout of Hush.
For standalone use, run `kd_lip_camera.exe` on a webcam or a video file
and `kd_lip_reader.exe` on saved clips.

## Build

Run these commands in PowerShell at the repository root with Visual Studio 2022
(the C++ workload) and CMake 3.24 or newer. The first configure downloads the
Windows CPU build of [LibTorch](https://docs.pytorch.org/cppdocs/installing.html)
2.8.0 and [miniz](https://github.com/richgel999/miniz) 3.0.2. CMake checks both
downloads against the SHA-256 values in this folder's `CMakeLists.txt`.
For the camera, `camera.cmake` also downloads and verifies OpenCV 4.11,
MediaPipe 0.10.32 and Google's face tracking model. The native MediaPipe DLL
comes from Google's Windows Python package. CMake extracts the DLL and licence
without installing the package or running Python. For just the saved clip
reader, add `-DKD_LIP_CAMERA=OFF` to the first command.

```powershell
cmake -S tools/lip-reader -B build-lip-reader -G "Visual Studio 17 2022" -A x64
cmake --build build-lip-reader --config Release
ctest --test-dir build-lip-reader -C Release --output-on-failure
```

Keep the DLLs and `face_landmarker.task` in `build-lip-reader\Release` beside
the executables. The tests use synthetic clips, moving landmarks and blank
frames to check file handling, face detection, image alignment, pause timing
and sentence splitting. Other tests cover canceled dictations, saving images,
resuming a session and counting word errors. They don't need FLARE or a webcam.

The app build configures this folder separately so that the helper uses
the Release Visual C++ runtime required by LibTorch. The main executable
keeps its static runtime. The installer and portable ZIP contain only
`lips/download.txt` for lip reading. Settings downloads the matching
`kvit-dictate-<version>-lips-x64.zip` from the release tag, checks its
size and SHA-256, and unpacks it with Windows tar. A third field in
`download.txt` identifies the reader sources and libraries so a rebuild
of the same reader doesn't require another download. The optional ZIP
includes the helper, its runtime libraries and notices. The packaging
script extracts the LibTorch notices from the matching Windows PyTorch package.

## Saved clips

Use the `take-*.npz` files from a guided session or `sentence-*.npz` files from
saved lip dictations. Each file contains 96 × 96 greyscale mouth images at
25 frames per second. If face images are present, the reader uses them too.
For **Lips only** it sets the face input to zero. It ignores any saved transcript,
prompt or correction. The command accepts 1 to 512 frames per clip. It doesn't
take video files or open the webcam.

## Model

If Dictate has already downloaded lip reading, use its `flare-large.pt`.
For a machine without Python, download the authors'
[original FLARE Large checkpoint](https://huggingface.co/Anony94/FLARE-checkpoints/resolve/4274a85d71186eda7ac425e13e0de27596b3265a/exp_22_2_large/finetuned/checkpoints/checkpoint_last.pt)
(4.85 GB) and set `$model` to that file. See the
[project's model notes](../../docs/lip-reading.md#the-parts) before using it.
If you have a completed training session, you can also supply its `personal.pt`.

## Webcam and video

List the cameras, then use the number next to the camera you want. Listing
devices doesn't open them. This example uses the model installed by Dictate.

```powershell
$camera = ".\build-lip-reader\Release\kd_lip_camera.exe"
$root = "$env:LOCALAPPDATA\kvit-dictate\lips"
$model = "$root\model\flare-large.pt"
& $camera --list
& $camera --camera 0 $model
```

When you see **Watching your lips**, speak or mouth a sentence. Rest your
lips for one second to finish it. The program prints the words while it
continues watching for the next sentence. Press Enter or Ctrl+C to close the
camera and finish reading the last sentence. The command doesn't open a
microphone, type into other programs, or save pictures or transcripts.

Use `--pause-ms` to set a pause from 500 to 3000 milliseconds. To use an
existing personal model, add `--personal` and the path to `personal.pt`.
To replay a local video, replace `--camera 0` with `--video` and the path.
For example, to read a video with a shorter pause, run

```powershell
& $camera --video .\example.mp4 --pause-ms 800 $model
```

Windows Media Foundation supplies frames for both sources. Video playback
uses the timestamps in the recording and can run faster than real time.
The reader ignores audio. Keep one face in view. The tracker prefers the
closest face at first and can switch people if that face leaves the picture.

## Saved clip transcription

In this example, replace `example-session` with the name of a session folder.

```powershell
$reader = ".\build-lip-reader\Release\kd_lip_reader.exe"
$root = "$env:LOCALAPPDATA\kvit-dictate\lips"
$model = "$root\model\flare-large.pt"
$session = "$root\sessions\example-session"
& $reader $model "$session\take-01.npz" "$session\take-02.npz"
& $reader --personal "$session\personal.pt" $model "$session\take-01.npz"
```

The command loads the model once and writes one line per clip to standard
output, in argument order. It sends timings and errors to standard error.
It stops on the first error and returns a nonzero exit code. If you redirect
output to a file, keep it private along with the clips and personal model.

## Personal training

Use a session folder containing `plan.json` and all 80 `take-NN.npz` files
from Dictate's guided recording window. Training writes `personal.pt` and
`results.json` there. Use a separate copy if you want to keep the original
folder untouched. If a session already has results, the command returns
the saved score without training again.

```powershell
.\build-lip-reader\Release\kvit-lips.exe train $model $session
```

The command prints one JSON object per line. It checks the plan and recording
numbers, reads every fourth recording for the initial score, then trains
on the other 60 recordings for five passes. It saves the personal weights,
reopens them and reads the same 20 test clips before writing the final score.
If interrupted before the results are saved, run it again to restart training.
Dictate uses only completed sessions for dictation.

The 80 prompts in `src/lips/sentences.txt` have fixed FLARE word piece IDs
in `tokens.txt`. CMake builds both into the helper. The IDs are the result
of encoding the normalized English prompts with the FLARE Large SentencePiece
model and looking up each piece in the decoder vocabulary. If the prompts
change, regenerate the corresponding IDs. Before training, the helper
checks that the labels decode to the displayed words.

Dictate reads personal models saved by the Python helper as well as the new
ones. The native format is a ZIP file with a `kvit/format` entry containing
`FLARE-large-front-1` and 205 little-endian float32 arrays in `kvit/data/`.
Older versions of Dictate cannot open this format. The training recipe
uses the same five passes, learning rate schedule and data augmentation
as the reference. Shuffling, augmentation and resampling for the confidence
interval use the C++ random number generator, so results can differ.

## Comparison against a completed session

Dictate saves its predictions for 20 clips it leaves out of training.
This command reads each clip twice, first with the base model and then with
the personal model. It compares the output with the two sets of predictions
in `results.json` and reports counts and any differing clip numbers. It
doesn't print the sentences or modify the session.

```powershell
.\tools\lip-reader\compare-session.ps1 -Session $session -Model $model
```

An exact match means the readers produced the same text. Both can still
misread the same words.

## Implementation

[Hush](https://github.com/sam-siavoshian/hush/tree/0b6487db3a4559404b1e36639d6e3e2e7c5af7cf)
provided the reference for FLARE's image preparation, network, training and
word selection. See the [Hush licence](Hush-LICENSE.txt).

`archive.cpp` recognizes the native format and three known PyTorch layouts before
reading arrays by their storage numbers. It never executes the Python objects
in the model. The metadata check identifies the layout only. For the original
download, the reader rounds the base weights to half precision to match models
installed by earlier versions. It runs the network in single precision and substitutes
the trained values from a personal model when supplied. If the checkpoint
format changes, verify the tensor order, dimensions, storage types and word
list before adding another layout.

`tracking.cpp` locates 68 points on the face. In `motion.cpp`, the detector
compares the relative positions of the lips across frames. In `crops.cpp`,
the reader samples 25 frames per second, aligns the mouth to eight reference
points from the [mean face](../../THIRD-PARTY-NOTICES.md) and cuts the face
and mouth images. It ignores movements under half a second and skips sentences
if it tracked a face in fewer than 70% of the sampled frames. After 15 seconds
of continuous movement it splits near a pause in the last three seconds.

Recognition starts once a sentence ends. A separate thread reads the images
while tracking continues. If three sentences are already waiting, the camera
command stops with an error. For a video file, playback waits for room.

`model.cpp` processes the images and combines the mouth and face features for
each frame. In `search.cpp` the decoder keeps up to 20 candidate sentences at
each step and selects the completed sentence with the highest mean log
probability per word piece.
