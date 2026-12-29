// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// The dictation corpus — see corpus.h for what it is for and why it is session-scoped.

#define KD_LOG_MODULE "corpus"

#include "corpus.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <mutex>
#include <numeric>
#include <thread>
#include <vector>

#include <windows.h>

#include "util/log.h"
#include "util/utf8.h"
#include "protocol.h"
#include "util/wav.h"

namespace kd {
namespace {

constexpr uint32_t kSampleRate = 16000;
constexpr uint16_t kChannels = 1;

std::string stamp_now() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

std::string iso_now() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

// The recording directory may also contain unrelated files. Never follow a junction or
// prune a folder we cannot identify. Sessions contain only files, never subdirectories.
bool ordinary_path(const std::filesystem::path& path) {
    const DWORD flags = GetFileAttributesW(path.c_str());
    return flags != INVALID_FILE_ATTRIBUTES && !(flags & FILE_ATTRIBUTE_REPARSE_POINT);
}

// The pictures of a lip reading dictation: sentence-NN.npz, or .tmp while the helper writes one.
bool lip_picture(std::wstring_view name) {
    if (!name.starts_with(L"sentence-") || (!name.ends_with(L".npz") && !name.ends_with(L".tmp"))) return false;
    name.remove_suffix(4);
    return name.size() > 9 && name.find_first_not_of(L"0123456789", 9) == name.npos;
}

// False when one of them is still there, usually because the helper has it open.
bool remove_lip_pictures(const std::filesystem::path& dir) {
    std::error_code ec;
    std::vector<std::filesystem::path> pictures;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (lip_picture(it->path().filename().wstring())) pictures.push_back(it->path());
    }
    bool all = !ec;
    for (const auto& path : pictures) {
        std::filesystem::remove(path, ec);
        if (ec) all = false;
    }
    return all;
}

bool recording_file(std::wstring_view name) {
    if (name == L"audio.wav" || name == L"events.jsonl" || name == L"labels.json" ||
        lip_picture(name)) return true;
    if (!name.ends_with(L".csv") && !name.ends_with(L".mp4")) return false;
    name.remove_suffix(4);
    if (name == L"video") return true;
    return name.starts_with(L"video-") && name.size() > 6 &&
           name.find_first_not_of(L"0123456789", 6) == name.npos;
}

bool session_files(const std::filesystem::path& dir, uint64_t& size,
                   std::vector<std::filesystem::path>* files = nullptr) {
    namespace fs = std::filesystem;
    const auto name = dir.filename().wstring();
    if (name.size() <= 16 || name[8] != L'-' || name[15] != L'-' ||
        name.find_first_not_of(L"0123456789") != 8 ||
        name.find_first_not_of(L"0123456789", 9) != 15 || !ordinary_path(dir)) return false;
    bool audio = false;
    bool events = false;
    size = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& path = it->path();
        const auto leaf = path.filename().wstring();
        if (!recording_file(leaf) || !ordinary_path(path) || !it->is_regular_file(ec) || ec)
            return false;
        size += it->file_size(ec);
        if (ec) return false;
        audio |= leaf == L"audio.wav";
        events |= leaf == L"events.jsonl";
        if (files) files->push_back(path);
    }
    if (ec || !events) return false;
    std::ifstream input(dir / "events.jsonl");
    std::array<char, 8192> line{};
    json::Value first;
    json::Error error;
    if (!input.getline(line.data(), static_cast<std::streamsize>(line.size())) ||
        !json::parse_object(line.data(), first, error)) return false;
    const auto* type = first.find("t");
    if (!type || type->as_string() != "start") return false;
    // A lip reading dictation has no sound, and it has no pictures either when Esc deleted them.
    const auto* kind = first.find("input");
    if (kind && kind->as_string() == "lips") return !audio;
    return audio && first.find("sample_rate") && first.find("channels");
}

}  // namespace

// ─── Pruning ────────────────────────────────────────────────────────────────────────────────

std::vector<size_t> corpus_prune_set(const std::vector<uint64_t>& sizes,
                                     const std::vector<uint32_t>& ages, uint64_t max_bytes,
                                     uint32_t max_age_days) {
    std::vector<size_t> doomed;
    const size_t n = std::min(sizes.size(), ages.size());

    // Age first, because it is absolute: a session past the age bound goes whatever the store
    // weighs. Zero disables, rather than meaning "everything is too old" — the reading that
    // cannot wipe a corpus because of a zero in a config file.
    std::vector<bool> gone(n, false);
    if (max_age_days != 0) {
        for (size_t i = 0; i < n; ++i) {
            if (ages[i] > max_age_days) {
                gone[i] = true;
                doomed.push_back(i);
            }
        }
    }

    if (max_bytes == 0) return doomed;

    uint64_t total = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!gone[i]) total += sizes[i];
    }
    if (total <= max_bytes) return doomed;

    // Oldest-first, which is the order the caller hands them in — `ages` is only day-granular, so
    // the caller's ordering is what breaks ties, not this sort.
    std::vector<size_t> by_age(n);
    std::iota(by_age.begin(), by_age.end(), size_t{0});
    std::stable_sort(by_age.begin(), by_age.end(),
                     [&ages](size_t a, size_t b) { return ages[a] > ages[b]; });

    // Exactly one entry is protected: the newest. A corpus that deleted the session being
    // recorded to make room for it would lose the run in progress, and being briefly over the
    // bound is the better failure.
    //
    // **The newest, not everything sharing the newest age.** Ages are in whole days, so on a busy
    // day every session is age 0; a rule that spared them all would spare the entire store and
    // the byte bound would never bind again until midnight.
    const size_t protect = by_age.back();

    for (size_t idx : by_age) {
        if (total <= max_bytes) break;
        if (gone[idx] || idx == protect) continue;
        gone[idx] = true;
        doomed.push_back(idx);
        total -= sizes[idx];
    }
    return doomed;
}

// ─── The session ────────────────────────────────────────────────────────────────────────────

struct Corpus::Impl {
    std::FILE* wav = nullptr;
    std::ofstream events;
    std::filesystem::path dir;
    std::mutex wav_mutex;
    std::atomic<uint64_t> samples{0};
    webcam::Recorder camera;
    std::string camera_id;
    unsigned video_part = 0;
    uint64_t frequency = 0;
    bool closed = true;
    bool lips = false;  // pictures of lips instead of sound
    std::chrono::steady_clock::time_point began;

    // Where in the session it is now. The sound says so where there is some: a wall clock cannot be
    // lined up with a WAV.
    [[nodiscard]] int64_t position_ms() const {
        if (!lips) return static_cast<int64_t>(samples.load() * 1000u / kSampleRate);
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - began).count();
    }
};

Corpus::Corpus() : impl_(std::make_unique<Impl>()) {}

Corpus::~Corpus() {
    if (impl_ && !impl_->closed) close("destructor", json::Value::object());
}

bool Corpus::active() const noexcept {
    return impl_ && !impl_->closed && (impl_->lips || impl_->wav != nullptr);
}

const std::filesystem::path& Corpus::session_dir() const noexcept { return impl_->dir; }

uint64_t Corpus::audio_ms() const noexcept {
    return impl_->samples * 1000u / kSampleRate;
}

namespace {

// Prune the store to `cfg`'s bounds. Every failure here is logged and swallowed: a corpus that
// could not be tidied must not stop the session it was about to record.
void prune_store(const std::filesystem::path& root, const CorpusConfig& cfg) {
    std::error_code ec;
    if (!ordinary_path(root)) return;

    struct Entry {
        std::filesystem::path path;
        uint64_t size;
        uint32_t age_days;
        std::filesystem::file_time_type written;
    };
    std::vector<Entry> entries;
    const auto now = std::filesystem::file_time_type::clock::now();
    for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& e = *it;
        uint64_t bytes = 0;
        if (!e.is_directory(ec) || !session_files(e.path(), bytes)) continue;
        const auto wt = std::filesystem::last_write_time(e.path(), ec);
        if (ec) continue;
        const auto age = std::chrono::duration_cast<std::chrono::hours>(now - wt).count() / 24;
        entries.push_back({e.path(), bytes, static_cast<uint32_t>(age < 0 ? 0 : age), wt});
    }
    if (ec) return;
    if (entries.empty()) return;

    // By the real timestamp, not by `age_days`: the bound is in days but the *ordering* has to be
    // finer than a day or a busy day's sessions are pruned in whatever order the directory
    // happened to be walked in.
    std::stable_sort(entries.begin(), entries.end(),
                     [](const Entry& a, const Entry& b) { return a.written < b.written; });

    std::vector<uint64_t> sizes;
    std::vector<uint32_t> ages;
    sizes.reserve(entries.size());
    ages.reserve(entries.size());
    for (const Entry& e : entries) {
        sizes.push_back(e.size);
        ages.push_back(e.age_days);
    }

    for (size_t idx : corpus_prune_set(sizes, ages, cfg.max_bytes, cfg.max_age_days)) {
        // Recheck before deleting. Never recurse, even if other files appeared since the scan.
        std::vector<std::filesystem::path> files;
        uint64_t bytes = 0;
        const auto& dir = entries[idx].path;
        if (!session_files(dir, bytes, &files) || bytes != entries[idx].size) continue;
        for (const auto& file : files) {
            if (!ordinary_path(dir) || !std::filesystem::remove(file, ec)) break;
        }
        if (!ec && ordinary_path(dir)) std::filesystem::remove(dir, ec);
        if (ec) KD_LOG_WARN("could not prune a recording (%d)", ec.value());
    }
}

}  // namespace

Status Corpus::make_session(const CorpusConfig& cfg, std::string_view session_id) {
    if (!proto::is_valid_session_id(session_id))
        return Status{StatusCode::InvalidArgument, "invalid recording session ID"};

    std::filesystem::path root = cfg.dir;
    if (root.empty()) return Status{StatusCode::InvalidArgument, "corpus directory is not set"};

    // Bounded *before* the write, so the bound is a bound rather than a high-water mark.
    prune_store(root, cfg);

    const std::filesystem::path dir = root / (stamp_now() + "-" + std::string(session_id));
    std::error_code ec;
    if (!std::filesystem::create_directories(dir, ec)) {
        if (!ec) return Status{StatusCode::Unavailable, "session folder already exists"};
        return Status{StatusCode::Unavailable,
                      "could not create " + utf8::from_utf16_or_empty(dir.native()) + ": " + ec.message()};
    }
    impl_->dir = dir;
    return Status::success();
}

Status Corpus::open_lips(const CorpusConfig& cfg, std::string_view session_id,
                         const json::Value& header) {
    if (!impl_->closed) close("superseded", json::Value::object());
    impl_->camera.wait();
    if (!cfg.saves_lips()) return Status::success();
    if (const Status st = make_session(cfg, session_id); !st.ok()) return st;
    impl_->events.open(impl_->dir / "events.jsonl", std::ios::binary | std::ios::trunc);
    if (!impl_->events) return Status{StatusCode::Unavailable, "could not open events.jsonl"};

    impl_->video_part = 0;
    {
        std::lock_guard lock(impl_->wav_mutex);
        impl_->camera_id.clear();  // the webcam is busy with the lips
        impl_->lips = true;
        impl_->began = std::chrono::steady_clock::now();
        impl_->closed = false;
    }
    json::Value start = header;
    start.set("input", json::Value::string(std::string("lips")));
    event("start", std::move(start));
    KD_LOG_INFO("recording this lip reading session to %s", utf8::from_utf16_or_empty(impl_->dir.native()).c_str());
    return Status::success();
}

Status Corpus::open(const CorpusConfig& cfg, std::string_view session_id,
                    const json::Value& header, std::string_view lip_camera_id) {
    if (!impl_->closed) close("superseded", json::Value::object());
    impl_->camera.wait();
    impl_->samples = 0;

    if (!cfg.enabled) return Status::success();
    if (const Status st = make_session(cfg, session_id); !st.ok()) return st;
    const std::filesystem::path& dir = impl_->dir;

    const std::filesystem::path wav_path = dir / "audio.wav";
    std::FILE* f = nullptr;
    if (_wfopen_s(&f, wav_path.wstring().c_str(), L"wb+") != 0 || f == nullptr) {
        return Status{StatusCode::Unavailable, "could not open " + utf8::from_utf16_or_empty(wav_path.native())};
    }
    const auto h = wav::header(kSampleRate, kChannels, 0);
    if (std::fwrite(h.data(), 1, h.size(), f) != h.size()) {
        std::fclose(f);
        return Status{StatusCode::Unavailable, "could not write the WAV header"};
    }
    std::fflush(f);

    impl_->events.open(dir / "events.jsonl", std::ios::binary | std::ios::trunc);
    if (!impl_->events) {
        std::fclose(f);
        return Status{StatusCode::Unavailable, "could not open events.jsonl"};
    }

    impl_->video_part = 0;
    {
        std::lock_guard lock(impl_->wav_mutex);
        impl_->lips = false;
        impl_->camera_id = cfg.video ? lip_camera_id : std::string_view{};
        impl_->camera.audio.reset();
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        impl_->frequency = static_cast<uint64_t>(frequency.QuadPart);
        impl_->wav = f;
        impl_->closed = false;
    }

    json::Value start = header;
    start.set("webcam_requested", json::Value::boolean(!impl_->camera_id.empty()));
    start.set("sample_rate", json::Value::number(static_cast<int64_t>(kSampleRate)));
    start.set("channels", json::Value::number(static_cast<int64_t>(kChannels)));
    event("start", std::move(start));

    KD_LOG_INFO("recording this session to %s", utf8::from_utf16_or_empty(dir.native()).c_str());
    return Status::success();
}

void Corpus::append_audio(const int16_t* samples, size_t count, uint64_t qpc_first_sample) {
    std::lock_guard lock(impl_->wav_mutex);
    if (!active() || impl_->wav == nullptr || samples == nullptr || count == 0) return;
    if (!impl_->camera_id.empty()) {
        impl_->camera.audio.mark(qpc_first_sample, impl_->frequency, impl_->samples.load());
    }
    const size_t wrote = std::fwrite(samples, sizeof(int16_t), count, impl_->wav);
    impl_->samples += wrote;
    if (wrote != count) {
        KD_LOG_WARN("the corpus recording is short by %zu samples; the disk may be full",
                    count - wrote);
    }
}

namespace {
std::filesystem::path video_path(const std::filesystem::path& dir, unsigned part) {
    return dir / (part == 1 ? "video.mp4" : "video-" + std::to_string(part) + ".mp4");
}
}  // namespace

void Corpus::start_video() {
    if (!active() || impl_->camera_id.empty()) return;
    if (impl_->video_part) impl_->camera.audio.reset();
    const auto path = video_path(impl_->dir, ++impl_->video_part);
    impl_->camera.start(path, impl_->camera_id);
}

void Corpus::stop_video() { impl_->camera.stop(); }

webcam::State Corpus::video_state() const noexcept { return impl_->camera.state(); }

void Corpus::discard_video() {
    if (!active()) return;
    if (impl_->lips) {
        // The helper deletes one it is still writing (LipReader::discard_saved).
        (void)remove_lip_pictures(impl_->dir);
        return;
    }
    impl_->camera.wait();
    for (unsigned i = 1; i <= impl_->video_part; ++i) {
        auto path = video_path(impl_->dir, i);
        for (const auto* ext : {L".mp4", L".csv"}) {
            std::error_code error;
            std::filesystem::remove(path.replace_extension(ext), error);
            if (error) KD_LOG_WARN("could not remove cancelled webcam recording (%d)", error.value());
        }
    }
}

void Corpus::event(std::string_view type, json::Value body) {
    if (impl_->closed || !impl_->events) return;
    body.set("t", json::Value::string(std::string(type)));
    // Every event indexes the recording by the same clock the recording is on, which is what
    // makes the pair replayable: the audio offset, not the wall clock, because a wall clock
    // cannot be lined up with a WAV.
    body.set("ms", json::Value::number(impl_->position_ms()));
    body.set("wall", json::Value::string(iso_now()));
    impl_->events << json::serialize(body) << "\n";
    impl_->events.flush();
}

namespace {
void write_sizes(std::FILE* file, uint64_t samples) {
    const uint64_t data_bytes = samples * sizeof(int16_t);
    unsigned char buf[4];
    std::fflush(file);
    const long here = std::ftell(file);

    wav::put_u32_le(buf, static_cast<uint32_t>(wav::kHeaderBytes - 8 + data_bytes));
    std::fseek(file, wav::kRiffSizeOffset, SEEK_SET);
    std::fwrite(buf, 1, 4, file);

    wav::put_u32_le(buf, static_cast<uint32_t>(data_bytes));
    std::fseek(file, wav::kDataSizeOffset, SEEK_SET);
    std::fwrite(buf, 1, 4, file);

    std::fseek(file, here, SEEK_SET);
    std::fflush(file);
}
}  // namespace

void Corpus::flush_sizes() {
    std::lock_guard lock(impl_->wav_mutex);
    if (active() && impl_->wav != nullptr) write_sizes(impl_->wav, impl_->samples.load());
}

bool Corpus::discard() {
    if (!active()) return true;
    stop_video();
    impl_->camera.wait();
    close("skipped by the user", json::Value::object());
    bool ok = true;
    const auto erase = [&](const std::filesystem::path& file) {
        std::error_code ec;
        if (!ordinary_path(impl_->dir)) {
            ok = false;
            return;
        }
        std::filesystem::remove(file, ec);
        if (ec) ok = false;
    };
    for (unsigned i = 1; i <= impl_->video_part; ++i) {
        auto file = video_path(impl_->dir, i);
        erase(file);
        erase(file.replace_extension(L".csv"));
    }
    if (impl_->lips) {
        // The helper may be writing or deleting the last one itself (LipReader::discard_saved).
        bool gone = false;
        for (int i = 0; !gone && i < 6; ++i) {
            if (i > 0) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (!ordinary_path(impl_->dir)) break;
            gone = remove_lip_pictures(impl_->dir);
        }
        if (!gone) ok = false;
    } else {
        erase(impl_->dir / "audio.wav");
    }
    erase(impl_->dir / "events.jsonl");
    // Never recurse into this folder. Someone else may have added files.
    std::error_code ec;
    if (ok && ordinary_path(impl_->dir)) std::filesystem::remove(impl_->dir, ec);
    return ok;
}

void Corpus::close(std::string_view reason, const json::Value& tail) {
    if (impl_->closed) return;
    stop_video();
    std::lock_guard lock(impl_->wav_mutex);

    json::Value end = tail;
    end.set("reason", json::Value::string(std::string(reason)));
    end.set(impl_->lips ? "length_ms" : "audio_ms", json::Value::number(impl_->position_ms()));
    event("end", std::move(end));

    if (impl_->wav != nullptr) {
        write_sizes(impl_->wav, impl_->samples.load());
        std::fclose(impl_->wav);
        impl_->wav = nullptr;
    }
    impl_->events.close();
    impl_->closed = true;
    KD_LOG_INFO("recorded %lld ms of %s to %s", static_cast<long long>(impl_->position_ms()),
                impl_->lips ? "lip reading" : "audio", utf8::from_utf16_or_empty(impl_->dir.native()).c_str());
}

}  // namespace kd
