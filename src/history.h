// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
//
// The dictation history: every submission, read back out of the corpus as one page.
//
// ─── Why it is built from the corpus and not kept separately ────────────────────────────────
//
// corpus.h already writes, per session, the target process, a wall clock and — in the `end`
// event's `delivered` — exactly the text that was submitted. A second store holding the same
// text would be a second thing to bound, a second thing to switch off, and a second answer to
// "what did I say" that could disagree with the first. So the history is a *view*: it exists
// only where the corpus does, and it is gone the moment a session is.
//
// ─── Why a page and not a window ────────────────────────────────────────────────────────────
//
// What the user asked for is to look through what was submitted. That is reading, searching
// and copying a few hundred paragraphs, plus playing back the one that came out wrong — which
// a browser already does better than anything worth writing in Win32. The page is regenerated
// each time it is asked for, so it is a snapshot; it has no server and reaches nothing but the
// files beside it.
//
// The page is written to the corpus root, next to the session folders, so each entry plays its
// recording by a relative path and the folder stays self-describing if it is copied elsewhere.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "util/result.h"

namespace kd {

struct HistoryEntry {
    std::string session;  // the session's folder name under the corpus root
    std::string started;  // local wall clock of the start event, "2026-11-08T00:55:39"
    std::string target;   // the process the dictation went to, e.g. "Code.exe"; may be empty
    std::string text;     // what was delivered
    std::string reason;   // why the session ended; "unfinished" when it never said
    uint64_t audio_ms = 0;  // how long it lasted
    bool lips = false;      // read from the lips, so there is no sound to play
    // False when the session has no `end` event — still recording, or the process died. `text`
    // is then the recogniser's finals so far, which is the closest thing to what was meant.
    bool finished = false;
};

// One session's `events.jsonl`, as text. Pure, and forgiving: a line that does not parse is
// skipped rather than costing the entry, because a session killed mid-write leaves a torn last
// line and the lines before it are still true.
[[nodiscard]] HistoryEntry parse_history_entry(std::string session, std::string_view events);

// Every session under `root`, newest first. Folders without an `events.jsonl` (`revisions/`,
// anything a person put there) are not sessions and are skipped.
[[nodiscard]] std::vector<HistoryEntry> read_history(const std::filesystem::path& root);

// The page. Pure: `generated` is the local time to print as the snapshot's age. Sessions with
// no text are counted, not listed — a hotkey pressed and released is not a dictation.
[[nodiscard]] std::string render_history_html(const std::vector<HistoryEntry>& entries,
                                              std::string_view generated);

// Read, render, and write `root/history.html` (through a temporary file, so a page open in the
// browser is never half-replaced). Returns the page's path.
[[nodiscard]] Result<std::filesystem::path> write_history_page(const std::filesystem::path& root);

// ─── Shared with the speech habits page ─────────────────────────────────────────────────────
//
// speech_habits.h builds a second page from the same session folders, in the same style, and
// writes it the same way. These are the pieces it uses, kept here so the two pages read the
// corpus, escape text and look alike without two copies to keep in step.

// Text made safe for HTML, inside an element or a quoted attribute.
[[nodiscard]] std::string html_escape(std::string_view s);

// "8 Nov 2026" from "2026-11-08T00:55:39"; empty when it does not begin with a date.
[[nodiscard]] std::string short_date(std::string_view started);

// "2026-11-08T00:55:39" from the folder name "20261108-005539-s175", for a session whose start
// line is missing; empty when the name does not begin that way.
[[nodiscard]] std::string started_from_folder(std::string_view session);

// The local time now, in the form a start event's `wall` has: "2026-11-08T00:55:39".
[[nodiscard]] std::string local_now();

// The page CSS both pages share: the light and dark colours, the header, cards and buttons.
[[nodiscard]] std::string_view corpus_page_style();

// Calls `fn(folder name, contents of its events.jsonl)` for every session folder under `root`,
// in directory order. Folders without an events.jsonl, or with one too large to be a session's,
// are skipped.
void for_each_session_events(const std::filesystem::path& root,
                             const std::function<void(std::string, std::string_view)>& fn);

// Writes `page` to `root/name` through a temporary file, so a page open in the browser is never
// half-replaced. Returns the page's path.
[[nodiscard]] Result<std::filesystem::path> write_corpus_page(const std::filesystem::path& root,
                                                              std::string_view name,
                                                              std::string_view page);

}  // namespace kd
