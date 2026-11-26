# Pointing kvit-dictate at a speech service

kvit-dictate does not recognise speech. It captures your voice, sends it somewhere, and types
back what comes out. This page is about the "somewhere".

**Settings → Server** offers two answers:

| You have | Settings → Server | What you run |
|---|---|---|
| An **OpenAI-compatible speech service** — anything serving `/v1/audio/transcriptions` | Type its address. Leave the first radio selected. | Nothing. kvit-dictate starts and supervises `kvit-asrd.exe` for you. |
| **Nothing** | Pick **This PC: Nemotron, no server**, press **Download Nemotron model** once (728 MB), then **Test**. | Nothing. The model runs on this PC's CPU, and nothing you say leaves the computer. |

Either way you are two minutes from working, and the rest of this page is background.

(Until November 2026 there was a third radio, "kvit-dictate service", for a server that speaks
kvit-dictate's own protocol. Nobody outside this repository ran one, so it was removed. A
settings file that still points at a `ws://` address loads with no address, and the app asks for
one as on a first run.)

---

## 0. The short version: one address

If something on your network already serves `/v1/audio/transcriptions` — a llama.cpp-style ASR
server, a Qwen3-ASR box, a vLLM deployment, anything OpenAI-compatible — then:

1. Open **Settings → Server**.
2. Type its address into **Speech service**: for example `http://your-gpu-box.lan:10301`.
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

Settings → Server has an **API key** box. Leave it empty for a LAN box. Fill it in and the
translator sends it as `Authorization: Bearer` on every request. For
[OpenRouter's Qwen3-ASR](https://openrouter.ai/qwen/qwen3-asr-1.7b):

| Field | Value |
|---|---|
| Speech service | `https://openrouter.ai/api` (the app adds `/v1/audio/transcriptions`) |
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
  you speak.
* **Clean-up has nowhere to go.** The text service defaults to the speech service's address, and
  OpenRouter has no `/v1/text/normalize`. Leave Clean-up off, or give it your own box's address.

### Trying one service after another

Two buttons at the bottom of Settings let you do this:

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

**Settings → Server**, which is the first tab and the one a fresh install opens on.

| Field | What to put in it |
|---|---|
| Which radio | **"OpenAI-compatible speech service"** for §0's case, **"This PC: Nemotron, no server"** for the model on this machine. |
| Speech service (first radio) | `http://your-gpu-box.lan:10301` — an OpenAI-compatible service. `http://` or `https://` only. |
| Model | Leave empty unless your server hosts several. If you name one it does not have, it says so — it never quietly substitutes another. |

Then press **Test**. It opens a real connection, completes the handshake, waits for the server to
report itself ready, and prints what came back: the build id, the model and its streaming mode,
whether it accepts vocabulary hints, the round-trip times, and the model list if the server
advertises one. A cold model load can take minutes and the Test button waits for it — that is not
a hang.

### Vocabulary hints

**Settings → Server → Vocabulary.** A list of terms — project names, tools, file extensions —
sent with every transcription so the recogniser is biased toward them. Against the speech
service they go on the wire as the endpoint's `prompt` field, and Test reports
`Vocabulary hints: supported` once it can see a service that takes them. **This PC** (Nemotron)
takes none: the list is not sent, and the log says so. It still protects your terms from the
clean-up in §1.1.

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
| `The translator started but did not become ready` | The translator is fine and your speech service is not: it could not open a TCP connection to the address you gave. Wrong host, wrong port, machine off, or a firewall. The translator's own diagnostics are in this app's log, on lines prefixed `asrd:`. |

The port the translator is listening on is in the log too, on the `kvit-asrd pid … started; it
will listen on ws://127.0.0.1:…` line. It is a fresh port each run — the client picks one so that two clients
cannot collide.

---

## 1.1 Cleaning the text up afterwards (optional, off by default)

**Settings → Server → When you finish → "Clean the text up before typing it in."** One tick box.
When a session ends, what is in the pill goes to a small text model that writes it as prose:
fillers dropped, false starts resolved to whatever you landed on, punctuation and capitalisation
applied, spoken numbers and dates and email addresses in written form. `docs/normalizer.md` is
the whole story.

There is no address to type. The route is your speech service with `/v1/text/normalize` on the
end, derived from the box above it, and it follows that box if you move the service. The tick box
is greyed, with the reason under it, when there is nothing to derive an address from
(This PC, unless you type one into the box) or when **Settings → Dictation → Cadence** is not `end-of-session` —
a rewrite can change a word you have already said, and under any other cadence that word is
already in your document.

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
| `url` | derived | Set it by hand and it is yours: the dialog then never overwrites it, and the status line says it is in use. This is how you run the text model on a different machine from the recogniser. |
| `styling` | `semi-formal` | `casual`, `semi-formal`, `formal`. |
| `structure` | `prose` | `prose`, or `lists` to have it broken into bullet points. |
| `context` | `general` | `general`, or `email`. |
| `timeout_ms` | `3000` | The whole request. Bounded well inside the finalise grace, so a service that has stopped answering can never be the reason a session fails to end. |
| `max_bytes` | `4000` | The longest buffer worth sending. Past it the text is left raw and the log says so; the model's card asks for chunking past about a thousand tokens and this does not chunk. |

These are the endpoint's own trained control values — it answers anything else with 400 rather
than guessing, and the settings file is refused at load with the field named.

---

## 1.2 Marking the text as dictated (optional, off by default)

**Settings → Injection → Wrap the dictated text.** Two boxes, `Before` and `After`, both empty by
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
  *Settings → Server → "Show words as they are recognised"*, still labelled experimental, and
  turning it off gives you the finalize-only behaviour described above.
