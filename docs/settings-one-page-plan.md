# One-page Settings — the layout

2026-12-03. Step 3 of `docs/settings-review.md` §6, read against §3–§5 and `src/settings.cpp`
(`build_controls`, `Settings::normalise`). Confirmed and built 2026-12-04, as listed below, with
two answers to questions the review left open:

- **Live preview on This PC is always on** (`ServerSettings::live_preview_in_effect`). The box
  is greyed and ticked there; what was chosen for a speech service is kept in
  `server.live_preview` and comes back with that radio.
- **The words list is its own switch** (`set_vocabulary`). Saving with words in it turns
  `context.send` on; an empty list sends nothing and leaves the key alone.

The folds are functions in `src/settings.h` (`speak_choice_of`, `apply_speak_choice`,
`set_diagnostic_log`, `set_vocabulary`, `speech_choice_shown`), tested in
`tests/test_settings.cpp`, including a file that sets every key the window no longer shows and
comes back byte-identical from a visit with nothing touched.

To see the window without installing it, from a settings file of your own making (never the live
one, which the tool refuses):

    build-windows-msvc-debug\bin\Debug\kd_settings_preview.exe --settings C:\temp\try.json --page main --out main.png

`--page advanced` takes the Advanced page. The colours are the file's `overlay.theme`. The
window is drawn off screen and never takes the focus; the title bar is therefore drawn inactive.

## The Settings page (two columns, no tabs)

**Speech recognition**
1. ◉ On this PC (recommended) — first, and selected on a first run
2. Download speech model (728 MB), with its status line or progress bar
3. ○ A speech service
4. Address
5. API key
6. Model
7. Test, with its result lines
8. Show words as they are recognised — speech service only

**Dictation**
9. Hotkey
10. Hold to talk
11. When I speak: show in the pill, type when I finish / type as I speak
12. Stop listening after: 30 s … never

**Microphone**
13. Microphone

**Your words**
14. The vocabulary list — greyed, with a note, under This PC

**General**
15. Start with Windows
16. Check for updates, 17. Check now (the version shown beside them)
18. Colours: follow Windows / light / dark
19. Advanced ›

OK and Cancel at the bottom.

## The Advanced page

- **Editing in the pill:** other keys while the pill is open; click and scroll inside the pill
- **Dictation:** a pause this long ends a sentence
- **Typing:** paste (fast) / simulated keys (works everywhere); Ctrl+Shift+V everywhere; wrap the
  dictated text (Before, After)
- **The pill:** where it shows (4 choices); hide it from screenshots
- **Diagnostics:** keep a diagnostic log for bug reports
- **Buttons:** Restore defaults, Save settings…, Restore settings…, ‹ Back

## Settings file only — no control

The three word-stability numbers (N, M, T); the typing batch size, delay and paste wait; the
per-app rules; the pill's font, size and three colours; the "custom" colour scheme; keep the last
dictation; the log level; the vocabulary on/off switch (`context.send`). The Cadence list and its
interval are folded into "When I speak"; "in batches" is no longer offered.

## Where today's code differs from the review

1. **First choice.** The Speech tab opens with the address box first and "A speech service"
   selected, because `ServerMode::Local` is the built-in default. The window will select This PC
   when nothing is set up. The built-in default stays, so an older file with no `server.mode`
   still loads as a speech service.
2. **Live preview.** The code offers it under This PC too and passes the choice to the on-PC
   model. The review says it is always on there.
3. **Your words.** The list stays usable under This PC (its note only says the model ignores it)
   and has its own on/off switch.
4. **Lists.** Colours has a fourth choice, "custom". Stop listening offers six times plus
   "never"; the review shows three. All six stay.
5. **Logging.** A level list plus a file switch today. The one switch will control the log file;
   the level stays in the file (turning the switch on with the level at "off" sets it to "info").
6. **What the new lists cannot show** — "in batches", "custom" colours, "type when I finish" with
   editing off, a hand-set hotkey — each gets one extra entry, "as set in settings.json", so
   opening the window and pressing OK changes nothing.
7. **Advanced** is a second page of the same window, sharing OK and Cancel, not a second window.
8. **First run.** `src/main.cpp` already opens Settings when nothing is set up; only the window's
   starting state changes: This PC selected, focus on the Download button.
