// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace kd::webcam {

struct Device {
    std::string id;
    std::wstring name;
};

// Enumeration reads device names and symbolic links without opening a camera.
std::vector<Device> devices();

enum class State { Off, Starting, Recording, Stopping, Failed };

// Camera timestamps use performance-counter time in 100 ns units. Every 16 kHz
// WAV sample spans exactly 625 such units. Refresh the mapping on each audio
// packet so that editing pauses and microphone discontinuities are excluded.
class AudioClock {
public:
    void reset() { origin_ = 0; }
    void mark(uint64_t qpc, uint64_t frequency, uint64_t wav_sample);
    [[nodiscard]] int64_t sample_at(int64_t time_100ns) const;

private:
    std::atomic<int64_t> origin_{0};
};

// The UI thread starts and stops capture. Only the worker touches the camera
// and encoder. Stopping signals the worker even if the camera never sends a frame.
class Recorder {
public:
    AudioClock audio;
    void start(const std::filesystem::path& path, const std::string& id, bool prefer_1080p);
    void stop();
    void wait();
    [[nodiscard]] State state() const { return state_.load(); }

private:
    std::atomic<State> state_{State::Off};
    std::jthread worker_;
};

// One uncompressed camera picture: `width` x `height` pixels of 4 bytes, blue first.
struct Picture {
    double seconds;       // on the performance counter, so it goes on across two openings
    uint32_t width;
    uint32_t height;
    int32_t stride;       // bytes from one row to the next, negative when the last row comes first
    const uint8_t* top;   // the first row, valid during the call
};

// The camera without a file: pictures go to `sink`, on a thread of its own, and are gone when it
// returns. Lip reading uses this one. The rules of Recorder hold here too.
class Viewer {
public:
    using Sink = std::function<void(const Picture&)>;
    ~Viewer() { wait(); }
    void start(const std::string& id, Sink sink);
    void stop();  // returns at once; the camera closes within a picture
    void wait();
    // Recording means that pictures are arriving.
    [[nodiscard]] State state() const { return state_.load(); }

private:
    std::atomic<State> state_{State::Off};
    std::jthread worker_;
};

}  // namespace kd::webcam
