# kvit-dictate

Dictation for Windows that lets you fix the words before they are typed. Press **Win+Y** and
talk: the words appear in a small pill beside your cursor while you speak, you can click a
misheard word in the pill and correct it, and **Enter** types the result into whatever field has
focus. The speech model runs on this PC's CPU, or on a speech server of your own: anything that
serves the OpenAI-compatible `POST /v1/audio/transcriptions`.

<!--
  The 30-second clip goes on the empty line below this comment. In GitHub's web editor, drag the
  .mp4 onto that line: GitHub uploads it and writes a https://github.com/user-attachments/assets/…
  link there, and plays it inline as long as the link stays on a line of its own. A video in a
  repository on a free GitHub plan may be at most 10 MB.
-->

**[Download kvit-dictate for Windows](https://github.com/kvit-s/kvit-dictate/releases)**: the
newest `kvit-dictate-<version>-setup.exe` on that page. Windows 10 (1809 or later) or 11, x64.
Free and open source, with no account and no telemetry. It is not code-signed, so Windows warns
about it twice on the way in, and the steps below go through both warnings.

## Install

1. **Download** `kvit-dictate-<version>-setup.exe` from the
   [releases page](https://github.com/kvit-s/kvit-dictate/releases).
2. **Edge says the file "isn't commonly downloaded".** In Edge's download list, point at the
   file, press **…** and then **Keep**. Edge asks once more, *Make sure you trust
   kvit-dictate-…-setup.exe before you open it*: press the arrow beside **Delete** and choose
   **Keep anyway**.
3. **Open the file. Windows says "Windows protected your PC".** Press **More info**, check that
   the app is the file you downloaded and the publisher is *Unknown publisher*, then press
   **Run anyway**.
4. **The installer.** Choose **Install for me only (recommended)**: it installs into your own
   profile and asks for no administrator rights. Accept the licence, press **Next** through the
   remaining pages (the first of them says what the program does to your machine, as
   [the section below](#what-it-does-to-your-machine) does), and press **Finish**, which starts
   kvit-dictate.
5. **Settings opens by itself, on "On this PC (recommended)".** Press **Download speech model**
   (728 MB, once). If you have a speech server, choose **A speech service** instead, type its
   address, such as `http://your-gpu-box.lan:10301`, and press **Test**. Then press **OK**.
6. **Dictate.** Click into any text field, press **Win+Y** and talk. Click a word in the pill to
   correct it, press **Win+Y** to go on talking, and press **Enter** to type the text in, or
   **Esc** to throw it away.

If Windows says *Smart App Control blocked an app that may be unsafe* instead of the screen in
step 3, there is no **Run anyway**: while Smart App Control is on, Windows runs only programs that
are signed or that it already knows, and kvit-dictate is neither.

The same release has a portable ZIP, `kvit-dictate-<version>-win-x64.zip`. Unpack it anywhere
and run `kvit-dictate.exe`; Windows shows the screen in step 3 for it too.

---

## Two ways to turn speech into text

**On this PC** runs NVIDIA's Nemotron speech model, the one VS Code and Copilot CLI use for voice,
on your CPU. Nothing you say leaves the computer and there is no server to run. Words appear
while you speak, and each sentence is final about a third of a second after you stop, on a fast
desktop CPU. It is English only, and it writes "uh" and "um" when you say them.

**A speech service** is one you run or rent: anything that serves `/v1/audio/transcriptions`.
It is faster and better on technical vocabulary, and your audio crosses the network to it.
**Test** connects for real and tells you what answered: the model, the mode and the round-trip
time. For a hosted service that wants a key, such as OpenRouter, put the key in **API key**,
where it is stored encrypted. [`docs/setup.md`](docs/setup.md) is how to get a service, and what
one costs in privacy and features.

There is nothing else to start and no Python to install. kvit-dictate ships with
`kvit-asrd.exe`, a translator that speaks the app's own protocol on one side and, on the other,
`/v1/audio/transcriptions` or the Nemotron model; the app launches it, supervises it, and stops
it when you quit. **Test** starts a private copy and completes the real handshake with it, so a
green Test means the whole path answered: the app, the translator and your service.

Until you have chosen This PC or a speech service, **the hotkey does not open your microphone**,
the pill does not appear, and the tray says why. A dictation tool that silently recorded into
nothing would be worse than one that refuses.

---

## What it does to your machine

Two of these look, to an antivirus scanner, exactly like the things malware does. You should hear
it from the program before you hear it from Defender.

* **It reads every keystroke.** A global low-level keyboard hook is how the hotkey works in
  whatever application you are typing into. That hook sees every key you press, everywhere. It is
  used to recognise one chord, and — while you are dictating — to let you edit the pill's text
  before it is typed in. Keystrokes are never recorded, never stored and never sent anywhere.
* **It types into other applications.** That is the entire product: it synthesises keystrokes into
  the window that has focus. It refuses to do so into password fields, into windows running with
  higher privileges than it has, and into applications you tell it to leave alone.
* **It opens your microphone while you hold the hotkey**, and sends that audio to the speech
  model you chose — on this PC, or the server you configured. Nothing is recorded before you
  press the hotkey, and nothing is sent anywhere else.

The source is public and this build is not code-signed. Decide accordingly.

## Privacy, exactly

Kvit Dictate has no cloud service, telemetry or account.

**Dictation recordings are off by default.** Under Settings → Advanced settings →
Dictation recordings, you can save audio and transcripts, then select a webcam to
save the full camera view alongside them. Kvit Dictate uses the camera only during
dictation and pauses it while you edit. It does not send video to the speech service.
The tray menu shows recording status. Choose **Do not record this session** to
remove the current recording, including audio. Esc discards the video and leaves
the normal audio history in place. [Recording files and storage limits](docs/webcam-dictation.md#recording-files)
include the extra space needed for video.

Kvit prefers 720p by default. Select **Prefer 1080p video when available** for
more detail. During recording Kvit asks the camera to maintain its frame rate
in low light, which can make the picture darker. Open **Recording summary**
from the tray to see the measured camera rate, start delay, audio duration,
time paired with video and disk usage. Select recordings to label the voice and
background separately. For a quiet whisper in a noisy room, choose **Whispered**
and **Noisy**. Kvit saves these labels beside the recording for later comparisons.

**Updates are asked about, never installed behind your back.** Once a day the app asks GitHub's
release list whether a newer version exists; the request carries nothing but the version number.
If there is one, a notification says so, and it is downloaded, checked against the release's
`SHA256SUMS.txt` and installed only when you press **Install now**. The tray's **Check for
updates…** does the same on demand. Turn the daily check off in Settings, under General.

**With This PC, your audio never leaves the computer.** The recogniser runs inside `kvit-asrd.exe`
on this machine, and the only network use is the one-time model download when you press
**Download speech model**: two HTTPS requests to Microsoft's model catalog, and every file is
checked against a SHA-256 built into the program. The engine it runs on, Microsoft's
onnxruntime-genai, contains a usage reporter; kvit-dictate switches it off before the engine is
loaded, and a watch on the process's connections saw none
([`docs/copilot-speech-model.md`](docs/copilot-speech-model.md) §5).

**With a speech service, your audio does cross the network**, to the server you named and
nowhere else — unencrypted, and to a server that does not ask who you are. Run it on a network
you control. [`docs/protocol.md`](docs/protocol.md) §2.8 is the long version, and `wss://` works
if you put a proxy with a certificate in front of your server.

---

## Where it installs

* **Installer**: per-user, into `%LOCALAPPDATA%\Programs\kvit-dictate`, with no administrator
  prompt. That is deliberate: the first thing this program does is register a global keyboard
  hook, and an elevation prompt on top of that is the wrong way to ask for trust.
* **Portable ZIP**: unpack it anywhere and run `kvit-dictate.exe`.

**Why SmartScreen warns.** The binary is unsigned, and an unsigned program that hooks the
keyboard and synthesises input is exactly what SmartScreen exists to warn about. If you install
it anyway, that is a decision you are making on purpose rather than a step you are clicking past.

Nothing is written outside your own user profile:

```
the program   %LOCALAPPDATA%\Programs\kvit-dictate
settings      %LOCALAPPDATA%\kvit-dictate\settings.json
logs          %LOCALAPPDATA%\kvit-dictate\logs
```

## Dictating

**Press Win+Y.** A small pill appears near your caret and fills with what you are saying.
What you say waits in the pill, where you can fix it with the keyboard or the mouse, and is
pasted into your document once, when you finish.

* **Press Enter** to finish. The pill's text is pasted in. The Enter itself goes no further, so
  in a chat box or an agent's prompt, press Enter once more to send what was pasted.
* **Fix a word while you dictate.** Click in the pill, or press an arrow key or Backspace: the
  microphone closes and the pill becomes a text box you edit with the keyboard and mouse as
  usual. **Press Win+Y** to open the microphone again; new words go at the end. While the
  microphone is open, Win+Y does nothing.
* **Press Esc** to throw the session away. Nothing is typed.
* **Stop talking** and the session ends on its own after a pause you control (Settings →
  Dictation → *Stop listening after this much silence*). There are two separate timers — one ends
  a sentence, one ends the whole session — and conflating them is the single most common
  misreading of this UI, which is why the sentence one is on the Advanced page.
* **Rather have the words typed as you speak?** Settings → Dictation → **When I speak** →
  *type it as I speak*. Nothing waits in the pill then, so there is nothing to edit there.
* The tray icon says whether the microphone is open, in words and in shape: the microphone glyph
  is filled when it is open and hollow when it is not, so it does not depend on telling two
  colours apart.

The hotkey is configurable (Win+J, Win+O, F13–F24, right Ctrl, CapsLock and others) in
Settings → Dictation.

### Hold to talk

Tick **Hold to talk** in Settings → Dictation and the hotkey stops toggling: the microphone is
open only while you hold the key, and letting go finishes the session and types the text into
your document. Transcription still runs while you talk — releasing the key is what sends the
result to the application, not what starts the work.

Releasing any part of the chord counts as letting go, so a binding you can comfortably hold with
one finger — F13–F24, right Ctrl, right Alt or CapsLock — suits this better than a Win-key
combination. Everything else is unchanged: Esc still throws the session away, and clicking
somewhere else still ends it.

## When it does not work

| What you see | What it means |
|---|---|
| Tray says *no server configured* | Settings → Speech recognition. Nothing works until this is set. |
| Pill says *Speech service cannot be reached (your-gpu-box.lan:10301)* | Your speech service did not answer: the machine is off, the service stopped, or the address changed. What was transcribed before it went has been typed; the words you were saying when it went have not, and with the corpus on their audio is kept. There is nothing to restart — the next Win+Y tries again — and kvit-dictate does not switch to **On this PC** on its own. [`docs/setup.md`](docs/setup.md) §1 has the details. |
| Tray says *Speech service cannot be reached (…); retrying in N s* | The same, found while connecting. It retries by itself, waiting 1, 2, 4 … up to 30 s between attempts, and Win+Y retries at once: if the service is back, dictation starts. |
| Tray says *the server is not answering; retrying in N s* | The translator itself stopped answering. It is restarted and retried the same way; the log says why. |
| **Test** says `connect_timeout` | Nothing answered: wrong address, machine off, or a firewall. |
| **Test** says `connect_refused` | Something answered and said no: the server is not running, or not on that port. |
| **Test** says *answered HTTP 200 instead of upgrading* | The URL points at an HTTP API, not the WebSocket endpoint. |
| **Test** says `server_busy` | Someone else is using that server. |
| Tray says *this window cannot be dictated into* | A password field, an elevated window, or an application listed as unsupported. [`docs/supported-targets.md`](docs/supported-targets.md) says where this works and where it does not. |
| Text lands in the wrong place | The caret anchor was wrong. Settings → Advanced settings → The pill → Show, and see `plan.md` §1.5, which is honest about where anchor estimation fails. |
| Nothing at all happens on the hotkey | Another program owns that chord. Pick a different one in Settings → Dictation; F13–F24 are almost always free. |

Logs are at `%LOCALAPPDATA%\kvit-dictate\logs` and contain no recognised text unless you turned
that on. `kd_probe --server <url>` runs the same check the Test button does, from a command line,
and its output is the useful thing to attach to a bug report.

---

## How it works

The authoritative design document is [`plan.md`](plan.md); the narrower "what shipping requires"
document is [`release-plan.md`](release-plan.md). Where either disagrees with this README, it
wins.

### Two halves and a published contract

```
┌─────────────────────────────┐            ┌──────────────────────────────┐
│  kvit-dictate.exe (C++)     │            │  any conforming ASR server   │
│                             │  WebSocket │                              │
│  • global hotkey            │  ws:// or  │  • VAD / endpointing         │
│  • WASAPI mic capture       │  wss://    │  • streaming decode          │
│  • session state machine    │◄──────────►│  • stability computation     │
│  • anchor estimation        │  binary    │  • partial/final emission    │
│  • commit engine            │  frames    │                              │
│  • overlay / injection      │  + JSON    │  (yours, or server/ here)    │
│  • tray + settings          │            │                              │
└─────────────────────────────┘            └──────────────────────────────┘
```

Almost nobody runs one of those, and everybody's GPU box already speaks
`/v1/audio/transcriptions`. So the installer ships the right-hand box too, and since November 2026
it is the only server the app connects to (`server/` here is the bench's reference server):

```
┌──────────────────────┐         ┌──────────────────────┐        ┌────────────────────┐
│  kvit-dictate.exe    │   ws    │   kvit-asrd.exe      │  HTTP  │  your ASR service  │
│                      │ ──────► │                      │ ─────► │                    │
│  hotkey, capture,    │127.0.0.1│  protocol server     │        │  /v1/audio/        │
│  session, commit,    │ ◄────── │  endpointing (VAD)   │ ◄───── │    transcriptions  │
│  injection, overlay  │  frames │  stability, WAV      │  JSON  │                    │
└──────────────────────┘         └──────────────────────┘        └────────────────────┘
      ~1.2 MB                       headless, no Python                yours
```

`kvit-asrd.exe` is built from this repository, needs no Python and no runtime, and is launched
and supervised by the client on a loopback port it chooses. It is a *translator*, not a
recogniser: it still owns no ASR. The protocol between the two halves is unchanged — the
translator is a conforming server like any other, which is the test of whether the boundary was
drawn in the right place, and it passes.

[`docs/protocol.md`](docs/protocol.md) is the contract, it is licensed Apache-2.0, and it is
written to be implementable by someone who has never spoken to its author. §15 is a complete
worked example of a conforming server in about 400 lines of Python standard library, and that
example is executed by the test suite rather than merely printed.

The client owns capture, the hotkey, the session machine, the commit engine, injection, the
anchor and the overlay. It owns **no ASR of any kind**. Recognition, endpointing and stability all
live behind the endpoint you configure.

### Three commitments that shape everything else

1. **Committed text is never repaired.** Every byte typed into your document must remain a prefix
   of every later hypothesis. Streaming ASR revises what it already said; `Win+H` can hide that
   because it owns its own text box, and this cannot, because it is typing into someone else's
   document. Replaying a revision means sending backspaces into an arbitrary application, where
   backspace can navigate a browser, dismiss an autocomplete, or eat a terminal prompt. So
   revisions are absorbed in the overlay *before* commit, and a hypothesis that contradicts
   committed text is logged and counted, never applied. (`plan.md` §1.4, `docs/protocol.md` §8)
2. **A late message can never reach the wrong window.** Every message carries a `session_id`, and
   anything naming a session that is not the current one is dropped — not clamped, not queued.
   (`docs/protocol.md` §7)
3. **Nothing is persisted and nothing is sent that you did not ask for.** No transcripts or audio
   by default, no telemetry, no cloud fallback, no model download at run time. (`plan.md` §1.9)

### Source layout

```
src/
  main.cpp            tray, message loop, lifecycle          (the single-threaded serialisation point)
  translator.{h,cpp}  launching and supervising kvit-asrd    ← job object, fixed image path
  asrd/               kvit-asrd.exe: the translator          ← RFC 6455 server, VAD, stability, HTTP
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
tools/probe/          Phase 0B measurement harness; also `--server <url>`, the Test button's twin
tools/nemotron-probe/ timing the Nemotron model on recorded sessions, in Python
tools/testtarget/     controlled target: edit, richedit, multiline, password, RTL
tests/                kd_test harness + suites + shared protocol fixtures
server/kvit_asr/      the reference server: ws, session, stability, vad, backends/
bench/                corpus recorder, experiment matrix, metrics
```

**A convention worth knowing before reading any header:** no header in `src/` includes
`<windows.h>`. Windows handles cross module boundaries as `uintptr_t`, and geometry as the plain
structs in `anchor.h`. This is not portability theatre — the client is Windows-only and always
will be — it is what keeps the pure-logic modules compilable and testable without dragging the
Win32 surface into every test translation unit.

### Why there is no macOS version

The client is not portable and porting it is not a packaging task: `src/` is `WH_KEYBOARD_LL`,
WASAPI, `SendInput` with UIPI integrity comparison, `BitBlt` caret hunting, DirectWrite, layered
windows, `Shell_NotifyIcon`, DPAPI and WinHTTP. On macOS every one of those is a different API,
and the two hardest — global hotkeys and synthetic keystrokes into another app — sit behind
Accessibility and Input Monitoring permissions that change the shape of the product. A Mac
version is **a second client against the same protocol**, which is a real and attractive project
and is not this one. The published protocol is what makes it possible without asking anybody.

---

## Building

Visual Studio 2022 with the C++ toolchain, and CMake ≥ 3.24. There are **no third-party C++
dependencies** — no Qt, no nlohmann/json, no Catch2, no fmt. If a build step ever wants to
download something, that is a bug.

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

A release build, staged and packaged:

```powershell
packaging\windows\build-release.ps1
```

It refuses to package a red build, and it checks the executable for dynamic-CRT imports —
because a silent revert from `/MT` produces an installer that works on the build machine and
fails on a clean one.

A published release runs the same script on a GitHub Windows machine. Pushing a tag `v<version>`
that matches `CMakeLists.txt` (`v1.1.0`, or `v1.1.0-rc1` for a pre-release) makes
`.github/workflows/release.yml` build, test and attach the installer, the ZIP and
`SHA256SUMS.txt` to a new release. Run that workflow by hand from the Actions tab to build without
publishing anything.

### Cross-language conformance fixtures

`tests/fixtures/protocol/` holds 20 cases read by **both** the C++ suite and the Python suite.
Neither may keep a private copy: the point is that a disagreement between the two implementations
shows up as a failing shared fixture rather than as garbled text in someone's document
(`docs/protocol.md` §12).

---

## Status

Honest, and specific about what has and has not been run.

| Area | State |
|---|---|
| **Protocol** | Published, Apache-2.0, two transport bindings over one framing layer. Concurrency and model discovery answered (§2.7, §5.1). 20 shared fixtures run by both endpoints, plus a worked example server that the suite executes. |
| **Client** | Every module under `src/` implemented and wired together. 494 tests. The whole path — hotkey, microphone, session, commit, injection, finalisation — has been executed against a real target. |
| **Transport** | WebSocket, through WinHTTP, verified end to end against a server written only from the specification. The named-pipe binding survives for the bench. |
| **Reference server** | Implemented: `ws`, session, stability, VAD, and backends for mock, sherpa-onnx, zipformer, whisper, faster-whisper and openai-http. 449 tests. Two have run against real audio. |
| **Configuration** | Server address, optional model, a Test button that opens a real connection, and a no-server state with words in it. |
| **Packaging** | One 1.16 MB executable, static CRT, icon, version block, application manifest. Both artefacts build: the portable ZIP and the per-user installer. The v1.0.0-rc5 installer has been installed in Windows Sandbox from an Edge download (2026-12-11), and starts. |
| **Signing** | ❌ **Not done, and the largest risk in the release.** No certificate exists. An unsigned binary that hooks the keyboard earns a SmartScreen warning at best. |
| **Clean-VM test** | ⚠️ Partly done, in Windows Sandbox on 2026-12-11: Edge's download warning, then SmartScreen's "Windows protected your PC" for a file marked as downloaded from the internet, then the installer. The sandbox runs without Defender, and Edge left no such mark there, so the gate, a browser download with the mark intact and Defender and SmartScreen at defaults, is still not met. |
| **Phase 0B measurements** | ⚠️ 11 of 162 cells, all against `tools/testtarget`. Until an operator runs the rest, `docs/supported-targets.md` is a template rather than evidence. |
| **No-server dictation** | ⚠️ **This PC** is Nemotron since 2026-11-23: `kvit-asrd --backend nemotron`, with onnxruntime-genai in `nemotron\` (≈ 33 MB) and the 728 MB model downloaded from Settings. Verified on an i7-14700K, CPU only, on recorded sessions through the real translator and client code (`tests/test_asrd_nemotron.cpp`). Not yet dictated with live through the app, and not yet run on any other machine. Windows speech, which this replaced, is removed. |
| **Real-model dictation** | ⚠️ Runs against `openai-http` and `nemotron`. The four backends that need a model on disk and an environment that does not exist yet still have not. |
| **Text normalizer** | ⚠️ Implemented, off by default, never used in real dictation. The first measurement caught the model rewriting `llama.cpp` as `LLMCpp`; the guard rejects it. |

---

## Licensing

Two licences, deliberately:

| Path | Licence |
|---|---|
| `src/`, `tests/`, `tools/` — the Windows client | **MPL-2.0** ([`LICENSE`](LICENSE)) |
| `docs/protocol.md`, `server/`, `bench/` — the protocol and the reference server | **Apache-2.0** ([`LICENSE-APACHE`](LICENSE-APACHE)) |

Copyleft where the value is, permissive where the adoption is: the point of publishing the
protocol is to get other people writing servers, and a spec nobody can read without first reading
a licence does not spread.

Contributions are welcome and there is a contributor agreement — including a plain statement of
why it asks for more than the outbound licence does. See [`CONTRIBUTING.md`](CONTRIBUTING.md) and
[`docs/cla.md`](docs/cla.md).

## Reading order

1. [`docs/setup.md`](docs/setup.md) — if you just want it working.
2. [`plan.md`](plan.md) — the design, and the reasoning behind each decision that could have gone
   another way. §1.4 (the commit invariant) and §1.5 (anchor estimation, including an honest list
   of where it fails) are the two that most affect how the code reads.
3. [`release-plan.md`](release-plan.md) — what shipping to other people required, and what was
   deliberately left out.
4. [`docs/protocol.md`](docs/protocol.md) — normative for both endpoints. §15 if you are writing a
   server.
5. [`bench/CANDIDATES.md`](bench/CANDIDATES.md) — which models are real, what they need, and why
   the shortlist is four entries.
6. `src/*.h` — each header states its responsibility, the `plan.md` section it implements, and its
   **threading contract**. Those contracts are not boilerplate: the keyboard hook must never block
   or Windows silently unhooks it, the WASAPI callback runs under a latency budget, and the pure
   state machines are single-threaded on purpose.
