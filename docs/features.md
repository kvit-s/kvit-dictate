# Kvit Dictate features

Kvit Dictate is a free, open-source Windows app for writing in English by voice.
Click where you would normally type, start dictation and speak. You can review a
whole message before inserting it, or watch the words appear in the other app
while you speak.

This list covers the Windows app, including options in the settings file and
features that appear only after something goes wrong. The numbers identify
features for discussion. They don't indicate priority.

- **Both** means the feature is in the [GitHub preview, v1.0.0-rc5](https://github.com/kvit-s/kvit-dictate/releases/tag/v1.0.0-rc5)
  and the newer Windows source at revision `60221b7`.
- **Source** means the feature requires a newer build than rc5.
- **rc5** marks a choice specific to that download. Upgrades can keep older settings.

| Items | Section |
|---|---|
| 1–10 | [Text delivery](#text-delivery) |
| 11–22 | [Missing text and retries](#missing-text-and-retries) |
| 23–35 | [Starting, pausing and finishing](#starting-pausing-and-finishing) |
| 36–45 | [Editing in the preview](#editing-in-the-preview) |
| 46–54 | [Preview and feedback](#preview-and-feedback) |
| 55–69 | [Voice recognition and setup](#voice-recognition-and-setup) |
| 70–80 | [Recordings, history and speech habits](#recordings-history-and-speech-habits) |
| 81–92 | [Experimental lip reading](#experimental-lip-reading) |
| 93–102 | [Windows integration, privacy and maintenance](#windows-integration-privacy-and-maintenance) |

To find the settings file, right-click the icon by the clock and choose
**Open settings folder**. Quit Dictate before editing `settings.json` directly.

## Examples by task

| Task | How to use Dictate | Items |
|---|---|---|
| Write into a remote desktop | If the remote app accepts keyboard input but has no shared clipboard, use simulated keys for the desktop viewer. Keep paste for local apps. If the preview is missing from a shared screen, check its capture setting. | 1, 4, 12, 52, 54 |
| Dictate a prompt into a terminal | Pick the editable preview. Paste a filename into the draft, resume speaking and check the result. With paste selected, Dictate can use the terminal's Ctrl+Shift+V shortcut. Check the prompt before running it. | 3, 26, 37, 41, 45 |
| Correct a name in a message | Click the name to pause the microphone, select it and type the correction. Press Enter to insert the draft. If you often dictate that name, a speech service may accept it as a vocabulary hint. | 26, 36–39, 63 |
| Keep a screenshot on the clipboard | Choose keystrokes if you want to leave the clipboard untouched. In the newer build, even in paste mode, Dictate can switch to typing when it can't back up an image. | 1, 8–10 |
| Recover a missing paragraph | Check the field first. If the app ignored the paste, try **Send another way**. If the window disappeared, look for **Copy unsent text** in the newer build. If you need a second copy later, use **Copy the last dictation** when enabled. | 11–22 |
| Take notes without a network connection | Download the English model first. Choose a microphone, use a short pause between phrases and let Dictate keep listening while you think. | 27, 30–31, 55–59 |
| Review speaking habits | In the newer build, opt in to voice recordings. Compare weekly counts and listen to the passage around a repeated phrase to see whether the transcript matches what you said. | 70–73, 78–80 |
| Dictate without opening the microphone | In the newer build, set up lip reading, use the camera shortcut, mouth a sentence and pause. Correct the preview before you insert the result. | 81–92 |

## Text delivery

**When the text goes in** and **how it goes in** are separate choices.
For example, you can review a paragraph, correct a name, then have Dictate type
the entire paragraph as keystrokes into a remote desktop. You can keep paste
as the default for apps on your own PC.

| Timing | Simulated keystrokes | Clipboard paste |
|---|---|---|
| After review | Press Enter and Dictate types the corrected draft without using the clipboard. | Press Enter and Dictate pastes the corrected draft in one operation. |
| During speech | Dictate types groups of words as the recognizer settles on them. | Dictate pastes successive groups of words. The app may see several paste commands. |

On a fresh installation, rc5 starts with **live typing and keystrokes**.
The newer source starts with **an editable preview and paste**. In rc5, see
**Settings → Injection** for the method and **Dictation** and **Compose buffer**
for timing. In the newer build, see **Advanced settings → Typing → How text
goes in** and **Settings → When I speak**.

| No. | Feature | Use and limits | Version |
|---|---|---|---|
| 1 | Simulated keystrokes | Dictate sends Unicode characters through Windows keyboard input. This is useful when paste is unavailable, a shortcut does something else, or a remote desktop doesn't share the clipboard. The receiving app must accept simulated input. | Both |
| 2 | Clipboard paste | Dictate temporarily puts plain text on the clipboard and presses Ctrl+V. A whole paragraph can go in at once, which helps if an app drops characters during fast typing. | Both |
| 3 | Terminal paste | Dictate uses Ctrl+Shift+V in recognized terminals. You can select that shortcut for every app or specify it for a particular program. Its effect depends on the receiving app. | Both |
| 4 | Different methods by app | Set a default, then override it by executable name. For example, paste into an editor and type into a remote desktop. The choice applies to every window of that program, including different sites in one browser. | Both |
| 5 | App exclusions | Mark a program as unsupported to stop Dictate from starting there. In rc5 you can edit the list in Settings. The newer build reads it from `app_policies` in `settings.json`. | Both |
| 6 | Typing speed | Set characters per batch and the delay between batches for programs that miss fast keystrokes. The defaults are 32 characters and 1 millisecond. In the newer build these controls are in the settings file. | Both |
| 7 | Line breaks and tabs | In keystroke mode, a line break generates a real Enter keypress. A chat or terminal may act on it. A tab goes in as a Unicode character. Consider paste for multiline drafts. | Both |
| 8 | Clipboard restoration | After a paste, Dictate tries to restore what you copied earlier unless you copied something new. The default wait is 1.2 seconds. Backups are limited to 4 MiB. In rc5 a large image or unsupported format can be lost. | Both |
| 9 | Clipboard backup failure | If Dictate can't preserve every clipboard format, it leaves the clipboard alone. For one line without tabs, it tries keystrokes instead. For a multiline draft or text containing tabs it offers recovery. It doesn't automatically retry every failed paste. | Source |
| 10 | Clipboard history | For temporary pastes, Dictate asks Windows to exclude the text from clipboard history and sync. Other clipboard tools may still see it. Choosing **Copy** deliberately replaces the clipboard. | Source |

## Missing text and retries

Windows can accept the keystrokes or paste command even if the app ignores them.
Check the destination before retrying, especially if only part of a draft appeared.

| No. | Feature | Use and limits | Version |
|---|---|---|---|
| 11 | Send another way | After Windows accepts a whole draft, the preview offers **Send another way**. If Dictate pasted the draft, it tries keystrokes. If it typed, it tries paste. This option doesn't appear for each word in live typing. | Both |
| 12 | Remember the alternative | When Windows accepts the retry, Dictate saves the other method for that program. Other programs keep their settings. Dictate can't verify what appeared in the field. | Both |
| 13 | Manual copy | Use **Copy** after insertion to put the draft on the clipboard and paste it yourself. This leaves the app's usual insertion method unchanged. A keystroke or a click elsewhere dismisses the retry buttons. | Both |
| 14 | Retry limits | If focus moved or retrying with keys would involve tabs or line breaks, Dictate offers a copy instead. An automatic switch to keys because the clipboard couldn't be backed up doesn't change the program's saved preference. | Source |
| 15 | Original window and field | Dictate remembers the window, process, thread and focused control where Windows provides one. It checks again before sending text and between batches of keys. It can't always tell two fields apart inside the same browser window. | Both |
| 16 | Brief interruptions | During a whole draft, Dictate tolerates a brief change of window. At insertion time it can wait up to five seconds for the original destination to return. If another window is in front, Dictate doesn't paste the draft there. | Source |
| 17 | Insert now | If the original window still exists, **Insert now** tries to bring it back and insert the unsent text. You can also choose **Copy** or close the notice. | Source |
| 18 | Copy unsent text | If insertion fails, the menu by the Windows clock can copy the latest unsent text. A failed live insertion can leave only the missing portion here. Closing the notice leaves this option available until the text is copied, cleared, replaced or the app closes. | Source |
| 19 | Earlier recovery behavior | If a whole draft can't be inserted or the app finds an interrupted draft on startup, rc5 can put it directly on the clipboard. The newer build offers a choice first. | rc5 |
| 20 | Copy the last dictation | Keep the last submitted text on disk and copy it again from the menu by the clock, even after restarting. The next submission replaces it. This is separate from unsent text. | Both |
| 21 | Interrupted draft | Save pending preview text periodically so it can be recovered after the app closes unexpectedly. The most recent words may be missing. This and the last dictation are plain-text files, on by default in rc5 and off on a fresh newer build. | Both |
| 22 | Clear saved text | Turn off either recovery option to remove its file, or clear both from the menu when idle. This leaves recordings and clipboard history alone. | Source |

## Starting, pausing and finishing

| No. | Feature | Use and limits | Version |
|---|---|---|---|
| 23 | System-wide shortcut | Press **Win+Y** while the destination app has focus. Dictate runs by the clock, so you can start writing without opening a separate editor. | Both |
| 24 | Shortcut choices | Choose Win+Y, Win+J, Win+O, Ctrl+Win+Space, F13 through F24, right Ctrl, right Alt or Caps Lock. You can use one finger or a programmable button. Assigning a single key can take over its usual function. | Both |
| 25 | Push to talk | Hold the shortcut to speak. Releasing any key in the combination finishes the dictation. Recognition runs while you hold it. Live typing can insert words before you let go. | Both |
| 26 | Editable draft | Press once to start. The words wait in a preview near the cursor. Press **Enter** to insert the draft. That Enter is consumed by Dictate. In chat, pressing Enter again may send the message. | Both |
| 27 | Live typing | Press once to start and again to finish. Dictate inserts words as they settle and doesn't rewrite them if the recognizer revises the text later. You can set how many partial results must agree, how many characters to hold back and how long to wait. In the newer build, edit `stability` in `settings.json` to adjust these values. | Both |
| 28 | Timed batches | You can also insert text at intervals or wait until the end without editing. In rc5 choose the timing under **Cadence**. The newer build preserves these choices in the settings file. | Both |
| 29 | Cancel | Press **Esc** to discard pending words and stop. Text already inserted stays in the destination. Cancellation can't recall audio or text already sent to a service. | Both |
| 30 | Sentence pause | Set the silence that ends one spoken phrase while listening continues. The default is 0.8 seconds. The newer Settings window offers 0.5, 0.8, 1, 1.5, 2 and 3 seconds. | Both |
| 31 | End after silence | Independently choose when Dictate stops listening and finishes the draft. The default is two minutes. The newer presets range from 30 seconds to 30 minutes. Choose **Never** for long pauses. | Both |
| 32 | Ordinary keyboard and mouse use | When Dictate types live, typing yourself can end dictation. Clicking outside the preview can finish either mode. Moving the pointer or scrolling alone doesn't end dictation. | Both |
| 33 | Menu controls | Right-click the icon by the clock to start or stop. Double-click it to open Settings. Starting the app again also opens Settings. The newer menu lists voice and lip reading separately. | Both |
| 34 | Long dictations | While a session is active, Dictate asks Windows to keep the display and PC awake. When dictation finishes it releases that request. | Both |
| 35 | Waiting for the model | If the model is loading, Dictate can remember the shortcut until it is ready. In the newer build, a second press or Esc cancels the wait. Typing during a voice startup cancels the wait and goes to the active app. | Both |

## Editing in the preview

| No. | Feature | Use and limits | Version |
|---|---|---|---|
| 36 | Pause to correct | Click in the preview, type or use an editing key. Dictate closes the microphone and lets you edit the words you can see, including the most recent provisional words. | Both |
| 37 | Resume after an edit | Press the voice shortcut again to reopen the microphone. New speech continues at the end of the draft. While already listening in this mode, pressing the shortcut again doesn't insert the text. | Both |
| 38 | Selection | Click to position the cursor, drag to select, hold Shift as you move, or use Ctrl+A. Typing over a selection replaces it. Mouse editing can be disabled. | Both |
| 39 | Navigation | Use arrows to move the cursor and Ctrl+Left or Ctrl+Right to move by word. Home and End jump to the ends of a line. Ctrl+Home and Ctrl+End jump to the start and end of the draft. | Both |
| 40 | Deletion | Backspace and Delete remove a selection or one displayed character at a time. Add Ctrl to remove a word. The editor keeps combined characters and emoji together. | Both |
| 41 | Cut, copy and paste | Ctrl+X, Ctrl+C and Ctrl+V work inside the preview. For example, paste a filename into a spoken instruction. If the selection can't be copied, Cut leaves it in place. | Both |
| 42 | Undo | Ctrl+Z undoes manual edits, including the cursor and selection, for up to 64 steps. Speech itself doesn't add undo steps. | Both |
| 43 | Scroll back | Scroll through a long preview while speaking. After about six seconds without scrolling, the preview follows new words again unless you are editing. | Both |
| 44 | Other shortcuts | For keys such as Ctrl+S or F5, choose whether to show the shortcut in the preview and ignore it or finish dictation and pass the key to the destination. | Both |
| 45 | Text before and after | Set a prefix, a suffix or both. For example, mark a spoken prompt with `[dictated: …]` so a reader can allow for transcription errors. Dictate adds the marker at insertion, outside your editable words. | Both |

## Preview and feedback

| No. | Feature | Use and limits | Version |
|---|---|---|---|
| 46 | Preview placement | Show words beside the cursor, at its estimated position in the text, as a small listening sign, or hide the preview. Windows doesn't always report the cursor position. Choose a visible text preview if you want to review edits. | Both |
| 47 | Provisional words | The editable preview dims words the recognizer may still change. You can scroll back through several sentences while your document stays in focus. | Both |
| 48 | Shortcut reminders | The preview shows how to finish, cancel, edit or resume for the current mode. With mouse editing on, you can also click the microphone control to resume. | Both |
| 49 | Input level | Watch the microphone level in the preview while dictating. The tray icon changes shape when the microphone opens. Its tooltip gives more detail about the app's state. | Both |
| 50 | Slow transcription | If speech was detected and text is delayed, the preview can show how many seconds behind it is. This helps distinguish a slow response from a silent microphone. | Both |
| 51 | Speech detection | If the input meter shows sound but the recognizer isn't detecting speech, the newer preview suggests speaking up or checking the microphone. | Source |
| 52 | Screen sharing | Ask Windows to hide the preview from screenshots and screen sharing. Turn this off if you can't see it over a remote desktop. Text already inserted into another app is still visible. | Both |
| 53 | Appearance | Follow Windows or choose a light or dark theme for Settings and the preview. You can customize the preview font, size and colors in rc5's controls or the newer settings file. | Both |
| 54 | Remote keyboard recovery | If a remote session loses a key release, Dictate checks whether a modifier is still held before letting it block the next shortcut. | Source |

## Voice recognition and setup

| No. | Feature | Use and limits | Version |
|---|---|---|---|
| 55 | Offline English dictation | Download the 728 MB Nemotron speech model once. Recognition runs on your CPU. You don't need a GPU, separate server, Python installation, account, subscription or API key. Local audio stays on your PC. | Both |
| 56 | Model download | Start the download from Settings, follow progress and let Dictate check the files. The app downloads the model separately from the installer and ZIP. | Both |
| 57 | Cancel and retry | Click the progress bar to cancel. On retry, Dictate reuses complete files and restarts an interrupted speech file. | Source |
| 58 | Input device | Follow the Windows default microphone or pick a particular headset, microphone or audio input. If the input disconnects, Dictate stops the session. | Both |
| 59 | Microphone check | See a local level meter for up to 15 seconds, including before downloading a model. The check doesn't save or upload audio. You can stop early or open Windows microphone permissions. | Source |
| 60 | First-use guidance | The newer Settings window starts with **On this PC** selected. Instructions reflect your shortcut, hold setting and choice of live typing or editing. If setup is incomplete the shortcut takes you to Settings. | Source |
| 61 | Your own speech service | Connect to an OpenAI-compatible transcription service on your own computer, on another machine or with a provider. Specify an address and optionally a model and API key. The service receives your audio and may charge for use. | Both |
| 62 | Live service preview | See intermediate results or wait for the end of a phrase. Live preview can resend audio and increase service costs. This setting controls when results arrive, independently of when you insert them. | Both |
| 63 | Vocabulary hints | Supply names, acronyms and technical terms, one per line, up to 256 terms. The service can use them as a prompt or ignore them. The offline English model doesn't use a custom vocabulary. | Both |
| 64 | Test setup | **Test** loads the local model or checks the service connection without recording from the microphone. The newer check contacts the transcription address without audio and distinguishes address, authorization and connection errors. A response doesn't prove a complete dictation will work. | Both |
| 65 | Lost connection | Dictate retries a lost connection. In the newer build the preview explains when the selected service is unavailable. Pressing the shortcut during a retry delay requests another attempt. It doesn't silently switch providers. | Both |
| 66 | Service credentials | Windows encrypts the saved API key for the current user. In the newer build, changing the service address clears the key field, remote keys require HTTPS and audio uploads don't follow redirects. | Both |
| 67 | Optional text cleanup | With a compatible text service, request punctuation and filler removal for whole drafts. This can transmit text before you finish. In rc5 the control is in Settings. In the newer build it requires service mode and `normalizer` in the settings file. Local mode disables remote cleanup in that build. | Both |
| 68 | Cleanup preferences | Request casual, semi-formal or formal writing, prose or lists, and general or email text. If the service fails or drops a protected term, Dictate keeps the original passage. Manual editing stops further cleanup for that session. | Both |
| 69 | Direct connection to a custom Dictate server | The rc5 Server tab also offers a direct connection to a server implementing the project's own protocol. The newer desktop app offers local recognition and OpenAI-compatible services. | rc5 |

## Recordings, history and speech habits

Recording is optional. The saved history is independent of the two single-draft
recovery files in items 20 and 21.

| No. | Feature | Use and limits | Version |
|---|---|---|---|
| 70 | Voice recordings | Keep audio and text on your PC. In the newer build use **Save voice dictations**. In rc5 recording requires a settings file choice. It's off on a fresh installation. | Both |
| 71 | Searchable history | With recording enabled, open **Dictation history** to browse by day and time, search by text or application, see duration, replay voice recordings and copy text. An interrupted record may be marked unfinished. | Both |
| 72 | Skip one recording | Choose **Do not record this session** before finishing to remove the current recording. The newer build also skips both recovery files for that session. This doesn't recall data already sent to a service. | Both |
| 73 | Storage management | Open the recordings folder from the menu by the clock. The default storage limit is 8 GiB. When another recording starts, Dictate can remove older recognized sessions to make room. The folder, size limit and age limit can be set in the settings file. | Both |
| 74 | Optional webcam video with speech | Save the full camera view alongside the microphone recording. Choose a camera and optionally prefer 1080p. Transcription still uses the audio. Video stays local. | Source |
| 75 | Recording alignment | A timing file links video frames to positions in the audio. Editing pauses both inputs. Resuming continues the audio and starts a new video segment. | Source |
| 76 | Recording summary | See total count, disk use, audio length, time with matching video, camera frame rate and start delay. Refresh the list or open a recording's folder. | Source |
| 77 | Recording labels | Select one or several recordings and label the voice as normal, soft, whispered or silent, and the background as quiet or noisy. You can clear labels or leave one field unchanged. | Source |
| 78 | Speech habits | Compare weekly counts per 100 words of repeated words and phrases, possible unfinished sentences, hedges and fillers. Counts reflect what the speech model transcribed. It may omit sounds such as “um.” | Source |
| 79 | Examples from your recordings | See which words you repeat most. Play a recording from just before a repeated word, repeated phrase or possible break in a sentence. | Source |
| 80 | Recording visibility and cancellation | The tray menu reports what is being saved. **Esc** discards pending text and removes session video or lip pictures, but saved audio or transcripts can remain. Turning off recording doesn't erase earlier sessions. | Source |

## Experimental lip reading

These options are in the newer source. Lip reading makes more errors than
speech recognition, especially when mouthing words silently. The published
measurements in the [lip reading notes](lip-reading.md) cover saved clips
from one person. They don't establish live accuracy across people or cameras.
The notes also describe an unresolved question about the model licence.

| No. | Feature | Use and limits | Version |
|---|---|---|---|
| 81 | Webcam dictation | Whisper, speak or mouth words silently. The app processes the camera images locally with the microphone closed. You can use this without downloading the speech model. Voice and lip reading run separately. | Source |
| 82 | Separate shortcut | Choose a camera and set a second shortcut, initially **Win+J**. The shortcut stays available to Windows until setup is complete. You can also start from the tray menu. | Source |
| 83 | Download and removal | Download the model and its runtime together, about 2 GB. You can cancel, retry or remove the download. You don't need to install Python yourself. | Source |
| 84 | Startup and memory | Keep the model ready in about 2.2 GB of memory or load it when you start. With loading on demand, Dictate releases it after ten idle minutes. | Source |
| 85 | Sentence detection | Rest your lips to see each sentence. Under **Lip reading**, choose a pause from 0.5 to 3 seconds. The default is one second. The voice pause is separate. | Source |
| 86 | Camera feedback | The preview can flag poor lighting, too much distance, a slow camera or a missing face. If too much of a sentence was out of view, Dictate can drop it and tell you. | Source |
| 87 | Review before insertion | Lip reading uses an editable draft even if voice uses live typing. Editing closes the camera. Resume with the lip reading shortcut. If the last sentence is still being read, the first Enter closes the camera for review and the next inserts the text. | Source |
| 88 | Personal model | Record 80 guided sentences aloud, whispered or mouthed silently. Pause and continue another day. Dictate trains locally on 60 sentences and measures errors on the other 20 before and after training. | Source |
| 89 | Model selection | Use the original model, choose a finished session by date or always use the newest one. Compare error rates and training counts. If the selected model is missing, the app warns you and uses the original. | Source |
| 90 | Model backups | Export a chosen session with its model, sentences and results. Including the face and mouth pictures is optional. Import a backup from this PC or another one. | Source |
| 91 | Training data removal | Training saves small grayscale pictures of your face and mouth on this PC. Delete individual sessions, unfinished sessions or all sessions. Exported backups and saved dictations remain separate. | Source |
| 92 | Save lip dictations | Separately opt in to saving face and mouth images with the corrected text. The shared recording limit applies. History marks these entries as lip reading. They have text to copy and no audio to play. | Source |

## Windows integration, privacy and maintenance

| No. | Feature | Use and limits | Version |
|---|---|---|---|
| 93 | Windows installer | Use x64 Windows 11 or Windows 10 version 1809 or later. Install for your account or choose all users, which can require administrator approval. A desktop shortcut is optional. The rc5 installer is unsigned. | Both |
| 94 | Portable ZIP | Extract the whole folder and launch `kvit-dictate.exe`. Keep the helper and runtime beside it. The ZIP and installed copy use the same Windows user's settings and models. | Both |
| 95 | Sign-in and tray | Start automatically with Windows if desired. Use the menu by the clock to open Settings, find the settings folder or quit. The newer menu also shows model status. | Both |
| 96 | Settings backups | Save your choices to a file, inspect a restored setup before applying it or restore defaults. Settings can contain service addresses and vocabulary. You may need to re-enter a service key on another PC or Windows account. | Both |
| 97 | Destination checks | Dictate checks for the Windows secure desktop, higher-privilege windows and recognizable password fields. Browser, terminal and custom password prompts can escape detection. Avoid dictating secrets. | Both |
| 98 | Shortcut and editing safeguards | Dictate monitors keyboard and mouse events across apps without keeping a keystroke log. If the interface stalls for over two seconds, it stops intercepting editing keys. The newer build waits for a confirmed start before taking editing keys and releases them immediately on Esc. | Both |
| 99 | Diagnostics | Optionally save a log for troubleshooting. It can include timings, app names, window titles and service addresses. Review it before sharing. This is separate from saving voice recordings and transcripts. | Both |
| 100 | Update checks | Check GitHub manually or let Dictate check daily. Preview builds can find newer previews. You can turn off daily checks while continuing to dictate offline. | Both |
| 101 | Update installation | You decide when to install. The installed app checks the downloaded installer against the release checksum and can relaunch after installation. Portable copies open the release page. | Both |
| 102 | Removal | Uninstall through Windows Settings. By default, the data folder stays. Choosing to delete it removes its contents, including models. Recordings stored elsewhere remain. For a ZIP copy, disable sign-in startup and quit before removing the program folder. | Both |

## References

- [Windows setup and first dictation](../README.md) and the [rc5 instructions](https://github.com/kvit-s/kvit-dictate/blob/v1.0.0-rc5/README.md)
  describe different defaults. The [rc5 controls](https://github.com/kvit-s/kvit-dictate/blob/v1.0.0-rc5/src/settings.cpp)
  and [newer controls](../src/settings.cpp) show the choices in each version.
- [Text insertion](../src/injector.cpp), [delivery and retries](../src/main.cpp)
  and [window checks](../src/target_wait.h) cover items 1–22.
  The [target measurements](supported-targets.md) have gaps. Detecting a
  terminal or sending input doesn't establish compatibility with every app.
- [Shortcuts](../src/hotkey.cpp), [editing](../src/edit_buffer.cpp),
  [preview](../src/overlay.cpp) and [listening feedback](../src/listening_note.cpp)
  cover items 23–54.
- [Speech setup and text cleanup](setup.md), [voice and video recordings](webcam-dictation.md),
  [history](../src/history.cpp), [speech habits](../src/speech_habits.cpp) and
  [lip reading](lip-reading.md) cover items 55–92.
- [Installer](../packaging/windows/kvit-dictate.iss), [settings](../src/settings.h)
  and [updater](../src/updater.cpp) cover items 93–102.
