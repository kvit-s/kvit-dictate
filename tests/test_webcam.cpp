// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Runs the Windows MP4 encoder and decoder without opening any camera or microphone.
#include "webcam_encoder.h"

#include <cstring>
#include <fstream>
#include <string>

#include "corpus.h"
#include "kd_test.h"

namespace {
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

struct TempFolder {
    fs::path path = fs::temp_directory_path() /
        (L"kd-webcam-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(GetTickCount64()));
    TempFolder() { KD_REQUIRE(fs::create_directory(path)); }
    ~TempFolder() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct Runtime {
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT media = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    ~Runtime() {
        if (SUCCEEDED(media)) MFShutdown();
        if (SUCCEEDED(com)) CoUninitialize();
    }
};

constexpr DWORD kWidth = 320, kHeight = 240;

ComPtr<IMFSample> frame(BYTE level, DWORD width = kWidth, DWORD height = kHeight) {
    const DWORD pixels = width * height;
    const DWORD bytes = pixels * 3 / 2;
    ComPtr<IMFMediaBuffer> buffer;
    KD_REQUIRE(SUCCEEDED(MFCreateMemoryBuffer(bytes, &buffer)));
    BYTE* data = nullptr;
    KD_REQUIRE(SUCCEEDED(buffer->Lock(&data, nullptr, nullptr)));
    std::memset(data, level, pixels);
    std::memset(data + pixels, 128, bytes - pixels);
    KD_REQUIRE(SUCCEEDED(buffer->Unlock()));
    KD_REQUIRE(SUCCEEDED(buffer->SetCurrentLength(bytes)));
    ComPtr<IMFSample> sample;
    KD_REQUIRE(SUCCEEDED(MFCreateSample(&sample)));
    KD_REQUIRE(SUCCEEDED(sample->AddBuffer(buffer.Get())));
    return sample;
}
}  // namespace

KD_TEST(corpus, frame_rate_guard_restores_only_a_setting_it_changed) {
    struct Camera final : kd::webcam::Exposure {
        bool automatic_mode = true;
        bool variable = true;
        bool writable = true;
        int writes = 0;
        bool automatic() override { return automatic_mode; }
        bool allows_slower_frames() override { return variable; }
        bool allow_slower_frames(bool enabled) override {
            ++writes;
            if (!writable) return false;
            variable = enabled;
            return true;
        }
    } camera;
    {
        kd::webcam::FrameRateGuard session(camera);
        KD_CHECK(!camera.variable);
    }
    KD_CHECK(camera.variable);
    KD_CHECK_EQ(camera.writes, 2);
    camera.automatic_mode = false;
    { kd::webcam::FrameRateGuard session(camera); }
    camera.automatic_mode = true;
    camera.variable = false;
    { kd::webcam::FrameRateGuard session(camera); }
    KD_CHECK_EQ(camera.writes, 2);
    camera.variable = true;
    camera.writable = false;
    { kd::webcam::FrameRateGuard session(camera); }
    KD_CHECK_EQ(camera.writes, 3);
    KD_CHECK(camera.variable);
}

KD_TEST(corpus, camera_clock_follows_wav_samples_across_editing_pauses) {
    kd::webcam::AudioClock audio;
    KD_CHECK_EQ(audio.sample_at(1'000'000), -1);
    constexpr uint64_t frequency = 24'000'000;
    constexpr uint64_t seconds = 1'234'567;
    audio.mark(frequency * seconds, frequency, 0);
    KD_CHECK_EQ(audio.sample_at(seconds * 10'000'000 + 500'000), 800);
    // Ten seconds later the user resumes after recording just one second of audio.
    audio.mark(frequency * (seconds + 10), frequency, 16'000);
    KD_CHECK_EQ(audio.sample_at((seconds + 10) * 10'000'000 + 1'000'000), 17'600);
    audio.reset();
    KD_CHECK_EQ(audio.sample_at(1'000'000), -1);
}

KD_TEST(corpus, webcam_recording_requires_both_settings_and_an_open_session) {
    TempFolder folder;
    kd::CorpusConfig cfg;
    cfg.dir = folder.path;
    cfg.video = true;
    kd::Corpus corpus;
    KD_REQUIRE(corpus.open(cfg, "disabled", kd::json::Value::object(), "not-a-camera").ok());
    corpus.start_video();
    KD_CHECK(!corpus.active());
    KD_CHECK(fs::is_empty(folder.path));
    cfg.enabled = true;
    cfg.video = false;
    KD_REQUIRE(corpus.open(cfg, "audio", kd::json::Value::object(), "not-a-camera").ok());
    corpus.start_video();
    KD_CHECK(corpus.video_state() == kd::webcam::State::Off);
    int16_t quiet[160]{1, -1};
    corpus.append_audio(quiet, 160, 100);
    corpus.close("done", kd::json::Value::object());
    KD_CHECK_EQ(fs::file_size(corpus.session_dir() / "audio.wav"), uintmax_t{364});
    KD_CHECK(!fs::exists(corpus.session_dir() / "video.mp4"));
}

KD_TEST(corpus, unavailable_camera_does_not_end_audio_and_discard_covers_resumes) {
    TempFolder folder;
    kd::CorpusConfig cfg;
    cfg.enabled = true;
    cfg.dir = folder.path;
    cfg.video = true;
    kd::Corpus corpus;
    KD_REQUIRE(corpus.open(cfg, "missing", kd::json::Value::object(),
                           R"(\\?\usb#nonexistent-test-device)").ok());
    corpus.start_video();
    for (int i = 0; i < 200 && corpus.video_state() == kd::webcam::State::Starting; ++i)
        Sleep(10);
    KD_CHECK(corpus.video_state() == kd::webcam::State::Failed);
    corpus.stop_video();
    corpus.start_video();
    corpus.stop_video();
    corpus.discard_video();
    const auto dir = corpus.session_dir();
    for (auto name : {"video.mp4", "video.csv", "video-2.mp4", "video-2.csv"})
        std::ofstream(dir / name) << "fixture";
    corpus.discard_video();
    for (auto name : {"video.mp4", "video.csv", "video-2.mp4", "video-2.csv"})
        KD_CHECK(!fs::exists(dir / name));
    KD_CHECK(corpus.active());
    int16_t quiet[160]{1, -1};
    corpus.append_audio(quiet, 160, 100);
    corpus.close("done", kd::json::Value::object());
    KD_CHECK_EQ(fs::file_size(dir / "audio.wav"), uintmax_t{364});
    KD_CHECK(fs::exists(dir / "events.jsonl"));
}

KD_TEST(corpus, generated_camera_frames_round_trip_as_h264_with_wav_positions) {
    TempFolder folder;
    Runtime runtime;
    KD_REQUIRE(SUCCEEDED(runtime.media));
    const auto path = folder.path / L"video.mp4";
    kd::webcam::AudioClock audio;
    audio.mark(10'000'000, 10'000'000, 0);
    ComPtr<IMFMediaType> input;
    KD_REQUIRE(SUCCEEDED(MFCreateMediaType(&input)));
    KD_REQUIRE(SUCCEEDED(input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)));
    KD_REQUIRE(SUCCEEDED(input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12)));
    KD_REQUIRE(SUCCEEDED(MFSetAttributeSize(input.Get(), MF_MT_FRAME_SIZE, kWidth, kHeight)));
    KD_REQUIRE(SUCCEEDED(MFSetAttributeRatio(input.Get(), MF_MT_FRAME_RATE, 25, 1)));
    KD_REQUIRE(SUCCEEDED(MFSetAttributeRatio(input.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1)));
    KD_REQUIRE(SUCCEEDED(input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive)));
    kd::webcam::Encoder writer;
    KD_REQUIRE_EQ(writer.open(path, input.Get()), S_OK);
    for (int i = 0; i < 25; ++i) {
        auto sample = frame(static_cast<BYTE>(30 + i * 6));
        const int64_t offset = 400'000 * i;
        if (i != 1) {
            KD_REQUIRE(SUCCEEDED(sample->SetUINT64(MFSampleExtension_DeviceTimestamp,
                                                  12'000'000 + offset)));
        }
        KD_REQUIRE_EQ(writer.write(sample.Get(), 700'000 + offset, 12'150'000 + offset, audio), S_OK);
    }
    KD_REQUIRE_EQ(writer.finish(), S_OK);
    std::ifstream timing(folder.path / L"video.csv");
    std::string line;
    KD_REQUIRE(std::getline(timing, line).good());
    KD_CHECK_EQ(line, std::string("frame,video_100ns,audio_sample,clock"));
    KD_REQUIRE(std::getline(timing, line).good());
    KD_CHECK_EQ(line, std::string("0,0,3200,device"));
    KD_REQUIRE(std::getline(timing, line).good());
    KD_CHECK_EQ(line, std::string("1,400000,3840,estimated"));
    int rows = 2;
    while (std::getline(timing, line)) ++rows;
    KD_CHECK_EQ(rows, 25);

    ComPtr<IMFSourceReader> reader;
    KD_REQUIRE_EQ(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader), S_OK);
    ComPtr<IMFMediaType> native;
    KD_REQUIRE_EQ(reader->GetNativeMediaType(0, 0, &native), S_OK);
    GUID codec{};
    KD_REQUIRE_EQ(native->GetGUID(MF_MT_SUBTYPE, &codec), S_OK);
    KD_CHECK(codec == MFVideoFormat_H264);
    KD_CHECK(FAILED(reader->GetNativeMediaType(1, 0, &native)));
    KD_REQUIRE_EQ(reader->SetCurrentMediaType(0, nullptr, input.Get()), S_OK);
    int frames = 0;
    for (;;) {
        ComPtr<IMFSample> decoded;
        DWORD flags = 0;
        LONGLONG timestamp = 0;
        KD_REQUIRE_EQ(reader->ReadSample(0, 0, nullptr, &flags, &timestamp, &decoded), S_OK);
        if (decoded) {
            KD_CHECK_EQ(timestamp, static_cast<int64_t>(frames) * 400'000);
            ++frames;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    KD_CHECK_EQ(frames, 25);
    reader.Reset();

    // Present that file as a media source. This goes through the same async
    // reads, format negotiation, encoder and shutdown as a physical camera.
    ComPtr<IMFSourceResolver> resolver;
    KD_REQUIRE_EQ(MFCreateSourceResolver(&resolver), S_OK);
    ComPtr<IUnknown> object;
    MF_OBJECT_TYPE kind{};
    KD_REQUIRE_EQ(resolver->CreateObjectFromURL(path.c_str(), MF_RESOLUTION_MEDIASOURCE,
                                              nullptr, &kind, &object), S_OK);
    ComPtr<IMFMediaSource> source;
    KD_REQUIRE_EQ(object.As(&source), S_OK);
    std::atomic<kd::webcam::State> state{kd::webcam::State::Starting};
    const auto replay = folder.path / "replay.mp4";
    KD_REQUIRE_EQ(kd::webcam::record_source(source.Get(), replay, {}, state, audio), S_OK);
    KD_CHECK(fs::file_size(replay) > 0);
    std::ifstream replay_timing(folder.path / "replay.csv");
    int lines = 0;
    while (std::getline(replay_timing, line)) ++lines;
    KD_CHECK_EQ(lines, 26);

    // The same file as a camera without a recording, which is how lip reading looks at one.
    source.Reset();
    object.Reset();
    KD_REQUIRE_EQ(resolver->CreateObjectFromURL(path.c_str(), MF_RESOLUTION_MEDIASOURCE,
                                              nullptr, &kind, &object), S_OK);
    KD_REQUIRE_EQ(object.As(&source), S_OK);
    int pictures = 0, last_level = -1;
    double last_time = -1;
    KD_REQUIRE_EQ(kd::webcam::view_source(source.Get(), {}, state,
        [&](const kd::webcam::Picture& p) {
            ++pictures;
            KD_CHECK_EQ(p.width, uint32_t{kWidth});
            KD_CHECK_EQ(p.height, uint32_t{kHeight});
            KD_CHECK(p.seconds >= last_time);
            KD_CHECK(static_cast<int>(p.top[0]) > last_level);  // each frame is a lighter grey
            last_time = p.seconds;
            last_level = p.top[0];
        }), S_OK);
    KD_CHECK_EQ(pictures, 25);

    // A quick tap can end dictation before the device finishes opening.
    source.Reset();
    object.Reset();
    KD_REQUIRE_EQ(resolver->CreateObjectFromURL(path.c_str(), MF_RESOLUTION_MEDIASOURCE,
                                              nullptr, &kind, &object), S_OK);
    KD_REQUIRE_EQ(object.As(&source), S_OK);
    std::stop_source stop;
    stop.request_stop();
    const auto cancelled = folder.path / "cancelled.mp4";
    KD_CHECK_EQ(kd::webcam::record_source(source.Get(), cancelled, stop.get_token(), state, audio),
                S_FALSE);
    KD_CHECK(!fs::exists(cancelled));
    KD_CHECK(!fs::exists(folder.path / "cancelled.csv"));
}

KD_TEST(corpus, full_hd_camera_keeps_1080p_through_recording) {
    TempFolder folder;
    Runtime runtime;
    KD_REQUIRE(SUCCEEDED(runtime.media));
    const auto path = folder.path / L"fullhd.mp4";
    kd::webcam::AudioClock audio;
    ComPtr<IMFMediaType> input;
    KD_REQUIRE_EQ(MFCreateMediaType(&input), S_OK);
    KD_REQUIRE_EQ(input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), S_OK);
    KD_REQUIRE_EQ(input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12), S_OK);
    KD_REQUIRE_EQ(MFSetAttributeSize(input.Get(), MF_MT_FRAME_SIZE, 1920, 1080), S_OK);
    KD_REQUIRE_EQ(MFSetAttributeRatio(input.Get(), MF_MT_FRAME_RATE, 30, 1), S_OK);
    KD_REQUIRE_EQ(MFSetAttributeRatio(input.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1), S_OK);
    KD_REQUIRE_EQ(input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive), S_OK);
    kd::webcam::Encoder writer;
    KD_REQUIRE_EQ(writer.open(path, input.Get()), S_OK);
    for (int i = 0; i < 8; ++i) {
        auto sample = frame(static_cast<BYTE>(42 + i), 1920, 1080);
        KD_REQUIRE_EQ(writer.write(sample.Get(), 333333 * i, 333333 * i, audio), S_OK);
    }
    KD_REQUIRE_EQ(writer.finish(), S_OK);
    ComPtr<IMFSourceResolver> resolver;
    KD_REQUIRE_EQ(MFCreateSourceResolver(&resolver), S_OK);
    ComPtr<IUnknown> object;
    MF_OBJECT_TYPE kind{};
    KD_REQUIRE_EQ(resolver->CreateObjectFromURL(path.c_str(), MF_RESOLUTION_MEDIASOURCE,
                                              nullptr, &kind, &object), S_OK);
    ComPtr<IMFMediaSource> source;
    KD_REQUIRE_EQ(object.As(&source), S_OK);
    std::atomic<kd::webcam::State> state{kd::webcam::State::Starting};
    const auto replay = folder.path / "replay.mp4";
    KD_REQUIRE_EQ(kd::webcam::record_source(source.Get(), replay, {}, state, audio), S_OK);
    ComPtr<IMFSourceReader> reader;
    KD_REQUIRE_EQ(MFCreateSourceReaderFromURL(replay.c_str(), nullptr, &reader), S_OK);
    ComPtr<IMFMediaType> type;
    KD_REQUIRE_EQ(reader->GetNativeMediaType(0, 0, &type), S_OK);
    UINT32 width = 0, height = 0;
    KD_REQUIRE_EQ(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height), S_OK);
    KD_CHECK_EQ(width, 1920u);
    KD_CHECK_EQ(height, 1080u);
}
