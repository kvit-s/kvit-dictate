// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// Pipe protocol used by LipHelper in src/lip_reader.cpp. The camera belongs
// to Dictate. The helper receives commands and frames, never a camera ID.
#include "dictation.h"
#include "live.h"
#include "training.h"
#include "util/json.h"
#include "util/utf8.h"

#include <ATen/Parallel.h>
#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>

namespace {
using namespace lips;
using kd::json::Value;
using Clock = std::chrono::steady_clock;

Value integer(int64_t n) { return Value::number(n); }

std::string text(const Value& command, std::string_view key) {
    auto v = command.find(key);
    return v ? std::string(v->as_string()) : std::string();
}

fs::path path_of(const Value& command, std::string_view key) {
    return kd::utf8::to_utf16_or_empty(text(command, key));
}

void emit(const char* event, std::initializer_list<std::pair<const char*, Value>> fields = {}) {
    auto out = Value::object();
    out.set("event", Value::string(event));
    for (auto& [name, value] : fields) out.set(name, value);
    static std::mutex output;
    std::lock_guard lock(output);
    std::cout << kd::json::serialize(out) << std::endl;
}

void error(const std::exception& e) {
    bool memory = dynamic_cast<const std::bad_alloc*>(&e) || std::strstr(e.what(), "allocate memory");
    // Library errors may contain file contents or very long stacks.
    const char* why = typeid(e) == typeid(std::runtime_error) ? e.what() : "The lip reader could not continue.";
    emit("error", {{"text", Value::string(why)}, {"memory", Value::boolean(memory)}});
}

void tune(const fs::path& weights, const fs::path& folder) {
    auto start = Clock::now();
    auto score = train(weights, folder, [](const char* phase, int done, int total) {
        emit("progress", {{"phase", Value::string(phase)}, {"done", integer(done)}, {"total", integer(total)}});
    });
    emit("tuned", {{"score", score}, {"seconds", integer(std::chrono::duration_cast<std::chrono::seconds>(
        Clock::now() - start).count())}});
}

int contrast(const Frame& frame, int width) {
    auto mid = ((*frame.face)[48] + (*frame.face)[54]) / 2;
    cv::Rect box(int(mid.x - .65 * width), int(mid.y - .45 * width), int(1.3 * width), int(.9 * width));
    box &= cv::Rect(0, 0, frame.gray.cols, frame.gray.rows);
    if (box.empty()) return 0;
    int bins[256]{};
    for (int y = box.y; y < box.br().y; ++y) {
        auto row = frame.gray.ptr<uint8_t>(y);
        for (int x = box.x; x < box.br().x; ++x) ++bins[row[x]];
    }
    auto percentile = [&](int n) {
        for (int i = 0; i < 256; ++i) if ((n -= bins[i]) < 0) return i;
        return 255;
    };
    return percentile(box.area() * 9 / 10) - percentile(box.area() / 10);
}

class Recording {
    Clip clip_;
    Sentences crops_{1, [this](Clip clip) { clip_ = std::move(clip); }};
    int line_, seen_ = 0, visible_ = 0;
    double start_ = 0, last_ = 0, until_ = -1;

public:
    explicit Recording(int line) : line_(line) {}
    void keep(double now) { until_ = now + 0.20; }

    // Return true when the UI should advance or offer a retry.
    bool add(const Session& session, const Frame& frame) {
        auto retry = [](const char* why) {
            emit("again", {{"reason", Value::string(why)}});
            return true;
        };
        if (!seen_) start_ = frame.time;
        else if (frame.time - last_ > 0.20)
            return retry("The camera slowed down. Check the light and try again.");
        else if (frame.time <= last_) return false;
        last_ = frame.time;
        double seconds = last_ - start_;
        if (seconds > 15) return retry("That took too long. Say the line in one go.");
        ++seen_;
        visible_ += frame.face.has_value();
        crops_.record(frame);
        if (until_ < 0 || last_ < until_) return false;
        if (seconds < 1) return retry("That was very short. Say the whole line again.");
        Take take{line_, seconds, (seen_ - 1) / seconds, double(visible_) / seen_};
        if (take.fps < 23) return retry("The camera slowed down. Check the light and try again.");
        if (take.tracked < 0.95) return retry("Your face moved out of view. Try the line again.");
        crops_.finish_recording();
        if (!clip_.mouth.defined()) return retry("Could not follow your face. Try the line again.");
        if (session.finished()) throw std::runtime_error("This session is finished.");
        save_clip(numbered(session.folder, L"take", line_ + 1), clip_, {}, &take);
        emit("saved", {{"line", integer(line_)}, {"next", integer(session.next())}});
        return true;
    }
};

class Worker {
    std::unique_ptr<Tracker> tracker_;
    std::unique_ptr<Dictation> reader_;
    std::unique_ptr<Sentences> input_;
    std::optional<Session> session_;
    std::unique_ptr<Recording> recording_;
    std::deque<Frame> recent_;
    double first_ = -1, now_ = 0, view_ = -1;
    std::deque<double> times_;
    int sentence_ = 0;

    void forget() {
        first_ = view_ = -1;
        times_.clear();
        recent_.clear();
    }

    void notice(std::string_view state, const char* reason, double last) {
        if (state == "started") ++sentence_;
        std::cerr << "sentence " << sentence_ << ' ' << state << ", last_motion_ms="
                  << std::llround(1000 * last) << " still_ms=" << std::llround(1000 * (now_ - last)) << '\n';
        emit("sentence", {{"state", Value::string(std::string(state))}, {"reason", Value::string(reason)},
                          {"number", integer(sentence_)}});
    }

public:
    void command(const Value& c) {
        const auto name = text(c, "do");
        if (name == "tune") {
            tune(path_of(c, "model"), path_of(c, "folder"));
        } else if (name == "load") {
            auto start = Clock::now();
            tracker_ = std::make_unique<Tracker>(path_of(c, "face"));
            auto personal = path_of(c, "personal");
            if (!path_of(c, "model").empty()) {
                auto predict = [model = load_model(path_of(c, "model"), personal)](const Clip& clip) {
                    return model.read(clip);
                };
                reader_ = std::make_unique<Dictation>(std::move(predict), Dictation::Output{
                    [](const std::string& words) { emit("text", {{"text", Value::string(words)}}); },
                    [](int64_t id) { emit("finished", {{"id", integer(id)}}); },
                    error});
            }
            emit("ready", {{"seconds", Value::number(std::chrono::duration<double>(Clock::now() - start).count())},
                           {"personal", Value::boolean(!personal.empty())}});
        } else if (name == "open" && tracker_ && !reader_) {
            forget();
            recording_.reset();
            session_ = open_session(path_of(c, "folder"), text(c, "mode"));
            auto lines = Value::array();
            for (auto& s : session_->prompts) lines.push_back(Value::string(s));
            emit("session", {{"line", integer(session_->next())}, {"lines", lines},
                             {"finished", Value::boolean(session_->finished())}});
        } else if (session_) {
            if (name == "take") {
                int64_t line = c.has("line") ? c.find("line")->as_int(-1) : -1;
                if (line < 0 || line >= 80 || line > session_->next() || session_->finished())
                    throw std::runtime_error("Cannot record that line in this session.");
                recording_ = std::make_unique<Recording>(int(line));
                for (const auto& f : recent_) {
                    if (recording_->add(*session_, f)) {
                        recording_.reset();
                        break;
                    }
                }
            } else if (name == "keep") {
                if (recording_) recording_->keep(now_);
            } else if (name == "discard" || name == "halt") {
                recording_.reset();
                if (name == "discard") emit("again", {{"reason", Value::string("")}});
                else emit("halted");
            } else throw std::runtime_error("Unexpected recording command.");
        } else if (!reader_) {
            throw std::runtime_error("The model has not loaded.");
        } else if (name == "listen") {
            forget();
            double pause = c.has("pause") ? c.find("pause")->as_double(1) : 1;
            input_ = std::make_unique<Sentences>(pause, [this](Clip clip) { reader_->queue(std::move(clip)); },
                [this](const char* kind, const char* why, double t) { notice(kind, why, t); });
            std::cerr << "watching, pause_ms=" << std::llround(1000 * pause) << '\n';
        } else if (name == "finish") {
            if (input_) input_->finish();
            input_.reset();
            reader_->queue({}, c.has("id") ? c.find("id")->as_int() : 0);
        } else if (name == "begin") {
            sentence_ = 0;
            reader_->begin();
        } else if (name == "save") {
            reader_->save(path_of(c, "folder"), c.has("include_face") && c.find("include_face")->as_bool());
        } else if (name == "unsave") {
            reader_->discard_saved();
        } else if (name == "halt") {
            input_.reset();
            reader_->halt();
            emit("halted");
        } else throw std::runtime_error("Unexpected lip reading command.");
    }

    void picture(const std::vector<uint8_t>& data) {
        if (!input_ && !session_) return;
        if (data.size() < 20) throw std::runtime_error("Incomplete camera frame.");
        kd::webcam::Picture p{};
        std::memcpy(&p.seconds, data.data(), 8);
        std::memcpy(&p.width, data.data() + 8, 4);
        std::memcpy(&p.height, data.data() + 12, 4);
        std::memcpy(&p.stride, data.data() + 16, 4);
        if (!p.width || p.width > 1920 || !p.height || p.height > 1080 ||
            p.stride != static_cast<int>(4 * p.width) || data.size() != 20 + p.height * p.stride ||
            !std::isfinite(p.seconds)) throw std::runtime_error("Invalid camera frame.");
        p.top = data.data() + 20;
        auto frame = tracker_->track(p);
        if (first_ < 0) first_ = p.seconds;
        frame.time = now_ = p.seconds - first_;
        times_.push_back(now_);
        while (times_.size() > 1 && times_.front() <= now_ - 1) times_.pop_front();
        bool report = now_ - view_ >= .2;
        bool visible = frame.face.has_value();
        int width = report && visible ? cvRound(cv::norm((*frame.face)[54] - (*frame.face)[48])) : 0;
        int range = report && visible ? contrast(frame, width) : 0;
        if (session_) {
            recent_.push_back(std::move(frame));
            if (recent_.size() > 7) recent_.pop_front();
            if (recording_ && recording_->add(*session_, recent_.back())) {
                recording_.reset();
                recent_.clear();
            }
        } else input_->push(std::move(frame));
        if (report) {
            view_ = now_;
            double fps = times_.size() < 10 || now_ <= times_.front() ? 0 :
                         (times_.size() - 1) / (now_ - times_.front());
            emit("view", {{"face", Value::boolean(visible)}, {"mouth", integer(width)}, {"contrast", integer(range)},
                          {"fps", Value::number(fps)}, {"moving", Value::boolean(input_ && input_->moving())}});
        }
    }
};

void serve() {
    _setmode(_fileno(stdin), _O_BINARY);
    Worker server;
    std::vector<uint8_t> data;
    uint32_t size;
    while (std::cin.read(reinterpret_cast<char*>(&size), 4)) {
        int kind = std::cin.get();
        if (size > 20 + 1920 * 1080 * 4) throw std::runtime_error("Oversize camera message.");
        data.resize(size);
        if (!std::cin.read(reinterpret_cast<char*>(data.data()), size)) break;
        if (kind == 'V') server.picture(data);
        else {
            Value c;
            kd::json::Error e;
            if (kind != 'J' || !kd::json::parse_object({reinterpret_cast<char*>(data.data()), size}, c, e))
                throw std::runtime_error("Invalid lip reading command.");
            server.command(c);
        }
    }
}

}  // namespace

int wmain(int argc, wchar_t* argv[]) {
    try {
        cv::setNumThreads(1);
        at::set_num_threads(std::clamp(std::thread::hardware_concurrency() / 2, 2u, 8u));
        if (argc == 2 && std::wstring_view(argv[1]) == L"serve") serve();
        else if (argc == 4 && std::wstring_view(argv[1]) == L"train") tune(argv[2], argv[3]);
        else if (argc == 4 && std::wstring_view(argv[1]) == L"check") {
            Tracker tracker(argv[3]);
            auto model = load_model(argv[2]);
            emit("done");
        } else return 2;
        return 0;
    } catch (const std::exception& e) {
        error(e);
        return 1;
    }
}
