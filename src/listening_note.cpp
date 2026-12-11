// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// What the pill says about listening — see listening_note.h.

#include "listening_note.h"

#include <algorithm>

namespace kd {

void ListeningWatch::begin(uint64_t now_ms) noexcept {
    hearing_ = false;
    last_text_ms_ = now_ms;
    owed_since_ms_ = 0;
    last_speech_ms_ = 0;
    last_tick_ms_ = 0;
    unheard_ms_ = 0;
}

void ListeningWatch::set_reports(bool on) noexcept {
    reports_ = on;
    // A new connection's translator has heard nothing yet, whatever the last one said.
    hearing_ = false;
    owed_since_ms_ = 0;
    unheard_ms_ = 0;
}

void ListeningWatch::on_text(uint64_t now_ms) noexcept {
    last_text_ms_ = now_ms;
    // What is owed now is only what the translator is still hearing; everything it heard before
    // these words is accounted for by them, as far as the pill can tell.
    owed_since_ms_ = hearing_ ? now_ms : 0;
}

void ListeningWatch::on_heard(bool heard, uint64_t now_ms) noexcept {
    hearing_ = heard;
    if (!heard) return;
    unheard_ms_ = 0;
    if (owed_since_ms_ == 0) owed_since_ms_ = now_ms;
}

ListeningNote ListeningWatch::tick(uint64_t now_ms, bool meter_speaking) noexcept {
    const uint64_t dt =
        last_tick_ms_ != 0 && now_ms > last_tick_ms_ ? std::min(now_ms - last_tick_ms_, kMaxTickMs)
                                                     : 0;
    last_tick_ms_ = now_ms;
    if (meter_speaking) last_speech_ms_ = now_ms;
    const bool mid_speech = last_speech_ms_ != 0 && now_ms - last_speech_ms_ <= kSpeechRecentMs;

    ListeningNote note;
    if (!reports_) {
        // The older rule, exactly: how long the pill has had nothing new, while talking.
        const bool stale = last_text_ms_ != 0 && now_ms > last_text_ms_;
        note.lag_ms = mid_speech && stale ? now_ms - last_text_ms_ : 0;
        return note;
    }

    if (!mid_speech) {
        // The stretch of talking is over. Unheard speech does not carry into the next one, and
        // nor does a debt the translator has stopped hearing: its words may still come, but the
        // next stretch is timed from its own first heard syllable, not from a pause ago.
        unheard_ms_ = 0;
        if (!hearing_) owed_since_ms_ = 0;
        return note;
    }

    if (meter_speaking && !hearing_) unheard_ms_ += dt;
    note.not_hearing = !hearing_ && unheard_ms_ >= kNotHearingMs;
    if (owed_since_ms_ != 0 && now_ms > owed_since_ms_) note.lag_ms = now_ms - owed_since_ms_;
    return note;
}

void ListeningWatch::mic_closed() noexcept {
    last_speech_ms_ = 0;
    last_tick_ms_ = 0;
    unheard_ms_ = 0;
}

std::string listening_note_line(uint64_t lag_ms, bool not_hearing) {
    if (not_hearing) return "not hearing you, speak up or check the microphone";
    if (lag_ms < kLagNoteMs) return {};
    // The words are still coming; they are just behind.
    return "still transcribing, " + std::to_string(lag_ms / 1000) + "s behind";
}

}  // namespace kd
