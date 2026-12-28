# Kvit Dictate for macOS and Linux

**Proposal · Desktop ports not built yet.** This plan extends
[`plan.md`](../plan.md) §§1.1–1.9, 5.3 and 7 to two more desktops. It leaves the Windows
release and the [speech protocol](protocol.md) unchanged.

Kvit lets you dictate into another app, correct the words in a small preview and press
Enter to insert them. The main question for each desktop is whether Kvit can do that
without losing track of the original field. If you switch from a document to a chat while
the recognizer finishes, the chat must receive neither the words nor the Enter key.

Start with **Apple silicon on macOS 26**, then **Ubuntu Desktop 26.04 LTS on x86-64,
using GNOME and Wayland**. These are proposed test targets. Each needs a real desktop
session with a microphone, a browser, a native editor and a code editor. A Linux
command-line build can exercise the shared code but cannot establish desktop support.

## Existing platform decisions

The proposal would change the scope of future releases in three places.

- The [README](../README.md#why-there-is-no-macos-version) limits the project to a
  Windows client. Keep that native client and the idea of separate desktop clients
  using the same protocol. Allow the new clients to share its platform-independent C++.
- The [Windows release plan](../release-plan.md) §0 excludes macOS from version 1.0.
  That scope still applies to the Windows release. The proposed Mac and Ubuntu packages
  would be separate releases in this project.
- The [speech helper design](../openai-translator.md) §1.2 assumes a Mac client will
  connect to an existing server without using the bundled helper. Milestone 4 replaces
  that assumption. Both ports would build and launch a native copy of `kvit-asrd` so
  offline dictation works without Python. Neither would run the Windows executable.

## Scope and effort

Allow **8–14 weeks for two development builds using an existing speech service** and
**16–28 weeks in total for two installable releases with offline dictation**. These are
engineering estimates for one experienced developer working through the stages in order.
They assume access to both desktops from the start, a working transcription service,
and access to Apple signing credentials by the packaging stage.

| Milestone | Additional weeks | Evidence needed to finish |
|---|---:|---|
| 1. Shared C++ build | 1–2 | The same tests pass on all three systems and the Windows build still passes its full suite. |
| 2. Mac development build | 3–5 | Dictate, edit, resume and insert in TextEdit and a browser field using a speech service. |
| 3. Ubuntu development build | 4–7 | Complete the same sequence in GNOME Text Editor and a browser field under Wayland. |
| 4. Bundled speech helper and offline model | 4–7 | Both clients work with the service and can dictate with the network disconnected after model setup. |
| 5. Distribution and compatibility | 4–7 | Install, upgrade and remove both packages on clean systems. Publish results for each tested app. |

If a desktop only supports manual copying, report that limitation and revisit the estimate
before calling its development build complete. The largest uncertainties are field identity
on Wayland and model speed on the target CPUs. Try both early, before building settings.

The estimates exclude Intel Macs, additional Linux distributions, KDE Plasma, X11 sessions,
typing words directly as they arrive, hold to talk, recordings, webcam capture, speech
coaching and automatic updates. Each needs a separate compatibility or privacy decision.

## 1. Shared C++ build

The Windows app starts a second program, `kvit-asrd.exe`, in both speech modes.
The app sends microphone audio to that helper over a local WebSocket. The helper either
runs Nemotron on the CPU or submits recordings to the chosen service. An OpenAI-compatible
HTTP endpoint cannot take the place of the WebSocket connection.

1. In [`CMakeLists.txt`](../CMakeLists.txt), put the resource compiler, Visual Studio
   flags and Win32 libraries and tools inside `if(WIN32)`. Add a C++20
   library and test executable that also build with Apple Clang and GCC. Keep the existing
   Windows build commands and test coverage.
2. Share [session decisions](../src/session.cpp), [text stability](../src/commit_engine.cpp),
   [editing](../src/edit_buffer.cpp), [message encoding](../src/protocol.cpp), JSON and
   Unicode processing. Move logging and model downloads out of `kd_wire`, the library
   that both programs use to encode messages. Both features currently depend on Windows.
3. In [`src/util/utf8.cpp`](../src/util/utf8.cpp), use `char16_t` for UTF-16 conversion.
   Keep Windows wide strings at calls to Windows APIs. Keep UTF-8 byte offsets in the
   shared code and convert selection offsets when exchanging text with each native editor.
4. Separate the input decisions in [`src/hotkey.cpp`](../src/hotkey.cpp) from the Windows
   keyboard hook. Map native events to edit actions. Extract the audio converter from
   [`src/audio_capture.cpp`](../src/audio_capture.cpp) and test 44.1 and 48 kHz input
   against the protocol's 16 kHz mono, signed 16-bit little-endian output.
5. Keep the [session's target checks](../src/session.h) in place. Let each desktop
   identify a field and report whether it is still safe to write there. Keep Windows
   handles and privilege comparisons in the Windows implementation. Test the decisions
   with simulated focus changes before connecting a real keyboard or microphone.

Run the shared tests on every change using all three compilers. Keep the examples in
[`tests/fixtures/`](../tests/fixtures/) common to C++ and Python. The shared library needs
only the standard library. The proposed Linux client uses distribution packages for
desktop services. Document that exception to the [Windows build policy](../CONTRIBUTING.md)
when adding the Linux target.

## 2–3. Desktop development builds

Start each desktop with a fixed sentence and a delayed response. Check the destination,
edit a word and try to insert it. Repeat while changing fields at the last moment.
This reveals whether the input method works independently of speech quality or speed.

For speech testing, run the [Python reference server](../server/README.md) separately
on the same computer. From `server/` with Python 3.12 or later, start with
`python3 -m kvit_asr --listen 127.0.0.1:10402 --backend mock`. Connect the development
client to `ws://127.0.0.1:10402`. For a repeatable check, send 400 ms of silence before
2.4 seconds of sound so the detector can measure the background level. Expect scripted
previews, a final result and a `stopped` reply after the client sends `stop`.

For real speech, restart the server with `--backend openai-http` in place of
`--backend mock`. Add `--backend-opt base_url=http://127.0.0.1:10301` if a test service
is listening there without a key. Keep the WebSocket on loopback. Measure service delays
again with the bundled helper because the Python and C++ programs split long recordings
differently.

Give both clients settings for the shortcut, microphone and connection test. Show
whether the session is listening, finishing a phrase or waiting for edits. Keep the
timer for the end of a phrase separate from the timer that stops a whole session.

### Editing and resuming

Follow [the editing design](editing.md) §§3.2–3.3 and the sequence in
[`src/main.cpp`](../src/main.cpp) (`begin_editing` and `settle_pending_tail`).
On the first edit key or left click in the preview text, stop the microphone and make
**every visible word editable immediately**. Put the grey words into the draft exactly
as displayed, including the space before them, before applying the key or placing the
caret. Scrolling the preview leaves the microphone alone.

If Kvit added grey words to the draft, ignore all later partial and final results for
that phrase. Call `CommitEngine::abandon_utterance()` to clear the pending words and
timers so the next timer tick cannot append a second copy. If there were no grey words,
as when live preview is off, accept the outstanding final result. Append it without
moving the caret or selection. Editing can start in either case without waiting.

In both cases, send queued audio followed by a `discontinuity` message with
`reason="editing"` and `gap_ms=0` so the helper closes the phrase. When the user presses
the shortcut to resume, clear the selection, move the caret to the end, reopen the
microphone and report the measured pause in a second `discontinuity`. Append new speech
after the edited draft.

### Insertion and focus changes

| Situation | Required behavior for both clients |
|---|---|
| Shortcut pressed | Check the configured speech mode, permissions and focused field. Refuse password fields, blocked apps and locked sessions before opening the microphone. |
| Field cannot be identified | Offer a separate editor with an explicit start button. Explain that the user will need to copy the text. |
| Speech in progress | Show microphone state and display words the model may revise in grey until the user starts editing or the model confirms them. |
| Enter | Consume Enter, finish any phrase still awaiting recognition and recheck the original field immediately before inserting once. Never send Enter to the destination. |
| Click outside the preview | Let the click reach the app. End dictation and insert once only if the original field retains focus and passes the final check. If focus changes, follow the focus loss behavior below. |
| Esc | Close the microphone, discard the draft and ignore late results. Leave the document and clipboard alone. |
| Focus lost, field replaced or permission revoked | Stop capture, cancel the session and ignore late replies. Keep settled text in memory for an explicit Copy action. Never switch destinations automatically. |
| Delivery uncertain or partial | Explain what happened and retain the draft. Never retry automatically or send backspaces to repair the document. |

**Clipboard behavior differs deliberately from Windows.** Under [`editing.md`](editing.md)
§§4.6 and 10.3, Windows copies the draft to the clipboard when it loses the destination.
On Mac and Ubuntu, keep it in memory and offer **Copy** so switching windows cannot
overwrite something the user already copied. Once focus is lost, returning to the
original field does not authorize insertion. This also applies if the preview itself
takes focus. If only the caret position is missing, show a floating preview.

An outside click starts with a button press outside the preview, as in §5.2. Releasing
a selection drag outside the preview still completes the selection. If the desktop
doesn't report outside clicks, use field and focus notifications. If Kvit receives
neither a click nor a focus change, the session continues until the user finishes it
with Enter, cancels it or reaches the silence limit.

### Mac

Build a menu bar app with AppKit and connect it to C++ through Objective-C++. Try a
[nonactivating panel](https://developer.apple.com/documentation/appkit/nswindow/stylemask-swift.struct/nonactivatingpanel)
for the preview. Check whether clicks and keyboard edits leave the original field active.
Use [Accessibility](https://developer.apple.com/documentation/applicationservices/axuielement_h)
to identify the focused element, detect secure fields and test replacing the selected
text. Request [text bounds](https://developer.apple.com/documentation/applicationservices/kaxboundsforrangeparameterizedattribute)
where available. Test selection replacement and Undo before enabling insertion per app.

Register a configurable shortcut. Use [microphone input](https://developer.apple.com/documentation/avfaudio/avaudioengine/inputnode)
only during dictation. Explain [permissions](https://support.apple.com/guide/mac-help/change-privacy-security-settings-on-mac-mchl211c911f/mac)
as each becomes necessary. Test whether the chosen keyboard implementation also requires
Input Monitoring. Verify that denying or revoking permission releases captured keys and
leaves ordinary typing usable.

### Ubuntu

Use GTK for settings and the separate editor, [PipeWire](https://docs.pipewire.org/audio-capture_8c-example.html)
for audio and the [desktop shortcut portal](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.GlobalShortcuts.html)
to request a global shortcut. Provide a visible start button if the shortcut is unavailable.

[Wayland](https://wayland.freedesktop.org/docs/book/Protocol.html) limits access to other
apps' windows and global positions. Prototype an [IBus input method](https://ibus.github.io/docs/ibus-1.5/IBusEngine.html)
first. While it is selected, try showing the draft as unconfirmed text in the field,
processing edit keys and confirming the finished text through IBus. Test focus changes,
password hints, cancellation on focus loss and switching back to the usual keyboard layout.
Check that the app does not submit the draft automatically when focus changes.

If IBus cannot distinguish two fields in one window, test the desktop accessibility
interface [AT-SPI](https://gnome.pages.gitlab.gnome.org/at-spi2-core/libatspi/iface.EditableText.html)
for a specific editable field. Enable insertion only where Kvit can verify the field and
preserve the selection. Record keyboard-only editing separately if pointing at a word
cannot work. Do not require privileged input access.

## 4. Bundled speech helper and offline model

Replace the manually started Python server with a packaged `kvit-asrd` on each platform.
Keep the session, voice detection and transcription logic in [`src/asrd/`](../src/asrd/).
Port socket I/O, HTTP cancellation, logging, WAV file access and process supervision.
Use [URLSession](https://developer.apple.com/documentation/foundation/urlsessionwebsockettask)
on Mac and [libsoup](https://libsoup.gnome.org/libsoup-3.0/method.Session.websocket_connect_async.html)
on Ubuntu for client connections. Launch only the bundled executable, stop it on quit
and make a crash visible. The next shortcut should start a fresh session.

Store service keys in [Keychain](https://developer.apple.com/documentation/security/keychain-services)
or the [desktop secret service](https://gnome.pages.gitlab.gnome.org/libsecret/). Follow
[`src/translator.h`](../src/translator.h) and pass keys through a private pipe. Keep them
out of command lines, settings exports and logs. Show which service receives audio and
never switch speech modes automatically.

Microsoft publishes [ONNX Runtime GenAI 0.20.0](https://github.com/microsoft/onnxruntime-genai/releases/tag/v0.20.0)
for both targets. During each desktop prototype, try the [existing Nemotron model](copilot-speech-model.md)
with the matching runtime on that CPU. Replay the same short and long recordings at
speaking speed. Record cold start, time to first words, delay after speech ends, peak
memory and whether decoding keeps up for a minute. If it falls behind, keep service
mode available and revise the offline estimate before promising a release date.

For distribution, replace Windows DLL loading and the [Windows downloader](../src/model_download.cpp).
Require an explicit model download and verify every file against its expected checksum.
Disable runtime telemetry before initialization and test for outbound connections during
local recognition. Verify that incomplete downloads, damaged files and an unavailable
service each give a clear error without opening a different speech route.

## 5. Distribution and release criteria

Package a signed Mac app with its helper and runtime libraries, then follow
[Apple's notarization process](https://developer.apple.com/documentation/security/notarizing-macos-software-before-distribution).
Build an Ubuntu `.deb` with declared dependencies and input method registration.
Exercise installation, first launch, upgrades, permission changes and removal from a
clean profile on each system. Neither release should require a Python installation.
Keep the Windows release job independent.

Publish a table by OS version, desktop, app version and field type. Start with TextEdit
or GNOME Text Editor, a browser form, a rich text web editor, VS Code and a terminal.
Record direct insertion, manual copy, refusal or untested for each case. Include keyboard
and mouse editing results. Leave untested combinations out of support claims.

- **Destination safety.** Automate focus changes between two fields, windows and apps
  before Enter, during the final response and after cancellation. Close and reopen a
  document and deliver a reply from the old session. Require zero writes to a different
  field, zero duplicate insertions and zero unintended submissions.
- **Editing.** Correct a grey word, advance the timer and deliver a late revision and
  final result for the same phrase. The correction must survive exactly once. Repeat
  with live preview off and verify that the final words appear after the draft without
  disturbing the selection. Test outside clicks both within the original field and
  into a different field.
- **Text fidelity.** Compare the result with the edited draft, including selections,
  accented letters, combining marks, emoji, right-to-left text and line breaks. Verify
  that switching apps during editing cannot change the clipboard without a Copy action.
- **Recovery.** Remove the microphone, lock and unlock, suspend and resume, interrupt
  the service, kill the helper and overload the audio queue. Require visible errors for
  lost audio, bounded queues per [protocol §9](protocol.md) and a usable next session.
- **Privacy and daily use.** Check files, logs and network traffic in both modes.
  Require that Kvit saves neither recordings nor transcripts to disk and makes no
  external connections during offline dictation. Keep drafts in memory for the first
  release and disclose that quitting loses them. Test different display scales and two
  monitors. Use each build daily for a week and add regression cases for failures before
  advertising support.

## Feasibility log

**2026-12-28 · Initial proposal and partial results.** Under Ubuntu with GCC 13, 372
selected C++ tests passed in a temporary build. It used explicit 16-bit characters for
UTF-16 and compiled the input filter separately from the Windows hook. The Python
reference server passed 465 tests. Six were skipped for Windows pipes, a missing
Silero model and a known difference in Korean character boundaries.

Two local WebSocket sessions returned previews and a final result using generated audio.
One used scripted text and the other used a test HTTP service that returned a fixed
sentence. These checks did not exercise a desktop, a real microphone or Nemotron.
The repository's normal CMake build still requires Windows.

### Linux test recipe for milestone 1

Run this block from the project root in a Linux shell with Python 3 and G++ 13.3.
The source and test files match revision `b71212fad8ed`. The line numbers below refer
to that revision. The script builds in a temporary directory and leaves the checkout
unchanged.

The experiment substitutes `std::u16string`, `std::u16string_view` and `char16_t` for
their wide character equivalents in copies of the UTF-16 conversion code and its tests.
From `src/hotkey.cpp` it keeps lines 39–53 and 90–1183, then closes the namespace.
This includes the input filter and omits the Windows header, Windows key constant
checks and system hooks. The tests exercise simulated key events.

```bash
python3 - <<'PY'
from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory

with TemporaryDirectory() as directory:
    tmp = Path(directory)
    (tmp / "util").mkdir()
    for name in ("src/util/utf8.h", "src/util/utf8.cpp", "tests/test_utf8.cpp"):
        src = Path(name)
        dest = tmp / ("util/utf8.h" if src.suffix == ".h" else src.name)
        text = src.read_text(encoding="utf-8")
        text = text.replace("std::wstring", "std::u16string")
        dest.write_text(text.replace("wchar_t", "char16_t"), encoding="utf-8")

    lines = Path("src/hotkey.cpp").read_text(encoding="utf-8").splitlines()
    assert lines[52] == "namespace kd {" and lines[1182] == "}"
    part = lines[38:53] + lines[89:1183] + ["}"]
    (tmp / "input_filter.cpp").write_text("\n".join(part) + "\n", encoding="utf-8")

    run([
        "g++", "-std=c++20", "-I" + directory, "-Isrc", "-Itests", "-fmax-errors=3",
        tmp / "utf8.cpp", "src/util/json.cpp", "src/protocol.cpp",
        "src/commit_engine.cpp", "src/session.cpp", "src/edit_buffer.cpp",
        "src/listening_note.cpp", "src/asrd/stability.cpp",
        "tests/test_main.cpp", "tests/test_harness.cpp", tmp / "test_utf8.cpp",
        "tests/test_json.cpp", "tests/test_framing.cpp", "tests/test_protocol.cpp",
        "tests/test_commit_engine.cpp", "tests/test_session.cpp",
        "tests/test_edit_buffer.cpp", "tests/test_listening_note.cpp",
        "tests/test_fixtures.cpp", "tests/test_hotkey.cpp",
        "tests/test_asrd_stability.cpp", tmp / "input_filter.cpp",
        "-o", tmp / "kd_tests",
    ], check=True)
    run([tmp / "kd_tests", "--fixtures", "tests/fixtures"], check=True)
PY
```

Expect 372 tests, 5,104 checks and zero failures at that revision. Milestone 1 should
run these suites through CMake without copying or rewriting source files.
