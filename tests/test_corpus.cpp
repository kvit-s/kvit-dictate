// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// corpus.h's pruning rule. Tested rather than eyeballed for the reason `clamp_scroll_line` is:
// this is arithmetic that deletes the user's recordings, and an off-by-one in it is invisible in
// a directory walk and obvious in a table of cases.
//
// Input convention throughout: `ages` is oldest-first, matching what `prune_store` hands over.

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <windows.h>

#include "corpus.h"
#include "history.h"
#include "settings.h"
#include "speech_habits.h"
#include "kd_test.h"

namespace {

bool has(const std::vector<size_t>& v, size_t i) {
    return std::find(v.begin(), v.end(), i) != v.end();
}

}  // namespace

KD_TEST(corpus, changing_folders_or_disabling_logs_takes_effect_on_the_next_record) {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() /
        (L"dictation-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    KD_REQUIRE(fs::create_directory(root));
    kd::Settings s;
    s.diagnostics_file_enabled = true;
    s.corpus.enabled = true;
    const auto first = root / L"First";
    const auto next = root / L"音声";
    s.set_storage_folder(first);
    kd::log::init(s.diagnostic_log());
    kd::log::write(kd::log::Level::Info, "test", __FILE__, __LINE__, "first message");
    s.set_storage_folder(next);
    kd::log::init(s.diagnostic_log());
    kd::log::write(kd::log::Level::Info, "test", __FILE__, __LINE__, "second message");
    s.diagnostics_file_enabled = false;
    kd::log::init(s.diagnostic_log());
    kd::log::write(kd::log::Level::Info, "test", __FILE__, __LINE__, "after disabling");
    kd::log::shutdown();

    for (const auto& folder : {first, next}) {
        std::ifstream file(folder / "logs" / "kvit-dictate.log");
        std::string line;
        KD_CHECK(static_cast<bool>(std::getline(file, line)));
        KD_CHECK(line.ends_with(folder == first ? "first message" : "second message"));
        KD_CHECK(!std::getline(file, line));
    }
    kd::Corpus corpus;
    KD_CHECK(corpus.open(s.corpus, "voice", kd::json::Value::object()).ok());
    corpus.close("done", kd::json::Value::object());
    KD_CHECK(corpus.session_dir().parent_path() == next / "corpus");
    KD_CHECK(fs::exists(corpus.session_dir() / "audio.wav"));
    KD_CHECK(!fs::exists(first / "corpus"));
    fs::remove_all(root);
}

KD_TEST(corpus, a_store_inside_both_bounds_loses_nothing) {
    const std::vector<uint64_t> sizes{10, 10, 10};
    const std::vector<uint32_t> ages{5, 3, 1};
    KD_CHECK(kd::corpus_prune_set(sizes, ages, 100, 30).empty());
}

KD_TEST(corpus, past_the_age_bound_goes_whatever_the_store_weighs) {
    const std::vector<uint64_t> sizes{1, 1, 1};
    const std::vector<uint32_t> ages{90, 40, 2};
    const auto doomed = kd::corpus_prune_set(sizes, ages, 1'000'000, 30);
    KD_REQUIRE_EQ(doomed.size(), size_t{2});
    KD_CHECK(has(doomed, 0));
    KD_CHECK(has(doomed, 1));
    KD_CHECK(!has(doomed, 2));
}

KD_TEST(corpus, over_the_byte_bound_prunes_oldest_first) {
    // 40 bytes held, 25 allowed: the two oldest go and the rest stays.
    const std::vector<uint64_t> sizes{10, 10, 10, 10};
    const std::vector<uint32_t> ages{9, 7, 5, 1};
    const auto doomed = kd::corpus_prune_set(sizes, ages, 25, 0);
    KD_REQUIRE_EQ(doomed.size(), size_t{2});
    KD_CHECK(has(doomed, 0));
    KD_CHECK(has(doomed, 1));
}

KD_TEST(corpus, the_newest_session_is_never_pruned_to_make_room_for_itself) {
    // One session, alone, and larger than the whole bound. Deleting it would delete the run in
    // progress — being briefly over the bound is the better failure, and the only one that does
    // not lose the recording being made right now.
    const std::vector<uint64_t> sizes{500};
    const std::vector<uint32_t> ages{0};
    KD_CHECK(kd::corpus_prune_set(sizes, ages, 10, 0).empty());

    // And with company: everything older can go, the newest still stays.
    const std::vector<uint64_t> big{100, 100, 500};
    const std::vector<uint32_t> old{9, 5, 0};
    const auto doomed = kd::corpus_prune_set(big, old, 10, 0);
    KD_CHECK(!has(doomed, 2));
    KD_CHECK_EQ(doomed.size(), size_t{2});
}

KD_TEST(corpus, a_zero_bound_disables_that_half_rather_than_wiping_the_store) {
    // The reading that matters: a zero in a config file must not be "everything is too old" or
    // "nothing may be kept". Both halves off means nothing is ever pruned.
    const std::vector<uint64_t> sizes{1'000'000, 1'000'000};
    const std::vector<uint32_t> ages{9999, 8888};
    KD_CHECK(kd::corpus_prune_set(sizes, ages, 0, 0).empty());
}

KD_TEST(corpus, voice_and_lip_recordings_share_the_saved_limit_on_the_next_session) {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() /
        ("kd-shared-limit-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    KD_REQUIRE(fs::create_directory(root));
    kd::Settings s;
    s.set_storage_folder(root);
    s.corpus.enabled = true;
    s.corpus.lips = kd::LipRecording::Lips;
    s.corpus.max_bytes = 0;
    kd::Corpus c;
    const auto header = kd::json::Value::object();
    KD_REQUIRE(c.open_lips(s.corpus, "lips", header).ok());
    const auto lips = c.session_dir();
    std::ofstream(lips / "sentence-01.npz") << std::string(2048, 'x');
    c.close("done", header);
    fs::last_write_time(lips, fs::file_time_type::clock::now() - std::chrono::hours(1));
    KD_REQUIRE(c.open(s.corpus, "voice", header).ok());
    const auto voice = c.session_dir();
    c.close("done", header);

    // Only the two recordings together exceed the new limit.
    s.corpus.max_bytes = 2048 + fs::file_size(lips / "events.jsonl");
    const auto saved = kd::parse_settings(kd::serialize_settings(s));
    KD_REQUIRE(saved);
    KD_CHECK_EQ(saved->corpus.max_bytes, s.corpus.max_bytes);
    KD_CHECK(fs::exists(lips));
    KD_REQUIRE(c.open(saved->corpus, "next", header).ok());
    c.close("done", header);
    KD_CHECK(!fs::exists(lips));
    KD_CHECK(fs::exists(voice / "audio.wav"));
    KD_CHECK(fs::exists(c.session_dir() / "events.jsonl"));
    fs::remove_all(root);
}

KD_TEST(corpus, a_busy_day_still_prunes_even_though_every_session_shares_an_age) {
    // Ages are whole days, so everything recorded today is age 0. An earlier rule spared every
    // entry tied at the minimum age, which on a day like this spared the entire store and left
    // the byte bound unable to bind until midnight. Only the newest — the last, since the caller
    // hands them over oldest-first — is protected.
    const std::vector<uint64_t> sizes{100, 100, 100, 100};
    const std::vector<uint32_t> ages{0, 0, 0, 0};
    const auto doomed = kd::corpus_prune_set(sizes, ages, 150, 0);
    KD_REQUIRE_EQ(doomed.size(), size_t{3});
    KD_CHECK(!has(doomed, 3));
}

KD_TEST(corpus, the_default_keeps_sessions_whatever_their_age) {
    // 60 days was the old default and it deleted 461 sessions nobody had asked to lose. Only the
    // disk bound may remove anything now, and only when it needs the room.
    const kd::CorpusConfig cfg;
    KD_CHECK_EQ(cfg.max_age_days, uint32_t{0});
    const std::vector<uint64_t> sizes{10, 10};
    const std::vector<uint32_t> ages{400, 1};
    KD_CHECK(kd::corpus_prune_set(sizes, ages, cfg.max_bytes, cfg.max_age_days).empty());
}

// ─── history.h ──────────────────────────────────────────────────────────────────────────────

namespace {

// The shape Corpus writes: compact JSON, one object per line, "t" after the body's own keys.
const char* const kSession =
    R"({"model":"m","target":"Code.exe","t":"start","ms":0,"wall":"2026-11-08T00:55:39"})" "\n"
    R"({"utt":1,"seq":1,"audio_pos_ms":900,"stable":0,"text":"hel","t":"partial","ms":900,"wall":"x"})" "\n"
    R"({"utt":1,"seq":2,"audio_pos_ms":2000,"stable":null,"text":"Hello there.","t":"final","ms":2000,"wall":"x"})" "\n"
    R"({"delivered":"Hello there, <b>you</b> & me.","delivered_bytes":28,"reason":"stopped","audio_ms":29392,"t":"end","ms":29392,"wall":"2026-11-08T00:56:08"})" "\n";

}  // namespace

KD_TEST(corpus, history_takes_the_delivered_text_and_the_start_line) {
    const kd::HistoryEntry e = kd::parse_history_entry("20261108-005539-s175", kSession);
    KD_CHECK(e.finished);
    KD_CHECK_EQ(e.text, std::string("Hello there, <b>you</b> & me."));
    KD_CHECK_EQ(e.target, std::string("Code.exe"));
    KD_CHECK_EQ(e.started, std::string("2026-11-08T00:55:39"));
    KD_CHECK_EQ(e.reason, std::string("stopped"));
    KD_CHECK_EQ(e.audio_ms, uint64_t{29392});
}

KD_TEST(corpus, history_of_a_killed_session_falls_back_to_its_finals) {
    // No end line, a torn last line, and no start line: the finals are still what was said, and
    // the folder name still says when.
    const std::string events =
        R"({"utt":1,"seq":2,"audio_pos_ms":2000,"stable":null,"text":"First.","t":"final","ms":2000,"wall":"x"})" "\n"
        R"({"utt":2,"seq":5,"audio_pos_ms":5000,"stable":null,"text":"Second.","t":"final","ms":5000,"wall":"x"})" "\n"
        R"({"utt":3,"seq":1,"audio_pos_ms":6)";
    const kd::HistoryEntry e = kd::parse_history_entry("20260908-134356-s15", events);
    KD_CHECK(!e.finished);
    KD_CHECK_EQ(e.text, std::string("First. Second."));
    KD_CHECK_EQ(e.reason, std::string("unfinished"));
    KD_CHECK_EQ(e.started, std::string("2026-09-08T13:43:56"));
    KD_CHECK_EQ(e.audio_ms, uint64_t{5000});
}

KD_TEST(corpus, a_lip_reading_session_is_saved_without_sound_and_esc_deletes_its_pictures) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("kvit-corpus-lips-" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(root);
    kd::CorpusConfig cfg;
    cfg.dir = root;
    const auto touch = [](const fs::path& p) { std::ofstream(p) << "x"; };
    const auto one = [](std::string text) {
        kd::json::Value v = kd::json::Value::object();
        v.set("text", kd::json::Value::string(std::move(text)));
        return v;
    };
    kd::Corpus corpus;

    // Saving voice dictations is not saving pictures of a face.
    cfg.enabled = true;
    KD_CHECK(corpus.open_lips(cfg, "s1", kd::json::Value::object()).ok());
    KD_CHECK(!corpus.active());
    KD_CHECK(!fs::exists(root));

    // Nor the other way around.
    cfg.enabled = false;
    cfg.lips = kd::LipRecording::Lips;
    KD_CHECK(corpus.open(cfg, "s2", kd::json::Value::object()).ok());
    KD_CHECK(!corpus.active());
    KD_CHECK(!fs::exists(root));

    KD_REQUIRE(corpus.open_lips(cfg, "s3", kd::json::Value::object()).ok());
    KD_CHECK(corpus.active());
    const fs::path kept = corpus.session_dir();
    corpus.start_video();  // what the app calls on resuming. The webcam is not for this.
    corpus.flush_sizes();
    const int16_t sound[4] = {};
    corpus.append_audio(sound, 4, 0);
    corpus.event("final", one("Open the widow."));
    touch(kept / "sentence-01.npz");
    corpus.close("stopped", [] {
        kd::json::Value v = kd::json::Value::object();
        v.set("delivered", kd::json::Value::string(std::string("Open the window.")));
        return v;
    }());
    KD_CHECK(!corpus.active());
    KD_CHECK(fs::exists(kept / "sentence-01.npz"));
    KD_CHECK(!fs::exists(kept / "audio.wav"));

    const auto history = kd::read_history(root);
    KD_REQUIRE_EQ(history.size(), size_t{1});
    KD_CHECK(history[0].lips);
    KD_CHECK(history[0].finished);
    KD_CHECK_EQ(history[0].text, std::string("Open the window."));
    const std::string page = kd::render_history_html(history, "2026-11-08T01:30:00");
    KD_CHECK(page.find("lip reading</span>") != std::string::npos);
    KD_CHECK(page.find("<button class=\"play\">") == std::string::npos);
    KD_CHECK(page.find("<button class=\"copy\">") != std::string::npos);
    KD_CHECK(kd::read_speech_sessions(root).empty());

    KD_REQUIRE(corpus.open_lips(cfg, "s4", kd::json::Value::object()).ok());
    const fs::path cancelled = corpus.session_dir();
    touch(cancelled / "sentence-01.npz");
    touch(cancelled / "sentence-02.npz");
    corpus.discard_video();
    corpus.close("Esc", kd::json::Value::object());
    KD_CHECK(!fs::exists(cancelled / "sentence-01.npz"));
    KD_CHECK(!fs::exists(cancelled / "sentence-02.npz"));
    KD_CHECK(fs::exists(cancelled / "events.jsonl"));

    // "Do not record this session" removes what the app wrote, and nothing else.
    KD_REQUIRE(corpus.open_lips(cfg, "s6", kd::json::Value::object()).ok());
    const fs::path skipped = corpus.session_dir();
    touch(skipped / "sentence-01.npz");
    touch(skipped / "sentence-02.tmp");
    KD_CHECK(corpus.discard());
    KD_CHECK(!corpus.active());
    KD_CHECK(!fs::exists(skipped));
    KD_REQUIRE(corpus.open_lips(cfg, "s7", kd::json::Value::object()).ok());
    const fs::path shared = corpus.session_dir();
    touch(shared / "sentence-01.npz");
    touch(shared / "sentence-notes.txt");
    KD_CHECK(corpus.discard());
    KD_CHECK(!fs::exists(shared / "sentence-01.npz"));
    KD_CHECK(!fs::exists(shared / "events.jsonl"));
    KD_CHECK(fs::exists(shared / "sentence-notes.txt"));

    // The size and age limits are for these recordings too, with or without their pictures.
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(120);
    fs::last_write_time(kept, old);
    fs::last_write_time(cancelled, old);
    cfg.max_age_days = 1;
    KD_REQUIRE(corpus.open_lips(cfg, "s8", kd::json::Value::object()).ok());
    corpus.close("stopped", kd::json::Value::object());
    KD_CHECK(!fs::exists(kept));
    KD_CHECK(!fs::exists(cancelled));

    // And voice after lips has its sound again.
    cfg.enabled = true;
    KD_REQUIRE(corpus.open(cfg, "s5", kd::json::Value::object()).ok());
    corpus.append_audio(sound, 4, 0);
    const fs::path voice = corpus.session_dir();
    corpus.close("stopped", kd::json::Value::object());
    KD_CHECK_EQ(fs::file_size(voice / "audio.wav"), uintmax_t{44 + 8});
    fs::remove_all(root);
}

KD_TEST(corpus, the_history_page_escapes_text_and_groups_by_day) {
    std::vector<kd::HistoryEntry> entries;
    entries.push_back(kd::parse_history_entry("20261108-005539-s175", kSession));
    kd::HistoryEntry older;
    older.session = "20261107-090000-s3";
    older.started = "2026-11-07T09:00:00";
    older.target = "notepad.exe";
    older.text = "Yesterday's note.";
    older.finished = true;
    entries.push_back(older);
    kd::HistoryEntry silent;  // a hotkey pressed and released
    silent.session = "20261107-080000-s2";
    silent.started = "2026-11-07T08:00:00";
    silent.finished = true;
    entries.push_back(silent);

    const std::string page = kd::render_history_html(entries, "2026-11-08T01:30:00");
    // The dictated markup is text, not markup.
    KD_CHECK(page.find("Hello there, &lt;b&gt;you&lt;/b&gt; &amp; me.") != std::string::npos);
    KD_CHECK(page.find("<b>you</b>") == std::string::npos);
    KD_CHECK(page.find("Yesterday&#39;s note.") != std::string::npos);
    // One heading per day, with its weekday; 8 November 2026 is a Sunday.
    KD_CHECK(page.find("<h2>Sunday 8 November 2026</h2>") != std::string::npos);
    KD_CHECK(page.find("<h2>Saturday 7 November 2026</h2>") != std::string::npos);
    KD_CHECK(page.find("Sunday 8 November 2026") < page.find("Saturday 7 November 2026"));
    // The app is named without ".exe", and the empty session is counted rather than listed.
    KD_CHECK(page.find("<span class=\"app\">Code</span>") != std::string::npos);
    KD_CHECK(page.find("2 dictations, 7 Nov 2026 &ndash; 8 Nov 2026") != std::string::npos);
    KD_CHECK(page.find("1 session with nothing said not listed") != std::string::npos);
    KD_CHECK(page.find("data-dir=\"20261107-080000-s2\"") == std::string::npos);
}

KD_TEST(corpus, only_app_recordings_are_pruned_even_in_a_shared_directory) {
    namespace fs = std::filesystem;
    kd::CorpusConfig cfg;
    cfg.enabled = true;
    cfg.dir = fs::temp_directory_path() /
              ("kd-prune-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    KD_REQUIRE(fs::create_directory(cfg.dir));
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(120);
    const auto unrelated = cfg.dir / "Drawings";
    KD_REQUIRE(fs::create_directory(unrelated));
    std::ofstream(unrelated / "notes.txt") << std::string(2048, 'x');
    fs::last_write_time(unrelated, old);
    const auto fake = cfg.dir / "20250604-170001-other";
    KD_REQUIRE(fs::create_directory(fake));
    std::ofstream(fake / "events.jsonl") << "{}";
    std::ofstream(fake / "audio.wav") << "unrelated";
    fs::last_write_time(fake, old);
    kd::Corpus c;
    const auto make = [&](const char* id) {
        KD_REQUIRE(c.open(cfg, id, kd::json::Value::object()).ok());
        c.close("test", kd::json::Value::object());
        return c.session_dir();
    };
    const auto mixed = make("mixed");
    std::ofstream(mixed / "notes.txt") << "keep";
    fs::last_write_time(mixed, old);
    const auto nested = make("nested");
    KD_REQUIRE(fs::create_directory(nested / "other"));
    fs::last_write_time(nested, old);
    const auto expired = make("expired");
    fs::last_write_time(expired, old);
    make("recent");
    cfg.max_age_days = 1;
    cfg.max_bytes = 1024;
    make("new");
    KD_CHECK(!fs::exists(expired));
    KD_CHECK(fs::exists(mixed / "notes.txt"));
    KD_CHECK(fs::exists(nested / "other"));
    KD_CHECK(fs::exists(unrelated / "notes.txt"));
    KD_CHECK(fs::exists(fake / "audio.wav"));
    KD_CHECK(!c.open(cfg, "../invalid", kd::json::Value::object()).ok());
    fs::remove_all(cfg.dir);
}

KD_TEST(corpus, skipping_a_recording_removes_only_its_files_and_stops_writing) {
    namespace fs = std::filesystem;
    kd::CorpusConfig cfg;
    cfg.enabled = true;
    cfg.dir = fs::temp_directory_path() /
              ("kd-skip-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    kd::Corpus recording;
    KD_REQUIRE(recording.open(cfg, "skip", kd::json::Value::object()).ok());
    const auto dir = recording.session_dir();
    std::ofstream(dir / "notes.txt") << "keep";
    KD_REQUIRE(recording.discard());
    KD_CHECK(!recording.active());
    recording.event("late", kd::json::Value::object());
    KD_CHECK(!fs::exists(dir / "audio.wav"));
    KD_CHECK(!fs::exists(dir / "events.jsonl"));
    KD_CHECK(fs::exists(dir / "notes.txt"));
    fs::remove(dir / "notes.txt");
    fs::remove(dir);
    fs::remove(cfg.dir);
}
