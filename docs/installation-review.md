# Windows installation and first use

## Release preparation

For current installation instructions see the [Windows guide](../README.md).
The desktop app is for x64 Windows. English dictation works locally after a
728 MB download. The public preview and the build tested here have different
controls. The rest of this report records the original findings against the
specific versions named below.

In the revised build, the setup window stays open if the local model is missing.
The service test sends a request without audio to the transcription address.
It reports HTTP 404 for the test server in this review. Changing the address clears
the key field. The app requires HTTPS for remote API keys and does not follow
redirects on audio uploads. Settings controls launch at sign-in. The installer
leaves existing startup choices alone.

New installations leave text recovery off. Upgrades keep explicitly stored values,
including values written automatically by older releases. Local recognition
disables remote text cleanup. Skipping a recording removes the current session's
files and prevents both recovery writes. The desktop app does not request separate
revision clips. Automatic cleanup ignores unrecognized folders. If the clipboard
contains an image that cannot be backed up, the app leaves it in place. The tray
offers an explicit copy when the app detects an insertion failure.

In Settings, **Check microphone** displays the selected input level before the
model download. Simulated input registered 65 out of 100. The check stopped
after 15 seconds, on a device change or disconnect, and when the user switched
windows or closed Settings. With audio input disabled, the installed app
suggested checking the device and Windows permissions. These tests did not use
a physical microphone.

If the shortcut is pressed while Windows has no active window, the app asks
the user to click where they want to type. The preview accepts editing keys only
after dictation starts. While the model loads, typing goes to the active window
and cancels the wait. Esc releases typing immediately, even before the app
finishes cancelling. A late start after Esc cannot take the keyboard back.

The keyboard tests use simulated input. They reproduced a failed start followed
by ten minutes of intercepted typing in the original input filter. The revised
filter passed letters, Enter, Backspace and arrow keys to the active window.
Separate checks exercised startup without an active window, an unsupported
target, a microphone failure, a model timeout and a shortcut during the
microphone check.

Windows Sandbox reported 832 tests, 41,430 checks and zero failures. The
local model transcribed sample speech. The suite skipped checks requiring
live external services or a desktop that supports hiding the preview from
screen capture. The registered uninstaller removed the app and its registry
entry and left the model in place.

With clipboard sharing disabled, Windows Sandbox tests covered an oversized
image, a new copy with the same words and HTML formatting, and consecutive
pastes. A separate test using the
application code exercised text recovery, skipping a recording, changing focus,
and the Windows sign-in entry. All 22 ZIP files matched the staged files. The
local guide links resolved in the package or pointed to matching source paths
for the release tag. Publication of that tag is separate.

The build remains unsigned. Silent installation under the sandbox system account
cannot establish which prompts an ordinary Windows user will see. Interactive
installation with Windows protections enabled and live dictation into common
applications remain the main gaps.

## Original review

Review dated 28 December 2026. This covers the [public Windows download](https://github.com/kvit-s/kvit-dictate/releases/tag/v1.0.0-rc5)
and a release build from commit `b71212f`. The question is whether someone can install
Kvit Dictate, speak into an ordinary text field, and understand what the app does with
their words. The tests used sample settings, generated speech and disposable files.

**Original recommendation.** Keep the app in preview until it protects the clipboard and unrelated
files, respects the recording controls, and explains what it saves. The local speech
engine worked in both packages. The first screen still lets someone finish setup without
a working recognizer, and the installer tells them they need a server even when they don't.

## Installation

The desktop app targets x64 Windows 10 version 1809 or later and Windows 11. There is
no native Mac or Linux client. The Python server in the repository is separate. Local
dictation runs on the CPU, in English, without a GPU, account, API key or Python install.
The app needs internet access for the initial model download.

1. Choose the setup executable for the intended release and install for the current
   Windows user. The default folder is `%LOCALAPPDATA%\Programs\kvit-dictate`. The
   desktop shortcut and automatic launch at sign-in are optional. For the ZIP, extract
   the whole folder and start `kvit-dictate.exe`. Keep `kvit-asrd.exe` and the
   `nemotron` folder beside it.
2. Follow the instructions for the version in use. Settings opens on an unconfigured
   installation. Leave it open until the download finishes.
3. Click in an empty document, try one sentence and finish as shown below. Opening
   the app again brings up Settings if it's already running in the notification area.

| Fresh installation | Local setup | First sentence |
|---|---|---|
| [Public 1.0.0-rc5](https://github.com/kvit-s/kvit-dictate/releases/tag/v1.0.0-rc5) | On the Server tab, choose This PC, download the Nemotron model, then select Test and OK. | Press Win+Y to start and again to finish. Text appears as you speak. Esc cannot undo text already typed. |
| Reviewed build | Leave On this PC selected. Choose Download speech model, wait for Ready, then select OK. | Press Win+Y once. Click in the preview to pause and edit. Win+Y resumes after editing. Enter inserts the text. Esc discards the pending text. |

Upgrades keep existing settings, so the typing mode can differ from the new default.
In the reviewed build, check **When I speak**. With the editable preview, the first
Enter inserts the text and a second Enter can send a chat message. Releasing Win+Y
doesn't stop the microphone unless **Hold to talk** is selected. By default the app
can wait through two minutes of silence.

The reviewed installer was 10.6 MB and the ZIP was 13.9 MB. The extracted files and
the model together took about 763 MB, before recordings and temporary files. The
model alone took 75 seconds to download and verify in one run. If interrupted, the
app reuses completed files on retry. The largest file is 687 MB and restarts from
the beginning. Show the language, disk space and retry behavior before download.

## Data loss and privacy

### Clipboard

**Reproduced with the release code.** When someone copies a screenshot, dictates a
sentence and then tries to paste the screenshot, the image can be gone. The default
typing method temporarily replaces the clipboard. In an isolated Windows session I put
a 1920 × 1080, 32-bit bitmap on it and called the app's save, write and restore
functions. The app saved zero of three formats, reported a successful restore and
left zero formats on the clipboard. The image exceeded the 4 MiB backup limit.

Before changing the clipboard, check whether the original content can be restored.
If it can't, leave it untouched and keep the text in the preview for the user to
insert another way. Include large images, rich text and a new copy during paste in
regression tests. Temporary text also lacks the
[Windows exclusion for clipboard history and sync](https://learn.microsoft.com/en-us/windows/win32/dataxchg/clipboard-formats#cloud-clipboard-and-clipboard-history-formats).
Restoring the previous contents doesn't guarantee that a history service forgot the text.

Evidence in `src/settings.h` lines 347–355 and `src/injector.cpp` lines 769–795,
835–884, 964–1030 and 1793–1847.

### Recording cleanup

**Reproduced in a disposable directory.** Recording is off by default. When enabled,
starting a recording can delete unrelated folders under the configured recording
directory. Cleanup counts every subfolder except `revisions`. In the test I set a
1 KiB limit, put a 2 KiB text file in an older folder named `Drawings` and added a
newer folder. Starting a recording deleted `Drawings` and its file. Neither folder
contained a recording. The default limit is 8 GiB.

Restrict automatic deletion to directories the app can identify as its own sessions.
Skip unknown folders and links, including when restoring a settings file with a custom
recording directory. Keep this test with a small limit so it never needs gigabytes
of data. See `src/corpus.cpp` lines 152–224 and `src/settings.cpp` lines 1837–1851.

### Recording controls

**Found in the code.** When a speech service revises words during live preview,
`kvit-asrd.exe` can save the corresponding audio and both versions of the text in
`corpus\revisions`. **Do not record this session** deletes only the main session
folder. Switching off recording in Settings also leaves the running speech process
with its old recording path until it restarts. The separate clips are outside the
storage limit. This affects sessions in which the speech process started with
recording enabled and the recognizer takes back words.

Keep all files for one session together, apply consent changes to both processes,
and confirm that skipping a session removes pending writes as well as existing files.
Esc has a different effect when recording is enabled. It removes video while audio
and transcript history can remain. Explain that distinction beside the recording switch.

See `src/main.cpp` lines 1194–1199, 1651–1672, 3108 and 4414–4437,
`src/asrd/session_server.cpp` lines 664–720 and 914–917, and `src/corpus.cpp` line 172.

### Text kept or sent

Even when recordings are off, the app normally saves the latest delivered text to
`%LOCALAPPDATA%\kvit-dictate\last-dictation.txt` in plain text. It replaces this file
on the next successful submission. It also writes pending text to `recover.txt`. If
that file survives a crash, the app copies it to the clipboard at startup without
asking, and the file can remain for another launch. Neither option is visible in
Settings. The README promises that transcripts aren't saved by default.

Offer a visible choice to keep the last submission, a way to clear it, and a recovery
prompt before replacing the clipboard. Explain which files remain after uninstall.
See `src/settings.h` lines 437–479 and `src/main.cpp` lines 3554–3602 and 3824–3962.

There is a separate issue for upgrades and restored settings. In a dialog test,
selecting the local model and accepting Settings preserved an enabled remote text
cleanup service. This option is off on a new install and hidden in the current
window. With it enabled the app can send recognized text to the stored address even
though recognition runs locally. The test confirmed the saved choice. The sending
behavior follows from `src/main.cpp` lines 2307–2343 and 3274–3317 and
`Normalizer::request` in `src/normalizer.cpp`. Disable remote cleanup when choosing
local use, or explicitly show the destination and ask before sending.

## First use

### Download and trust

All five [GitHub releases](https://github.com/kvit-s/kvit-dictate/releases) are
pre-releases with the same title and setup filename. The public and reviewed installers
also display the same base version. Include the full release tag in the title and link
one intended download to instructions for that version. Keep filenames compatible
with existing update checks.

Windows reported the rc5 installer, the reviewed installer and both reviewed programs
as unsigned. [Smart App Control](https://learn.microsoft.com/en-us/windows/apps/develop/smart-app-control/overview)
can block unrecognized, unsigned programs. Sign the installer and both programs before
broad promotion. Explain the limitation on the download page without asking people
to weaken Windows protection.

The installer says an address is mandatory, the microphone runs only while holding
the key, and nothing downloads at runtime. If someone cancels setup and presses Win+Y,
the tray also asks for a server. Rewrite `packaging/windows/disclosure.txt` and the
tray messages in `src/main.cpp` lines 4252–4271 to explain local English recognition,
the optional service, microphone controls, saved text and daily update checks.

The installer and README promise password field protection. The app detects classic
Windows password controls but cannot reliably identify browser, custom or terminal
password prompts. Narrow the promise and warn against dictating secrets. See
`src/injector.cpp` lines 295–328.

### Local setup

In a test with fresh settings, OK accepted local mode with the model missing.
During download, Enter defaults to OK and closing the window cancels the transfer.
If someone presses OK early, the app considers local mode configured and won't
automatically reopen setup. The missing-model error points to the old Server page.

Keep setup open until the model is ready or the user chooses a service. Offer an
explicit way to finish later. Reopen setup if required files are missing. See
`src/settings.cpp` lines 3920–3928, 3987–3991 and 4104–4110, `src/settings.h` line 260,
`src/main.cpp` lines 522–529 and 1131–1133, and `src/asrd/backend_nemotron.cpp` line 361.

In the 740 × 626 Settings preview, much of the window showed disabled service and
vocabulary controls. It didn't say the local model recognizes only English. Show the
language, download and microphone first. Expand service fields on selection. Keep
the hotkey and finish instructions visible.

**Test** doesn't open the microphone. If opening it fails during dictation, the tray
can direct someone to a log even though file logging defaults to off. Name the failed
device and link to Windows microphone permissions. An input meter and a place to try
a sentence before typing into another application would make the first success
obvious. See `src/main.cpp` lines 966–974, 2921–2928 and 4489.

### Optional speech service

I pointed Settings at a local web server set to reject every request and left the
key and model blank. **Test** opened a socket and sent zero HTTP requests. The dialog
reported a connection, a model and vocabulary support. The result exceeded the six
visible lines, which also hid the timing information. The model came from the app's
own default, `Qwen/Qwen3-ASR-1.7B`. The app also requests English.

Say exactly what was verified and show the actual model and language defaults.
Offer a sample transcription with explicit consent for remote audio and possible
charges. Let longer results scroll. See `src/asrd/backend_openai.cpp` lines 155–184
and 270–277, `src/asrd/backend_openai.h` lines 119–120, `src/translator.cpp` lines
182–189 and `src/settings.cpp` lines 2461–2487 and 3663.

Editing a service address leaves its masked key in place. Test uses that key at the
new address. The app permits plain HTTP and only warns about unencrypted audio for
public addresses. Associate a key with its service, ask before reusing it elsewhere
and use HTTPS for authenticated remote services. See `src/settings.cpp` lines
2427–2447, 2592–2601 and 3999–4005.

### Startup, updates and removal

The installer changes Windows startup registration. The Settings checkbox only
changes `settings.json`. Read and change the same Windows startup entry in both
places. See `packaging/windows/kvit-dictate.iss` lines 90 and 110–112 and
`src/settings.cpp` lines 3301 and 3422.

The installed app checks GitHub by default and asks before installing an update.
The ZIP version offers the release page instead. Both use the same settings and
model in the Windows profile. Deleting the extracted folder leaves those files
behind. The uninstaller offers to remove the whole default data folder, including
the downloaded model. Mention its size and the saved text in that prompt.

The bundled README has eight relative links to missing files and the webcam guide
has six. Troubleshooting suggests `kd_probe`, which isn't included. Ship a short
local guide and link developer material to the tagged source online.

## Original verification and limits

- Downloaded the public rc5 installer and ZIP and matched both SHA-256 checksums.
  Built the reviewed installer and ZIP with `packaging/windows/build-release.ps1`.
  All 22 extracted files matched the staged files byte for byte.
- The first build stopped when the simulated HTTP 500 test received `unknown_session`
  instead of `error` at `tests/test_asrd_session.cpp` line 975. The full repeat passed
  all 31 CTest entries, including 821 cases in the combined run. The failing case
  passed 40 individual retries. The cause remains unconfirmed.
- The app downloaded and verified 14 model files totaling 728,007,158 bytes.
  The ten local-model tests passed with both the ZIP engine and the installed engine
  using 5.9 seconds of synthetic English speech. Each run produced seven intermediate
  results, one final result and zero protocol errors. The engine rejected the model
  on a shared sandbox folder and passed after copying it to local storage.
- Windows Sandbox couldn't start its interactive desktop. Silent per-user installation
  ran under the sandbox system account. Upgrading from rc5 preserved the sample
  settings. Installing with startup enabled created the Windows entry. Silent
  uninstall removed the application and startup entry and kept the settings and model.
  The dialog tests used the actual Settings code in a separate preview program.
- Still unverified in this review are browser warnings with default Windows protections,
  standard-user prompts and first launch, Windows 10, a live microphone and camera,
  paid services, the in-app update process, and text insertion in everyday applications.
  The measurements in `docs/supported-targets.md` cover two scenarios in one real
  editor. Start compatibility checks with Notepad, a browser text field, a mail draft,
  a chat composer and a terminal. Include focus changes and Enter in a chat draft
  where an unintended send would matter.
