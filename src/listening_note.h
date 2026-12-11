// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
//
// What the pill's note line says about listening, while the microphone is open: nothing,
// "still transcribing, Ns behind", or "not hearing you, speak up or check the microphone".
// **Pure — no Windows, no clock of its own.** `App::publish_listening_state` feeds it once per
// tick and hands the answer to the overlay; the tests feed it a fake clock.
//
// ─── Why there are two notes, and why the meter cannot choose between them ──────────────────
//
// The pill has two witnesses to the user's voice and they are different instruments. The level
// meter (`App::note_input_level`) is the Client's: peak level, fast attack, any sound loud
// enough to see. The translator's endpointer (src/asrd/vad.h) is the one that decides whether
// anything reaches the model: RMS per 32 ms frame, an adaptive noise floor, a hard -55 dBFS
// floor, and 200 ms of speech before it opens an utterance.
//
// Until docs/protocol.md §5.2 the pill heard only the meter, so it said "still transcribing"
// whenever the meter moved and no words came back. On 2026-10-31 that was wrong in the worst
// way: the operator's speech sat at the endpointer's -55 dBFS floor, no utterance ever opened,
// the model never received a sample — and the pill told them the words were on their way. Only
// the translator knows whether it hears speech, so it now says so (`speech`, §6.2), and:
//
//   * **"not hearing you"** — the meter has called the audio speech for `kNotHearingMs` of one
//     stretch of talking and the translator has heard none of it since it last did.
//   * **"still transcribing"** — the translator has heard speech since the last words came
//     back, and the speaker is still talking. The seconds run from whichever is later.
//
// When the translator does not report (a Server that did not answer `speech` in
// `hello_ack.features`), the older rule stands unchanged: time since the last words, shown only
// mid-speech by the meter.

#include <cstdint>
#include <string>

namespace kd {

// Below this the pill says nothing about a late transcript: a batch model behind a hop takes a
// second or two to answer on a good day, and a caption that appeared every time it did would be
// noise. Past it the speaker has been talking into a preview that has not moved for long enough
// to wonder whether anything is on.
inline constexpr uint64_t kLagNoteMs = 4000;

// How long after the meter last called the audio speech the speaker still counts as talking.
// Long enough to span the gap between two sentences of a continuing passage, short enough that a
// real pause clears it.
//
// The notes are only worth showing in the state the complaint they answer describes: *talking*
// and seeing nothing. The first version of the lag note fired on every pause — the endpointer
// spends `endpoint_silence_ms` deciding you stopped, then the flush re-decodes the utterance, so
// the words land seconds after the last syllable, on schedule — and was reported as "why is it
// waiting on transcriber when I pause talking — that message doesn't make much sense".
inline constexpr uint64_t kSpeechRecentMs = 2000;

// How much meter-speech, in one stretch of talking, the translator may fail to hear before the
// pill says so. Counted in time the meter calls speaking, not wall time, so the pauses inside a
// passage do not add up to an accusation. Two seconds is three repeats of "so fix that", which
// is what went unheard on 2026-10-31; an onset normally takes the endpointer 200-300 ms, and a
// cough, a click or a chair is a fraction of a second, so neither comes near it.
inline constexpr uint64_t kNotHearingMs = 2000;

// The longest tick that counts in full towards `kNotHearingMs`. The UI thread ticks every 50 ms
// but can stall — an injection is synchronous on it — and a stall must not turn one late tick
// into two seconds of "unheard" speech the meter never measured.
inline constexpr uint64_t kMaxTickMs = 200;

struct ListeningNote {
    // How long the pill has had nothing new to show of speech that is owed; 0 when nothing is.
    // The overlay shows it from `kLagNoteMs`.
    uint64_t lag_ms = 0;
    // The meter hears speech the translator does not. Takes the note line over from the lag:
    // the words that are late can wait, the ones being lost right now cannot.
    bool not_hearing = false;
};

class ListeningWatch {
public:
    // A session's microphone has opened. Nothing is owed and nothing has been heard yet; the
    // newest words are stamped "now" so the older rule waits a whole `kLagNoteMs` from
    // activation rather than inheriting the previous session's last utterance.
    void begin(uint64_t now_ms) noexcept;

    // Whether the translator on this connection reports what it hears — that is, whether its
    // `hello_ack.features` named `speech`. Per connection, so a reconnect sets it again.
    void set_reports(bool on) noexcept;
    [[nodiscard]] bool reports() const noexcept { return reports_; }

    // A `partial` or `final` carrying text arrived: the newest words the user can read.
    void on_text(uint64_t now_ms) noexcept;

    // A `speech` message: the translator started (`heard`) or stopped hearing speech.
    void on_heard(bool heard, uint64_t now_ms) noexcept;

    // Once per UI tick while the microphone is open, with the meter's own decision (the Schmitt
    // trigger in `App::publish_listening_state`). Returns what the pill should say.
    [[nodiscard]] ListeningNote tick(uint64_t now_ms, bool meter_speaking) noexcept;

    // The microphone closed — editing, finishing, a lost device. The meter's half is cleared so
    // a resumed microphone does not open on the last stretch of talking; what the translator
    // said, and the newest words, are kept.
    void mic_closed() noexcept;

    // Is the translator hearing speech right now, by its last report?
    [[nodiscard]] bool hearing() const noexcept { return hearing_; }

private:
    bool reports_ = false;
    bool hearing_ = false;
    uint64_t last_text_ms_ = 0;     // the newest words; drives the older rule
    uint64_t owed_since_ms_ = 0;    // heard speech whose words have not come back, since when
    uint64_t last_speech_ms_ = 0;   // when the meter last called the audio speech
    uint64_t last_tick_ms_ = 0;
    uint64_t unheard_ms_ = 0;       // meter-speech the translator has not heard, this stretch
};

// The note line itself, or empty for none. `not_hearing` wins over a lag; a lag is shown from
// `kLagNoteMs`, with its whole seconds, because "5s" and "20s" call for different reactions.
std::string listening_note_line(uint64_t lag_ms, bool not_hearing);

}  // namespace kd
