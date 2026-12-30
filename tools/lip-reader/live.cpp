// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "live.h"
#include "webcam_encoder.h"
#include "util/utf8.h"

#include <ATen/Parallel.h>
#include <c10/core/InferenceMode.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <conio.h>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <algorithm>

namespace {

namespace camera = kd::webcam;
using namespace std::chrono_literals;
using std::filesystem::path;
using Microsoft::WRL::ComPtr;

std::atomic<bool> stopping{false};

BOOL WINAPI interrupt(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT) return FALSE;
    stopping = true;
    return TRUE;
}

struct Options {
    int device = -1;
    double pause = 1.0;
    path video, model, personal;
};

int number(std::wstring_view text) {
    if (text.empty() || text.size() > 5 || text.find_first_not_of(L"0123456789") != text.npos)
        throw std::runtime_error("Expected a whole number.");
    return std::stoi(std::wstring(text));
}

Options options(int argc, wchar_t** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::wstring_view key = argv[i];
        if (key.starts_with(L"--")) {
            if (++i == argc) throw std::runtime_error("Missing option value. See --help.");
            if (key == L"--camera") o.device = number(argv[i]);
            else if (key == L"--video") o.video = argv[i];
            else if (key == L"--personal") o.personal = argv[i];
            else if (key == L"--pause-ms") o.pause = number(argv[i]) / 1000.;
            else throw std::runtime_error("Unknown option. See --help.");
        } else if (o.model.empty()) o.model = key;
        else throw std::runtime_error("Expected one model. See --help.");
    }
    if (o.model.empty() || (o.device >= 0) == !o.video.empty())
        throw std::runtime_error("Supply a model and either --camera NUMBER or --video FILE.");
    if (o.pause < 0.5 || o.pause > 3)
        throw std::runtime_error("Choose a pause between 500 and 3000 milliseconds.");
    return o;
}

// Run FLARE independently of face tracking. Finish all queued sentences when
// the camera closes. Report overload instead of silently losing a sentence.
class Reader {
    const lips::Model& model_;
    std::mutex lock_;
    std::condition_variable ready_;
    std::deque<lips::Clip> pending_;
    std::exception_ptr failure_;
    bool closed_ = false;
    std::jthread worker_;

    void run() {
        try {
            c10::InferenceMode guard;
            for (;;) {
                std::unique_lock lock(lock_);
                ready_.wait(lock, [&] { return closed_ || !pending_.empty(); });
                if (pending_.empty()) return;
                auto clip = std::move(pending_.front());
                pending_.pop_front();
                lock.unlock();
                ready_.notify_all();
                auto text = model_.read(clip);
                std::cout << text << std::endl;
                if (!std::cout) throw std::runtime_error("Could not write the transcript.");
            }
        } catch (...) {
            std::lock_guard lock(lock_);
            failure_ = std::current_exception();
            stopping = true;
            ready_.notify_all();
        }
    }

public:
    explicit Reader(const lips::Model& model) : model_(model), worker_([this] { run(); }) {}
    ~Reader() { close(); }

    void push(lips::Clip clip, bool live) {
        std::unique_lock lock(lock_);
        if (!live) ready_.wait(lock, [&] { return pending_.size() < 3 || failure_; });
        if (failure_) std::rethrow_exception(failure_);
        if (pending_.size() >= 3)
            throw std::runtime_error("Reading fell behind the camera. Stopped before the next sentence.");
        pending_.push_back(std::move(clip));
        ready_.notify_one();
    }

    void close() {
        if (!worker_.joinable()) return;
        {
            std::lock_guard lock(lock_);
            closed_ = true;
        }
        ready_.notify_one();
        worker_.join();
    }

    void finish() {
        close();
        if (failure_) std::rethrow_exception(failure_);
    }
};

void replay(const path& video, const camera::Viewer::Sink& feed) {
    if (!std::filesystem::is_regular_file(video)) throw std::runtime_error("Cannot open the video.");
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) throw std::runtime_error("COM failed.");
    struct Apartment { ~Apartment() { CoUninitialize(); } } apartment;
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) throw std::runtime_error("Media Foundation failed.");
    struct Media { ~Media() { MFShutdown(); } } media;
    ComPtr<IMFSourceResolver> resolver;
    ComPtr<IUnknown> object;
    ComPtr<IMFMediaSource> source;
    MF_OBJECT_TYPE kind{};
    if (FAILED(MFCreateSourceResolver(&resolver)) ||
        FAILED(resolver->CreateObjectFromURL(std::filesystem::absolute(video).c_str(),
            MF_RESOLUTION_MEDIASOURCE, nullptr, &kind, &object)) || FAILED(object.As(&source)))
        throw std::runtime_error("Windows could not open this video.");
    std::atomic<camera::State> state{camera::State::Starting};
    std::stop_source stop;
    auto hr = camera::view_source(source.Get(), stop.get_token(), state, [&](const camera::Picture& p) {
        if (!stopping) feed(p);
        if (stopping) stop.request_stop();
    });
    if (FAILED(hr)) throw std::runtime_error("Windows could not decode the video frames.");
}

void capture(const std::string& device, const camera::Viewer::Sink& feed) {
    camera::Viewer viewer;
    viewer.start(device, feed);
    std::cerr << "Press Enter or Ctrl+C to close the camera and finish reading.\n";
    while (!stopping) {
        auto state = viewer.state();
        if (state == camera::State::Off || state == camera::State::Failed) break;
        if (_kbhit() && _getch() == '\r') break;
        std::this_thread::sleep_for(30ms);
    }
    const bool failed = viewer.state() == camera::State::Failed;
    viewer.wait();
    if (failed) throw std::runtime_error("Camera failed. Check access and close other camera programs.");
}

int run(const Options& args) {
    std::string device;
    if (args.device >= 0) {
        auto cameras = camera::devices();
        if (static_cast<size_t>(args.device) >= cameras.size())
            throw std::runtime_error("Camera unavailable. Use --list to see the camera numbers.");
        device = cameras[args.device].id;
    }
    cv::setNumThreads(1);
    at::set_num_threads(std::clamp(std::thread::hardware_concurrency() / 2, 2u, 8u));
    wchar_t exe[32768];
    if (!GetModuleFileNameW(nullptr, exe, 32768)) throw std::runtime_error("Cannot locate the face model.");
    lips::Tracker tracker(path(exe).parent_path() / "face_landmarker.task");
    const auto model = lips::load_model(args.model, args.personal);
    Reader reader(model);
    int sentences = 0, frames = 0, seen = 0;
    lips::Sentences input(args.pause, [&](lips::Clip clip) {
        auto count = clip.mouth.size(0);
        reader.push(std::move(clip), args.device >= 0);
        ++sentences;
        std::cerr << "Reading sentence " << sentences << " (" << count << " frames)...\n";
    });
    std::exception_ptr failure;
    bool visible = false;
    double first = 0, missing = 0, last = -1;
    auto feed = [&](const camera::Picture& p) {
        // Do not unwind across Media Foundation's locked image buffer.
        if (stopping) return;
        try {
            if (!frames) first = p.seconds;
            double time = p.seconds - first;
            if (time <= last) return;
            last = time;
            auto frame = tracker.track(p);
            frame.time = time;
            ++frames;
            if (frame.face) {
                if (!visible) std::cerr << "Watching your lips.\n";
                visible = true;
                missing = time;
                ++seen;
            } else if (frames == 1 || (visible && time - missing > 0.5)) {
                std::cerr << "Waiting for a face in view.\n";
                visible = false;
            }
            input.push(std::move(frame));
        } catch (...) {
            failure = std::current_exception();
            stopping = true;
        }
    };
    if (args.device >= 0) capture(device, feed);
    else replay(args.video, feed);
    if (failure) std::rethrow_exception(failure);
    input.finish();
    reader.finish();
    std::cerr << "Face in " << seen << " of " << frames << " frames. Read " << sentences << " sentences.\n";
    if (!frames && !stopping) throw std::runtime_error("The source did not provide any frames.");
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t* argv[]) {
    try {
        if (argc == 2 && std::wstring_view(argv[1]) == L"--list") {
            auto cameras = camera::devices();
            for (size_t i = 0; i < cameras.size(); ++i)
                std::cout << i << "  " << kd::utf8::from_utf16_or_empty(cameras[i].name) << '\n';
            if (cameras.empty()) std::cerr << "Windows did not report any cameras.\n";
            return 0;
        }
        if (argc < 2 || (argc == 2 && std::wstring_view(argv[1]) == L"--help")) {
            std::cerr << "kd_lip_camera --list\n"
                         "kd_lip_camera (--camera NUMBER | --video FILE) [--pause-ms 1000] "
                         "[--personal personal.pt] MODEL\n";
            return argc < 2 ? 2 : 0;
        }
        SetConsoleCtrlHandler(interrupt, TRUE);
        return run(options(argc, argv));
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
