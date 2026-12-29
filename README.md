# Kvit Dictate

Dictate into a Windows application. You can edit the words in a small preview
near the cursor before inserting them. Local English speech
recognition runs on the CPU. It works offline after the model download, without a
GPU, Python, an account or an API key.

If you would rather not be heard, it can also [read your lips from a webcam](#dictating-by-lips).

The [feature list](docs/features.md) shows what’s in the GitHub preview and
which features require a newer build from source.

## Windows installation

Use **x64 Windows 10 version 1809 or later, or Windows 11** and a microphone.
There isn't a macOS or Linux desktop app. Allow about 1 GB of free space for
installation and the 728 MB English model, plus space for any recordings.

1. Open [Releases](https://github.com/kvit-s/kvit-dictate/releases), check the
   version tag and download the file ending in `-setup.exe` under Assets.
   Pre-releases are test versions. This project distributes unsigned builds.
   Windows may warn you or block installation. Keep Windows protections enabled.
2. Run the installer and choose the current user for an ordinary installation.
   The default folder is `%LOCALAPPDATA%\Programs\kvit-dictate`. Installing for
   all users can require administrator approval. Run the app as a regular user.
3. Start Kvit Dictate. In **Settings**, leave **On this PC** selected and choose
   **Download speech model**. The app downloads the model from Microsoft's
   catalog and verifies the files. Keep Settings open until it finishes.
   Click the progress bar to cancel the download without closing Settings.
   Retrying reuses complete files and restarts an interrupted file.
4. Select your microphone. Choose **Check microphone** and speak to see the
   input level. This optional check works before the model download and doesn't
   save audio or send it to a service. Choose **Stop check** or let it end after
   15 seconds.
5. Choose **OK**. To reopen Settings, start Kvit Dictate again or right-click
   its icon near the Windows clock.

For the ZIP, extract the entire folder and run `kvit-dictate.exe`. Keep
`kvit-asrd.exe` and the `nemotron` folder beside it. Then follow steps 3 to 5.
The ZIP and installer share the same settings and model.

**Version check.** These instructions describe the current source. Use the
instructions bundled with your download if its controls differ. For example, the
[rc5 preview](https://github.com/kvit-s/kvit-dictate/releases/tag/v1.0.0-rc5)
uses **Server → This PC → Download Nemotron model**. With that version's defaults,
press Win+Y again to finish. It types as you speak.

## First dictation

Click in an empty document. With the defaults, press **Win+Y** once and speak.
The preview appears near the cursor.

- Press **Enter** to insert the text. In a chat, pressing Enter again may send it.
- Click in the preview or press an arrow key to pause the microphone and edit.
  Press **Win+Y** to resume. Pressing Win+Y while already listening doesn't finish
  the editable preview.
- Press **Esc** to discard the pending text. By default, two minutes of silence
  also ends the session and inserts the text.
- Choose **Hold to talk** to finish when you release the shortcut.

This build always shows the editable preview pill beside the cursor, even if
you previously chose a different position, live typing, timed batches or a
hidden preview. To launch at sign-in, select **Start with Windows**.

## Dictating by lips

Kvit Dictate can read your lips from a webcam, so you can dictate in a whisper or without a sound. It
makes more mistakes than speech recognition, and you correct them in the preview before Enter. It has a
shortcut of its own, **Win+J** at first, so either way of dictating is one key press away.

1. Open **Settings → Lip reading**, choose **Download lip reading** (about 2 GB, once) and select the
   webcam. No Python or other program is needed. You can use lip reading without the speech model.
2. Choose **OK**. The model then stays in memory, which takes 2.2 GB. You can turn that off on the
   Lip reading page.
3. Press **Win+J**, say or mouth a sentence, and rest your lips to see the text in the preview.
   The pause defaults to one second. Adjust it under **Lip reading** without changing the voice pause.
4. For fewer mistakes, choose **Fine-tune** and record 80 short sentences the way you plan to
   dictate, whether aloud, in a whisper or silently.

In a test with one person who read aloud with the microphone off, the original model got 16% of the
words wrong, and 7.5% after fine-tuning. Expect clearly more mistakes when you make no sound. Lip
reading has run with saved clips and a video file in place of the camera. It hasn't been used live
with a webcam or on a second PC yet.
[`docs/lip-reading.md`](docs/lip-reading.md) has the details, the measurements and an open question
about the model's licence.

## Privacy

The desktop app starts `kvit-asrd.exe` for both speech options. With **On this PC**,
the helper uses the local model and the app disables remote text cleanup.
With **A speech service**, the app sends your audio and vocabulary to the service
you choose. Under **Update preview**, choose **after each pause** to avoid
resending audio for intermediate results. This can reduce service charges.
See the [speech service guide](docs/setup.md) for the address, model and key.

With lip reading, the webcam opens when you press its shortcut and closes when you finish, and the
microphone stays closed. A private copy of Python on this PC reads the pictures. They aren't sent
anywhere. Dictate saves pictures only if you enable **Lip reading recordings**. A fine-tuning
session always saves small grey pictures of your face and mouth on this PC, and Settings can delete
them. The files come from python.org, pypi.org, Google and Hugging Face when you choose
**Download lip reading**, and the app checks each one against a built-in SHA-256.

The app uses system-wide keyboard and mouse hooks to detect the shortcut, editing
and focus changes. It doesn't log keystrokes. Avoid dictating secrets. The app can
recognize standard Windows password controls but can miss browser, terminal and
custom password prompts. It cannot type into apps running with higher privileges.

By default, the app temporarily puts text on the clipboard, sends a paste shortcut
and tries to restore the previous contents. It asks Windows to exclude temporary
text from clipboard history and sync. Other clipboard tools can still see it.
If it can't back up every format, it leaves the clipboard alone and tries to type
single-line text without tabs. **Copy** deliberately replaces the clipboard.

### Saved data

By default, Dictate saves files under `%LOCALAPPDATA%\kvit-dictate`. Under
**Advanced settings → Folder for logs and recordings**, choose a folder for new
files. Dictate puts diagnostic logs in `logs` and voice and lip reading sessions
in `corpus` inside that folder. Choose **Open** beside either path to see it in
File Explorer. History shows sessions in the selected location.
Existing files stay where they are. Settings, text recovery and fine-tuning
files stay in their usual locations.

**Recording limit** sets how much space voice and lip reading recordings share.
It defaults to 8 GiB. When you start a new recording, Dictate checks the size
of existing recordings and removes the oldest first if they exceed the limit.
It keeps the most recent session and skips folders with unrelated files.
The current session can go over the limit. **No size limit** turns off this
cleanup without changing any age limit set in the settings file.

On a fresh installation, all the options below are off.

| Advanced settings | Files and removal |
|---|---|
| Save pending text | `recover.txt` holds the pending preview in plain text. After an interruption, choose **Copy** on the preview or **Copy unsent text** from the tray menu. The next session can replace the file. |
| Keep the last dictation | `last-dictation.txt` holds one submission in plain text for copying from the tray. |
| Voice recordings → Save audio and text | Dictate saves each session in a separate folder under `corpus`. |
| Also save video from the lip reading camera | Dictate saves the full camera view alongside audio. See [webcam recordings](docs/webcam-dictation.md). |
| Lip reading recordings | Choose **Lips only** or **Lips and full face** to save small gray pictures and the corrected text. Both count toward the voice recording limit. |
| Diagnostic log | `logs` can include timings, service addresses and application and window names. Review logs before sharing them. |

Turning off a text recovery option deletes its file. When idle, choose **Clear
unsent and last dictation text** in the tray menu to clear both copies. This leaves
recordings, logs and clipboard history alone.

With recordings enabled, **Esc** discards pending text and removes session video
or lip reading pictures. Audio and transcripts can remain. Before finishing, choose **Do not record this
session** in the tray menu to remove the current recording and skip both recovery
files for this session. This cannot recall data already sent to a speech service.
Turning recording off keeps past recordings, including any older `corpus\revisions`
clips. Use **Open the recordings folder** while recording is enabled to find them.

## Troubleshooting

| Symptom | Action |
|---|---|
| Settings opens instead of dictation | Finish the download or enter a speech service address. **Test** loads the local model or checks the service address. It doesn't use the microphone. |
| Typing goes into the dictation preview | Press **Esc** to discard the dictation and release the keyboard immediately. If needed, right-click the Dictate icon by the clock and choose **Quit**. |
| The app asks where to type | Click a text field and press your shortcut again. While the speech model loads, typing cancels the wait and goes to the active window. A lip reading shortcut keeps waiting for its model while you type. |
| The microphone level stays flat | Check mute, select a different input and choose **Check microphone** again. The meter detects sound, including background noise. |
| The microphone won't open | Select a connected microphone. Choose **Windows permissions** and check access for desktop apps. |
| The preview is missing on a remote desktop | Under **Advanced settings → Preview pill**, clear **Hide from screen sharing and screenshots**. |
| The text didn't arrive | Check the target before retrying to avoid duplicates. If another window comes to the front, the app waits 5 seconds for yours to return. After that, choose **Copy** or **Insert now** on the preview, or **Copy unsent text** in the tray menu. For a failed insertion the app keeps the latest unsent text in memory until copied, cleared, replaced or closed. |
| A service doesn't answer | Check the URL and service status. The app retries and stays on the selected service. See [setup](docs/setup.md). |

## Updates and removal

The app checks GitHub once a day unless you turn off that option. It asks before
installing an update. The ZIP version offers the release page. Finish dictating
before running an installer, since setup can close a running copy.

Uninstall through Windows Settings. The default keeps the data folder, including
the downloaded models. If you choose to delete that folder, Windows also removes
any other files in it. Recordings stored elsewhere remain. For the ZIP, turn off
launch at sign-in, quit the app and delete the extracted folder. Remove the data
folder separately only if you no longer need it for another copy.

## Architecture

```mermaid
flowchart LR
    A["Windows app<br/>shortcut, microphone, preview"] <-->|local WebSocket| B["kvit-asrd.exe"]
    B --> C["English model on this PC"]
    B --> D["Optional speech service"]
    A <--> E["Optional lip reading on this PC<br/>private Python, webcam pictures"]
```

The desktop app validates the target window before insertion. When the recognizer
revises a word already inserted, the app doesn't send backspaces into the target.
See the [protocol](docs/protocol.md) and [target measurements](docs/supported-targets.md).

### Source layout

```
src/
  main.cpp            tray, message loop, lifecycle          (the single-threaded serialisation point)
  translator.{h,cpp}  launching and supervising kvit-asrd    ← job object, fixed image path
  asrd/               kvit-asrd.exe: speech engine and service client
  lip_reader.{h,cpp}  webcam pictures → text                 ← the conversation half is pure and tested
  lip_setup.{h,cpp}   the lip reading download               ← every file pinned by SHA-256
  lip_session.{h,cpp} fine-tuning on one's own lips, as a guided window
  lips/               the Python worker that finds the mouth and runs the model
  webcam.{h,cpp}      the camera, for lip reading and for recordings
  protocol.{h,cpp}    framing + message codec                ← pure, unit-tested, no Windows
  session.{h,cpp}     session/utterance state machine        ← pure, unit-tested
  commit_engine.{h,cpp} stability → injection ops            ← pure, unit-tested
  ipc_client.{h,cpp}  WebSocket + named-pipe transports, framed I/O, bounded queues
  audio_capture.{h,cpp} WASAPI → 16 kHz mono s16             (AudioConverter half is pure and tested)
  anchor.{h,cpp}      3-source confidence-scored anchor      (diff_bitmaps/score_diff are pure)
  injector.{h,cpp}    SendInput / clipboard; UIPI + focus guards
  overlay.{h,cpp}     layered, click-through, capture-excluded
  hotkey.{h,cpp}      WH_KEYBOARD_LL + WH_MOUSE_LL           (InputFilter is pure and tested)
  settings.{h,cpp}    settings, the server address, the models.json manifest
  util/               utf8, json, log, result, clock         ← all pure
third_party/hush/     the parts of Hush that run and fine-tune the lip reading model (MIT)
docs/examples/        a complete conforming server, in the standard library
packaging/windows/    icon generator, manifest, .rc, Inno Setup script, release build
tools/probe/          Phase 0B measurement harness; also `--server <url>`, for testing the protocol
tools/lip-check/      the lip reading download and reading, with a video file as the camera
tools/nemotron-probe/ timing the Nemotron model on recorded sessions, in Python
tools/testtarget/     controlled target: edit, richedit, multiline, password, RTL
tests/                kd_test harness + suites + shared protocol fixtures
server/kvit_asr/      the reference server: ws, session, stability, vad, backends/
bench/                corpus recorder, experiment matrix, metrics
```

## Building

Use Visual Studio 2022 with C++ tools and CMake 3.24 or later. Release packaging
also uses Inno Setup and downloads checksum-verified runtime packages for the local
speech engine.

```bat
win-build.bat                 rem configure, build, test (Debug)
win-build.bat Release
win-build.bat Debug clean
```

The reference server needs CPython 3.12 or newer and, for the `mock` backend, nothing else at
all — the whole client can be exercised on a bare interpreter.

```
py -3.12 -m unittest discover -s server/tests -t .
```

For a release build, run `packaging\windows\build-release.ps1` in PowerShell.
The script builds the programs, runs the tests, checks the staged files and packages
the ZIP and installer. The Release workflow uses this script for version tags.
Run the workflow manually for a build without publishing.

## Licensing

| Path | Licence |
|---|---|
| `src/`, `tests/`, `tools/` — the Windows client | **MPL-2.0** ([`LICENSE`](LICENSE)) |
| `docs/protocol.md`, `server/`, `bench/` — the protocol and the reference server | **Apache-2.0** ([`LICENSE-APACHE`](LICENSE-APACHE)) |
| `third_party/` — other people's code | see [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md) |

See the [contribution guide](CONTRIBUTING.md) and [contributor agreement](docs/cla.md).
