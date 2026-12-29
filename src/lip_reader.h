// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
// Lip reading as an input: a webcam and a helper process that reads lips, behind the same messages
// the speech translator uses.
//
// The client's session logic (session.h) speaks docs/protocol.md: hello, start, stop, cancel on
// its side, ready, final, stopped on the other. LipDialogue answers those messages in this process,
// so everything behind them (the pill, editing, Enter, Esc, the timers) is the code voice uses.
// It is not a second kvit-asrd, because that protocol has audio in it and nowhere for a picture.
//
// The microphone is not involved. The camera is open between watch() and rest(), and nothing else
// opens it. Pictures go to the helper through a pipe. Nothing is written to disk unless save() is
// called, and then only small grey crops of the mouth and the face.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "protocol.h"
#include "util/clock.h"
#include "util/result.h"
#include "webcam.h"

namespace kd::lips {

// ── What the camera sees ────────────────────────────────────────────────────────────────────

struct View {
    bool known = false;  // false until the first picture has been looked at
    bool face = false;
    int mouth_px = 0;    // the width of the mouth in the picture
    int contrast = 0;    // between dark and light around the mouth, 0 to 255
    double fps = 0;      // 0 while it is not known yet
    bool moving = false;  // the lips are in the middle of a sentence
};

enum class Advice : uint8_t { None, NoFace, Slow, Far, Dark };

// The first thing worth fixing. The limits are the ones the model was tried with: a mouth under
// 75 pixels, a contrast under 55 or fewer than 23 pictures a second cost words.
Advice advise(const View& v) noexcept;
const char* advice_text(Advice a) noexcept;  // UTF-8, "" for None

// The model writes "i will call you on friday". This makes it "I will call you on Friday."
std::string finish_sentence(std::string_view raw);

// ── The conversation, without a process or a camera ─────────────────────────────────────────

class LipDialogue {
public:
    struct Out {
        std::vector<proto::Message> to_client;
        std::vector<std::string> to_helper;  // JSON commands for worker.py
        std::string failed;                  // why the helper cannot go on, in words
    };

    explicit LipDialogue(const IClock& clock) : clock_(&clock) {}

    Out on_client(const proto::Message& m);
    // One line of the helper's output.
    Out on_helper(std::string_view line);

    // The camera opens, or closes with the last sentence still to be read.
    Out watch(uint32_t pause_ms);
    Out rest();

    [[nodiscard]] const View& view() const noexcept { return view_; }
    // Sentences seen and not yet read, counting the one the lips are in the middle of.
    [[nodiscard]] int unread() const noexcept { return unread_; }
    // Sentences thrown away because the face was out of view for too much of them.
    [[nodiscard]] int lost() const noexcept { return lost_; }

private:
    Out command(std::string json);
    void end_session();

    const IClock* clock_;
    std::string session_;
    uint64_t started_ms_ = 0;
    uint64_t utterance_ = 0;
    uint64_t seq_ = 0;
    int64_t stop_id_ = 0;  // the `finish` that ends the session, or 0
    int64_t next_id_ = 1;
    bool loaded_ = false;
    bool greeted_ = false;
    bool watching_ = false;
    int unread_ = 0;
    int lost_ = 0;
    int halting_ = 0;  // `halt`s without an answer. What arrives until then is of the old session.
    View view_;
};

// ── The helper process ──────────────────────────────────────────────────────────────────────

// worker.py with its two kinds of input. Dictation and the fine-tuning window each have one.
class LipHelper {
public:
    struct Callbacks {
        std::function<void(std::string_view line)> on_line;  // on a thread of its own
        std::function<void(uint32_t exit_code)> on_exit;     // not after stop()
    };

    LipHelper();
    ~LipHelper();

    // `root` as in lip_setup.h, `scripts` the folder with worker.py.
    Status start(const std::filesystem::path& root, const std::filesystem::path& scripts,
                 Callbacks cb);
    void stop();

    // Commands and pictures arrive in the order they were given. When the helper is behind, a
    // picture is dropped and a command waits.
    void command(std::string json);
    void picture(const webcam::Picture& p);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ── All of it together, for main.cpp ────────────────────────────────────────────────────────

class LipReader {
public:
    struct Config {
        std::filesystem::path root;
        std::filesystem::path scripts;
        std::filesystem::path personal;  // a personal.pt, or empty for the original model
        std::string camera_id;           // webcam::Device::id. Empty opens none; feed() is then the camera.
    };
    struct Callbacks {  // the ones IpcClient has. Any thread; enqueue and wake.
        std::function<void(const proto::Message&)> on_message;
        std::function<void(proto::ConnState)> on_state;
        std::function<void(const std::string& why)> on_lost;
    };
    struct Snapshot {
        webcam::State camera = webcam::State::Off;
        View view;
        int unread = 0;
        int lost = 0;
    };

    explicit LipReader(const IClock& clock);
    ~LipReader();

    // Returns at once. The model takes some seconds to load, and then `ready` arrives.
    Status start(Config config, Callbacks cb);
    void stop();
    [[nodiscard]] bool running() const;

    void send(const proto::Message& m);
    // Each dictation can use a different pause without reloading the model.
    void watch(uint32_t pause_ms);
    void rest();
    void feed(const webcam::Picture& p);  // a picture from elsewhere, for tests

    // Save the pictures of each sentence of this dictation in `folder`, as sentence-NN.npz where NN
    // is the utterance_id of its `final`. Until the next `start`, which ends it.
    void save(const std::filesystem::path& folder, bool include_face);
    // Delete them again, also one that is being written at this moment, and save no more.
    void discard_saved();

    [[nodiscard]] Snapshot snapshot() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace kd::lips
