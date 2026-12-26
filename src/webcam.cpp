// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#define KD_LOG_MODULE "webcam"

#include "webcam_encoder.h"

#include <mferror.h>
#include <winioctl.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <wrl/implements.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>

#include "util/log.h"
#include "util/utf8.h"

namespace kd::webcam {

FrameRateGuard::FrameRateGuard(Exposure& control) {
    if (!control.automatic() || !control.allows_slower_frames()) return;
    if (control.allow_slower_frames(false)) {
        restore_ = &control;
    } else {
        KD_LOG_WARN("camera declined fixed frame rate");
    }
}

FrameRateGuard::~FrameRateGuard() {
    if (restore_ && !restore_->allow_slower_frames(true))
        KD_LOG_WARN("could not restore camera low-light compensation");
}

namespace {
using Microsoft::WRL::ComPtr;
constexpr DWORD kVideo = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
constexpr int64_t kSecond = 10'000'000;

class CameraExposure final : public Exposure {
public:
    CameraExposure(IMFMediaSource* source, const wchar_t* device) : device_(device) {
        if (device) source->QueryInterface(IID_PPV_ARGS(&control_));
    }
    ~CameraExposure() override {
        if (filter_ != INVALID_HANDLE_VALUE) CloseHandle(filter_);
    }
    bool automatic() override {
        KSPROPERTY_CAMERACONTROL_S exposure{};
        return property(KSPROPERTY_CAMERACONTROL_EXPOSURE, false, exposure) &&
               (exposure.Flags & KSPROPERTY_CAMERACONTROL_FLAGS_AUTO) != 0;
    }
    bool allows_slower_frames() override {
        KSPROPERTY_CAMERACONTROL_S priority{};
        return property(KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY, false, priority) &&
               priority.Value == 1;
    }
    bool allow_slower_frames(bool enabled) override {
        KSPROPERTY_CAMERACONTROL_S priority{};
        priority.Value = enabled ? 1 : 0;
        return property(KSPROPERTY_CAMERACONTROL_AUTO_EXPOSURE_PRIORITY, true, priority);
    }

private:
    bool property(ULONG id, bool write, KSPROPERTY_CAMERACONTROL_S& data) {
        data.Property.Set = PROPSETID_VIDCAP_CAMERACONTROL;
        data.Property.Id = id;
        data.Property.Flags = write ? KSPROPERTY_TYPE_SET : KSPROPERTY_TYPE_GET;
        DWORD bytes = 0;
        if (control_ && SUCCEEDED(control_->KsProperty(&data.Property, sizeof(data), &data,
                                                       sizeof(data), &bytes)))
            return write || bytes >= sizeof(data);
        // Some USB cameras expose this control only through their device filter.
        // Use the link of the already-open source and never open a capture pin.
        if (!device_ || _wcsnicmp(device_, L"\\\\?\\usb#", 8) != 0) return false;
        if (filter_ == INVALID_HANDLE_VALUE)
            filter_ = CreateFileW(device_, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
        return filter_ != INVALID_HANDLE_VALUE &&
               DeviceIoControl(filter_, IOCTL_KS_PROPERTY, &data, sizeof(data), &data,
                               sizeof(data), &bytes, nullptr) && (write || bytes >= sizeof(data));
    }
    const wchar_t* device_;
    ComPtr<IKsControl> control_;
    HANDLE filter_ = INVALID_HANDLE_VALUE;
};

int64_t ticks(uint64_t count, uint64_t frequency) {
    // Multiplying an absolute counter by ten million first overflows in long uptimes.
    return static_cast<int64_t>((count / frequency) * kSecond +
                                (count % frequency) * kSecond / frequency);
}

int64_t now() {
    LARGE_INTEGER counter{}, frequency{};
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return ticks(counter.QuadPart, frequency.QuadPart);
}

struct Media {
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT status = E_FAIL;

    Media() {
        // Settings may already run in the UI thread's single-threaded apartment.
        if (FAILED(com) && com != RPC_E_CHANGED_MODE) return;
        static const bool available = [] {
            for (const wchar_t* name : {L"mfplat.dll", L"mf.dll", L"mfreadwrite.dll"}) {
                if (!LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) return false;
            }
            return true;
        }();
        if (available) status = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    }
    ~Media() {
        if (SUCCEEDED(status)) MFShutdown();
        if (SUCCEEDED(com)) CoUninitialize();
    }
};

#define KD_MF_TRY(call) do { const HRESULT hr_ = (call); if (FAILED(hr_)) return hr_; } while (false)

HRESULT camera_attributes(IMFAttributes** attrs) {
    KD_MF_TRY(MFCreateAttributes(attrs, 2));
    return (*attrs)->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                             MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
}

std::wstring attribute(IMFAttributes* attrs, REFGUID key) {
    UINT32 length = 0;
    if (FAILED(attrs->GetStringLength(key, &length))) return {};
    std::wstring result(length + 1, L'\0');
    if (FAILED(attrs->GetString(key, result.data(), length + 1, nullptr))) return {};
    result.resize(length);
    return result;
}

// Only one read is outstanding. A blocking ReadSample can strand the camera on
// an unplug or leave the user waiting for the next frame after pressing Esc.
class Frames final : public Microsoft::WRL::RuntimeClass<
                         Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                         IMFSourceReaderCallback> {
public:
    HRESULT STDMETHODCALLTYPE OnReadSample(HRESULT result, DWORD, DWORD flags, LONGLONG timestamp,
                                           IMFSample* frame) override {
        std::lock_guard lock(mutex_);
        result_ = result;
        flags_ = flags;
        timestamp_ = timestamp;
        arrival_ = now();
        sample_ = frame;
        ready_ = true;
        cv_.notify_one();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnFlush(DWORD) override { return S_OK; }

    HRESULT next(IMFSourceReader* reader, std::stop_token stop, ComPtr<IMFSample>& frame,
                 int64_t& timestamp, int64_t& arrival, bool& format_changed) {
        KD_MF_TRY(reader->ReadSample(kVideo, 0, nullptr, nullptr, nullptr, nullptr));
        std::unique_lock lock(mutex_);
        if (!cv_.wait_for(lock, stop, std::chrono::seconds(5), [&] { return ready_; })) {
            return stop.stop_requested() ? S_FALSE : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        ready_ = false;
        if (FAILED(result_)) return result_;
        if (flags_ & MF_SOURCE_READERF_ERROR) return E_FAIL;
        if (flags_ & MF_SOURCE_READERF_ENDOFSTREAM) return S_FALSE;
        format_changed = (flags_ & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0;
        frame = std::move(sample_);
        timestamp = timestamp_;
        arrival = arrival_;
        return S_OK;
    }

private:
    std::mutex mutex_;
    std::condition_variable_any cv_;
    bool ready_ = false;
    HRESULT result_ = S_OK;
    DWORD flags_ = 0;
    LONGLONG timestamp_ = 0;
    int64_t arrival_ = 0;
    ComPtr<IMFSample> sample_;
};

HRESULT configure(IMFSourceReader* reader, IMFMediaType** output, bool prefer_1080p) {
    const double width = prefer_1080p ? 1920 : 1280;
    const double height = prefer_1080p ? 1080 : 720;
    struct Mode {
        ComPtr<IMFMediaType> type;
        double score;
    };
    std::vector<Mode> modes;
    for (DWORD i = 0;; ++i) {
        ComPtr<IMFMediaType> type;
        if (FAILED(reader->GetNativeMediaType(kVideo, i, &type))) break;
        UINT32 w = 0, h = 0, n = 0, d = 0;
        if (FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h)) ||
            FAILED(MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &n, &d)) ||
            !w || !h || !n || !d || w > 1920 || h > 1080) continue;
        const double fps = static_cast<double>(n) / d;
        const double score = std::abs(w - width) + std::abs(h - height) +
                             50 * std::abs(fps - 30) + (fps < 24 ? 2000 : 0);
        modes.push_back({type, score});
    }
    std::stable_sort(modes.begin(), modes.end(),
                     [](const Mode& a, const Mode& b) { return a.score < b.score; });
    for (const auto& mode : modes) {
        if (FAILED(reader->SetCurrentMediaType(kVideo, nullptr, mode.type.Get()))) continue;
        ComPtr<IMFMediaType> nv12;
        KD_MF_TRY(MFCreateMediaType(&nv12));
        KD_MF_TRY(nv12->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        KD_MF_TRY(nv12->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
        UINT64 size = 0;
        KD_MF_TRY(mode.type->GetUINT64(MF_MT_FRAME_SIZE, &size));
        KD_MF_TRY(nv12->SetUINT64(MF_MT_FRAME_SIZE, size));
        if (FAILED(reader->SetCurrentMediaType(kVideo, nullptr, nv12.Get()))) continue;
        return reader->GetCurrentMediaType(kVideo, output);
    }
    return MF_E_INVALIDMEDIATYPE;
}

HRESULT read_camera(IMFMediaSource* source, const std::filesystem::path& path,
                    std::stop_token stop, std::atomic<State>& state, const AudioClock& audio,
                    Encoder& encoder, const wchar_t* device, bool prefer_1080p) {
    auto frames = Microsoft::WRL::Make<Frames>();
    if (!frames) return E_OUTOFMEMORY;
    ComPtr<IMFAttributes> options;
    KD_MF_TRY(MFCreateAttributes(&options, 2));
    KD_MF_TRY(options->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, frames.Get()));
    KD_MF_TRY(options->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE));
    ComPtr<IMFSourceReader> reader;
    KD_MF_TRY(MFCreateSourceReaderFromMediaSource(source, options.Get(), &reader));
    ComPtr<IMFMediaType> type;
    KD_MF_TRY(configure(reader.Get(), &type, prefer_1080p));
    if (stop.stop_requested()) return S_OK;
    CameraExposure exposure(source, device);
    FrameRateGuard fixed_rate(exposure);
    bool started = false;
    while (!stop.stop_requested()) {
        ComPtr<IMFSample> frame;
        int64_t timestamp = 0, arrival = 0;
        bool changed = false;
        const HRESULT result = frames->next(reader.Get(), stop, frame, timestamp, arrival, changed);
        if (stop.stop_requested() || result == S_FALSE) break;
        if (FAILED(result)) return result;
        if (changed) {
            if (started) return MF_E_TRANSFORM_STREAM_CHANGE;
            // The first frame can arrive together with the format notification.
            KD_MF_TRY(reader->GetCurrentMediaType(kVideo, &type));
        }
        if (!frame) continue;  // a stream tick
        if (!started) {
            KD_MF_TRY(encoder.open(path, type.Get()));
            started = true;
        }
        KD_MF_TRY(encoder.write(frame.Get(), timestamp, arrival, audio));
        State expected = State::Starting;
        state.compare_exchange_strong(expected, State::Recording);
    }
    return S_OK;
}

HRESULT capture(const std::filesystem::path& path, const std::string& id, std::stop_token stop,
                std::atomic<State>& state, const AudioClock& audio, bool prefer_1080p) {
    Media media;
    KD_MF_TRY(media.status);
    ComPtr<IMFAttributes> attrs;
    KD_MF_TRY(camera_attributes(&attrs));
    const auto link = utf8::to_utf16_or_empty(id);
    KD_MF_TRY(attrs->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, link.c_str()));
    if (stop.stop_requested()) return S_OK;
    ComPtr<IMFMediaSource> source;
    KD_MF_TRY(MFCreateDeviceSource(attrs.Get(), &source));
    return record_source(source.Get(), path, stop, state, audio, link.c_str(), prefer_1080p);
}
}  // namespace

HRESULT record_source(IMFMediaSource* source, const std::filesystem::path& path,
                      std::stop_token stop, std::atomic<State>& state, const AudioClock& audio,
                      const wchar_t* device, bool prefer_1080p) {
    Encoder encoder;
    const HRESULT result = stop.stop_requested() ? S_OK :
        read_camera(source, path, stop, state, audio, encoder, device, prefer_1080p);
    source->Shutdown();
    const HRESULT saved = encoder.finish();
    if (FAILED(saved)) {
        // Never leave a zero-frame file or a partial MP4 that looks ready for replay.
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(std::filesystem::path(path).replace_extension(L".csv"), ec);
    }
    return FAILED(result) ? result : saved;
}

std::vector<Device> devices() {
    Media media;
    ComPtr<IMFAttributes> attrs;
    if (FAILED(media.status) || FAILED(camera_attributes(&attrs))) return {};
    IMFActivate** list = nullptr;
    UINT32 count = 0;
    if (FAILED(MFEnumDeviceSources(attrs.Get(), &list, &count))) return {};
    std::vector<Device> result;
    for (UINT32 i = 0; i < count; ++i) {
        auto id = utf8::from_utf16_or_empty(
            attribute(list[i], MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK));
        auto name = attribute(list[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
        if (!id.empty() && !name.empty()) result.push_back({std::move(id), std::move(name)});
        list[i]->Release();
    }
    CoTaskMemFree(list);
    return result;
}

void AudioClock::mark(uint64_t qpc, uint64_t frequency, uint64_t wav_sample) {
    if (qpc && frequency) origin_ = ticks(qpc, frequency) - static_cast<int64_t>(wav_sample) * 625;
}

int64_t AudioClock::sample_at(int64_t time_100ns) const {
    const int64_t start = origin_.load();
    return start ? (time_100ns - start) / 625 : -1;
}

HRESULT Encoder::open(const std::filesystem::path& path, IMFMediaType* input) {
    UINT32 w, h, n, d;
    KD_MF_TRY(MFGetAttributeSize(input, MF_MT_FRAME_SIZE, &w, &h));
    // NV12 from the H.264 decoder can include padding to a 16-line boundary.
    // Keep the visible area for the MP4 instead of encoding the padding.
    for (const auto& key : {MF_MT_MINIMUM_DISPLAY_APERTURE, MF_MT_GEOMETRIC_APERTURE}) {
        MFVideoArea area{};
        if (SUCCEEDED(input->GetBlob(key, reinterpret_cast<UINT8*>(&area), sizeof(area), nullptr)) &&
            area.Area.cx > 0 && area.Area.cy > 0 && static_cast<UINT32>(area.Area.cx) <= w &&
            static_cast<UINT32>(area.Area.cy) <= h) {
            w = static_cast<UINT32>(area.Area.cx);
            h = static_cast<UINT32>(area.Area.cy);
            break;
        }
    }
    KD_MF_TRY(MFGetAttributeRatio(input, MF_MT_FRAME_RATE, &n, &d));
    if (!n || !d) return MF_E_INVALIDMEDIATYPE;
    duration_ = kSecond * d / n;
    ComPtr<IMFMediaType> output;
    KD_MF_TRY(MFCreateMediaType(&output));
    KD_MF_TRY(output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    KD_MF_TRY(output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264));
    KD_MF_TRY(output->SetUINT32(MF_MT_AVG_BITRATE, h > 720 ? 6'000'000 : 3'000'000));
    KD_MF_TRY(output->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    KD_MF_TRY(MFSetAttributeSize(output.Get(), MF_MT_FRAME_SIZE, w, h));
    KD_MF_TRY(MFSetAttributeRatio(output.Get(), MF_MT_FRAME_RATE, n, d));
    KD_MF_TRY(MFSetAttributeRatio(output.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
    ComPtr<IMFAttributes> attrs;
    KD_MF_TRY(MFCreateAttributes(&attrs, 1));
    KD_MF_TRY(attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE));
    KD_MF_TRY(MFCreateSinkWriterFromURL(path.c_str(), nullptr, attrs.Get(), &writer_));
    KD_MF_TRY(writer_->AddStream(output.Get(), &stream_));
    KD_MF_TRY(writer_->SetInputMediaType(stream_, input, nullptr));
    KD_MF_TRY(writer_->BeginWriting());
    timing_.open(std::filesystem::path(path).replace_extension(L".csv"), std::ios::binary);
    timing_ << "frame,video_100ns,audio_sample,clock\n";
    return timing_ ? S_OK : E_FAIL;
}

HRESULT Encoder::write(IMFSample* sample, int64_t timestamp, int64_t arrival,
                       const AudioClock& audio) {
    if (!frames_) {
        first_ = timestamp;
        origin_ = arrival;
    }
    const int64_t offset = timestamp - first_;
    if (offset <= last_) return MF_E_INVALID_TIMESTAMP;
    UINT64 device = 0;
    // DeviceTimestamp shares the microphone's QPC epoch. Converted frames may
    // lack it. Keep the camera's intervals and identify the estimated alignment.
    const bool exact = SUCCEEDED(sample->GetUINT64(MFSampleExtension_DeviceTimestamp, &device)) &&
                       device && std::abs(static_cast<int64_t>(device) - arrival) < 5 * kSecond;
    if (exact) origin_ = static_cast<int64_t>(device) - offset;
    KD_MF_TRY(sample->SetSampleTime(offset));
    KD_MF_TRY(sample->SetSampleDuration(duration_));
    KD_MF_TRY(writer_->WriteSample(stream_, sample));
    timing_ << frames_++ << ',' << offset << ',' << audio.sample_at(origin_ + offset)
            << (exact ? ",device\n" : ",estimated\n");
    last_ = offset;
    return timing_ ? S_OK : E_FAIL;
}

HRESULT Encoder::finish() {
    if (!writer_) return S_FALSE;
    const HRESULT result = frames_ ? writer_->Finalize() : E_FAIL;
    writer_.Reset();
    timing_.close();
    return timing_ ? result : E_FAIL;
}

void Recorder::start(const std::filesystem::path& path, const std::string& id, bool prefer_1080p) {
    wait();
    if (id.empty()) return;
    state_ = State::Starting;
    try {
        worker_ = std::jthread([this, path, id, prefer_1080p](std::stop_token stop) {
            HRESULT hr = E_FAIL;
            try {
                hr = capture(path, id, stop, state_, audio, prefer_1080p);
            } catch (...) {
                KD_LOG_WARN("webcam capture interrupted");
            }
            if (FAILED(hr)) KD_LOG_WARN("webcam recording failed (0x%08lx)", hr);
            if (hr == S_FALSE) KD_LOG_INFO("dictation stopped before the first webcam frame");
            state_ = FAILED(hr) ? State::Failed : State::Off;
        });
    } catch (...) {
        state_ = State::Failed;
    }
}

void Recorder::stop() {
    if (!worker_.joinable()) return;
    worker_.request_stop();
    State state = state_.load();
    while (state == State::Starting || state == State::Recording) {
        if (state_.compare_exchange_weak(state, State::Stopping)) break;
    }
}

void Recorder::wait() {
    stop();
    if (worker_.joinable()) worker_.join();
    state_ = State::Off;
}
}  // namespace kd::webcam
