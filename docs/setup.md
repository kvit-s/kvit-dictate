# Pointing kvit-dictate at a speech service

kvit-dictate does not recognise speech. It captures your voice, sends it somewhere, and types
back what comes out. This page is about the "somewhere".

**Settings**, under **Speech recognition** at the top of the page, offers two answers:

| You have | In Settings | What you run |
|---|---|---|
| **Nothing** | Leave **On this PC (recommended)** chosen — a fresh install opens on it — and press **Download speech model** once (728 MB). Then OK. | Nothing. The model runs on this PC's CPU, and nothing you say leaves the computer. |
| An **OpenAI-compatible speech service** — anything serving `/v1/audio/transcriptions` | Choose **A speech service** and type its address. | Nothing. kvit-dictate starts and supervises `kvit-asrd.exe` for you. |

Either way you are two minutes from working, and the rest of this page is background.

(Until November 2026 there was a third radio, "kvit-dictate service", for a server that speaks
kvit-dictate's own protocol. Nobody outside this repository ran one, so it was removed. A
settings file that still points at a `ws://` address loads with no address, and the app asks for
one as on a first run.)

---

## 0. The short version: one address

If something on your network already serves `/v1/audio/transcriptions` — a llama.cpp-style ASR
server, a Qwen3-ASR box, a vLLM deployment, anything OpenAI-compatible — then:

1. Open **Settings** and choose **A speech service**.
2. Type its address into **Address**: for example `http://your-gpu-box.lan:10301`.
3. Press **Test**.

Test does not merely ping that address. It starts `kvit-asrd.exe` — the translator that ships
beside `kvit-dictate.exe` — hands it your address, and completes the full protocol handshake with
it, exactly as dictation will. `kvit-asrd` does not report itself ready until it has connected to
your speech service, so a green Test means the whole path answered: this client, the translator,
and your service. A test that POSTed to your service directly would pass while the translator was
broken, which is not a test worth having.

Then dictate. There is nothing else to run, no window to keep open, and no Python.

### What the translator is

`kvit-asrd.exe` is the second half of the application, installed beside the client. It speaks
`docs/protocol.md` on one side and HTTP on the other:

```
kvit-dictate.exe  ──ws──▶  kvit-asrd.exe  ──HTTP──▶  your speech service
   hotkey, capture,        endpointing,               /v1/audio/transcriptions
   injection, overlay      stability, WAV
```

The client launches it on a loopback port it chooses, supervises it, and kills it when the client
exits — including when the client crashes, because the child is in a job object. You never start
it yourself unless you want to (§2).

### A hosted service that wants an API key (OpenRouter)

Under **A speech service** there is an **API key** box. Leave it empty for a LAN box. Fill it in and the
translator sends it as `Authorization: Bearer` on every request. For
[OpenRouter's Qwen3-ASR](https://openrouter.ai/qwen/qwen3-asr-1.7b):

| Field | Value |
|---|---|
| Address | `https://openrouter.ai/api` (the app adds `/v1/audio/transcriptions`) |
| Model | `qwen/qwen3-asr-1.7b` |
| API key | your OpenRouter key |

Test checks the key as well as the address. With a key set, `kvit-asrd` POSTs a form with no
audio in it before it reports ready: a wrong key gets 401 and Test says *refused the API key*,
and a good one gets 400 for the missing file. No model runs and nothing is billed.

Where the key lives: `settings.json` holds it encrypted with DPAPI under your Windows user
(`server.api_key_dpapi`), so the file can be shared without sharing the key. A copy of the file on
another machine or account loses the key and keeps everything else. The translator gets the key
through a pipe on its stdin, never on its command line, which other processes can read.

What a hosted service costs you, compared with your own box:

* **Vocabulary hints do nothing.** OpenRouter accepts `prompt` and ignores it.
* **No VAD gate.** There is no `/v1/audio/vad` there. The translator logs that once per connection
  and transcribes without it, so a silent stretch can come back as a filler word.
* **Your audio leaves your network**, to OpenRouter and whichever provider it routes to.
* **Money, but not much.** $0.0000075 per second of audio in September 2026, about 3¢ per hour.
  Live preview re-sends the whole utterance every second, so you pay for several times the audio
  you speak. It is the **Show words as they are recognised** box under **A speech service**,
  and the note under it says so.

### Trying one service after another

Two buttons at the bottom of Settings → **Advanced settings** let you do this:

* **Save settings…** writes everything the dialog is showing, including edits you haven't applied
  yet, to a file you name. It starts in `%LOCALAPPDATA%\kvit-dictate\saved` and suggests a name
  from the service and model, such as `your-gpu-box.lan.json` or
  `openrouter.ai qwen3-asr-1.7b.json`.
* **Restore settings…** loads such a file into the dialog. The title bar says which file it
  came from. **OK** applies it; **Cancel** keeps what you had.

So: save your working setup, experiment, and restore it when you're done. A saved file is an
ordinary `settings.json`, and its API key is encrypted the same way. It restores the key for you
on this machine. For anyone else, it restores everything except the key.


---

## 0.1 If you do not have a speech service

Pick **This PC** first: it needs no server and no network, and it is what the table above means
by "nothing". It is English only and takes no vocabulary.

For a better model, or vocabulary hints, stand up a speech service on a machine with a GPU.
Anything that implements `POST /v1/audio/transcriptions` will do — vLLM, llama.cpp's server,
faster-whisper-server, Speaches and several others already expose it — and then §0 applies.
Be warned that it is a real evening's work: `release-plan.md` §8 calls the first-run cliff the
single biggest adoption risk in the project.

`server/` in this repository is the Python reference server that the bench and the conformance
tests run. The app no longer connects to it; `server/README.md` is for working on it.

---

## 1. Pointing the app at it

**Settings → Speech recognition**, at the top of the page a fresh install opens on.

| Field | What to put in it |
|---|---|
| Which radio | **"A speech service (OpenAI-compatible)"** for §0's case, **"On this PC (recommended)"** for the model on this machine. |
| Address (under the speech service) | `http://your-gpu-box.lan:10301` — an OpenAI-compatible service. `http://` or `https://` only. |
| Model | Leave empty unless your server hosts several. If you name one it does not have, it says so — it never quietly substitutes another. |

Then press **Test**. It opens a real connection, completes the handshake, waits for the server to
report itself ready, and prints what came back: the build id, the model and its streaming mode,
whether it accepts vocabulary hints, the round-trip times, and the model list if the server
advertises one. A cold model load can take minutes and the Test button waits for it — that is not
a hang.

### Vocabulary hints

**Settings → Your words.** A list of terms — project names, tools, file extensions —
sent with every transcription so the recogniser is biased toward them. There is no separate
on/off: words in the list are sent, and an empty list sends nothing. Against the speech
service they go on the wire as the endpoint's `prompt` field, and Test reports
`Vocabulary hints: supported` once it can see a service that takes them. **On this PC**
(Nemotron) takes none: the list is greyed while it is chosen, and the log says the terms went
unused. It still protects your terms from the clean-up in §1.1.

They are worth measuring rather than assuming. On 255 clips of real dictation
(`bench/results/ab/2026-09-20-qwen-vocabulary`) a nine-term list reliably fixed the terms it
named — `Qt UI` became `kvit-ui`, `Piper D` became `Piperd` — and also changed about a fifth of
everything else, in both directions, which is well past the 2 % the same service varies by on
its own. So a term you add is not free: it biases the whole decode, not just the word you meant.
Add the nouns you actually say, keep the list short, and take one out if it is not earning its
place.

At most 256 terms of 128 bytes each (docs/protocol.md §6.1). The endpoint additionally caps the
joined list at 4096 bytes; past that the translator drops whole terms from the end rather than
sending a truncated one, and says how many in the log.

### If Test fails

Two things can fail, and the message says which:

| Message | What it means |
|---|---|
| `Could not start the translator.` | `kvit-asrd.exe` is not beside `kvit-dictate.exe`. The message names the absolute path it looked at. Reinstall. |
| `The translator started but did not become ready` | The translator is fine and your speech service is not. The line above it says which: *the speech service at … cannot be reached (host:port refused the connection)* means the machine answered and nothing listens on that port; *… did not answer within 10000 ms* means the machine is off, the address is wrong, or a firewall drops the connection. The translator's own diagnostics are in this app's log, on lines prefixed `asrd:`. |

The port the translator is listening on is in the log too, on the `kvit-asrd pid … started; it
will listen on ws://127.0.0.1:…` line. It is a fresh port each run — the client picks one so that two clients
cannot collide.

### If the speech service goes away while you work

kvit-dictate does not switch to **This PC** by itself: a different model, chosen without asking,
is a different kind of wrong. It stops, says so, and tries the service again the next time you
ask. Nothing needs restarting.

| When | What you see | What happens to your words |
|---|---|---|
| You press Win+Y and the service is down | The pill says *Speech service cannot be reached (your-gpu-box.lan:10301) — trying again…* while it checks, then *Speech service cannot be reached (…)* for ten seconds. The microphone is not opened. If the service is back, dictation simply starts. | Nothing was recorded, because nothing was listening. |
| The service goes away in the middle of a dictation | The dictation ends a few seconds later, and the pill says *Speech service cannot be reached (…)* for ten seconds instead of disappearing. | Everything transcribed before that is typed into the document as usual. The sentence you were saying when it went is not — unless live preview had already shown its words in the pill, in which case those are kept. With the dictation corpus on, the whole recording is kept, with an `error` line in its `events.jsonl`, so it can be transcribed again later. |
| Afterwards | The tray icon stays red, and its tooltip says *Speech service cannot be reached (…)* until the next dictation starts. When the app was connecting rather than dictating, it also says *retrying in N s* and tries again by itself, after 1, 2, 4 … up to 30 seconds. | — |

"Cannot be reached" covers no connection, no answer within the time limit, and a gateway saying
the machine behind it is down (HTTP 502, 503 or 504). An answer the service does give — a refused
API key, an HTTP 500 — is reported as that, in its own words, and is not called unreachable.

---

## 1.1 Cleaning the text up afterwards (settings file only, off by default)

**Not in the Settings window.** The check box was taken out for the first public release
(`docs/settings-review.md` §4): it needs a `/v1/text/normalize` route that only a server of your
own provides. Set `"enabled": true` in the `normalizer` block of
`%LOCALAPPDATA%\kvit-dictate\settings.json` to use it; the cadence must be `end-of-session`,
which is the default. When a session ends, what is in the pill goes to a small text model that writes it as prose:
fillers dropped, false starts resolved to whatever you landed on, punctuation and capitalisation
applied, spoken numbers and dates and email addresses in written form. `docs/normalizer.md` is
the whole story.

The address is `url` in the same block — your speech service with `/v1/text/normalize` on the
end. The cadence must be `end-of-session` because a rewrite can change a word you have already
said, and under any other cadence that word is already in your document.

Nothing about it can cost you a word. A service that is missing, slow or broken leaves the raw
text exactly as it was and logs why, and so does a rewrite that drops one of your **vocabulary
terms**, comes back empty, or comes back suspiciously shorter than what you said. The rewrite
lands in the pill where you can see it, edit it, or throw it away with Esc.

### The five fields with no controls

They have defaults that suit the reference deployment, and they are in the `normalizer` block of
`%LOCALAPPDATA%\kvit-dictate\settings.json` for the deployment that does not. Put them on the
page and every one of them stands between you and the only question you actually have.

| Field | Default | What it is |
|---|---|---|
| `url` | empty | The text service's address, for example `http://your-gpu-box.lan:10301/v1/text/normalize`. |
| `styling` | `semi-formal` | `casual`, `semi-formal`, `formal`. |
| `structure` | `prose` | `prose`, or `lists` to have it broken into bullet points. |
| `context` | `general` | `general`, or `email`. |
| `timeout_ms` | `3000` | The whole request. Bounded well inside the finalise grace, so a service that has stopped answering can never be the reason a session fails to end. |
| `max_bytes` | `4000` | The longest buffer worth sending. Past it the text is left raw and the log says so; the model's card asks for chunking past about a thousand tokens and this does not chunk. |

These are the endpoint's own trained control values — it answers anything else with 400 rather
than guessing, and the settings file is refused at load with the field named.

---

## 1.2 Marking the text as dictated (optional, off by default)

**Settings → Advanced settings → Wrap the dictated text.** Two boxes, `Before` and `After`, both empty by
default. Whatever is in them goes around what you said on its way into the document:

| Before | After | You say | The document gets |
|---|---|---|---|
| `[dictated: ` | `]` | open teh sesson file | `[dictated: open teh sesson file]` |
| `(voice) ` | | open teh sesson file | `(voice) open teh sesson file` |

It is for one situation, and it is a good one: dictating into a coding agent. No recogniser gets
every project noun right, `context_terms` only reaches the ones you thought to list, and the
clean-up in §1.1 fixes fillers and punctuation rather than terms. But the reader is an LLM, and an
LLM is very good at working out what you meant **once it knows it is reading speech**. So instead
of trying to make the transcript exact, the marker tells the reader that it is not.

Some details that are decisions rather than accidents:

* **The marker is not in the pill.** Under the `end-of-session` cadence the pill shows your words
  and only your words, so Backspace cannot eat half a bracket and the clean-up in §1.1 is never
  handed a `[dictated:` to rewrite into prose. It is added in the one step between the pill and
  the document.
* **An empty session gets nothing.** If you say nothing, no marker is typed.
* **The closing half is typed even when the session is cut short** — a lost target, a stability
  violation, Esc — because an unclosed `[dictated: ` in your document is worse than a marker
  around a sentence that ended early. The one case it cannot cover is focus moving to another
  window before the session ends; the log says so when that happens.
* **The clipboard fallback carries it too.** If injection fails and the text lands on the
  clipboard instead, what you paste is what the document would have received.

Trailing and leading spaces are kept exactly as you type them — `[dictated: ` ends in one on
purpose. Each box holds up to 512 bytes.


---

## 2. Running the translator by hand

You never have to, but it is the same program and it takes a command line:

```
kvit-asrd.exe --listen 127.0.0.1:10402 --service http://your-gpu-box.lan:10301
```

It listens on loopback by default. `--listen` on another address is an explicit act, and the
listening side has no authentication and no TLS (`docs/protocol.md` §2.8): anyone who can reach
the port can send it audio.

`kvit-asrd --help` lists the rest. The ones worth knowing:

| Flag | Default | What it is for |
|---|---|---|
| `--model NAME` | `Qwen/Qwen3-ASR-1.7B` | The model your service should use. |
| `--language LANG` | `en` | Passed through. Empty means the service's default. |
| `--finalize-only on\|off` | `on` | Off is live preview. See below. |
| `--vad-gate on\|off` | `on` | Ask the service's `/v1/audio/vad` route before transcribing. Fails open. |
| `--api-key-stdin` | off | Read an API key from the first line of stdin and send it as a bearer token. Never an argument, because other processes can read a command line: `Get-Content key.txt \| kvit-asrd.exe --api-key-stdin ...` |
| `--endpoint-silence-ms MS` | `1500` | How long a pause ends a phrase. |
| `--log-level LEVEL` | `info` | Diagnostics go to stderr. |

### Live preview, and why the two defaults differ

A batch model does not extend its previous guess, it replaces it. Once it can hear where the
sentence ended it re-cases the first word and inserts the punctuation it was not sure of, so
`so I was thinking we` becomes `So I was thinking, we`. That revises byte 0 — and the protocol
binds each new hypothesis against the mark already published (`docs/protocol.md` §8.2), so once
anything has been committed, no honest answer exists for the next message.

So the translator never tells the client that any of a preview is settled: against this backend
every `partial` carries `stable_bytes = 0`, which promises nothing and therefore cannot be
contradicted by the next one. The whole phrase lands at the endpoint either way. Live preview
does not change what is typed or when. What it changes is what you see while you are talking:
with it on, words appear in the overlay greyed while they are still moving and go solid once they
settle; with it off, you speak into silence until you pause.

That is why the two defaults differ, and neither is an oversight:

* **`kvit-asrd` on its own command line defaults to `--finalize-only on`.** A translator serving
  a client it knows nothing about should promise the least it can.
* **kvit-dictate turns it on** for the translator it launches itself, because it is the thing
  drawing the overlay and it knows the feedback is the point. The checkbox is
  *Settings → A speech service → "Show words as they are recognised"*, and turning it off gives
  you the finalize-only behaviour described above. With **On this PC** it is always on: the
  model streams, and the preview costs nothing there.
