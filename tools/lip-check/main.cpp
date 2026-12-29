// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// Lip reading without the app and without a camera:
//
//   kd_lip_check install ROOT                       what the Download button does, into ROOT
//   kd_lip_check read ROOT VIDEO [PERSONAL.pt [SAVE]]  a video file in place of the webcam
//   kd_lip_check session ROOT VIDEO                 records three lines in the guided window
//   kd_lip_check tune ROOT                          fine-tunes there, once cancelled and once whole
//   kd_lip_check import ROOT FOLDER                 what "Import a session" does, into ROOT
//
// The download, the frame conversion, the helper process and the messages are the ones the app
// uses. Only the camera is a file, played at its own speed. Texts go to stdout.

#include <chrono>
#include <cstdio>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>

#include "lip_reader.h"
#include "lip_session.h"
#include "lip_setup.h"
#include "util/log.h"
#include "webcam_encoder.h"

#include <commctrl.h>
#include <objbase.h>
#include <psapi.h>

namespace {

namespace lips = kd::lips;
namespace proto = kd::proto;
using Microsoft::WRL::ComPtr;

double seconds() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

int install(const std::filesystem::path& root) {
    std::atomic<bool> cancel{false};
    double shown = -10;
    lips::Step last = lips::Step::Checking;
    const kd::Status st = lips::install(root, lips::scripts_dir(), [&](lips::Step step, uint64_t done, uint64_t total) {
        if (step == last && seconds() - shown < 5) return;
        shown = seconds();
        last = step;
        std::printf("%7.1f s  %s  %.0f of %.0f MB\n", seconds(),
                    step == lips::Step::Downloading ? "downloading" : step == lips::Step::Unpacking ? "unpacking" : "checking",
                    static_cast<double>(done) / 1e6, static_cast<double>(total) / 1e6);
        std::fflush(stdout);
    }, cancel);
    std::printf("%7.1f s  %s\n", seconds(), st.ok() ? "ready" : st.message().c_str());
    return st.ok() ? 0 : 1;
}

class Inbox {
public:
    void put(const proto::Message& m) {
        std::lock_guard lock(mu_);
        all_.push_back(m);
        cv_.notify_all();
    }
    void lost(const std::string& why) {
        std::lock_guard lock(mu_);
        lost_ = why;
        cv_.notify_all();
    }
    std::optional<proto::Message> next() {
        std::unique_lock lock(mu_);
        cv_.wait_for(lock, std::chrono::seconds(90), [&] { return !all_.empty() || !lost_.empty(); });
        if (all_.empty()) {
            std::printf("lost: %s\n", lost_.empty() ? "no answer" : lost_.c_str());
            return std::nullopt;
        }
        proto::Message m = std::move(all_.front());
        all_.pop_front();
        return m;
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<proto::Message> all_;
    std::string lost_;
};

HRESULT play(const std::filesystem::path& video, const kd::webcam::Viewer::Sink& sink,
             std::stop_token stop = {}) {
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    ComPtr<IMFSourceResolver> resolver;
    HRESULT hr = MFCreateSourceResolver(&resolver);
    if (FAILED(hr)) return hr;
    MF_OBJECT_TYPE type = MF_OBJECT_INVALID;
    ComPtr<IUnknown> object;
    hr = resolver->CreateObjectFromURL(video.c_str(), MF_RESOLUTION_MEDIASOURCE, nullptr, &type, &object);
    ComPtr<IMFMediaSource> source;
    if (SUCCEEDED(hr)) hr = object.As(&source);
    if (FAILED(hr)) return hr;
    std::atomic<kd::webcam::State> state{kd::webcam::State::Starting};
    std::optional<std::chrono::steady_clock::time_point> start;
    double first = 0;
    return kd::webcam::view_source(source.Get(), stop, state, [&](const kd::webcam::Picture& p) {
        if (!start) {
            start = std::chrono::steady_clock::now();
            first = p.seconds;
        }
        std::this_thread::sleep_until(*start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                   std::chrono::duration<double>(p.seconds - first)));
        sink(p);
    });
}

// ─── The guided window ──────────────────────────────────────────────────────────────────────
//
// The real window with a video as the camera, beyond the edge of the desktop, and pressed by a
// timer instead of a person. Each line of the script is "wait for this button text, then do that".

HHOOK g_hook = nullptr;

LRESULT CALLBACK keep_away(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_WINDOWPOSCHANGING) {
        auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        pos->x = GetSystemMetrics(SM_XVIRTUALSCREEN) - 4000;
        pos->flags = (pos->flags & ~SWP_NOMOVE) | SWP_NOACTIVATE;
    }
    return DefSubclassProc(h, msg, wp, lp);
}

HWND g_window = nullptr;

LRESULT CALLBACK on_window(int code, WPARAM wp, LPARAM lp) {
    wchar_t cls[64]{};
    if ((code == HCBT_CREATEWND || code == HCBT_ACTIVATE) &&
        GetClassNameW(reinterpret_cast<HWND>(wp), cls, 64) > 0 &&
        wcscmp(cls, L"kvit-dictate.lip-session") == 0) {
        if (code == HCBT_ACTIVATE) return 1;
        g_window = reinterpret_cast<HWND>(wp);
        SetWindowSubclass(g_window, keep_away, 1, 0);
    }
    return CallNextHookEx(g_hook, code, wp, lp);
}

struct Press {
    const wchar_t* when;  // the start of the main button's text, once it can be pressed
    int after_ms;         // and then this much later
    WPARAM key;           // 0 presses the right button (Pause, Close)
};
const Press* g_next = nullptr;
const Press* g_end = nullptr;
uint64_t g_due = 0;

void CALLBACK press(HWND, UINT, UINT_PTR, DWORD) {
    if (g_window == nullptr || g_next == g_end) return;
    HWND button = GetDlgItem(g_window, 100);
    wchar_t text[96]{};
    GetWindowTextW(button, text, 96);
    if (wcsncmp(text, g_next->when, wcslen(g_next->when)) != 0 || !IsWindowEnabled(button)) {
        g_due = 0;
        return;
    }
    if (g_due == 0) g_due = GetTickCount64() + static_cast<uint64_t>(g_next->after_ms);
    if (GetTickCount64() < g_due) return;
    g_due = 0;
    const Press now = *g_next++;
    std::printf("%6.2f s  [%ls] key %u\n", seconds(), text, static_cast<unsigned>(now.key));
    std::fflush(stdout);
    if (now.key == 0) {
        PostMessageW(g_window, WM_COMMAND, 102, 0);
    } else if (now.key == VK_RETURN) {
        PostMessageW(g_window, WM_COMMAND, 100, 0);
    } else {
        PostMessageW(g_window, WM_KEYDOWN, now.key, 1);
    }
}

void list(const std::filesystem::path& root) {
    for (const lips::SessionInfo& s : lips::list_sessions(root)) {
        std::printf("%6.2f s  %ls: %s, %d of %d%s, wrong %d -> %d of %d\n", seconds(),
                    s.folder.filename().c_str(), s.way.c_str(), s.recorded, s.lines,
                    s.finished ? ", finished" : "", s.before, s.after, s.words);
    }
}

int guided(const std::filesystem::path& root, const std::filesystem::path& video, bool tune) {
    g_hook = SetWindowsHookExW(WH_CBT, on_window, nullptr, GetCurrentThreadId());
    const UINT_PTR timer = SetTimer(nullptr, 0, 50, press);
    const auto open = [&](std::span<const Press> presses) {
        g_next = presses.data();
        g_end = g_next + presses.size();
        const bool learned = lips::show_session_window_with(
            reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)), 0, root, lips::scripts_dir(),
            [&](const kd::webcam::Viewer::Sink& sink, std::stop_token stop) {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                while (!stop.stop_requested()) {
                    if (FAILED(play(video, sink, stop))) break;
                }
                CoUninitialize();
            });
        g_window = nullptr;
        std::printf("%6.2f s  the window is closed, new model: %s\n", seconds(), learned ? "yes" : "no");
        list(root);
    };
    if (tune) {
        // A session with all its lines has to be there already.
        const Press again[] = {{L"Fine-tune", 0, VK_RETURN}, {L"Cancel", 20000, VK_RETURN},
                               {L"Fine-tune", 0, VK_RETURN}, {L"Close", 0, VK_RETURN}};
        open(again);
    } else {
        // Two lines, a try that is dropped, the second line again, a pause and one more line.
        const Press first[] = {
            {L"Open", 0, VK_RETURN},       {L"Space  \x00B7  Start", 300, VK_SPACE},
            {L"Space  \x00B7  Done", 3000, VK_SPACE}, {L"Space  \x00B7  Start", 300, VK_SPACE},
            {L"Space  \x00B7  Done", 3000, VK_SPACE}, {L"Space  \x00B7  Start", 300, VK_SPACE},
            {L"Space  \x00B7  Done", 1000, VK_ESCAPE}, {L"Space  \x00B7  Start", 300, VK_BACK},
            {L"Space  \x00B7  Start", 300, VK_SPACE}, {L"Space  \x00B7  Done", 3000, VK_SPACE},
            {L"Space  \x00B7  Start", 300, VK_SPACE}, {L"Space  \x00B7  Done", 200, VK_SPACE},
            {L"Space  \x00B7  Start", 300, 0},        {L"Go on with sentence 3", 0, 0}};
        open(first);
        const Press second[] = {{L"Go on with sentence 3", 0, VK_RETURN},
                                {L"Space  \x00B7  Start", 300, VK_SPACE},
                                {L"Space  \x00B7  Done", 3000, VK_SPACE},
                                {L"Space  \x00B7  Start", 300, 0},
                                {L"Go on with sentence 4", 0, 0}};
        open(second);
    }
    KillTimer(nullptr, timer);
    UnhookWindowsHookEx(g_hook);
    return 0;
}

int read(const std::filesystem::path& root, const std::filesystem::path& video,
         const std::filesystem::path& personal, const std::filesystem::path& save) {
    kd::SteadyClock clock;
    lips::LipReader reader(clock);
    Inbox inbox;
    lips::LipReader::Callbacks cb;
    cb.on_message = [&](const proto::Message& m) { inbox.put(m); };
    cb.on_lost = [&](const std::string& why) { inbox.lost(why); };
    lips::LipReader::Config cfg;
    cfg.root = root;
    cfg.scripts = lips::scripts_dir();
    cfg.personal = personal;
    if (const kd::Status st = reader.start(cfg, cb); !st.ok()) {
        std::printf("%s\n", st.message().c_str());
        return 1;
    }
    reader.send(proto::Message::of(proto::HelloMsg{}));
    for (;;) {
        const auto m = inbox.next();
        if (!m) return 1;
        if (const auto* r = m->get_if<proto::ReadyMsg>()) {
            std::printf("%6.2f s  ready: %s\n", seconds(), r->model.c_str());
            break;
        }
    }
    reader.watch(1000);  // one second of still lips, as in the published measurements
    proto::StartMsg start;
    start.session_id = "s1";
    reader.send(proto::Message::of(start));
    if (!save.empty()) {
        std::filesystem::create_directories(save);
        reader.save(save, true);
    }
    HRESULT played = S_OK;
    std::thread player([&] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        played = play(video, [&](const kd::webcam::Picture& p) { reader.feed(p); });
        proto::StopMsg stop;
        stop.session_id = "s1";
        std::printf("%6.2f s  the video is over (0x%08lx), %d unread\n", seconds(), played, reader.snapshot().unread);
        reader.send(proto::Message::of(stop));
    });
    int code = 1;
    while (const auto m = inbox.next()) {
        if (const auto* f = m->get_if<proto::FinalMsg>()) {
            const auto now = reader.snapshot();
            std::printf("%6.2f s  %s   [mouth %d px, contrast %d, %.0f fps]\n", seconds(), f->text.c_str(),
                        now.view.mouth_px, now.view.contrast, now.view.fps);
            std::fflush(stdout);
        } else if (m->get_if<proto::StoppedMsg>() != nullptr) {
            std::printf("%6.2f s  stopped\n", seconds());
            code = FAILED(played) ? 1 : 0;
            break;
        }
    }
    player.join();
    return code;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    kd::log::Config log;
    log.to_stderr = true;
    kd::log::init(log);
    const std::wstring what = argc > 2 ? argv[1] : L"";
    // The helper runs in a folder of its own, so every path has to be a full one.
    const auto full = [](const wchar_t* p) { return std::filesystem::absolute(p); };
    if ((what == L"session" && argc > 3) || (what == L"tune" && argc > 2)) {
        return guided(full(argv[2]), argc > 3 ? full(argv[3]) : std::filesystem::path(), what == L"tune");
    }
    if (what == L"install") return install(full(argv[2]));
    if (what == L"import" && argc > 3) {
        const auto r = lips::import_session(full(argv[2]), full(argv[3]));
        if (!r.is_ok()) std::printf("%s\n", r.status().message().c_str());
        list(full(argv[2]));
        return r.is_ok() ? 0 : 1;
    }
    if (what == L"read" && argc > 3) {
        return read(full(argv[2]), full(argv[3]), argc > 4 && *argv[4] ? full(argv[4]) : std::filesystem::path(),
                    argc > 5 ? full(argv[5]) : std::filesystem::path());
    }
    std::puts("kd_lip_check install ROOT | read ROOT VIDEO [PERSONAL.pt [SAVE]] | session ROOT VIDEO | tune ROOT | import ROOT FOLDER");
    return 2;
}
