# Settings for a first public release — review and proposal

2026-11-30. Read against `src/settings.cpp` (`build_controls`, `Settings::normalise`) and the
settings file the author dictates with every day on this PC.

**Done 2026-12-01:** §2's defaults, and the first group of §6 step 2 — Clean-up, the transcript
log, the two refuse switches, and the two anchor-confidence controls (which nothing reads yet,
`src/main.cpp` at `overlay_mode_for`). Each is still read from `settings.json`. Then the
labels: every control on the five tabs reworded in plain words, and the tabs renamed Speech,
Editing, Dictation, Typing, Appearance & privacy (`README.md`, `docs/setup.md` and the release
notes follow). The two silence timers are lists of seconds and minutes, with "never" as the
last entry of the second instead of its own check box.

**Done 2026-12-04:** step 3, the one-page layout, as `docs/settings-one-page-plan.md` lists it —
one Settings page and an Advanced page in the same window, "When I speak" for the cadence and
pill editing, and a first run that opens on This PC with the download as the default button.
Live preview is always on for This PC, and the words list is its own switch. Step 4's README and
`docs/setup.md` changes are made.

## 1. What a new user meets today

Five tabs — Server, Compose buffer, Dictation, Injection, Overlay & privacy — holding **56
inputs** and five buttons along the bottom. Of the 56, a new user needs about **six**: where the
speech comes from, the hotkey, hold-to-talk, the microphone, start with Windows, updates.

What makes it hard to read is not only the count:

* **Internal names on the screen.** "Compose buffer", "Cadence", "N — hypotheses compared",
  "M — clusters retracted from the decode head", "SendInput (KEYEVENTF_UNICODE)", "UIPI",
  "Minimum anchor confidence", "#AARRGGBB", "DIP", and a per-app box that wants
  `process.exe = sendinput | clipboard [, ctrl-shift-v]`.
* **Settings that reach across tabs.** Ticking "Let me edit the pill" (Compose buffer tab) or
  "Clean-up" (Server tab) silently moves the Cadence combo on the Dictation tab, and the dialog
  needs a paragraph to explain that it did.
* **Switches that do nothing.** "Log recognised text to a transcript file" and its two
  retention boxes are compiled out of release builds (`KD_ENABLE_TRANSCRIPT_LOG`), so in the
  build a user installs they are three dead controls. "Refuse elevated targets" cannot be
  turned off in any meaningful way — Windows blocks the typing anyway. The vocabulary list is
  ignored by the on-PC model (`NemotronBackend::set_context`), the choice most new users will
  make.
* **The first screen asks the wrong question first.** It opens on an address box and the
  "OpenAI-compatible speech service" radio, already selected. Someone who just installed a
  dictation app has no speech service; their path — "This PC", download 728 MB — is the second
  radio and a button in the other column.

## 2. The defaults a new user gets are not the ones you use

| | Fresh install | Your settings on this PC |
|---|---|---|
| When text arrives | `immediate` — typed into the document while you speak | `end-of-session` — waits in the pill, typed when you finish |
| Edit in the pill first | off (forced off by the cadence above) | on |
| Where the preview shows | `inline` — guessed caret position | `floating-pill` |
| How text is typed | `sendinput` — simulated keystrokes | `clipboard` — paste |

So a new user got a combination nobody dictates with daily. Your own policy list notes that
Windows 11 Notepad garbled simulated keystrokes (repeated and dropped characters) — and Notepad
is the first place a new user will try it. **Recommendation: ship your tested combination as the
default.** Decided and done: `first_run_stability()` and `first_run_inject()` in
`src/settings.h`, and `overlay_mode` there; a settings file that names its own choice keeps it.

## 3. Proposed: one page, no tabs, plus an Advanced page

```mermaid
flowchart TB
  subgraph S["Settings"]
    A["Speech recognition<br/>• On this PC (recommended) — Download model 728 MB<br/>• A speech service — address, API key, model, Test"]
    B["Dictation<br/>• Hotkey · Hold to talk<br/>• When I speak: show in the pill, type when I finish / type as I speak<br/>• Stop listening after: 30 s / 1 min / 2 min / never"]
    C["Microphone"]
    D["Your words — vocabulary list<br/>(speech service only)"]
    E["General<br/>• Start with Windows · Check for updates · Colours: Windows / light / dark"]
    F["Advanced…"]
  end
  A --> B --> C --> D --> E --> F
```

About eighteen inputs instead of 56, every label in plain words, nothing that changes something
elsewhere behind the user's back. The two-choice "When I speak" replaces the Cadence combo, its
interval box and the "Let me edit the pill" switch: "show in the pill, type when I finish" *is*
end-of-session with editing on; "type as I speak" *is* immediate with editing off. Periodic goes.

## 4. Every current control, and where it goes

**Keep** = on the main page. **Advanced** = on the Advanced page, unchanged. **File only** = no
control; still read from `settings.json`. **Remove** = gone from the release.

| Tab | Control | Goes to | Why |
|---|---|---|---|
| Server | This PC / speech service radios | **Keep**, This PC first and selected | The one decision a new install cannot work without |
| Server | Download Nemotron model | **Keep**, under This PC | |
| Server | Address, API key, Model, Test | **Keep**, under speech service | Model is needed for OpenRouter |
| Server | Live preview | **Keep** under speech service only; always on for This PC | On a paid service it re-sends audio every second (`docs/setup.md`) — that needs saying; on This PC it costs nothing |
| Server | Clean-up, Text service, Test | **Removed**; file only | Needs `/v1/text/normalize`, which only your server has; `docs/normalizer.md` says it was never used for a real dictation |
| Compose buffer | Let me edit the pill | **Keep**, folded into "When I speak" | |
| Compose buffer | Any other key…, mouse in the pill | Advanced | The defaults are right |
| Dictation | Hotkey, push to talk | **Keep** ("Hold to talk") | |
| Dictation | Ends the session after / never | **Keep** as a list of times | Milliseconds are not a unit people think in |
| Dictation | Ends a sentence after | Advanced, in seconds | Matters mostly for "type as I speak" |
| Dictation | Stability N, M, T | File only | Algorithm internals |
| Dictation | Cadence mode, interval | **Remove** as controls, folded into "When I speak"; periodic goes | |
| Injection | Default method | Advanced, as "Typing: paste (fast) / simulated keys (works everywhere)" | Default becomes paste, see §2 |
| Injection | Characters per batch, delay, paste settle | File only | |
| Injection | Ctrl+Shift+V everywhere | Advanced | |
| Injection | Refuse password fields, refuse elevated | **Removed** as switches; on by default, file only | A safety rule should not be a check box |
| Injection | Capture device | **Keep** ("Microphone") | |
| Injection | Per-app policy text box | File only | The pill already learns these ("learned from the pill" in your file) |
| Injection | Wrap the dictated text | Advanced | Useful, but only to someone dictating to a coding agent |
| Overlay | Presentation (4 modes) | Advanced; default floating pill | Inline depends on caret guessing, which `plan.md` §1.5 says fails in places |
| Overlay | Anchor fallback, minimum confidence | **Removed**; file only | Nothing reads them yet |
| Overlay | Colour scheme | **Keep**, three choices; "custom" becomes file only | |
| Overlay | Font family, size, three #AARRGGBB colours | File only | |
| Overlay | Check for updates, Check now, version | **Keep** | |
| Privacy | Log level, diagnostics to file | Advanced, as one switch "Keep a diagnostic log for bug reports" | |
| Privacy | Transcript log, size, age | **Removed** | Compiled out of release builds — dead in what users install |
| Privacy | Keep the last dictation | File only, on | A safety net nobody should have to find |
| Privacy | Start with Windows | **Keep** | |
| Privacy | Hide the pill from screenshots | Advanced | |
| Privacy | Vocabulary on/off + list | **Keep** the list as "Your words"; drop the separate on/off | An empty list already sends nothing; greyed with a note under This PC |
| Buttons | Save settings…, Restore settings… | Advanced | |
| Buttons | Restore defaults | Advanced | |

## 5. First run

Today the first run opens the full five-tab dialog. Proposed: the main page is short enough to
be the first run, opened with This PC selected and the download button the obvious next press.

```mermaid
flowchart LR
  I[Install] --> W["Settings opens<br/>This PC selected"]
  W --> D["Download speech model<br/>728 MB, progress bar"]
  D --> R["'Ready. Press Win+Y anywhere and talk.'"]
  R --> T[User dictates]
  W -. has a server .-> S["Speech service<br/>address + Test"] --> R
```

One thing worth adding later, not now: a "Try it" box on that page, so the first dictation does
not depend on the user finding a text field that accepts it.

## 6. Order of work

1. Defaults (§2) — a few lines in the struct defaults; change only after you decide.
2. Remove the dead and unfinished controls: Clean-up, transcript log, the two refuse switches.
3. Build the one-page layout and the Advanced page; move controls per §4.
4. Update `README.md` (it names "Settings → Server", "Settings → Dictation", "Settings → Overlay
   & privacy" in several places) and `docs/setup.md`.

Nothing here changes `settings.json`'s format: every key keeps loading, so your own file and any
tester's keep working.
