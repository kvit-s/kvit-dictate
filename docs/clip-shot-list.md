# Shot list: the 30-second clip

One screen recording, about 30 seconds, to show in GitHub threads where people ask for what
kvit-dictate already does: editing the text before it is pasted (Handy discussions 2009, 1916,
2041 and 2412) and dictating against a speech server of one's own (Hex issues 603 and 957). The
same clip goes at the top of `README.md`, where an HTML comment marks its place.

It has to show three things in one take, without cuts, so that nobody can read it as staged:

1. Words appear in the pill while you talk, recognised by your own OpenAI-compatible speech
   service (`http://your-gpu-box.lan:10301`, Qwen3-ASR 1.7B).
2. A word the model got wrong is fixed in the pill, in the middle of the dictation.
3. Enter puts the corrected text into an agent's prompt box, and the agent starts on it.

## Before recording

| Step | Why |
|---|---|
| Install the build the README will link to: today's main, or a pre-release made from it. | v1.0.0-rc5 has the older five-tab Settings window, so a viewer who installs it sees something other than the clip and the README describe. |
| Settings → **A speech service**: address `http://your-gpu-box.lan:10301`, model `Qwen/Qwen3-ASR-1.7B`, **Show words as they are recognised** ticked. Press **Test** and wait for the green result. | Without the tick nothing appears in the pill until you pause. With it the pill updates about once a second: on 2026-12-11 a 14-second recording replayed through today's translator against this service gave 9 updates, the first 1.8 s in. |
| Settings → **Advanced settings** → The pill: **untick "Hide the pill from screenshots and screen sharing"**. Tick it again when you are done. | It is on by default and on in your settings. While it is on, Windows leaves the pill out of every screen recording, so the clip would show text arriving from nowhere. |
| Record a region about 1600 × 900 around the agent's prompt box, not the whole screen. Snipping Tool's **Record** mode does this. | The pill's text is 14 px. On your 3840 × 2160 screen at 100 % scaling, a full-screen recording shrunk to GitHub's player width makes it unreadable. |
| Choose the agent window you already dictate into. VS Code's integrated terminal has worked before; Windows Terminal is listed as not yet measured in `docs/supported-targets.md`. | The clip should show ordinary use, in a window where you know the text lands. |
| Pick a prompt with one word the model reliably mishears, and say it two or three times first to make sure it still does. A project name or a command-line flag is the usual candidate. | The fix has to happen on camera. If the model hears the word correctly during the take, fix whichever word it did get wrong, or record again. |
| Clear the agent's prompt box and put the caret in it. | The pill opens beside the caret. |

## The take

| Time | You do | The viewer sees |
|---|---|---|
| 0:00–0:03 | Optional: Settings is open on **A speech service**, showing the address and the green Test result. Close it with **OK**. | That the words come from a server on your own network. Leave this shot out if the host name should not be public. |
| 0:03–0:05 | Press **Win+Y**. | The pill opens beside the caret, with the line *Enter to finish · Esc to cancel · type or click to edit* along its bottom. |
| 0:05–0:14 | Say the first half of the prompt, including the word that gets misheard. | Grey words appear about once a second and turn solid when you pause. The wrong word is visible. |
| 0:14–0:20 | Click just after the wrong word, press **Ctrl+Backspace** to delete it, type the right word. | The microphone closes as soon as you click, and the line along the bottom of the pill changes to *Enter to finish · Esc to cancel · Win+Y to resume*. The correction is made in the pill, not in the agent's box. |
| 0:20–0:26 | Press **Win+Y** and say the rest of the prompt. | The microphone opens again; new words appear after the corrected text. |
| 0:26–0:28 | Press **Enter**. | The pill closes and the whole corrected prompt appears in the agent's box. |
| 0:28–0:30 | Press **Enter** again. | The agent starts working. The first Enter only pastes: kvit-dictate keeps it and does not pass it on, so the prompt is sent only by this second press. |

Things that would spoil the take:

* **Pressing Win+Y while the microphone is open does nothing.** Finishing is Enter; Win+Y only
  starts or resumes.
* **A click outside the pill ends the session** and types what is there. Click inside the pill
  to edit.
* **Escape throws everything away.**
* **Two minutes without speech ends the session** (the default for *Stop listening after this
  much silence*). Time spent editing does not count towards it.

## After recording

1. Tick **Hide the pill from screenshots and screen sharing** again.
2. A video in a repository on a free GitHub plan may be at most 10 MB. If the recording is
   larger, re-encode it, for example
   `ffmpeg -i clip.mp4 -vf scale=1600:-2 -c:v libx264 -crf 28 -an clip-small.mp4`
   (`-an` drops the sound; keep it if the clip should have your voice).
3. In GitHub's web editor for `README.md`, drag the file onto the empty line after the HTML
   comment near the top. GitHub uploads it and writes a link there that it plays inline. The same
   link works in a discussion or issue comment.
