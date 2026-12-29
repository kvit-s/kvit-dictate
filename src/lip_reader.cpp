// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// See lip_reader.h.

#define KD_LOG_MODULE "lips"

#include "lip_reader.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "child_process.h"
#include "lip_setup.h"
#include "util/json.h"
#include "util/log.h"
#include "util/utf8.h"

namespace kd::lips {
namespace {

json::Value text_value(const std::filesystem::path& p) {
    return json::Value::string(utf8::from_utf16_or_empty(p.wstring()));
}

json::Value command_named(const char* name) {
    json::Value v = json::Value::object();
    v.set("do", json::Value::string(std::string(name)));
    return v;
}

std::string string_in(const json::Value& v, const char* key) {
    const json::Value* f = v.find(key);
    std::string_view s;
    return f != nullptr && f->get_string(s) ? std::string(s) : std::string();
}

double number_in(const json::Value& v, const char* key) {
    const json::Value* f = v.find(key);
    double d = 0;
    return f != nullptr && f->get_double(d) ? d : 0;
}

bool flag_in(const json::Value& v, const char* key) {
    const json::Value* f = v.find(key);
    bool b = false;
    return f != nullptr && f->get_bool(b) && b;
}

}  // namespace

Advice advise(const View& v) noexcept {
    if (!v.known) return Advice::None;
    if (!v.face) return Advice::NoFace;
    if (v.fps != 0 && v.fps < 23) return Advice::Slow;
    if (v.mouth_px < 75) return Advice::Far;
    if (v.contrast < 55) return Advice::Dark;
    return Advice::None;
}

const char* advice_text(Advice a) noexcept {
    switch (a) {
        case Advice::None: return "";
        case Advice::NoFace: return "Your face is not in view";
        case Advice::Slow: return "The picture is slow. More light usually helps";
        case Advice::Far: return "Move a little closer to the camera";
        case Advice::Dark: return "Too dark around your mouth. Try light from the front";
    }
    return "";
}

std::string finish_sentence(std::string_view raw) {
    // Only names that are not also ordinary words: "may" and "march" stay as they are.
    static constexpr std::array<std::string_view, 17> kNames{
        "monday", "tuesday", "wednesday", "thursday", "friday", "saturday", "sunday",
        "january", "february", "april", "june", "july", "september", "october", "november",
        "december", "english"};
    std::string out;
    size_t at = 0;
    while (at < raw.size()) {
        const size_t from = raw.find_first_not_of(' ', at);
        if (from == std::string_view::npos) break;
        const size_t to = std::min(raw.find(' ', from), raw.size());
        std::string word(raw.substr(from, to - from));
        at = to;
        // "i", and "i'm", "i'll", "i've", "i'd"; "friday" and "friday's".
        const std::string_view stem = std::string_view(word).substr(0, word.find('\''));
        const bool name = stem == "i" || std::find(kNames.begin(), kNames.end(), stem) != kNames.end();
        if ((name || out.empty()) && word[0] >= 'a' && word[0] <= 'z') {
            word[0] = static_cast<char>(word[0] - 'a' + 'A');
        }
        if (!out.empty()) out.push_back(' ');
        out += word;
    }
    if (!out.empty() && std::string_view(".?!").find(out.back()) == std::string_view::npos) {
        out.push_back('.');
    }
    return out;
}

// ─── LipDialogue ────────────────────────────────────────────────────────────────────────────

LipDialogue::Out LipDialogue::command(std::string json) {
    Out out;
    out.to_helper.push_back(std::move(json));
    return out;
}

void LipDialogue::end_session() {
    session_.clear();
    stop_id_ = 0;
    unread_ = 0;
}

LipDialogue::Out LipDialogue::on_client(const proto::Message& m) {
    Out out;
    const auto ready = [&out] {
        proto::ReadyMsg r;
        r.model = "Lip reading (FLARE Large)";
        r.mode = proto::StreamingMode::PseudoStreaming;
        out.to_client.push_back(proto::Message::of(std::move(r)));
    };
    if (const auto* hello = m.get_if<proto::HelloMsg>()) {
        proto::HelloAckMsg ack;
        ack.proto = hello->proto;
        ack.server = "lip reading";
        out.to_client.push_back(proto::Message::of(std::move(ack)));
        greeted_ = true;
        if (loaded_) {
            ready();
        } else {
            proto::LoadingMsg loading;
            loading.model = "Lip reading";
            out.to_client.push_back(proto::Message::of(std::move(loading)));
        }
    } else if (const auto* start = m.get_if<proto::StartMsg>()) {
        end_session();
        session_ = start->session_id;
        started_ms_ = clock_->now_ms();
        utterance_ = seq_ = 0;
        lost_ = 0;
        out.to_helper.push_back(json::serialize(command_named("begin")));
    } else if (const auto* stop = m.get_if<proto::StopMsg>(); stop != nullptr && stop->session_id == session_) {
        // The camera has closed or is about to. `stopped` follows once everything is read.
        watching_ = false;
        stop_id_ = next_id_++;
        json::Value c = command_named("finish");
        c.set("id", json::Value::number(stop_id_));
        out.to_helper.push_back(json::serialize(c));
    } else if (const auto* cancel = m.get_if<proto::CancelMsg>(); cancel != nullptr && cancel->session_id == session_) {
        watching_ = false;
        out.to_helper.push_back(json::serialize(command_named("halt")));
        ++halting_;
        proto::StoppedMsg stopped;
        stopped.session_id = session_;
        stopped.reason = proto::to_string(proto::StopReason::Cancel);
        out.to_client.push_back(proto::Message::of(std::move(stopped)));
        end_session();
    }
    return out;
}

LipDialogue::Out LipDialogue::on_helper(std::string_view line) {
    Out out;
    json::Value v;
    json::Error e;
    if (!json::parse_object(line, v, e)) return out;
    const std::string event = string_in(v, "event");
    if (event == "halted") {
        halting_ = std::max(0, halting_ - 1);
    } else if (halting_ != 0 && (event == "sentence" || event == "text")) {
        return out;
    } else if (event == "ready") {
        loaded_ = true;
        if (!greeted_) return out;
        proto::ReadyMsg r;
        r.model = flag_in(v, "personal") ? "Lip reading (your fine-tuned model)" : "Lip reading (FLARE Large)";
        r.warm_ms = static_cast<int64_t>(number_in(v, "seconds") * 1000);
        r.mode = proto::StreamingMode::PseudoStreaming;
        out.to_client.push_back(proto::Message::of(std::move(r)));
    } else if (event == "view") {
        // One can still arrive from the pictures sent before the camera closed.
        if (!watching_) return out;
        view_ = {true, flag_in(v, "face"), static_cast<int>(number_in(v, "mouth")),
                 static_cast<int>(number_in(v, "contrast")), number_in(v, "fps"), flag_in(v, "moving")};
    } else if (event == "sentence") {
        if (session_.empty()) return out;
        const std::string state = string_in(v, "state");
        if (state == "started") ++unread_;
        if (state == "dropped") {
            unread_ = std::max(0, unread_ - 1);
            if (string_in(v, "reason") == "face") ++lost_;
        }
    } else if (event == "text") {
        if (session_.empty()) return out;
        unread_ = std::max(0, unread_ - 1);
        std::string text = finish_sentence(string_in(v, "text"));
        if (text.empty()) return out;
        proto::FinalMsg f;
        f.session_id = session_;
        f.utterance_id = ++utterance_;
        f.seq = ++seq_;
        f.text = std::move(text);
        f.audio_pos_ms = static_cast<int64_t>(clock_->now_ms() - started_ms_);
        out.to_client.push_back(proto::Message::of(std::move(f)));
    } else if (event == "finished") {
        if (session_.empty() || stop_id_ == 0 || static_cast<int64_t>(number_in(v, "id")) != stop_id_) return out;
        proto::StoppedMsg stopped;
        stopped.session_id = session_;
        stopped.reason = proto::to_string(proto::StopReason::Stop);
        out.to_client.push_back(proto::Message::of(std::move(stopped)));
        end_session();
    } else if (event == "error") {
        out.failed = flag_in(v, "memory")
                         ? "Lip reading needs about 3 GB of free memory. Close something and try again."
                         : "Lip reading stopped (" + string_in(v, "text") + ").";
    }
    return out;
}

LipDialogue::Out LipDialogue::watch(uint32_t pause_ms) {
    watching_ = true;
    view_ = {};
    json::Value c = command_named("listen");
    c.set("pause", json::Value::number(pause_ms / 1000.0));
    return command(json::serialize(c));
}

LipDialogue::Out LipDialogue::rest() {
    if (!watching_) return {};
    watching_ = false;
    view_ = {};
    json::Value c = command_named("finish");
    c.set("id", json::Value::number(int64_t{0}));
    return command(json::serialize(c));
}

// ─── LipHelper ──────────────────────────────────────────────────────────────────────────────

struct LipHelper::Impl {
    using Bytes = std::vector<uint8_t>;
    static constexpr size_t kPicturesWaiting = 3;

    ChildProcess child;
    std::mutex mu;
    std::condition_variable wake;
    std::deque<Bytes> queue;
    std::vector<Bytes> spare;  // pictures are megabytes, so their memory is used again
    size_t pictures = 0;
    uint64_t dropped = 0;
    bool ending = false;
    std::thread writer;

    static Bytes message(char kind, size_t payload, Bytes&& reuse = {}) {
        Bytes b = std::move(reuse);
        b.resize(5 + payload);
        const uint32_t size = static_cast<uint32_t>(payload);
        std::memcpy(b.data(), &size, 4);
        b[4] = static_cast<uint8_t>(kind);
        return b;
    }

    void write_all() {
        for (;;) {
            Bytes next;
            {
                std::unique_lock lock(mu);
                wake.wait(lock, [this] { return ending || !queue.empty(); });
                if (ending) return;
                next = std::move(queue.front());
                queue.pop_front();
            }
            const bool sent = child.write(next.data(), next.size());
            std::lock_guard lock(mu);
            if (next[4] == 'V') {
                --pictures;
                spare.push_back(std::move(next));
            }
            if (!sent) return;  // it has exited, and on_exit says so
        }
    }
};

LipHelper::LipHelper() : impl_(std::make_unique<Impl>()) {}
LipHelper::~LipHelper() { stop(); }

Status LipHelper::start(const std::filesystem::path& root, const std::filesystem::path& scripts,
                        Callbacks cb) {
    stop();
    const Places at(root);
    ChildProcess::Options o;
    o.image = at.python;
    o.args = {L"-I", L"-B", (scripts / L"worker.py").wstring(), L"serve"};
    o.directory = at.python.parent_path();
    o.environment = {{L"KVIT_VC_RUNTIME", vc_runtime_dir().wstring()}};
    o.log_name = "lips";
    o.full_speed = true;
    o.on_line = std::move(cb.on_line);
    o.on_exit = std::move(cb.on_exit);
    if (const Status st = impl_->child.start(std::move(o)); !st.ok()) return st;
    impl_->ending = false;
    impl_->writer = std::thread([this] { impl_->write_all(); });
    return Status::success();
}

void LipHelper::stop() {
    {
        std::lock_guard lock(impl_->mu);
        impl_->ending = true;
    }
    impl_->wake.notify_all();
    impl_->child.kill();  // first, because the writer may be waiting for it to read
    if (impl_->writer.joinable()) impl_->writer.join();
    if (impl_->dropped != 0) {
        KD_LOG_INFO("%llu pictures were dropped because the reading was behind",
                    static_cast<unsigned long long>(impl_->dropped));
    }
    impl_->queue.clear();
    impl_->spare.clear();
    impl_->pictures = 0;
    impl_->dropped = 0;
}

void LipHelper::command(std::string json) {
    Impl::Bytes b = Impl::message('J', json.size());
    std::memcpy(b.data() + 5, json.data(), json.size());
    std::lock_guard lock(impl_->mu);
    impl_->queue.push_back(std::move(b));
    impl_->wake.notify_all();
}

void LipHelper::picture(const webcam::Picture& p) {
    constexpr size_t kHeader = 8 + 3 * 4;
    const uint32_t row = p.width * 4;
    Impl::Bytes reuse;
    {
        std::lock_guard lock(impl_->mu);
        if (impl_->pictures >= Impl::kPicturesWaiting) {
            ++impl_->dropped;
            return;
        }
        ++impl_->pictures;
        if (!impl_->spare.empty()) {
            reuse = std::move(impl_->spare.back());
            impl_->spare.pop_back();
        }
    }
    Impl::Bytes b = Impl::message('V', kHeader + size_t{row} * p.height, std::move(reuse));
    uint8_t* to = b.data() + 5;
    std::memcpy(to, &p.seconds, 8);
    const uint32_t numbers[3] = {p.width, p.height, row};
    std::memcpy(to + 8, numbers, sizeof numbers);
    to += kHeader;
    for (uint32_t y = 0; y < p.height; ++y) {
        std::memcpy(to + size_t{row} * y, p.top + static_cast<ptrdiff_t>(p.stride) * y, row);
    }
    std::lock_guard lock(impl_->mu);
    impl_->queue.push_back(std::move(b));
    impl_->wake.notify_all();
}

// ─── LipReader ──────────────────────────────────────────────────────────────────────────────

struct LipReader::Impl {
    explicit Impl(const IClock& c) : clock(c), dialogue(c) {}

    const IClock& clock;
    Config config;
    Callbacks cb;
    mutable std::mutex mu;  // the dialogue. Never held during a callback.
    LipDialogue dialogue;
    LipHelper helper;
    webcam::Viewer camera;
    std::atomic<bool> running{false};

    void act(LipDialogue::Out out) {
        for (std::string& c : out.to_helper) helper.command(std::move(c));
        for (const proto::Message& m : out.to_client) {
            if (cb.on_message) cb.on_message(m);
        }
        if (!out.failed.empty()) lost(out.failed);
    }

    // Once per start: an error is usually followed by an exit.
    void lost(const std::string& why) {
        if (!running.exchange(false)) return;
        KD_LOG_ERROR("%s", why.c_str());
        if (cb.on_lost) cb.on_lost(why);
    }
};

LipReader::LipReader(const IClock& clock) : impl_(std::make_unique<Impl>(clock)) {}
LipReader::~LipReader() { stop(); }

bool LipReader::running() const { return impl_->running.load(); }

Status LipReader::start(Config config, Callbacks cb) {
    stop();
    Impl& im = *impl_;
    im.config = std::move(config);
    im.cb = std::move(cb);
    if (!installed(im.config.root)) {
        return Status{StatusCode::NotFound, "Lip reading is not downloaded yet. Open Settings and press Download."};
    }
    im.running.store(true);
    LipHelper::Callbacks hcb;
    hcb.on_line = [&im](std::string_view line) {
        LipDialogue::Out out;
        {
            std::lock_guard lock(im.mu);
            out = im.dialogue.on_helper(line);
        }
        im.act(std::move(out));
    };
    hcb.on_exit = [&im](uint32_t code) {
        im.lost("Lip reading stopped unexpectedly (code " + std::to_string(code) + ").");
    };
    if (const Status st = im.helper.start(im.config.root, im.config.scripts, std::move(hcb)); !st.ok()) {
        im.running.store(false);
        return st;
    }
    const Places at(im.config.root);
    json::Value load = command_named("load");
    load.set("face", text_value(at.face));
    load.set("model", text_value(at.model));
    load.set("personal", text_value(im.config.personal));
    im.helper.command(json::serialize(load));
    // There is no address to reach and no peer to check, so the first thing the client's session
    // logic sees is the moment to say hello.
    if (im.cb.on_state) im.cb.on_state(proto::ConnState::Handshake);
    return Status::success();
}

void LipReader::stop() {
    Impl& im = *impl_;
    im.running.store(false);
    im.camera.wait();
    im.helper.stop();
    std::lock_guard lock(im.mu);
    im.dialogue = LipDialogue(im.clock);
}

void LipReader::send(const proto::Message& m) {
    LipDialogue::Out out;
    {
        std::lock_guard lock(impl_->mu);
        out = impl_->dialogue.on_client(m);
    }
    impl_->act(std::move(out));
}

void LipReader::watch(uint32_t pause_ms) {
    if (!running()) return;
    LipDialogue::Out out;
    {
        std::lock_guard lock(impl_->mu);
        out = impl_->dialogue.watch(pause_ms);
    }
    impl_->act(std::move(out));
    impl_->camera.start(impl_->config.camera_id,
                        [this](const webcam::Picture& p) { impl_->helper.picture(p); });
}

void LipReader::rest() {
    impl_->camera.stop();
    LipDialogue::Out out;
    {
        std::lock_guard lock(impl_->mu);
        out = impl_->dialogue.rest();
    }
    impl_->act(std::move(out));
}

void LipReader::feed(const webcam::Picture& p) { impl_->helper.picture(p); }

void LipReader::save(const std::filesystem::path& folder, bool include_face) {
    if (!running()) return;
    json::Value c = command_named("save");
    c.set("folder", text_value(folder));
    c.set("include_face", json::Value::boolean(include_face));
    impl_->helper.command(json::serialize(c));
}

void LipReader::discard_saved() {
    if (running()) impl_->helper.command(json::serialize(command_named("unsave")));
}

LipReader::Snapshot LipReader::snapshot() const {
    Snapshot s;
    s.camera = impl_->camera.state();
    std::lock_guard lock(impl_->mu);
    s.view = impl_->dialogue.view();
    s.unread = impl_->dialogue.unread();
    s.lost = impl_->dialogue.lost();
    return s;
}

}  // namespace kd::lips
