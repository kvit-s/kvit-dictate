# Kvit Dictate features

This guide covers [Kvit Dictate 1.0.1 for Windows](https://github.com/kvit-s/kvit-dictate/releases/tag/v1.0.1).
See [installation and first dictation](../README.md) to get started.

Click where you want to write. Press **Win+Y** for voice or **Win+J** for
lip reading. Both open an editable preview beside the cursor. You can correct
the text before pressing **Enter** to insert it. Press **Esc** to discard it.

## Examples by task

| Task | Where to start | Items |
|---|---|---|
| Take notes during long pauses | [Adjust how long Dictate listens](#starting-pausing-and-finishing) separately from the pause between sentences. | 1–11 |
| Dictate a prompt for an AI agent | [Paste a filename into the preview](#editing-in-the-preview), resume speaking and add a marker around the finished prompt. | 12–21 |
| See the preview on a remote desktop | [Change the screen sharing setting](#preview-and-feedback) if the preview disappears. | 22–30 |
| Write in a terminal | [Choose a paste shortcut or simulated keystrokes](#text-delivery) for the program. | 31–40 |
| Recover a paragraph | [Retry insertion or copy the draft](#missing-text-and-retries) after checking the destination. | 41–51 |
| Work offline or use a provider | [Set up the English model or a speech service](#voice-recognition-and-setup) and check the microphone. | 52–65 |
| Review speaking habits | [Enable voice recordings](#recordings-history-and-speech-habits) to see weekly counts and play examples. | 66–76 |
| Dictate with the microphone off | [Set up a webcam](#experimental-lip-reading) and try fine-tuning the model. | 77–88 |
| Move to another PC | [Save your settings](#windows-integration-privacy-and-maintenance) and restore them on the other PC. | 89–98 |

Right-click the icon by the Windows clock to open the menu. For options
available only in `settings.json`, choose **Open settings folder**, then
quit Dictate before editing the file.

## Starting, pausing and finishing

| No. | Feature | How it works |
|---|---|---|
| 1 | System-wide shortcuts | Start dictating in the active app without opening a separate editor. Set **Hotkey for voice** and **Hotkey for lip reading** in Settings. |
| 2 | Shortcut choices | Choose Win+Y, Win+J, Win+O, Ctrl+Win+Space, F13 through F24, right Ctrl, right Alt or Caps Lock. Assigning a single key can take over its usual function. |
| 3 | Hold to talk | Enable **Hold to talk** to dictate while holding the shortcut. Releasing a key in the combination finishes dictation. This setting applies to both shortcuts. |
| 4 | Press once to start | With **Hold to talk** off, press the shortcut once and release it. Press **Enter** to insert the draft. In a chat, a second Enter may send the message. |
| 5 | Cancellation | **Esc** stops dictation and discards pending text. It can't recall audio or text already sent to a service. |
| 6 | Voice pauses | Under **Advanced settings → Voice dictation**, choose how much silence ends a sentence. The choices range from 0.5 to 3 seconds. The default is 0.8 seconds. Dictate keeps listening. |
| 7 | Automatic finish | By default, Dictate inserts the draft after two minutes of silence. Under **Stop listening after this much silence**, choose a delay from 30 seconds to 30 minutes or **never — only when I stop it**. |
| 8 | Clicks outside the preview | Clicking outside the preview can finish dictation. Moving the pointer or scrolling alone doesn't finish it. |
| 9 | Menu controls | Right-click the icon by the clock to start or stop voice dictation or lip reading. Double-click it or launch Dictate again to open Settings. |
| 10 | Long sessions | Dictate asks Windows to keep the PC and display awake while you dictate. |
| 11 | Model loading | If the model is loading, Dictate can start when it's ready. Press the shortcut again or press **Esc** to cancel the wait. Typing cancels the wait for voice and goes to the active app. |

## Editing in the preview

| No. | Feature | How it works |
|---|---|---|
| 12 | Pause to correct | Click the preview, type or press an editing key. Dictate closes the microphone or camera so you can edit even the most recent words. |
| 13 | Resume | Press the same shortcut to continue at the end of the draft. Pressing it while already listening doesn't insert the text. |
| 14 | Selection | Click to place the cursor, drag to select, hold Shift while moving or press **Ctrl+A**. Typing replaces the selection. You can turn off mouse editing in **Advanced settings**. |
| 15 | Navigation | Use the arrow keys to move the cursor. Press **Ctrl+Left** or **Ctrl+Right** to move by word. **Home** and **End** go to the ends of a line. Add Ctrl to move to the start or end of the draft. |
| 16 | Deletion | **Backspace** and **Delete** remove the selection or one displayed character, keeping combined characters and emoji together. Add Ctrl to remove a word. |
| 17 | Cut, copy and paste | Use **Ctrl+X**, **Ctrl+C** and **Ctrl+V** inside the preview. If Dictate can't copy the selection, Cut leaves the text in place. |
| 18 | Undo | Press **Ctrl+Z** to undo a manual edit and restore the cursor and selection. Dictate remembers up to 64 edits. Speaking doesn't add undo steps. |
| 19 | Scroll back | Scroll through earlier sentences while speaking. After about six seconds without scrolling, the preview follows new words again unless you're editing. |
| 20 | Other shortcuts | Under **Advanced settings → Preview pill → Other keys**, choose whether Dictate shows and ignores shortcuts such as Ctrl+S and F5 or finishes dictation and passes them to the app. |
| 21 | Text before and after | Under **Advanced settings → Wrap the dictated text**, enter a prefix or suffix. For example, add `[dictated: ` and `]` to mark a spoken prompt. Dictate adds them when inserting the text. |

## Preview and feedback

| No. | Feature | How it works |
|---|---|---|
| 22 | Preview position | Both shortcuts open the preview beside the cursor. The destination app keeps keyboard focus. |
| 23 | Provisional words | The preview dims words the recognizer may still revise. Changes stay in the preview until you finish. |
| 24 | Shortcut reminders | The preview shows how to finish, cancel, edit or resume. With mouse editing on, you can also click the microphone control to resume speaking. |
| 25 | Microphone level | Watch the input level in the preview. The icon by the clock changes shape when the microphone opens. Point to it for details. |
| 26 | Slow transcription | If Dictate detects speech but text is delayed, the preview can show how many seconds behind it is. |
| 27 | Speech detection | If the meter shows sound but Dictate doesn't detect speech, the preview suggests speaking up or checking the microphone. |
| 28 | Screen sharing | By default, Dictate asks Windows to hide the preview from screen sharing and screenshots. If you can't see it on a remote desktop, clear **Advanced settings → Preview pill → Hide from screen sharing and screenshots**. Text inserted in another app remains visible. |
| 29 | Appearance | Under **Color scheme**, follow Windows or choose light or dark. Customize the preview font, size and colors in `settings.json`. |
| 30 | Stuck keys on a remote desktop | If Windows misses the release of a key such as Ctrl or Shift, Dictate checks whether you're still holding it before blocking the next shortcut. |

## Text delivery

Under **Advanced settings → Typing**, choose **Paste** or **Type with keys**
as the default. Open **Rules for particular apps** beside that choice to
[set a different method for one program](setup.md#typing-and-pasting).
For example, you can paste into a local editor and use simulated keys
for a remote desktop without a shared clipboard.

| No. | Feature | How it works |
|---|---|---|
| 31 | Simulated keys | Dictate sends Unicode characters through Windows keyboard input. This works if the receiving app accepts simulated input. |
| 32 | Clipboard paste | By default, Dictate temporarily puts the draft on the clipboard and presses **Ctrl+V**. This sends a paragraph in one step. |
| 33 | Terminal paste | Dictate uses **Ctrl+Shift+V** in recognized terminals. You can select **Use Ctrl+Shift+V to paste in every app** or enable it for one program under **Rules for particular apps**. |
| 34 | Per-app methods | Under **Rules for particular apps**, select an open window by title or add a program by filename. Choose **Paste from the clipboard** or **Type using simulated keys**. The rule applies to all windows of the program, including different sites in one browser. |
| 35 | App exclusions | Select the program and choose **Turn off dictation in this app**. To use the default again, select **Remove rule**. |
| 36 | Typing speed | If a program misses characters, adjust `chars_per_batch` and `inter_batch_delay_us` under `inject` in `settings.json`. The defaults are 32 characters and 1,000 microseconds (1 millisecond). |
| 37 | Line breaks and tabs | With simulated keys, a line break sends an Enter keypress, which may submit a message or run a command. A tab goes in as a Unicode character. Consider paste for multiline drafts. |
| 38 | Clipboard restoration | After pasting, Dictate tries to restore the previous contents unless you copied something else. The default wait is 1.2 seconds. The backup limit is 4 MiB. |
| 39 | Clipboard backup failure | If Dictate can't preserve every format, it leaves the clipboard alone. It tries typing a single line without tabs. For text containing line breaks or tabs, it offers recovery. |
| 40 | Clipboard history | Dictate asks Windows to exclude temporary pastes from clipboard history and sync. Other clipboard tools may see the text. Choosing **Copy** replaces the clipboard. |

## Missing text and retries

Windows can accept a paste or keystrokes even if the receiving app ignores
them. Check the destination before retrying so you don't insert text twice.

| No. | Feature | How it works |
|---|---|---|
| 41 | Send another way | If the text didn't appear, choose **Send another way** in the preview. Dictate tries typing if it pasted, or pasting if it typed. |
| 42 | Remember the alternative | When Windows accepts the alternative method, Dictate saves it for that program. If Dictate automatically switched to typing because it couldn't back up the clipboard, the preference stays unchanged. |
| 43 | Manual copy | Choose **Copy** to paste the draft yourself without changing the usual method. A keystroke or a click elsewhere dismisses the retry buttons. |
| 44 | Retry limits | If focus moved, or if retrying with keys would send tabs or line breaks, Dictate offers to copy the draft. |
| 45 | Destination checks | Dictate checks the original window and, when available, the focused control before inserting text and between batches of keys. Windows can't always distinguish fields in one browser window. |
| 46 | Brief interruptions | If another window comes forward, Dictate waits up to five seconds for the original destination to return. It doesn't paste the draft into the other window. |
| 47 | Insert now | If the original window still exists, **Insert now** tries to bring it back and insert the unsent text. You can also choose **Copy** or **Close**. |
| 48 | Copy unsent text | If insertion fails, choose **Copy unsent text** from the menu by the clock. Even after closing the notice, you can recover the draft until you copy, clear or replace it or exit Dictate. |
| 49 | Last dictation | Enable **Keep the last dictation for copying** to use **Copy the last dictation** even after restarting. Each submission replaces the previous one. |
| 50 | Interrupted draft | Enable **Save pending text in case the app closes** to recover a draft at startup. Dictate periodically saves the preview, so the latest words may be missing. |
| 51 | Clear saved text | Both options under **Advanced settings → Text recovery** save plain text and default to off. Turning one off deletes its file. When idle, choose **Clear unsent and last dictation text** to clear both without deleting recordings or clipboard history. |

## Voice recognition and setup

| No. | Feature | How it works |
|---|---|---|
| 52 | Offline English dictation | **On this PC** runs the Nemotron English speech model on your CPU. Audio stays on your PC. You don't need a GPU, account, API key or separate server. |
| 53 | Model download | Choose **Download speech model** in Settings. Dictate downloads and verifies 728 MB from Microsoft's catalog. The installer and ZIP share the downloaded model. |
| 54 | Cancel and retry | Click the progress bar to cancel. When you retry, Dictate reuses complete files and restarts an interrupted speech model file. |
| 55 | Input device | Use the Windows default microphone or select a specific audio input. If the device disconnects, Dictate stops the session. |
| 56 | Microphone check | **Check microphone** shows the input level for up to 15 seconds without saving or sending audio. This works before the download. Choose **Stop check** to finish early or **Windows permissions** to check access. |
| 57 | First use | Settings opens with **On this PC** selected. Instructions reflect your shortcut, **Hold to talk** and mouse editing choices. If voice setup is incomplete, the voice shortcut opens Settings. |
| 58 | Speech service | [Connect to an OpenAI-compatible service](setup.md#optional-speech-service) you run or pay for. Enter its address and, if needed, the model and API key. The service receives your audio and determines language support. |
| 59 | Service preview | Under **Update preview**, choose **as I speak** or **after each pause**. Intermediate results can require sending the same audio several times and may cost more. Both choices keep the draft editable. |
| 60 | Vocabulary hints | Enter names or technical terms, one per line, up to 256 terms. A speech service can use or ignore them. The offline model doesn't use the list. |
| 61 | Connection test | **Test** loads the local model or checks the service address without opening the microphone. A response doesn't guarantee that the key, model or transcription will work. See [test results](setup.md#test-results). |
| 62 | Lost connection | If the service becomes unavailable, Dictate shows a message and retries the same service. Press your shortcut during the delay to retry sooner. |
| 63 | Service credentials | Windows encrypts the saved key for your account. Changing the address clears the key field. Dictate requires HTTPS for remote keys and doesn't follow redirects when sending audio. |
| 64 | Text cleanup | With a speech service, you can [configure a text service](setup.md#optional-text-cleanup) to add punctuation or remove filler words. It can receive text before you finish. **On this PC** disables remote cleanup. |
| 65 | Cleanup preferences | Request casual, semi-formal or formal writing, prose or lists, and general or email text. Dictate keeps the original passage if the service fails or omits a protected term. Editing stops further cleanup for the session. |

## Recordings, history and speech habits

Voice and lip reading recordings are separate choices in **Advanced settings**.
Both default to off. You can use [text recovery](setup.md#saved-data) without
recording audio or video.

| No. | Feature | How it works |
|---|---|---|
| 66 | Voice recordings | Under **Voice recordings**, select **Save audio and text**. Choose **OK**. The menu by the clock now includes recording and history options. |
| 67 | Searchable history | Open **Dictation history** to browse by day and time, search by text or app, check duration, replay audio or copy text. Interrupted sessions may appear as unfinished. |
| 68 | Skip one recording | Choose **Do not record this session** before finishing to remove the current recording and skip both text recovery files for this session. It can't recall data sent to a service. |
| 69 | Storage | Under **Folder for logs and recordings**, choose where to save new files or open either folder. Existing files stay where they are. Voice and lip reading share an 8 GiB limit by default. When you start a new recording, Dictate can remove older sessions. You can also set an age limit in `settings.json`. |
| 70 | Webcam video with speech | Enable **Also save video from the lip reading camera** to record the full camera view alongside audio. Dictate still uses the microphone for transcription. |
| 71 | Audio and video timing | A [timing file](webcam-dictation.md) matches video frames to positions in the audio. Editing pauses both inputs. Resuming continues the audio and starts a new video segment. |
| 72 | Recording summary | Check recording count, disk use, audio length, time with matching video, camera frame rate and start delay. Refresh the list or open a recording's folder. |
| 73 | Recording labels | Label one or several recordings by voice (normal, soft, whispered or silent) and background (quiet or noisy). You can clear labels or leave one field unchanged. |
| 74 | Speech habits | Compare the last seven days with the four weeks before them. Weekly counts per 100 words cover repeats, possible unfinished sentences, hedges and fillers. Counts use the original transcript, which may omit words such as “um.” |
| 75 | Playback examples | See which words you repeat most. Play the audio from just before a repeated word, repeated phrase or possible break in a sentence. |
| 76 | Recording status | The menu by the clock shows what Dictate is saving. **Esc** removes session video or lip pictures, but audio and transcripts can remain. Turning off recording leaves past sessions in place. |

## Experimental lip reading

Lip reading makes more mistakes than voice dictation, especially when you
mouth words silently. The [blog post](https://blog.kvit.app/posts/webcam-lip-reading/)
shows examples from one person reading aloud with the microphone off.
See the [lip reading guide](lip-reading.md) for setup, measurements and
an open question about the model's licence.

| No. | Feature | How it works |
|---|---|---|
| 77 | Webcam dictation | Whisper, speak or mouth words silently. Dictate processes the pictures on your PC with the microphone off. You can skip the speech model download. |
| 78 | Camera shortcut | Select your webcam under **Lip reading**. Dictate starts using **Win+J** only after setup. You can change or disable the shortcut and start lip reading from the menu by the clock. |
| 79 | Download and removal | **Download lip reading** installs the model and the software to run it (about 2 GB). You can cancel, retry or delete the download. You don't need to install Python yourself. |
| 80 | Memory use | By default, the model stays ready in about 2.2 GB of memory. If you choose to load it on demand, Dictate releases it after ten idle minutes. |
| 81 | Sentence detection | Rest your lips to see the text. Choose a pause from 0.5 to 3 seconds under **Lip reading**. The default is one second. Voice dictation has a separate pause. |
| 82 | Camera feedback | The preview can flag poor lighting, too much distance, a slow camera or a missing face. If your face was out of view for too long, Dictate can skip a sentence and tell you. |
| 83 | Review | Editing closes the camera. Press **Win+J** to resume. If Dictate is still reading the final sentence, the first **Enter** closes the camera for review and the next inserts the text. |
| 84 | Fine-tuning | Record 80 guided sentences aloud, whispered or mouthed silently. Pause and resume another day. Dictate trains locally on 60 sentences and measures errors on the other 20 before and after training. |
| 85 | Model selection | Use the original model, choose a finished session by date or always use the newest session. Compare error rates and training counts. If a selected model is missing, Dictate warns you and uses the original. |
| 86 | Model backups | Export a session with its model, sentences and results. Including face and mouth pictures is optional. You can import a backup from this PC or another one. |
| 87 | Training data removal | Fine-tuning saves small grayscale pictures of your face and mouth on your PC. Delete a finished or unfinished session, or all sessions. Exported backups and saved dictations remain separate. |
| 88 | Lip reading recordings | Choose **Lips only** or **Lips and full face** to save pictures and corrected text. Both count toward the recording limit. In **Dictation history**, you can copy the text. These sessions have no audio. |

## Windows integration, privacy and maintenance

| No. | Feature | How it works |
|---|---|---|
| 89 | Windows installer | Install on x64 Windows 11 or Windows 10 version 1809 or later. Choose your account or all users, which may require administrator approval. The desktop shortcut is optional. The installer is unsigned. |
| 90 | Portable ZIP | Extract the entire folder and run `kvit-dictate.exe`. Keep the other files beside it. The ZIP and installer use the same settings and models for your Windows account. |
| 91 | Startup | Enable **Start with Windows** to launch at sign-in. The menu by the clock shows model status and lets you open Settings, find the settings folder or quit. |
| 92 | Settings backups | Use **Save settings**, **Restore settings** or **Restore defaults**. Review the choices before pressing **OK**. Files can include service addresses and vocabulary. On another PC or Windows account, you may need to re-enter the key. |
| 93 | Password fields and access | Dictate checks for the Windows secure desktop, windows running with higher privileges and standard password fields. It can miss password prompts in browsers, terminals and custom controls. Avoid dictating secrets. |
| 94 | Keyboard and mouse | Dictate monitors keyboard and mouse events across apps without keeping a keystroke log. It starts intercepting editing keys once dictation starts and releases them on **Esc** or if the interface stalls for over two seconds. |
| 95 | Diagnostics | Under **Advanced settings**, enable **Keep a diagnostic log for bug reports**. Logs can include timings, app names, window titles and service addresses. Review them before sharing. |
| 96 | Update checks | **Automatically check for updates** checks GitHub daily. Turn it off to disable daily requests. Use **Check now** for a manual check. |
| 97 | Update installation | You decide when to install. The installed app checks the installer against the release checksum and can restart after installation. Portable copies open the release page. |
| 98 | Removal | Uninstall through Windows Settings. The data folder stays by default. Deleting it also removes your models. Recordings elsewhere remain. For the ZIP, turn off **Start with Windows**, quit and delete the extracted folder. |

## Further reading

- [Speech services, text cleanup and troubleshooting](setup.md)
- [Privacy and saved files](setup.md#privacy) and [webcam recordings](webcam-dictation.md)
- [Text insertion tests by application](supported-targets.md). The results cover a limited set of applications and scenarios.
- [Build and contribution guide](../CONTRIBUTING.md)
