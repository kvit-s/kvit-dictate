// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "webcam.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <fstream>

namespace kd::webcam {

// Keep automatic brightness adjustment, but don't let it slow a video stream.
// Read the previous value first. Never change manual exposure.
struct Exposure {
    virtual bool automatic() = 0;
    virtual bool allows_slower_frames() = 0;
    virtual bool allow_slower_frames(bool enabled) = 0;
    virtual ~Exposure() = default;
};

class FrameRateGuard {
public:
    explicit FrameRateGuard(Exposure& control);
    ~FrameRateGuard();
    FrameRateGuard(const FrameRateGuard&) = delete;
    FrameRateGuard& operator=(const FrameRateGuard&) = delete;
private:
    Exposure* restore_ = nullptr;
};

// Reads a video source, releases it and finalizes both files. The source can
// also be a recording, so the camera path can be tested without a live device.
HRESULT record_source(IMFMediaSource* source, const std::filesystem::path& path,
                      std::stop_token stop, std::atomic<State>& state, const AudioClock& audio,
                      const wchar_t* device = nullptr, bool prefer_1080p = false);

// The same for pictures instead of a file.
HRESULT view_source(IMFMediaSource* source, std::stop_token stop, std::atomic<State>& state,
                    const Viewer::Sink& sink, const wchar_t* device = nullptr);

// The same writer can take camera frames or generated NV12 samples in tests.
// Its caller initializes COM and Media Foundation for its lifetime.
class Encoder {
public:
    HRESULT open(const std::filesystem::path& path, IMFMediaType* input);
    HRESULT write(IMFSample* sample, int64_t timestamp, int64_t arrival,
                  const AudioClock& audio);
    HRESULT finish();

private:
    Microsoft::WRL::ComPtr<IMFSinkWriter> writer_;
    DWORD stream_ = 0;
    int64_t first_ = 0;
    int64_t last_ = -1;
    int64_t duration_ = 0;
    int64_t origin_ = 0;
    unsigned frames_ = 0;
    std::ofstream timing_;
};

}  // namespace kd::webcam
