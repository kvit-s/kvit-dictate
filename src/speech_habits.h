// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
//
// The speech habits page: how often the speaker repeats words, breaks a sentence off in the
// middle of a phrase, hedges and pads, week by week, with recent examples to listen to.
//
// ─── What it is for ─────────────────────────────────────────────────────────────────────────
//
// docs/speech-coaching.md §1.1: the method with the most evidence for cutting fillers and
// repeats is awareness training, in which the speaker learns to notice their own habits in
// recordings of their own speech. The corpus already holds those recordings, with the text the
// speech model heard, so this page is that training built from what was dictated (§4.1): the
// rates, so a change can be seen over weeks, and the examples, each with a button that plays
// the recording from just before the moment. Nothing about dictation changes.
//
// ─── Where the measures come from ───────────────────────────────────────────────────────────
//
// bench/speech_habits.py is the reference. Every rule here is a port of it, kept exact so the
// page and the script give the same numbers for the same corpus: the same word tokens, the same
// lists of fillers, hedges and words a sentence cannot end on, the same repeat rules, and the
// same exception for a sentence end at the very end of a session's text. If one changes, change
// the other. The script's one other measure, the speaking pace, is left out of this first
// version: it needs every session's audio read and measured, which would make the page take
// many seconds to open instead of well under one.
//
// The text measured is each utterance's last `final`, in utterance order, as the script does.
// That is what the speech model heard, before the normaliser or the speaker edited anything,
// which is the point: the delivered text has the repeats taken out.
//
// What the numbers cannot show: Qwen3-ASR, the usual speech model, leaves most "um" and "uh"
// out of its text, so the filled-pause rate is far below what was said. The page says so.
//
// ─── Why it is built like history.h ─────────────────────────────────────────────────────────
//
// For the same reasons: it is a view over the corpus, regenerated each time it is asked for,
// written into the corpus folder next to the sessions so each example plays its recording by a
// relative path, and it exists only where the corpus does. It contains transcript text, which is
// why it goes there and nowhere else.

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "util/result.h"

namespace kd {

// The script's DISCOURSE and HEDGES, in its order. The names are what the page prints.
inline constexpr size_t kDiscourseKinds = 8;
inline constexpr size_t kHedgeKinds = 6;
inline constexpr std::array<const char*, kDiscourseKinds> kDiscourseNames = {
    "you know", "I mean", "kind of", "sort of", "basically", "actually", "literally", "like,"};
inline constexpr std::array<const char*, kHedgeKinds> kHedgeNames = {
    "I think", "I guess", "maybe", "probably", "I don't know", "I'm not sure"};

struct HabitCounts {
    uint64_t sessions = 0;
    uint64_t words = 0;
    uint64_t filled = 0;          // "um", "uh", "er", "hmm" and their spellings
    uint64_t repeats = 0;         // each extra copy of a word said twice or more in a row
    uint64_t phrase_repeats = 0;  // a two-word phrase said twice in a row
    uint64_t sentences = 0;
    uint64_t broken = 0;  // sentences the model ended on a word that cannot end one
    std::array<uint64_t, kDiscourseKinds> discourse{};
    std::array<uint64_t, kHedgeKinds> hedges{};

    void add(const HabitCounts& o);
    [[nodiscard]] uint64_t discourse_total() const;
    [[nodiscard]] uint64_t hedge_total() const;
};

enum class HabitKind : uint8_t { RepeatedWord, RepeatedPhrase, BrokenSentence };

// One place in a text to show as an example: byte offsets of the part to highlight. A run of
// copies ("what what what") is one example, though it counts twice.
struct HabitSpan {
    HabitKind kind = HabitKind::RepeatedWord;
    size_t begin = 0;
    size_t end = 0;
};

struct TextHabits {
    HabitCounts counts;  // `sessions` is left at 0; the caller counts those
    std::map<std::string, uint64_t> repeated_words;  // lower case, how many extra copies
    std::vector<HabitSpan> spans;                    // in text order
};

// Counts one text the way bench/speech_habits.py's count_text does. Pure.
[[nodiscard]] TextHabits count_speech_habits(std::string_view text);

// One session, as the page needs it.
struct SpeechSession {
    struct Utterance {
        size_t begin = 0;          // where its text starts in `text`
        int64_t play_from_ms = 0;  // where in audio.wav to start playing it
    };
    std::string session;  // the folder name under the corpus root
    std::string started;  // local wall clock of the start event, "2026-12-13T03:01:40"
    std::string text;     // each utterance's last final, in utterance order, joined by spaces
    std::vector<Utterance> utterances;  // in utterance order; empty when nothing was heard
};

// The audio position at which an utterance's example starts playing, given the audio_pos_ms of
// its first partial (or of its first final, when it had no partial). A final is emitted when
// the utterance is over, so its position lags the speech by the whole utterance; the first
// partial comes about a second after the speech began. 1.5 s earlier still, so the example is
// heard with what led into it.
[[nodiscard]] int64_t utterance_play_from_ms(int64_t first_event_pos_ms);

// One session's events.jsonl, as text. Pure, and forgiving in the way parse_history_entry is.
[[nodiscard]] SpeechSession parse_speech_session(std::string session, std::string_view events);

// Every session under `root` in which something was heard, newest first.
[[nodiscard]] std::vector<SpeechSession> read_speech_sessions(const std::filesystem::path& root);

// The page. Pure: `generated` is the local time it was made, which fixes what "the last 7 days"
// means.
[[nodiscard]] std::string render_speech_habits_html(const std::vector<SpeechSession>& sessions,
                                                    std::string_view generated);

// Read, render, and write `root/speech-habits.html` (through a temporary file, as history.h
// does). Returns the page's path.
[[nodiscard]] Result<std::filesystem::path> write_speech_habits_page(
    const std::filesystem::path& root);

}  // namespace kd
