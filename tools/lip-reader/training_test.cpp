// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "training.h"
#include "dictation.h"
#include "files.h"

#include <ATen/ops/full.h>

#include <chrono>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>

namespace {
using namespace lips;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template<class F>
void rejects(F work) {
    try {
        work();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("Invalid session accepted.");
}

struct Folder {
    fs::path path = fs::temp_directory_path() / (L"dictate-\u03bb-" + std::to_wstring(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    Folder() { check(fs::create_directory(path), "Cannot make the test folder."); }
    ~Folder() { std::error_code ec; fs::remove_all(path, ec); }
};

void saved_clips() {
    Folder dir;
    auto file = numbered(dir.path, L"sentence", 2);
    auto image = at::full({25, 96, 96}, 127, at::kByte);
    save_clip(file, {image, {}}, "move the meeting");
    Clip clip = read_clip(file);
    check(clip.mouth.equal(image) && !clip.face.defined(), "Lips only included face images.");
    rejects([&] { read_clip(file, 1); });
    rejects([&] {
        write_archive(file, [](auto& add) {
            add("unused", "x", 1);
            throw std::runtime_error("Interrupted");
        });
    });
    check(read_clip(file).mouth.equal(image) && !fs::exists(dir.path / "sentence-02.tmp"),
          "Interrupted save damaged the original.");
}

void dictation() {
    using namespace std::chrono_literals;
    Folder dir;
    auto frames = at::full({25, 96, 96}, 42, at::kByte);
    Clip clip{frames, frames};
    auto first = numbered(dir.path, L"sentence", 1);
    auto second = numbered(dir.path, L"sentence", 2);
    std::vector<std::string> words;
    std::promise<void> started, release;
    auto unblock = release.get_future();
    std::promise<int64_t> finished;
    int called = 0;
    auto predict = [&](const Clip&) -> std::string {
        switch (++called) {
            case 1: return "first";
            case 2: return "";
            case 3: return "second";
            case 4:
                started.set_value();
                unblock.wait_for(10s);
                return "cancelled";
            default: return "new";
        }
    };
    Dictation reader(predict, {
        [&](const auto& text) { words.push_back(text); },
        [&](int64_t id) { finished.set_value(id); },
        [&](const std::exception&) { finished.set_exception(std::current_exception()); }
    });
    auto flush = [&] {
        auto end = finished.get_future();
        reader.queue({}, 123);
        check(end.wait_for(10s) == std::future_status::ready && end.get() == 123, "Lost finish.");
        finished = {};
    };
    reader.begin();
    reader.queue(clip);
    flush();
    check(!fs::exists(first), "Saved without permission.");
    reader.save(dir.path, false);
    reader.queue(clip);
    reader.queue(clip);
    flush();
    check(!fs::exists(first) && !read_clip(second).face.defined(), "Wrong numbering or face saved.");
    check(words == std::vector<std::string>{"first", "", "second"}, "Prediction order changed.");
    reader.discard_saved();
    check(fs::is_empty(dir.path), "Discard left a file.");
    reader.queue(clip);
    reader.queue(clip);
    check(started.get_future().wait_for(10s) == std::future_status::ready, "Prediction did not start.");
    reader.halt();
    reader.begin();
    reader.save(dir.path, true);
    reader.queue(clip);
    release.set_value();
    flush();
    check(words.size() == 4 && words.back() == "new" && read_clip(first).face.defined() &&
          !fs::exists(second), "Cancelled text or images reached another dictation.");
    reader.begin();
    reader.save(dir.path / "missing", true);
    reader.queue(clip);
    flush();
    check(words.size() == 5, "A failed save stopped the preview.");
}

void guided() {
    Folder dir;
    rejects([&] { open_session(dir.path, "unknown"); });
    auto session = open_session(dir.path, "Whisper");
    check(session.prompts.size() == 80 && session.next() == 0, "Bad initial plan.");
    auto file = numbered(dir.path, L"take", 1);
    auto mouth = at::full({30, 96, 96}, 42, at::kByte);
    auto face = at::full({30, 96, 96}, 172, at::kByte);
    Take take{0, 1.2, 25, 1};
    save_clip(file, {mouth, face}, {}, &take);
    auto clip = read_clip(file, 0);
    check(clip.face.equal(face) && clip.mouth.equal(mouth), "Could not read the take.");
    rejects([&] { read_clip(file, 1); });
    rejects([&] { open_session(dir.path, "Read aloud"); });
    check(open_session(dir.path, "Whisper").next() == 1, "Did not resume at the next line.");
    bool started = false;
    rejects([&] { train({}, dir.path, [&](auto, int, int) { started = true; }); });
    check(!started, "Training started before all the lines were recorded.");
    std::vector<std::string> before, after;
    for (int i = 3; i < 80; i += 4) after.push_back(session.prompts[i]);
    before = after;
    before[0] += " later";
    before[1] = before[1].substr(before[1].find(' ') + 1);
    before[2].replace(0, before[2].find(' '), "unexpected");
    auto result = report(session, before, after);
    auto& score = *result.find("score");
    check(score.find("before")->as_int() == 3 && score.find("after")->as_int() == 0 &&
          score.find("exact_before")->as_int() == 17 && score.find("exact_after")->as_int() == 20,
          "Wrong edit counts.");
    check(result.find("sentences")->at(19)->find("number")->as_int() == 80,
          "Wrong test split.");
    std::ofstream(dir.path / "results.json") << kd::json::serialize(result);
    check(session.finished(), "Missing results.");
    auto saved = train({}, dir.path, [&](auto, int, int) { started = true; });
    check(!started && saved.find("before")->as_int() == 3, "Re-trained a completed session.");
}

}  // namespace

int main() {
    try {
        saved_clips();
        dictation();
        guided();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
