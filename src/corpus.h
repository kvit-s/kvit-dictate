// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
//
// The dictation corpus: what was said, what the model heard, and what the rewriter made of it,
// kept aligned on one clock so a different model can be asked the same question later.
//
// ─── What this is for, and why it is not the transcript log ─────────────────────────────────
//
// util/log.h's transcript sink answers "what did the model say" for debugging one incident. This
// answers a different question — "would a *different* model have said something better" — and
// that needs the audio, because a transcript without the recording it came from cannot be
// re-decoded by anything.
//
// bench/ has had `metrics.py`, `run_matrix.py` and an empty `corpus/` since before this file
// existed. The evaluation half was built and never fed; this is the capture half.
//
// ─── Session-scoped, not utterance-scoped, and that is deliberate ───────────────────────────
//
// The obvious shape is one file per utterance. It is the wrong one: the Client does not learn
// where an utterance ended until the `final` arrives, and by then the audio has already been
// sent. Segmenting here would mean buffering against a boundary this side does not own, and
// getting it subtly wrong in a way that only shows up as a corpus that disagrees with the
// sessions it came from.
//
// So one continuous recording per session, plus an event log carrying every `partial` and
// `final` with the `audio_pos_ms` the protocol already puts on them (docs/protocol.md §8.1).
// Utterance boundaries are then *derived* offline, exactly, from the same numbers the session
// used — and the recording keeps the pauses, the false starts and the room, which is what makes
// it worth re-decoding at all.
//
// ─── Privacy: off unless asked, and it stays that way ───────────────────────────────────────
//
// Audio, transcripts and text recovery are all opt-in.
// When recording is enabled,
//   * it is bounded, by bytes and by age, and prunes oldest-first on every session;
//   * it is visible — the tray says so for as long as it is recording;
//   * it is skippable per session, because in a fortnight of collection somebody will dictate a
//     password, and "delete it afterwards" is not a control anyone reaches in time.
//
// ─── Crash behaviour ────────────────────────────────────────────────────────────────────────
//
// A WAV header carries the sample count, so a recording whose process died has a header claiming
// zero bytes and plays as silence. The sizes are therefore rewritten in place every
// `flush_sizes()` — the caller does this on the tick it already runs — so a killed session
// leaves a file that is short rather than one that is unreadable. Tonight's lesson, applied
// somewhere it was cheap to apply.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "webcam.h"
#include "util/json.h"
#include "util/result.h"

namespace kd {

struct CorpusConfig {
    // plan.md §1.9. Nothing here happens unless one of these was set by hand. Voice dictations, and
    // apart from them lip reading ones: those are pictures of a face, so having asked for the first
    // is not having asked for the second.
    bool enabled = false;
    bool lips = false;

    // Where sessions are written. Empty means `%LOCALAPPDATA%\kvit-dictate\corpus`, which is
    // correct but is on the system drive; a collection run of any length belongs somewhere with
    // room, which is why this is configurable at all.
    std::filesystem::path dir;

    // Oldest-first pruning bounds; 0 turns that bound off. Audio is 32 KB per second of open
    // microphone, so a bound in bytes is the one that keeps a disk from filling — 8 GiB is about
    // 70 hours.
    //
    // There is no age bound by default. This used to be 60 days, chosen when the corpus was
    // written and never asked about, and it quietly deleted the first 461 sessions of the
    // collection on the day they turned 61 days old. The corpus is also the dictation history
    // (history.h), and "what did I say in August" is a question the age bound answered with
    // nothing. Old sessions go when the disk bound needs the room, not because of a date.
    uint64_t max_bytes = 8ull * 1024 * 1024 * 1024;
    uint32_t max_age_days = 0;

    // Empty by default, even for existing audio collections. Never substitute another camera.
    std::string video_device_id;
    bool video_1080p = false;
};

// The microphone thread calls append_audio. The UI thread controls the session,
// including file open, flush and close, under the same WAV lock. The camera
// worker writes its own video and timing files and reads the audio clock.
class Corpus {
public:
    Corpus();
    ~Corpus();
    Corpus(const Corpus&) = delete;
    Corpus& operator=(const Corpus&) = delete;

    // Begin a session. Creates `<dir>/<YYYYMMDD-HHMMSS>/` with `audio.wav` and `events.jsonl`,
    // and prunes the store to `cfg`'s bounds first — before writing, so the bound is a bound
    // rather than a high-water mark. A failure is logged and leaves `active()` false; a corpus
    // that cannot be written must never stop a dictation.
    Status open(const CorpusConfig& cfg, std::string_view session_id, const json::Value& header);

    // The same for a lip reading dictation, when `cfg.lips` is on. There is no sound: beside
    // `events.jsonl` the folder gets the pictures of each sentence, `sentence-NN.npz`, which the
    // lip reading helper writes (lip_reader.h, save()). Its "ms" count from here.
    Status open_lips(const CorpusConfig& cfg, std::string_view session_id, const json::Value& header);

    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] const std::filesystem::path& session_dir() const noexcept;
    [[nodiscard]] uint64_t audio_ms() const noexcept;

    // Converted microphone audio before speech detection. The first sample time aligns
    // camera frames with positions in this WAV, including after editing or a device gap.
    void append_audio(const int16_t* samples, size_t count, uint64_t qpc_first_sample);

    // One video per uninterrupted period of microphone capture.
    void start_video();
    void stop_video();
    // What Esc deletes: the webcam video, or the pictures of a lip reading dictation.
    void discard_video();
    [[nodiscard]] webcam::State video_state() const noexcept;

    // One JSON object per line. `type` becomes the object's "t" and the millisecond offset into
    // this session's audio becomes its "ms", so every event indexes the recording.
    void event(std::string_view type, json::Value body);

    // Rewrite the WAV's two size fields in place. Cheap, and what makes a killed session's
    // recording playable — see the header.
    void flush_sizes();

    // Finish: a last `end` event, correct sizes, files closed. Idempotent.
    void close(std::string_view reason, const json::Value& tail);
    // Stop all writers before removing just the files created by the current recording.
    [[nodiscard]] bool discard();

private:
    Status make_session(const CorpusConfig& cfg, std::string_view session_id);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ─── The pruning rule, pure ─────────────────────────────────────────────────────────────────
//
// Given each session directory's size and age in days, oldest-first, which ones must go for the
// store to sit inside both bounds? Returns indices into `sizes`/`ages`.
//
// Separated out and tested for the reason `layout_overlay` and `clamp_scroll_line` were: this is
// arithmetic that deletes the user's data, and an off-by-one in it is invisible in a directory
// walk and obvious in a table of cases. `max_bytes == 0` or `max_age_days == 0` disables that
// half of the rule rather than deleting everything, which is the reading that cannot destroy a
// corpus by way of a zero in a config file.
[[nodiscard]] std::vector<size_t> corpus_prune_set(const std::vector<uint64_t>& sizes,
                                                   const std::vector<uint32_t>& ages,
                                                   uint64_t max_bytes, uint32_t max_age_days);

}  // namespace kd
