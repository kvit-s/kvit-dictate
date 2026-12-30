# Kvit Dictate setup and troubleshooting

After [installing Kvit Dictate](../README.md), you can set up voice dictation,
[lip reading](lip-reading.md) or both. To reopen Settings, start Kvit Dictate
again or right-click its icon by the clock.

## Offline voice dictation

1. In Settings, choose **On this PC** and select **Download speech model**.
   Keep Settings open while Dictate downloads and checks the English model
   (Nemotron Speech Streaming 0.6B, 728 MB) from Microsoft's catalog.
   To cancel, click the progress bar. When you retry, Dictate reuses complete
   files and restarts any interrupted file.
2. [Check your microphone](#microphone-check) and choose **OK**.
3. Click in an empty document and press **Win+Y** once. Speak, then press
   **Enter** to insert the text or **Esc** to discard it.

Click the preview or press an arrow key to pause the microphone and edit.
Press **Win+Y** to resume. By default, after two minutes of silence Dictate
ends the session and inserts the text. If you enable **Hold to talk**, hold
the shortcut while speaking and release it to finish.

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

## Typing and pasting

Open **Settings → Advanced settings → Typing** to choose how Dictate sends
text by default. **Paste** uses the clipboard. **Type with keys** simulates
keystrokes, which can help on a remote desktop without a shared clipboard.

Open **Rules for particular apps** to set a different method for a program.
Under **Add an app**, use **Choose an open window** to find it by title.
Dictate selects the existing rule or adds one using the current default.
If the program isn't open, type its filename (for example, `writer.exe`)
or use **Browse**, then click **Add**.

Select a program in the list to choose **Paste from the clipboard**,
**Type using simulated keys** or **Turn off dictation in this app**.
Click **OK** to save your changes.

Dictate saves the program's filename and discards the window titles when
you close the picker. The rule applies to every program window with that
filename, including every tab in a browser.

The list also includes rules Dictate saves when you use **Send another way**.
To return a program to the default, select it, click **Remove rule** and
click **OK**.

## Text before and after dictation

In **Advanced settings → Wrap the dictated text**, set **Before** and **After**
to insert a prefix and suffix. Both fields default to empty. For example,
`[note: ` and `]` turn `Plan a meeting` into `[note: Plan a meeting]`.

## Privacy

With **On this PC**, Dictate processes speech locally and disables remote text
cleanup. With **A speech service**, Dictate sends your audio and vocabulary
to the [service you choose](#optional-speech-service).

For lip reading, Dictate opens the webcam when you press the shortcut and
closes it when you finish. The microphone stays off. Dictate processes the
pictures on your PC and saves them only if you enable **Lip reading recordings**.
If you fine-tune the model, Dictate saves small gray pictures of your face and
mouth on your PC. You can delete them in Settings. See the
[lip reading guide](lip-reading.md) for details.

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
| Also save video from the lip reading camera | Dictate saves the full camera view alongside audio. See [webcam recordings](webcam-dictation.md). |
| Lip reading recordings | Choose **Lips only** or **Lips and full face** to save small gray pictures and the corrected text. Both count toward the shared recording limit. |
| Diagnostic log | `logs` can include timings, service addresses and application and window names. Review logs before sharing them. |

Turning off a text recovery option deletes its file. When idle, choose **Clear
unsent and last dictation text** in the tray menu to clear both copies. This leaves
recordings, logs and clipboard history alone.

With recordings enabled, **Esc** discards pending text and removes session video
or lip reading pictures. Audio and transcripts can remain. Before finishing, choose
**Do not record this session** in the tray menu to remove the current recording
and skip both recovery files for this session. This cannot recall data already sent to a speech service.
Turning recording off keeps past recordings, including any older `corpus\revisions`
clips. Use **Open the recordings folder** while recording is enabled to find them.

## Troubleshooting

| Symptom | Action |
|---|---|
| Settings opens instead of dictation | Finish the download or enter a speech service address. **Test** loads the local model or checks the service address. It doesn't use the microphone. |
| Typing goes into the dictation preview | Press **Esc** to discard the dictation and release the keyboard immediately. If needed, right-click the Dictate icon by the clock and choose **Quit**. |
| The app asks where to type | Click a text field and press your shortcut again. While the speech model loads, typing cancels the wait and goes to the active window. For lip reading, the model continues to load while you type. |
| The microphone level stays flat | Check mute, select a different input and choose **Check microphone** again. The meter detects sound, including background noise. |
| The microphone won't open | Select a connected microphone. Choose **Windows permissions** and check access for desktop apps. |
| The preview is missing on a remote desktop | Under **Advanced settings → Preview pill**, clear **Hide from screen sharing and screenshots**. |
| The text didn't arrive | Check the target before retrying to avoid duplicates. If another window comes to the front, the app waits 5 seconds for yours to return. After that, choose **Copy** or **Insert now** on the preview, or **Copy unsent text** in the tray menu. For a failed insertion the app keeps the latest unsent text in memory until copied, cleared, replaced or closed. |
| A service doesn't answer | Check the URL and service status. The app retries and stays on the selected service. See [test results](#test-results). |

## Updates and removal

The app checks GitHub once a day unless you turn off that option. It asks before
installing an update. The ZIP version offers the release page. Finish dictating
before running an installer, since setup can close a running copy.

Uninstall through Windows Settings. The default keeps the data folder, including
the downloaded models. If you choose to delete that folder, Windows also removes
any other files in it. Recordings stored elsewhere remain. For the ZIP, turn off
**Start with Windows**, quit the app and delete the extracted folder. Remove the data
folder separately only if you no longer need it for another copy.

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
