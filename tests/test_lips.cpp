// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Lip reading on the C++ side: the conversation, the parts of the download, the sessions on disk and
// the helper process. Nothing here opens a camera, the network or the real model.
// Tests of the helper itself are in tools/lip-reader.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include "child_process.h"
#include "kd_test.h"
#include "lip_reader.h"
#include "lip_session.h"
#include "lip_setup.h"

namespace {
namespace fs = std::filesystem;
namespace lips = kd::lips;
namespace proto = kd::proto;

struct Folder {
    fs::path path = fs::temp_directory_path() /
                    (L"kd-lips-\x00FC-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                     std::to_wstring(GetTickCount64()));
    Folder() { KD_REQUIRE(fs::create_directories(path)); }
    ~Folder() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void put(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

std::string sha(const std::string& bytes) {
    kd::Sha256 h;
    h.update(bytes.data(), bytes.size());
    return h.hex();
}

// A dialogue that has said hello, loaded, and is in session "s1" with the camera open.
struct Talk {
    kd::ManualClock clock;
    lips::LipDialogue d{clock};

    Talk() {
        d.on_client(proto::Message::of(proto::HelloMsg{}));
        d.on_helper(R"({"event":"ready","seconds":2.5,"personal":true})");
        start("s1");
    }
    void start(const char* id) {
        proto::StartMsg s;
        s.session_id = id;
        d.on_client(proto::Message::of(std::move(s)));
        d.watch(1000);
    }
    lips::LipDialogue::Out stop(const char* id) {
        proto::StopMsg s;
        s.session_id = id;
        return d.on_client(proto::Message::of(std::move(s)));
    }
    lips::LipDialogue::Out cancel(const char* id) {
        proto::CancelMsg c;
        c.session_id = id;
        return d.on_client(proto::Message::of(std::move(c)));
    }
    lips::LipDialogue::Out hear(const char* line) { return d.on_helper(line); }
    void begins(int number) {
        hear((R"({"event":"sentence","number":)" + std::to_string(number) + R"(,"state":"started","reason":""})").c_str());
    }
    lips::LipDialogue::Out reads(const char* text) {
        return hear((std::string(R"({"event":"text","number":1,"score":-0.1,"seconds":0.5,"text":")") + text + "\"}").c_str());
    }
};

fs::path system_program(const wchar_t* name) {
    wchar_t folder[MAX_PATH]{};
    GetSystemDirectoryW(folder, MAX_PATH);
    return fs::path(folder) / name;
}
}  // namespace

// ─── Words ──────────────────────────────────────────────────────────────────────────────────

KD_TEST(lips, a_sentence_gets_its_capital_and_its_full_stop) {
    KD_CHECK_EQ(lips::finish_sentence("we can start on friday"), std::string("We can start on Friday."));
    KD_CHECK_EQ(lips::finish_sentence("then i'll call and i said so"), std::string("Then I'll call and I said so."));
    KD_CHECK_EQ(lips::finish_sentence("in may we march"), std::string("In may we march."));
    KD_CHECK_EQ(lips::finish_sentence("  what   is it?"), std::string("What is it?"));
    KD_CHECK_EQ(lips::finish_sentence("  "), std::string());
}

KD_TEST(lips, advice_names_the_first_thing_to_fix) {
    lips::View v;
    KD_CHECK(lips::advise(v) == lips::Advice::None);  // no picture yet, so nothing to say
    v.known = true;
    KD_CHECK(lips::advise(v) == lips::Advice::NoFace);
    v.face = true;
    v.mouth_px = 140;
    v.contrast = 90;
    v.fps = 15;
    KD_CHECK(lips::advise(v) == lips::Advice::Slow);
    v.fps = 30;
    KD_CHECK(lips::advise(v) == lips::Advice::None);
    v.contrast = 40;
    KD_CHECK(lips::advise(v) == lips::Advice::Dark);
    v.mouth_px = 60;
    KD_CHECK(lips::advise(v) == lips::Advice::Far);
}

// ─── The conversation ───────────────────────────────────────────────────────────────────────

KD_TEST(lips, ready_waits_for_both_the_hello_and_the_model) {
    const char* loaded = R"({"event":"ready","seconds":2.5,"personal":false})";
    kd::ManualClock clock;
    {
        lips::LipDialogue d(clock);
        const auto hello = d.on_client(proto::Message::of(proto::HelloMsg{}));
        KD_REQUIRE_EQ(hello.to_client.size(), size_t{2});
        KD_CHECK(hello.to_client[0].get_if<proto::HelloAckMsg>() != nullptr);
        KD_CHECK(hello.to_client[1].get_if<proto::LoadingMsg>() != nullptr);
        const auto ready = d.on_helper(loaded);
        KD_REQUIRE_EQ(ready.to_client.size(), size_t{1});
        const auto* r = ready.to_client[0].get_if<proto::ReadyMsg>();
        KD_REQUIRE(r != nullptr);
        KD_CHECK_EQ(r->warm_ms, int64_t{2500});
    }
    {
        lips::LipDialogue d(clock);
        KD_CHECK(d.on_helper(loaded).to_client.empty());
        const auto hello = d.on_client(proto::Message::of(proto::HelloMsg{}));
        KD_REQUIRE_EQ(hello.to_client.size(), size_t{2});
        KD_CHECK(hello.to_client[1].get_if<proto::ReadyMsg>() != nullptr);
    }
}

KD_TEST(lips, the_reader_gets_the_current_pause_in_seconds_each_time_the_camera_opens) {
    kd::ManualClock clock;
    lips::LipDialogue d(clock);
    const auto first = d.watch(500);
    KD_REQUIRE_EQ(first.to_helper.size(), size_t{1});
    KD_CHECK(first.to_helper[0].find(R"("pause":0.5)") != std::string::npos);
    d.rest();
    const auto next = d.watch(1500);
    KD_REQUIRE_EQ(next.to_helper.size(), size_t{1});
    KD_CHECK(next.to_helper[0].find(R"("pause":1.5)") != std::string::npos);
}

KD_TEST(lips, the_helper_counts_the_sentences_of_each_dictation_from_one) {
    // sentence-NN.npz is named after the utterance_id, so both sides have to start over together.
    kd::ManualClock clock;
    kd::lips::LipDialogue d(clock);
    proto::StartMsg start;
    start.session_id = "s1";
    const auto out = d.on_client(proto::Message::of(start));
    KD_REQUIRE_EQ(out.to_helper.size(), size_t{1});
    KD_CHECK(out.to_helper[0].find("begin") != std::string::npos);
}

KD_TEST(lips, a_read_sentence_becomes_a_final_and_stop_waits_for_the_last_one) {
    Talk t;
    t.begins(1);
    KD_CHECK_EQ(t.d.unread(), 1);
    auto out = t.reads("open the window");
    KD_REQUIRE_EQ(out.to_client.size(), size_t{1});
    const auto* f = out.to_client[0].get_if<proto::FinalMsg>();
    KD_REQUIRE(f != nullptr);
    KD_CHECK_EQ(f->session_id, std::string("s1"));
    KD_CHECK_EQ(f->text, std::string("Open the window."));
    KD_CHECK_EQ(f->utterance_id, uint64_t{1});
    KD_CHECK_EQ(t.d.unread(), 0);

    t.begins(2);
    out = t.stop("s1");
    KD_CHECK(out.to_client.empty());
    KD_REQUIRE_EQ(out.to_helper.size(), size_t{1});
    KD_CHECK(out.to_helper[0].find("finish") != std::string::npos);
    // The end of an earlier break is not the end of this session.
    KD_CHECK(t.hear(R"({"event":"finished","id":0})").to_client.empty());
    KD_CHECK_EQ(t.reads("yes").to_client.size(), size_t{1});
    out = t.hear(R"({"event":"finished","id":1})");
    KD_REQUIRE_EQ(out.to_client.size(), size_t{1});
    const auto* stopped = out.to_client[0].get_if<proto::StoppedMsg>();
    KD_REQUIRE(stopped != nullptr);
    KD_CHECK_EQ(stopped->session_id, std::string("s1"));
}

KD_TEST(lips, nothing_of_a_cancelled_session_reaches_the_next_one) {
    Talk t;
    t.begins(1);
    const auto out = t.cancel("s1");
    KD_REQUIRE_EQ(out.to_client.size(), size_t{1});
    KD_CHECK(out.to_client[0].get_if<proto::StoppedMsg>() != nullptr);
    KD_CHECK_EQ(t.d.unread(), 0);
    t.start("s2");
    KD_CHECK(t.reads("old words").to_client.empty());
    t.begins(1);
    KD_CHECK_EQ(t.d.unread(), 0);
    t.hear(R"({"event":"halted"})");
    KD_CHECK_EQ(t.reads("new words").to_client.size(), size_t{1});
}

KD_TEST(lips, a_sentence_from_before_a_break_is_still_read_after_it) {
    Talk t;
    t.begins(1);
    KD_CHECK_EQ(t.d.rest().to_helper.size(), size_t{1});
    KD_CHECK(t.d.rest().to_helper.empty());  // already resting
    KD_CHECK_EQ(t.d.unread(), 1);
    t.d.watch(1000);
    KD_CHECK_EQ(t.reads("before the break").to_client.size(), size_t{1});
    KD_CHECK_EQ(t.d.unread(), 0);
}

KD_TEST(lips, a_sentence_said_out_of_view_is_counted_as_lost) {
    Talk t;
    t.begins(1);
    t.hear(R"({"event":"sentence","number":1,"state":"dropped","reason":"face"})");
    KD_CHECK_EQ(t.d.unread(), 0);
    KD_CHECK_EQ(t.d.lost(), 1);
    t.begins(2);
    t.hear(R"({"event":"sentence","number":2,"state":"dropped","reason":"short"})");
    KD_CHECK_EQ(t.d.lost(), 1);
}

KD_TEST(lips, the_view_is_forgotten_while_the_camera_is_closed) {
    Talk t;
    const char* seen = R"({"event":"view","face":true,"mouth":140,"contrast":90,"fps":30.0,"moving":true})";
    t.hear(seen);
    KD_CHECK(t.d.view().known);
    KD_CHECK(t.d.view().moving);
    KD_CHECK_EQ(t.d.view().mouth_px, 140);
    t.d.rest();
    t.hear(seen);
    KD_CHECK(!t.d.view().known);
}

KD_TEST(lips, too_little_memory_is_said_in_words) {
    Talk t;
    KD_CHECK(t.hear(R"({"event":"error","text":"MemoryError","memory":true})").failed.find("memory") != std::string::npos);
    KD_CHECK(t.hear("not json").failed.empty());
}

// ─── The download ───────────────────────────────────────────────────────────────────────────

KD_TEST(lips, the_model_parts_are_in_order_and_inside_the_file) {
    uint64_t end = 0, bytes = 0;
    for (const lips::FilePart& p : lips::model_parts()) {
        KD_CHECK(p.offset >= end);
        KD_CHECK(p.length > 0);
        KD_CHECK_EQ(std::strlen(p.sha256), size_t{64});
        end = p.offset + p.length;
        bytes += p.length;
    }
    KD_CHECK(end <= lips::model_file_bytes());
    Folder folder;
    KD_CHECK_EQ(bytes + 3'758'596, lips::download_bytes(folder.path));  // local build includes the helper
}

KD_TEST(lips, installed_models_do_not_require_a_private_runtime) {
    Folder folder;
    const lips::Places paths(folder.path);
    put(folder.path / "installed.txt", "1\n");
    put(paths.model, "model");
    KD_CHECK(!lips::installed(folder.path));
    put(paths.face, "face");
    KD_CHECK(lips::installed(folder.path));
    KD_CHECK_EQ(lips::download_bytes(folder.path), uint64_t{0});
    put(folder.path / "reader" / "revision.txt", "reader");
    put(paths.sessions / "example" / "personal.pt", "personal");
    KD_CHECK(lips::uninstall(folder.path).ok());
    KD_CHECK(!fs::exists(folder.path / "reader"));
    KD_CHECK(fs::exists(paths.sessions / "example" / "personal.pt"));
    KD_CHECK(!lips::installed(folder.path));
}

KD_TEST(lips, a_download_goes_on_from_the_parts_that_are_there) {
    Folder folder;
    const std::string one(5000, 'a'), two(7000, 'b');
    const std::string sha1 = sha(one), sha2 = sha(two);
    const lips::FilePart parts[] = {{100, 5000, sha1.c_str()}, {20000, 7000, sha2.c_str()}};
    const fs::path file = folder.path / "model.part";
    std::atomic<bool> cancel{false};
    std::vector<uint64_t> asked;
    const auto fetch = [&](const lips::FilePart& p, const std::function<bool(const char*, size_t)>& sink) {
        asked.push_back(p.offset);
        const std::string& s = p.offset == 100 ? one : two;
        return sink(s.data(), 3000) && sink(s.data() + 3000, s.size() - 3000)
                   ? kd::Status::success()
                   : kd::Status{kd::StatusCode::OsError, "sink"};
    };
    // Cancelled as the first part is complete.
    const kd::Status stopped = lips::fetch_parts(
        file, 40000, parts, fetch, [&](uint64_t got) { if (got == 5000) cancel = true; }, cancel);
    KD_CHECK(!stopped.ok());
    KD_CHECK_EQ(asked.size(), size_t{1});
    cancel = false;
    uint64_t in_place = 0;
    KD_REQUIRE(lips::fetch_parts(file, 40000, parts, fetch, [&](uint64_t got) { in_place = got; }, cancel).ok());
    KD_CHECK(asked == (std::vector<uint64_t>{100, 20000}));
    KD_CHECK_EQ(in_place, uint64_t{12000});
    KD_CHECK_EQ(fs::file_size(file), uintmax_t{40000});
    std::ifstream f(file, std::ios::binary);
    std::string got(7000, '\0');
    f.seekg(20000);
    f.read(got.data(), 7000);
    KD_CHECK(got == two);
}

KD_TEST(lips, a_part_with_the_wrong_contents_is_refused) {
    Folder folder;
    const std::string right = sha("right"), wrong = "wrong";
    const lips::FilePart parts[] = {{0, 5, right.c_str()}};
    std::atomic<bool> cancel{false};
    const kd::Status st = lips::fetch_parts(
        folder.path / "m", 5, parts,
        [&](const lips::FilePart&, const std::function<bool(const char*, size_t)>& sink) {
            sink(wrong.data(), wrong.size());
            return kd::Status::success();
        },
        [](uint64_t) {}, cancel);
    KD_CHECK(st.code() == kd::StatusCode::Malformed);
}

KD_TEST(lips, an_empty_folder_is_not_an_install) {
    Folder folder;
    KD_CHECK(!lips::installed(folder.path));
    KD_CHECK(lips::uninstall(folder.path).ok());
    KD_CHECK(lips::personal_model(folder.path).empty());
}

// ─── The sessions on disk ───────────────────────────────────────────────────────────────────

KD_TEST(lips, sessions_are_listed_and_the_newest_finished_one_is_used) {
    Folder folder;
    const fs::path at = lips::Places(folder.path).sessions;
    const std::string plan = R"({"mode":"Whisper","sentences":["a","b","c"]})";
    const std::string results = R"({"score":{"words":147,"before":24,"after":11},"sentences":[]})";
    for (const char* name : {"2026-05-02-101500", "2026-04-01-080000"}) {
        put(at / name / "plan.json", plan);
        put(at / name / "results.json", results);
        put(at / name / "personal.pt", "x");
    }
    KD_CHECK(!lips::newest_unfinished(lips::list_sessions(folder.path)).has_value());
    put(at / "2026-06-03-090000" / "plan.json", plan);
    put(at / "2026-06-03-090000" / "take-01.npz", "x");
    put(at / "2026-06-03-090000" / "take-02.npz", "x");
    put(at / "something else" / "note.txt", "x");

    const auto all = lips::list_sessions(folder.path);
    KD_REQUIRE_EQ(all.size(), size_t{3});
    const auto done = lips::newest_finished(all);
    KD_REQUIRE(done.has_value());
    KD_CHECK(lips::session_date(*done) == L"2 May 2026");
    KD_CHECK_EQ(done->way, std::string("Whisper"));
    KD_CHECK_EQ(done->before, 24);
    KD_CHECK_EQ(done->after, 11);
    KD_CHECK(lips::personal_model(folder.path) == done->folder / "personal.pt");
    KD_CHECK(lips::personal_model(folder.path, "2026-04-01-080000") == at / "2026-04-01-080000" / "personal.pt");
    KD_CHECK(lips::personal_model(folder.path, "2026-06-03-090000").empty());  // unfinished
    KD_CHECK(lips::personal_model(folder.path, "missing").empty());
    KD_CHECK(lips::personal_model(folder.path, "../sessions/2026-04-01-080000").empty());
    put(at / "2026-06-04-090000" / "personal.pt", "x");
    put(at / "2026-06-04-090000" / "results.json", results);
    put(at / "2026-06-04-090000" / "plan.json", "unreadable");
    KD_CHECK(lips::personal_model(folder.path, "2026-06-04-090000").empty());
    KD_CHECK(lips::personal_model(folder.path) == done->folder / "personal.pt");
    const auto open = lips::newest_unfinished(all);
    KD_REQUIRE(open.has_value());
    KD_CHECK_EQ(open->recorded, 2);
    KD_CHECK_EQ(open->lines, 3);

    KD_CHECK(lips::delete_sessions(folder.path));
    KD_CHECK(lips::list_sessions(folder.path).empty());
}

KD_TEST(lips, deleting_one_session_keeps_other_models_recordings_and_backups) {
    Folder folder;
    const auto root = folder.path / "lips";
    const auto sessions = lips::Places(root).sessions;
    const auto older = sessions / "2026-04-01-080000";
    const auto newer = sessions / "2026-04-01-140000";
    const auto unfinished = sessions / "2026-04-02-110000";
    const auto backup = folder.path / "backup" / older.filename();
    const auto partial = sessions / "2026-04-03-110000.partial";
    for (const auto& at : {older, newer, unfinished, backup, partial}) {
        put(at / "plan.json", R"({"mode":"Whisper","sentences":["One."]})");
        put(at / "take-01.npz", "clip");
        if (at != unfinished) {
            put(at / "personal.pt", "model");
            put(at / "results.json", R"({"score":{"words":1,"before":1,"after":0}})");
        }
    }
    put(sessions / "other" / "note.txt", "unrelated");
    put(lips::Places(root).model, "original");
    KD_CHECK(!lips::delete_session(root, {}));
    KD_CHECK(!lips::delete_session(root, sessions));
    KD_CHECK(!lips::delete_session(root, sessions / "other"));
    KD_CHECK(!lips::delete_session(root, backup));
    KD_CHECK(!lips::delete_session(root, partial));
    KD_CHECK(!lips::delete_session(root, newer / ".." / older.filename()));
    KD_CHECK(lips::personal_model(root) == newer / "personal.pt");
    KD_REQUIRE(lips::delete_session(root, newer));
    KD_CHECK(!fs::exists(newer));
    KD_CHECK(!lips::delete_session(root, newer));
    KD_CHECK(lips::personal_model(root) == older / "personal.pt");
    KD_CHECK(fs::exists(older / "take-01.npz"));
    KD_CHECK(fs::exists(unfinished / "take-01.npz"));
    KD_REQUIRE(lips::delete_session(root, unfinished));
    KD_CHECK(!fs::exists(unfinished));
    KD_REQUIRE(lips::delete_session(root, older));
    KD_CHECK(!fs::exists(older));
    KD_CHECK(lips::personal_model(root).empty());
    KD_CHECK(fs::exists(lips::Places(root).model));
    KD_CHECK(fs::exists(backup / "personal.pt"));
    KD_CHECK(fs::exists(backup / "take-01.npz"));
    KD_CHECK(fs::exists(partial / "plan.json"));
    KD_CHECK(fs::exists(sessions / "other" / "note.txt"));
}

KD_TEST(lips, the_summary_separates_training_words_from_the_test_error_rates) {
    Folder folder;
    const fs::path at = lips::Places(folder.path).sessions / "2026-04-03-153000";
    put(at / "personal.pt", "model");
    put(at / "plan.json", R"({"mode":"Read aloud","sentences":["One two.","Three.","Four  five six!"],
                             "test_indices":[1]})");
    put(at / "results.json", R"({"score":{"words":1,"before":2,"after":0}})");
    const auto done = lips::newest_finished(lips::list_sessions(folder.path));
    KD_REQUIRE(done.has_value());
    KD_CHECK(lips::session_summary(*done) == L"Word error rate was 200.0% before and 0.0% after.\r\n"
                                             L"Trained on 2 sentences (5 words).");

    // A missing or invalid split must not count the test prompts as training material.
    for (const char* plan : {R"({"mode":"Whisper","sentences":["a","b"]})",
                             R"({"mode":"Whisper","sentences":["a","b"],"test_indices":[2]})"}) {
        put(at / "plan.json", plan);
        put(at / "results.json", R"({"score":{"words":0}})");
        const auto unknown = lips::newest_finished(lips::list_sessions(folder.path));
        KD_REQUIRE(unknown.has_value());
        KD_CHECK(lips::session_summary(*unknown) == L"Word error rate unavailable.");
    }
}

KD_TEST(lips, a_session_from_another_folder_is_copied_whole_and_only_once) {
    Folder folder;
    const fs::path from = folder.path / "elsewhere" / "reading-01";
    const std::string model = "PK\x03\x04 weights PK\x05\x06 end";
    const auto refused = [&](const char* part) {
        const auto r = lips::import_session(folder.path, from);
        KD_CHECK(!r.is_ok());
        KD_CHECK(r.status().message().find(part) != std::string::npos);
        KD_CHECK(lips::list_sessions(folder.path).empty());
    };
    put(from / "story.html", "not part of the session");
    refused("no lip reading session");
    put(from / "plan.json", R"({"mode":"Read aloud","sentences":["one two","b","c"],"test_indices":[2]})");
    put(from / "take-01.npz", "one");
    put(from / "take-03.npz", "three");
    refused("not fine-tuned yet");
    put(from / "results.json", R"({"score":{"words":147,"before":24,"after":11},"sentences":[]})");
    put(from / "personal.pt", model.substr(0, 8));
    refused("damaged");
    put(from / "personal.pt", model);

    SYSTEMTIME t{};
    t.wYear = 2026, t.wMonth = 5, t.wDay = 2, t.wHour = 14, t.wMinute = 30;
    FILETIME ft{};
    KD_REQUIRE(SystemTimeToFileTime(&t, &ft));
    HANDLE plan = CreateFileW((from / "plan.json").c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    KD_REQUIRE(plan != INVALID_HANDLE_VALUE);
    KD_CHECK(SetFileTime(plan, nullptr, nullptr, &ft));
    CloseHandle(plan);

    const auto r = lips::import_session(folder.path, from);
    KD_REQUIRE(r.is_ok());
    const fs::path to = r.value().folder;
    KD_CHECK(to.filename().wstring().starts_with(L"2026-05-0"));  // the 2nd or 3rd, by time zone
    std::vector<std::string> copied;
    for (const auto& e : fs::directory_iterator(to)) copied.push_back(e.path().filename().string());
    std::sort(copied.begin(), copied.end());
    KD_CHECK(copied == std::vector<std::string>({"personal.pt", "plan.json", "results.json",
                                                 "take-01.npz", "take-03.npz"}));
    KD_CHECK(fs::exists(from / "personal.pt"));
    KD_CHECK(lips::personal_model(folder.path) == to / "personal.pt");
    const auto all = lips::list_sessions(folder.path);
    KD_REQUIRE_EQ(all.size(), size_t{1});
    KD_CHECK_EQ(all[0].after, 11);
    KD_CHECK_EQ(all[0].recorded, 2);
    KD_CHECK(lips::session_summary(all[0]) == L"Word error rate was 16.3% before and 7.5% after.\r\n"
                                              L"Trained on 2 sentences (3 words).");

    KD_CHECK(!lips::import_session(folder.path, from).is_ok());
    KD_CHECK_EQ(lips::list_sessions(folder.path).size(), size_t{1});

    // A copy kept from this folder keeps its name, and one that was cut off is never listed.
    fs::rename(to, folder.path / to.filename());
    KD_CHECK(lips::import_session(folder.path, folder.path / to.filename()).value().folder == to);
    fs::path cut = to;
    cut += L".partial";
    fs::rename(to, cut);
    KD_CHECK(lips::list_sessions(folder.path).empty());
    KD_CHECK(lips::personal_model(folder.path).empty());
    KD_CHECK(lips::personal_model(folder.path, cut.filename().string()).empty());
}

KD_TEST(lips, exporting_the_latest_finished_session_and_importing_it_again) {
    Folder folder;
    const fs::path root = folder.path / "app";
    const fs::path sessions = lips::Places(root).sessions;
    const fs::path destination = folder.path / L"Saved \u00fc";
    fs::create_directories(destination);
    const std::string plan = R"({"mode":"Whisper","sentences":["one two","three"],"test_indices":[1]})";
    const fs::path newest = sessions / "2026-04-07-124500";
    put(sessions / "2026-04-08-101010" / "plan.json", plan);
    KD_CHECK(!lips::export_session(root, destination, true));
    KD_CHECK(fs::is_empty(destination));
    for (const auto& source : {sessions / "2026-04-05-080000", newest}) {
        put(source / "plan.json", plan);
        put(source / "results.json", R"({"score":{"words":1,"before":1,"after":0}})");
        put(source / "personal.pt", "PK\x03\x04 model PK\x05\x06 end");
    }
    put(newest / "take-01.npz", "first clip");
    put(newest / "take-02.npz", "second clip");
    put(newest / "take-03.npz", "unrelated");
    put(newest / "other.txt", "unrelated");
    KD_CHECK(!lips::export_session(root, newest, true));
    KD_CHECK(!lips::export_session(root, sessions, true));
    KD_CHECK(!lips::export_session(root, root, true));

    const auto saved = lips::export_session(root, destination, true);
    KD_REQUIRE(saved.is_ok());
    const fs::path backup = destination / newest.filename();
    KD_CHECK(fs::equivalent(backup, saved->folder));
    KD_CHECK(!fs::exists(backup / "other.txt"));
    KD_CHECK(!fs::exists(backup / "take-03.npz"));
    KD_CHECK(fs::exists(newest / "personal.pt"));
    KD_CHECK(!lips::export_session(root, destination, true));
    KD_CHECK(lips::delete_sessions(root));
    const auto restored = lips::import_session(root, backup);
    KD_REQUIRE(restored.is_ok());
    KD_CHECK(restored->folder == newest);
    KD_CHECK_EQ(restored->recorded, 2);
    KD_CHECK_EQ(restored->training_words, 2);
    KD_CHECK_EQ(restored->before, 1);
    KD_CHECK_EQ(restored->after, 0);
    KD_CHECK_EQ(fs::file_size(newest / "take-02.npz"), std::string("second clip").size());
    KD_CHECK(fs::exists(backup / "personal.pt"));
}

KD_TEST(lips, export_without_recordings_can_be_imported_and_used) {
    Folder folder;
    const auto root = folder.path / "app";
    const auto source = lips::Places(root).sessions / "2026-06-07-130500";
    const auto destination = folder.path / "backup";
    fs::create_directory(destination);
    put(source / "plan.json", R"({"mode":"Whisper","sentences":["One two.","Three."],"test_indices":[1]})");
    put(source / "results.json", R"({"score":{"words":1,"before":1,"after":0}})");
    put(source / "personal.pt", "PK\x03\x04 model PK\x05\x06 end");
    put(source / "take-01.npz", "face");
    put(source / "take-02.npz", "mouth");
    const auto saved = lips::export_session(root, destination, false);
    KD_REQUIRE(saved.is_ok());
    KD_CHECK_EQ(saved->recorded, 0);
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(saved->folder)) names.push_back(e.path().filename().string());
    std::sort(names.begin(), names.end());
    KD_CHECK(names == std::vector<std::string>({"personal.pt", "plan.json", "results.json"}));
    KD_CHECK(fs::exists(source / "take-01.npz"));
    const auto restored = lips::import_session(folder.path / "other", saved->folder);
    KD_REQUIRE(restored.is_ok());
    KD_CHECK_EQ(restored->recorded, 0);
    KD_CHECK_EQ(restored->training_words, 2);
    KD_CHECK(lips::personal_model(folder.path / "other") == restored->folder / "personal.pt");
}

KD_TEST(lips, export_uses_the_selected_session_even_when_a_newer_one_exists) {
    Folder folder;
    const fs::path root = folder.path / "app";
    const fs::path sessions = lips::Places(root).sessions;
    const fs::path morning = sessions / "2026-06-07-074000";
    const fs::path evening = sessions / "2026-06-07-180000";
    const fs::path open = sessions / "2026-06-08-102000";
    const fs::path destination = folder.path / "backup";
    fs::create_directory(destination);
    for (const auto& path : {morning, evening, open}) {
        put(path / "plan.json", R"({"mode":"Whisper","sentences":["One.","Two."],"test_indices":[1]})");
        if (path == open) continue;
        put(path / "personal.pt", "PK\x03\x04 model PK\x05\x06 end");
        put(path / "results.json", path == morning ? R"({"score":{"words":1,"before":1,"after":0}})"
                                                   : R"({"score":{"words":1,"before":0,"after":1}})");
        put(path / "take-01.npz", "clip");
    }
    KD_CHECK(!lips::export_session(root, destination, true, open));
    KD_CHECK(!lips::export_session(root, destination, true, sessions / "missing"));
    KD_CHECK(fs::is_empty(destination));

    const auto saved = lips::export_session(root, destination, true, morning);
    KD_REQUIRE(saved.is_ok());
    KD_CHECK(saved->folder.filename() == morning.filename());
    KD_CHECK(fs::exists(saved->folder / "take-01.npz"));
    KD_CHECK(lips::personal_model(root) == evening / "personal.pt");
    const auto restored = lips::import_session(folder.path / "other", saved->folder);
    KD_REQUIRE(restored.is_ok());
    KD_CHECK_EQ(restored->after, 0);
    KD_CHECK_EQ(restored->before, 1);
}

KD_TEST(lips, failed_exports_leave_existing_files_alone_and_remove_incomplete_copies) {
    Folder folder;
    const fs::path root = folder.path / "app";
    const fs::path source = lips::Places(root).sessions / "2026-04-07-124500";
    const fs::path destination = folder.path / "copies";
    put(destination / "keep.txt", "keep");
    put(source / "plan.json", R"({"mode":"Whisper","sentences":["one"]})");
    put(source / "results.json", R"({"score":{"words":1,"before":1,"after":0}})");
    put(source / "personal.pt", "cut off");
    KD_CHECK(!lips::export_session(root, destination, true));
    put(source / "personal.pt", "PK\x03\x04 model PK\x05\x06 end");
    fs::create_directory(source / "take-01.npz");  // a directory cannot be copied as a clip
    KD_CHECK(!lips::export_session(root, destination, true));
    for (const auto& entry : fs::directory_iterator(destination)) {
        KD_CHECK(entry.path().filename() == "keep.txt");
    }
    KD_CHECK(fs::exists(destination / "keep.txt"));
}

// ─── The helper process ─────────────────────────────────────────────────────────────────────

KD_TEST(lips, a_helper_process_answers_line_by_line_and_reports_its_exit) {
    std::mutex mu;
    std::vector<std::string> lines;
    std::atomic<int> code{-1};
    kd::ChildProcess child;
    kd::ChildProcess::Options o;
    o.image = system_program(L"cmd.exe");
    o.args = {L"/d", L"/q"};
    o.directory = o.image.parent_path();
    o.environment = {{L"KD_LIPS_TEST", L"two"}};
    o.log_name = "test";
    o.on_line = [&](std::string_view line) {
        const std::lock_guard lock(mu);
        lines.emplace_back(line);
    };
    o.on_exit = [&](uint32_t c) { code = static_cast<int>(c); };
    KD_REQUIRE(child.start(std::move(o)).ok());
    const std::string say = "echo one\r\necho %KD_LIPS_TEST%\r\nexit 7\r\n";
    KD_CHECK(child.write(say.data(), say.size()));
    for (int i = 0; i < 500 && code.load() < 0; ++i) Sleep(10);
    KD_CHECK_EQ(code.load(), 7);
    const std::lock_guard lock(mu);
    const auto said = [&](std::string_view word) {
        for (const std::string& line : lines) {
            if (line.ends_with(word)) return true;
        }
        return false;
    };
    KD_CHECK(said("one"));
    KD_CHECK(said("two"));
}

KD_TEST(lips, ending_a_helper_does_not_wait_for_it) {
    std::atomic<bool> exited{false};
    kd::ChildProcess child;
    kd::ChildProcess::Options o;
    o.image = system_program(L"cmd.exe");  // waits for input that never comes
    o.args = {L"/d", L"/q"};
    o.directory = o.image.parent_path();
    o.log_name = "test";
    o.on_exit = [&](uint32_t) { exited = true; };
    KD_REQUIRE(child.start(std::move(o)).ok());
    KD_CHECK(child.running());
    const uint64_t began = GetTickCount64();
    child.kill();
    KD_CHECK(GetTickCount64() - began < 5000);
    KD_CHECK(!child.running());
    KD_CHECK(!exited.load());
}
