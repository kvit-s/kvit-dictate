# Speech recognition setup

For local English dictation on Windows, choose **On this PC** in Settings and
select **Download speech model** for Nemotron Speech Streaming 0.6B. The button
becomes a progress bar. Click it to cancel or keep Settings open while the app
downloads and checks 728 MB.
Choose **OK**, click in an empty document and press **Win+Y**
once. Speak, then press **Enter** to insert the text. For keyboard shortcuts,
privacy and removal, see the [Windows guide](../README.md). To dictate by lip reading
from a webcam instead of voice, see [`lip-reading.md`](lip-reading.md).

## Optional speech service

Choose **A speech service** to use an OpenAI-compatible transcription service
instead of local recognition. Kvit Dictate starts `kvit-asrd.exe` automatically
for both choices. You don't need to run a separate program on the desktop.

1. Enter the **Address** supplied by your provider, such as `https://api.example.org`.
   The app appends `/v1/audio/transcriptions`. Include any provider prefix before
   `/v1` and leave off the endpoint itself. Use the final service address.
   The app does not follow HTTP redirects or accept a WebSocket address.
2. Enter the **API key** if required. The app sends it as a bearer token. Changing
   the address clears the key box. For a remote key, use HTTPS. HTTP without a key
   still exposes audio to anyone able to read the connection.
3. Specify the **Model** your service accepts. A blank field requests
   `Qwen/Qwen3-ASR-1.7B`. The desktop app leaves the language up to the service
   and its model. The local model supports English only.
4. Under **Update preview**, choose **as I speak** for intermediate results
   or **after each pause** to wait for each phrase. The first option is the
   default. It resends audio and may cost more if the provider charges by
   request or audio duration. Both options keep the text editable until you
   finish. The app can also send audio to `/v1/audio/vad` to check for speech.
5. Under **Vocabulary hints**, enter optional names and terms, one per line.
   The service receives them as a prompt and may ignore them. Local recognition
   doesn't use them.
6. Choose **Test**, then **OK** to save. Start with an empty document and avoid
   sensitive information. Your provider sets its own prices and retention policy.

## Microphone check

Select a microphone in Settings and choose **Check microphone**. Speak and
watch the input level. The check runs locally even when you select a speech
service. It does not save audio, open the camera or request a transcription.
It stops after 15 seconds, when you select **Stop check**, change the input,
leave the page or switch to another app. If the microphone won't open, choose
**Windows permissions** and check desktop app access.

## Test results

For local recognition, **Test** loads the installed model. For a service, it
submits the requested model and any key to the transcription address without
attaching audio. Neither test opens the microphone or transcribes a sentence.

| Result | Meaning |
|---|---|
| Address answered | The service returned success, HTTP 400 or HTTP 422. A missing audio file often causes the latter two responses. The key and model may still fail during dictation. |
| HTTP 401 or 403 | Check whether the service needs a key and whether the key permits access. |
| HTTP 404 or 405 | Check the base address and whether the service supports the transcription endpoint. |
| Connection failure | Check the network, port, certificate and service status. During dictation the app retries a lost connection. It doesn't switch to the local model automatically. |

## Settings and keys

The app stores your settings in `%LOCALAPPDATA%\kvit-dictate\settings.json`.
Windows encrypts the API key for your user account. The app passes it to
`kvit-asrd.exe` through a pipe. Treat settings files as private. They also contain
service addresses and any custom vocabulary.

In **Advanced settings**, **Save settings** exports the current controls to a file.
**Restore settings** loads a file for inspection. **OK** applies the changes.
After moving the file to another PC or Windows account, you may need to enter the
key again. Review recording, text recovery and startup choices before applying it.

## Optional text cleanup

For service mode only, you can set `normalizer.enabled` to `true` in the settings
file and supply a text cleanup URL. Quit the app before editing this file. This
sends recognized text to the specified address while you dictate, potentially
before you press Esc. Use a service you trust. Choosing **On this PC** disables it.

| Field | Default | What it is |
|---|---|---|
| `url` | empty | The text service's address, for example `http://your-gpu-box.lan:10301/v1/text/normalize`. |
| `styling` | `semi-formal` | `casual`, `semi-formal`, `formal`. |
| `structure` | `prose` | `prose`, or `lists` to have it broken into bullet points. |
| `context` | `general` | `general`, or `email`. |
| `timeout_ms` | `3000` | Maximum wait for a reply. |
| `max_bytes` | `4000` | Larger chunks stay unchanged. |

## Text before and after dictation

In **Advanced settings → Wrap the dictated text**, set **Before** and **After**
to insert a prefix and suffix. Both fields default to empty. For example,
`[note: ` and `]` turn `Plan a meeting` into `[note: Plan a meeting]`.

## Command line for developers

For protocol testing, you can run the helper separately on a loopback port.

```powershell
kvit-asrd.exe --listen 127.0.0.1:10402 --service http://127.0.0.1:10301
```

Keep the listener on loopback. It has no authentication or TLS. Run
`kvit-asrd.exe --help` for the available options.

| Flag | Default | What it is for |
|---|---|---|
| `--model NAME` | `Qwen/Qwen3-ASR-1.7B` | The model your service should use. |
| `--language LANG` | `en` | The desktop app passes an empty value to use the service model’s default. |
| `--finalize-only on\|off` | `on` | Off enables live preview. The desktop app requests this by default. |
| `--vad-gate on\|off` | `on` | Ask the service's `/v1/audio/vad` route before transcribing. Fails open. |
| `--api-key-stdin` | off | Read an API key from the first line of stdin and send it as a bearer token. Never an argument, because other processes can read a command line: `Get-Content key.txt \| kvit-asrd.exe --api-key-stdin ...` |
| `--endpoint-silence-ms MS` | `1500` | How long a pause ends a phrase. |
| `--log-level LEVEL` | `info` | Diagnostics go to stderr. |
