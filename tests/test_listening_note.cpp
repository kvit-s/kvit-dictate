// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// Suite `listening_note` — src/listening_note.cpp, what the pill's note line says while the
// microphone is open.
//
// The case this suite exists for is 2026-10-31: a voice the level meter called speech and the
// translator's endpointer never heard, and a pill that said "still transcribing" about words
// nothing was transcribing. Every test drives the watch the way `App::publish_listening_state`
// does — one tick per 50 ms with the meter's decision — so the thresholds are tested in the
// units they are felt in.

#include "listening_note.h"

#include <cstdint>
#include <string>

#include "kd_test.h"

namespace {

constexpr uint64_t kTick = 50;

// A watch on a fake clock, started the way a session starts it.
struct Rig {
    kd::ListeningWatch watch;
    uint64_t now = 10'000;
    kd::ListeningNote last;

    explicit Rig(bool reports) {
        watch.set_reports(reports);
        watch.begin(now);
    }

    // `ms` of ticks with the meter saying `speaking` throughout. Returns the last answer.
    kd::ListeningNote run(uint64_t ms, bool speaking) {
        for (uint64_t t = 0; t < ms; t += kTick) {
            now += kTick;
            last = watch.tick(now, speaking);
        }
        return last;
    }

    // The note line the overlay would draw for the last answer.
    [[nodiscard]] std::string line() const {
        return kd::listening_note_line(last.lag_ms, last.not_hearing);
    }
};

}  // namespace

// ─── The case that started it ──────────────────────────────────────────────────────────────

// 2026-10-31: speech at the endpointer's -55 dBFS floor. The meter moves, the translator never
// opens an utterance, and no words come back. The pill must say it is not hearing — and must not
// say "still transcribing", because nothing is.
KD_TEST(listening_note, a_voice_the_translator_never_hears_is_called_not_heard) {
    Rig r(true);
    KD_CHECK(!r.run(1500, true).not_hearing);  // not yet: a short stretch is not an accusation
    KD_CHECK_EQ(r.last.lag_ms, uint64_t{0});

    r.run(600, true);  // past kNotHearingMs of meter-speech
    KD_CHECK(r.last.not_hearing);
    KD_CHECK_EQ(r.last.lag_ms, uint64_t{0});  // nothing heard, so nothing is owed
    KD_CHECK_EQ(r.line(), std::string("not hearing you, speak up or check the microphone"));

    // And it stays said while the speaker keeps trying, however long that is.
    r.run(10'000, true);
    KD_CHECK(r.last.not_hearing);
    KD_CHECK_EQ(r.last.lag_ms, uint64_t{0});
}

// The translator starting to hear is the end of it, at once: the speaker raised their voice.
KD_TEST(listening_note, the_translator_hearing_clears_not_hearing_immediately) {
    Rig r(true);
    r.run(2500, true);
    KD_REQUIRE(r.last.not_hearing);

    r.watch.on_heard(true, r.now);
    KD_CHECK(!r.run(kTick, true).not_hearing);
    KD_CHECK_EQ(r.line(), std::string());
}

// ─── Heard, and late: the note it used to give everywhere, now only here ─────────────────────

KD_TEST(listening_note, heard_speech_with_no_words_back_is_still_transcribing) {
    Rig r(true);
    r.run(200, true);
    const uint64_t heard_at = r.now;
    r.watch.on_heard(true, heard_at);

    r.run(3000, true);
    KD_CHECK(!r.last.not_hearing);
    KD_CHECK_EQ(r.last.lag_ms, r.now - heard_at);
    KD_CHECK_EQ(r.line(), std::string());  // under kLagNoteMs: a batch model's ordinary wait

    r.run(1500, true);
    KD_CHECK(!r.last.not_hearing);
    KD_CHECK_GE(r.last.lag_ms, kd::kLagNoteMs);
    KD_CHECK_EQ(r.line(), "still transcribing, " + std::to_string(r.last.lag_ms / 1000) +
                              "s behind");
}

// The seconds run from the first heard syllable, not from the last words of a while ago: a
// pause before this stretch is not transcriber lag.
KD_TEST(listening_note, the_lag_is_counted_from_what_was_heard_not_from_old_words) {
    Rig r(true);
    r.watch.on_heard(true, r.now);
    r.run(1000, true);
    r.watch.on_text(r.now);
    r.watch.on_heard(false, r.now);
    r.run(6000, false);  // a real pause, longer than kSpeechRecentMs

    r.run(300, true);
    const uint64_t heard_at = r.now;
    r.watch.on_heard(true, heard_at);
    r.run(1000, true);
    KD_CHECK_EQ(r.last.lag_ms, r.now - heard_at);
    KD_CHECK_EQ(r.line(), std::string());
}

// Words arriving keep the pill quiet, however long the speaker talks.
KD_TEST(listening_note, words_coming_back_say_nothing) {
    Rig r(true);
    r.watch.on_heard(true, r.now);
    for (int i = 0; i < 20; ++i) {
        r.run(1000, true);
        r.watch.on_text(r.now);
        KD_CHECK_LT(r.last.lag_ms, kd::kLagNoteMs);
        KD_CHECK(!r.last.not_hearing);
    }
}

// A slow service and brief pauses: the endpointer reports `heard:false` at every breath and
// `heard:true` again after it. The debt must survive the breaths, or a transcriber ten seconds
// behind would never be mentioned to someone who pauses every three.
KD_TEST(listening_note, a_breath_does_not_forgive_a_late_transcript) {
    Rig r(true);
    const uint64_t first_heard = r.now;
    r.watch.on_heard(true, first_heard);
    for (int i = 0; i < 3; ++i) {
        r.run(2000, true);
        r.watch.on_heard(false, r.now);
        r.run(400, false);
        r.watch.on_heard(true, r.now);
    }
    r.run(kTick, true);
    KD_CHECK(!r.last.not_hearing);
    KD_CHECK_EQ(r.last.lag_ms, r.now - first_heard);
    KD_CHECK_GE(r.last.lag_ms, kd::kLagNoteMs);
}

// ─── What must not count as "not hearing you" ───────────────────────────────────────────────

// Pauses inside a stretch of talking are not unheard speech. Only time the meter calls speaking
// counts, so three short attempts with gaps between them add up their voiced parts only.
KD_TEST(listening_note, pauses_inside_a_stretch_do_not_count_towards_not_hearing) {
    Rig r(true);
    r.run(700, true);
    r.run(1200, false);
    r.run(700, true);
    r.run(1200, false);
    r.run(500, true);  // 1.85 s counted (the first tick has no interval), 4.3 s of wall clock
    KD_CHECK(!r.last.not_hearing);
    r.run(150, true);  // and now 2.0 s
    KD_CHECK(r.last.not_hearing);
}

// The ordinary onset: the meter moves at the first syllable, the endpointer confirms 200-300 ms
// later. Every phrase starts unheard for that long, and that must never accumulate.
KD_TEST(listening_note, the_endpointers_onset_delay_never_adds_up) {
    Rig r(true);
    for (int phrase = 0; phrase < 10; ++phrase) {
        r.run(300, true);
        r.watch.on_heard(true, r.now);
        r.run(1500, true);
        r.watch.on_text(r.now);
        r.watch.on_heard(false, r.now);
        r.run(300, true);  // the meter's release outlasts the hangover a little
        r.run(600, false);
        KD_CHECK(!r.last.not_hearing);
    }
}

// A stretch that ends resets the count: two unrelated coughs a minute apart are not two seconds
// of an unheard voice.
KD_TEST(listening_note, a_real_pause_starts_the_count_again) {
    Rig r(true);
    r.run(1500, true);
    r.run(kd::kSpeechRecentMs + 500, false);
    KD_CHECK(!r.last.not_hearing);
    r.run(1500, true);
    KD_CHECK(!r.last.not_hearing);
}

// A stalled UI thread delivers one late tick; it must not be read as seconds of speech.
KD_TEST(listening_note, a_stalled_tick_counts_for_no_more_than_kmaxtickms) {
    Rig r(true);
    r.run(1500, true);
    r.now += 3000;
    r.last = r.watch.tick(r.now, true);
    KD_CHECK(!r.last.not_hearing);  // 1.5 s + at most 0.2 s
}

// Once the speaker stops, neither note is shown: the words land seconds after the last syllable
// by design, and announcing that as a stall was the first version's mistake.
KD_TEST(listening_note, neither_note_survives_the_speaker_stopping) {
    Rig r(true);
    r.watch.on_heard(true, r.now);
    r.run(5000, true);
    KD_REQUIRE_GE(r.last.lag_ms, kd::kLagNoteMs);
    r.watch.on_heard(false, r.now);
    r.run(kd::kSpeechRecentMs + kTick, false);
    KD_CHECK_EQ(r.last.lag_ms, uint64_t{0});
    KD_CHECK(!r.last.not_hearing);
    KD_CHECK_EQ(r.line(), std::string());
}

// The translator was hearing, then lost the voice mid-stretch while the meter still hears it —
// the speaker dropped their voice. What is being lost now outranks what is late.
KD_TEST(listening_note, losing_the_voice_mid_stretch_outranks_the_lag) {
    Rig r(true);
    r.watch.on_heard(true, r.now);
    r.run(3000, true);
    r.watch.on_heard(false, r.now);
    r.run(2100, true);
    KD_CHECK(r.last.not_hearing);
    KD_CHECK_GE(r.last.lag_ms, kd::kLagNoteMs);
    KD_CHECK_EQ(r.line(), std::string("not hearing you, speak up or check the microphone"));
}

// ─── Without the translator's word ─────────────────────────────────────────────────────────

// A translator that did not answer `speech` in `hello_ack`: the older rule, exactly — time since
// the last words, mid-speech by the meter — and never "not hearing you", which it has no
// evidence for.
KD_TEST(listening_note, without_reports_the_older_rule_stands) {
    Rig r(false);
    const uint64_t began = r.now;
    r.run(3000, true);
    KD_CHECK(!r.last.not_hearing);
    KD_CHECK_EQ(r.last.lag_ms, r.now - began);
    r.run(2000, true);
    KD_CHECK_EQ(r.line(), "still transcribing, " + std::to_string((r.now - began) / 1000) +
                              "s behind");

    r.watch.on_text(r.now);
    KD_CHECK_EQ(r.run(kTick, true).lag_ms, kTick);
    r.run(kd::kSpeechRecentMs + kTick, false);
    KD_CHECK_EQ(r.last.lag_ms, uint64_t{0});
    KD_CHECK(!r.last.not_hearing);
}

// Reports are per connection: a reconnect's translator has heard nothing yet, whatever the last
// one said, and a new one that does not report drops the evidence with it.
KD_TEST(listening_note, a_new_connection_starts_from_not_hearing) {
    Rig r(true);
    r.watch.on_heard(true, r.now);
    KD_REQUIRE(r.watch.hearing());
    r.watch.set_reports(true);
    KD_CHECK(!r.watch.hearing());
    r.run(2100, true);
    KD_CHECK(r.last.not_hearing);

    r.watch.set_reports(false);
    KD_CHECK(!r.run(kTick, true).not_hearing);
}

// A closed microphone — editing — clears the meter's half, so resuming does not open on the
// count of the stretch before it.
KD_TEST(listening_note, closing_the_microphone_forgets_the_meter) {
    Rig r(true);
    r.run(1800, true);
    r.watch.mic_closed();
    r.run(1500, true);
    KD_CHECK(!r.last.not_hearing);
    r.run(600, true);
    KD_CHECK(r.last.not_hearing);
}

// ─── The line itself ─────────────────────────────────────────────────────────────────────────

KD_TEST(listening_note, the_line_wording_and_its_threshold) {
    KD_CHECK_EQ(kd::listening_note_line(0, false), std::string());
    KD_CHECK_EQ(kd::listening_note_line(kd::kLagNoteMs - 1, false), std::string());
    KD_CHECK_EQ(kd::listening_note_line(kd::kLagNoteMs, false),
                std::string("still transcribing, 4s behind"));
    KD_CHECK_EQ(kd::listening_note_line(12'900, false),
                std::string("still transcribing, 12s behind"));
    KD_CHECK_EQ(kd::listening_note_line(0, true),
                std::string("not hearing you, speak up or check the microphone"));
    KD_CHECK_EQ(kd::listening_note_line(20'000, true),
                std::string("not hearing you, speak up or check the microphone"));
}
