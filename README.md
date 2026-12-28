# Kvit Dictate

Dictate English text into a Windows application. With the default settings, you can
edit the words in a small preview near the cursor before inserting them. Local
recognition runs on the CPU. It works offline after the model download, without a
GPU, Python, an account or an API key.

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
   **Cancel** lets you finish later. Retrying reuses complete files and restarts
   an interrupted file.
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
- Choose **Hold to talk** to finish when you release the shortcut. If you choose
  **type it as I speak**, Win+Y toggles listening unless you hold to talk.
  Esc cannot undo text already inserted.

Upgrades preserve settings. Check **Hotkey**, **When I speak** and **Advanced settings**
before the first dictation after upgrading. To launch at sign-in, select
**Start kvit-dictate with Windows** in Settings.

## Privacy

The desktop app starts `kvit-asrd.exe` for both speech options. With **On this PC**,
the helper uses the local model and the app disables remote text cleanup.
With **A speech service**, the app sends your audio and vocabulary to the service
you choose. Live preview can send audio repeatedly and increase charges.
See the [speech service guide](docs/setup.md) for the address, model and key.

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

The app stores data under `%LOCALAPPDATA%\kvit-dictate`. A fresh installation
leaves the following options off. Existing settings files may have them on.

| Advanced settings | Files and removal |
|---|---|
| Save pending text | `recover.txt` holds the pending preview in plain text. After an interruption, choose **Copy unsent text** from the tray menu. The next session can replace the file. |
| Keep the last dictation | `last-dictation.txt` holds one submission in plain text for copying from the tray. |
| Save audio and transcripts | `corpus` contains session folders. The app removes older recognized recordings when starting a session over the default 8 GiB limit. Extra files can prevent cleanup. |
| Webcam | If selected, the app saves the full camera view alongside audio. Video stays local. See [webcam recordings](docs/webcam-dictation.md). |
| Diagnostic log | `logs` can include timings, service addresses and application and window names. Review logs before sharing them. |

Turning off a text recovery option deletes its file. When idle, choose **Clear
unsent and last dictation text** in the tray menu to clear both copies. This leaves
recordings, logs and clipboard history alone.

With recordings enabled, **Esc** discards pending text and removes session video.
Audio and transcripts can remain. Before finishing, choose **Do not record this
session** in the tray menu to remove the current recording and skip both recovery
files for this session. This cannot recall data already sent to a speech service.
Turning recording off keeps past recordings, including any older `corpus\revisions`
clips. Use **Open the recordings folder** while recording is enabled to find them.

## Troubleshooting

| Symptom | Action |
|---|---|
| Settings opens instead of dictation | Finish the download or enter a speech service address. **Test** loads the local model or checks the service address. It doesn't use the microphone. |
| Typing goes into the dictation preview | Press **Esc** to discard the dictation and release the keyboard immediately. If needed, right-click the Dictate icon by the clock and choose **Quit**. |
| The app asks where to type | Click a text field and press your shortcut again. While the model loads, typing cancels the wait and goes to the active window. |
| The microphone level stays flat | Check mute, select a different input and choose **Check microphone** again. The meter detects sound, including background noise. |
| The microphone won't open | Select a connected microphone. Choose **Windows permissions** and check access for desktop apps. |
| The preview is missing on a remote desktop | In Advanced settings, clear **Hide the preview from screen sharing and screenshots**. |
| The text didn't arrive | Check the target before retrying to avoid duplicates. Choose **Copy** on the preview or **Copy unsent text** if offered in the tray. For a failed insertion the app keeps the latest unsent text in memory until copied, cleared, replaced or closed. |
| A service doesn't answer | Check the URL and service status. The app retries and stays on the selected service. See [setup](docs/setup.md). |

## Updates and removal

The app checks GitHub once a day unless you turn off that option. It asks before
installing an update. The ZIP version offers the release page. Finish dictating
before running an installer, since setup can close a running copy.

Uninstall through Windows Settings. The default keeps the data folder, including
the downloaded model. If you choose to delete that folder, Windows also removes
any other files in it. Recordings stored elsewhere remain. For the ZIP, turn off
launch at sign-in, quit the app and delete the extracted folder. Remove the data
folder separately only if you no longer need it for another copy.

## Architecture

```mermaid
flowchart LR
    A["Windows app<br/>shortcut, microphone, preview"] <-->|local WebSocket| B["kvit-asrd.exe"]
    B --> C["English model on this PC"]
    B --> D["Optional speech service"]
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
docs/examples/        a complete conforming server, in the standard library
packaging/windows/    icon generator, manifest, .rc, Inno Setup script, release build
tools/probe/          Phase 0B measurement harness; also `--server <url>`, for testing the protocol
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

See the [contribution guide](CONTRIBUTING.md) and [contributor agreement](docs/cla.md).
