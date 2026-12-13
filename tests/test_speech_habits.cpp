// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// speech_habits.h's counting rules, which are a port of bench/speech_habits.py and must keep
// giving the script's numbers. Each case below is one of the script's rules on a made-up
// sentence; none of them comes from a real corpus.

#include <string>
#include <string_view>
#include <vector>

#include "kd_test.h"
#include "speech_habits.h"

namespace {

kd::HabitCounts counts(std::string_view text) { return kd::count_speech_habits(text).counts; }

std::string highlighted(std::string_view text, const kd::HabitSpan& s) {
    return std::string(text.substr(s.begin, s.end - s.begin));
}

size_t hedge(std::string_view text, size_t kind) { return counts(text).hedges[kind]; }
size_t discourse(std::string_view text, size_t kind) { return counts(text).discourse[kind]; }

}  // namespace

// ─── Words and repeats ──────────────────────────────────────────────────────────────────────

KD_TEST(speech_habits, words_are_letter_runs_with_apostrophes_or_digit_runs) {
    // "don't" is one word, "3rd" is two ("3" and "rd"), the dash and the comma are not words.
    KD_CHECK_EQ(counts("I don't know - 3rd time, ok").words, uint64_t{7});
    KD_CHECK_EQ(counts("").words, uint64_t{0});
}

KD_TEST(speech_habits, a_repeat_ignores_the_punctuation_between_the_copies) {
    const std::string text = "So I. I went to the shop.";
    const kd::TextHabits h = kd::count_speech_habits(text);
    KD_CHECK_EQ(h.counts.repeats, uint64_t{1});
    KD_CHECK_EQ(h.repeated_words.at("i"), uint64_t{1});
    // "I." is also a broken sentence: "I" cannot end one. Both start at the same place.
    KD_CHECK_EQ(h.counts.broken, uint64_t{1});
    KD_REQUIRE_EQ(h.spans.size(), size_t{2});
    KD_CHECK(h.spans[0].kind == kd::HabitKind::RepeatedWord);
    KD_CHECK_EQ(highlighted(text, h.spans[0]), std::string("I. I"));
    KD_CHECK(h.spans[1].kind == kd::HabitKind::BrokenSentence);
    KD_CHECK_EQ(highlighted(text, h.spans[1]), std::string("I."));
    // Without a sentence mark it is the same repeat.
    KD_CHECK_EQ(counts("It, it went").repeats, uint64_t{1});
}

KD_TEST(speech_habits, case_does_not_hide_a_repeat) {
    KD_CHECK_EQ(counts("The the cat sat").repeats, uint64_t{1});
}

KD_TEST(speech_habits, three_copies_count_twice_and_show_as_one_example) {
    const std::string text = "what what what is this";
    const kd::TextHabits h = kd::count_speech_habits(text);
    KD_CHECK_EQ(h.counts.repeats, uint64_t{2});
    KD_CHECK_EQ(h.repeated_words.at("what"), uint64_t{2});
    KD_REQUIRE_EQ(h.spans.size(), size_t{1});
    KD_CHECK_EQ(highlighted(text, h.spans[0]), std::string("what what what"));
}

KD_TEST(speech_habits, numbers_and_filled_pauses_are_not_repeats) {
    // "10 10" is a number read out, and "um um" is a filled pause, counted as such.
    const kd::HabitCounts c = counts("It costs 10 10 dollars, um um, maybe");
    KD_CHECK_EQ(c.repeats, uint64_t{0});
    KD_CHECK_EQ(c.filled, uint64_t{2});
}

KD_TEST(speech_habits, a_two_word_phrase_said_twice_is_a_phrase_repeat) {
    const std::string text = "I don't I don't want it";
    const kd::TextHabits h = kd::count_speech_habits(text);
    KD_CHECK_EQ(h.counts.phrase_repeats, uint64_t{1});
    KD_CHECK_EQ(h.counts.repeats, uint64_t{0});
    KD_REQUIRE_EQ(h.spans.size(), size_t{1});
    KD_CHECK(h.spans[0].kind == kd::HabitKind::RepeatedPhrase);
    KD_CHECK_EQ(highlighted(text, h.spans[0]), std::string("I don't I don't"));
}

KD_TEST(speech_habits, phrase_repeats_follow_the_script_on_longer_runs) {
    // Every position where the last two words equal the two before them counts: three here,
    // shown as one example.
    const std::string text = "go to, go to, go to the end";
    const kd::TextHabits h = kd::count_speech_habits(text);
    KD_CHECK_EQ(h.counts.phrase_repeats, uint64_t{3});
    KD_REQUIRE_EQ(h.spans.size(), size_t{1});
    KD_CHECK_EQ(highlighted(text, h.spans[0]), std::string("go to, go to, go to"));
    // A single word said four times is a word repeat, not a phrase repeat.
    KD_CHECK_EQ(counts("no no no no").phrase_repeats, uint64_t{0});
}

// ─── Broken sentences ───────────────────────────────────────────────────────────────────────

KD_TEST(speech_habits, a_sentence_ended_on_a_dangling_word_is_broken) {
    const std::string text = "We talked to the. Team agreed.";
    const kd::TextHabits h = kd::count_speech_habits(text);
    KD_CHECK_EQ(h.counts.sentences, uint64_t{2});
    KD_CHECK_EQ(h.counts.broken, uint64_t{1});
    KD_REQUIRE_EQ(h.spans.size(), size_t{1});
    KD_CHECK(h.spans[0].kind == kd::HabitKind::BrokenSentence);
    KD_CHECK_EQ(highlighted(text, h.spans[0]), std::string("the."));
}

KD_TEST(speech_habits, the_end_of_the_text_is_not_a_broken_sentence) {
    KD_CHECK_EQ(counts("We went to the.").broken, uint64_t{0});
    KD_CHECK_EQ(counts("We went to the.  \n").broken, uint64_t{0});
    KD_CHECK_EQ(counts("We went to the.").sentences, uint64_t{1});
    // The end of an utterance inside the session still counts.
    KD_CHECK_EQ(counts("We went to the. Shop was shut.").broken, uint64_t{1});
}

KD_TEST(speech_habits, broken_sentences_follow_the_scripts_pattern) {
    KD_CHECK_EQ(counts("That is it. Fine then.").broken, uint64_t{0});   // "it" can end one
    KD_CHECK_EQ(counts("Talk to The. Next one.").broken, uint64_t{1});   // case ignored
    KD_CHECK_EQ(counts("Talk to the ? Next one.").broken, uint64_t{1});  // space before the mark
    KD_CHECK_EQ(counts("Talk to the.Next one.").broken, uint64_t{0});    // no space after it
    KD_CHECK_EQ(counts("Talk to the... Next one.").broken, uint64_t{1});
    // A no-break space after the full stop is whitespace to Python's \s as well.
    KD_CHECK_EQ(counts("Talk to the.\xC2\xA0Next one.").broken, uint64_t{1});
}

// ─── Fillers and hedges ─────────────────────────────────────────────────────────────────────

KD_TEST(speech_habits, you_know_is_not_counted_when_it_goes_on_into_a_clause) {
    KD_CHECK_EQ(discourse("It works, you know, most days", 0), size_t{1});
    KD_CHECK_EQ(discourse("Do you know", 0), size_t{1});
    KD_CHECK_EQ(discourse("you know what I mean", 0), size_t{0});
    KD_CHECK_EQ(discourse("you know what I mean", 1), size_t{1});  // "I mean" still is
    KD_CHECK_EQ(discourse("you know the answer", 0), size_t{0});
    KD_CHECK_EQ(discourse("you know it", 0), size_t{0});
    // The script matches the next word as a prefix, so "there" is excluded by "the".
    KD_CHECK_EQ(discourse("you know there", 0), size_t{0});
    KD_CHECK_EQ(discourse("you knowing", 0), size_t{0});
}

KD_TEST(speech_habits, like_counts_only_between_commas_or_before_one) {
    KD_CHECK_EQ(discourse("it was, like, huge", 7), size_t{1});
    KD_CHECK_EQ(discourse("like, totally", 7), size_t{1});
    KD_CHECK_EQ(discourse("I like it", 7), size_t{0});
    KD_CHECK_EQ(discourse("unlike, the rest", 7), size_t{0});
    KD_CHECK_EQ(discourse("ok,like this", 7), size_t{1});
}

KD_TEST(speech_habits, the_other_fillers_are_whole_words) {
    KD_CHECK_EQ(discourse("It is kind of, sort of, basically done", 2), size_t{1});
    KD_CHECK_EQ(discourse("It is kind of, sort of, basically done", 3), size_t{1});
    KD_CHECK_EQ(discourse("It is kind of, sort of, basically done", 4), size_t{1});
    KD_CHECK_EQ(discourse("Actually it literally works", 5), size_t{1});
    KD_CHECK_EQ(discourse("Actually it literally works", 6), size_t{1});
    KD_CHECK_EQ(discourse("factually", 5), size_t{0});
}

KD_TEST(speech_habits, hedges_are_counted_by_kind) {
    const std::string text =
        "I think maybe it works. I don't know. I do not know. I'm not sure, im not sure. "
        "Probably. I guess so. Maybes are not a word.";
    KD_CHECK_EQ(hedge(text, 0), size_t{1});  // I think
    KD_CHECK_EQ(hedge(text, 1), size_t{1});  // I guess
    KD_CHECK_EQ(hedge(text, 2), size_t{1});  // maybe, and not "Maybes"
    KD_CHECK_EQ(hedge(text, 3), size_t{1});  // probably
    KD_CHECK_EQ(hedge(text, 4), size_t{2});  // I don't know, I do not know
    KD_CHECK_EQ(hedge(text, 5), size_t{2});  // I'm not sure, im not sure
    KD_CHECK_EQ(counts(text).hedge_total(), uint64_t{8});
    // "Hi think" is not "I think".
    KD_CHECK_EQ(hedge("Hi think", 0), size_t{0});
}

// ─── Sessions ───────────────────────────────────────────────────────────────────────────────

KD_TEST(speech_habits, an_utterance_plays_from_its_first_partial_less_a_second_and_a_half) {
    KD_CHECK_EQ(kd::utterance_play_from_ms(2600), int64_t{1100});
    KD_CHECK_EQ(kd::utterance_play_from_ms(1500), int64_t{0});
    KD_CHECK_EQ(kd::utterance_play_from_ms(400), int64_t{0});
}

KD_TEST(speech_habits, a_session_is_its_last_finals_in_utterance_order) {
    // Utterance 3 is written before utterance 2, utterance 1 has two finals, utterance 2 has no
    // partial, utterance 4 has a partial and no final, and the last line is torn.
    const std::string events =
        R"({"model":"m","t":"start","ms":0,"wall":"2026-11-02T10:00:00"})" "\n"
        R"({"utt":1,"seq":1,"audio_pos_ms":2600,"stable":0,"text":"one","t":"partial","ms":2600})" "\n"
        R"({"utt":1,"seq":2,"audio_pos_ms":3600,"stable":0,"text":"one two","t":"partial","ms":3600})" "\n"
        R"({"utt":1,"seq":3,"audio_pos_ms":5000,"stable":7,"text":"One too.","t":"final","ms":5000})" "\n"
        R"({"utt":1,"seq":4,"audio_pos_ms":5100,"stable":8,"text":" One two. ","t":"final","ms":5100})" "\n"
        R"({"utt":3,"seq":5,"audio_pos_ms":9000,"stable":0,"text":"Four","t":"partial","ms":9000})" "\n"
        R"({"utt":3,"seq":6,"audio_pos_ms":9900,"stable":5,"text":"Four.","t":"final","ms":9900})" "\n"
        R"({"utt":2,"seq":7,"audio_pos_ms":8000,"stable":6,"text":"Three.","t":"final","ms":8000})" "\n"
        R"({"utt":4,"seq":8,"audio_pos_ms":12000,"stable":0,"text":"Fi","t":"partial","ms":12000})" "\n"
        R"({"delivered":"x","t":"end","ms":13000})" "\n"
        R"({"utt":5,"seq":9,"audio_pos_ms":14)";
    const kd::SpeechSession s = kd::parse_speech_session("20261102-100000-s1", events);
    KD_CHECK_EQ(s.started, std::string("2026-11-02T10:00:00"));
    KD_CHECK_EQ(s.text, std::string("One two. Three. Four."));
    KD_REQUIRE_EQ(s.utterances.size(), size_t{3});
    KD_CHECK_EQ(s.utterances[0].begin, size_t{0});
    KD_CHECK_EQ(s.utterances[0].play_from_ms, int64_t{1100});  // first partial, 2600 - 1500
    KD_CHECK_EQ(s.utterances[1].begin, size_t{9});
    KD_CHECK_EQ(s.utterances[1].play_from_ms, int64_t{6500});  // no partial: its final, 8000
    KD_CHECK_EQ(s.utterances[2].begin, size_t{16});
    KD_CHECK_EQ(s.utterances[2].play_from_ms, int64_t{7500});  // first partial, 9000
}

KD_TEST(speech_habits, a_session_with_no_start_line_is_dated_by_its_folder) {
    const std::string events =
        R"({"utt":1,"seq":1,"audio_pos_ms":900,"stable":0,"text":"Hi.","t":"final","ms":900})" "\n";
    const kd::SpeechSession s = kd::parse_speech_session("20261102-100000-s1", events);
    KD_CHECK_EQ(s.started, std::string("2026-11-02T10:00:00"));
    KD_CHECK_EQ(s.text, std::string("Hi."));
}

// ─── The page ───────────────────────────────────────────────────────────────────────────────

KD_TEST(speech_habits, the_page_escapes_examples_and_plays_from_the_utterance) {
    kd::SpeechSession s;
    s.session = "20261110-090000-s7";
    s.started = "2026-11-10T09:00:00";
    s.text = "First part here. Send it to the. <b>Team</b> & me said so so.";
    s.utterances = {{0, 0}, {17, 4200}};
    std::vector<kd::SpeechSession> sessions{s};
    const std::string page = kd::render_speech_habits_html(sessions, "2026-11-12T20:00:00");

    KD_CHECK(page.find("<b>Team</b>") == std::string::npos);
    KD_CHECK(page.find("&lt;b&gt;Team&lt;/b&gt; &amp; me") != std::string::npos);
    KD_CHECK(page.find("<mark>the.</mark>") != std::string::npos);
    KD_CHECK(page.find("<mark>so so</mark>") != std::string::npos);
    // Both examples are in the second utterance, which starts playing at 4.2 s.
    KD_CHECK(page.find("data-dir=\"20261110-090000-s7\" data-at=\"4.2\"") != std::string::npos);
    KD_CHECK(page.find("from 0:04") != std::string::npos);
    // The session falls in the last 7 days of the 12th, and its week is plotted from data.
    KD_CHECK(page.find("Last 7 days") != std::string::npos);
    KD_CHECK(page.find("6 Nov &ndash; 12 Nov") != std::string::npos);
    KD_CHECK(page.find("const kWeeks = [") != std::string::npos);
    KD_CHECK(page.find("\"d\":\"9 Nov 2026\"") != std::string::npos);
    KD_CHECK(page.find("Qwen3-ASR") != std::string::npos);
}

KD_TEST(speech_habits, an_empty_corpus_says_so) {
    const std::string page = kd::render_speech_habits_html({}, "2026-11-12T20:00:00");
    KD_CHECK(page.find("Nothing has been dictated into the corpus yet.") != std::string::npos);
}
