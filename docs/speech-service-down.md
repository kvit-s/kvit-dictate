# When the speech service cannot be reached

Written 2026-12-03, for progress.md §6 item 3. Section 1 is what the code did before this
change, with the evidence for each line; section 3 the options; section 4 what was chosen on
2026-12-04 — **B, no fallback, clear messages** — and what was built.

"The service" is the address in Settings → Server (for example `http://your-gpu-box.lan:10301`).
The app never talks to it directly: it starts `kvit-asrd.exe` (the translator), connects to that
once, and keeps that connection between dictations. The translator checks the service when the
connection is made, and after that sends one HTTP request per utterance (more with live preview).

## 1. What happened before 2026-12-04

| Moment | What the pill and tray show | Text so far | Audio (corpus on) | Restart? |
|---|---|---|---|---|
| **Service down when the app connects** (start-up, or after any earlier failure) | No pill. Tray icon turns red, tooltip *"the server is not answering; retrying in N s"*. The real reason (*"cannot reach the transcription endpoint … there is no local fallback"*) is only in the log. | — | — | No |
| **Hotkey pressed while it waits to retry** | Nothing on screen: the microphone is not opened and no pill appears. The log says *"hotkey pressed while the connection is dead; nothing to wait for"*. | — | Nothing recorded | No |
| **Hotkey pressed during a retry** (each retry takes 10 s, see §2.1) | Pill *"Loading model…"*, microphone closed, press held. When the retry fails the press is dropped; by the code, the pill is left saying *"Loading model…"* (not seen on screen). | — | Nothing recorded | No |
| **Service dies in the middle of a session** | Pill shows *"Listening"* while requests fail. When the session gives up, the pill flags *"⚠ WinHttpSendRequest failed"* and is hidden in the same millisecond, so it just disappears. Tray goes back to idle. | Kept: utterances already transcribed reach the document (end-of-session cadence delivers its buffer on the way out). The utterance in flight is lost, unless live preview had already shown its words, in which case those are kept. | Kept: the whole recording, including the lost utterance | No |
| **Next press, service still down** | Starts normally (*"Listening"*), then ends the same way, often sooner (§2.3). | as above | as above | No |
| **Service comes back** | Mid-session case: the next session simply works, on the same connection. Down-at-connect case: the next retry (after up to 30 s, plus 10 s) becomes ready, from the same `kvit-asrd`. | — | — | **No** |

How the session gives up: a failed preview request is skipped; the final request for an
utterance is tried three times, 250 ms apart; if no words of that utterance were ever shown, the
session ends with `decode_failed`, otherwise it ends after 8 failures in a row
(`src/asrd/session_server.cpp`, `on_decode_failure`).

### Evidence

* **Real outage, 3 November** (app log, read from a copy): session s6 at 10:07:01; preview
  requests failed from 10:07:03.9; the flush failed three times and the session ended at
  10:07:08.3 with `decode_failed`, *"WinHttpSendRequest failed"*. The pill flag and *"dictation
  finished"* share the timestamp 10:07:08.424. The corpus kept 6.6 s of audio. The next press, at
  10:07:29, failed after 5.5 s. At 11:06 a 194 s session worked with no restart.
* **New test, in-process translator and the app's own connection code**
  (`tests/test_asrd_session.cpp`, `a_service_that_dies_mid_session_ends_it_and_the_next_one_works_when_it_returns`):
  the first utterance's text arrives; the service is stopped; the second utterance gets
  `decode_failed` (not fatal) and `stopped(error)` 6.6 s later; the connection stays up; the
  service is restarted on the same port and the next session on that connection is transcribed.
* **New test, the real `kvit-asrd.exe`**, launched from the same settings the app uses but with
  a closed loopback port as the address (`tests/test_translator.cpp`,
  `a_service_on_a_closed_port_is_refused_until_it_listens_without_a_relaunch`): two connections
  are each refused after **10.0 s** with *"cannot reach the transcription endpoint at
  http://127.0.0.1:41581 … there is no local fallback"*; a service is then started on that port
  and the third connection is ready, from the same process.
* The rest is from reading `src/main.cpp` (`begin_dictation`, `on_sidecar_lost`,
  `schedule_reconnect`, `finish_dictation`), `src/session.cpp` and `src/overlay.cpp`.

**Not done:** the app itself was not run. The installed kvit-dictate is running on this PC, and
a second copy hands itself over to the running one, so it could not be started with a
throwaway settings file without touching it.

## 2. Defects found on the way

1. **A refused port takes 10 s, not milliseconds.** `HttpClient::probe_tcp`
   (`src/asrd/http.cpp`) waits for the socket to become writable, but Windows reports a refused
   connect in the *exception* set, so `select` runs out its whole 10 s timeout. Every retry
   therefore spends 10 s in *"Loading model…"*.
2. **The pill vanishes at the moment it names the failure.** The `decode_failed` flag and
   `finish_dictation`'s `overlay_->hide()` happen together.
3. **The failure count runs across sessions.** It is reset only by a success, so on 3 November
   the second session's first failure was counted as the 6th and it ended after 5.5 s.
4. **A press while waiting to retry does nothing visible**, and a press dropped after a failed
   retry leaves *"Loading model…"* on the pill (code reading).
5. **The retry delay doubles twice per failure.** Both the `error` and the closed socket
   schedule a retry; the 28 August log has *"in 1000 ms"* and *"in 2000 ms"* 133 ms apart.

## 3. What it could do instead

On this PC today the Nemotron model is not downloaded (`%LOCALAPPDATA%\kvit-dictate` has no
`models` folder) and the installed app predates it, so a fallback here needs the 728 MB download
first. Without the model, every option below behaves like B.

**A. Fall back to This PC, inside the translator, and say so (recommended).**
* Down when the app connects: the translator becomes ready on Nemotron instead of refusing.
* Dies mid-session: on the first request that gets no answer (cannot connect, timeout, or a
  5xx), the utterance in hand is decoded again on Nemotron from the audio the translator already
  holds, so nothing said is lost; the rest of that session stays on This PC.
* The pill carries a line for the whole session, *"Speech service cannot be reached — This PC
  (Nemotron) is transcribing"*, and the tray says the same. Each result names the recogniser
  that produced it (a new optional field on `partial` and `final` in `docs/protocol.md`), and
  the corpus records it.
* The next session tries the service again; a background check keeps that from delaying the
  press. No restart.
* An answer the service does give — a refused key, an HTTP 4xx — is still reported, not hidden.
* A Settings checkbox, *"If the service cannot be reached, use This PC"*, on by default once the
  model is downloaded.
* Cost: the model loads on first use (once per run of the app) and then stays in memory.

**B. No fallback; just be honest about it.** The pill stays up and says *"Speech service cannot
be reached (your-gpu-box.lan)"* instead of vanishing, a press while it is down shows the same line
instead of nothing, and the audio stays in the corpus. Retries carry on as now.

**C. Fall back only when a session starts.** If the service is down at the press, the session
runs on This PC; a session already running when the service dies ends as in B. Simpler, but the
utterance in flight is lost.

All three would fix §2's five defects.

## 4. Decided: B, and what was built (2026-12-04)

No fallback. When the speech service does not answer, dictation stops, the pill says so in one
line, and the next press tries again. Nothing needs restarting.

| Moment | Now |
|---|---|
| Service down when the app connects | The translator refuses the connection with `service_unreachable` in about 2 s rather than 10. The tray says *"Speech service cannot be reached (host); retrying in N s"*, and the retries go 1, 2, 4 … 30 s. |
| Hotkey while waiting to retry | The retry happens at once and the press is held for it. The pill says *"Speech service cannot be reached (host) — trying again…"*; the microphone stays closed. If the service answers, dictation starts. If not, the pill says *"Speech service cannot be reached (host)"* for 10 s. |
| Service dies mid-session | The translator ends the session with `service_unreachable` instead of `decode_failed`. The pill comes back after the session closes and says *"Speech service cannot be reached (host)"* for 10 s; text already transcribed is delivered as before; the corpus recording gets an `error` event. The next session starts with its own count of eight failures. |
| Service comes back | The next press or retry finds it. The notice goes as soon as the service answers. |

"Cannot be reached" is: no connection, a timeout, or HTTP 502/503/504. A refused key or an HTTP
500 keeps its own message.

| Piece | File |
|---|---|
| `StatusCode::Unreachable`, for a host that did not answer | `src/util/result.h` |
| The probe reads `select`'s exception set; failures in words | `src/asrd/http.cpp` |
| Unreachable classification and wording | `src/asrd/backend_openai.cpp` |
| `service_unreachable` at load and in a session; the per-session count | `src/asrd/connection.cpp`, `src/asrd/session_server.cpp` |
| The new code | `src/protocol.h`, `src/protocol.cpp`, `server/kvit_asr/protocol.py`, `docs/protocol.md` §11.3, §13 |
| The pill's line | `service_unreachable_note` in `src/overlay.cpp` |
| The notice, the held press, the retry schedule, the corpus event | `src/main.cpp` (`show_notice`, `begin_dictation`, `schedule_reconnect`, `apply`) |

**Tests.** `tests/test_asrd_session.cpp`: `a_down_speech_host_fails_before_ready` (now
`service_unreachable`, refused in about 2 s against a 6 s budget), `a_service_that_dies_mid_session_ends_it_and_the_next_one_works_when_it_returns`,
`a_gateway_saying_the_service_is_down_is_service_unreachable`,
`a_timeout_is_service_unreachable_and_bounded`, and
`the_failure_count_starts_again_with_each_session`, which was checked to fail without the fix
(the second session ended after 2 failures, as on 3 November) and pass with it.
`tests/test_translator.cpp`: the real `kvit-asrd.exe` against a closed port, refused in 2.0 s
with the new sentence, then ready from the same process. `tests/test_overlay.cpp`: the line's
wording. `tests/test_protocol.cpp`: the code's spelling and flags.

**Not verified:** the pill on screen, and a real outage through the running app. `src/main.cpp`
has no tests of its own, and the installed kvit-dictate was running on this PC, so the new app
could not be started beside it. The notice reuses the pill's existing hint line and Error state,
which are drawn today, but this particular combination has not been seen.
