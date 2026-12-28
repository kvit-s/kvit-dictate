// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// kvit-dictate.exe — tray, message loop, lifecycle.
//
// This file is the serialisation point. SessionMachine, CommitEngine, Injector, Overlay and the
// anchor bookkeeping are all single-threaded by design; three other threads exist (the hotkey
// hook, the WASAPI capture thread, the IPC I/O thread) and NONE of them touches those objects.
// They post to the message-only window and return immediately. That is not a style preference:
// a WH_KEYBOARD_LL callback that blocks is silently unhooked by Windows and the hotkey dies with
// no error at all (plan.md §1.8), and a WASAPI callback that blocks drops audio.
//
// The division of labour with session.cpp is worth stating, because it is easy to misread this
// file as "the logic lives here". It does not. SessionMachine decides; main.cpp *applies*. Every
// decision arrives as Outcome{verdict, to_send, effects} and this file's job is to execute the
// effects in order and write the messages. Anything that looks like a policy decision in here
// (when to inject, when to end a session, which messages are stale) is a bug — it belongs in the
// state machine where it is unit-tested without a window.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <deque>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <ctime>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "anchor.h"
#include "audio_capture.h"
#include "commit_engine.h"
#include "corpus.h"
#include "history.h"
#include "recordings.h"
#include "hotkey.h"
#include "normalizer.h"
#include "model_download.h"
#include "injector.h"
#include "ipc_client.h"
#include "lip_reader.h"
#include "lip_session.h"
#include "lip_setup.h"
#include "listening_note.h"
#include "speech_habits.h"
#include "translator.h"
#include "overlay.h"
#include "protocol.h"
#include "session.h"
#include "settings.h"
#include "target_wait.h"
#include "theme.h"
#include "tray_icon.h"
#include "updater.h"
#include "util/clock.h"
#include "util/json.h"
#include "util/log.h"
#include "util/utf8.h"

namespace {

// Match the per-user Run entry written by the installer. A ZIP copy may share
// settings with an installation, so only uncheck the entry for this executable.
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunName[] = L"kvit-dictate";

std::wstring startup_command() {
    return L"\"" + (kd::executable_directory() / L"kvit-dictate.exe").wstring() + L"\"";
}

bool starts_with_windows() {
    wchar_t value[1024]{};
    DWORD bytes = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunName, RRF_RT_REG_SZ, nullptr,
                        value, &bytes) == ERROR_SUCCESS &&
           _wcsicmp(value, startup_command().c_str()) == 0;
}

bool change_startup(bool enable) {
    if (!enable) {
        if (!starts_with_windows()) return true;
        return RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunName) == ERROR_SUCCESS;
    }
    const auto command = startup_command();
    return RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kRunName, REG_SZ, command.c_str(),
                           static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

// ─── Window messages ────────────────────────────────────────────────────────────────────────
//
// One per producer thread, all carrying "there is work in a queue" rather than the work itself.
// Passing a pointer through WPARAM would mean allocating on the producer thread and freeing on
// the consumer, and a dropped message would leak; a queue plus a wake-up cannot.

constexpr UINT kMsgIpcQueue    = WM_APP + 1;
constexpr UINT kMsgIpcState    = WM_APP + 2;
constexpr UINT kMsgAudioQueue  = WM_APP + 3;
constexpr UINT kMsgHotkeyQueue = WM_APP + 4;
constexpr UINT kMsgTray        = WM_APP + 5;
constexpr UINT kMsgShowSettings = WM_APP + 6;
constexpr UINT kMsgNormalized  = WM_APP + 7;
// The pill's post-submission buttons, posted from overlay_wndproc with the index in wParam.
constexpr UINT kMsgPillAction  = WM_APP + 8;
// The update threads (updater.h): something is in the UpdateMailbox.
constexpr UINT kMsgUpdate      = WM_APP + 9;
// Lip reading (lip_reader.h): the helper connected (wParam 0, the ConnState in lParam) or is gone
// (wParam 1). Not kMsgIpcState, because one of those can still arrive after a switch to the other
// input and must not be taken for news about this one.
constexpr UINT kMsgLips        = WM_APP + 10;

// The daily update check: the first one a couple of minutes after start, so it never competes
// with the model loading or with the first dictation, then once a day for as long as it runs.
constexpr UINT_PTR kUpdateTimer = 3;
constexpr UINT kUpdateFirstCheckMs = 2 * 60 * 1000;
constexpr UINT kUpdateIntervalMs = 24 * 60 * 60 * 1000;

constexpr UINT_PTR kTickTimer = 1;
constexpr UINT kTickIntervalMs = 50;  // drives the two silence timers and the commit cadence

// The seam between the pill's two halves (docs/editing.md §3), in the one place that decides
// where it is.
//
// The overlay concatenates settled text and unstable tail with no separator of its own, and
// committed text never ends in whitespace — plan.md §1.4 holds an utterance's trailing space back
// so `CommitOp::leading_space` can add it exactly once, on the side that knows a boundary
// happened. Without a space put back here the pill reads "…the configand restart".
//
// It is one function because it has two callers that must never disagree: render_preview() draws
// the join and settle_pending_tail() commits it (§3.3). If they drifted, the buffer would take
// text the user had not been shown — which is the exact promise that section is built on. Note
// what is unaffected either way: the space that reaches the *document* still comes from
// `leading_space`, so neither caller can double it.
void join_settled_and_tail(std::string_view settled, std::string_view tail, bool separate,
                           std::string& out) {
    out.clear();
    out.reserve(settled.size() + tail.size() + 1);
    out += settled;
    if (separate) out.push_back(' ');
    out += tail;
}

// docs/editing.md §10.1's heartbeat, on a timer of its own with a TIMERPROC rather than a window.
//
// The stamp in App::run() below is not enough, and the way it was not enough is worth keeping:
// the settings dialog pumps its own loop (settings.cpp, "modal by hand"), and while it was open
// the outer loop never turned, so the hook decided the UI thread was hung two seconds in and
// handed the keyboard back to the application. A session started with the settings window open
// then sent the user's Enter to the target and injected the dictated text after it — the exact
// ordering bug the commit key exists to prevent. MessageBoxW and TrackPopupMenu have the same
// shape, and so will the next nested loop somebody writes.
//
// A TIMERPROC is dispatched by DispatchMessageW itself, so it fires from inside every one of
// those pumps without any of them knowing this exists. That is the point: the property must not
// depend on remembering.
//
// It does NOT paper over a real stall — a UI thread blocked inside a single dispatch is not
// pumping at all, no WM_TIMER is delivered, and the latch trips as it should.
constexpr UINT_PTR kHeartbeatTimer = 2;
constexpr UINT kHeartbeatIntervalMs = 200;  // an order of magnitude inside InputFilter::kUiStaleMs

void CALLBACK heartbeat_timer_proc(HWND, UINT, UINT_PTR, DWORD) { kd::note_ui_alive(); }

// How long the target is held after `stop` while waiting for `final` and `stopped`. Generous
// because a real model's flush is not instant, finite because a child that never answers must not
// strand the session forever.
constexpr uint64_t kFinalizeGraceMs = 5000;

// The same for lip reading, which may have two sentences left to read at up to 3.5 s each on a
// fast PC. And for a press that waits for its model: 5.4 s on that PC, longer when the files come
// from a slow disk.
constexpr uint64_t kLipFinalizeGraceMs = 30000;
constexpr uint64_t kLipActivationWaitMs = 90000;
// Without "Keep the model loaded", its 2.2 GB of memory are given back after this long.
constexpr uint64_t kLipUnloadMs = 600000;

// How long a scrolled-back pill stays where the wheel left it before following the newest words
// again. Long enough to read the paragraph the user scrolled to, short enough that a notch they
// did not mean for the pill costs them a few seconds rather than the session.
constexpr uint64_t kScrollRepinMs = 6000;

// How often the undelivered buffer is written to disk while it is changing. The bound on what a
// crash can cost is this plus whatever has not been committed by the recogniser yet, and a
// second is far inside the gap between utterances.
constexpr uint64_t kRecoverySaveMs = 1000;

// `scheme://host:port` out of a URL, lowercased, or empty when there is no authority to take.
// Used for one question only: are the rewriter and the speech service the same machine, and
// therefore competing for it? See App::pump_normalize.
//
// Deliberately not a URL parser. Nothing downstream of this consumes the result — it decides
// whether to wait, and a comparison that is wrong in either direction costs a rewrite arriving a
// pause later or a pause earlier than it might have.
std::string url_authority(std::string_view url) {
    const size_t scheme = url.find("://");
    if (scheme == std::string_view::npos) return std::string();
    const size_t host = scheme + 3;
    const size_t end = url.find('/', host);
    std::string out(url.substr(0, end == std::string_view::npos ? url.size() : end));
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// How long a hotkey press waits for a model that is still loading before it is given up on. The
// protocol allows the sidecar 180 s to reach ready (docs/protocol.md §1.1 READY_TIMEOUT_MS), which
// is far too long to hold a microphone-shaped promise on screen; a model that has not loaded in
// this long is a problem to report, not to wait out. The slowest real load measured is 4155 ms
// (Windows speech, cold, before it was removed); Nemotron loads in about 0.7 s.
constexpr uint64_t kActivationWaitMs = 30000;

// How long docs/editing.md §4.4's one-line hint stays in the pill. "A couple of seconds", says
// §4.4, on the tick App already runs — no new timer, and deliberately not flag_violation(),
// which is a persistent mark on text that may be wrong (plan.md §1.4).
constexpr uint64_t kHintMs = 2500;

// How long the pill keeps saying that dictation could not happen — "Speech service cannot be
// reached (your-gpu-box.lan:10301)" — once nothing else needs it (docs/speech-service-down.md).
// Long enough to be read by somebody who looked back at the document first; the next hotkey press
// clears it sooner, and the tray keeps saying it until the next session starts.
constexpr uint64_t kNoticeMs = 10000;

// How long a hotkey press waits for a foreground window before the pill says that it is waiting.
constexpr uint64_t kNoForegroundNoteMs = 1000;

// Is this connection state one that still reaches IDLE on its own? The four states of a child
// coming up are; the three that mean a session is already in flight are handled before this is
// asked; DEAD is not, and waiting in it would be waiting for nothing.
bool connection_can_become_idle(kd::proto::ConnState s) noexcept {
    switch (s) {
        case kd::proto::ConnState::Spawning:
        case kd::proto::ConnState::Validating:
        case kd::proto::ConnState::Handshake:
        case kd::proto::ConnState::Loading:
            return true;
        case kd::proto::ConnState::Idle:
        case kd::proto::ConnState::Running:
        case kd::proto::ConnState::Finalizing:
        case kd::proto::ConnState::Cancelling:
        case kd::proto::ConnState::Dead:
            return false;
    }
    return false;  // unreachable; enumerated so a new value is a compiler warning
}

constexpr UINT kTrayId = 1;

// How many ticks between asking the registry whether the taskbar changed scheme. At kTickIntervalMs
// this is about two seconds — slow enough to be free, fast enough that nobody catches the icon in
// the old scheme. See App::poll_taskbar_theme for why this is a poll and not a message.
constexpr uint32_t kTrayThemePollTicks = 40;
constexpr UINT kMenuToggle = 100;
constexpr UINT kMenuSettings = 101;
constexpr UINT kMenuOpenLogs = 102;
constexpr UINT kMenuQuit = 103;
// corpus.h: the per-session opt-out. A fortnight of collection will contain a session
// nobody wants kept, and "delete it afterwards" is not a control anyone reaches in time.
constexpr UINT kMenuCorpusSkip = 104;
constexpr UINT kMenuCorpusOpen = 105;

// Hands back the text of the most recent delivered submission. The one control that answers
// "it said it typed it and the document is empty" — see settings.h, keep_last_submission.
constexpr UINT kMenuCopyLast = 106;

// history.h: every submission, as a page in the browser. Built from the corpus, so it is
// offered only where the corpus is being kept.
constexpr UINT kMenuHistory = 107;
// speech_habits.h: repeats, broken sentences and hedges by week, from the same corpus, so it is
// offered where the history is. 108 is kMenuCheckUpdates.
constexpr UINT kMenuSpeechHabits = 109;
constexpr UINT kMenuRecordings = 110;
constexpr UINT kMenuInputVoice = 111;
constexpr UINT kMenuInputLips = 112;
// 113 and 114 are kCommandPauseLips and kCommandMicrophoneCheck (settings.h).
constexpr UINT kMenuCopyPending = 115;
constexpr UINT kMenuClearText = 116;
// "Check for updates…", or "Install kvit-dictate X…" once a check found X. The settings dialog's
// button posts the same id, which is why it lives in settings.h.
constexpr UINT kMenuCheckUpdates = kd::kCommandCheckForUpdates;

// Where the corpus lives when the setting leaves it blank — the same default Corpus::open is
// handed by settings.cpp, spelled once for the two menu items that open it.
std::filesystem::path corpus_root(const kd::Settings& s) {
    return s.corpus.dir.empty() ? kd::default_settings_path().parent_path() / "corpus"
                                : s.corpus.dir;
}

// Builds one of the pages made from the corpus (history.h, speech_habits.h) and opens it in the
// browser. Off the UI thread: a corpus of a thousand sessions on a spinning disk takes a second
// or two to read, and that thread owns the keyboard hook, which Windows silently removes if it
// stops answering for that long. The worker touches nothing of App's — it has its own copy of
// the path — so it may outlive the click and even the menu without a lifetime to manage.
void open_corpus_page(std::filesystem::path root,
                      kd::Result<std::filesystem::path> (*write)(const std::filesystem::path&),
                      const char* what) {
    std::thread([root = std::move(root), write, what] {
        const HRESULT hr =
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const auto page = write(root);
        if (page.is_ok()) {
            ShellExecuteW(nullptr, L"open", page->wstring().c_str(), nullptr, nullptr,
                          SW_SHOWNORMAL);
        } else {
            KD_LOG_ERROR("could not build the %s: %s", what, page.status().message().c_str());
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    }).detach();
}

const wchar_t kWindowClass[] = L"kvit-dictate-message-window";
const wchar_t kSingleInstanceMutex[] = L"Local\\kvit-dictate-single-instance";

// A queued hotkey/mouse notification from the hook thread.
struct HookNote {
    enum class Kind : uint8_t {
        Activate, Finalize, Cancel, StopInput, LeftClick, Wheel, HookLost,
        Commit,          // Enter — docs/editing.md §4.3
        Edit,            // a keystroke the compose buffer claimed (§4.3)
        EditingBegan,    // the first edit key: close the microphone (§3.2)
        ResumeDictation, // the hotkey while editing: reopen it (§3.3)
        ForeignKey,      // §4.4's Ignore class: name the key in the pill and do nothing
        PillPointer,     // the mouse inside the pill (§5.2)
        DismissReview,   // any real input while the post-submission pill is up (overlay.h)
        OtherHotkey,     // the hotkey of the input that is not in use, during a dictation
    };
    Kind kind = Kind::Activate;
    kd::InputKind input = kd::InputKind::Voice;  // Activate only
    kd::StopInputReason reason = kd::StopInputReason::Keystroke;
    int32_t x = 0;
    int32_t y = 0;
    uintptr_t window = 0;
    uint64_t time_ms = 0;
    kd::EditPost edit{};
    kd::PillPost pill{};
};

std::wstring widen(std::string_view utf8) {
    std::wstring w;
    kd::utf8::to_utf16(utf8, w, nullptr);
    return w;
}

// Where `-m <module>` can be imported from.
//
// The sidecar package is deliberately **not** installed into any of the interpreters
// (server/README.md §2: the `mock` environment has nothing installed at all, which is the whole
// point of it), so the launcher has to put the directory *containing* the package on the child's
// PYTHONPATH. models.json cannot carry it, because that path is a property of where this build
// happens to live, not of the model.
//
// Two layouts, in order: the package beside the executable (a deployed tree), then `server/`
// under any ancestor (the source tree, where the exe sits in build-*/bin/<config>/).
std::filesystem::path find_sidecar_root(std::string_view module) {
    if (module.empty()) return {};
    const std::filesystem::path pkg = std::filesystem::path(module) / "__init__.py";
    std::error_code ec;
    std::filesystem::path dir = kd::executable_directory();
    for (int depth = 0; depth < 8 && !dir.empty(); ++depth) {
        if (std::filesystem::exists(dir / pkg, ec)) return dir;
        if (std::filesystem::exists(dir / "server" / pkg, ec)) return dir / "server";
        std::filesystem::path parent = dir.parent_path();
        if (parent == dir) break;  // the root; parent_path() of "C:\" is itself
        dir = std::move(parent);
    }
    return {};
}

bool env_names_equal(std::string_view a, std::string_view b) {
    // Windows environment variable names are case-insensitive. ASCII is enough here: the only
    // name this is asked about is PYTHONPATH.
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const char ca = (a[i] >= 'a' && a[i] <= 'z') ? static_cast<char>(a[i] - 32) : a[i];
        const char cb = (b[i] >= 'a' && b[i] <= 'z') ? static_cast<char>(b[i] - 32) : b[i];
        if (ca != cb) return false;
    }
    return true;
}

// ─── The application ────────────────────────────────────────────────────────────────────────

class App final : public kd::IHotkeyListener,
                  public kd::audio::IAudioSink,
                  public kd::anchor::IAnchorListener {
public:
    explicit App(HINSTANCE instance) : instance_(instance) {}

    bool startup();
    void shutdown();
    int run();

    // ── IHotkeyListener (hook thread — post only, never touch state) ────────────────────────
    void on_activate(kd::InputKind kind) override {
        post_hook(HookNote{HookNote::Kind::Activate, kind});
    }
    void on_other_hotkey() override { post_hook(HookNote{HookNote::Kind::OtherHotkey}); }
    void on_finalize() override { post_hook(HookNote{HookNote::Kind::Finalize}); }
    void on_cancel() override { post_hook(HookNote{HookNote::Kind::Cancel}); }
    void on_commit() override { post_hook(HookNote{HookNote::Kind::Commit}); }
    void on_edit(const kd::EditPost& p) override {
        HookNote n;
        n.kind = HookNote::Kind::Edit;
        n.edit = p;
        post_hook(n);
    }
    void on_editing_began() override { post_hook(HookNote{HookNote::Kind::EditingBegan}); }
    void on_resume_dictation() override { post_hook(HookNote{HookNote::Kind::ResumeDictation}); }
    void on_foreign_key(uint32_t vk, uint32_t mods) override {
        HookNote n;
        n.kind = HookNote::Kind::ForeignKey;
        n.edit.vk = vk;
        n.edit.mods = mods;
        post_hook(n);
    }
    void on_pill_pointer(const kd::PillPost& p) override {
        HookNote n;
        n.kind = HookNote::Kind::PillPointer;
        n.pill = p;
        post_hook(n);
    }
    void on_stop_input(kd::StopInputReason reason) override {
        HookNote n;
        n.kind = HookNote::Kind::StopInput;
        n.reason = reason;
        post_hook(n);
    }
    void on_left_click(int32_t x, int32_t y, uintptr_t window, uint64_t time_ms) override {
        HookNote n;
        n.kind = HookNote::Kind::LeftClick;
        n.x = x;
        n.y = y;
        n.window = window;
        n.time_ms = time_ms;
        post_hook(n);
    }
    void on_wheel() override { post_hook(HookNote{HookNote::Kind::Wheel}); }
    void on_dismiss_review() override { post_hook(HookNote{HookNote::Kind::DismissReview}); }
    void on_hook_lost() override { post_hook(HookNote{HookNote::Kind::HookLost}); }

    // ── IAudioSink (WASAPI thread — post only) ──────────────────────────────────────────────
    void on_audio(const kd::audio::AudioChunk& chunk) override;
    void on_discontinuity(uint32_t gap_ms, const char* reason) override;
    void on_device_change(const kd::audio::DeviceInfo& dev, bool device_lost) override;

    // ── IAnchorListener (anchor worker thread — post only) ──────────────────────────────────
    void on_anchor(const kd::anchor::Anchor& a) override;

private:
    static LRESULT CALLBACK wnd_proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

    void post_hook(const HookNote& n);
    void drain_hook_queue();
    void drain_ipc_queue();
    void drain_audio_queue();

    // `src` is the message being processed, if any. Effect::ApplyText names an action, not a
    // payload — the Outcome deliberately does not copy the message back to us — so the caller
    // that owns the message passes it through.
    void apply(const kd::SessionMachine::Outcome& o, const kd::proto::Message* src = nullptr);
    void apply_text(const kd::proto::Message& m);
    void perform_commit(const kd::CommitEngine::Result& r);
    bool submit_before_frame();
    void apply_overlay_mode();

    void begin_dictation(kd::InputKind kind);
    // False when no dictation came of the press and none will: the keyboard is let go again.
    bool try_dictation(kd::InputKind kind);
    // The press that is held until a model is loaded, or not any more.
    void hold_press(uint64_t wait_ms);
    void cancel_pending_activation();
    void drop_press(const char* why);  // the same, and the pill goes too
    void end_dictation(kd::LocalEvent why);
    void finish_dictation(const char* why);
    // Holds the display awake for as long as a session is running. See the definition for why a
    // dictation that types nothing looks exactly like an idle machine to Windows.
    void keep_display_awake(bool on);

    // ── The compose buffer (docs/editing.md) ────────────────────────────────────────────────
    //
    // True when the pill owns the keyboard for this session: the setting is on, which
    // Settings::normalise() only permits under Cadence::EndOfSession (§6.1). Read in one place
    // so that nothing downstream re-derives it and disagrees — §16's `min_confidence` shape.
    [[nodiscard]] bool composing() const noexcept;

    void apply_edit(const kd::EditPost& p);
    void begin_editing();      // §3.2: the microphone closes, at the device
    // docs/editing.md §3.3. The pill's unstable tail becomes settled text, now, on the user's
    // gesture rather than on a round trip. Returns false when there was nothing on screen to
    // settle, which is the one case that still has to wait for a `final`.
    bool settle_pending_tail();
    // True for a message belonging to an utterance settle_pending_tail() has already decided
    // the text of. The client owns that text now; the recogniser's opinion of it arrives too
    // late to be anything but a duplicate.
    [[nodiscard]] bool utterance_is_abandoned(uint64_t utterance_id) const;
    void resume_dictation();   // §3.3: it reopens, the caret moves to the end
    void show_foreign_key_hint(uint32_t vk, uint32_t mods);
    void apply_pill_pointer(const kd::PillPost& p);
    // Republish the pill's rectangle to the hook after every paint. docs/editing.md §16 calls
    // this the `last_voice_ms` shape: if the UI thread never publishes it, the slot reads zero,
    // every click is outside the pill, and the mouse silently reverts to ending the session —
    // with a green suite, because the tests write the rectangle themselves.
    void publish_pill_rect();
    // Pushes the buffer, the caret and the selection at the overlay together, because a caret
    // offset that arrives without the text it indexes is an offset into the previous frame.
    void push_edit_view();

    void pump_normalize();
    void drain_normalize_queue();
    void cancel_normalize();
    // Empties the compose buffer into the document, or onto the clipboard when the target is
    // gone. Safe to call with nothing buffered: it returns having done nothing.
    void flush_deferred_commits(const char* why);
    // Type the closing half of the dictation marker (settings.h, TextAffix), if one is owed.
    void close_affix(const char* why);
    // What the overlay should be showing right now, given the cadence. `tail` is the engine's
    // unstable text for the utterance in progress.
    void render_preview(std::string_view tail);
    void note_input_level(const kd::audio::AudioChunk& chunk);

    // ── Surviving anything that is not the user ending the session ──────────────────────────
    //
    // The user can opt into one plain-text file for each kind of recovery.
    [[nodiscard]] static std::filesystem::path recovery_path();

    // The last *delivered* submission, kept past delivery so it can be recovered when injection
    // reported success and nothing arrived. Separate file from recover.txt on purpose: that one
    // means "this text never got out" and its presence at startup is itself the signal, and
    // folding a delivered copy into it would make every launch claim a lost session.
    [[nodiscard]] static std::filesystem::path last_submission_path();
    void save_last_submission(std::string_view text);
    [[nodiscard]] bool load_last_submission(std::string& out) const;
    // Write the buffer, atomically. Nothing is ever appended: the file holds the current buffer
    // or it does not exist.
    void save_recovery();
    // Delete it. Called the instant the text is delivered, and when the user throws it away.
    void clear_recovery(const char* why);
    // At startup: hand back whatever an interrupted session left behind. Runs once.
    void recover_previous_session();
    // Are the rewriter and the speech service the same machine? Re-derived whenever either
    // address can have changed. See pump_normalize().
    void note_rewriter_host();
    // Start recording this session, if the user asked for a corpus and did not skip this one.
    void corpus_open();
    // What the corpus needs to know about a `partial` or `final` to be replayable offline.
    void corpus_note_text(const kd::proto::Message& m);
    void corpus_note_speech(const kd::proto::SpeechMsg& sp);
    // Push the microphone level and the transcriber's lag at the pill, and pick between
    // Listening and Speaking from the first of them. Called from the tick that already runs.
    void publish_listening_state();

    // release-plan.md §1: a shipped build connects to a server the user configured; it spawns
    // nothing. spawn_sidecar() is kept for the bench and for a source tree with a models.json,
    // and connect_server() is what runs when a server URL is set — which, in a shipped build, is
    // always, because the installer lays down no models.json.
#ifdef KD_ENABLE_SIDECAR_SPAWN
    bool spawn_sidecar();
#endif
    bool connect_server();
    bool start_engine();

    // ── The two inputs ──────────────────────────────────────────────────────────────────────
    //
    // Voice and lip reading have a hotkey each, and both engines can be loaded at once, so either
    // key starts at once. What each engine has of its own is here. Everything else in this class,
    // the pill, the target and the text among it, belongs to the one dictation there can be.
    struct Engine {
        std::unique_ptr<kd::SessionMachine> session;
        std::string model;    // once it is loaded
        std::wstring reason;  // what the tray says instead of the state's stock text, if anything
        kd::OverlayState state = kd::OverlayState::Idle;
        std::deque<kd::proto::Message> queue;  // under ipc_mutex_
    };
    Engine engines_[kd::kInputKinds];
    // The input in use. Lip reading from its press until its dictation, or the notice about it, is
    // over. Voice for the rest of the time, which is what the tray then shows.
    kd::InputKind input_ = kd::InputKind::Voice;
    // Set while news from one engine is dealt with, whichever input is in use: a voice connection
    // may come back during a lip reading dictation.
    std::optional<kd::InputKind> about_;
    class About {
    public:
        About(App& app, std::optional<kd::InputKind> kind)
            : app_(app), before_(std::exchange(app.about_, kind)) {}
        ~About() { app_.about_ = before_; }
        About(const About&) = delete;
        About& operator=(const About&) = delete;

    private:
        App& app_;
        std::optional<kd::InputKind> before_;
    };
    [[nodiscard]] kd::InputKind kind() const noexcept { return about_.value_or(input_); }
    [[nodiscard]] Engine& engine() noexcept { return engines_[static_cast<size_t>(kind())]; }
    [[nodiscard]] bool lips() const noexcept { return kind() == kd::InputKind::Lips; }
    // False for news about the engine that is not in use. It must not touch the dictation.
    [[nodiscard]] bool in_use() const noexcept { return kind() == input_; }
    void use(kd::InputKind kind);
    void show_no_server_state();
    void show_other_hotkey_hint();
    kd::Status install_hotkeys();

    // ── Lip reading (lip_reader.h) ──────────────────────────────────────────────────────────
    //
    // Downloaded, and with a webcam chosen. Until then its hotkey is not taken from Windows.
    [[nodiscard]] bool lips_ready() const;
    [[nodiscard]] kd::HotkeySpec lips_hotkey() const;
    bool start_lips();
    void stop_lips(const char* why, const wchar_t* reason = L"");
    // After the settings, the files or the camera may have changed: stop it, start it, or both.
    void sync_lips();
    void on_lips_lost();
    void pause_lips();  // until Settings closes: it is about to use the camera or the files
    // What the pill says about the camera, once per tick. publish_listening_state() for voice.
    void publish_lip_state();
    // Enter, or the end of a hold, while a sentence is not read yet. The camera closes and the
    // text is shown first, so that nothing is typed that the person has not seen. False when there
    // is nothing to wait for and the session can end.
    bool show_unread_first();
    std::unique_ptr<kd::lips::LipReader> lips_;
    bool lips_paused_ = false;
    bool settings_lips_page_ = false;      // open Settings on the Lip reading page
    // What it was started with, and when it was last used.
    std::filesystem::path lips_personal_;  // the fine-tuned model, or empty
    std::string lips_camera_id_;
    uint32_t lips_pause_ms_ = 0;
    uint64_t lips_used_ms_ = 0;
    std::string lips_problem_;      // why it is not running, in words for the person
    std::string lips_lost_;         // the same, written by the helper's thread under ipc_mutex_
    bool review_first_ = false;     // show_unread_first() is holding the session
    uint64_t lips_moving_ms_ = 0;   // when the session was last told that somebody is speaking
    kd::webcam::State lips_camera_ = kd::webcam::State::Off;  // as last logged

    // The device of the chosen input: the microphone, or the camera.
    kd::Status open_input();
    void close_input();
    [[nodiscard]] bool has_local_sidecar_option() const {
        if (settings_.server.mode == kd::ServerMode::ThisPc)
            return kd::verify_model_dir(kd::nemotron_en_catalog_model(),
                                        kd::default_nemotron_model_dir(), false).ok();
        if (settings_.server.configured()) return true;
#ifdef KD_ENABLE_SIDECAR_SPAWN
        return !manifest_.models.empty();
#else
        return false;
#endif
    }
    kd::Result<std::wstring> resolve_server_url();
    // What is being talked to, for a log line or a corpus record: the address, or — on this PC,
    // where `server.url` is a leftover from another mode — the name of the backend.
    [[nodiscard]] std::string server_label() const {
        return settings_.server.mode == kd::ServerMode::ThisPc ? std::string("this-pc:nemotron")
                                                               : settings_.server.url;
    }
    void schedule_reconnect();
    void on_conn_state(kd::proto::ConnState s);
    void on_sidecar_lost();

    void show_settings();
    // Show the notification once. Subsequent hotkeys still reopen Settings.
    void show_no_server_notice();

    // ── When dictation could not happen (docs/speech-service-down.md) ───────────────────────
    //
    // The pill used to say nothing in three of these cases: a press while the connection was
    // down opened no pill at all, a session the service cut short hid its pill in the same
    // millisecond that it named the failure, and a held press that was dropped left "Loading
    // model…" on screen. All three now go through show_notice(), which says it in one line and
    // goes away on its own.
    //
    // `line` empty means the Error state's own label, "Dictation stopped".
    void show_notice(const std::string& line);
    void expire_notice();
    // The line for the current problem: the speech service's, when that is what failed, else
    // empty (the Error state's label).
    [[nodiscard]] std::string notice_line(bool retrying) const;
    uint64_t notice_expires_ms_ = 0;
    // The translator's last `service_unreachable`, verbatim, for the log and the tray. Cleared
    // when the service answers again: `ready`, or words in a `partial` or `final`.
    std::string service_problem_;
    // A session ended because the service did not answer; finish_dictation() shows the notice
    // once it has torn the session down, instead of hiding the pill.
    bool notice_after_session_ = false;
    bool no_server_notice_shown_ = false;

    // ─── Updates (updater.h) ────────────────────────────────────────────────────────────────
    //
    // The checks and the dialogs run on threads of their own, because this thread owns the
    // keyboard hook. They report through the mailbox and a kMsgUpdate wake-up, and the mailbox
    // is shared rather than a member so a thread that outlives this object writes to memory that
    // still exists.
    struct UpdateMailbox {
        std::mutex mu;
        std::optional<kd::update::Release> found;  // a background check found this
        std::optional<std::pair<std::filesystem::path, kd::update::InstallKind>> ready;
        std::atomic<bool> checking{false};     // a background check is in flight
        std::atomic<bool> interactive{false};  // the update dialogs are up
    };
    std::shared_ptr<UpdateMailbox> update_box_ = std::make_shared<UpdateMailbox>();
    std::optional<kd::update::Release> available_update_;
    std::string announced_update_;  // the tag the tray notification was shown for, once per run
    bool update_balloon_ = false;   // the balloon on screen is the update one, not another
    // Downloaded, verified, agreed to — and held while a dictation is in progress, because
    // quitting in the middle of one would lose its uncommitted text.
    std::optional<std::pair<std::filesystem::path, kd::update::InstallKind>> pending_install_;
    void schedule_update_check(UINT delay_ms);
    void start_background_update_check();
    void start_update_flow();
    void drain_update_mailbox();
    void try_install_pending();
    void apply_settings(kd::Settings next);

    void set_tray_state(kd::OverlayState s);
    void update_tray();
    void poll_taskbar_theme();
    void show_tray_menu();

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HANDLE instance_mutex_ = nullptr;
    bool tray_added_ = false;
    bool quitting_ = false;

    kd::Settings settings_;
    kd::ModelManifest manifest_;
    kd::SteadyClock clock_;

    std::unique_ptr<kd::CommitEngine> commit_;
    std::unique_ptr<kd::Injector> injector_;
    std::unique_ptr<kd::IpcClient> ipc_;

    // The other half of the application, when `server.mode` is Local. Owns a job object, so the
    // child dies with this process however this process ends — including a crash, where no
    // cleanup code of ours runs at all (translator.h).
    kd::Translator translator_;
    std::unique_ptr<kd::audio::AudioCapture> capture_;
    std::unique_ptr<kd::HotkeyManager> hotkey_;
    std::unique_ptr<kd::Overlay> overlay_;

    std::unique_ptr<kd::anchor::IScreenCapture> screen_capture_;
    std::unique_ptr<kd::anchor::ICaretProvider> caret_provider_;
    std::unique_ptr<kd::anchor::AnchorEstimator> anchor_;

    std::optional<kd::TargetIdentity> target_;

    // Cadence::EndOfSession: committed ops accumulate here instead of going straight into the
    // document, and `flush_deferred_commits` empties it exactly once per session. It holds the
    // TEXT rather than the ops because that is all the injector needs, and because the leading
    // space between utterances is decided by `CommitOp::leading_space` in the one place that
    // already decides it (plan.md §1.6) rather than re-derived later from a list of ops.
    //
    // docs/editing.md §3: the settled region — text the commit engine has finalised and handed
    // over under Cadence::EndOfSession. Complete, not going to change on its own, and the only
    // region the caret can occupy. The unstable tail is deliberately *not* in here; because it
    // is absent, the buffer's own caret clamp is §3's freeze rule in its entirety.
    //
    // It replaces a plain std::string, and with no editing it behaves as one: append at the end,
    // take it all at the end of the session.
    kd::EditBuffer edit_;

    // The rewriter (normalizer.h). Only ever touches `edit_`, only under Cadence::EndOfSession,
    // and never after the user has started editing.
    std::unique_ptr<kd::Normalizer> normalizer_;
    // Bytes at the front of `edit_` that are finished with — rewritten, or left as spoken
    // because the request failed or the guard refused it. Everything after this offset is raw
    // and waiting its turn.
    size_t normalize_settled_bytes_ = 0;
    // The committed chunks living after that offset, oldest first, each exactly as it was
    // appended to `edit_`. The front one is in flight whenever `normalize_pending_id_` is
    // non-zero, and nothing but `drain_normalize_queue` ever pops it.
    //
    // **One chunk per request, not the whole buffer per request**, and that is the whole of this
    // feature. Sending the buffer meant every answer was superseded by the next utterance while
    // the speaker kept talking (`drain_normalize_queue`'s "the buffer grew while it was in
    // flight"), so in a continuous dictation the rewrite landed exactly once — at the end — and
    // everything the user watched accumulate until then was raw. A chunk, by contrast, is closed
    // the moment it arrives: the commit engine is several sentences behind the live tail by
    // then, so nothing can arrive later that changes it, its answer can never be stale, and it
    // lands rewritten as it is committed.
    //
    // It also retires the raw baseline the whole-buffer form needed. A rewriter is not
    // idempotent, and the rule that its own output is never sent back to it is structural here:
    // a chunk leaves this queue when it has been through the model, and nothing puts it back.
    std::deque<std::string> normalize_chunks_;
    uint64_t normalize_pending_id_ = 0;
    // Exactly what went out for the chunk in flight: the front chunk minus its leading
    // whitespace. plan.md §1.6's space between utterances is the pill's, not the model's — send
    // it and it comes back eaten, and two utterances run into one word.
    std::string normalize_sent_;
    // Cleared for the session the moment the user edits. Their text is authoritative and a
    // rewrite arriving afterwards would silently discard the correction they just made.
    bool normalize_active_ = false;
    // `stopped` arrived with rewriting still outstanding. The target is held (it already is,
    // for `final`) until the queue drains or the finalize grace expires, because the last
    // utterance of a session is otherwise the one utterance that never gets normalized.
    bool finish_awaiting_normalize_ = false;
    std::mutex normalize_mutex_;
    std::vector<kd::Normalizer::Result> normalize_queue_;

    // Which of the two states this session is in (§1). Dictating: the microphone is open and
    // speech is appended. Editing: the microphone is **closed** and the buffer is a text field.
    bool editing_ = false;
    uint64_t editing_began_ms_ = 0;   // for the resume `discontinuity` (§3.3)

    // §4.4's hint line, expired on the tick App already runs. Not flag_violation(): a violation
    // is a persistent mark on text that may be wrong (plan.md §1.4), and this is neither
    // persistent nor about the text.
    uint64_t hint_expires_ms_ = 0;

    // The icon currently in the notification area, and the taskbar scheme it was drawn for.
    // Owned here: tray_icon.h's icons are ours to destroy, and the old one is only released
    // *after* the shell has been handed its replacement.
    HICON tray_icon_ = nullptr;
    bool tray_icon_dark_ = false;
    uint32_t tray_theme_tick_ = 0;
    // What apply_overlay_mode() last pushed to the overlay, so the transition is logged
    // once rather than on every tick that carries an anchor.
    kd::OverlayMode overlay_mode_applied_ = kd::OverlayMode::Hidden;
    bool audio_running_ = false;    // open_input() was called and close_input() was not
    bool display_awake_ = false;    // an ES_DISPLAY_REQUIRED request is outstanding
    unsigned respawn_attempts_ = 0;

    // ── The no-server state (docs/protocol.md §10.6, release-plan.md §2.3) ──────────────────
    //
    // Not an error path. It is what every fresh install looks like and what every user sees when
    // the machine hosting their server is switched off, so it is a state with its own words
    // rather than a silence.
    bool no_server_ = false;
    // Monotonic ms at which to try connecting again; 0 = not scheduled. Exponential between
    // settings_.server.reconnect_initial_ms and reconnect_max_ms.
    uint64_t reconnect_at_ms_ = 0;
    uint32_t reconnect_delay_ms_ = 0;

    // The last transport fault, so the tray can say which of the four network failures it was.
    // Written on the I/O thread under `ipc_mutex_`, read on the UI thread.
    std::string last_transport_error_;
    kd::proto::ErrorCode last_transport_code_ = kd::proto::ErrorCode::internal_error;
    bool sidecar_respawn_ = false;  // this spawn is §10.3's recovery, not the first launch
    bool settings_open_ = false;
    bool checking_microphone_ = false;
    bool finalizing_ = false;       // `stop` is out; the target is held until `stopped`
    uint64_t finalize_deadline_ms_ = 0;

    // A hotkey press that arrived before the model was ready, held until it is (§10.2 allows
    // `start` only from IDLE). Windows speech, now removed, made this reachable: it took ~4.2 s
    // to load, long enough that pressing the hotkey inside it was the normal case. Nemotron's
    // first load is ~0.7 s, so it is a race now, and still handled.
    bool activation_pending_ = false;
    uint64_t activation_deadline_ms_ = 0;
    // When a hotkey press first found no foreground window; 0 when none is waiting for one.
    uint64_t no_foreground_since_ms_ = 0;

    std::mutex ipc_mutex_;
    std::mutex audio_mutex_;
    std::vector<int16_t> audio_queue_;

    // The buffer has changed since it was last written to disk. Set at every mutation site and
    // consumed by the tick, so a burst of edits costs one write rather than one write each.
    bool recovery_dirty_ = false;
    // Everything this session actually put into the document, accumulated so the streaming
    // cadences have a "last dictation" worth recovering. Under Cadence::EndOfSession the whole
    // text arrives as one flush and this stays empty; under Immediate it is the only way to get
    // back a session rather than its last word.
    std::string session_delivered_;
    // A failed paste must never replace a user's clipboard without a Copy command.
    std::string undelivered_;
    bool delivery_failed_ = false;
    std::optional<kd::TargetIdentity> undelivered_target_;
    void offer_copy(std::string text, std::optional<kd::TargetIdentity> target);
    // The pill with the unsent text's buttons. It stays until one is pressed or the next session.
    void show_undelivered(const char* line);

    // Text whose window was not in front when it was due. It goes in as soon as the window is
    // back, for up to kd::kTargetAwayMs; after that the pill offers it.
    struct Delivery {
        std::string text;
        kd::TargetIdentity target;
        kd::DeliveryWait wait;
    };
    std::optional<Delivery> delivery_;
    kd::TargetAbsence target_absence_;
    void start_delivery(std::string text, const kd::TargetIdentity& target);
    void pump_delivery();
    void drop_delivery();  // and the pill that says it is waiting
    void show_waiting();
    kd::InjectStatus deliver(const std::string& text, const kd::TargetIdentity& target,
                             const char* why);
    [[nodiscard]] kd::InjectConfig inject_config_for(const std::string& process_name) const;
    void clear_saved_text(bool pending, bool delivered);

    // ── The post-submission review (overlay.h, "Post-submission actions") ───────────────────
    //
    // Keep the text in memory while Copy and retry are available.
    enum class ReviewAction : uint8_t {
        Copy,          // put it on the clipboard and leave it there
        TypeAgain,     // SendInput, because the clipboard path is what just failed
        CopyAndPaste,  // clipboard, because SendInput is what just failed
        SendUnsent,    // the text never went in: bring its window back and insert it
        Close,         // leave it in the tray menu
    };
    struct Review {
        std::string text;
        kd::InjectMethod method = kd::InjectMethod::SendInput;
        kd::TargetIdentity target{};
        std::string process_name;
        bool unsent = false;  // nothing was inserted; show_undelivered() put this up
    };
    std::optional<Review> review_;
    std::vector<ReviewAction> review_actions_;

    void begin_review(const std::string& text, const kd::InjectResult& res,
                      const kd::TargetIdentity& target);
    void end_review(const char* why);
    void apply_review_action(size_t index);
    void remember_app_policy(kd::InjectMethod worked, const char* why);
    void save_settings_now(const char* why);
    uint64_t recovery_saved_ms_ = 0;

    // What the pill's note line says about listening (listening_note.h): fed the meter on every
    // tick, the newest words as they arrive, and the translator's `speech` reports. Only
    // publish_listening_state() reads its answer.
    kd::ListeningWatch listening_;
    // The last "not hearing you" answer, so the log says when it changed rather than every tick.
    bool not_hearing_shown_ = false;

    // corpus.h. Recording is per session and only when `privacy.corpus.enabled`; `corpus_skip_`
    // is the per-session opt-out from the tray, which survives until the session ends and is
    // then cleared — a "don't record this one" that silently became "don't record ever" would be
    // the worse of the two mistakes, and so would its opposite.
    kd::Corpus corpus_;
    bool corpus_skip_ = false;
    kd::webcam::State camera_state_ = kd::webcam::State::Off;

    // The opening half of the dictation marker has been typed into this session's target and
    // the closing half has not (settings.h, TextAffix). Only ever true under a streaming
    // cadence: `Cadence::EndOfSession` has the whole text at once and wraps it in one step, in
    // flush_deferred_commits(), so it never opens anything it has to remember to close.
    bool affix_open_ = false;

    // Is the recogniser mid-utterance? True from a `partial` until the `final` that closes it.
    // Read only by pump_normalize(), and only when the rewriter is on the same host.
    bool asr_utterance_open_ = false;

    // ── What is on screen, and who owns it (docs/editing.md §3.3) ───────────────────────────
    //
    // The engine's unstable tail as the pill last drew it, and the utterance it belongs to. Kept
    // because the pill is the only place this text exists — the engine recomputes it per
    // message and `edit_` deliberately does not hold it — and settle_pending_tail() has to be
    // able to answer "what does the screen say" without a round trip.
    std::string pending_tail_;
    uint64_t pending_tail_utterance_ = 0;

    // The highest utterance whose text the user has already been given. Zero means none. Every
    // `partial` and `final` at or below it is dropped: its words are in `edit_` under the user's
    // hand, and applying the recogniser's later opinion of them would either duplicate the text
    // or rewrite what they are in the middle of correcting.
    uint64_t abandoned_utterance_ = 0;
    // Do `normalizer.url` and `server.url` name the same host and port? Resolved once at
    // startup; see pump_normalize() for what it gates.
    bool rewriter_shares_the_speech_host_ = false;

    // When the wheel last moved the pill's view, or 0 when the view is following the newest
    // words. See the tick that consumes it for why an unpinned view has to expire.
    uint64_t scroll_touched_ms_ = 0;

    // The microphone's own level, 0 to 1, written by the capture thread and read by the UI
    // thread's tick. See note_input_level() for why this exists at all.
    std::atomic<float> input_level_{0.0f};
    std::mutex hook_mutex_;
    std::deque<HookNote> hook_queue_;
    std::atomic<bool> anchor_dirty_{false};
    std::mutex anchor_mutex_;
    std::optional<kd::anchor::Anchor> latest_anchor_;
};

App* g_app = nullptr;

// ─── Producer-side posts ────────────────────────────────────────────────────────────────────

void App::post_hook(const HookNote& n) {
    {
        std::lock_guard<std::mutex> lock(hook_mutex_);
        hook_queue_.push_back(n);
    }
    // PostMessage, never SendMessage: SendMessage would block the hook callback until the UI
    // thread answered, which is the exact stall that gets a low-level hook unhooked.
    if (hwnd_ != nullptr) PostMessageW(hwnd_, kMsgHotkeyQueue, 0, 0);
}

void App::on_audio(const kd::audio::AudioChunk& chunk) {
    {
        std::lock_guard<std::mutex> lock(audio_mutex_);
        audio_queue_.insert(audio_queue_.end(), chunk.samples, chunk.samples + chunk.count);
    }
    note_input_level(chunk);
    // The same samples that go on the wire, on the capture thread that already owns them. This
    // is the one call here that touches the corpus, and `Corpus` is documented as expecting
    // exactly that: one writer for the audio, the UI thread for everything else.
    corpus_.append_audio(chunk.samples, chunk.count, chunk.qpc_first_sample);
    if (hwnd_ != nullptr) PostMessageW(hwnd_, kMsgAudioQueue, 0, 0);
}

// The one thing the pill can say about the microphone that does not depend on the network.
//
// plan.md §1.6 requires listening state to be unambiguous, and it was not: the only evidence the
// device was open was a static six-pixel dot, so a stalled transcriber, a muted headset and a
// dead sidecar were the same picture — no words appearing. Reported exactly that way ("I speak,
// but I don't see. I don't even see if I'm being listened to").
//
// Peak rather than RMS, on the chunk the capture thread is already holding: a speaking voice is
// mostly gaps, and an RMS over a 10 ms chunk spends much of a sentence near the noise floor even
// while the speaker is perfectly audible. Peak tracks syllables, which is what the eye is
// looking for.
//
// Fast attack, slow release, because a meter is read as reassurance rather than measured: it has
// to reach full height on the first syllable and fall smoothly enough that ordinary speech keeps
// it alive between words rather than strobing at the syllable rate.
void App::note_input_level(const kd::audio::AudioChunk& chunk) {
    const float previous = input_level_.load(std::memory_order_relaxed);
    input_level_.store(kd::audio::input_level(chunk, previous), std::memory_order_relaxed);
}

void App::on_discontinuity(uint32_t gap_ms, const char* reason) {
    // plan.md §1.6 and docs §6.1: a WASAPI glitch is reported, never papered over. Padding or
    // splicing hands the decoder a lie it cannot detect.
    KD_LOG_WARN("audio discontinuity: %u ms (%s)", gap_ms, reason != nullptr ? reason : "?");
    if (engine().session != nullptr && hwnd_ != nullptr) {
        PostMessageW(hwnd_, kMsgHotkeyQueue, 0, 0);  // wake the loop; the tick applies the event
    }
}

void App::on_device_change(const kd::audio::DeviceInfo& dev, bool device_lost) {
    (void)dev;
    if (device_lost) {
        KD_LOG_WARN("capture device lost; ending the session rather than recording silence");
        if (hwnd_ != nullptr) PostMessageW(hwnd_, kMsgHotkeyQueue, 0, 0);
    }
}

void App::on_anchor(const kd::anchor::Anchor& a) {
    {
        std::lock_guard<std::mutex> lock(anchor_mutex_);
        latest_anchor_ = a;
    }
    anchor_dirty_.store(true, std::memory_order_release);
}

// ─── Startup ────────────────────────────────────────────────────────────────────────────────

bool App::startup() {
    // One instance. A second launch raises the first's settings dialog rather than exiting
    // silently, because a tray app that appears to do nothing when double-clicked reads as
    // broken.
    instance_mutex_ = CreateMutexW(nullptr, TRUE, kSingleInstanceMutex);
    if (instance_mutex_ != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
        // FindWindowExW with HWND_MESSAGE as the parent, not FindWindowW: a message-only window is
        // not a child of the desktop and the top-level search never sees it. FindWindowW returns
        // null here every time, which would make a second launch exit in silence — precisely the
        // "double-click does nothing, so it must be broken" outcome this branch exists to avoid.
        if (HWND existing = FindWindowExW(HWND_MESSAGE, nullptr, kWindowClass, nullptr)) {
            PostMessageW(existing, kMsgShowSettings, 0, 0);
        }
        return false;
    }

    const std::filesystem::path settings_path = kd::default_settings_path();
    if (auto loaded = kd::load_settings(settings_path); loaded) {
        settings_ = loaded.value();
    } else {
        // A missing file is the first run, not a failure. A malformed one IS a failure, and we
        // say so rather than silently reverting to defaults the user did not choose.
        KD_LOG_WARN("settings: %s — using defaults", loaded.status().message().c_str());
    }
    settings_.normalise();
    settings_.start_with_windows = starts_with_windows();
    if (const kd::Status st = settings_.validate(); !st.ok()) {
        MessageBoxW(nullptr, widen(st.message()).c_str(), L"kvit-dictate — settings",
                    MB_OK | MB_ICONERROR);
        return false;
    }

    kd::log::Config log_cfg;
    log_cfg.level = settings_.log_level;
    if (settings_.diagnostics_file_enabled) {
        // Opt-in only (plan.md §1.9): a diagnostics file records window titles and process names,
        // which is close enough to the transcript line that it is off by default. The setting is
        // parsed and offered in the dialog, so it has to actually reach the logger — an opt-in
        // that silently does nothing is worse than no switch at all.
        log_cfg.file = kd::default_log_directory() / L"kvit-dictate.log";
    }
    kd::log::init(log_cfg);
    kd::log::set_transcript_policy(settings_.transcript);

    const std::filesystem::path manifest_path = kd::executable_directory() / "models.json";
    if (auto m = kd::load_model_manifest(manifest_path); m) {
        manifest_ = m.value();
    } else {
        KD_LOG_ERROR("models.json: %s", m.status().message().c_str());
    }
    // A first run has no settings.json, so nothing has chosen a model yet; models.json's
    // `default_model` *is* that choice. Without this, the first launch resolves the empty id,
    // reports "no model is selected" and never starts a sidecar at all.
    if (settings_.model_id.empty()) settings_.model_id = manifest_.default_model;

    // Before the first window of any kind: theme.h is explicit that a control created before
    // the process is opted in stays light, and this is also what makes the tray's popup menu
    // follow the scheme — a menu is drawn by the system from a cache built at first use, so
    // there is no later moment at which it can be fixed.
    kd::theme::init_app_dark_mode();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &App::wnd_proc;
    wc.hInstance = instance_;
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);

    // HWND_MESSAGE: a message-only window. It is never visible, never activated, and cannot
    // steal focus from the target we are about to type into.
    hwnd_ = CreateWindowExW(0, kWindowClass, L"kvit-dictate", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                            instance_, this);
    if (hwnd_ == nullptr) return false;

    for (Engine& e : engines_) e.session = std::make_unique<kd::SessionMachine>(clock_, settings_.session);
    commit_ = std::make_unique<kd::CommitEngine>(clock_, settings_.stability_in_effect(input_));
    injector_ = std::make_unique<kd::Injector>(settings_.inject);
    ipc_ = std::make_unique<kd::IpcClient>();
    lips_ = std::make_unique<kd::lips::LipReader>(clock_);
    capture_ = std::make_unique<kd::audio::AudioCapture>();
    hotkey_ = std::make_unique<kd::HotkeyManager>();

    overlay_ = std::make_unique<kd::Overlay>();
    if (const kd::Status st = overlay_->create(reinterpret_cast<uintptr_t>(instance_),
                                               settings_.overlay_style);
        !st.ok()) {
        // A missing overlay is a degraded mode, not a dead app: injection still works and the
        // user still gets their text. Say so once and continue.
        KD_LOG_ERROR("overlay unavailable (%s) — continuing without a preview",
                     st.message().c_str());
        overlay_.reset();
    } else {
        // No anchor yet, so this resolves to the configured fallback rather than Inline. That is
        // the contract in anchor.h: current_fallback() is consulted when current() is absent.
        apply_overlay_mode();
        overlay_->set_capture_excluded(settings_.overlay_hide_from_capture);
        // Where the pill posts a click on a post-submission button. Set once, here, so the
        // overlay never has to know what an App is.
        overlay_->set_action_target(reinterpret_cast<uintptr_t>(hwnd_), kMsgPillAction);
    }

    screen_capture_ = kd::anchor::make_bitblt_capture(true);
    caret_provider_ = kd::anchor::make_gui_thread_caret_provider();
    anchor_ = std::make_unique<kd::anchor::AnchorEstimator>(settings_.anchor, screen_capture_.get(),
                                                           caret_provider_.get(), this);
    if (const kd::Status st = anchor_->start(); !st.ok()) {
        KD_LOG_WARN("anchor estimator did not start (%s); the overlay will use its fallback",
                    st.message().c_str());
    }

    // plan.md §1.8: "Our own SendInput traffic must never stop the session producing it." The
    // injector stamps every synthetic event with a per-process random dwExtraInfo; the filter
    // ignores events carrying it. Wired here rather than inside either module, because the hook
    // must not depend on the thing it is filtering out. Without this, the first injected
    // character stops the session that produced it.
    hotkey_->set_injection_mark(kd::injection_mark().extra_info);

    // Said out loud at startup, because the way this feature disappears is silent.
    // docs/editing.md §16: `editing.enabled` defaults to true and Cadence::Immediate is still the
    // default in commit_engine.h, so a user who has changed nothing has a compose buffer that
    // parses, validates, round-trips through settings.json — and is off. That is
    // `min_confidence` and `is_usable()` verbatim, and one line in the log is the difference
    // between "the pill will not let me edit" and an hour of looking for the bug.
    KD_LOG_INFO("compose buffer: %s (cadence=%s, mouse=%d, on_foreign_key=%s)",
                settings_.editing_in_effect(kd::InputKind::Voice).enabled ? "ENABLED"
                                                      : "off - it needs cadence=end-of-session",
                kd::to_string(settings_.stability.cadence), settings_.editing.mouse ? 1 : 0,
                kd::to_string(settings_.editing.on_foreign_key));

    if (const kd::Status st = install_hotkeys(); !st.ok()) {
        MessageBoxW(hwnd_,
                    L"The global hotkey could not be installed. Another program may already own "
                    L"it, or a security product may be blocking low-level keyboard hooks.",
                    L"kvit-dictate", MB_OK | MB_ICONWARNING);
    }

    // The rewriter. Started even when disabled — start() is cheap, the worker parks on a
    // condition variable, and request() refuses while `enabled` is false — so that turning it on
    // in the settings dialog needs no lifecycle handling beyond set_config().
    normalizer_ = std::make_unique<kd::Normalizer>();
    {
        kd::Normalizer::Callbacks ncb;
        // Worker thread. Enqueue and wake; decide nothing here — EditBuffer is single-threaded
        // by design (edit_buffer.h) and the UI thread is the only one allowed to touch it.
        ncb.on_result = [this](kd::Normalizer::Result r) {
            {
                std::lock_guard<std::mutex> lock(normalize_mutex_);
                normalize_queue_.push_back(std::move(r));
            }
            PostMessageW(hwnd_, kMsgNormalized, 0, 0);
        };
        if (const kd::Status st = normalizer_->start(settings_.normalizer, std::move(ncb));
            !st.ok()) {
            // Not fatal, and deliberately not a message box: a normalizer that will not start is
            // a machine that dictates without it, which is the shipped default anyway.
            KD_LOG_ERROR("normalizer disabled: %s", st.to_string().c_str());
        }
    }
    note_rewriter_host();

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayId;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = kMsgTray;
    // Drawn, not loaded: see tray_icon.h. A failure to draw it is not a reason to have no tray
    // icon at all, so the stock application icon remains the fallback — which is what this
    // showed before there was a microphone to show.
    tray_icon_dark_ = kd::theme::taskbar_prefers_dark();
    tray_icon_ = reinterpret_cast<HICON>(
        kd::make_tray_icon(kd::OverlayState::Idle, tray_icon_dark_));
    nid.hIcon = tray_icon_ != nullptr ? tray_icon_ : LoadIcon(nullptr, IDI_APPLICATION);
    lstrcpynW(nid.szTip, L"kvit-dictate — idle", ARRAYSIZE(nid.szTip));
    tray_added_ = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;

    // After the tray exists, because this is one of the two things that can raise a Warning
    // before the user has touched anything, and a warning nobody can see is not a warning.
    recover_previous_session();

    SetTimer(hwnd_, kTickTimer, kTickIntervalMs, nullptr);
    SetTimer(hwnd_, kHeartbeatTimer, kHeartbeatIntervalMs, heartbeat_timer_proc);
    if (settings_.check_for_updates) schedule_update_check(kUpdateFirstCheckMs);

    // release-plan.md §2.2, first run. With no settings file the old default came from
    // `models.json`'s `default_model`, which is `"mock"` — a scripted fixture that types
    // invented sentences. A shipped build must never start there, and a new user must not have
    // to discover the Server page to find out why nothing works.
    //
    // Posted rather than called: `create_window()` has not returned, so the tray icon and the
    // message loop are not yet in a state to own a modal dialog.
    if (!lips_ready() && !has_local_sidecar_option()) {
        PostMessageW(hwnd_, kMsgShowSettings, 0, 0);
    }

    // A broken installation, reported once and early rather than at the first hotkey press.
    // In Local and This PC modes the translator is not optional: it is half the application.
    if (settings_.server.configured()) {
        if (const kd::Result<std::filesystem::path> image = kd::Translator::image_path(); !image) {
            KD_LOG_ERROR("%s", image.status().message().c_str());
        }
    }

    start_engine();
    sync_lips();
    return true;
}

// Which binding to use, decided from the settings, and — for the pipe — from the build.
//
// A server URL wins whenever there is one. The `models.json` fallback exists only in a build
// that can spawn a child at all, and only where the file is present: the installer lays down
// neither the capability nor the file (release-plan.md §1.2, §2.2), so a shipped build with no
// URL lands in the no-server state, which is exactly where a fresh install belongs.
bool App::start_engine() {
    if (settings_.server.configured() && has_local_sidecar_option()) return connect_server();
#ifdef KD_ENABLE_SIDECAR_SPAWN
    if (!manifest_.models.empty()) return spawn_sidecar();
#endif

    show_no_server_state();
    KD_LOG_INFO("speech setup is incomplete");
    return false;
}

// The address the client actually connects to.
//
// Always the translator this program launched. In Local mode `server.url` is a *speech service*,
// which speaks nothing this program understands, so the translator is launched first and the
// client connects to **it**, on the loopback port the client chose (openai-translator.md §4.6).
// Under This PC the translator runs the model itself.
kd::Result<std::wstring> App::resolve_server_url() {
    // Already running — a reconnect, not a fresh start. Reuse the child rather than launching a
    // second one: the translator serves one connection at a time and a second would be refused
    // with `server_busy`, which the user would read as "it is broken".
    if (translator_.running() && !translator_.url().empty()) {
        return widen(translator_.url());
    }

    kd::TranslatorSpec spec;
    if (settings_.server.mode == kd::ServerMode::ThisPc) {
        // The model on this machine. No address, no model name, no key (translator.h).
        spec.on_device = true;
    } else {
        spec.service_url = settings_.server.url;
        spec.model = settings_.server.model;
        spec.api_key = settings_.server.api_key;
    }
    // Always on for this PC, where it costs nothing; the user's choice for a speech service,
    // where every preview sends the audio again (ServerSettings::live_preview_in_effect).
    spec.live_preview = settings_.server.live_preview_in_effect();
    spec.endpoint_silence_ms = settings_.session.endpoint_silence_ms;
    // Only the desktop app knows when a user skips a recording. Do not ask the
    // speech process to save independent clips outside this session's directory.
    const kd::Result<std::string> url = translator_.start(spec);
    if (!url) return url.status();
    // A translator that dies on its own is the same event as a lost engine: committed text
    // stays in the document and only the uncommitted tail is lost. Reconnect handling then
    // relaunches it, which is why this is wired to the existing path rather than a new one.
    translator_.set_on_exit([this](uint32_t code) {
        KD_LOG_ERROR("the translator exited with code %u; dictation is off until it restarts",
                     code);
        PostMessageW(hwnd_, kMsgIpcState, 2, 0);
    });
    return widen(*url);
}

bool App::connect_server() {
    no_server_ = false;
    engine().reason.clear();

    const kd::Result<std::wstring> url = resolve_server_url();
    if (!url) {
        KD_LOG_ERROR("could not start the translator: %s", url.status().message().c_str());
        engine().reason = L"kvit-dictate — " + widen(url.status().message());
        set_tray_state(kd::OverlayState::Error);
        update_tray();
        return false;
    }

    kd::ServerEndpoint ep;
    ep.url = *url;
    // On this PC the translator serves exactly one model, and a stale name from Local mode in
    // `hello.model` would be refused as `model_unavailable`.
    ep.model = settings_.server.mode == kd::ServerMode::ThisPc ? std::string()
                                                               : settings_.server.model;
    ep.connect_timeout_ms = settings_.server.connect_timeout_ms;
    // Our own translator may still be starting.
    ep.refused_retry_ms = kd::kTranslatorListenWaitMs;

    kd::IpcClient::Callbacks cb;
    // Every one of these runs on the I/O thread. They enqueue and wake; they never decide.
    cb.on_message = [this](const kd::proto::Message& m) {
        {
            std::lock_guard<std::mutex> lock(ipc_mutex_);
            engines_[static_cast<size_t>(kd::InputKind::Voice)].queue.push_back(m);
        }
        PostMessageW(hwnd_, kMsgIpcQueue, 0, 0);
    };
    cb.on_error = [this](const kd::proto::ProtocolError& e) {
        KD_LOG_ERROR("protocol error: %s", e.to_string().c_str());
        {
            std::lock_guard<std::mutex> lock(ipc_mutex_);
            last_transport_error_ = e.msg;
            last_transport_code_ = e.code;
        }
        PostMessageW(hwnd_, kMsgIpcState, static_cast<WPARAM>(e.fatal ? 1 : 0), 0);
    };
    cb.on_disconnected = [this]() { PostMessageW(hwnd_, kMsgIpcState, 2, 0); };
    cb.on_state = [this](kd::proto::ConnState s) {
        PostMessageW(hwnd_, kMsgIpcState, 3, static_cast<LPARAM>(s));
    };

    set_tray_state(kd::OverlayState::ModelLoading);
    engine().reason = settings_.server.mode == kd::ServerMode::ThisPc
                       ? std::wstring(L"kvit-dictate — loading the speech model on this PC")
                       : L"kvit-dictate — connecting to " + widen(settings_.server.url);
    // Deliberately the *user's* address rather than `ep.url`: in Local mode `ep.url` is a
    // loopback port this program chose a second ago, which tells the user nothing.
    update_tray();

    if (const kd::Status st = ipc_->connect(ep, cb); !st.ok()) {
        KD_LOG_ERROR("could not connect to %s: %s", server_label().c_str(),
                     st.message().c_str());
        no_server_ = st.code() == kd::StatusCode::InvalidArgument;
        engine().reason = L"kvit-dictate — " + widen(st.message());
        set_tray_state(kd::OverlayState::Error);
        update_tray();
        return false;
    }
    return true;
}

// ─── The two inputs ─────────────────────────────────────────────────────────────────────────

void App::show_no_server_state() {
    const About about(*this, kd::InputKind::Voice);
    no_server_ = true;
    // Lip reading alone is a complete setup, so then nothing is wrong.
    const bool fine = lips_ready();
    engine().reason =
        fine ? L"kvit-dictate — ready for lip reading; voice is not set up"
             : L"Open Settings to download the English model or choose a speech service.";
    set_tray_state(fine ? kd::OverlayState::Idle : kd::OverlayState::Error);
    if (in_use()) update_tray();
}

void App::use(kd::InputKind kind) {
    if (input_ == kd::InputKind::Lips) lips_used_ms_ = clock_.now_ms();
    if (input_ == kind) return;
    input_ = kind;
    if (overlay_ != nullptr) overlay_->set_status({});
    update_tray();
}

void App::show_other_hotkey_hint() {
    if (overlay_ == nullptr || !target_.has_value() || finalizing_) return;
    const kd::InputKind other = lips() ? kd::InputKind::Voice : kd::InputKind::Lips;
    overlay_->set_hint((composing() ? "Press Enter or Esc first, then " : "Finish this dictation first, then ") +
                       settings_.hotkey_of(other).to_display_string());
    hint_expires_ms_ = clock_.now_ms() + kHintMs;
}

kd::Status App::install_hotkeys() {
    hotkey_->stop();
    // docs/editing.md §12/§16. Before start(), so the very first chord is classified against the
    // user's configuration rather than against EditingConfig's defaults — and unconditionally,
    // because Settings::normalise() has already forced `enabled` off for any cadence but
    // end-of-session and this is the one place that answer is consumed.
    for (const auto kind : {kd::InputKind::Voice, kd::InputKind::Lips}) {
        hotkey_->set_editing(settings_.editing_in_effect(kind), kind);
    }
    hotkey_->set_hotkey(lips_hotkey(), kd::InputKind::Lips);
    return hotkey_->start(settings_.hotkey, reinterpret_cast<uintptr_t>(hwnd_), this);
}

// ─── Lip reading ────────────────────────────────────────────────────────────────────────────

bool App::lips_ready() const {
    return !settings_.lips.camera_id.empty() && kd::lips::installed(kd::lips::default_root());
}

kd::HotkeySpec App::lips_hotkey() const {
    kd::HotkeySpec k = settings_.lips.hotkey;
    if (!lips_ready()) k.vk = 0;
    return k;
}

void App::sync_lips() {
    const About about(*this, kd::InputKind::Lips);
    if (lips_paused_ || quitting_) return;
    const bool ready = lips_ready();
    const auto personal = settings_.lips.use_personal
                              ? kd::lips::personal_model(kd::lips::default_root(), settings_.lips.personal_session)
                              : std::filesystem::path();
    if (lips_->running() && (!ready || personal != lips_personal_ ||
                             settings_.lips.camera_id != lips_camera_id_ ||
                             settings_.lip_pause_ms() != lips_pause_ms_)) {
        stop_lips("the lip reading settings changed");
    }
    if (hotkey_ != nullptr && hotkey_->is_running()) hotkey_->set_hotkey(lips_hotkey(), kd::InputKind::Lips);
    if (ready && settings_.lips.keep_loaded && !lips_->running()) {
        start_lips();
    } else if (!lips_->running()) {
        lips_problem_.clear();
        engine().reason.clear();
        set_tray_state(kd::OverlayState::Idle);
    }
}

bool App::start_lips() {
    lips_problem_.clear();

    kd::lips::LipReader::Config cfg;
    cfg.root = kd::lips::default_root();
    cfg.scripts = kd::lips::scripts_dir();
    if (settings_.lips.use_personal) {
        cfg.personal = kd::lips::personal_model(cfg.root, settings_.lips.personal_session);
    }
    cfg.camera_id = settings_.lips.camera_id;
    cfg.pause_ms = settings_.lip_pause_ms();

    kd::lips::LipReader::Callbacks cb;  // on other threads: enqueue and wake
    cb.on_message = [this](const kd::proto::Message& m) {
        {
            std::lock_guard<std::mutex> lock(ipc_mutex_);
            engines_[static_cast<size_t>(kd::InputKind::Lips)].queue.push_back(m);
        }
        PostMessageW(hwnd_, kMsgIpcQueue, 0, 0);
    };
    cb.on_state = [this](kd::proto::ConnState state) {
        PostMessageW(hwnd_, kMsgLips, 0, static_cast<LPARAM>(state));
    };
    cb.on_lost = [this](const std::string& why) {
        {
            std::lock_guard<std::mutex> lock(ipc_mutex_);
            lips_lost_ = why;
        }
        PostMessageW(hwnd_, kMsgLips, 1, 0);
    };
    lips_personal_ = cfg.personal;
    lips_camera_id_ = cfg.camera_id;
    lips_pause_ms_ = cfg.pause_ms;
    lips_used_ms_ = clock_.now_ms();
    const kd::Status st =
        kd::lips::installed(cfg.root) && cfg.camera_id.empty()
            ? kd::Status{kd::StatusCode::NotFound, "Choose a webcam for lip reading in Settings."}
            : lips_->start(std::move(cfg), std::move(cb));
    if (!st.ok()) {
        KD_LOG_WARN("lip reading did not start: %s", st.to_string().c_str());
        lips_problem_ = st.message();
        engine().reason = L"kvit-dictate — " + widen(lips_problem_);
        set_tray_state(kd::OverlayState::Error);
        update_tray();
        return false;
    }
    engine().reason = L"kvit-dictate — loading the lip reading model";
    set_tray_state(kd::OverlayState::ModelLoading);
    update_tray();
    return true;
}

void App::on_lips_lost() {
    // The last words of a helper that was stopped or replaced since are not about this one.
    if (quitting_ || lips_paused_ || lips_->running()) return;
    std::string why;
    {
        std::lock_guard<std::mutex> lock(ipc_mutex_);
        why = lips_lost_;
    }
    const bool wanted = in_use();
    // What was read and corrected before this goes where Enter would have sent it.
    const bool dictating = wanted && target_.has_value();
    stop_lips("lip reading stopped", (L"kvit-dictate — " + widen(why)).c_str());
    // Then the pill may already say that the text was not inserted, and where to get it.
    const bool said = dictating && (notice_expires_ms_ != 0 || review_.has_value() ||
                                    delivery_.has_value());
    lips_problem_ = why;
    set_tray_state(kd::OverlayState::Error);
    // Not started again by itself: the usual cause is memory, and it would be the same again. The
    // next press of the hotkey starts it. When nobody is using it, the tray menu is where it says so.
    if (wanted && !said) show_notice(lips_problem_);
}

void App::stop_lips(const char* why, const wchar_t* reason) {
    const About about(*this, kd::InputKind::Lips);
    if (in_use()) {
        drop_press(why);
        if (target_.has_value()) finish_dictation(why);
    }
    lips_->stop();
    {
        std::lock_guard<std::mutex> lock(ipc_mutex_);
        engine().queue.clear();
    }
    engine().model.clear();
    apply(engine().session->on_transport(kd::TransportEvent::BrokenPipe));
    engine().reason = reason;
    set_tray_state(kd::OverlayState::Idle);
    if (in_use()) update_tray();
    KD_LOG_INFO("the lip reading model is not loaded: %s", why);
}

void App::pause_lips() {
    lips_paused_ = true;
    stop_lips("Settings needs the camera or the lip reading files",
              L"kvit-dictate \x2014 lip reading waits until Settings is closed");
}

kd::Status App::open_input() {
    if (lips()) {
        lips_->watch();
        lips_moving_ms_ = 0;
    } else {
        kd::audio::CaptureConfig cfg;
        cfg.device_id = settings_.audio_device_id;
        if (const kd::Status st = capture_->start(cfg, this); !st.ok()) return st;
    }
    audio_running_ = true;
    return kd::Status::success();
}

void App::close_input() {
    if (!audio_running_) return;
    if (lips()) {
        lips_->rest();
    } else {
        capture_->stop();
    }
    audio_running_ = false;
}

bool App::show_unread_first() {
    if (!lips() || !target_.has_value() || finalizing_ || activation_pending_) return false;
    if (lips_->snapshot().unread == 0) return false;
    if (!editing_) {
        KD_LOG_INFO("a sentence is not read yet; the camera closes and its text is shown first");
        begin_editing();
        review_first_ = true;
    } else if (overlay_ != nullptr) {
        overlay_->set_hint("Still reading the last sentence");
        hint_expires_ms_ = clock_.now_ms() + kHintMs;
    }
    return true;
}

void App::publish_lip_state() {
    if (overlay_ == nullptr) return;
    if (!target_.has_value()) {
        overlay_->set_status({});
        return;
    }
    const kd::lips::LipReader::Snapshot now = lips_->snapshot();
    if (now.camera != lips_camera_) {
        lips_camera_ = now.camera;
        if (now.camera == kd::webcam::State::Recording) KD_LOG_INFO("the camera is on");
        if (now.camera == kd::webcam::State::Off) KD_LOG_INFO("the camera is off");
    }

    constexpr const char* kCamera = "\xF0\x9F\x93\xB7 ";  // U+1F4F7
    if (finalizing_) {
        overlay_->set_status(now.unread > 0 ? "Reading your lips\xE2\x80\xA6" : "");
        return;
    }
    if (editing_ || !audio_running_) {
        overlay_->set_status(now.unread > 0 ? "Camera off \xE2\x80\x94 reading the last sentence\xE2\x80\xA6"
                             : review_first_ ? "Camera off \xE2\x80\x94 check the text, then press Enter"
                                             : "Editing \xE2\x80\x94 camera off");
        return;
    }
    if (now.camera == kd::webcam::State::Failed) {
        KD_LOG_WARN("the camera did not open, or stopped");
        lips_problem_ = "The webcam cannot be used. Is another app using it?";
        if (edit_.empty() && now.unread == 0) {
            notice_after_session_ = true;
            end_dictation(kd::LocalEvent::EscPressed);
        } else {
            begin_editing();
            overlay_->set_hint(lips_problem_);
            hint_expires_ms_ = clock_.now_ms() + kNoticeMs;
        }
        return;
    }

    const kd::lips::Advice advice = kd::lips::advise(now.view);
    std::string line = kCamera;
    if (now.camera != kd::webcam::State::Recording) {
        line += "Opening the camera\xE2\x80\xA6";
    } else if (advice != kd::lips::Advice::None) {
        line += kd::lips::advice_text(advice);
    } else if (now.unread > 0 && !now.view.moving) {
        line += "Reading\xE2\x80\xA6";
    } else {
        line += now.view.moving ? "Watching your lips \xE2\x80\xA2" : "Watching your lips";
    }
    overlay_->set_status(line);

    // Moving lips are what a voice is to the session: they keep it open, and they are the
    // difference between Listening and Speaking.
    if (now.view.moving && clock_.now_ms() - lips_moving_ms_ >= 1000) {
        lips_moving_ms_ = clock_.now_ms();
        apply(engine().session->on_local(kd::LocalEvent::SpeechDetected));
    }
    if (engine().state != kd::OverlayState::Listening && engine().state != kd::OverlayState::Speaking) return;
    const kd::OverlayState want =
        now.view.moving ? kd::OverlayState::Speaking : kd::OverlayState::Listening;
    if (engine().state != want) {
        set_tray_state(want);
        overlay_->set_state(want);
    }
}

// docs/protocol.md §10.3 step 5: reconnect backoff is a Client policy matter, not protocol, but
// it MUST exist — a server that is switched off must not be hammered, and the tray must say
// "reconnecting" rather than pretend to be idle.
void App::schedule_reconnect() {
    if (quitting_ || !settings_.server.configured()) return;
    // Once per failure. A translator that refuses a connection does two things — it sends a
    // fatal `error`, and then it closes the socket — and each of them reaches here: the error
    // through the session machine's RespawnChild, the close through on_sidecar_lost(). Both used
    // to advance the backoff, so it went 2, 8, 30 s instead of 1, 2, 4 (the 2026-08-28 log has
    // "in 1000 ms" and "in 2000 ms" 133 ms apart).
    if (reconnect_at_ms_ != 0) return;
    const kd::ServerSettings& cfg = settings_.server;
    reconnect_delay_ms_ = reconnect_delay_ms_ == 0
                              ? cfg.reconnect_initial_ms
                              : (reconnect_delay_ms_ >= cfg.reconnect_max_ms / 2
                                     ? cfg.reconnect_max_ms
                                     : reconnect_delay_ms_ * 2);
    reconnect_at_ms_ = clock_.now_ms() + reconnect_delay_ms_;
    const std::wstring what = service_problem_.empty()
                                  ? std::wstring(L"the server is not answering")
                                  : widen(kd::service_unreachable_note(settings_.server.url, false));
    engine().reason = L"kvit-dictate — " + what + L"; retrying in " +
                   std::to_wstring((reconnect_delay_ms_ + 999) / 1000) + L" s";
    set_tray_state(kd::OverlayState::Error);
    update_tray();
    KD_LOG_INFO("reconnecting to %s in %u ms", server_label().c_str(),
                reconnect_delay_ms_);
}

#ifdef KD_ENABLE_SIDECAR_SPAWN
bool App::spawn_sidecar() {
    // Everything that must be true before CreateProcess is worth attempting — the id resolves,
    // the entry is enabled, the interpreter is on disk — checked here so the failure names the
    // model and the missing path instead of surfacing as ERROR_FILE_NOT_FOUND.
    if (const kd::Status st = kd::check_model_launchable(manifest_, settings_.model_id); !st.ok()) {
        KD_LOG_ERROR("%s", st.message().c_str());
        set_tray_state(kd::OverlayState::Error);
        return false;
    }
    const kd::ModelEntry* entry = manifest_.find(settings_.model_id);
    if (entry == nullptr) return false;  // check_model_launchable already proved otherwise

    kd::ChildSpec spec;
    // Already a filesystem::path (settings.h keeps it typed so a relative or malformed
    // interpreter path is rejected at load time, not at CreateProcess time).
    spec.interpreter = entry->interpreter.wstring();
    // `-m <module>`. IpcClient appends only the protocol-mandated arguments (--pipe, --proto,
    // --parent-pid), so telling the interpreter *what to run* is this file's job — without it the
    // child is launched as `python.exe --backend mock …` and dies on an unknown option.
    if (!entry->module.empty()) {
        spec.args.push_back(L"-m");
        spec.args.push_back(widen(entry->module));
    }
    for (const std::string& a : entry->args) spec.args.push_back(widen(a));
    spec.model_id = entry->id;

    bool entry_sets_pythonpath = false;
    for (const auto& kv : entry->env) {
        spec.environment.emplace_back(widen(kv.first), widen(kv.second));
        if (env_names_equal(kv.first, "PYTHONPATH")) entry_sets_pythonpath = true;
    }

    // The manifest wins if it names a PYTHONPATH: an entry that spells one out knows something
    // this search does not.
    if (!entry_sets_pythonpath) {
        const std::filesystem::path root = find_sidecar_root(entry->module);
        if (root.empty()) {
            // Not fatal here — the child will say so far more precisely, with a traceback naming
            // the module — but it is the likeliest cause of the failure that follows, and saying
            // so now saves reading the child's stderr to find out.
            KD_LOG_ERROR("cannot find a directory containing the '%s' package near %s; the "
                         "sidecar will almost certainly fail to import",
                         entry->module.c_str(),
                         kd::executable_directory().string().c_str());
        } else {
            // Replaces any inherited PYTHONPATH rather than prepending to it. A stray global
            // PYTHONPATH is far more likely to poison a locked per-model environment than to
            // contribute anything to it (plan.md §5.1).
            spec.environment.emplace_back(L"PYTHONPATH", root.wstring());
            spec.working_directory = root.wstring();
            KD_LOG_INFO("sidecar PYTHONPATH=%s", root.string().c_str());
        }
    }

    kd::IpcClient::Callbacks cb;
    // Every one of these runs on the I/O thread. They enqueue and wake; they never decide.
    cb.on_message = [this](const kd::proto::Message& m) {
        {
            std::lock_guard<std::mutex> lock(ipc_mutex_);
            engines_[static_cast<size_t>(kd::InputKind::Voice)].queue.push_back(m);
        }
        PostMessageW(hwnd_, kMsgIpcQueue, 0, 0);
    };
    cb.on_error = [this](const kd::proto::ProtocolError& e) {
        KD_LOG_ERROR("protocol error: %s", e.to_string().c_str());
        PostMessageW(hwnd_, kMsgIpcState, static_cast<WPARAM>(e.fatal ? 1 : 0), 0);
    };
    cb.on_disconnected = [this]() { PostMessageW(hwnd_, kMsgIpcState, 2, 0); };
    cb.on_state = [this](kd::proto::ConnState s) {
        PostMessageW(hwnd_, kMsgIpcState, 3, static_cast<LPARAM>(s));
    };

    if (const kd::Status st = ipc_->start(spec, cb); !st.ok()) {
        KD_LOG_ERROR("sidecar did not start: %s", st.message().c_str());
        set_tray_state(kd::OverlayState::Error);
        return false;
    }
    return true;
}

#endif  // KD_ENABLE_SIDECAR_SPAWN

// ─── The message loop ───────────────────────────────────────────────────────────────────────

int App::run() {
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        // docs/editing.md §10.1's fail-open heartbeat, and it is the single most important line
        // in this function. While a session is composing the hook swallows most of the keyboard
        // on a thread that stays healthy whatever happens here; if this loop stops turning, the
        // hook sees the stamp go stale and stops swallowing, and the user gets their machine
        // back. Two calls — GetTickCount and a relaxed store — per message.
        //
        // **Any future loop that dispatches messages must call this too.** The settings dialog
        // runs a nested loop (settings.h: "modal with respect to the owner"), and a session
        // cannot be composing while it is up — the dialog is opened from the tray, which needs a
        // click, and a click ends the session — but a nested loop that is added later and does
        // not stamp is a keyboard that dies two seconds into it.
        if (hotkey_ != nullptr) hotkey_->heartbeat();
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK App::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }
    auto* self = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr) {
        self->hwnd_ = hwnd;
        return self->handle(msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT App::handle(UINT msg, WPARAM wp, LPARAM lp) {
    // A dialog's own loop can bring a message here while news from one engine is being dealt with.
    // Each message starts from the input in use.
    const About in_use_now(*this, std::nullopt);

    // The hook callback is forbidden from calling a listener — arbitrary UI work on the hook
    // thread is how a low-level hook gets slow enough for Windows to remove it — so it posts here
    // instead, and this call is where IHotkeyListener is finally invoked, on this thread
    // (hotkey.h, "The hook thread → UI thread post"). Without it the hook installs, sees every
    // keystroke, recognises the chord, posts, and nothing whatsoever happens: the message falls
    // through to DefWindowProc. That was the state of this file until the first person pressed
    // the hotkey.
    if (kd::dispatch_hotkey_message(msg, static_cast<uintptr_t>(wp), static_cast<intptr_t>(lp))) {
        return 0;
    }

    switch (msg) {
        case kMsgHotkeyQueue:
            drain_hook_queue();
            return 0;

        case kMsgNormalized:
            drain_normalize_queue();
            return 0;

        case kMsgUpdate:
            drain_update_mailbox();
            return 0;

        case kMsgPillAction:
            // Posted by overlay_wndproc so the work lands here, on the message loop, rather than
            // inside the overlay's own WM_LBUTTONDOWN. It injects text and writes settings.
            apply_review_action(static_cast<size_t>(wp));
            return 0;

        case kMsgIpcQueue:
            for (const auto kind : {kd::InputKind::Voice, kd::InputKind::Lips}) {
                const About about(*this, kind);
                drain_ipc_queue();
            }
            return 0;

        case kMsgAudioQueue:
            drain_audio_queue();
            return 0;

        case kMsgLips: {
            const About about(*this, kd::InputKind::Lips);
            if (wp == 1) {
                on_lips_lost();
            } else if (lips_->running()) {
                on_conn_state(static_cast<kd::proto::ConnState>(lp));
            }
            return 0;
        }

        case kMsgIpcState: {
            const About about(*this, kd::InputKind::Voice);
            if (wp == 1 || wp == 2) {
                on_sidecar_lost();
            } else if (wp == 3) {
                on_conn_state(static_cast<kd::proto::ConnState>(lp));
            }
            return 0;
        }

        case WM_TIMER:
            if (wp == kUpdateTimer) {
                if (settings_.check_for_updates) {
                    start_background_update_check();
                    schedule_update_check(kUpdateIntervalMs);
                } else {
                    KillTimer(hwnd_, kUpdateTimer);
                }
                return 0;
            }
            if (wp == kTickTimer) {
                // An update the user agreed to while dictating, now that the dictation is over.
                // First, and returning if it ran: it destroys this window.
                if (pending_install_.has_value() && !target_.has_value()) {
                    try_install_pending();
                    if (quitting_) return 0;
                }
                if (finalizing_ && clock_.now_ms() >= finalize_deadline_ms_) {
                    // Covers both waits: for `stopped`, and for a rewrite that `stopped` is
                    // being held on. A normalizer that has stopped answering must never be the
                    // reason a session fails to end, so the raw text is committed and the reason
                    // is logged.
                    if (finish_awaiting_normalize_) {
                        KD_LOG_WARN("normalize did not answer within the finalize grace; "
                                    "committing the raw text");
                        cancel_normalize();
                    } else {
                        KD_LOG_WARN("no `stopped` within %llu ms of `stop`; releasing the target",
                                    static_cast<unsigned long long>(lips() ? kLipFinalizeGraceMs
                                                                           : kFinalizeGraceMs));
                    }
                    finish_dictation("finalize grace expired");
                }
                if (target_.has_value()) {
                    target_absence_.observe(kd::validate_target(*target_), clock_.now_ms());
                }
                pump_delivery();
                // The held press, honoured the moment the machine itself says it can accept a
                // `start`. begin_dictation() is re-entered from the top rather than resumed
                // part-way, so the target is captured *now* and every refusal — password field,
                // elevated target, secure desktop, app policy — is decided against the window
                // that has focus at this moment. Seconds passed while the model loaded, and
                // plan.md §1.7 is emphatic that a target is not allowed to drift under a session.
                if (activation_pending_ && engine().session != nullptr &&
                    engine().session->state() == kd::proto::ConnState::Idle) {
                    activation_pending_ = false;
                    activation_deadline_ms_ = 0;
                    if (no_foreground_since_ms_ == 0)
                        KD_LOG_INFO("model ready; starting the activation that was waiting for it");
                    begin_dictation(input_);
                }
                if (activation_pending_ && clock_.now_ms() >= activation_deadline_ms_) {
                    // Held long enough. Said out loud with the state it is stuck in, because "I
                    // pressed the hotkey and nothing happened" has to be answerable from the log.
                    cancel_pending_activation();
                    KD_LOG_WARN("the model did not become ready within %llu ms of the hotkey "
                                "press (connection is %s); the activation was dropped",
                                static_cast<unsigned long long>(lips() ? kLipActivationWaitMs
                                                                       : kActivationWaitMs),
                                engine().session != nullptr ? kd::proto::to_string(engine().session->state())
                                                    : "(no session machine)");
                    set_tray_state(kd::OverlayState::Error);
                    // Said on the pill and then taken down. Setting the Error state alone left
                    // "Dictation stopped" on screen for good: nothing else ever hid it.
                    show_notice(notice_line(false));
                }
                // The reconnect backoff (docs/protocol.md §10.3 step 5), on the tick that
                // already exists rather than on a timer of its own.
                if (reconnect_at_ms_ != 0 && clock_.now_ms() >= reconnect_at_ms_) {
                    reconnect_at_ms_ = 0;
                    KD_LOG_INFO("reconnecting to %s", server_label().c_str());
                    const About about(*this, kd::InputKind::Voice);
                    connect_server();
                }
                // The review pill goes away when focus leaves the window its text went into.
                // Not on a timer: the user is being offered a recovery for text they may still be
                // reading, and a countdown would make that a race. Focus moving is the honest
                // signal that they are done with that document, and it is also the moment
                // "Type it again" stops being safe to offer.
                // Text that never went in is different: the pill has the only offer of it.
                if (review_.has_value() && !review_->unsent &&
                    !kd::validate_target(review_->target)) {
                    end_review("focus left the target");
                }
                // docs/editing.md §4.4's hint, expired on the tick that already exists.
                if (hint_expires_ms_ != 0 && clock_.now_ms() >= hint_expires_ms_) {
                    hint_expires_ms_ = 0;
                    if (overlay_ != nullptr) overlay_->clear_hint();
                }
                if (notice_expires_ms_ != 0 && clock_.now_ms() >= notice_expires_ms_) {
                    expire_notice();
                }
                // Lip reading is over, so voice is what the tray shows again.
                if (input_ == kd::InputKind::Lips && !target_.has_value() && !finalizing_ &&
                    !activation_pending_ && notice_expires_ms_ == 0) {
                    use(kd::InputKind::Voice);
                }
                if (!settings_.lips.keep_loaded && input_ != kd::InputKind::Lips && lips_->running() &&
                    clock_.now_ms() - lips_used_ms_ >= kLipUnloadMs) {
                    stop_lips("it was not used for ten minutes");
                }
                // The recovery copy, on the tick so that a burst of edits or a fast passage of
                // speech costs one write rather than one write each. A second is the most speech
                // this can lose that the buffer already had, and it is well under the interval
                // between utterances.
                if (recovery_dirty_ && clock_.now_ms() - recovery_saved_ms_ >= kRecoverySaveMs) {
                    save_recovery();
                    // On the same schedule and for the same reason: a WAV header carries the
                    // sample count, so a recording whose process died mid-session would otherwise
                    // claim zero bytes and play as silence.
                    corpus_.flush_sizes();
                }
                if (const auto state = corpus_.video_state(); state != camera_state_) {
                    camera_state_ = state;
                    update_tray();
                }
                // And the scrolled-back view, on the same tick and for a sharper reason.
                //
                // `Overlay::scroll_by_lines` unpins the view permanently, and the only things
                // that ever re-pinned it were the start of a session, the start of editing and
                // the end. So one wheel notch — including one meant for the document underneath,
                // which the pill eats whenever the pointer happens to be over it (§5.2) — froze
                // the preview for the rest of the session while speech piled up below the
                // window, with nothing on screen to say why. That is half of "when it gets
                // longer I don't see the new text any more"; the scroll indicator is the other
                // half.
                //
                // Only while dictating. Editing is the state where the user is deliberately
                // reading their buffer with the microphone shut, and yanking them to the bottom
                // mid-sentence would be the opposite of a fix.
                if (scroll_touched_ms_ != 0 && !editing_ &&
                    clock_.now_ms() - scroll_touched_ms_ >= kScrollRepinMs) {
                    scroll_touched_ms_ = 0;
                    if (overlay_ != nullptr) overlay_->scroll_to_bottom();
                }
                // Two seconds' worth of ticks. See poll_taskbar_theme() for why the taskbar's
                // scheme is polled at all rather than arriving as a message.
                if (++tray_theme_tick_ >= kTrayThemePollTicks) {
                    tray_theme_tick_ = 0;
                    poll_taskbar_theme();
                }
                for (const auto kind : {kd::InputKind::Voice, kd::InputKind::Lips}) {
                    const About about(*this, kind);
                    if (engine().session != nullptr) apply(engine().session->on_tick());
                }
                if (commit_ != nullptr) perform_commit(commit_->on_tick());
                // A chunk held back while the recogniser was busy needs a way out that does not
                // depend on another utterance being committed — otherwise the last one of a
                // fast passage waits for speech that may never come. Only while a session is
                // running: `finish_dictation` leaves the queue for `drain_normalize_queue` to
                // discard, and re-sending it afterwards would rewrite text already typed.
                if (target_.has_value() && !normalize_chunks_.empty()) pump_normalize();
                if (overlay_ != nullptr) {
                    if (anchor_dirty_.exchange(false, std::memory_order_acq_rel)) {
                        {
                            std::lock_guard<std::mutex> lock(anchor_mutex_);
                            overlay_->set_anchor(latest_anchor_);
                        }
                        // This is where plan.md §1.5's degradation gate belongs, and
                        // apply_overlay_mode() explains at length why it is not applied yet.
                        // The call stays so the seam is real rather than hypothetical.
                        apply_overlay_mode();
                    }
                    // Unconditionally, and cheaply: render() returns immediately unless something
                    // is dirty or the visibility no longer matches. Rendering only when an *anchor*
                    // arrived meant set_text() marked the overlay dirty and nothing ever painted
                    // it — the preview was invisible for a whole session unless a new anchor
                    // happened to land in the same 50 ms tick.
                    if (lips()) {
                        publish_lip_state();
                    } else {
                        publish_listening_state();
                    }
                    overlay_->render();
                    publish_pill_rect();
                }
            }
            return 0;

        case kMsgTray:
            if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) {
                show_tray_menu();
            } else if (LOWORD(lp) == WM_LBUTTONDBLCLK) {
                PostMessageW(hwnd_, kMsgShowSettings, 0, 0);
            } else if (LOWORD(lp) == NIN_BALLOONUSERCLICK && update_balloon_) {
                update_balloon_ = false;
                start_update_flow();
            }
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case kd::kCommandMicrophoneCheck:
                    if (!settings_open_ || (lp && (target_ || activation_pending_ || quitting_)))
                        return FALSE;
                    checking_microphone_ = lp != 0;
                    update_tray();
                    return TRUE;
                case kMenuToggle:
                    if (target_.has_value() && !show_unread_first()) {
                        end_dictation(kd::LocalEvent::FinalisePressed);
                    }
                    return 0;
                case kMenuCorpusSkip:
                    corpus_skip_ = !corpus_skip_;
                    // Takes effect now, not at the next session: the reason someone reaches for
                    // this is that the thing they did not want recorded is being said.
                    if (corpus_skip_) {
                        if (target_) {
                            recovery_dirty_ = false;
                            clear_saved_text(true, false);
                        }
                        if (lips() && corpus_.active()) lips_->discard_saved();
                        if (!corpus_.discard()) {
                            MessageBoxW(hwnd_, L"Windows could not delete all files for this recording. "
                                        L"Choose Open the recordings folder in the tray menu.",
                                        L"Kvit Dictate", MB_OK | MB_ICONWARNING);
                        }
                    } else if (target_.has_value() && !corpus_.active()) {
                        corpus_open();
                    }
                    return 0;
                case kMenuCorpusOpen: {
                    const std::filesystem::path dir = corpus_root(settings_);
                    std::error_code ec;
                    std::filesystem::create_directories(dir, ec);
                    ShellExecuteW(nullptr, L"open", dir.wstring().c_str(), nullptr, nullptr,
                                  SW_SHOWNORMAL);
                    return 0;
                }
                case kMenuRecordings:
                    kd::recordings::show(corpus_root(settings_));
                    return 0;
                case kMenuHistory:
                    open_corpus_page(corpus_root(settings_), &kd::write_history_page,
                                     "dictation history");
                    return 0;
                case kMenuSpeechHabits:
                    open_corpus_page(corpus_root(settings_), &kd::write_speech_habits_page,
                                     "speech habits page");
                    return 0;
                case kMenuCopyPending:
                    if (!undelivered_.empty() && kd::set_clipboard_text(undelivered_)) {
                        undelivered_.clear();
                        if (!target_) clear_recovery("copied by the user");
                        if (review_.has_value() && review_->unsent) end_review("copied");
                    } else {
                        show_notice("Could not copy the text. Try again from the tray menu.");
                    }
                    return 0;
                case kMenuClearText:
                    undelivered_.clear();
                    drop_delivery();
                    if (review_.has_value() && review_->unsent) end_review("cleared");
                    clear_saved_text(true, true);
                    return 0;
                case kMenuCopyLast: {
                    std::string text;
                    if (!load_last_submission(text)) {
                        KD_LOG_WARN("there is no last dictation to copy");
                        return 0;
                    }
                    // set_clipboard_text, not the clipboard injection method: that one restores
                    // the previous contents once the paste has settled, which is the opposite of
                    // what is wanted here. injector.h keeps the two entry points separate for
                    // exactly this caller.
                    if (kd::set_clipboard_text(text)) {
                        KD_LOG_INFO("the last dictation (%zu bytes) is on the clipboard",
                                    text.size());
                    } else {
                        KD_LOG_ERROR("could not reach the clipboard; %s holds the only copy",
                                     last_submission_path().string().c_str());
                        set_tray_state(kd::OverlayState::Error);
                    }
                    return 0;
                }
                case kMenuInputVoice:
                    begin_dictation(kd::InputKind::Voice);
                    return 0;
                case kMenuInputLips:
                    if (lips_ready()) {
                        begin_dictation(kd::InputKind::Lips);
                    } else {
                        settings_lips_page_ = true;
                        PostMessageW(hwnd_, kMsgShowSettings, 0, 0);
                    }
                    return 0;
                case kMenuSettings:
                    PostMessageW(hwnd_, kMsgShowSettings, 0, 0);
                    return 0;
                case kd::kCommandPauseLips:
                    pause_lips();
                    return 0;
                case kMenuCheckUpdates:
                    start_update_flow();
                    return 0;
                case kMenuOpenLogs:
                    ShellExecuteW(nullptr, L"open",
                                  kd::default_settings_path().parent_path().wstring().c_str(),
                                  nullptr, nullptr, SW_SHOWNORMAL);
                    return 0;
                case kMenuQuit:
                    // Every exit path logs why. Without this the process can vanish and leave
                    // nothing behind but a hotkey that no longer answers, which is precisely how
                    // it presented the first time a human ran it against a real model: three
                    // symptoms - no settings dialog, no pill, no response to the chord - all of
                    // which were one dead process, and the log could not say so.
                    KD_LOG_INFO("exiting: Quit chosen from the tray menu");
                    quitting_ = true;
                    DestroyWindow(hwnd_);
                    return 0;
                default:
                    return 0;
            }

        case kMsgShowSettings:
            show_settings();
            return 0;

        case WM_QUERYENDSESSION:
            KD_LOG_INFO("exiting: Windows is logging off or shutting down (WM_QUERYENDSESSION)");
            // Log-off or shutdown. Release the microphone and kill the child now: a sidecar left
            // holding VRAM through a shutdown is exactly what the job object exists to prevent.
            shutdown();
            return TRUE;

        case WM_ENDSESSION:
            KD_LOG_INFO("exiting: WM_ENDSESSION");
            shutdown();
            return 0;

        case WM_DESTROY:
            // Reached from the tray Quit above, and from anything else that destroys the window.
            // `quitting_` tells the two apart, and the difference matters: an unexplained destroy
            // is a bug report, a chosen one is not.
            KD_LOG_INFO("exiting: window destroyed (%s)",
                        quitting_ ? "requested via the tray" : "NOT via the tray - unexplained");
            shutdown();
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd_, msg, wp, lp);
    }
}

// ─── Queue draining (UI thread) ─────────────────────────────────────────────────────────────

void App::drain_hook_queue() {
    for (;;) {
        HookNote n;
        {
            std::lock_guard<std::mutex> lock(hook_mutex_);
            if (hook_queue_.empty()) return;
            n = hook_queue_.front();
            hook_queue_.pop_front();
        }
        switch (n.kind) {
            case HookNote::Kind::Activate:
                begin_dictation(n.input);
                break;
            case HookNote::Kind::OtherHotkey:
                show_other_hotkey_hint();
                break;
            case HookNote::Kind::Finalize:
                if (show_unread_first()) break;
                end_dictation(kd::LocalEvent::FinalisePressed);
                break;
            case HookNote::Kind::Cancel:
                end_dictation(kd::LocalEvent::EscPressed);
                break;
            case HookNote::Kind::Commit:
                // docs/editing.md §4.3. The same finalise the hotkey's second press produces —
                // `stop`, a last decode, then finish_dictation() flushing the buffer — reached
                // by the gesture that now means it. What is different is upstream: the filter
                // swallowed the Enter, so the target never receives it and the session's text can
                // no longer land after a line break the user meant to come *after* it (§2).
                KD_LOG_INFO("commit: Enter");
                if (show_unread_first()) break;
                end_dictation(kd::LocalEvent::FinalisePressed);
                break;
            case HookNote::Kind::StopInput:
                // The reason is known here and was being dropped one line later: end_dictation
                // takes a LocalEvent, so the log read "dictation ending: stop_on_input" and left
                // the user's actual gesture unrecorded. "A click stopped it" and "a keystroke
                // stopped it" call for completely different answers - the first is plan.md §1.8
                // working as designed when someone clicks into the window they are dictating
                // into, the second is worth investigating.
                KD_LOG_INFO("stop-on-input: %s", kd::to_string(n.reason));
                end_dictation(kd::LocalEvent::StopOnInput);
                break;
            case HookNote::Kind::Edit:
                apply_edit(n.edit);
                break;
            case HookNote::Kind::EditingBegan:
                begin_editing();
                break;
            case HookNote::Kind::ResumeDictation:
                resume_dictation();
                break;
            case HookNote::Kind::ForeignKey:
                show_foreign_key_hint(n.edit.vk, n.edit.mods);
                break;
            case HookNote::Kind::PillPointer:
                apply_pill_pointer(n.pill);
                break;
            case HookNote::Kind::LeftClick:
                // plan.md §1.5 source B. Cached even when no session is running, because the
                // click that matters is the one BEFORE the hotkey.
                if (anchor_ != nullptr) anchor_->set_last_click({n.x, n.y}, n.window, n.time_ms);
                break;
            case HookNote::Kind::DismissReview:
                end_review("the user did something else");
                break;
            case HookNote::Kind::Wheel:
                // Scrolling moves the caret with no click, so the cached point is now a lie.
                if (anchor_ != nullptr) anchor_->invalidate_click();
                break;
            case HookNote::Kind::HookLost:
                KD_LOG_ERROR("keyboard hook was removed by the system; reinstalling");
                if (hotkey_ != nullptr) (void)install_hotkeys();
                break;
        }
    }
}

void App::drain_ipc_queue() {
    for (;;) {
        kd::proto::Message m;
        {
            std::lock_guard<std::mutex> lock(ipc_mutex_);
            if (engine().queue.empty()) return;
            m = std::move(engine().queue.front());
            engine().queue.pop_front();
        }

        if (const auto* ack = m.get_if<kd::proto::HelloAckMsg>(); ack != nullptr && !lips()) {
            // docs/protocol.md §5.2: did the translator agree to say what it hears? Per
            // connection — a reconnect asks again — and logged, because "why did the pill say
            // still transcribing" is answered by whether it had anything better to go on.
            const bool reports = kd::proto::has_feature(ack->features, kd::proto::kFeatureSpeech);
            listening_.set_reports(reports);
            KD_LOG_INFO("the translator %s what it hears; the pill %s",
                        reports ? "reports" : "does not report",
                        reports ? "can say when it is not hearing you"
                                : "falls back to the level meter alone");
        }
        if (const auto* ready = m.get_if<kd::proto::ReadyMsg>()) {
            engine().model = ready->model;
            if (!lips()) {
                respawn_attempts_ = 0;
                // A connection that reached `ready` is a healthy one, so the next failure starts
                // its backoff from the bottom again. Without this, one bad afternoon would leave
                // the app waiting 30 seconds to notice a server that came back an hour ago.
                reconnect_delay_ms_ = 0;
            }
            engine().reason.clear();
            set_tray_state(kd::OverlayState::Idle);
            // The service answered the translator's check, so "cannot be reached" is no longer
            // true. A press held for this retry takes the pill over on the next tick; without
            // one, the notice is out of date and goes now.
            if (!lips() && !service_problem_.empty()) {
                KD_LOG_INFO("the speech service answers again");
                service_problem_.clear();
            }
            if (in_use() && notice_expires_ms_ != 0 && !activation_pending_) expire_notice();
        } else if (m.get_if<kd::proto::LoadingMsg>() != nullptr) {
            set_tray_state(kd::OverlayState::ModelLoading);
        }

        const kd::SessionMachine::Outcome outcome = engine().session->on_message(m);
        apply(outcome, &m);

        // §6.2: `stopped` is terminal for the session, and only now is the target free. The
        // verdict is what distinguishes it from a `stopped` for a session we have already moved
        // on from, which §7.1 says to record and apply to nothing.
        // Tell the machine somebody is talking.
        //
        // Both silence timers hang off `last_voice_ms`, and `LocalEvent::SpeechDetected` is its
        // only writer — which nothing in src/ was raising, so it kept the value it was seeded with
        // at `start`. The endpoint timer is additionally guarded by `utterance_open`, set in that
        // same unreachable handler, so it never fired at all; the session timer has no such guard
        // and so counted wall-clock from activation instead of silence. The shipped 120 s became a
        // hard two-minute cap on any dictation, however much the user was saying — which
        // end-of-session cadence makes far easier to hit, since it exists to encourage long
        // sessions.
        //
        // The signal is the sidecar's, not a second detector: it owns the VAD, and a `partial` or
        // `final` carrying text is it reporting speech. Deriving it here costs nothing, cannot
        // disagree with the endpointer that produced the words, and needs no audio analysis on
        // this side. Empty text does not count — that is the backend saying it heard nothing.
        if (outcome.verdict == kd::Verdict::Accept ||
            outcome.verdict == kd::Verdict::AcceptAfterGap) {
            const auto* p = m.get_if<kd::proto::PartialMsg>();
            const auto* f = m.get_if<kd::proto::FinalMsg>();
            if ((p != nullptr && !p->text.empty()) || (f != nullptr && !f->text.empty())) {
                apply(engine().session->on_local(kd::LocalEvent::SpeechDetected));
                // Also the newest moment the user has seen their own words. publish_listening_
                // state() measures the pill's silence from here, which is why it is stamped on
                // text arriving rather than on any message: a `stopped` or an `error` is not
                // something the speaker can read.
                if (in_use()) listening_.on_text(clock_.now_ms());
                if (!lips() && !service_problem_.empty()) {
                    KD_LOG_INFO("the speech service answers again");
                    service_problem_.clear();
                }
            }
        }

        // docs/protocol.md §6.2: the translator's endpointer started or stopped hearing speech.
        // The machine has already dropped one for a session that is over or being discarded.
        if (const auto* sp = m.get_if<kd::proto::SpeechMsg>();
            sp != nullptr && outcome.verdict == kd::Verdict::Accept && in_use()) {
            listening_.on_heard(sp->heard, clock_.now_ms());
            corpus_note_speech(*sp);
        }

        if (m.get_if<kd::proto::StoppedMsg>() != nullptr &&
            outcome.verdict == kd::Verdict::Accept && in_use()) {
            // The last utterance's `final` arrives moments before `stopped`, so its chunk is
            // almost always still in flight right here. Committing now would make the last
            // utterance of every session the one utterance that never gets normalized. The
            // target is already held for exactly this kind of wait, and finalize_deadline_ms_
            // still bounds it — NormalizerConfig::validate caps the timeout well inside the
            // grace, so this can defer the commit but never prevent it.
            //
            // The whole queue is waited on, not just the chunk in flight. It is rarely more than
            // that one: chunks go out as they are committed, and rewriting a single utterance
            // takes a fraction of the silence that ended it, so the queue is empty between
            // utterances. When it is not, the grace covers the difference.
            if (normalize_pending_id_ != 0 || !normalize_chunks_.empty()) {
                finish_awaiting_normalize_ = true;
                KD_LOG_DEBUG("`stopped` held: normalize #%llu in flight, %zu chunk(s) behind it",
                             static_cast<unsigned long long>(normalize_pending_id_),
                             normalize_chunks_.size());
            } else {
                finish_dictation("stopped");
            }
        }
    }
}

void App::drain_audio_queue() {
    std::vector<int16_t> batch;
    {
        std::lock_guard<std::mutex> lock(audio_mutex_);
        batch.swap(audio_queue_);
    }
    if (batch.empty() || ipc_ == nullptr) return;
    const About about(*this, kd::InputKind::Voice);

    // A full queue is fatal by design (docs §9): silently dropping or delaying audio produces
    // mysteriously bad transcription, which is far harder to diagnose than a loud failure.
    if (const kd::Status st = ipc_->send_audio(batch.data(), batch.size()); !st.ok()) {
        KD_LOG_ERROR("audio send failed: %s", st.message().c_str());
        apply(engine().session->on_local(kd::LocalEvent::AudioQueueFull));
    }
}

// ─── Applying the state machine's decisions ─────────────────────────────────────────────────

void App::apply(const kd::SessionMachine::Outcome& o, const kd::proto::Message* src) {
    // The session machine's own diagnosis, which was being thrown away.
    //
    // `Effect::SurfaceWarning` reaches the overlay with a fixed string, and it is raised from six
    // different places in session.cpp — a §8.2 stability violation with an offset, a refusal, a
    // non-fatal error frame from the child, and others. Without this line all six look identical
    // in the log, and the first real failure was misread because of it: "overlay flagged a
    // committed-prefix violation" was taken for the commit engine's contradiction check when in
    // fact that check never ran, and the abort came from the protocol-level check upstream of it.
    // `o.error` already carries the code, the message and the offset; it just had no reader.
    if (o.error.has_value()) {
        KD_LOG_ERROR("session error: code=%s fatal=%d at_offset=%llu %s",
                     kd::proto::to_string(o.error->code), o.error->fatal ? 1 : 0,
                     static_cast<unsigned long long>(o.error->at_offset), o.error->msg.c_str());
        // In the recording too, so a session the service cut short says so beside its audio
        // rather than ending with an unexplained "stopped". Not a transcript: the message is the
        // translator's own words about the failure.
        if (in_use() && corpus_.active()) {
            kd::json::Value e = kd::json::Value::object();
            e.set("code",
                  kd::json::Value::string(std::string(kd::proto::to_string(o.error->code))));
            e.set("fatal", kd::json::Value::boolean(o.error->fatal));
            e.set("msg", kd::json::Value::string(o.error->msg));
            corpus_.event("error", std::move(e));
        }
        // docs/speech-service-down.md. Before the effects below, which read it: the tray's
        // retry line names the service, and a session it ended shows the notice when it closes.
        if (o.error->code == kd::proto::ErrorCode::service_unreachable) {
            service_problem_ = o.error->msg;
            if (!o.error->fatal && in_use()) notice_after_session_ = true;
        }
    }

    for (const kd::proto::Message& m : o.to_send) {
        if (lips()) {
            lips_->send(m);
        } else if (ipc_ != nullptr) {
            ipc_->send_control(m);
        }
    }

    for (const kd::Effect e : o.effects) {
        switch (e) {
            case kd::Effect::LogGap:
                KD_LOG_WARN("sequence gap: expected %llu, received %llu",
                            static_cast<unsigned long long>(o.gap_expected_seq),
                            static_cast<unsigned long long>(o.gap_received_seq));
                break;

            case kd::Effect::ResetAnchorConfidence:
                // A gap means we may have missed an injection, so the commit-differencing
                // history no longer describes the document. Guessing from it would be worse
                // than admitting we do not know (plan.md §1.5).
                if (in_use() && anchor_ != nullptr) anchor_->reset_confidence();
                break;

            case kd::Effect::ResetCommitEngine:
                if (in_use() && commit_ != nullptr) commit_->reset();
                break;

            case kd::Effect::ApplyText:
                // Not when it comes so late that the other input's dictation is running: it would
                // be typed into that one.
                if (src != nullptr && in_use()) apply_text(*src);
                break;

            case kd::Effect::FlushPendingAudio:
                if (ipc_ != nullptr && !lips()) ipc_->flush_audio(2000);
                break;

            case kd::Effect::DropQueuedAudio:
                if (ipc_ != nullptr && !lips()) ipc_->discard_queued_audio();
                break;

            case kd::Effect::SurfaceWarning:
                // One fixed string used to serve all seven raisers of this effect, and it named
                // the rarest of them: a press refused during a model load put "committed text was
                // contradicted" on screen with nothing committed and nothing contradicted. Three
                // incidents in the whole log carry that message and only two of them are the
                // thing it describes — which is the ambiguity main.cpp's `o.error` reader was
                // added to end, one effect too late.
                //
                // `o.error` is the machine's own diagnosis where it built one; `refusal()` is what
                // it set where it did not, and its own comment in session.h says it exists so the
                // user is not left guessing. Neither is a transcript, so both may be logged
                // (util/log.h).
                if (o.error.has_value() &&
                    o.error->code == kd::proto::ErrorCode::service_unreachable) {
                    // Not a mark on the text: nothing the user said is suspect, the service just
                    // did not answer. finish_dictation() says so once the session is down, in
                    // the notice, where it stays long enough to be read.
                    break;
                }
                set_tray_state(kd::OverlayState::Warning);
                if (in_use() && overlay_ != nullptr) {
                    if (o.error.has_value()) {
                        overlay_->flag_violation(o.error->msg);
                    } else if (engine().session != nullptr &&
                               engine().session->refusal() == kd::InjectStatus::TargetChanged) {
                        overlay_->flag_violation("another window came to the front");
                    } else if (engine().session != nullptr &&
                               engine().session->refusal() != kd::InjectStatus::Ok) {
                        overlay_->flag_violation(kd::to_string(engine().session->refusal()));
                    } else {
                        overlay_->flag_violation("the session was refused");
                    }
                }
                break;

            case kd::Effect::SurfaceFatal:
                set_tray_state(kd::OverlayState::Error);
                break;

            case kd::Effect::KillChild:
                if (lips()) {
                    lips_->stop();
                } else if (ipc_ != nullptr) {
                    ipc_->stop();
                }
                break;

            case kd::Effect::RespawnChild:
                // §10.3 step 5, re-meant rather than deleted (release-plan.md §1.2): on the
                // WebSocket binding this is "reconnect with backoff", on the pipe binding it is
                // still "spawn a new child with a new random pipe name". Either way it is a new
                // session_id space, so a late message from the dead connection can never be
                // mistaken for a live one.
                if (lips()) {
                    // on_lips_lost() has said why, and the next press starts it.
                } else if (settings_.server.configured()) {
                    sidecar_respawn_ = true;
                    schedule_reconnect();
#ifdef KD_ENABLE_SIDECAR_SPAWN
                } else if (respawn_attempts_ < 5) {
                    ++respawn_attempts_;
                    sidecar_respawn_ = true;
                    spawn_sidecar();
#endif
                } else {
                    KD_LOG_ERROR("the engine failed %u times; not restarting again",
                                 respawn_attempts_);
                    set_tray_state(kd::OverlayState::Error);
                }
                break;

            case kd::Effect::StartEndpointTimer:
            case kd::Effect::StartSessionTimer:
            case kd::Effect::StopTimers:
                // Both timers live inside SessionMachine and are driven by on_tick(); there is
                // nothing for this thread to arm. They remain distinct effects because plan.md
                // §1.6 is emphatic that they are unrelated, and collapsing them here would be
                // the first step to re-merging them.
                break;
        }
    }

    if (o.verdict == kd::Verdict::Refused) {
        set_tray_state(kd::OverlayState::Unsupported);
        if (in_use() && overlay_ != nullptr) {
            overlay_->set_state(kd::OverlayState::Unsupported);
            overlay_->show();
        }
    }
}

void App::apply_text(const kd::proto::Message& m) {
    if (commit_ == nullptr) return;
    // Set before perform_commit, not after: that call reaches pump_normalize() on the deferred
    // path, and a flag updated afterwards would be describing the previous message.
    corpus_note_text(m);
    // The corpus records what the recogniser produced and is asked first, above the drop below:
    // a hypothesis the client declined to use is still a hypothesis the model made, and a corpus
    // that only kept the ones we happened to want could not be used to judge the ones we did not.
    if (const auto* p = m.get_if<kd::proto::PartialMsg>()) {
        if (utterance_is_abandoned(p->utterance_id)) return;
        asr_utterance_open_ = true;
        pending_tail_utterance_ = p->utterance_id;
        perform_commit(commit_->on_partial(*p));
    } else if (const auto* f = m.get_if<kd::proto::FinalMsg>()) {
        if (utterance_is_abandoned(f->utterance_id)) return;
        asr_utterance_open_ = false;
        pending_tail_utterance_ = f->utterance_id;
        perform_commit(commit_->on_final(*f));
    }
}

bool App::utterance_is_abandoned(uint64_t utterance_id) const {
    if (abandoned_utterance_ == 0 || utterance_id > abandoned_utterance_) return false;
    // At DEBUG and not WARN: this is the design working, not a fault. It fires once or twice per
    // edit — the `final` the §3.3 `discontinuity` asked for, and any `partial` that was already
    // on the wire when the user pressed the key.
    KD_LOG_DEBUG("dropping text for utterance %llu: the user already has it",
                 static_cast<unsigned long long>(utterance_id));
    return true;
}

// The rectangle source C captures, and whether there is one worth capturing.
//
// With an anchor already in hand it is anchor.h's own box around the insertion point — DPI-scaled,
// clamped to the monitor, and sitting right-of-centre because text grows rightward. With no anchor
// yet (the first commit of a session into a target that exposes no caret) there is nothing to
// centre on, so it falls back to the target window: bigger and slower, but a compact change inside
// it still scores as compact, and one large capture per session beats never bootstrapping at all.
bool App::submit_before_frame() {
    if (!target_.has_value()) return false;

    if (const std::optional<kd::anchor::Anchor> a = anchor_->current(); a.has_value()) {
        const kd::anchor::Rect region = kd::anchor::capture_region_for(
            a->insertion_point, settings_.anchor,
            kd::anchor::monitor_geometry_for(a->insertion_point));
        if (region.empty()) return false;
        anchor_->submit_before_frame(region, target_->top_level);
        return true;
    }

    RECT wr{};
    if (GetWindowRect(reinterpret_cast<HWND>(target_->top_level), &wr) == FALSE) return false;
    const kd::anchor::Rect region{wr.left, wr.top, wr.right, wr.bottom};
    if (region.empty()) return false;
    anchor_->submit_before_frame(region, target_->top_level);
    return true;
}

// The ONLY place the overlay's mode is chosen — startup, a settings change and every anchor all
// come through here, so the three cannot drift apart.
//
// ─── plan.md §1.5's degradation gate is DELIBERATELY NOT APPLIED HERE (2026-08-18) ───────────
//
// `kd::overlay_mode_for()` is that gate. It is written, it is documented in overlay.h and it is
// covered by tests/test_overlay.cpp — and this function does not call it, on purpose, with a
// condition for turning it on written below. That is a dangerous shape in this codebase, which
// is why it is spelled out at this length rather than left to a commit message.
//
// The gate was wired up and then unwired the same day, because wiring it made
// `AnchorConfig::min_confidence` load-bearing and **its default of 0.50 is above the range
// `score_diff` actually produces**. Enforcing it would degrade every commit on every target,
// including ones the estimator gets right to a couple of pixels.
//
// The scorer itself is fine. docs/supported-targets.md §5.9.2.1 has the measurement: across the
// twelve measurable A09 cells, every estimate accurate to within one line height scored
// 0.3742–0.5000 and every inaccurate one scored 0.1858–0.3415, so any threshold in
// (0.3415, 0.3742] classifies all twelve correctly. 0.50 classifies none of them correctly. The
// discrimination is there; the default is simply in the wrong place.
//
// **To turn it on:** lower `AnchorConfig::min_confidence` (src/anchor.h) to about 0.33, then
// replace the line below with `kd::overlay_mode_for(settings_.overlay_mode, latest_anchor_,
// settings_.anchor)` under anchor_mutex_. What is deliberately NOT being done here on one
// application's evidence is picking that number, and the caution has data behind it: adding two
// cells (`S05`/`S06`, the invisible commits) took the margin from 0.080 to 0.033 in one sweep,
// and `S06` at 0.3415 is the nearest false positive. That is open question 7 in
// docs/supported-targets.md §9.
//
// Two related weaknesses are recorded there rather than fixed here, because neither blocks the
// gate: `score_diff`'s proximity term measures horizontal movement in units of line height (so a
// 25-character commit reads as an 11-line-height jump, compressing every score toward the bottom
// of the range), and an estimate with NO incumbent to check against scores kProxNoPrevious 0.85 —
// higher than a corroborated accurate one — which is backwards.
//
// Until then this ships the pre-gate behaviour: the overlay draws at whatever anchor it is handed,
// which is a known defect (docs/supported-targets.md §9, open question 7) and not an oversight.
void App::apply_overlay_mode() {
    if (overlay_ == nullptr) return;
    const kd::OverlayMode want = settings_.overlay_mode;  // see the block above before changing
    if (want != overlay_mode_applied_) {
        // At INFO, not DEBUG: this is a change the user can see, and "why is it a pill today" is
        // a question the log has to be able to answer once the gate is live.
        KD_LOG_INFO("overlay mode -> %s (configured %s; confidence gate not applied — see "
                    "App::apply_overlay_mode)",
                    kd::to_string(want), kd::to_string(settings_.overlay_mode));
        overlay_mode_applied_ = want;
    }
    overlay_->set_mode(want);
}

void App::perform_commit(const kd::CommitEngine::Result& r) {
    if (r.violation.has_value()) {
        // plan.md §1.4: preserve the document. No repair, no backspaces, ever. The incident is
        // logged with both texts and surfaced; it is never silently absorbed.
        KD_LOG_ERROR("committed-prefix violation: %s", r.violation->to_log_line().c_str());
        set_tray_state(kd::OverlayState::Warning);
        if (overlay_ != nullptr) overlay_->flag_violation(r.violation->to_log_line());

        // The violation is still reported and the document is still not repaired — but the rest
        // of the sentence is no longer thrown away with it. `salvage` is the words the rejected
        // hypothesis and the committed text still agree about the position of; appending them
        // leaves the contradicted text exactly where it is and costs the user nothing further.
        //
        // Why this is the client's job rather than the backend's: the client owns the document
        // and cannot assume a backend is well behaved. Asking backends not to contradict
        // themselves would work only for the backends that comply, and the whole point of
        // honour_server_stable_bytes and this check is that compliance is not assumed.
        if (r.salvage.has_value() && !r.salvage->text.empty() && target_.has_value() &&
            kd::validate_target(*target_)) {
            std::string patch;
            if (r.salvage->leading_space) patch.push_back(' ');
            patch += r.salvage->text;
            KD_LOG_WARN("salvaging %zu bytes after the contradiction; the text already in the "
                        "document is left as it is",
                        patch.size());
            const kd::InjectResult ir = injector_->inject(*target_, patch);
            if (ir.status != kd::InjectStatus::Ok) {
                KD_LOG_WARN("salvage injection failed: %s", kd::to_string(ir.status));
            }
        }
        apply(engine().session->on_local(kd::LocalEvent::StabilityViolation));
        return;
    }

    // What the pill is about to say, kept for settle_pending_tail(). The engine recomputes this
    // from scratch on every message and hands it over by value, so unless it is caught here the
    // only copy of the words the user is looking at is inside a DirectWrite layout.
    pending_tail_.assign(r.pending_text);
    render_preview(r.pending_text);

    if (!r.op.has_value() || r.op->text.empty()) return;
    if (!target_.has_value()) return;

    // plan.md §1.6: "resuming starts a new utterance appended after a space". The engine decides
    // when — it holds back each utterance's trailing whitespace precisely so this space is added
    // exactly once, by the side that knows an utterance boundary happened — and this is the only
    // place that can put it on the wire. Dropping the flag ran every utterance into the one before
    // it: "…the default modelopen src/protocol.h…", "…code point indexthe café bill…".
    std::string text;
    if (r.op->leading_space) text.push_back(' ');
    text += r.op->text;

    // Keep the final words even if the user has already moved to another window.
    // Never type into a new target or replace the user's clipboard.
    bool target_gone = false;
    if (!kd::validate_target(*target_)) {
        if (settings_.stability_in_effect(input_).cadence == kd::Cadence::EndOfSession) {
            // Nothing is typed until the end, so a program that takes the foreground for a
            // moment costs nothing here. Only a window that stays away ends the session.
            target_absence_.observe(false, clock_.now_ms());
            target_gone = target_absence_.gone(clock_.now_ms());
        } else {
            if (!delivery_failed_) undelivered_.clear();
            undelivered_ += text;
            undelivered_target_ = *target_;
            delivery_failed_ = true;
            if (!finalizing_) end_dictation(kd::LocalEvent::TargetChanged);
            return;
        }
    }

    // Cadence::EndOfSession (plan.md §1.4): accumulate, do not type. The engine has already
    // decided this text is eligible and the invariant is untouched — deferring can only commit
    // *less*, never more, and never rewrites anything.
    //
    // Nothing anchor-shaped happens here on purpose. Source C detects a commit by pixel
    // differencing around the caret, and source A re-reads the caret "after each commit"; with
    // nothing injected the document has not changed and the caret has not moved, so submitting a
    // before/after frame pair would ask the estimator to find a change that does not exist.
    if (settings_.stability_in_effect(input_).cadence == kd::Cadence::EndOfSession) {
        // §1's invariant: dictation only ever appends, at the end, never at the caret.
        //
        // Whether the caret goes with it is the one thing that depends on which half of the
        // session we are in. While dictating it does — the text arrived because the user asked
        // for it. While *editing* it must not, and this line is reached while editing in exactly
        // one configuration: `server.live_preview` off, so the pill had no tail for
        // settle_pending_tail() to hand over and this `final` is the first sight of those words.
        // It lands a few hundred milliseconds after the user started aiming at something, and
        // taking the caret to the end of it would be §14's retracted failure — a caret moving out
        // from under someone mid-correction — arriving by a different road. With live preview on,
        // §3.3 has already abandoned this utterance and apply_text() never gets here.
        edit_.append(text, editing_ && !review_first_ ? kd::EditBuffer::Caret::Keep
                                                       : kd::EditBuffer::Caret::Follow);
        recovery_dirty_ = true;
        if (editing_) {
            // begin_editing() stood the rewriter down for this session, so this chunk is never
            // going to be rewritten — but `normalize_settled_bytes_` indexes the buffer, so the
            // bytes still have to be accounted for. Settling them as spoken is the only option
            // that is right twice: a chunk left in the queue would be rewritten over the user's
            // corrections the moment they resumed, and a chunk dropped without this line would
            // leave every later chunk's offset short by its length, so every later rewrite would
            // fail the "the chunk is no longer at offset" check in drain_normalize_queue().
            normalize_settled_bytes_ += text.size();
        } else {
            // Queued as its own unit of rewriting, at the offset it just landed on.
            normalize_chunks_.push_back(text);
        }
        KD_LOG_DEBUG("deferred %zu bytes (%zu buffered) — cadence is end-of-session",
                     text.size(), edit_.size());
        // At an utterance boundary, which is the one moment in a session when both machines are
        // idle: the endpointer has just fired on silence, so the recogniser is not decoding, and
        // the user has stopped talking. This chunk's rewrite lands in the pill during that
        // pause, and every chunk before it has already been through — so by the time they press
        // Enter they have been reading what they are committing all along, rather than meeting
        // it for the first time at the end. That is docs/editing.md §2, and the reason this
        // needs no extra keystroke.
        pump_normalize();
        // Again, because the buffer just grew. Without this the preview empties at every
        // utterance boundary: the call above renders the engine's `pending_text`, which is scoped
        // to the utterance in progress and is empty on a `final` — so everything said so far
        // vanished from the pill the moment the speaker paused, while the buffer behind it was
        // perfectly intact and typed in full at the end. Reported exactly that way.
        render_preview({});
        if (target_gone && !finalizing_) end_dictation(kd::LocalEvent::TargetChanged);
        return;
    }

    // Source C's before/after pair, captured from a rectangle around where we expect the text to
    // land. It used to pass an empty Rect, which fails every capture — "capture region is empty"
    // on every injection — so commit differencing never ran once and the anchor could never do
    // better than the caret or the last click.
    // The marker's opening half (settings.h, TextAffix) rides along with the session's first
    // injected op rather than going in as an injection of its own: one SendInput instead of two,
    // and no window between them in which a focus change could leave a bare "[dictated: " in the
    // document with nothing behind it. Inserted at 0, ahead of `leading_space`, so the marker is
    // genuinely first. finish_dictation() then owes the closing half — that is what `affix_open_`
    // records, and it is set even for a prefix-only marker so an empty suffix costs nothing.
    if (!affix_open_ && settings_.affix.active()) {
        text.insert(0, settings_.affix.prefix);
        affix_open_ = true;
    }

    // Source C only while the pill is out of its captures (overlay.h, capture_excluded). With
    // the pill visible to capture — Settings::overlay_hide_from_capture off, for Citrix — the
    // after-frame would hold the pill's own glyphs, and the anchor would chase the pill.
    const bool framed = anchor_ != nullptr &&
                        (overlay_ == nullptr || overlay_->capture_excluded()) &&
                        submit_before_frame();
    const kd::InjectResult res = injector_->inject(*target_, text);
    if (framed) anchor_->submit_after_frame(text);

    // Debug rather than info: under the streaming cadences this runs once per committed word,
    // and the number is only interesting in aggregate. It is the same measurement the deferred
    // flush logs at info — how long the UI thread spent inside SendInput — kept here so the two
    // cadences can be compared against each other rather than only against intuition.
    KD_LOG_DEBUG("injected %zu bytes in %llu us", text.size(),
                 static_cast<unsigned long long>(res.elapsed_us));

    if (res.status != kd::InjectStatus::Ok) {
        // Injection success is decided here, by the mechanism that performed it — never inferred
        // from pixels (plan.md §1.5).
        if (!delivery_failed_) undelivered_.clear();
        undelivered_ += text;
        undelivered_target_ = *target_;
        delivery_failed_ = true;
        KD_LOG_ERROR("injection failed: %s", kd::to_string(res.status));
        set_tray_state(res.status == kd::InjectStatus::ElevatedUnsupported
                           ? kd::OverlayState::Unsupported
                           : kd::OverlayState::Error);
        return;
    }

    session_delivered_ += text;

    // Source A again, which anchor.h asks for "at session start **and after each commit**". The
    // caret has just moved — we moved it — and a caret anchor goes stale after
    // AnchorConfig::stale_after_ms (3 s). Refreshing only at session start therefore meant the
    // inline overlay was correct for three seconds and then degraded to the floating pill for the
    // rest of the session, which is exactly what the first person to watch it reported seeing.
    if (anchor_ != nullptr) anchor_->refresh_caret(target_->focus);
}

// ─── The compose buffer (docs/editing.md) ───────────────────────────────────────────────────

bool App::composing() const noexcept {
    // One reader of one answer. `Settings::normalise()` has already forced `editing.enabled`
    // false for any cadence but end-of-session (§6.1), so this does not re-derive that condition
    // — re-deriving it is exactly how the two halves of a rule come to disagree.
    return settings_.editing_in_effect(input_).enabled && target_.has_value();
}

// The virtual key a keystroke produced, as text, asked of the keyboard layout the *target* is
// using. docs/editing.md §4.2 puts this on the UI thread deliberately: the hook may not call
// into the layout, and the layout is a property of the focused window's thread rather than of
// this one — a user typing into a Greek-layout window must get Greek letters in the pill.
static std::string char_for_key(const kd::EditPost& p) {
    BYTE state[256] = {};
    // Rebuilt from the modifiers the filter recorded at the keystroke rather than read with
    // GetKeyboardState here. This runs some milliseconds later, on a different thread, and by
    // then the user may have let go of Shift — which would silently lower-case the character
    // they typed. The high bit is "down"; the low bit of VK_CAPITAL is the toggle.
    if (p.mods & kd::kModShift) state[VK_SHIFT] = 0x80;
    if (p.mods & kd::kModCtrl) state[VK_CONTROL] = 0x80;
    if (p.mods & kd::kModAlt) state[VK_MENU] = 0x80;
    if (p.caps_lock) state[VK_CAPITAL] = 0x01;

    HKL layout = nullptr;
    if (HWND fg = GetForegroundWindow(); fg != nullptr) {
        layout = GetKeyboardLayout(GetWindowThreadProcessId(fg, nullptr));
    }
    if (layout == nullptr) layout = GetKeyboardLayout(0);

    // The 1<<2 flag means "do not change the kernel keyboard state", which matters more here
    // than anywhere else: without it a dead key typed into the pill would leave the layout's
    // pending-diacritic state set, and the *target* would then receive the composed character
    // the next time the user typed into it.
    wchar_t buf[8] = {};
    const int n = ToUnicodeEx(p.vk, p.scan, state, buf, static_cast<int>(std::size(buf)), 1u << 2,
                              layout);
    if (n <= 0) {
        // n < 0 is a dead key, which has produced no character yet. Dropping it is the honest
        // answer for now: composing a diacritic needs the layout state this call is deliberately
        // not allowed to keep, and a half-composed accent in the buffer would be worse than a
        // key that did nothing. Recorded here rather than in a document nobody reads.
        return {};
    }

    std::string out;
    size_t bad = 0;
    if (!kd::utf8::from_utf16(std::wstring_view(buf, static_cast<size_t>(n)), out, &bad)) {
        KD_LOG_WARN("the keyboard layout produced text this build cannot encode (at %zu)", bad);
        return {};
    }
    // Control characters are what a Ctrl chord produces on most layouts, and the pill has no use
    // for one: Enter commits, Tab is a foreign key, and the rest would be invisible bytes in the
    // user's document.
    if (out.size() == 1 && static_cast<unsigned char>(out[0]) < 0x20) return {};
    return out;
}

void App::apply_edit(const kd::EditPost& p) {
    if (!composing()) return;

    kd::EditCommand c;
    c.op = p.op;
    c.extend = p.shift;

    if (p.op == kd::EditOp::InsertText) {
        if (p.vk == kd::vk::kV && (p.mods & kd::kModCtrl) != 0) {
            // Ctrl+V. EditBuffer is pure and has no clipboard, so the read happens here and the
            // result is handed to it as an ordinary insertion — one insertion path rather than
            // two (edit_buffer.h).
            std::string pasted;
            if (!kd::get_clipboard_text(pasted)) return;
            c.text = std::move(pasted);
        } else {
            c.text = char_for_key(p);
        }
        if (c.text.empty()) return;
    }

    // Ctrl+C and Ctrl+X: the selection has to be read *before* the command is applied, because
    // Cut removes it. Nothing is put on the clipboard when there is no selection — silently
    // clearing what the user had copied would be worse than the key doing nothing.
    if (p.op == kd::EditOp::Copy || p.op == kd::EditOp::Cut) {
        const std::string_view sel = edit_.selected_text();
        if (sel.empty()) return;
        if (!kd::set_clipboard_text(sel)) {
            KD_LOG_WARN("could not put %zu selected bytes on the clipboard", sel.size());
            if (p.op == kd::EditOp::Copy) return;
            // A Cut whose copy failed still removes the text, and that would lose it outright.
            // Refusing the whole command is the recoverable failure.
            return;
        }
    }

    // The person has put the caret somewhere, so text that is still coming leaves it alone.
    review_first_ = false;
    const kd::EditResult r = edit_.apply(c);
    if (!r.changed()) return;

    render_preview({});
}

// docs/editing.md §3.3. The tail the pill is drawing in grey becomes the user's text, now.
//
// The first version of this waited for the recogniser instead: it closed the utterance with a
// `discontinuity` and let the resulting `final` land in the buffer a few hundred milliseconds
// later. That is the wrong architecture and the reason is the gesture's own meaning. Pressing an
// arrow key says "stop, I want to fix that" — and the answer to it cannot be "wait, the machine
// is still deciding what you said". Worse, the text the user was aiming at would arrive slightly
// different from the text they had read, and the buffer would grow under their hand while they
// were in it.
//
// So the round trip is abandoned rather than awaited. Under `Cadence::EndOfSession` nothing has
// been injected — the document is untouched and `plan.md` §1.4's invariant has nothing to say
// here (docs/editing.md §2: compose-then-commit makes it trivially true) — so the only question
// is which text the user gets, and the only defensible answer is the text they were reading.
// §3.1 already licenses this: `CommitEngine` stays the authority on what the model said and
// `edit_` becomes the authority on what the user wants typed, and nothing reconciles them.
//
// The `discontinuity` still goes out, because the Server has to reset its decoder: its
// hypotheses are cumulative, so without it the resumed utterance would re-include every word
// just settled here. The `final` it produces is decoded and then dropped
// (`utterance_is_abandoned`). That is one wasted decode on a machine that has just gone idle,
// and the protocol has no "close this utterance and do not tell me" to avoid it with — a poor
// trade to fix with a wire change, and a cheap one to pay.
//
// Abandoning has two halves and both are below, because the recogniser is not the only thing
// still holding an opinion about this utterance: `utterance_is_abandoned` silences the wire, and
// `CommitEngine::abandon_utterance` silences the cadence tick. Leaving the second one out is
// what the duplicate the user saw was made of.
//
// Returns false when the pill had no tail. That is not a failure: with `server.live_preview`
// off the recogniser publishes one `final` per utterance and nothing in between, so there is
// genuinely nothing on screen to settle and the round trip is the only source of those words.
// That case still waits, and perform_commit()'s `Caret::Keep` is what keeps the wait bearable.
bool App::settle_pending_tail() {
    if (pending_tail_.empty()) return false;

    // The separator render_preview() draws between the two halves, made real. The engine holds
    // back an utterance's trailing whitespace so `CommitOp::leading_space` can add it exactly
    // once, so the settled half never ends in a space and the two would otherwise run together:
    // the pill said "…the config and restart" and the buffer would say "…the configand restart".
    // Committing what was on screen means committing the space that was on screen too.
    std::string text;
    join_settled_and_tail(std::string_view{}, pending_tail_, !edit_.empty(), text);

    // Caret::Follow, and safely: this runs inside begin_editing(), before the keystroke that got
    // us here has been applied, so there is no caret of the user's to move out from under.
    edit_.append(text, kd::EditBuffer::Caret::Follow);
    recovery_dirty_ = true;
    // Settled as spoken rather than queued: the rewriter has just been stood down for this
    // session, and `normalize_settled_bytes_` indexes the buffer, so these bytes still have to
    // be accounted for or every later chunk's offset is short by their length.
    normalize_settled_bytes_ += text.size();

    abandoned_utterance_ = pending_tail_utterance_;

    // And the local engine is told, because dropping the wire messages in apply_text() is only
    // half of abandoning an utterance. CommitEngine still had this one open, and App::run()'s
    // 50 ms tick asks it for a cadence flush regardless of whether anything arrived: within one
    // tick it handed the very same bytes back as `pending_text`, so the pill drew the settled
    // copy and a grey duplicate of it underneath, and within `hold_ms_t` step 5's dwell matured
    // on the clock alone — no new hypothesis needed — and perform_commit() appended a second
    // copy to the buffer for real. Reported as "that part gets committed, but there is a
    // duplicate uncommitted shown", which is those two symptoms in the order they appear.
    //
    // It belongs here rather than in begin_editing(): the engine may stop producing bytes for an
    // utterance only once someone else has taken responsibility for them, and the line above is
    // where that happened.
    if (commit_ != nullptr) commit_->abandon_utterance();

    KD_LOG_INFO("settled %zu bytes of unstable tail for utterance %llu on the edit gesture; "
                "the rest of that round trip is abandoned",
                text.size(), static_cast<unsigned long long>(abandoned_utterance_));
    pending_tail_.clear();
    return true;
}

void App::begin_editing() {
    if (!composing() || editing_) return;

    // The user's text is authoritative from here. A rewrite still in flight would land on top of
    // the correction they just made and discard it silently, which is the one failure mode a
    // compose buffer exists to prevent — so the rewriter is done for this session, not merely
    // paused. It resumes at the next session, which starts from a raw buffer again.
    if (normalize_active_) {
        KD_LOG_DEBUG("normalizer stood down for this session: the user is editing");
        cancel_normalize();
    }

    editing_ = true;
    editing_began_ms_ = clock_.now_ms();

    // docs/editing.md §3.2: **the first edit key stops the capture** — not gates it, not discards
    // its frames; stops it, at the device. audio_capture.h states the rule this obeys: "the mic
    // is open only between start() and stop() — plan.md §1.9 makes that a privacy promise, and
    // the tray state is driven from it, so nothing else may hold the device open." A pill that
    // said *paused* over a lit microphone light would break the one promise the product makes
    // about the microphone.
    corpus_.stop_video();
    close_input();
    // Lip reading comes here without an edit key too (show_unread_first).
    if (lips() && hotkey_ != nullptr) hotkey_->note_editing_began();

    // §3.3, and §16's sixth open question. The user pressed an arrow key to go and fix something
    // they just said, and the thing they just said had better be editable by the time they get
    // there — which means *now*, not one round trip from now. settle_pending_tail() hands them
    // the pill's grey tail on the spot and abandons the rest of that round trip; its comment
    // carries the argument.
    const bool settled = settle_pending_tail();

    // The Server still has to be told, and told before anything else can be sent: the session
    // machine raises FlushPendingAudio **and writes a `discontinuity`**, which is the message
    // that closes an utterance without ending the session and resets the decoder with it.
    // session.cpp's EditingBegan has the full reason.
    //
    // Both branches need it, for different halves of it. When the tail was settled the reset is
    // the point — hypotheses are cumulative, so a Server that kept the utterance open would
    // repeat every settled word on resume. When it was not (no live preview, so nothing was on
    // screen), the `final` it produces is the only copy of those words, and without the
    // `discontinuity` the Server's endpointer never fires at all, because §3.2 has just closed
    // the microphone and no further audio arrives for it to hear silence in.
    if (engine().session != nullptr) apply(engine().session->on_local(kd::LocalEvent::EditingBegan));
    if (!settled) {
        KD_LOG_DEBUG("nothing on screen to settle; the utterance's `final` is still to come");
    }

    KD_LOG_INFO("editing: the %s is closed and the pill has the keyboard",
                lips() ? "camera" : "microphone");
    set_tray_state(kd::OverlayState::Editing);
    if (overlay_ != nullptr) overlay_->set_state(kd::OverlayState::Editing);
    // With an empty tail, because there is no longer one: either it just became settled text or
    // there never was one. render_preview() pushes the caret and the selection with the text it
    // indexes, which is why this replaces the bare push_edit_view() that used to be here.
    render_preview({});
}

void App::resume_dictation() {
    if (!composing() || !editing_) return;

    // §1's invariant, and note *why* the caret moves: the user has made a gesture that means "I
    // am going to talk now". It is a consequence of an explicit action rather than a microphone
    // surprising them mid-correction, which is the whole difference between this design and the
    // one §14 records as retracted.
    edit_.set_caret(edit_.size(), false);

    if (const kd::Status st = open_input(); !st.ok()) {
        // The buffer is intact and the session is still running, so this is recoverable: stay in
        // editing, say so, and let the user press Enter to keep what they have.
        KD_LOG_ERROR("could not reopen the microphone: %s", st.message().c_str());
        set_tray_state(kd::OverlayState::Error);
        if (overlay_ != nullptr) {
            overlay_->set_state(kd::OverlayState::Editing);
            overlay_->set_hint("The microphone could not be reopened — press Enter to keep this");
        }
        hint_expires_ms_ = clock_.now_ms() + kHintMs;
        return;
    }
    editing_ = false;
    review_first_ = false;
    corpus_.start_video();

    // §3.3: a stateful backend must not be told that nothing happened. The gap is real — the
    // device was closed for it — and plan.md §1.6 forbids papering over a gap by padding or
    // splicing, which is exactly what saying nothing would amount to.
    const uint64_t now = clock_.now_ms();
    const uint32_t gap = editing_began_ms_ == 0 || now <= editing_began_ms_
                             ? 0u
                             : static_cast<uint32_t>(now - editing_began_ms_);
    if (engine().session != nullptr) {
        apply(engine().session->on_capture_glitch(gap, "editing"));
        apply(engine().session->on_local(kd::LocalEvent::DictationResumed));
    }
    editing_began_ms_ = 0;

    KD_LOG_INFO("dictation resumed after %u ms of editing", gap);
    set_tray_state(kd::OverlayState::Listening);
    if (overlay_ != nullptr) {
        overlay_->set_state(kd::OverlayState::Listening);
        overlay_->scroll_to_bottom();
        overlay_->clear_hint();
    }
    hint_expires_ms_ = 0;
    push_edit_view();
}

void App::publish_pill_rect() {
    if (hotkey_ == nullptr) return;
    const kd::anchor::Rect r =
        overlay_ != nullptr ? overlay_->pill_rect() : kd::anchor::Rect{};
    hotkey_->set_pill_rect(r.left, r.top, r.right, r.bottom);
}

void App::apply_pill_pointer(const kd::PillPost& p) {
    if (!composing() || !settings_.editing.mouse || overlay_ == nullptr) return;

    if (p.kind == kd::FilterOutcome::PillPointerKind::Scroll) {
        // docs/editing.md §5.2: scrolling is **not** an edit gesture and does not close the
        // microphone. Three lines per notch is the Windows convention and, at eight visible
        // lines, moves the view by a readable amount without jumping past what the user is
        // looking for. A positive delta is away from the user, which scrolls back.
        const int32_t notches = p.wheel / WHEEL_DELTA;
        overlay_->scroll_by_lines(notches != 0 ? -notches * 3 : (p.wheel > 0 ? -3 : 3));
        scroll_touched_ms_ = clock_.now_ms();
        return;
    }

    if (p.kind == kd::FilterOutcome::PillPointerKind::Up) return;  // the drag simply ends

    if (p.kind == kd::FilterOutcome::PillPointerKind::Down &&
        overlay_->hit_test_mic_button(p.x, p.y)) {
        // §13 stage 3: the control that says what it does. It is the same gesture the hotkey
        // makes, routed to the same place, so there is one resume path rather than two.
        resume_dictation();
        return;
    }

    size_t offset = 0;
    if (!overlay_->hit_test_text(p.x, p.y, offset)) return;

    // §5.2: placing a caret is an edit gesture, so it closes the microphone exactly as the first
    // edit key does. The mouse must not open a second route into editing mode that skips the
    // suspend — that would leave a lit microphone light over a pill claiming to be paused, which
    // is the failure §3.2 exists to prevent.
    if (!editing_) begin_editing();

    kd::EditCommand c;
    c.op = p.kind == kd::FilterOutcome::PillPointerKind::Down ? kd::EditOp::PlaceCaret
                                                              : kd::EditOp::ExtendCaret;
    c.offset = offset;
    if (edit_.apply(c).changed()) {
        recovery_dirty_ = true;
        render_preview({});
    }
}

void App::show_foreign_key_hint(uint32_t vk, uint32_t mods) {
    if (!composing() || overlay_ == nullptr) return;

    // Named through HotkeySpec so that "Ctrl+S" is spelled here exactly as it is spelled in the
    // settings file and the hotkey dialog. One table, three readers.
    kd::HotkeySpec spec;
    spec.vk = vk;
    spec.mods = mods;
    overlay_->set_hint(spec.to_display_string() + " \xE2\x80\x94 press Enter to finish first");
    hint_expires_ms_ = clock_.now_ms() + kHintMs;
}

// ─── Session lifecycle ──────────────────────────────────────────────────────────────────────

void App::begin_dictation(kd::InputKind kind) {
    // The keyboard filter already tracks the shortcut so that releasing a push-to-talk key can
    // cancel a slow start. Resolve every way out of here without a dictation, including failures
    // before a target, a microphone or a camera exists.
    if (!try_dictation(kind)) {
        no_foreground_since_ms_ = 0;
        hotkey_->note_session_ended();
    }
}

void App::hold_press(uint64_t wait_ms) {
    activation_pending_ = true;
    activation_deadline_ms_ = clock_.now_ms() + wait_ms;
    hotkey_->note_session_waiting();
}

void App::cancel_pending_activation() {
    activation_pending_ = false;
    activation_deadline_ms_ = 0;
    no_foreground_since_ms_ = 0;
    if (hotkey_) hotkey_->note_session_ended();
}

void App::drop_press(const char* why) {
    if (!activation_pending_) return;
    cancel_pending_activation();
    KD_LOG_INFO("queued activation cancelled: %s", why);
    set_tray_state(kd::OverlayState::Idle);
    if (overlay_ != nullptr) {
        overlay_->set_state(kd::OverlayState::Idle);
        overlay_->hide();
    }
}

bool App::try_dictation(kd::InputKind kind) {
    if (checking_microphone_) return false;
    if (target_.has_value() && !finalizing_) return true;  // one is running

    // Defensive. A buffer that survived into a new session belongs to the *previous* session's
    // target and must never be typed into this one's window. `finish_dictation` is the one path a
    // session ends through and it flushes, so this should never fire — but if it ever does, the
    // text is rescued (document if that target still has focus, tray copy otherwise) rather than
    // silently carried into a stranger's window. Runs before target_ is replaced, deliberately.
    flush_deferred_commits("a new session started while text was still buffered");

    if (finalizing_) {
        // §7.2: one session per connection. The previous one has been asked to stop and its
        // `final` may still be in flight, so starting another now would be a fatal
        // state_violation on the wire. Ignored and said out loud, rather than refused silently.
        KD_LOG_WARN("hotkey pressed while the previous session was still finalising; ignored");
        return false;
    }

    // Text still waiting for its window goes in now if the window is there. Otherwise it moves to
    // the tray menu: it must not be typed into the middle of the session that starts here.
    pump_delivery();
    if (delivery_.has_value()) {
        KD_LOG_WARN("a new session started while text was waiting for its window; it is in the "
                    "tray menu");
        undelivered_ = std::move(delivery_->text);
        undelivered_target_ = delivery_->target;
        drop_delivery();
    }
    if (review_.has_value() && review_->unsent) end_review("a new session");
    // Until this press has a target of its own, the pill follows the foreground window.
    if (overlay_ != nullptr) overlay_->set_target_window(0);

    // A new press is the user's next attempt, so a notice about the last one has done its job.
    // Whatever this press leads to sets the pill itself below.
    if (notice_expires_ms_ != 0) {
        notice_expires_ms_ = 0;
        if (overlay_ != nullptr) overlay_->clear_hint();
    }

    // A second press while one is already waiting means "never mind" — the same toggle the hotkey
    // has everywhere else. The other input's hotkey means "that one instead".
    if (activation_pending_) {
        if (kind == input_) {
            drop_press("a second press");
            return false;
        }
        activation_pending_ = false;
        activation_deadline_ms_ = 0;
        no_foreground_since_ms_ = 0;
    }
    use(kind);
    if (commit_ != nullptr) commit_->set_params(settings_.stability_in_effect(kind));

    // docs/protocol.md §10.6, and the four obligations it names: no microphone, words in the
    // tray, no pill, never silent. This is the first of them, and it comes before every other
    // check because it is the one a fresh install hits.
    if (lips()) {
        if (lips_paused_) {
            show_notice("Close Settings first, then dictate");
            return false;
        }
        if (!lips_->running() && !start_lips()) {
            show_notice(lips_problem_);
            return false;
        }
    } else if (no_server_ || !has_local_sidecar_option()) {
        KD_LOG_WARN("speech setup incomplete; the microphone was not opened");
        no_server_ = true;
        engine().reason =
            L"Open Settings to download the English model or choose a speech service.";
        set_tray_state(kd::OverlayState::Error);
        update_tray();
        // Not the pill: it would claim a session that does not exist. The tray says it instead,
        // which is where a user goes to find out why a hotkey did nothing.
        show_no_server_notice();
        return false;
    }

    // §10.2: `start` may only be sent from IDLE. The press is held rather than refused, and the
    // microphone is NOT opened — the old code opened it first and asked afterwards, so a press
    // during a model load left the mic running, the overlay saying "Listening" and the log saying
    // "dictation started" for a session that was never started at all.
    if (engine().session->state() != kd::proto::ConnState::Idle) {
        if (engine().session->state() == kd::proto::ConnState::Dead && reconnect_at_ms_ != 0) {
            // Down, and waiting out the backoff — which can be 30 s. The press is the best
            // evidence there is that somebody wants the service *now*, so the retry happens on
            // the next tick and the press is held for it, as it is for a model still loading.
            // If the service is back, dictation starts; if not, on_sidecar_lost() drops the
            // press and the notice says why. The microphone stays closed until then.
            reconnect_at_ms_ = clock_.now_ms();
            hold_press(kActivationWaitMs);
            KD_LOG_INFO("hotkey pressed while disconnected from %s; trying again now and holding "
                        "the activation",
                        server_label().c_str());
            if (overlay_ != nullptr) {
                overlay_->set_state(kd::OverlayState::ModelLoading);
                const std::string line = notice_line(true);
                if (line.empty()) {
                    overlay_->clear_hint();
                } else {
                    overlay_->set_hint(line);
                }
                overlay_->show();
            }
            return true;
        }
        // A start of the lip reading helper is under way even while the machine still says DEAD.
        if (!lips() && !connection_can_become_idle(engine().session->state())) {
            KD_LOG_WARN("hotkey pressed while the connection is %s; nothing to wait for",
                        kd::proto::to_string(engine().session->state()));
            set_tray_state(kd::OverlayState::Error);
            // Not silence: the pill says dictation is not happening, and the tray says why.
            show_notice(notice_line(false));
            return false;
        }
        const uint64_t wait_ms = lips() ? kLipActivationWaitMs : kActivationWaitMs;
        hold_press(wait_ms);
        KD_LOG_INFO("hotkey pressed while the model is still loading (%s); holding the "
                    "activation for up to %llu ms",
                    kd::proto::to_string(engine().session->state()),
                    static_cast<unsigned long long>(wait_ms));
        set_tray_state(kd::OverlayState::ModelLoading);
        if (overlay_ != nullptr) {
            overlay_->set_state(kd::OverlayState::ModelLoading);
            overlay_->show();
        }
        return true;
    }

    auto captured = kd::capture_foreground_target();
    if (!captured) {
        // Usually another program is taking the foreground for a moment, so the press is held and
        // tried again on every tick. The deadline of the held press is later than this one, so
        // that the notice below is what the user reads.
        const uint64_t now = clock_.now_ms();
        if (no_foreground_since_ms_ == 0) {
            KD_LOG_WARN("no usable foreground target: %s; holding the press",
                        captured.status().message().c_str());
            no_foreground_since_ms_ = now;
        }
        if (now - no_foreground_since_ms_ < kd::kTargetAwayMs) {
            hold_press(kd::kTargetAwayMs * 2);
            // Not at once: the pill would flash up away from the window and then move to it.
            if (overlay_ != nullptr && now - no_foreground_since_ms_ >= kNoForegroundNoteMs) {
                overlay_->set_state(kd::OverlayState::ModelLoading);
                overlay_->set_hint("Waiting for a window to type into\xE2\x80\xA6");
                overlay_->show();
            }
            return true;
        }
        KD_LOG_WARN("there was still no foreground window; the press was dropped");
        show_notice("Click where you want to type, then start dictation again.");
        return false;
    }
    no_foreground_since_ms_ = 0;
    target_ = captured.value();
    target_absence_.reset();
    if (overlay_ != nullptr) overlay_->set_target_window(target_->top_level);
    // A new target, so nothing is owed to the old one. finish_dictation() clears this on the
    // path every session ends through; this is the belt to that braces, and it matters because
    // the flag decides whether a "]" gets typed into a window that never saw a "[".
    affix_open_ = false;

    // The per-application policy, which decides *how* we type into this target and whether we
    // type into it at all. docs/supported-targets.md is where these come from: they are
    // measurements, not guesses, and this is the mechanism the matrix's tiers are declared
    // through. find_app_policy() existed, was tested, and had never been called.
    if (const kd::AppPolicy* p =
            kd::find_app_policy(settings_.app_policies, target_->process_name)) {
        if (!p->supported) {
            KD_LOG_WARN("policy for %s says unsupported: %s", target_->process_name.c_str(),
                        p->note.empty() ? "(no reason recorded)" : p->note.c_str());
            set_tray_state(kd::OverlayState::Unsupported);
            if (overlay_ != nullptr) {
                overlay_->set_state(kd::OverlayState::Unsupported);
                overlay_->show();
            }
            target_.reset();
            return false;
        }
        KD_LOG_INFO("policy for %s: method=%s%s", target_->process_name.c_str(),
                    kd::to_string(p->method), p->use_ctrl_shift_v ? " ctrl+shift+v" : "");
        // injector.cpp picks the paste chord from TargetIdentity::is_console and says in its own
        // comment that a caller applying an AppPolicy override sets it here. A terminal-style
        // paste chord in a non-terminal is exactly what this flag exists to force.
        if (p->use_ctrl_shift_v) target_->is_console = true;
    }
    injector_->set_config(inject_config_for(target_->process_name));

    // Decided BEFORE a word is spoken. plan.md §1.7: SendInput into a higher-integrity window is
    // silently ignored and the return value does not identify UIPI as the cause, so discovering
    // this after the fact is impossible — the only honest moment to refuse is now.
    if (const kd::InjectStatus s = injector_->check_supported(*target_); s != kd::InjectStatus::Ok) {
        KD_LOG_WARN("refusing to dictate into this target: %s", kd::to_string(s));
        set_tray_state(kd::OverlayState::Unsupported);
        if (overlay_ != nullptr) {
            overlay_->set_state(kd::OverlayState::Unsupported);
            overlay_->show();
        }
        target_.reset();
        return false;
    }

    if (anchor_ != nullptr) anchor_->refresh_caret(target_->focus);

    if (const kd::Status st = open_input(); !st.ok()) {
        KD_LOG_ERROR("microphone unavailable: %s", st.message().c_str());
        target_.reset();
        const std::string& id = settings_.audio_device_id;
        std::string mic = id.empty() ? "the default microphone" : "the selected microphone";
        if (const auto devices = kd::audio::enumerate_capture_devices(); devices) {
            for (const auto& device : *devices) {
                if (id.empty() ? device.is_default : device.id == id) {
                    mic = device.friendly_name;
                    break;
                }
            }
        }
        show_notice("Cannot open " + mic + ". Check the microphone and Windows permissions in Settings.");
        return false;
    }

    // The verdict was being computed and dropped — `apply()` returns void, so a `Refused` press
    // fell straight through to "Listening" and "dictation started" with no `start` on the wire.
    // The session machine's refusals (password field, elevated target, secure desktop) all take
    // that path, and so did the model-load press until the check above. §8's shape exactly: one
    // side decides, the other never asks.
    const kd::SessionMachine::Outcome o = engine().session->on_local(kd::LocalEvent::FinalisePressed);
    apply(o);
    if (o.verdict != kd::Verdict::Sent ||
        engine().session->state() != kd::proto::ConnState::Running || !target_) {
        KD_LOG_WARN("the session machine refused the activation (%s); closing the %s",
                    kd::to_string(engine().session->refusal()), lips() ? "camera" : "microphone");
        close_input();
        target_.reset();
        // The tray and the overlay were already set by SurfaceWarning in apply(); leaving them is
        // the point — the refusal is what the user needs to see.
        return false;
    }

    if (lips()) lips_problem_.clear();

    // Windows resets its idle timers on *input*, and dictation produces none — see
    // keep_display_awake(). Held from here, released on the one path every session ends through.
    keep_display_awake(true);

    // A session starts dictating, never editing (§1), with an empty buffer and nothing hinted.
    editing_ = false;
    review_first_ = false;
    editing_began_ms_ = 0;
    hint_expires_ms_ = 0;
    // Utterance ids restart at 1 with the session (docs/protocol.md §7.3), so a mark left over
    // from the previous one would drop the first utterance of this one on the floor. All three
    // are session-scoped and all three are cleared here, together, for that reason.
    pending_tail_.clear();
    pending_tail_utterance_ = 0;
    abandoned_utterance_ = 0;
    // The transcriber's lag is measured from the newest words the user has seen, and at this
    // instant that is "none yet, and none owed": stamping now means the pill waits a whole
    // kLagNoteMs from activation before it can complain, rather than opening on a caption
    // inherited from the previous session's last utterance. And the translator has heard
    // nothing of this session yet.
    listening_.begin(clock_.now_ms());
    not_hearing_shown_ = false;
    input_level_.store(0.0f, std::memory_order_relaxed);
    scroll_touched_ms_ = 0;
    asr_utterance_open_ = false;
    // Cleared here for the reason note_session_ended() is: the abort paths skip end_dictation
    // entirely, and a queue left behind would spend the next session rewriting the previous
    // one's words at offsets that no longer mean anything.
    cancel_normalize();
    if (overlay_ != nullptr) {
        overlay_->clear_hint();
        // The violation mark is persistent by design (plan.md §1.4: the user has to be able to
        // see which sentence in their document may be wrong), but it is persistent *within the
        // session it belongs to*. clear_violation() existed, was tested by nobody and called by
        // nobody, so the mark outlived its session and every later one: a session ended by
        // `target_changed` left "⚠ target_changed" painted on the pill of the next dictation,
        // and of the one after that, until the process was restarted. Reported as "it warns me
        // the target changed when I start a new dictation somewhere else".
        //
        // Cleared here rather than in finish_dictation() precisely so the mark survives the end
        // of its own session — it is still on screen while the user reads what was typed, and it
        // goes when they start dictating again.
        overlay_->clear_violation();
        overlay_->scroll_to_bottom();
        // docs/editing.md §5.1: WS_EX_TRANSPARENT is dropped **only for the duration of a
        // composing session**, so that a click meant for the pill lands on the pill instead of
        // moving the target's caret. WS_EX_NOACTIVATE stays set, which is what keeps the target
        // foreground and `validate_target` passing.
        overlay_->set_click_through(!(composing() && settings_.editing.mouse) &&
                                    !review_.has_value());
    }
    push_edit_view();

    // A session is starting, so whatever the tray was explaining about the connection is over;
    // left set, it would replace "LISTENING (mic open)" in the tooltip with an old failure.
    engine().reason.clear();
    notice_expires_ms_ = 0;
    notice_after_session_ = false;
    set_tray_state(kd::OverlayState::Listening);
    if (overlay_ != nullptr) {
        overlay_->set_state(kd::OverlayState::Listening);
        overlay_->show();
    }
    // Only an accepted session with a ready preview may take editing keys.
    hotkey_->note_session_started(kind);
    // After the target is settled and the session id exists, so the header describes the session
    // that is actually about to run rather than the one that was requested.
    corpus_open();
    KD_LOG_INFO("dictation started by %s: process=%s pid=%lu password_field=%d console=%d compose=%d",
                lips() ? "lip reading" : "voice",
                target_->process_name.c_str(),
                static_cast<unsigned long>(target_->process_id),
                target_->is_password_field ? 1 : 0, target_->is_console ? 1 : 0,
                composing() ? 1 : 0);
    return true;
}

// The hotkey (or Esc, or stop-on-input) has ended the *user's* part of the session. The session
// itself is not over: `stop` has only just gone out, and the `final` it asks for — the tail of the
// utterance, the part nothing has committed yet — is still to come.
//
// So the target is deliberately NOT released here. It was released here once, and the effect was
// that every session lost its last words: `final` arrived a few milliseconds later, perform_commit
// found no target and returned, and the text went nowhere. The microphone closes now (nothing more
// will be transcribed), the target closes at `stopped`.
// ─── Keeping the screen alive while the user is only talking ────────────────────────────────
//
// Windows resets its idle timers on *input*. Dictation produces none: the whole point is that the
// user is talking instead of typing, so to the power manager a long utterance is indistinguishable
// from a machine nobody is sitting at. The display blanks mid-sentence, and waking it moves the
// foreground — which plan.md §1.7 reads, correctly, as the target changing, so the next commit
// ends the session and offers a copy in the tray. The session was lost to the *screen
// blanking*, not to anything the user did, and the log said `target_changed` with no hint that
// the power manager was involved.
//
// ES_DISPLAY_REQUIRED is the narrow request that fixes it, and ES_SYSTEM_REQUIRED goes with it so
// the machine does not suspend under an open microphone. ES_CONTINUOUS makes this a state rather
// than a one-shot poke, so it is set once per session instead of on every tick — and the state is
// **per-thread**, which is why both calls are made from the message-loop thread (begin_dictation
// and finish_dictation are only ever reached from the window procedure). ES_AWAYMODE_REQUIRED is
// deliberately not requested: nothing here needs to keep running with the screen off, and asking
// for it would suppress the user's sleep button.
void App::keep_display_awake(bool on) {
    if (display_awake_ == on) return;
    const EXECUTION_STATE want =
        on ? (ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED) : ES_CONTINUOUS;
    // Returns the previous state, and 0 for failure. Not fatal either way — the worst case is the
    // behaviour this function was written to fix — but it is not allowed to fail silently, or the
    // next lost session would be diagnosed from scratch.
    if (SetThreadExecutionState(want) == 0) {
        KD_LOG_WARN("SetThreadExecutionState failed; the screen may blank mid-dictation");
        return;
    }
    display_awake_ = on;
    KD_LOG_DEBUG("display sleep %s", on ? "inhibited for this session" : "released");
}

void App::end_dictation(kd::LocalEvent why) {
    // Esc while an activation is still waiting for the model cancels the wait. It has to be
    // handled before the guard below, which returns early precisely because none of the things it
    // checks for exist yet: no target was captured and no microphone was opened. Without this the
    // flag would survive Esc and the session would start on its own once the model loaded.
    if (activation_pending_) {
        drop_press(kd::to_string(why));
        return;
    }

    if (engine().session == nullptr || !target_.has_value() || finalizing_) return;

    KD_LOG_INFO("dictation ending: %s", kd::to_string(why));
    corpus_.stop_video();

    // Esc is the one gesture that means "throw this away" (plan.md §1.8 cancels rather than
    // finalises, so the undecoded tail is dropped too). Under Cadence::EndOfSession that has to
    // discard the accumulated buffer as well, or Esc would type in everything the user just asked
    // to abandon — the exact opposite of what they pressed.
    if (why == kd::LocalEvent::EscPressed) {
        KD_LOG_INFO("discarding %zu deferred bytes: Esc cancels the session", edit_.size());
        edit_.clear();
        cancel_normalize();
        // The user asked for this text to go away. Leaving a copy on disk would be the one thing
        // they explicitly said not to do.
        // The user may have cancelled just after deleting the last word.
        if (settings_.crash_recovery && !corpus_skip_) clear_saved_text(true, false);
        recovery_dirty_ = false;
    }

    apply(engine().session->on_local(why));

    close_input();
    if (why == kd::LocalEvent::EscPressed) {
        if (lips()) lips_->discard_saved();
        corpus_.discard_video();
    }
    hotkey_->note_session_ended();

    finalizing_ = true;
    // A sidecar that never answers must not strand the target forever: a real model's flush can
    // take a moment, so the grace is generous, but it is finite and it is logged when it expires.
    finalize_deadline_ms_ = clock_.now_ms() + (lips() ? kLipFinalizeGraceMs : kFinalizeGraceMs);
    set_tray_state(kd::OverlayState::Finalizing);
    if (overlay_ != nullptr) {
        // A finish gesture is the user's approval of the compose buffer. From this point on the
        // text belongs in the target, not in a second, expanded copy over the target while
        // SendInput types it. (Esc has already emptied `edit_` above.)
        // Clear only the overlay: `edit_` remains intact and is still the source of truth for
        // flush_deferred_commits(). A final hypothesis or a late normalizer reply can still grow
        // that buffer after this transition, so render_preview() also refuses to repopulate the
        // preview while `finalizing_` is true.
        overlay_->clear_hint();
        overlay_->set_edit_view(false, 0, 0, 0);
        overlay_->set_text({}, {});
        overlay_->set_input_level(0.0f);
        overlay_->set_transcriber_lag(0);
        overlay_->set_click_through(!review_.has_value());
        overlay_->set_state(kd::OverlayState::Finalizing);

        // Rendering normally happens on the 50 ms tick. The final response can already be queued,
        // though, and injection is synchronous on this UI thread; waiting for the tick would leave
        // the old transcript visible for the whole injection. Paint the compact "Finishing..."
        // indicator before any final response is allowed to start that work.
        overlay_->render();
        publish_pill_rect();
    }
}

// docs/editing.md §7.4 and plan.md §1.6: what the pill says about the microphone, once per
// tick, from the two facts the user actually wants and neither of which it had.
//
// `Speaking` was declared in overlay.h from the beginning — with a dot colour, a tray tint and a
// tooltip of its own — and **nothing in the client ever set it**. So the pill's only answer to
// "is it hearing me?" was a green dot that looked the same whether the device was open, muted or
// gone, and its only answer to "why is nothing appearing?" was silence. Both are answered here.
//
// The hysteresis is not decoration. One threshold at a speaking voice's level would flip the
// state at the syllable rate, and every flip repaints the pill *and* redraws the tray icon.
void App::publish_listening_state() {
    if (overlay_ == nullptr) return;

    const bool open = target_.has_value() && !finalizing_ && !editing_ && audio_running_;
    if (!open) {
        // The device is closed. The level is stale by definition and the lag is not the user's
        // problem any more; both are cleared so a resumed session does not open on the last
        // frame of the previous one.
        input_level_.store(0.0f, std::memory_order_relaxed);
        overlay_->set_input_level(0.0f);
        overlay_->set_transcriber_lag(0);
        overlay_->set_not_hearing(false);
        listening_.mic_closed();
        not_hearing_shown_ = false;
        return;
    }

    const float level = input_level_.load(std::memory_order_relaxed);
    overlay_->set_input_level(level);

    // Schmitt trigger. `kSpeakOn` is above a quiet room and below a dictating voice; `kSpeakOff`
    // is low enough that ordinary between-word gaps do not drop out of Speaking, which is what
    // makes the tray icon settle instead of blinking through a sentence.
    constexpr float kSpeakOn = 0.34f;
    constexpr float kSpeakOff = 0.18f;
    const bool was_speaking = engine().state == kd::OverlayState::Speaking;
    // Only ever between these two. Warning is raised by a stability violation *during* a
    // session and is a persistent mark on text that may be wrong (plan.md §1.4); a meter that
    // pushed the pill back to Listening on the next tick would erase it, and the user would
    // never see which sentence was flagged.
    if (!was_speaking && engine().state != kd::OverlayState::Listening) return;
    const bool speaking = was_speaking ? (level > kSpeakOff) : (level >= kSpeakOn);
    const kd::OverlayState want =
        speaking ? kd::OverlayState::Speaking : kd::OverlayState::Listening;
    if (engine().state != want) {
        set_tray_state(want);
        overlay_->set_state(want);
    }

    // What the note line says (listening_note.h): nothing, "still transcribing, Ns behind", or
    // "not hearing you, speak up or check the microphone".
    //
    // Both are only worth saying in the state the complaint they answer describes — *talking*
    // and seeing nothing — and the watch keeps that rule: stop speaking, and the endpointer's
    // `endpoint_silence_ms` plus the flush mean the words land seconds after the last syllable,
    // on schedule, which the first version of the lag note announced as a stall on every pause.
    //
    // What the watch adds is the translator's word on whether it hears the voice at all. The
    // meter cannot tell "heard, and the words are late" from "never heard", and on 2026-10-31 it
    // called a voice at the endpointer's -55 dBFS floor "still transcribing" while nothing was.
    // Without that word (a translator that did not answer `speech` in `hello_ack`) the watch
    // falls back to the meter alone, exactly as before.
    const kd::ListeningNote note = listening_.tick(clock_.now_ms(), speaking);
    overlay_->set_transcriber_lag(note.lag_ms);
    overlay_->set_not_hearing(note.not_hearing);
    if (note.not_hearing != not_hearing_shown_) {
        not_hearing_shown_ = note.not_hearing;
        // At INFO: "the pill said it could not hear me" has to be answerable from the log, and
        // it changes at most a few times a session.
        KD_LOG_INFO("pill: %s (meter level %.2f, translator %s)",
                    note.not_hearing ? "not hearing you — the meter hears speech the translator "
                                       "does not"
                                     : "not-hearing note cleared",
                    static_cast<double>(level), listening_.hearing() ? "hearing" : "silent");
    }
}

void App::render_preview(std::string_view tail) {
    if (overlay_ == nullptr) return;

    // Once the user has committed, keep the overlay collapsed to its finalizing status. The last
    // `final` and any normalizer result arrive after end_dictation() by design; both pass through
    // here before the composed buffer is injected, and neither should resurrect the transcript
    // the user just dismissed. This affects display only — perform_commit still appends those
    // bytes to `edit_`, and finish_dictation() still injects the complete buffer.
    if (finalizing_) {
        overlay_->set_text({}, {});
        return;
    }

    // The overlay's two colours mean "settled" (opaque) and "still moving" (60% alpha), and under
    // a deferred cadence that maps onto something real for the first time: everything already
    // accumulated is settled and merely waiting for a keystroke, while the tail of the current
    // utterance is still being revised. With Cadence::Immediate the settled half is in the
    // document rather than in the overlay, so there is nothing to put in it.
    if (settings_.stability_in_effect(input_).cadence == kd::Cadence::EndOfSession) {
        if (edit_.empty() || tail.empty()) {
            overlay_->set_text(edit_.text(), tail);
            push_edit_view();
            return;
        }
        // The separator, from the one function that decides where it goes. Read
        // join_settled_and_tail() for why there is a space at all; read it *here* because
        // settle_pending_tail() commits what this line displays, and a join that differed
        // between the two would commit text the user had not been shown.
        std::string settled;
        join_settled_and_tail(edit_.text(), std::string_view{}, true, settled);
        overlay_->set_text(settled, tail);
        push_edit_view();
        return;
    }
    overlay_->set_text(tail, {});
}

// docs/editing.md §7. The caret and the selection are offsets into the string set_text() has just
// been given, so they are pushed immediately after it and never on their own: an offset that
// arrives without the text it indexes is an offset into the previous frame.
// ─── The rewriter (normalizer.h) ────────────────────────────────────────────────────────────

void App::note_rewriter_host() {
    const std::string speech = url_authority(settings_.server.url);
    const std::string rewriter = url_authority(settings_.normalizer.url);
    const bool shared = !speech.empty() && speech == rewriter;
    if (shared == rewriter_shares_the_speech_host_) return;
    rewriter_shares_the_speech_host_ = shared;
    // At INFO because it changes when the rewrite reaches the pill, and "why did the rewriting
    // stop happening while I talk" has to be answerable from the log.
    KD_LOG_INFO("the rewriter is %s the speech service (%s vs %s); rewrites %s",
                shared ? "on" : "not on", rewriter.empty() ? "(none)" : rewriter.c_str(),
                speech.empty() ? "(none)" : speech.c_str(),
                shared ? "wait for a pause in speech" : "go out as soon as a chunk closes");
}

void App::pump_normalize() {
    if (normalizer_ == nullptr) return;
    // Belt and braces with Settings::normalise(), which already forces `enabled` off under any
    // other cadence. Stated here too because this is the line that would corrupt a document if
    // the forcing ever regressed: under Cadence::Immediate the text is already typed.
    if (settings_.stability_in_effect(input_).cadence != kd::Cadence::EndOfSession) return;
    if (editing_) return;
    // One at a time and in order. The alternative — every chunk in flight at once — would have
    // them answering out of order into a buffer addressed by byte offset, and would put several
    // requests on a small model that serves one utterance in a fraction of the pause that ended
    // it. The queue behind this is what makes the serialisation free.
    if (normalize_pending_id_ != 0) return;

    // And not while the recogniser is mid-utterance, **when the two are the same machine**.
    //
    // A chunk is queued at an utterance boundary because that is meant to be the one moment in a
    // session when both models are idle: the endpointer has just fired on silence, so nothing is
    // decoding. For a speaker who pauses between sentences that holds. For one who does not, the
    // boundary is `soft_max_utterance_ms` firing at 20 s while the speech never stops — and then
    // the rewrite and the next preview hop are two requests on one GPU, with the preview the one
    // the speaker is waiting to see.
    //
    // Measured 2026-08-31 against a shared host: rewrites took 0.5 s at 90 bytes and 2.5 s at
    // 505, every one of them overlapping speech, and the previews they were competing with are
    // whole-utterance re-decodes that grow with the sentence. What the user saw was a preview
    // that stopped moving as soon as they talked for more than a few seconds.
    //
    // Gated on the two addresses rather than applied always, because the contention is the only
    // reason to hold: point `normalizer.url` at a different machine and there is nothing to
    // wait for, and the rewrite should land in the pill as soon as the chunk is closed. The
    // finalize path is exempt for the obvious reason — nothing is decoding after `stop`, and
    // `stopped` is already waiting on this queue.
    if (rewriter_shares_the_speech_host_ && asr_utterance_open_ && !finalizing_) return;

    while (!normalize_chunks_.empty()) {
        const std::string& chunk = normalize_chunks_.front();
        // plan.md §1.6's leading space stays here and is put back when the answer lands. The
        // model is being asked to rewrite an utterance, not to preserve the whitespace that
        // joins it to the one before.
        const size_t lead = chunk.find_first_not_of(" \t\n");
        std::string sent = lead == std::string::npos ? std::string() : chunk.substr(lead);

        const uint64_t id = sent.empty() ? 0 : normalizer_->request(sent);
        if (id != 0) {
            normalize_sent_ = std::move(sent);
            normalize_pending_id_ = id;
            normalize_active_ = true;
            return;
        }

        // The module declined it — disabled, empty, or past max_bytes, each logged there with
        // the reason. It settles as spoken rather than standing in front of the chunks behind
        // it: one oversized utterance must not stop the rest of the session being rewritten.
        normalize_settled_bytes_ += chunk.size();
        normalize_chunks_.pop_front();
    }
}

void App::cancel_normalize() {
    if (normalizer_ != nullptr) normalizer_->cancel_all();
    normalize_pending_id_ = 0;
    normalize_active_ = false;
    finish_awaiting_normalize_ = false;
    normalize_chunks_.clear();
    normalize_sent_.clear();
    normalize_settled_bytes_ = 0;
}

void App::drain_normalize_queue() {
    std::vector<kd::Normalizer::Result> batch;
    {
        std::lock_guard<std::mutex> lock(normalize_mutex_);
        batch.swap(normalize_queue_);
    }

    for (kd::Normalizer::Result& r : batch) {
        // Everything below is a reason to leave the raw text alone. The user keeps their words in
        // every one of them; that is the whole failure policy (normalizer.h).
        if (r.id != normalize_pending_id_) {
            KD_LOG_DEBUG("ignoring normalize #%llu: superseded",
                         static_cast<unsigned long long>(r.id));
            continue;
        }
        normalize_pending_id_ = 0;
        if (normalize_chunks_.empty()) {
            // Cannot happen: the queue is only popped here, after the answer for its front has
            // been dealt with. Checked anyway, because the alternative to checking is indexing
            // the buffer with a length taken from a chunk that is not there.
            KD_LOG_WARN("normalize #%llu answered with no chunk waiting for it",
                        static_cast<unsigned long long>(r.id));
            continue;
        }

        // The chunk this answers, and where it sits in the pill. Both are taken now, and the
        // bytes are marked settled whatever the verdict below turns out to be: the only question
        // left about them is whether they end up the model's words or the speaker's.
        const std::string chunk = normalize_chunks_.front();
        normalize_chunks_.pop_front();
        const size_t at = normalize_settled_bytes_;
        normalize_settled_bytes_ += chunk.size();

        if (!r.status.ok()) {
            KD_LOG_WARN("normalize #%llu failed after %llu ms (%s); the text stands as spoken",
                        static_cast<unsigned long long>(r.id),
                        static_cast<unsigned long long>(r.elapsed_ms),
                        r.status.to_string().c_str());
        } else if (editing_ || !composing()) {
            // The user started editing, or the session ended, between the request and the
            // answer. Their text wins.
            KD_LOG_DEBUG("dropping normalize #%llu: the buffer is no longer ours to rewrite",
                         static_cast<unsigned long long>(r.id));
        } else if (r.raw.size() > chunk.size() || at + chunk.size() > edit_.size() ||
                   edit_.text().compare(at, chunk.size(), chunk) != 0) {
            // The chunk is not where it was put. Nothing in the dictating half of a session
            // moves it — speech only appends, and the first edit key cancels the rewriter
            // outright — so this is a bug rather than a race, and splicing on a stale offset
            // would corrupt the buffer in a way the user would have to notice by reading.
            KD_LOG_WARN("dropping normalize #%llu: the chunk is no longer at offset %zu",
                        static_cast<unsigned long long>(r.id), at);
        } else {
            const kd::GuardResult g =
                kd::guard_verdict(r.raw, r.normalized, settings_.normalizer.protect_terms);
            if (!g.accepted()) {
                // Named, not counted. bench/metrics.py:675 predicted `sm 120` for `sm_120`
                // before this model existed, and a log line that says which term died is the
                // difference between tuning the term table and guessing at it.
                //
                // Per chunk, this rejection is also cheaper than it used to be: one utterance
                // stands as spoken among rewritten neighbours, where the whole-buffer form threw
                // away the rewrite of everything the user had said so far.
                KD_LOG_WARN("normalize #%llu rejected (%s%s%s); the chunk stands as spoken",
                            static_cast<unsigned long long>(r.id), kd::to_string(g.verdict),
                            g.lost_term.empty() ? "" : ": ", g.lost_term.c_str());
            } else {
                KD_LOG_INFO("normalize #%llu applied in %llu ms at %zu: %zu -> %zu bytes",
                            static_cast<unsigned long long>(r.id),
                            static_cast<unsigned long long>(r.elapsed_ms), at, r.raw.size(),
                            r.normalized.size());
                // The chunk is replaced where it lies; everything before it is already settled
                // and everything after it is raw and still queued, so both survive untouched and
                // the queue's offsets shift with the buffer rather than against it.
                const std::string& cur = edit_.text();
                const size_t lead = chunk.size() - r.raw.size();  // the space §1.6 put on
                std::string next = cur.substr(0, at + lead);
                next += r.normalized;
                next += cur.substr(at + chunk.size());
                edit_.set_text(next);
                recovery_dirty_ = true;
                if (corpus_.active()) {
                    // Both halves, because which one is *better* is the question a corpus exists
                    // to answer: `raw` is what the recogniser produced and `text` is what the
                    // rewriter made of it, and an evaluation that only kept one could not score
                    // the other.
                    kd::json::Value ev = kd::json::Value::object();
                    ev.set("at", kd::json::Value::number(static_cast<int64_t>(at)));
                    ev.set("raw", kd::json::Value::string(r.raw));
                    ev.set("text", kd::json::Value::string(r.normalized));
                    ev.set("elapsed_ms",
                           kd::json::Value::number(static_cast<int64_t>(r.elapsed_ms)));
                    corpus_.event("normalize", std::move(ev));
                }
                normalize_settled_bytes_ = at + lead + r.normalized.size();
                render_preview({});
            }
        }

        // The next chunk goes out now rather than at the next utterance boundary: a queue that
        // built up during a fast passage drains through the pause instead of waiting for one
        // pause per chunk.
        pump_normalize();

        // A session that was waiting on this may now end — but only once the queue behind it is
        // empty too, or the last utterances would be committed raw with their answers in flight.
        if (finish_awaiting_normalize_ && normalize_pending_id_ == 0 &&
            normalize_chunks_.empty()) {
            finish_awaiting_normalize_ = false;
            finish_dictation("stopped");
        }
    }
}

void App::push_edit_view() {
    if (overlay_ == nullptr) return;
    overlay_->set_edit_view(composing() && editing_, edit_.caret(), edit_.selection_begin(),
                            edit_.selection_end());
    // §7.5's legend, from the same funnel and for the same reason: its inputs follow the
    // session (the binding can be re-bound while one is not running, and `composing()` needs a
    // target), and the overlay ignores a push that changes nothing. Which keys the line names is
    // the overlay's decision from the state it is painting — this only supplies the facts it
    // cannot see — how the chord is spelled, whether the pill is a compose buffer, and whether
    // the binding is held or toggled.
    const kd::HotkeySpec& keys = settings_.hotkey_of(input_);
    overlay_->set_key_legend(keys.to_display_string(), composing(), keys.push_to_talk);
}

// ─── The dictation corpus (corpus.h) ────────────────────────────────────────────────────────

void App::corpus_open() {
    if (corpus_skip_) return;
    if (lips()) {
        // Only the pictures lip reading works with, so that a later fine-tuning can learn from them
        // and from the text as it was corrected.
        if (!settings_.corpus.lips) return;
        kd::json::Value h = kd::json::Value::object();
        h.set("model", kd::json::Value::string(engine().model));
        h.set("target", kd::json::Value::string(target_.has_value() ? target_->process_name
                                                                    : std::string()));
        h.set("pause_ms", kd::json::Value::number(static_cast<int64_t>(lips_pause_ms_)));
        if (const kd::Status st =
                corpus_.open_lips(settings_.corpus, engine().session->current_session_id(), h);
            !st.ok()) {
            KD_LOG_WARN("not recording this session: %s", st.message().c_str());
        } else {
            lips_->save(corpus_.session_dir());
        }
        return;
    }
    if (!settings_.corpus.enabled) return;

    // Everything a replay needs to reproduce the conditions, because a corpus whose entries were
    // recorded under settings nobody wrote down cannot be compared with anything. The decoding
    // parameters matter as much as the model name: `endpoint_silence_ms` decides where utterances
    // break, and a different value is a different segmentation of the same speech.
    kd::json::Value h = kd::json::Value::object();
    h.set("model", kd::json::Value::string(engine().model.empty() ? settings_.server.model
                                                                 : engine().model));
    h.set("service", kd::json::Value::string(server_label()));
    h.set("language", kd::json::Value::string(std::string("en")));
    h.set("target", kd::json::Value::string(target_.has_value() ? target_->process_name
                                                                : std::string()));
    h.set("cadence", kd::json::Value::string(std::string(
                         settings_.stability.cadence == kd::Cadence::EndOfSession
                             ? "end-of-session"
                             : "immediate")));
    h.set("endpoint_silence_ms",
          kd::json::Value::number(static_cast<int64_t>(settings_.session.endpoint_silence_ms)));
    h.set("live_preview", kd::json::Value::boolean(settings_.server.live_preview_in_effect()));
    h.set("normalizer", kd::json::Value::boolean(settings_.normalizer.enabled));

    if (const kd::Status st = corpus_.open(settings_.corpus, engine().session != nullptr ? engine().session->current_session_id()
                                                              : std::string(),
                    h);
        !st.ok()) {
        // Never fatal, and never a dialog. A corpus that cannot be written is a collection run
        // that misses a session; a dictation that refuses to start because of it would be a
        // research tool breaking the tool it is researching.
        KD_LOG_WARN("not recording this session: %s", st.message().c_str());
    } else if (audio_running_) {
        corpus_.start_video();
    }
}

void App::corpus_note_text(const kd::proto::Message& m) {
    if (!corpus_.active()) return;
    const auto* p = m.get_if<kd::proto::PartialMsg>();
    const auto* f = m.get_if<kd::proto::FinalMsg>();
    if (p == nullptr && f == nullptr) return;

    kd::json::Value e = kd::json::Value::object();
    // `audio_pos_ms` is the protocol's own offset into the session's audio (docs/protocol.md
    // §8.1), and it is what makes the recording and the hypotheses one artefact rather than two:
    // utterance boundaries are *derived* from these numbers offline, using exactly the values the
    // live session used, instead of being guessed at by re-running a VAD over the WAV.
    e.set("utt", kd::json::Value::number(
                     static_cast<int64_t>(p != nullptr ? p->utterance_id : f->utterance_id)));
    e.set("seq", kd::json::Value::number(
                     static_cast<int64_t>(p != nullptr ? p->seq : f->seq)));
    // Both fields are optional on one message type and required on the other (protocol.h), and
    // an absent one is written as null rather than as zero: a corpus that turned "the server did
    // not say" into "the server said 0" would put a false offset into the one column the offline
    // segmentation is derived from.
    if (lips()) {
        // Its pictures. The file can be missing: a full disk, or a recording that began later.
        char clip[32];
        std::snprintf(clip, sizeof clip, "sentence-%02llu.npz",
                      static_cast<unsigned long long>(f != nullptr ? f->utterance_id : 0));
        e.set("clip", kd::json::Value::string(std::string(clip)));
    } else if (p != nullptr) {
        e.set("audio_pos_ms", p->audio_pos_ms.has_value()
                                  ? kd::json::Value::number(*p->audio_pos_ms)
                                  : kd::json::Value::null());
        e.set("stable", kd::json::Value::number(static_cast<int64_t>(p->stable_bytes)));
    } else {
        e.set("audio_pos_ms", kd::json::Value::number(f->audio_pos_ms));
        e.set("stable", f->stable_bytes.has_value()
                            ? kd::json::Value::number(static_cast<int64_t>(*f->stable_bytes))
                            : kd::json::Value::null());
    }
    e.set("text", kd::json::Value::string(p != nullptr ? p->text : f->text));
    corpus_.event(p != nullptr ? "partial" : "final", std::move(e));
}

// Beside the text, so a recording answers "did the translator hear this stretch at all?" without
// re-running its endpointer over the WAV — the first question a "words missing" report asks.
void App::corpus_note_speech(const kd::proto::SpeechMsg& sp) {
    if (!corpus_.active()) return;
    kd::json::Value e = kd::json::Value::object();
    e.set("heard", kd::json::Value::boolean(sp.heard));
    e.set("audio_pos_ms", sp.audio_pos_ms.has_value() ? kd::json::Value::number(*sp.audio_pos_ms)
                                                      : kd::json::Value::null());
    corpus_.event("speech", std::move(e));
}

// ─── Crash recovery ─────────────────────────────────────────────────────────────────────────

std::filesystem::path App::recovery_path() {
    // Beside settings.json, which is already the program's own per-user directory and is already
    // created by the time anything here runs.
    return kd::default_settings_path().parent_path() / "recover.txt";
}

void App::save_recovery() {
    recovery_dirty_ = false;
    recovery_saved_ms_ = clock_.now_ms();
    if (!settings_.crash_recovery || corpus_skip_) return;

    if (edit_.empty()) {
        // After a session an empty buffer can mean that its text could not be inserted. The file
        // is then the copy that survives a crash.
        if (!target_ && (delivery_.has_value() || !undelivered_.empty())) return;
        clear_recovery("the buffer is empty");
        return;
    }

    const std::filesystem::path final_path = recovery_path();
    std::filesystem::path tmp = final_path;
    tmp += ".tmp";

    // Written whole to a temporary and then moved over the target. A plain overwrite would spend
    // the whole write with the file truncated, and the one moment this file has to be readable is
    // the moment the process dies — which is precisely the window a truncating write opens.
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            KD_LOG_WARN("could not open %s for the recovery copy; this session is not protected",
                        tmp.string().c_str());
            return;
        }
        const std::string& text = edit_.text();
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) {
            KD_LOG_WARN("the recovery copy could not be written; this session is not protected");
            return;
        }
    }
    // MOVEFILE_WRITE_THROUGH so the rename is on the disk before this returns. Without it the
    // rename can sit in the cache, which is the same failure the temporary file exists to avoid.
    if (MoveFileExW(tmp.wstring().c_str(), final_path.wstring().c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        KD_LOG_WARN("could not replace %s with the recovery copy (error %lu)",
                    final_path.string().c_str(), GetLastError());
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        return;
    }
    KD_LOG_DEBUG("recovery copy written: %zu bytes", edit_.size());
}

// ─── The post-submission review ─────────────────────────────────────────────────────────────

void App::begin_review(const std::string& text, const kd::InjectResult& res,
                       const kd::TargetIdentity& target) {
    if (text.empty() || overlay_ == nullptr) return;
    if (res.status != kd::InjectStatus::Ok) return;  // a failure already says so in the tray

    Review r;
    r.text = text;
    r.method = res.typed_instead ? kd::InjectMethod::SendInput : injector_->config().method;
    r.target = target;
    r.process_name = target.process_name;
    // One label for both retries, deliberately. "Type it again" and "Copy and paste" named the
    // *mechanism*, which is ours to worry about and not the user's — and they named it wrongly
    // often enough to be confusing, since which one appears depends on what already ran. The
    // user's question is only ever "that did not work, try something else", so the button says
    // that and the code picks whichever method has not been tried yet.
    static constexpr const char* kSendAnotherWay = "Send another way";
    review_actions_.clear();
    std::vector<std::string> labels;
    if (r.method == kd::InjectMethod::Clipboard) {
        review_actions_.push_back(ReviewAction::Copy);
        labels.emplace_back("Copy");
        review_actions_.push_back(ReviewAction::TypeAgain);
        labels.emplace_back(kSendAnotherWay);
    } else {
        review_actions_.push_back(ReviewAction::Copy);
        labels.emplace_back("Copy");
        review_actions_.push_back(ReviewAction::CopyAndPaste);
        labels.emplace_back(kSendAnotherWay);
    }

    review_ = std::move(r);
    // The hook has to know, or the pill can only ever be closed by moving focus — which was the
    // first thing anybody who used it reported. It is the only path that sees a keystroke or a
    // click that goes somewhere else, because the pill never takes focus and this process is not
    // the foreground one.
    if (hotkey_ != nullptr) hotkey_->set_review_open(true);
    // The condition, in four words, above the buttons — through set_hint because that line is
    // already measured and drawn, so this costs no layout of its own. It names what the user is
    // being asked to look for. An earlier version said "If that did not land:", which described
    // the mechanism in a word nobody outside this codebase uses.
    overlay_->set_hint("Text didn't arrive?");
    overlay_->set_actions(labels);
    overlay_->show();  // a delivery that had to wait can outlive the pill
}

void App::end_review(const char* why) {
    if (!review_.has_value()) return;
    KD_LOG_DEBUG("the post-submission pill closed: %s", why);
    if (review_->unsent && overlay_ != nullptr) overlay_->set_state(kd::OverlayState::Idle);
    review_.reset();
    review_actions_.clear();
    if (hotkey_ != nullptr) hotkey_->set_review_open(false);
    if (overlay_ != nullptr) {
        overlay_->clear_hint();
        overlay_->clear_actions();
        // **And hide it.** finish_dictation skips its own hide() while a review is up, so this
        // is the other half of that skip and the only thing that ever runs it. Without this the
        // pill lost its buttons and then sat there empty for the rest of the process's life,
        // which is exactly what the first person to use it saw.
        overlay_->hide();
        // The pill is gone, so the hook must stop believing there is one to click inside — the
        // same reason finish_dictation publishes an empty rectangle after its own hide().
        publish_pill_rect();
    }
}

void App::apply_review_action(size_t index) {
    if (!review_.has_value() || index >= review_actions_.size()) return;
    const ReviewAction action = review_actions_[index];
    // Copied out before anything can clear it: every branch below ends the review, and the
    // clipboard and injection calls both run long enough for a tick to land in between.
    const Review r = *review_;

    switch (action) {
        case ReviewAction::Copy:
            // set_clipboard_text, not the clipboard injection method — that one restores the
            // previous contents, which is the opposite of what a recovery wants. injector.h keeps
            // the two entry points apart for this caller.
            if (kd::set_clipboard_text(r.text)) {
                KD_LOG_INFO("the last dictation (%zu bytes) is on the clipboard", r.text.size());
            } else {
                end_review("clipboard busy");
                offer_copy(r.text, r.target);
                return;
            }
            if (r.unsent) {
                undelivered_.clear();
                clear_recovery("copied by the user");
                set_tray_state(kd::OverlayState::Idle);
            }
            end_review("copied");
            return;

        case ReviewAction::SendUnsent:
            end_review("sending it again");
            // The click on the pill is what lets this process hand the foreground over.
            SetForegroundWindow(reinterpret_cast<HWND>(r.target.top_level));
            start_delivery(r.text, r.target);
            show_waiting();
            return;

        case ReviewAction::Close:
            end_review("closed by the user");
            return;

        case ReviewAction::TypeAgain:
        case ReviewAction::CopyAndPaste: {
            const bool retype = action == ReviewAction::TypeAgain;
            const kd::InjectMethod other =
                retype ? kd::InjectMethod::SendInput : kd::InjectMethod::Clipboard;

            if ((retype && r.text.find_first_of("\r\n\t") != std::string::npos) ||
                !kd::validate_target(r.target)) {
                end_review("the target moved");
                offer_copy(r.text, r.target);
                return;
            }

            kd::InjectConfig cfg = injector_->config();
            cfg.method = other;
            injector_->set_config(cfg);
            const kd::InjectResult res = injector_->inject(r.target, r.text);
            injector_->set_config(settings_.inject);

            if (res.status != kd::InjectStatus::Ok) {
                KD_LOG_ERROR("the retry with %s failed: %s", kd::to_string(other),
                             kd::to_string(res.status));
                end_review("the retry failed");
                offer_copy(r.text, r.target);
                return;
            }

            KD_LOG_INFO("retried %zu bytes with %s", r.text.size(), kd::to_string(other));
            // The click is the evidence, and it is evidence of a *negative*: the user is saying
            // the default did not work here. Whether this retry worked is not observable either
            // — Ok means the same thing it meant the first time — so the policy is written from
            // what was reported, and its note says so.
            if (!res.typed_instead) {
                remember_app_policy(other, retype ? "the paste chord was reported not to arrive"
                                                  : "paced SendInput was reported not to arrive");
            }
            end_review("retried");
            return;
        }
    }
}

void App::save_settings_now(const char* why) {
    if (const kd::Status st = kd::save_settings(settings_, kd::default_settings_path());
        !st.ok()) {
        // No message box: this runs from a click on the pill, and a modal dialog over a recovery
        // the user is in the middle of would be the wrong place to learn about a disk error. The
        // policy is in effect for this run either way; the log says it will not survive a restart.
        KD_LOG_ERROR("%s but could not be saved: %s", why, st.message().c_str());
        return;
    }
    KD_LOG_DEBUG("settings saved: %s", why);
}

void App::remember_app_policy(kd::InjectMethod worked, const char* why) {
    if (!review_.has_value() || review_->process_name.empty()) return;
    const std::string exe = review_->process_name;

    std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &now);
    char day[16] = {};
    std::strftime(day, sizeof(day), "%Y-%m-%d", &tm);

    std::string note = "learned from the pill ";
    note += day;
    note += ": ";
    note += why;

    // Through find_app_policy rather than a comparison written here, so that "which entry does
    // this executable match" has one answer — the same one the injector uses when it picks the
    // method at session start. A second matching rule is how a policy comes to be learned onto an
    // entry that is not the one being applied.
    if (const kd::AppPolicy* found = kd::find_app_policy(settings_.app_policies, exe)) {
        kd::AppPolicy& p =
            settings_.app_policies[static_cast<size_t>(found - settings_.app_policies.data())];
        if (p.method == worked) return;  // already says this; nothing to write and nothing to log
        // A hand-written note is the only record of why somebody chose that method. Keeping it
        // ahead of ours costs one line and is the difference between a settings file that
        // remembers its own reasoning and one that overwrites it with today's guess.
        if (!p.note.empty()) {
            note += " (was ";
            note += kd::to_string(p.method);
            note += "; ";
            note += p.note;
            note += ")";
        }
        p.method = worked;
        p.note = note;
        p.supported = true;
        save_settings_now("a per-app injection policy was learned");
        KD_LOG_INFO("%s now defaults to %s: %s", exe.c_str(), kd::to_string(worked), why);
        return;
    }

    kd::AppPolicy p;
    p.process_name = exe;
    p.method = worked;
    p.note = note;
    settings_.app_policies.push_back(std::move(p));
    save_settings_now("a per-app injection policy was learned");
    KD_LOG_INFO("%s now defaults to %s: %s", exe.c_str(), kd::to_string(worked), why);
}

std::filesystem::path App::last_submission_path() {
    return kd::default_settings_path().parent_path() / "last-dictation.txt";
}

void App::save_last_submission(std::string_view text) {
    if (corpus_skip_ || !settings_.keep_last_submission || text.empty()) return;

    // Same write-to-temporary-and-move as save_recovery, for a weaker reason: nothing is racing
    // to read this one. It is here because a truncated last-dictation.txt would be worse than no
    // file at all — the whole point of it is to be the copy you fall back on, and a fallback that
    // can be half a sentence is not one.
    const std::filesystem::path final_path = last_submission_path();
    std::filesystem::path tmp = final_path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            KD_LOG_WARN("could not open %s; this dictation will not be recoverable",
                        tmp.string().c_str());
            return;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) {
            KD_LOG_WARN("the last-dictation copy could not be written");
            return;
        }
    }
    if (MoveFileExW(tmp.wstring().c_str(), final_path.wstring().c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        KD_LOG_WARN("could not replace %s (error %lu)", final_path.string().c_str(),
                    GetLastError());
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        return;
    }
    KD_LOG_DEBUG("last-dictation copy written: %zu bytes", text.size());
}

bool App::load_last_submission(std::string& out) const {
    out.clear();
    std::ifstream in(last_submission_path(), std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !out.empty();
}

void App::clear_recovery(const char* why) {
    recovery_dirty_ = false;
    std::error_code ec;
    if (std::filesystem::remove(recovery_path(), ec)) {
        KD_LOG_DEBUG("recovery copy removed: %s", why);
    }
}

void App::recover_previous_session() {
    if (!settings_.crash_recovery) return;
    const std::filesystem::path path = recovery_path();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return;

    std::string text;
    {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            KD_LOG_WARN("a recovery copy exists at %s but could not be read", path.string().c_str());
            return;
        }
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    if (text.empty()) {
        clear_recovery("it was empty");
        return;
    }

    // Wrapped exactly as flush_deferred_commits would have wrapped it, so what the user pastes
    // is what the document would have received had the session ended normally.
    text = settings_.affix.wrap(text);

    // A crash must not silently replace whatever the user copied since then.
    undelivered_ = std::move(text);
    undelivered_target_.reset();
    show_undelivered("Text recovered from an interrupted dictation");
}

void App::clear_saved_text(bool pending, bool delivered) {
    bool failed = false;
    const auto erase = [&](std::filesystem::path path) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        if (ec) failed = true;
        path += L".tmp";
        std::filesystem::remove(path, ec);
        if (ec) failed = true;
    };
    if (pending) erase(recovery_path());
    if (delivered) erase(last_submission_path());
    if (failed)
        MessageBoxW(hwnd_, L"Windows could not remove all saved text from the Kvit Dictate folder.",
                    L"Kvit Dictate", MB_OK | MB_ICONWARNING);
}

void App::flush_deferred_commits(const char* why) {
    // Bring the recovery copy up to date first: from here the text is in memory only.
    if (recovery_dirty_) save_recovery();
    if (edit_.empty()) return;
    // Taken first, so no path can flush the same text twice. EditBuffer::take() moves the text
    // out and leaves the buffer empty in one step, which is the same rule the previous
    // `text.swap(deferred_)` enforced and the reason it is a single call rather than a read
    // followed by a clear.
    // The marker (settings.h, TextAffix) goes on *here*, and this is the only place it can go
    // on for this cadence. The buffer is what the compose pill showed the user and what the
    // rewriter was handed; a marker living in it would be editable by Backspace and would be
    // sent to the rewriter as if it were something somebody had said. This line is the single
    // step between that buffer and the document, so the buffer stays the user's words and the
    // marker is added on the way out — including in the tray copy below, so a failed
    // injection offers exactly the text the document would have received.
    const std::string text = settings_.affix.wrap(edit_.take());

    // The target has to be revalidated here for the same reason perform_commit revalidates:
    // SendInput types into whatever is focused *now*, not into the window we were aiming at.
    // `validate_target` requires that window to still be the foreground one, so once focus has
    // moved the text waits for that window to come back.
    if (!target_.has_value()) {
        KD_LOG_WARN("there is no target at flush time (%s)", why);
        offer_copy(text, std::nullopt);
        return;
    }
    if (kd::validate_target(*target_)) {
        const kd::InjectStatus status = deliver(text, *target_, why);
        if (status == kd::InjectStatus::Ok) return;
        if (status != kd::InjectStatus::TargetChanged) {
            offer_copy(text, *target_);
            return;
        }
    }
    KD_LOG_WARN("the target is not in front at flush time (%s); waiting for it", why);
    start_delivery(text, *target_);
}

kd::InjectConfig App::inject_config_for(const std::string& process_name) const {
    kd::InjectConfig cfg = settings_.inject;
    // The global paste-chord default, which lives on Settings rather than InjectConfig because
    // it is a preference and not a mechanism. Applied before the per-app policy below, so a
    // policy can still be the more specific answer.
    cfg.paste_ctrl_shift_v = settings_.paste_ctrl_shift_v_default;
    if (const kd::AppPolicy* p = kd::find_app_policy(settings_.app_policies, process_name)) {
        cfg.method = p->method;
    }
    return cfg;
}

// One attempt at a whole dictation. Everything that follows a success is here, so that text that
// had to wait for its window ends up exactly like text that did not.
kd::InjectStatus App::deliver(const std::string& text, const kd::TargetIdentity& target,
                              const char* why) {
    const kd::InjectResult res = injector_->inject(target, text);
    if (res.status == kd::InjectStatus::Ok) {
        // The elapsed time is logged, and it is the whole reason this line carries a number
        // at all: under end-of-session a whole dictation arrives as one injection, the user
        // watches it appear character by character, and the only way to tell our pacing from
        // the target's own drain rate afterwards is to know how long *we* were busy. Anything
        // the user saw after this many microseconds was the receiving application catching
        // up, not this program still typing.
        KD_LOG_INFO("flushed %zu deferred bytes on %s in %llu us (%llu chars/s from here)",
                    text.size(), why, static_cast<unsigned long long>(res.elapsed_us),
                    res.elapsed_us == 0
                        ? 0ull
                        : static_cast<unsigned long long>(res.bytes_injected) * 1000000ull /
                              res.elapsed_us);
        // Before clear_recovery, which is about to delete the only other copy. Injection
        // reporting Ok is not the same as the text having arrived — the clipboard path says
        // so explicitly at its return — so this is the copy that survives that gap.
        save_last_submission(text);
        clear_recovery("the text reached the document");
        // Offered here rather than in finish_dictation: this is the one place that knows both
        // what was delivered and which mechanism delivered it, while target_ is still set.
        begin_review(text, res, target);
        if (anchor_ != nullptr) anchor_->refresh_caret(target.focus);
    } else {
        KD_LOG_ERROR("deferred flush failed to inject: %s", kd::to_string(res.status));
    }
    return res.status;
}

void App::start_delivery(std::string text, const kd::TargetIdentity& target) {
    delivery_ = Delivery{std::move(text), target, kd::DeliveryWait(clock_.now_ms())};
}

// Runs on every tick, and once more when a new session is about to start.
void App::pump_delivery() {
    if (!delivery_.has_value() || target_.has_value()) return;
    HWND window = reinterpret_cast<HWND>(delivery_->target.top_level);

    kd::DeliveryWait::View view;
    view.window_exists = IsWindow(window) != FALSE;
    view.in_front = kd::validate_target(delivery_->target);
    view.any_foreground = GetForegroundWindow() != nullptr;
    view.minimized = IsIconic(window) != FALSE;

    switch (delivery_->wait.next(view, clock_.now_ms())) {
        case kd::DeliveryWait::Step::Wait:
            return;
        case kd::DeliveryWait::Step::RaiseWindow:
            SetForegroundWindow(window);
            return;
        case kd::DeliveryWait::Step::GiveUp:
            KD_LOG_WARN("the text's window %s; the pill offers the text",
                        view.window_exists ? "did not come back in time" : "has closed");
            break;
        case kd::DeliveryWait::Step::Insert: {
            // Taken out first: nothing that runs during the injection may send the text again.
            const Delivery d = *delivery_;
            delivery_.reset();
            injector_->set_config(inject_config_for(d.target.process_name));
            const kd::InjectStatus status = deliver(d.text, d.target, "its window came back");
            injector_->set_config(settings_.inject);
            if (status == kd::InjectStatus::Ok) {
                if (undelivered_ == d.text) undelivered_.clear();
                set_tray_state(kd::OverlayState::Idle);
                if (overlay_ != nullptr) {
                    overlay_->set_status({});
                    overlay_->set_state(kd::OverlayState::Idle);
                }
                return;
            }
            delivery_ = d;
            // The window left again before a word went in. Anything else will not get better.
            if (status == kd::InjectStatus::TargetChanged && !d.wait.expired(clock_.now_ms())) return;
            break;
        }
    }

    const Delivery d = std::move(*delivery_);
    delivery_.reset();
    if (overlay_ != nullptr) overlay_->set_status({});
    offer_copy(d.text, d.target);
}

void App::drop_delivery() {
    if (!delivery_.has_value()) return;
    delivery_.reset();
    if (overlay_ == nullptr) return;
    overlay_->set_status({});
    overlay_->set_state(kd::OverlayState::Idle);
    overlay_->hide();
    publish_pill_rect();
}

void App::show_waiting() {
    if (overlay_ == nullptr || !delivery_.has_value()) return;
    overlay_->set_target_window(delivery_->target.top_level);
    overlay_->clear_violation();
    overlay_->clear_hint();
    overlay_->set_state(kd::OverlayState::Finalizing);
    overlay_->set_status("Another window is in front. Waiting to insert your text\xE2\x80\xA6");
    overlay_->show();
}

void App::offer_copy(std::string text, std::optional<kd::TargetIdentity> target) {
    undelivered_ = std::move(text);
    undelivered_target_ = std::move(target);
    if (target_) delivery_failed_ = true;
    else show_undelivered("Text not inserted");
}

void App::show_undelivered(const char* line) {
    if (quitting_ || undelivered_.empty()) return;
    set_tray_state(kd::OverlayState::Error);
    engine().reason = L"kvit-dictate \x2014 " + widen(line) + L". It is in this menu.";
    update_tray();
    KD_LOG_INFO("pill offers unsent text (%zu bytes): %s", undelivered_.size(), line);
    if (overlay_ == nullptr) return;
    if (review_.has_value()) end_review("unsent text took the pill");
    hint_expires_ms_ = 0;
    notice_expires_ms_ = 0;

    Review r;
    r.unsent = true;
    r.text = undelivered_;
    if (undelivered_target_) r.target = *undelivered_target_;
    r.process_name = r.target.process_name;
    review_actions_ = {ReviewAction::Copy};
    std::vector<std::string> labels = {"Copy"};
    if (IsWindow(reinterpret_cast<HWND>(r.target.top_level))) {
        review_actions_.push_back(ReviewAction::SendUnsent);
        labels.emplace_back("Insert now");
    }
    review_actions_.push_back(ReviewAction::Close);
    labels.emplace_back("Close");
    // The hook is not told, unlike in begin_review(): a key or a click elsewhere closes that pill,
    // and this one has to outlast the user going back to their window.
    overlay_->set_target_window(r.target.top_level);
    overlay_->clear_violation();
    review_ = std::move(r);
    overlay_->set_state(kd::OverlayState::Error);
    overlay_->set_hint(line);
    overlay_->set_actions(labels);
    overlay_->show();
    publish_pill_rect();
}

void App::close_affix(const char* why) {
    if (!affix_open_) return;
    // Cleared first and unconditionally: whatever happens below, this session owes nothing more,
    // and a flag left set would put this session's "]" at the front of the next one.
    affix_open_ = false;
    if (settings_.affix.suffix.empty()) return;

    // Revalidated for the same reason every other injection revalidates: SendInput types into
    // whatever is focused now. A closing bracket in the wrong window is a small mess, but it is
    // still a mess, and there is no way to put it where it belonged once focus has moved.
    if (!target_.has_value() || !kd::validate_target(*target_)) {
        KD_LOG_WARN("the target is gone (%s); \"%s\" was typed in and its closing \"%s\" was "
                    "not",
                    why, settings_.affix.prefix.c_str(), settings_.affix.suffix.c_str());
        return;
    }
    const kd::InjectResult res = injector_->inject(*target_, settings_.affix.suffix);
    if (res.status != kd::InjectStatus::Ok) {
        // Not escalated to the tray. The words themselves reached the document — that is the
        // part worth interrupting somebody over — and this is punctuation they can type.
        KD_LOG_WARN("could not type the closing \"%s\": %s", settings_.affix.suffix.c_str(),
                    kd::to_string(res.status));
        return;
    }
    if (anchor_ != nullptr) anchor_->refresh_caret(target_->focus);
}

// The session is over: `stopped` arrived, the child went away, or the grace expired.
void App::finish_dictation(const char* why) {
    if (!finalizing_ && !target_.has_value()) return;

    KD_LOG_INFO("dictation finished: %s", why);

    // Before target_ is cleared below, and before the overlay is torn down: this is the one path
    // every session ends through, so it is the one place a deferred buffer is guaranteed to be
    // dealt with rather than dropped.
    // Before flush_deferred_commits, so the recording carries what was actually delivered.
    if (corpus_.active()) {
        kd::json::Value tail = kd::json::Value::object();
        tail.set("delivered", kd::json::Value::string(edit_.text()));
        tail.set("delivered_bytes", kd::json::Value::number(static_cast<int64_t>(edit_.size())));
        corpus_.close(why, tail);
    }
    flush_deferred_commits(why);
    // The streaming cadences never reach flush_deferred_commits with anything in hand, so their
    // copy is saved here from what perform_commit accumulated. Ordered after the flush so that
    // under end-of-session the flush's own save wins and this one finds nothing to do.
    if (!session_delivered_.empty()) {
        save_last_submission(session_delivered_);
        session_delivered_.clear();
    }
    // The skip applies to both text files through the last delivery attempt.
    corpus_skip_ = false;
    // The marker's closing half, before target_ is cleared below and on the same one path.
    // Deliberately reached by the abort paths too: an unclosed "[dictated: " sitting in
    // somebody's document is worse than a marker around a session that ended early.
    close_affix(why);
    finalizing_ = false;
    finalize_deadline_ms_ = 0;

    // Tell the input filter, here, on the ONE path every session ends through.
    //
    // It was told only in end_dictation(), which the abort paths never reach — a §8.2 stability
    // violation goes perform_commit -> StabilityViolation -> the session machine -> here, and
    // end_dictation is skipped entirely. The filter was then left believing a session was still
    // running, permanently, with two visible consequences: every subsequent keystroke posted a
    // stop-on-input for a session that did not exist, and **the hotkey stopped working** —
    // `chord_matches` reads `session_active()` and sends `toggle_finalize` instead of `activate`,
    // so Win+Y silently finalised nothing rather than starting a session. The only way out was to
    // restart the process. Reported as "Win+Y no longer works" after the first abort.
    //
    // Safe to call twice: it clears a flag and some key state, and end_dictation still calls it
    // at the moment the microphone closes, which is earlier and is what the user's gesture means.
    if (hotkey_ != nullptr) hotkey_->note_session_ended();
    // Drop any per-application override, so the next session starts from the user's own settings
    // rather than from whatever the last target happened to need.
    if (injector_ != nullptr) injector_->set_config(settings_.inject);
    // Released here for the reason note_session_ended() is here: the abort paths skip
    // end_dictation entirely, and a display request left outstanding would keep the user's
    // screen awake for the rest of the process's life.
    keep_display_awake(false);
    close_input();
    target_.reset();
    // Cleared on the ONE path every session ends through, for the reason the note_session_ended()
    // call above is here rather than in end_dictation(): the abort paths skip end_dictation
    // entirely, and an `editing_` left true would make the next session's first speech look like
    // a resume and its hotkey press mean the wrong thing. progress.md §8 is a catalogue of state
    // cleared on one of the two paths a session can end through.
    editing_ = false;
    review_first_ = false;
    editing_began_ms_ = 0;
    hint_expires_ms_ = 0;
    if (overlay_ != nullptr) {
        overlay_->set_status({});
        // Not while a review is up: flush_deferred_commits ran earlier in this function and the
        // hint it set is the review's own line. end_review clears it.
        if (!review_.has_value()) overlay_->clear_hint();
        overlay_->set_edit_view(false, 0, 0, 0);
        overlay_->scroll_to_bottom();
        overlay_->set_text({}, {});
        // docs/editing.md §5.3, and it is here rather than in end_dictation() for the reason the
        // note_session_ended() call above is: the abort paths skip end_dictation entirely. A pill
        // that stays non-transparent after a session eats clicks meant for the document, forever,
        // and the user's only recovery is to restart the process — the same shape as the
        // `note_session_ended()` bug in progress.md §8, and the one this file has already been
        // bitten by once.
        overlay_->set_click_through(!review_.has_value());
        // Kept up when a review is offered — that is the whole point of it, and set_text above
        // has already emptied the pill of everything except the prompt and its buttons. The
        // click-through line above is what makes the difference safe: a pill that outlives its
        // session while still transparent would be invisible and inert, and one that outlives it
        // while opaque and *unclickable* would eat clicks meant for the document.
        if (!review_.has_value()) {
            overlay_->hide();
        }
    }
    // The pill is gone, so the hook must stop believing there is one to click inside. Without
    // this the last session's rectangle would keep absorbing clicks from the mouse filter's
    // point of view — the session would not end on a click in that region.
    publish_pill_rect();
    set_tray_state(kd::OverlayState::Idle);

    // The session ended because the speech service stopped answering. The pill comes back up
    // and says so, instead of vanishing in the same millisecond it named the failure — which
    // is what it did on 2026-11-03. What was already transcribed has been delivered above; the
    // utterance in flight is in the recording, if the corpus is on.
    if (delivery_failed_) {
        delivery_failed_ = false;
        notice_after_session_ = false;
        show_undelivered("Text not inserted");
    } else if (notice_after_session_) {
        notice_after_session_ = false;
        show_notice(notice_line(false));
    } else {
        show_waiting();  // only while text is waiting for its window
    }
}

void App::on_conn_state(kd::proto::ConnState s) {
    // IpcClient walks the transport (docs §2.4: connect, validate the peer); SessionMachine is the
    // authority on the protocol (§5, §10.3) and has to see the same walk, or `hello_ack` arrives
    // while it still believes it is SPAWNING and it kills the connection as a state violation.
    // The machine's Outcome carries `hello` — this is the only thing that puts that frame on the
    // wire, and IpcClient deliberately no longer writes one of its own.
    const bool respawn = !lips() && sidecar_respawn_;
    switch (s) {
        case kd::proto::ConnState::Validating:
            if (engine().session != nullptr && !respawn) {
                apply(engine().session->on_transport(kd::TransportEvent::Connected));
            }
            break;

        case kd::proto::ConnState::Handshake:
            if (engine().session != nullptr) {
                // §10.3 step 5: after a respawn the machine is in DEAD, not VALIDATING, and
                // ChildRespawned is the event that takes it back to HANDSHAKE — collapsing
                // SPAWNING/VALIDATING, clearing the dead session, and keeping the session_id
                // counter, which is the whole point of fixture 020.
                //
                // **On the WebSocket binding every connection takes that path, including the
                // first.** There is no SPAWNING and no VALIDATING over a network: nothing is
                // spawned and there is no peer PID to check, so the transport goes CONNECTING →
                // HANDSHAKE and `PeerValidated` would arrive while the machine is still in its
                // initial SPAWNING state — which it correctly rejects as a fatal
                // `internal_error` ("peer validated outside VALIDATING"). Observed: every launch
                // logged that error and burned two reconnects before working. The event's name
                // is about a child because the pipe binding was the only one when it was named;
                // release-plan.md §1.2 re-means it rather than renaming it, and this is the
                // second half of that re-meaning.
                const bool network = lips() || (ipc_ != nullptr && !ipc_->server_url().empty());
                apply(engine().session->on_transport(respawn || network
                                                 ? kd::TransportEvent::ChildRespawned
                                                 : kd::TransportEvent::PeerValidated));
                if (!lips()) sidecar_respawn_ = false;
            }
            break;

        case kd::proto::ConnState::Idle:
            if (engine().state == kd::OverlayState::ModelLoading) set_tray_state(kd::OverlayState::Idle);
            // A held activation is deliberately NOT started from here. This is IpcClient's view
            // of the transport, and SessionMachine reaches IDLE only when it drains the `ready`
            // *frame*, which arrives on a different queue (kMsgIpcQueue) than this notification
            // (kMsgIpcState). Starting here would race that: on the losing order the machine is
            // still LOADING, begin_dictation() re-queues the press, and nothing ever posts this
            // state again — a hotkey that silently does nothing, permanently. The tick polls the
            // machine's own state instead, which cannot disagree with itself. Costs one 50 ms tick.
            break;

        default:
            break;
    }
}

void App::on_sidecar_lost() {
    if (quitting_) return;
    KD_LOG_WARN("sidecar connection ended");
    if (activation_pending_ && in_use()) {
        // A respawn reaches IDLE again and would honour the held press seconds after a crash the
        // user was never told about. A lost sidecar is something to report, not to quietly wait
        // out; pressing the hotkey again once the tray recovers is one keystroke.
        cancel_pending_activation();
        KD_LOG_WARN("queued activation dropped: the sidecar was lost before the model was ready");
        // Said on the pill, which was showing "Loading model…" for this press and used to be
        // left showing it. Most often this is a retry the press asked for, failing because the
        // speech service is still down.
        show_notice(notice_line(false));
    }
    // Committed text stays in the document — it was correct when it was written and the
    // invariant forbids taking it back. Only the uncommitted tail is lost.
    if (in_use()) finish_dictation("sidecar connection ended");
    apply(engine().session->on_transport(kd::TransportEvent::BrokenPipe));
}

// ─── Settings ───────────────────────────────────────────────────────────────────────────────

// ─── When dictation could not happen (docs/speech-service-down.md) ────────────────────────────

std::string App::notice_line(bool retrying) const {
    if (lips()) return lips_problem_;
    // Only the speech service's failure has a line of its own. Anything else — a translator that
    // crashed, a connection that would not open — shows the Error state's own "Dictation
    // stopped", and the tray, which already words those, says which.
    if (service_problem_.empty() || settings_.server.mode == kd::ServerMode::ThisPc) return {};
    return kd::service_unreachable_note(settings_.server.url, retrying);
}

void App::show_notice(const std::string& line) {
    if (quitting_) return;
    set_tray_state(kd::OverlayState::Error);
    // The tray says the same and keeps saying it after the pill has gone, until the next
    // session starts. A scheduled retry already put "…; retrying in N s" there, which says more.
    if (!line.empty() && reconnect_at_ms_ == 0) {
        engine().reason = L"kvit-dictate — " + widen(line);
        update_tray();
    }
    KD_LOG_INFO("pill notice: %s", line.empty() ? "Dictation stopped" : line.c_str());
    if (overlay_ == nullptr) return;
    // The post-submission buttons ask "Text didn't arrive?" on this same line. Which session
    // they belong to is the one the service has just cut short, and the line that matters now is
    // why it stopped.
    if (review_.has_value()) end_review("a notice took the pill");
    hint_expires_ms_ = 0;  // that timer must not clear this line after 2.5 s
    overlay_->set_state(kd::OverlayState::Error);
    if (line.empty()) {
        overlay_->clear_hint();
    } else {
        overlay_->set_hint(line);
    }
    overlay_->show();
    notice_expires_ms_ = clock_.now_ms() + kNoticeMs;
}

void App::expire_notice() {
    notice_expires_ms_ = 0;
    if (overlay_ == nullptr) return;
    // Only while the pill is still the notice. A session, a held press or a review that has
    // taken it since owns it now, and each of those takes it down on its own path.
    if (target_.has_value() || activation_pending_ || review_.has_value()) return;
    overlay_->clear_hint();
    overlay_->set_state(kd::OverlayState::Idle);
    overlay_->hide();
    publish_pill_rect();
}

void App::show_no_server_notice() {
    if (quitting_) return;
    if (no_server_notice_shown_) {
        PostMessageW(hwnd_, WM_COMMAND, kMenuSettings, 0);
        return;
    }
    no_server_notice_shown_ = true;
    update_balloon_ = false;  // this balloon replaces any update one; a click on it is not "install"

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayId;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_WARNING;
    lstrcpynW(nid.szInfoTitle, L"Finish setting up Kvit Dictate", ARRAYSIZE(nid.szInfoTitle));
    lstrcpynW(nid.szInfo,
              L"Download the English model or choose a speech service in Settings.",
              ARRAYSIZE(nid.szInfo));
    Shell_NotifyIconW(NIM_MODIFY, &nid);

    // Posted rather than called: this runs inside the hotkey path, and opening a modal dialog
    // from there would run a nested message loop underneath the hook's own handling.
    PostMessageW(hwnd_, WM_COMMAND, kMenuSettings, 0);
}

void App::show_settings() {
    // The dialog runs a nested message loop, so this message can arrive again while it is up —
    // from the tray, or from a second launch of the executable, which posts it here rather than
    // exiting silently. One dialog is the answer to all of them.
    if (settings_open_) {
        // Raise the one that is already up. GetLastActivePopup(hwnd_) was the old way and could
        // never work: hwnd_ is a message-only window, which tracks no popups and returns itself,
        // so choosing Settings again while the dialog sat behind another window did nothing at
        // all — which reads exactly like a broken menu item.
        //
        // Restore first (it can be minimised), then three calls rather than one, because
        // SetForegroundWindow alone is refused when this process does not own the foreground —
        // the very case this is for. BringWindowToTop and SetActiveWindow together get the
        // window in front even when Windows declines to give it focus.
        if (HWND dlg = reinterpret_cast<HWND>(kd::open_settings_dialog_window())) {
            if (IsIconic(dlg)) ShowWindow(dlg, SW_RESTORE);
            BringWindowToTop(dlg);
            SetForegroundWindow(dlg);
            SetActiveWindow(dlg);
        }
        return;
    }

    settings_open_ = true;
    settings_.start_with_windows = starts_with_windows();
    kd::Settings edited = settings_;
    const bool accepted = kd::show_settings_dialog(reinterpret_cast<uintptr_t>(instance_),
                                                   reinterpret_cast<uintptr_t>(hwnd_), edited,
                                                   manifest_, std::exchange(settings_lips_page_, false));
    settings_open_ = false;
    lips_paused_ = false;
    if (accepted) apply_settings(std::move(edited));
    // Also after Cancel: the window may have downloaded, deleted, imported or fine-tuned something.
    if (!quitting_) {
        sync_lips();
        if (no_server_) show_no_server_state();
    }
}

void App::apply_settings(kd::Settings next) {
    // The dialog documents that it returns a normalised, validated copy. Checking anyway is two
    // lines and the alternative is writing a settings file this build would refuse to load.
    next.normalise();
    if (const kd::Status st = next.validate(); !st.ok()) {
        MessageBoxW(hwnd_, widen(st.message()).c_str(), L"kvit-dictate — settings",
                    MB_OK | MB_ICONERROR);
        return;
    }

    const std::string previous_model = settings_.model_id;
    const std::string previous_url = settings_.server.url;
    const std::string previous_server_model = settings_.server.model;
    // Everything in `TranslatorSpec`, plus the mode that decides whether there is a translator at
    // all. The child takes its whole configuration on its command line and has no way to be told
    // anything afterwards (translator.h), so a change to any of these is a new child — including
    // the two that used not to be here. Reported as "I ticked live preview and nothing happened":
    // the box was saved, the settings file said `true`, and the still-running translator had been
    // launched with `--finalize-only on` and went on emitting no `partial` at all.
    const kd::ServerMode previous_mode = settings_.server.mode;
    const bool previous_live_preview = settings_.server.live_preview_in_effect();
    const std::string previous_api_key = settings_.server.api_key;
    const uint32_t previous_endpoint_silence_ms = settings_.session.endpoint_silence_ms;
    const bool previous_update_check = settings_.check_for_updates;
    const bool diagnostics_file_changed =
        next.diagnostics_file_enabled != settings_.diagnostics_file_enabled;
    if (corpus_.active() && ((input_ == kd::InputKind::Lips ? !next.corpus.lips : !next.corpus.enabled) ||
                             next.corpus.dir != settings_.corpus.dir ||
                             next.corpus.video_device_id != settings_.corpus.video_device_id)) {
        // Never restart a previously selected camera on resume after consent changes.
        if (input_ == kd::InputKind::Lips) lips_->save({});
        corpus_.close("recording settings changed", kd::json::Value::object());
    }
    if (next.start_with_windows != settings_.start_with_windows &&
        !change_startup(next.start_with_windows)) {
        next.start_with_windows = starts_with_windows();
        MessageBoxW(hwnd_, L"Windows could not change whether Kvit Dictate starts at sign-in.",
                    L"Kvit Dictate", MB_OK | MB_ICONWARNING);
    }
    if (settings_.normalizer.enabled && !next.normalizer.enabled) cancel_normalize();
    clear_saved_text(settings_.crash_recovery && !next.crash_recovery,
                     settings_.keep_last_submission && !next.keep_last_submission);
    settings_ = std::move(next);

    if (const kd::Status st = kd::save_settings(settings_, kd::default_settings_path()); !st.ok()) {
        // Applied in memory but not persisted: say so rather than letting the next launch quietly
        // revert to the old file.
        KD_LOG_ERROR("settings could not be saved: %s", st.message().c_str());
        MessageBoxW(hwnd_,
                    L"These settings are in effect now but could not be written to disk, so they "
                    L"will be lost when kvit-dictate restarts.",
                    L"kvit-dictate — settings", MB_OK | MB_ICONWARNING);
    }

    kd::log::set_level(settings_.log_level);
    kd::log::set_transcript_policy(settings_.transcript);
    // Only when it changed: re-arming on every OK would turn the daily check into one per visit
    // to the dialog.
    if (settings_.check_for_updates != previous_update_check) {
        if (settings_.check_for_updates) {
            schedule_update_check(kUpdateFirstCheckMs);
        } else {
            KillTimer(hwnd_, kUpdateTimer);
        }
    }
    if (diagnostics_file_changed) {
        // log::init is documented as "once, early". The level and the transcript policy are
        // runtime switches; opening or closing the diagnostics file is not, and pretending it took
        // effect would be worse than saying it did not.
        MessageBoxW(hwnd_,
                    L"The diagnostics-file setting takes effect the next time kvit-dictate starts.",
                    L"kvit-dictate — settings", MB_OK | MB_ICONINFORMATION);
    }

    // Everything below is applied unconditionally rather than only when it changed: each call is
    // idempotent and cheap next to the dialog the user just closed, and a "did it change" test per
    // field is one more place for a field to be forgotten.
    if (injector_ != nullptr) injector_->set_config(settings_.inject);
    if (normalizer_ != nullptr) normalizer_->set_config(settings_.normalizer);
    note_rewriter_host();
    if (commit_ != nullptr) commit_->set_params(settings_.stability_in_effect(input_));
    for (Engine& e : engines_) e.session->set_config(settings_.session);
    if (overlay_ != nullptr) {
        overlay_->set_style(settings_.overlay_style);
        overlay_->set_capture_excluded(settings_.overlay_hide_from_capture);
        // Re-derived, not copied: the user may have changed overlay_mode, min_confidence or
        // below_threshold in the dialog that just closed, and all three feed this.
        apply_overlay_mode();
    }

    if (hotkey_ != nullptr) {
        if (const kd::Status st = install_hotkeys(); !st.ok()) {
            MessageBoxW(hwnd_,
                        L"The new hotkey could not be installed. Another program may already own "
                        L"it. The previous one is no longer active either.",
                        L"kvit-dictate", MB_OK | MB_ICONWARNING);
        }
    }

    // The anchor estimator takes its configuration at construction, so it is rebuilt. It holds no
    // session state — the caret cache and the click cache are both refreshed at the next
    // activation — so this is cheaper than it looks.
    if (anchor_ != nullptr) {
        anchor_->stop();
        anchor_ = std::make_unique<kd::anchor::AnchorEstimator>(
            settings_.anchor, screen_capture_.get(), caret_provider_.get(), this);
        if (const kd::Status st = anchor_->start(); !st.ok()) {
            KD_LOG_WARN("anchor estimator did not restart (%s)", st.message().c_str());
        }
    }

    // From here on it is about voice. show_settings() sees to lip reading.
    const About about(*this, kd::InputKind::Voice);

    // release-plan.md §2.2. Either field is a different conversation with a different peer, so
    // the connection is torn down and rebuilt rather than adjusted; §6.2 forbids a second
    // `ready` on one connection, which is the same rule seen from the wire.
    const bool translator_spec_changed =
        settings_.server.mode != previous_mode ||
        settings_.server.model != previous_server_model ||
        settings_.server.live_preview_in_effect() != previous_live_preview ||
        settings_.server.api_key != previous_api_key ||
        settings_.session.endpoint_silence_ms != previous_endpoint_silence_ms;

    if (no_server_ || settings_.server.url != previous_url || translator_spec_changed) {
        KD_LOG_INFO("server settings changed (%s -> %s, live preview %s): reconnecting",
                    previous_url.empty() ? "(none)" : previous_url.c_str(),
                    settings_.server.url.empty() ? "(none)" : settings_.server.url.c_str(),
                    settings_.server.live_preview_in_effect() ? "on" : "off");
        reconnect_at_ms_ = 0;
        reconnect_delay_ms_ = 0;
        engine().model.clear();
        engine().reason.clear();
        if (ipc_ != nullptr) ipc_->stop();
        // Before the reconnect, not after: `translator_url()` reuses a running child rather than
        // launching a second one, so without this the client would drop the socket and reconnect
        // straight back to a translator still running the old command line. Idempotent when there
        // is no child.
        translator_.stop();
        if (settings_.server.configured() && has_local_sidecar_option()) {
            connect_server();
        } else {
            // Emptying the box is how a user switches dictation off, and it must look like the
            // no-server state rather than like a crash.
            show_no_server_state();
        }
        return;
    }

    if (settings_.model_id != previous_model) {
        // plan.md §1.1: a model change is a new child process, never a swap in place. Stopping the
        // connection is enough to cause one — the transport reports the loss, the state machine
        // asks for a respawn, and spawn_sidecar() reads the model id we have just written.
        KD_LOG_INFO("model changed: %s -> %s", previous_model.c_str(), settings_.model_id.c_str());
        respawn_attempts_ = 0;  // a deliberate change is not one of the five failures
        engine().model.clear();
        set_tray_state(kd::OverlayState::ModelLoading);
        if (ipc_ != nullptr) ipc_->stop();
    }
}

// ─── Tray ───────────────────────────────────────────────────────────────────────────────────

void App::set_tray_state(kd::OverlayState s) {
    if (engine().state == s) return;
    engine().state = s;
    if (in_use()) update_tray();
}

void App::update_tray() {
    if (!tray_added_) return;
    const About in_use_now(*this, std::nullopt);

    // plan.md §1.6: the microphone stays open across long pauses, so "am I being listened to"
    // must never require inference. Every state gets its own words.
    const wchar_t* text = L"kvit-dictate";
    switch (engine().state) {
        case kd::OverlayState::Idle:         text = L"kvit-dictate — idle (mic closed)"; break;
        case kd::OverlayState::Listening:    text = L"kvit-dictate — LISTENING (mic open)"; break;
        case kd::OverlayState::Speaking:     text = L"kvit-dictate — listening, speech detected"; break;
        case kd::OverlayState::Finalizing:   text = L"kvit-dictate — finalising"; break;
        case kd::OverlayState::ModelLoading: text = L"kvit-dictate — loading model"; break;
        case kd::OverlayState::Warning:      text = L"kvit-dictate — WARNING: a correction could not be applied"; break;
        // docs/editing.md §7.4 and §16's fifth bullet: a state the pill renders and the tray
        // does not is `Effect::SurfaceWarning`'s shape, where one fixed string served seven
        // raisers and nobody noticed for months. The microphone is closed in this state and the
        // tray is where the user checks that.
        case kd::OverlayState::Editing:      text = L"kvit-dictate — editing (mic CLOSED)"; break;
        case kd::OverlayState::Unsupported:  text = L"kvit-dictate — this window cannot be dictated into"; break;
        case kd::OverlayState::Error:        text = L"Kvit Dictate could not continue. Open Settings and choose Test."; break;
    }

    if (lips()) {
        switch (engine().state) {
            case kd::OverlayState::Idle:         text = L"kvit-dictate — lip reading, idle (camera off)"; break;
            case kd::OverlayState::Listening:    text = L"kvit-dictate — LIP READING (camera on)"; break;
            case kd::OverlayState::Speaking:     text = L"kvit-dictate — LIP READING (camera on), lips moving"; break;
            case kd::OverlayState::Finalizing:   text = L"kvit-dictate — reading the last sentence (camera off)"; break;
            case kd::OverlayState::ModelLoading: text = L"kvit-dictate — loading the lip reading model"; break;
            case kd::OverlayState::Editing:      text = L"kvit-dictate — editing (camera OFF)"; break;
            case kd::OverlayState::Error:        text = L"Lip reading could not continue. Press its hotkey to try again."; break;
            case kd::OverlayState::Warning:
            case kd::OverlayState::Unsupported:  break;
        }
    }

    // A specific sentence beats the state's stock one. "no server configured" and "the server
    // is not answering; retrying in 8 s" are the same OverlayState and completely different
    // things to know, and the tray tooltip is the only place a user will read either.
    std::wstring tip = engine().reason.empty() ? std::wstring(text) : engine().reason;
    switch (corpus_.video_state()) {
        case kd::webcam::State::Starting: tip += L"\nStarting webcam"; break;
        case kd::webcam::State::Recording: tip += L"\nRecording webcam video"; break;
        case kd::webcam::State::Stopping: tip += L"\nFinishing webcam recording"; break;
        case kd::webcam::State::Failed: tip += L"\nWebcam recording failed"; break;
        case kd::webcam::State::Off: break;
    }
    if (!engine().model.empty()) tip += L"\n" + widen(engine().model);

    if (checking_microphone_) tip = L"Kvit Dictate is checking the microphone in Settings";
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayId;
    nid.uFlags = NIF_TIP | NIF_ICON;
    const auto display_state = checking_microphone_ ? kd::OverlayState::Listening : engine().state;
    HICON drawn = reinterpret_cast<HICON>(kd::make_tray_icon(display_state, tray_icon_dark_));
    nid.hIcon = drawn != nullptr
                    ? drawn
                    : LoadIcon(nullptr, engine().state == kd::OverlayState::Error ||
                                                engine().state == kd::OverlayState::Warning
                                            ? IDI_WARNING
                                            : IDI_APPLICATION);
    lstrcpynW(nid.szTip, tip.c_str(), ARRAYSIZE(nid.szTip));
    Shell_NotifyIconW(NIM_MODIFY, &nid);

    // Only now. The shell has been given the new icon, so the one it was showing until this line
    // is no longer in use — destroying it any earlier is a handle the notification area is still
    // drawing from, which presents as an icon that vanishes at a state change.
    if (drawn != nullptr) {
        if (tray_icon_ != nullptr) DestroyIcon(tray_icon_);
        tray_icon_ = drawn;
    }
}

// Has the *taskbar* changed scheme under us?
//
// Polled rather than pushed, and the reason is structural: WM_SETTINGCHANGE is broadcast to
// top-level windows, and this program's window is message-only (see startup()), so it never
// arrives here. The overlay is top-level and does get it — that is how the pill follows the
// scheme — but the tray icon belongs to this file, and routing a message through the overlay to
// reach it would make the pill responsible for something it knows nothing about.
//
// So: one registry read every kTrayThemePollTicks ticks. At 50 ms a tick that is once every two
// seconds, against a poll that already runs the anchor, the session machine and the commit
// engine on every one of them.
void App::poll_taskbar_theme() {
    const bool dark = kd::theme::taskbar_prefers_dark();
    if (dark == tray_icon_dark_) return;
    tray_icon_dark_ = dark;
    KD_LOG_INFO("the taskbar is now %s; redrawing the tray icon", dark ? "dark" : "light");
    update_tray();
}

void App::show_tray_menu() {
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr) return;
    const bool ready = lips_ready();
    if (target_.has_value()) {
        AppendMenuW(menu, MF_STRING, kMenuToggle,
                    lips() ? L"Stop dictating by lip reading" : L"Stop dictating by voice");
    } else {
        const auto keys = [this](kd::InputKind kind) {
            const kd::HotkeySpec& k = settings_.hotkey_of(kind);
            return k.vk == 0 ? std::wstring() : L"\t" + widen(k.to_display_string());
        };
        AppendMenuW(menu, MF_STRING, kMenuInputVoice,
                    (L"Dictate by voice" + keys(kd::InputKind::Voice)).c_str());
        AppendMenuW(menu, MF_STRING, kMenuInputLips,
                    ready ? (L"Dictate by lip reading" + keys(kd::InputKind::Lips)).c_str()
                          : L"Set up lip reading…");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    {
        const Engine& voice = engines_[static_cast<size_t>(kd::InputKind::Voice)];
        const Engine& reader = engines_[static_cast<size_t>(kd::InputKind::Lips)];
        AppendMenuW(menu, MF_STRING | MF_DISABLED, 0,
                    (L"Voice: " + (voice.model.empty() ? std::wstring(L"not loaded") : widen(voice.model))).c_str());
        if (ready) {
            const std::wstring now = !reader.model.empty()    ? widen(reader.model)
                                     : !lips_problem_.empty() ? widen(lips_problem_)
                                     : lips_->running()       ? std::wstring(L"loading")
                                                              : std::wstring(L"loads when you press its hotkey");
            AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, (L"Lip reading: " + now).c_str());
        }
    }
    // The corpus says so for as long as it is recording. An enabled collection that gave no
    // sign of itself would be exactly the thing plan.md §1.9 is written to prevent, whatever the
    // setting said a fortnight ago when it was switched on.
    if (settings_.corpus.enabled || settings_.corpus.lips) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        if (corpus_.active() && lips()) {
            AppendMenuW(menu, MF_STRING | MF_DISABLED, 0,
                        audio_running_ ? L"● Saving pictures of your lips, and the text" : L"Recording paused");
        } else if (corpus_.active()) {
            const auto camera = corpus_.video_state();
            const wchar_t* label = camera == kd::webcam::State::Recording
                ? L"● Saving audio and webcam video"
                : camera == kd::webcam::State::Failed ? L"Webcam unavailable — saving audio only"
                : camera == kd::webcam::State::Starting ? L"● Saving audio — starting webcam"
                : audio_running_ ? L"● Saving audio and transcripts" : L"Recording paused";
            AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, label);
        } else if (corpus_skip_) {
            AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, L"Skipping this recording");
        } else {
            AppendMenuW(menu, MF_STRING | MF_DISABLED, 0,
                        !settings_.corpus.lips      ? L"Recording enabled for voice"
                        : !settings_.corpus.enabled ? L"Recording enabled for lip reading"
                                                    : L"Recording enabled for voice and lip reading");
        }
        AppendMenuW(menu, MF_STRING | (corpus_skip_ ? MF_CHECKED : MF_UNCHECKED), kMenuCorpusSkip,
                    L"Do not record this session");
        AppendMenuW(menu, MF_STRING, kMenuHistory, L"Dictation history…");
        AppendMenuW(menu, MF_STRING, kMenuRecordings, L"Recording summary…");
        AppendMenuW(menu, MF_STRING, kMenuSpeechHabits, L"Speech habits…");
        AppendMenuW(menu, MF_STRING, kMenuCorpusOpen, L"Open the recordings folder");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    // Present whenever there is something to hand back, absent otherwise — rather than always
    // present and greyed. A permanently disabled item invites the question "why can I never click
    // this"; an item that appears the first time it can do something answers it by existing.
    if (!undelivered_.empty() && !target_)
        AppendMenuW(menu, MF_STRING, kMenuCopyPending, L"Copy unsent text");
    if (settings_.keep_last_submission) {
        std::string ignored;
        if (load_last_submission(ignored)) {
            AppendMenuW(menu, MF_STRING, kMenuCopyLast, L"Copy the last dictation");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
    }
    if (!target_.has_value()) {
        std::error_code ec;
        if (!undelivered_.empty() || std::filesystem::exists(recovery_path(), ec) ||
            std::filesystem::exists(last_submission_path(), ec))
            AppendMenuW(menu, MF_STRING, kMenuClearText, L"Clear unsent and last dictation text");
    }
    if (available_update_.has_value()) {
        AppendMenuW(menu, MF_STRING, kMenuCheckUpdates,
                    (L"Install kvit-dictate " +
                     widen(kd::update::to_string(available_update_->version)) + L"…")
                        .c_str());
    } else {
        AppendMenuW(menu, MF_STRING, kMenuCheckUpdates, L"Check for updates…");
    }
    AppendMenuW(menu, MF_STRING, kMenuSettings, L"Settings…");
    AppendMenuW(menu, MF_STRING, kMenuOpenLogs, L"Open settings folder");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuQuit, L"Quit");

    POINT pt{};
    GetCursorPos(&pt);
    // Required by TrackPopupMenu on a tray menu, or the menu will not dismiss when the user
    // clicks elsewhere — a documented quirk, not superstition.
    SetForegroundWindow(hwnd_);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

// ─── Updates ────────────────────────────────────────────────────────────────────────────────

void App::schedule_update_check(UINT delay_ms) { SetTimer(hwnd_, kUpdateTimer, delay_ms, nullptr); }

// The daily one: quiet unless it finds something. A failure is a log line and nothing else — a
// PC with no internet for a day is not something to interrupt anyone about.
void App::start_background_update_check() {
    std::shared_ptr<UpdateMailbox> box = update_box_;
    if (box->checking.exchange(true)) return;
    kd::update::Version current;
    if (!kd::update::parse_version(kd::update::running_version(), current)) {
        box->checking.store(false);
        return;
    }
    HWND hwnd = hwnd_;
    std::thread([box, hwnd, current] {
        // Here, two minutes after start, rather than at start: the installer that put this
        // version here is still running when it starts this copy, and its file is locked.
        kd::update::remove_stale_downloads(current);
        auto r = kd::update::check_github(current);
        if (!r.is_ok()) {
            KD_LOG_WARN("the daily update check failed: %s", r.status().message().c_str());
        } else if (r->has_value()) {
            {
                std::lock_guard<std::mutex> lock(box->mu);
                box->found = **r;
            }
            PostMessageW(hwnd, kMsgUpdate, 0, 0);
        }
        box->checking.store(false);
    }).detach();
}

// The tray item, the settings button, and a click on the notification all come here.
void App::start_update_flow() {
    std::shared_ptr<UpdateMailbox> box = update_box_;
    if (box->interactive.exchange(true)) return;  // its dialog is already up
    kd::update::UiContext ctx;
    ctx.exe_dir = kd::executable_directory();
    HWND hwnd = hwnd_;
    ctx.on_ready = [box, hwnd](const std::filesystem::path& setup, kd::update::InstallKind kind) {
        {
            std::lock_guard<std::mutex> lock(box->mu);
            box->ready = std::make_pair(setup, kind);
        }
        PostMessageW(hwnd, kMsgUpdate, 0, 0);
    };
    std::thread([box, ctx = std::move(ctx), known = available_update_]() mutable {
        // ShellExecuteW, for the "what's new" link, wants COM on its thread.
        const HRESULT hr =
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        kd::update::run_interactive(ctx, std::move(known));
        if (SUCCEEDED(hr)) CoUninitialize();
        box->interactive.store(false);
    }).detach();
}

void App::drain_update_mailbox() {
    std::optional<kd::update::Release> found;
    std::optional<std::pair<std::filesystem::path, kd::update::InstallKind>> ready;
    {
        std::lock_guard<std::mutex> lock(update_box_->mu);
        found.swap(update_box_->found);
        ready.swap(update_box_->ready);
    }
    if (found.has_value() && !quitting_) {
        available_update_ = found;
        // Once per version per run of the app. The tray menu keeps saying so after that.
        if (announced_update_ != found->tag) {
            announced_update_ = found->tag;
            const std::wstring v = widen(kd::update::to_string(found->version));
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd_;
            nid.uID = kTrayId;
            nid.uFlags = NIF_INFO;
            nid.dwInfoFlags = NIIF_INFO;
            lstrcpynW(nid.szInfoTitle, (L"kvit-dictate " + v + L" is available").c_str(),
                      ARRAYSIZE(nid.szInfoTitle));
            lstrcpynW(nid.szInfo, L"Click here to install it, or later from the tray menu.",
                      ARRAYSIZE(nid.szInfo));
            update_balloon_ = Shell_NotifyIconW(NIM_MODIFY, &nid) != FALSE;
        }
    }
    if (ready.has_value()) {
        pending_install_ = std::move(ready);
        if (target_.has_value()) {
            KD_LOG_INFO("update: downloaded; it installs when this dictation ends");
        }
        try_install_pending();
    }
}

void App::try_install_pending() {
    if (!pending_install_.has_value() || quitting_) return;
    if (target_.has_value()) return;  // the tick tries again once the dictation is over
    const auto [setup, kind] = *pending_install_;
    pending_install_.reset();
    if (const kd::Status st = kd::update::launch_installer(
            setup, kind, static_cast<uint32_t>(GetCurrentProcessId()));
        !st.ok()) {
        std::thread([why = st.to_string()] {
            kd::update::show_error("The installer could not be started.", why);
        }).detach();
        return;
    }
    // The installer waits for this process to exit before it replaces anything
    // (kvit-dictate.iss, /WAITPID), so the ordinary orderly exit is the whole hand-over.
    KD_LOG_INFO("exiting: installing an update (%s)", setup.filename().string().c_str());
    quitting_ = true;
    DestroyWindow(hwnd_);
}

// ─── Shutdown ───────────────────────────────────────────────────────────────────────────────

void App::shutdown() {
    static bool done = false;
    if (done) return;
    done = true;

    // Before the message loop stops, because after it the deferred restore's timer never fires
    // again and the user is left holding our dictation instead of whatever they had copied.
    // Says so in the log rather than doing it silently: this is the clipboard changing under
    // someone at the moment the program disappears, and it should be findable afterwards.
    if (kd::finish_pending_clipboard_restore()) {
        KD_LOG_INFO("a clipboard paste was still outstanding at shutdown; the previous clipboard "
                    "contents were put back now rather than never");
    }

    KillTimer(hwnd_, kTickTimer);
    KillTimer(hwnd_, kHeartbeatTimer);
    KillTimer(hwnd_, kUpdateTimer);
    if (hotkey_ != nullptr) hotkey_->stop();
    corpus_.stop_video();
    close_input();
    if (lips_ != nullptr) lips_->stop();
    if (anchor_ != nullptr) anchor_->stop();
    if (ipc_ != nullptr) ipc_->stop();  // the job object kills the child even if it ignores us
    // The socket first, then the child: a translator killed mid-write would look like a crash in
    // the log rather than the orderly teardown it is. Closing its job is what actually ends it,
    // and that happens anyway if this process dies without reaching here.
    translator_.stop();
    if (overlay_ != nullptr) overlay_->destroy();

    if (tray_added_) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = kTrayId;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        tray_added_ = false;
    }
    if (tray_icon_ != nullptr) {
        // After NIM_DELETE, for the same reason update_tray() destroys the old icon last: while
        // the notification area still has an entry, it still has this handle.
        DestroyIcon(tray_icon_);
        tray_icon_ = nullptr;
    }

    kd::log::shutdown();
    if (instance_mutex_ != nullptr) {
        ReleaseMutex(instance_mutex_);
        CloseHandle(instance_mutex_);
        instance_mutex_ = nullptr;
    }
}

}  // namespace

int APIENTRY wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance,
                      _In_ LPWSTR lpCmdLine, _In_ int nCmdShow) {
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;

    // Before any window exists. Captured rectangles are physical pixels and the target may be on
    // a different monitor at a different scale, so a process that is not per-monitor-v2 aware
    // gets silently virtualised coordinates and places the overlay in the wrong place — which
    // looks like an anchor bug and is not one. This comes from user32, not shcore's v1-only enum.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(hr)) return 1;

    int rc = 0;
    {
        App app(hInstance);
        g_app = &app;
        if (app.startup()) {
            rc = app.run();
        } else {
            app.shutdown();
        }
        g_app = nullptr;
    }

    CoUninitialize();
    return rc;
}
