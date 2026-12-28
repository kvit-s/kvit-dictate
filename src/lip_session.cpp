// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "lip_session.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>

#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

#include "lip_reader.h"
#include "lip_setup.h"
#include "theme.h"
#include "util/json.h"
#include "util/log.h"
#include "util/utf8.h"
#include "webcam.h"

namespace kd::lips {
namespace {

std::wstring wide(std::string_view s) { return utf8::to_utf16_or_empty(s); }
std::string path_text(const std::filesystem::path& p) { return utf8::from_utf16_or_empty(p.wstring()); }

bool read_object(const std::filesystem::path& file, json::Value& out) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return false;
    const std::string text{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    json::Error err;
    json::Options opts;
    opts.max_bytes = 1 << 20;
    return json::parse_object(text, out, err, opts);
}

int int_in(const json::Value* v, const char* key) {
    const json::Value* found = v == nullptr ? nullptr : v->find(key);
    return found == nullptr ? 0 : static_cast<int>(found->as_int());
}

std::string_view text_in(const json::Value& v, const char* key) {
    const json::Value* found = v.find(key);
    return found == nullptr ? std::string_view{} : found->as_string();
}

std::filesystem::path take_file(const std::filesystem::path& folder, int line) {
    wchar_t name[32];
    swprintf_s(name, L"take-%02d.npz", line + 1);
    return folder / name;
}

std::string bytes_of(const std::filesystem::path& file) {
    std::ifstream f(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// The score counts test words only. Use the saved plan for the training set, including
// imported sessions where the prompts may differ from the ones shipped with this build.
void count_training(SessionInfo& s, const json::Value& sentences, const json::Value* tests) {
    if (!tests || !tests->is_array() || tests->size() == 0) return;
    std::vector<bool> held_out(sentences.size());
    for (size_t i = 0; i < tests->size(); ++i) {
        const int64_t index = tests->at(i)->as_int(-1);
        if (index < 0 || index >= s.lines || held_out[index]) return;
        held_out[index] = true;
    }
    int lines = 0, words = 0;
    for (size_t i = 0; i < sentences.size(); ++i) {
        if (held_out[i]) continue;
        std::istringstream line{std::string(sentences.at(i)->as_string())};
        const int previous = words;
        for (std::string word; line >> word;) ++words;
        if (words == previous) return;
        ++lines;
    }
    s.training_lines = lines;
    s.training_words = words;
}

// One folder as a session, or nothing when it is not one this program can read.
std::optional<SessionInfo> session_in(const std::filesystem::path& folder, bool count_recordings = true) {
    std::error_code ec;
    SessionInfo s;
    s.folder = folder;
    json::Value plan;
    if (!read_object(folder / "plan.json", plan)) return std::nullopt;
    s.way = text_in(plan, "mode");
    if (std::none_of(std::begin(kSpeakingWays), std::end(kSpeakingWays),
                     [&](const char* w) { return s.way == w; })) {
        return std::nullopt;
    }
    const json::Value* sentences = plan.find("sentences");
    if (!sentences || !sentences->is_array()) return std::nullopt;
    s.lines = static_cast<int>(sentences->size());
    if (s.lines == 0) return std::nullopt;
    if (count_recordings) {
        for (int i = 0; i < s.lines; ++i) {
            if (std::filesystem::exists(take_file(folder, i), ec)) ++s.recorded;
        }
    }
    json::Value results;
    if (std::filesystem::is_regular_file(folder / "personal.pt", ec) &&
        read_object(folder / "results.json", results)) {
        const json::Value* score = results.find("score");
        s.finished = true;
        s.words = int_in(score, "words");
        s.before = int_in(score, "before");
        s.after = int_in(score, "after");
        count_training(s, *sentences, plan.find("test_indices"));
    }
    return s;
}

std::wstring folder_name(const SYSTEMTIME& t) {
    wchar_t name[32];
    swprintf_s(name, L"%04u-%02u-%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
               t.wSecond);
    return name;
}

// The name a session gets here: the one it has, when that is already a time, or else the time its
// plan was written, which is when it was started.
std::wstring started_name(const std::filesystem::path& from) {
    const std::wstring own = from.filename().wstring();
    constexpr std::wstring_view kForm = L"0000-00-00-000000";
    if (own.size() == kForm.size() &&
        std::equal(own.begin(), own.end(), kForm.begin(), [](wchar_t c, wchar_t form) {
            return form == L'0' ? c >= L'0' && c <= L'9' : c == form;
        })) {
        return own;
    }
    WIN32_FILE_ATTRIBUTE_DATA info{};
    SYSTEMTIME utc{}, local{};
    if (!GetFileAttributesExW((from / "plan.json").c_str(), GetFileExInfoStandard, &info) ||
        !FileTimeToSystemTime(&info.ftLastWriteTime, &utc) ||
        !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
        GetLocalTime(&local);
    }
    return folder_name(local);
}

std::vector<SessionInfo> sessions_in(const std::filesystem::path& root, std::string_view name,
                                     bool count_recordings) {
    std::vector<SessionInfo> all;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(Places(root).sessions, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() == L".partial") continue;
        // Match by name so settings cannot point the reader outside the sessions directory.
        if (!name.empty() && path_text(it->path().filename()) != name) continue;
        if (auto s = session_in(it->path(), count_recordings)) all.push_back(std::move(*s));
    }
    std::sort(all.begin(), all.end(), [](const SessionInfo& a, const SessionInfo& b) {
        return a.folder.filename() < b.folder.filename();
    });
    return all;
}

}  // namespace

// ─── The sessions on disk ───────────────────────────────────────────────────────────────────

std::vector<SessionInfo> list_sessions(const std::filesystem::path& root) {
    return sessions_in(root, {}, true);
}

std::filesystem::path personal_model(const std::filesystem::path& root, std::string_view session) {
    // Apply the same checks as Settings without looking up every clip at dictation startup.
    const auto selected = newest_finished(sessions_in(root, session, false));
    return selected ? selected->folder / "personal.pt" : std::filesystem::path{};
}

std::optional<SessionInfo> newest_finished(const std::vector<SessionInfo>& all) {
    for (auto it = all.rbegin(); it != all.rend(); ++it) {
        if (it->finished) return *it;
    }
    return std::nullopt;
}

std::optional<SessionInfo> newest_unfinished(const std::vector<SessionInfo>& all) {
    // An older one was given up when the newer one was started.
    if (all.empty() || all.back().finished) return std::nullopt;
    return all.back();
}

std::wstring session_date(const SessionInfo& s) {
    static constexpr const wchar_t* kMonths[] = {
        L"January", L"February", L"March",     L"April",   L"May",      L"June",
        L"July",    L"August",   L"September", L"October", L"November", L"December"};
    int year = 0, month = 0, day = 0;
    const std::wstring name = s.folder.filename().wstring();
    if (swscanf_s(name.c_str(), L"%4d-%2d-%2d", &year, &month, &day) != 3 || month < 1 ||
        month > 12 || day < 1 || day > 31) {
        return {};
    }
    return std::to_wstring(day) + L" " + kMonths[month - 1] + L" " + std::to_wstring(year);
}

std::wstring session_summary(const SessionInfo& s) {
    std::wstring text = L"Word error rate unavailable.";
    if (s.words > 0) {
        wchar_t rates[96];
        swprintf_s(rates, L"Word error rate was %.1f%% before and %.1f%% after.",
                   100.0 * s.before / s.words, 100.0 * s.after / s.words);
        text = rates;
    }
    if (s.training_lines > 0) {
        text += L"\r\nTrained on " + std::to_wstring(s.training_lines) +
                (s.training_lines == 1 ? L" sentence (" : L" sentences (") +
                std::to_wstring(s.training_words) + (s.training_words == 1 ? L" word)." : L" words).");
    }
    return text;
}

bool delete_session(const std::filesystem::path& root, const std::filesystem::path& selected) {
    // Recheck the exact folder after confirmation. Never substitute a different session or
    // follow a junction to an external copy.
    const auto parent = Places(root).sessions;
    if (selected.parent_path() != parent || selected.filename().empty() ||
        (GetFileAttributesW(parent.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) ||
        (GetFileAttributesW(selected.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return false;
    }
    const auto found = sessions_in(root, path_text(selected.filename()), false);
    if (found.size() != 1 || found.front().folder != selected) return false;
    std::error_code ec;
    const auto removed = std::filesystem::remove_all(found.front().folder, ec);
    return !ec && removed > 0;
}

bool delete_sessions(const std::filesystem::path& root) {
    std::error_code ec;
    std::filesystem::remove_all(Places(root).sessions, ec);
    return !ec;
}

namespace {

// Import and export use the same file list and model checks. Never copy unrelated files from
// a session folder, and never reuse a temporary folder someone else may have created.
Result<SessionInfo> copy_session(SessionInfo session, const std::filesystem::path& to,
                                 bool include_recordings) {
    namespace fs = std::filesystem;
    const fs::path& from = session.folder;
    if (session.words <= 0) return Status{StatusCode::InvalidArgument, "The result of this session cannot be read."};
    // PyTorch's file is a ZIP. A copy that was cut off has no end record, and the helper would fail
    // on it at every start.
    std::error_code ec;
    const uint64_t model_bytes = fs::file_size(from / "personal.pt", ec);
    std::ifstream model(from / "personal.pt", std::ios::binary);
    std::string head(4, '\0'), tail(static_cast<size_t>(std::min<uint64_t>(ec ? 0 : model_bytes, 4096)), '\0');
    model.read(head.data(), 4);
    model.seekg(-static_cast<std::streamoff>(tail.size()), std::ios::end);
    model.read(tail.data(), static_cast<std::streamsize>(tail.size()));
    if (!model || head != "PK\x03\x04" || tail.find("PK\x05\x06") == std::string::npos) {
        return Status{StatusCode::InvalidArgument, "The fine-tuned model in this folder is damaged."};
    }

    if (fs::exists(to, ec)) {
        return Status{StatusCode::InvalidArgument, "That name is already in use. Choose another folder."};
    }
    fs::path partial = to;
    partial += L"." + std::to_wstring(GetCurrentProcessId()) + L".partial";
    if (ec || !fs::create_directories(partial, ec)) {
        return Status{StatusCode::OsError, "Could not create the session folder. Check write access."};
    }
    const auto copy = [&](const fs::path& file) {
        if (!ec) fs::copy_file(file, partial / file.filename(), ec);
    };
    copy(from / "plan.json");
    session.recorded = 0;
    for (int i = 0; include_recordings && !ec && i < session.lines; ++i) {
        const fs::path clip = take_file(from, i);
        if (fs::exists(clip, ec)) {
            copy(clip);
            ++session.recorded;
        }
    }
    copy(from / "personal.pt");
    copy(from / "results.json");
    if (!ec && !MoveFileW(partial.c_str(), to.c_str())) {
        ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
    }
    if (ec) {
        KD_LOG_WARN("could not copy a lip reading session (error %d)", ec.value());
        std::error_code ignored;
        fs::remove_all(partial, ignored);
        return Status{StatusCode::OsError,
                      "Could not copy the session. Check free space and write access in the destination."};
    }
    session.folder = to;
    return session;
}

}  // namespace

Result<SessionInfo> import_session(const std::filesystem::path& root, const std::filesystem::path& from) {
    namespace fs = std::filesystem;
    const auto no = [](const char* why) { return Status{StatusCode::InvalidArgument, why}; };
    const std::optional<SessionInfo> found = session_in(from);
    if (!found) {
        return no("This folder has no lip reading session. Choose the folder with plan.json in it.");
    }
    if (!found->finished) {
        return no("This session is not fine-tuned yet: its model or its result is missing.");
    }
    const std::string result = bytes_of(from / "results.json");
    for (const SessionInfo& s : list_sessions(root)) {
        if (s.finished && bytes_of(s.folder / "results.json") == result) {
            return no("This session is here already.");
        }
    }
    const fs::path sessions = Places(root).sessions;
    const std::wstring name = started_name(from);
    fs::path to = sessions / name;
    std::error_code ec;
    for (wchar_t extra = L'b'; fs::exists(to, ec) && extra <= L'z'; ++extra) to = sessions / (name + extra);
    return copy_session(*found, to, true);
}

Result<SessionInfo> export_session(const std::filesystem::path& root,
                                   const std::filesystem::path& destination, bool include_recordings,
                                   const std::filesystem::path& selected) {
    namespace fs = std::filesystem;
    // Recheck the selection after the picker closes. A missing session must never cause a
    // different model or its recordings to be exported.
    const auto sessions = list_sessions(root);
    const auto done = std::find_if(sessions.rbegin(), sessions.rend(), [&](const SessionInfo& s) {
        return s.finished && (selected.empty() || s.folder == selected);
    });
    if (done == sessions.rend()) {
        return Status{StatusCode::NotFound, selected.empty() ? "Finish fine-tuning before exporting a model."
                                                             : "The selected session is no longer available."};
    }

    // An export inside the app's own folders could disappear when the user deletes a download
    // or clears the recordings. Resolve junctions before checking the destination.
    std::error_code ec;
    const fs::path target = fs::canonical(destination, ec);
    if (ec || !fs::is_directory(target, ec)) {
        return Status{StatusCode::InvalidArgument, "Choose an existing folder for the export."};
    }
    for (fs::path p = target; ; p = p.parent_path()) {
        if (fs::equivalent(p, root, ec)) {
            return Status{StatusCode::InvalidArgument, "Choose a folder outside the lip reading files."};
        }
        if (p == p.root_path()) break;
    }
    return copy_session(*done, target / done->folder.filename(), include_recordings);
}

// ─── The window ─────────────────────────────────────────────────────────────────────────────

namespace {

constexpr wchar_t kClass[] = L"kvit-dictate.lip-session";
constexpr int kWidth = 760;
constexpr int kHeight = 612;

constexpr UINT kMsgLine = WM_APP + 1;     // wParam the helper's number, lParam a new std::string
constexpr UINT kMsgGone = WM_APP + 2;     // wParam the helper's number, lParam its exit code
constexpr UINT kMsgPicture = WM_APP + 3;
constexpr UINT_PTR kTimer = 1;
constexpr UINT kTimerMs = 250;

// A picture older than this says that the camera has stopped.
constexpr uint64_t kPictureStaleMs = 700;

// Measured with 80 sentences: 6.4 GB in memory at the peak, and most of it all the time.
constexpr uint64_t kTuningBytes = 6'500'000'000;

enum : int { kIdPrimary = 100, kIdLeft, kIdRight, kIdWay0 };

enum class Stage { Choose, Opening, Ready, Recording, Saving, Complete, Tuning, Result };

struct Colours {
    COLORREF face, text, dim, panel, accent, on_accent, bad, disabled, border;
};

Colours colours(bool dark) {
    if (dark) {
        const theme::DialogPalette& p = theme::dialog_palette(true);
        return {p.face, p.text, RGB(170, 170, 170), p.button, RGB(96, 170, 245), RGB(16, 16, 16),
                RGB(255, 153, 138), p.disabled_text, p.button_border};
    }
    return {RGB(250, 250, 250), RGB(26, 26, 26), RGB(92, 92, 92), RGB(232, 232, 232),
            RGB(15, 98, 180),   RGB(255, 255, 255), RGB(180, 38, 24), RGB(150, 150, 150),
            RGB(200, 200, 200)};
}

const wchar_t* way_help(int way) {
    switch (way) {
        case 1: return L"Whisper each sentence at the same volume.";
        case 2: return L"Form the words with your lips and make no sound.";
        default: return L"Read each sentence aloud, clearly and at your usual pace.";
    }
}

int way_index(const std::string& way) {
    for (int i = 0; i < 3; ++i) {
        if (way == kSpeakingWays[i]) return i;
    }
    return 0;
}

std::wstring gigabytes(uint64_t bytes) {
    const uint64_t tenths = bytes / 100'000'000;
    return std::to_wstring(tenths / 10) + L"." + std::to_wstring(tenths % 10) + L" GB";
}

std::filesystem::path new_folder(const std::filesystem::path& root) {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    return Places(root).sessions / folder_name(t);
}

class SessionWindow {
public:
    std::filesystem::path root;
    std::filesystem::path scripts;
    std::string camera_id;
    PictureSource play;      // instead of a webcam, for tools/lip-check
    bool dark = false;
    bool preview = false;    // a picture of the window: nothing is started
    bool open = true;        // false ends show_session_window's loop
    bool new_model = false;

    HWND hwnd = nullptr;

    HWND create(HINSTANCE inst, HWND owner);
    void begin() {
        look_for_unfinished();
        layout();
    }
    void preview_scene(const std::string& scene);
    void end() { close_camera(); }

private:
    static LRESULT CALLBACK window_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);

    int px(int logical) const { return MulDiv(logical, dpi_, 96); }
    RECT box(int x, int y, int w, int h) const { return {px(x), px(y), px(x + w), px(y + h)}; }

    void make_fonts();
    void drop_fonts();
    void place(int id, int x, int y, int w, int h, const wchar_t* text, bool shown, bool enabled);
    void layout();
    void paint(HDC dc);
    void paint_picture(HDC dc, const RECT& where);
    void draw_button(const DRAWITEMSTRUCT& di);
    void draw_text(HDC dc, const std::wstring& text, RECT where, HFONT font, COLORREF colour,
                   UINT flags);

    void look_for_unfinished();
    void open_camera(std::optional<int> line);
    void close_camera();
    bool start_helper();
    void stop_helper();
    void command(const char* name, std::initializer_list<std::pair<const char*, std::string>> values);
    void on_line(const std::string& line);
    void on_gone(uint32_t code);
    void on_timer();
    void go(Stage stage);
    void trouble(std::wstring why, Stage stage);
    void primary();
    void left();
    void right();
    void start_line();
    void drop_try();
    void repeat_last();
    void tune();
    bool may_close();
    bool can_start_line() const;
    std::wstring advice() const;

    int dpi_ = 96;
    HFONT title_ = nullptr, big_ = nullptr, strong_ = nullptr, body_ = nullptr, small_ = nullptr;
    HWND buttons_[6] = {};

    Stage stage_ = Stage::Choose;
    int way_ = 0;
    std::optional<SessionInfo> unfinished_;
    SessionInfo now_;                 // the session being recorded or fine-tuned
    std::vector<std::wstring> lines_;
    int line_ = 0;                    // the one on screen
    bool just_recorded_ = false;      // all lines, a moment ago
    std::optional<int> wanted_line_;  // record this one again once the camera is open
    std::wstring problem_;

    LipHelper helper_;
    int helper_number_ = 0;  // what still arrives from an earlier helper has another number
    webcam::Viewer camera_;
    std::jthread player_;
    bool camera_wanted_ = false;
    View view_;

    // The newest picture, already smaller. The camera's thread writes it and paint() reads it.
    std::mutex picture_mu_;
    std::vector<uint32_t> picture_;
    int picture_w_ = 0, picture_h_ = 0;
    std::atomic<uint64_t> picture_ms_{0};
    std::atomic<bool> picture_posted_{false};

    std::string phase_;
    int done_ = 0, total_ = 0;
    uint64_t training_since_ms_ = 0;
};

// ── Construction ────────────────────────────────────────────────────────────────────────────

HWND SessionWindow::create(HINSTANCE inst, HWND owner) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return nullptr;

    dpi_ = static_cast<int>(owner != nullptr ? GetDpiForWindow(owner) : GetDpiForSystem());
    if (dpi_ <= 0) dpi_ = 96;
    RECT rc{0, 0, px(kWidth), px(kHeight)};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, static_cast<UINT>(dpi_));
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;

    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    POINT pointer{};
    GetCursorPos(&pointer);
    GetMonitorInfoW(owner != nullptr ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST)
                                     : MonitorFromPoint(pointer, MONITOR_DEFAULTTONEAREST),
                    &mi);
    const int x = mi.rcWork.left + std::max(0L, (mi.rcWork.right - mi.rcWork.left - w) / 2);
    const int y = mi.rcWork.top + std::max(0L, (mi.rcWork.bottom - mi.rcWork.top - h) / 2);
    hwnd = CreateWindowExW(0, kClass, L"Fine-tune lip reading", style, x, y, w, h, owner, nullptr, inst, this);
    if (hwnd == nullptr) return nullptr;
    make_fonts();
    for (int i = 0; i < 6; ++i) {
        buttons_[i] = CreateWindowExW(0, L"BUTTON", L"", WS_CHILD | BS_OWNERDRAW, 0, 0, 0, 0, hwnd,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdPrimary + i)),
                                      inst, nullptr);
    }
    theme::apply_window_dark_mode(reinterpret_cast<uintptr_t>(hwnd), dark);
    SetTimer(hwnd, kTimer, kTimerMs, nullptr);
    return hwnd;
}

void SessionWindow::make_fonts() {
    drop_fonts();
    const auto font = [&](int size, int weight) {
        return CreateFontW(-px(size), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    };
    title_ = font(30, FW_SEMIBOLD);
    big_ = font(48, FW_SEMIBOLD);
    strong_ = font(19, FW_SEMIBOLD);
    body_ = font(16, FW_NORMAL);
    small_ = font(13, FW_NORMAL);
}

void SessionWindow::drop_fonts() {
    for (HFONT* f : {&title_, &big_, &strong_, &body_, &small_}) {
        if (*f != nullptr) DeleteObject(*f);
        *f = nullptr;
    }
}

void SessionWindow::place(int id, int x, int y, int w, int h, const wchar_t* text, bool shown,
                          bool enabled) {
    HWND b = buttons_[id - kIdPrimary];
    wchar_t old[96]{};
    GetWindowTextW(b, old, ARRAYSIZE(old));
    if (wcscmp(old, text) != 0) SetWindowTextW(b, text);
    if ((IsWindowEnabled(b) != FALSE) != enabled) EnableWindow(b, enabled);
    const RECT r = box(x, y, w, h);
    MoveWindow(b, r.left, r.top, r.right - r.left, r.bottom - r.top, FALSE);
    ShowWindow(b, shown ? SW_SHOWNA : SW_HIDE);
}

void SessionWindow::layout() {
    const wchar_t* main = L"";
    const wchar_t* on_left = L"";
    const wchar_t* on_right = L"Close";
    bool main_on = true, left_on = true, right_on = true;
    std::wstring go_on;
    switch (stage_) {
        case Stage::Choose:
            if (unfinished_) {
                go_on = L"Go on with sentence " + std::to_wstring(std::min(unfinished_->recorded + 1, unfinished_->lines));
                main = go_on.c_str();
                on_left = L"Start a new one";
            } else {
                main = L"Open the camera";
            }
            break;
        case Stage::Opening:
            main = L"Space  \x00B7  Start";
            main_on = false;
            on_right = L"Pause";
            break;
        case Stage::Ready:
            main = L"Space  \x00B7  Start";
            main_on = can_start_line();
            on_left = L"Repeat the last one";
            left_on = line_ > 0;
            on_right = L"Pause";
            break;
        case Stage::Recording:
            main = L"Space  \x00B7  Done";
            on_left = L"Esc  \x00B7  Try again";
            on_right = L"Pause";
            break;
        case Stage::Saving:
            main = L"Saving\x2026";
            main_on = left_on = right_on = false;
            on_left = L"Repeat the last one";
            on_right = L"Pause";
            break;
        case Stage::Complete:
            main = L"Fine-tune now";
            on_left = just_recorded_ ? L"Repeat the last one" : L"Start a new one";
            break;
        case Stage::Tuning:
            main = L"Cancel";
            on_right = L"";
            break;
        case Stage::Result:
            main = L"Close";
            on_left = L"Show the files";
            on_right = L"";
            break;
    }
    place(kIdPrimary, 252, 526, 256, 44, main, true, main_on);
    place(kIdLeft, 32, 526, 200, 44, on_left, *on_left != 0, left_on);
    place(kIdRight, 528, 526, 200, 44, on_right, *on_right != 0, right_on);
    const bool ways = stage_ == Stage::Choose && !unfinished_;
    for (int i = 0; i < 3; ++i) {
        place(kIdWay0 + i, 32 + i * 236, 466, 224, 42, wide(kSpeakingWays[i]).c_str(), ways, ways);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
    for (HWND b : buttons_) InvalidateRect(b, nullptr, FALSE);
}

// ── Painting ────────────────────────────────────────────────────────────────────────────────

void SessionWindow::draw_text(HDC dc, const std::wstring& text, RECT where, HFONT font,
                              COLORREF colour, UINT flags) {
    SelectObject(dc, font);
    SetTextColor(dc, colour);
    if ((flags & DT_VCENTER) != 0 && (flags & DT_SINGLELINE) == 0) {
        RECT need = where;
        const int h = DrawTextW(dc, text.c_str(), -1, &need, (flags & ~DT_VCENTER) | DT_CALCRECT);
        where.top += std::max(0L, (where.bottom - where.top - h) / 2);
    }
    DrawTextW(dc, text.c_str(), -1, &where, flags);
}

void SessionWindow::paint_picture(HDC dc, const RECT& where) {
    const std::lock_guard lock(picture_mu_);
    if (picture_.empty()) return;
    int w = where.right - where.left;
    int h = where.bottom - where.top;
    int x = where.left, y = where.top;
    if (w * picture_h_ > h * picture_w_) {
        const int fit = h * picture_w_ / picture_h_;
        x += (w - fit) / 2;
        w = fit;
    } else {
        const int fit = w * picture_h_ / picture_w_;
        y += (h - fit) / 2;
        h = fit;
    }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = picture_w_;
    bi.bmiHeader.biHeight = -picture_h_;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, x, y, w, h, 0, 0, picture_w_, picture_h_, picture_.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
}

std::wstring SessionWindow::advice() const {
    if (!view_.known) return L"Waiting for the first picture\x2026";
    return wide(advice_text(advise(view_)));
}

void SessionWindow::paint(HDC dc) {
    const Colours c = colours(dark);
    RECT all{};
    GetClientRect(hwnd, &all);
    SetBkMode(dc, TRANSPARENT);
    const auto fill = [&](const RECT& r, COLORREF colour) {
        SetDCBrushColor(dc, colour);
        FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    };
    fill(all, c.face);

    const std::wstring way = wide(kSpeakingWays[way_]);
    const int count = now_.lines > 0 ? now_.lines : 80;
    std::wstring header = L"Lip reading", counter, title, help, status, info, note, footer, panel;
    COLORREF status_colour = c.accent, help_colour = c.dim;
    double bar = static_cast<double>(now_.recorded) / count;

    switch (stage_) {
        case Stage::Choose: {
            title = L"Fine-tune lip reading on your lips";
            help = way_help(way_);
            panel = L"Camera off";
            if (unfinished_) {
                header = way;
                counter = std::to_wstring(unfinished_->recorded) + L" of " + std::to_wstring(unfinished_->lines) + L" recorded";
                bar = static_cast<double>(unfinished_->recorded) / unfinished_->lines;
                const std::wstring date = session_date(*unfinished_);
                status = L"Not finished yet";
                info = (date.empty() ? std::wstring() : L"Started on " + date + L".\n\n") +
                       L"Go on in the same light and the same place if you can.";
            } else {
                bar = 0;
                status = L"About 10 minutes in front of the camera";
                info = L"You record 80 short sentences. The model learns from 60 of them. The other "
                       L"20 show how many words it gets wrong before and after.\n\n"
                       L"Choose the way you will use for dictation, because lips move differently in each.";
            }
            footer = L"The microphone stays off. Small grey pictures of your face and mouth are saved, only on this PC.";
            break;
        }
        case Stage::Opening:
        case Stage::Ready:
        case Stage::Recording:
        case Stage::Saving: {
            header = way;
            counter = L"Sentence " + std::to_wstring(line_ + 1) + L" of " + std::to_wstring(count);
            title = stage_ == Stage::Opening ? L"Getting ready\x2026"
                    : line_ < static_cast<int>(lines_.size()) ? lines_[static_cast<size_t>(line_)] : L"";
            help = stage_ == Stage::Opening     ? L"The first sentence appears in a moment."
                   : stage_ == Stage::Recording ? L"Recording. Say the sentence, then press Space."
                   : stage_ == Stage::Saving    ? L"Checking the recording\x2026"
                                                : L"Press Space, say the sentence, and press Space again.";
            if (stage_ == Stage::Recording) help_colour = c.bad;
            panel = L"Opening the camera\x2026";
            const Advice a = view_.known ? advise(view_) : Advice::None;
            status = !view_.known ? L"Camera" : a == Advice::None ? L"Good picture" : L"Look at this first";
            if (a != Advice::None) status_colour = c.bad;
            info = view_.known && a == Advice::None ? L"Stay where you are and keep the light as it is." : advice();
            if (view_.known) {
                info += L"\n\n" + std::to_wstring(static_cast<int>(std::lround(view_.fps))) +
                        L" pictures a second\nMouth " + std::to_wstring(view_.mouth_px) + L" pixels wide";
            }
            note = L"Say exactly what is written. When you make a mistake, press Esc and say it again.";
            footer = L"Each sentence is saved when you finish it. Backspace repeats the last one. The microphone is off.";
            break;
        }
        case Stage::Complete: {
            header = way;
            counter = L"All " + std::to_wstring(count) + L" recorded";
            title = L"All sentences are recorded";
            help = L"The camera is off. You can also close this window and fine-tune later.";
            panel = L"60 sentences to learn from\n20 sentences to measure with";
            status = L"Ready to fine-tune";
            MEMORYSTATUSEX m{};
            m.dwLength = sizeof m;
            GlobalMemoryStatusEx(&m);
            const bool enough = m.ullAvailPhys >= kTuningBytes;
            info = L"This runs on this PC's processor. It takes about 10 minutes on a fast desktop PC and longer on others.\n\n"
                   L"It uses up to " + gigabytes(kTuningBytes) + L" of memory. " + gigabytes(m.ullAvailPhys) + L" is free now.";
            if (!enough) note = L"Close other programs first to free some memory, or it will be very slow or fail.";
            footer = L"Dictation uses the new model once it is ready. You can go back to the original one in Settings.";
            break;
        }
        case Stage::Tuning: {
            header = way;
            const double part = total_ > 0 ? static_cast<double>(done_) / total_ : 0;
            // Reading twenty clips takes about as long as 25 of the 300 steps of learning.
            bar = phase_ == "before" ? .08 * part : phase_ == "training" ? .08 + .84 * part
                  : phase_ == "after" ? .92 + .08 * part : 0;
            counter = std::to_wstring(static_cast<int>(bar * 100)) + L" %";
            title = L"Fine-tuning\x2026";
            help = L"Keep this window open. You can minimize it and use other programs.";
            panel = L"Camera off";
            status = phase_ == "before"     ? L"Step 1 of 3"
                     : phase_ == "training" ? L"Step 2 of 3"
                     : phase_ == "after"    ? L"Step 3 of 3"
                                            : L"Starting";
            info = phase_ == "before"     ? L"The original model reads the 20 test sentences."
                   : phase_ == "training" ? L"The model learns from your 60 sentences."
                   : phase_ == "after"    ? L"The fine-tuned model reads the 20 test sentences."
                                          : L"Loading the model.";
            if (phase_ == "training" && done_ >= 5 && training_since_ms_ != 0) {
                const double spent = static_cast<double>(GetTickCount64() - training_since_ms_) / 60000.0;
                const double per_step = spent / done_;
                const int minutes = static_cast<int>(std::ceil(per_step * (total_ - done_ + 25)));
                info += L"\n\nAbout " + std::to_wstring(minutes) + (minutes == 1 ? L" minute left." : L" minutes left.");
            }
            footer = L"Cancel keeps the recordings. Fine-tuning then starts again from the beginning.";
            break;
        }
        case Stage::Result: {
            header = way;
            bar = 1;
            title = now_.after < now_.before ? L"Your model is ready" : L"Fine-tuning did not help this time";
            help = L"Both models read the same 20 sentences, which neither had learned from.";
            status = std::to_wstring(now_.before) + L" of " + std::to_wstring(now_.words) + L" words wrong before\n" +
                     std::to_wstring(now_.after) + L" of " + std::to_wstring(now_.words) + L" words wrong after";
            info = L"\n\n\nYou can choose a model under Lip reading in Settings.";
            footer = L"The recordings stay on this PC until you delete them in Settings.";
            break;
        }
    }

    draw_text(dc, header, box(32, 18, 400, 24), small_, c.dim, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    draw_text(dc, counter, box(432, 18, 296, 24), small_, c.accent, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
    RECT line = box(32, 48, 696, 4);
    fill(line, c.panel);
    line.right = line.left + static_cast<LONG>((line.right - line.left) * std::clamp(bar, 0.0, 1.0));
    fill(line, c.accent);
    constexpr UINT kWrapped = DT_CENTER | DT_WORDBREAK | DT_VCENTER | DT_NOPREFIX;
    draw_text(dc, title, box(32, 62, 696, 96), title_, c.text, kWrapped);
    draw_text(dc, help, box(32, 160, 696, 40), body_, help_colour, kWrapped);

    const RECT frame = box(32, 210, 336, 190);
    fill(frame, c.panel);
    const bool live = stage_ == Stage::Ready || stage_ == Stage::Recording || stage_ == Stage::Saving || stage_ == Stage::Opening;
    if (stage_ == Stage::Result) {
        const auto percent = [&](int wrong) {
            return now_.words == 0 ? std::wstring(L"?") : std::to_wstring(static_cast<int>(std::lround(100.0 * wrong / now_.words))) + L"%";
        };
        draw_text(dc, percent(now_.before), box(32, 246, 168, 64), big_, c.dim, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
        draw_text(dc, percent(now_.after), box(200, 246, 168, 64), big_, c.accent, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
        draw_text(dc, L"wrong before", box(32, 314, 168, 24), body_, c.dim, DT_CENTER | DT_SINGLELINE);
        draw_text(dc, L"wrong after", box(200, 314, 168, 24), body_, c.dim, DT_CENTER | DT_SINGLELINE);
    } else {
        draw_text(dc, panel, frame, body_, c.dim, kWrapped);
        if (live) paint_picture(dc, frame);
        if (stage_ == Stage::Recording) {
            SetDCPenColor(dc, c.bad);
            SelectObject(dc, GetStockObject(DC_PEN));
            for (int i = 0; i < px(3); ++i) {
                SetDCBrushColor(dc, c.bad);
                RECT r = frame;
                InflateRect(&r, i, i);
                FrameRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
            }
        }
    }
    draw_text(dc, status, box(392, 208, 336, 56), strong_, status_colour, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
    RECT need = box(392, 208, 336, 56);
    SelectObject(dc, strong_);
    DrawTextW(dc, status.c_str(), -1, &need, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
    RECT rest = box(392, 208, 336, 204);
    if (stage_ != Stage::Result) rest.top = need.bottom + px(8);
    draw_text(dc, info, rest, body_, c.text, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

    const bool warn = !problem_.empty();
    draw_text(dc, warn ? problem_ : note, box(32, 412, 696, stage_ == Stage::Choose ? 48 : 100), body_,
              warn || stage_ == Stage::Complete ? c.bad : c.dim, kWrapped);
    draw_text(dc, footer, box(16, 578, 728, 26), small_, c.dim, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
}

void SessionWindow::draw_button(const DRAWITEMSTRUCT& di) {
    const Colours c = colours(dark);
    const int id = static_cast<int>(di.CtlID);
    const bool off = (di.itemState & ODS_DISABLED) != 0;
    const bool chosen = id >= kIdWay0 && id - kIdWay0 == way_;
    const bool filled = (id == kIdPrimary || chosen) && !off;
    COLORREF back = filled ? c.accent : c.panel;
    if (stage_ == Stage::Recording && id == kIdPrimary) back = c.bad;
    if ((di.itemState & ODS_SELECTED) != 0) back = filled ? c.dim : c.border;
    SetDCBrushColor(di.hDC, back);
    FillRect(di.hDC, &di.rcItem, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    if (!filled) {
        SetDCBrushColor(di.hDC, c.border);
        FrameRect(di.hDC, &di.rcItem, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }
    wchar_t text[96]{};
    GetWindowTextW(di.hwndItem, text, ARRAYSIZE(text));
    SetBkMode(di.hDC, TRANSPARENT);
    draw_text(di.hDC, text, di.rcItem, body_, off ? c.disabled : filled ? c.on_accent : c.text,
              DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
}

// ── The order of things ─────────────────────────────────────────────────────────────────────

void SessionWindow::go(Stage stage) {
    stage_ = stage;
    layout();
}

void SessionWindow::trouble(std::wstring why, Stage stage) {
    problem_ = std::move(why);
    go(stage);
}

void SessionWindow::look_for_unfinished() {
    unfinished_ = newest_unfinished(list_sessions(root));
    if (!unfinished_) return;
    way_ = way_index(unfinished_->way);
    if (unfinished_->recorded == unfinished_->lines) {
        now_ = *unfinished_;
        stage_ = Stage::Complete;
    }
}

bool SessionWindow::start_helper() {
    stop_helper();
    const int number = ++helper_number_;
    LipHelper::Callbacks cb;
    cb.on_line = [h = hwnd, number](std::string_view line) {
        auto* text = new std::string(line);
        if (!PostMessageW(h, kMsgLine, static_cast<WPARAM>(number), reinterpret_cast<LPARAM>(text))) delete text;
    };
    cb.on_exit = [h = hwnd, number](uint32_t code) {
        PostMessageW(h, kMsgGone, static_cast<WPARAM>(number), static_cast<LPARAM>(code));
    };
    if (const Status st = helper_.start(root, scripts, std::move(cb)); !st.ok()) {
        KD_LOG_ERROR("the fine-tuning helper did not start: %s", st.to_string().c_str());
        problem_ = wide(st.message());
        return false;
    }
    return true;
}

void SessionWindow::stop_helper() {
    ++helper_number_;
    helper_.stop();
    SetThreadExecutionState(ES_CONTINUOUS);
}

void SessionWindow::command(const char* name,
                            std::initializer_list<std::pair<const char*, std::string>> values) {
    json::Value v = json::Value::object();
    v.set("do", json::Value::string(name));
    for (const auto& [key, text] : values) v.set(key, json::Value::string(text));
    helper_.command(json::serialize(v));
}

void SessionWindow::open_camera(std::optional<int> line) {
    problem_.clear();
    if (camera_id.empty() && !play) {
        trouble(L"Choose a webcam in Settings first.", stage_);
        return;
    }
    if (stage_ == Stage::Choose) {
        if (unfinished_) {
            now_ = *unfinished_;
        } else {
            now_ = {};
            now_.folder = new_folder(root);
            now_.way = kSpeakingWays[way_];
        }
    }
    wanted_line_ = line;
    line_ = line.value_or(now_.recorded);
    view_ = {};
    picture_ms_ = 0;
    {
        const std::lock_guard lock(picture_mu_);
        picture_.clear();
    }
    if (!start_helper()) {
        layout();
        return;
    }
    command("load", {{"face", path_text(Places(root).face)}});
    command("open", {{"folder", path_text(now_.folder)}, {"mode", now_.way}});
    camera_wanted_ = true;
    const webcam::Viewer::Sink sink = [this](const webcam::Picture& p) {
        helper_.picture(p);
        const uint32_t step = std::max(1u, p.width / 640);
        {
            const std::lock_guard lock(picture_mu_);
            picture_w_ = static_cast<int>(p.width / step);
            picture_h_ = static_cast<int>(p.height / step);
            picture_.resize(static_cast<size_t>(picture_w_) * static_cast<size_t>(picture_h_));
            uint32_t* to = picture_.data();
            for (int y = 0; y < picture_h_; ++y) {
                const auto* row = reinterpret_cast<const uint32_t*>(
                    p.top + static_cast<ptrdiff_t>(p.stride) * y * static_cast<int>(step));
                // Right to left, so that it moves like a mirror.
                for (int x = picture_w_; x-- > 0;) *to++ = row[static_cast<uint32_t>(x) * step];
            }
        }
        picture_ms_ = GetTickCount64();
        if (!picture_posted_.exchange(true)) PostMessageW(hwnd, kMsgPicture, 0, 0);
    };
    if (play) {
        player_ = std::jthread([this, sink](std::stop_token stop) { play(sink, stop); });
    } else {
        camera_.start(camera_id, sink);
    }
    go(Stage::Opening);
}

void SessionWindow::close_camera() {
    camera_wanted_ = false;
    camera_.wait();
    player_ = {};
    stop_helper();
    picture_posted_ = false;
    view_ = {};
}

bool SessionWindow::can_start_line() const {
    if (preview) return true;
    return view_.known && view_.face && view_.fps >= 23 &&
           GetTickCount64() - picture_ms_.load() < kPictureStaleMs;
}

void SessionWindow::on_line(const std::string& line) {
    json::Value v;
    json::Error err;
    if (!json::parse_object(line, v, err)) return;
    const std::string_view event = text_in(v, "event");
    if (event == "view") {
        view_.known = true;
        view_.face = v.find("face") != nullptr && v.find("face")->as_bool();
        view_.mouth_px = int_in(&v, "mouth");
        view_.contrast = int_in(&v, "contrast");
        view_.fps = v.find("fps") != nullptr ? v.find("fps")->as_double() : 0;
        if (stage_ == Stage::Ready) layout();
    } else if (event == "session") {
        lines_.clear();
        if (const json::Value* all = v.find("lines")) {
            for (size_t i = 0; i < all->size(); ++i) lines_.push_back(wide(all->at(i)->as_string()));
        }
        now_.lines = static_cast<int>(lines_.size());
        now_.recorded = int_in(&v, "line");
        line_ = wanted_line_.value_or(now_.recorded);
        wanted_line_.reset();
        if (line_ >= now_.lines) {
            close_camera();
            go(Stage::Complete);
        } else if (stage_ == Stage::Opening) {
            go(Stage::Ready);
        }
    } else if (event == "saved") {
        problem_.clear();
        const int next = int_in(&v, "next");
        // Going back leaves no hole: the lines after a repeated one stay as they were.
        now_.recorded = std::max(now_.recorded, next);
        line_ = next;
        if (next >= now_.lines) {
            just_recorded_ = true;
            close_camera();
            go(Stage::Complete);
        } else {
            go(Stage::Ready);
        }
    } else if (event == "again") {
        problem_ = wide(text_in(v, "reason"));
        go(Stage::Ready);
    } else if (event == "progress") {
        const std::string phase(text_in(v, "phase"));
        if (phase != phase_ && phase == "training") training_since_ms_ = GetTickCount64();
        phase_ = phase;
        done_ = int_in(&v, "done");
        total_ = int_in(&v, "total");
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (event == "tuned") {
        const json::Value* score = v.find("score");
        now_.finished = true;
        now_.words = int_in(score, "words");
        now_.before = int_in(score, "before");
        now_.after = int_in(score, "after");
        new_model = true;
        KD_LOG_INFO("fine-tuning is done in %d s: %d wrong of %d before, %d after", int_in(&v, "seconds"),
                    now_.before, now_.words, now_.after);
        stop_helper();
        go(Stage::Result);
        FlashWindow(hwnd, TRUE);
    } else if (event == "error") {
        const bool memory = v.find("memory") != nullptr && v.find("memory")->as_bool();
        const std::wstring why = memory
                                     ? L"There was not enough free memory. Close other programs and try again."
                                     : wide(text_in(v, "text"));
        const bool tuning = stage_ == Stage::Tuning;
        close_camera();
        if (!tuning) look_for_unfinished();
        trouble(tuning ? L"Fine-tuning stopped: " + why : why, tuning ? Stage::Complete : Stage::Choose);
    }
}

void SessionWindow::on_gone(uint32_t code) {
    KD_LOG_ERROR("the fine-tuning helper ended by itself, code %u", code);
    const bool tuning = stage_ == Stage::Tuning;
    close_camera();
    if (!tuning) look_for_unfinished();
    trouble(tuning ? L"Fine-tuning stopped unexpectedly. The usual cause is too little free memory. Close other programs and try again."
                   : L"The part that finds your lips stopped unexpectedly. Your finished sentences are saved.",
            tuning ? Stage::Complete : Stage::Choose);
}

void SessionWindow::on_timer() {
    if (preview) return;
    if (camera_wanted_ && camera_.state() == webcam::State::Failed) {
        close_camera();
        look_for_unfinished();
        trouble(L"The webcam cannot be used. Is another app using it?", Stage::Choose);
        return;
    }
    if (stage_ == Stage::Ready) {
        HWND b = buttons_[0];
        if ((IsWindowEnabled(b) != FALSE) != can_start_line()) layout();
    }
    if (stage_ == Stage::Tuning) InvalidateRect(hwnd, nullptr, FALSE);
}

void SessionWindow::start_line() {
    if (!can_start_line()) return;
    problem_.clear();
    json::Value v = json::Value::object();
    v.set("do", json::Value::string("take"));
    v.set("line", json::Value::number(int64_t{line_}));
    helper_.command(json::serialize(v));
    go(Stage::Recording);
}

void SessionWindow::drop_try() {
    if (stage_ != Stage::Recording) return;
    command("discard", {});
    go(Stage::Saving);
}

void SessionWindow::repeat_last() {
    if (stage_ == Stage::Ready && line_ > 0) {
        --line_;
        problem_.clear();
        layout();
    } else if (stage_ == Stage::Complete) {
        open_camera(now_.lines - 1);
    }
}

void SessionWindow::tune() {
    problem_.clear();
    phase_ = "loading";
    done_ = total_ = 0;
    training_since_ms_ = 0;
    if (!start_helper()) {
        layout();
        return;
    }
    // The PC would otherwise fall asleep in the middle when nobody touches it.
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    command("tune", {{"folder", path_text(now_.folder)}, {"model", path_text(Places(root).model)}});
    go(Stage::Tuning);
}

void SessionWindow::primary() {
    switch (stage_) {
        case Stage::Choose: open_camera(std::nullopt); break;
        case Stage::Ready: start_line(); break;
        case Stage::Recording:
            command("keep", {});
            go(Stage::Saving);
            break;
        case Stage::Complete: tune(); break;
        case Stage::Tuning:
            stop_helper();
            go(Stage::Complete);
            break;
        case Stage::Result: PostMessageW(hwnd, WM_CLOSE, 0, 0); break;
        default: break;
    }
}

void SessionWindow::left() {
    switch (stage_) {
        case Stage::Choose:
            unfinished_.reset();
            problem_.clear();
            layout();
            break;
        case Stage::Recording: drop_try(); break;
        case Stage::Ready: repeat_last(); break;
        case Stage::Complete:
            if (just_recorded_) {
                repeat_last();
            } else {
                unfinished_.reset();
                now_ = {};
                problem_.clear();
                go(Stage::Choose);
            }
            break;
        case Stage::Result:
            ShellExecuteW(hwnd, L"open", now_.folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        default: break;
    }
}

void SessionWindow::right() {
    if (stage_ == Stage::Choose || stage_ == Stage::Complete) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return;
    }
    close_camera();
    problem_.clear();
    stage_ = Stage::Choose;
    look_for_unfinished();
    layout();
}

bool SessionWindow::may_close() {
    if (stage_ != Stage::Tuning) return true;
    return MessageBoxW(hwnd,
                       L"Stop fine-tuning?\n\nThe recordings stay. Fine-tuning then starts again from the beginning.",
                       L"Fine-tune lip reading", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
}

// ── Messages ────────────────────────────────────────────────────────────────────────────────

LRESULT CALLBACK SessionWindow::window_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* self = static_cast<SessionWindow*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        self->hwnd = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    auto* self = reinterpret_cast<SessionWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    return self != nullptr ? self->handle(msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
}

LRESULT SessionWindow::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            HDC mem = CreateCompatibleDC(dc);
            HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
            const int saved = SaveDC(mem);
            SelectObject(mem, bmp);
            paint(mem);
            BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
            RestoreDC(mem, saved);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_PRINTCLIENT:
            paint(reinterpret_cast<HDC>(wp));
            return 0;
        case WM_DRAWITEM:
            draw_button(*reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            // The keys below work wherever the last click was.
            SetFocus(hwnd);
            if (id == kIdPrimary) primary();
            if (id == kIdLeft) left();
            if (id == kIdRight) right();
            if (id >= kIdWay0 && id < kIdWay0 + 3) {
                way_ = id - kIdWay0;
                layout();
            }
            return 0;
        }
        case WM_KEYDOWN:
            if ((lp & (1 << 30)) != 0) return 0;  // held down
            if (wp == VK_SPACE && (stage_ == Stage::Ready || stage_ == Stage::Recording)) primary();
            if (wp == VK_RETURN && (stage_ == Stage::Choose || stage_ == Stage::Complete || stage_ == Stage::Result)) primary();
            if (wp == VK_ESCAPE) drop_try();
            if (wp == VK_BACK && stage_ == Stage::Ready) repeat_last();
            if ((wp == VK_LEFT || wp == VK_RIGHT) && stage_ == Stage::Choose && !unfinished_) {
                way_ = std::clamp(way_ + (wp == VK_RIGHT ? 1 : -1), 0, 2);
                layout();
            }
            return 0;
        case WM_TIMER:
            on_timer();
            return 0;
        case kMsgLine: {
            const std::unique_ptr<std::string> line(reinterpret_cast<std::string*>(lp));
            if (static_cast<int>(wp) == helper_number_) on_line(*line);
            return 0;
        }
        case kMsgGone:
            if (static_cast<int>(wp) == helper_number_) on_gone(static_cast<uint32_t>(lp));
            return 0;
        case kMsgPicture: {
            picture_posted_ = false;
            const RECT r = box(28, 206, 344, 198);
            InvalidateRect(hwnd, &r, FALSE);
            return 0;
        }
        case WM_DPICHANGED: {
            dpi_ = HIWORD(wp);
            const RECT& r = *reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            make_fonts();
            layout();
            return 0;
        }
        case WM_CLOSE:
            if (!may_close()) return 0;
            close_camera();
            open = false;  // the loop destroys the window, after its owner is enabled again
            return 0;
        case WM_NCDESTROY: {
            drop_fonts();
            HWND h = hwnd;
            SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            if (preview) delete this;
            return DefWindowProcW(h, msg, wp, lp);
        }
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void SessionWindow::preview_scene(const std::string& scene) {
    preview = true;
    now_.lines = 80;
    now_.recorded = line_ = 22;
    lines_.assign(80, L"The last train to the coast leaves at nine.");
    view_ = {true, true, 142, 96, 30.0, false};
    // A drawn head in front of a wall.
    picture_w_ = 640;
    picture_h_ = 360;
    for (int y = 0; y < picture_h_; ++y) {
        for (int x = 0; x < picture_w_; ++x) {
            const auto in = [&](double cx, double cy, double rx, double ry) {
                const double a = (x - cx) / rx, b = (y - cy) / ry;
                return a * a + b * b < 1;
            };
            uint32_t p = 0x00607480 + static_cast<uint32_t>(y / 12) * 0x010101;
            if (in(320, 400, 190, 110)) p = 0x00355070;
            if (in(320, 170, 82, 112)) p = 0x00D9B08C;
            if (in(288, 145, 9, 6) || in(352, 145, 9, 6)) p = 0x00303030;
            if (in(320, 225, 30, 10)) p = 0x00A04848;
            picture_.push_back(p);
        }
    }
    if (scene == "ready") {
        stage_ = Stage::Ready;
    } else if (scene == "recording") {
        stage_ = Stage::Recording;
    } else if (scene == "complete") {
        now_.recorded = 80;
        stage_ = Stage::Complete;
    } else if (scene == "tuning") {
        stage_ = Stage::Tuning;
        phase_ = "training";
        done_ = 120;
        total_ = 300;
        training_since_ms_ = GetTickCount64() - 8 * 60000;
    } else if (scene == "result") {
        stage_ = Stage::Result;
        now_.words = 150;
        now_.before = 30;
        now_.after = 15;
    }
    layout();
}

bool run(SessionWindow& w, uintptr_t instance, uintptr_t owner) {
    HWND parent = reinterpret_cast<HWND>(owner);
    if (w.create(reinterpret_cast<HINSTANCE>(instance), parent) == nullptr) {
        KD_LOG_ERROR("the fine-tuning window could not be created, err=%lu", GetLastError());
        return false;
    }
    w.begin();
    if (parent != nullptr) EnableWindow(parent, FALSE);
    ShowWindow(w.hwnd, SW_SHOW);
    SetFocus(w.hwnd);
    MSG msg;
    while (w.open) {
        const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
        if (got <= 0) {
            // The app is quitting. The next loop out has to see that too.
            if (got == 0) PostQuitMessage(static_cast<int>(msg.wParam));
            w.end();
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (parent != nullptr) EnableWindow(parent, TRUE);
    // Lines that were posted and not read yet are strings of ours.
    while (PeekMessageW(&msg, w.hwnd, kMsgLine, kMsgLine, PM_REMOVE)) delete reinterpret_cast<std::string*>(msg.lParam);
    DestroyWindow(w.hwnd);
    if (parent != nullptr) SetForegroundWindow(parent);
    return w.new_model;
}
}  // namespace

bool show_session_window(uintptr_t instance, uintptr_t owner, const std::filesystem::path& root,
                         const std::filesystem::path& scripts, const std::string& camera_id, bool dark) {
    SessionWindow w;
    w.root = root;
    w.scripts = scripts;
    w.camera_id = camera_id;
    w.dark = dark;
    return run(w, instance, owner);
}

bool show_session_window_with(uintptr_t instance, uintptr_t owner, const std::filesystem::path& root,
                              const std::filesystem::path& scripts, PictureSource play) {
    SessionWindow w;
    w.root = root;
    w.scripts = scripts;
    w.play = std::move(play);
    return run(w, instance, owner);
}

uintptr_t create_session_preview(uintptr_t instance, const std::string& scene, bool dark) {
    auto* w = new SessionWindow;
    w->dark = dark;
    if (w->create(reinterpret_cast<HINSTANCE>(instance), nullptr) == nullptr) {
        delete w;
        return 0;
    }
    w->preview_scene(scene);
    return reinterpret_cast<uintptr_t>(w->hwnd);
}

}  // namespace kd::lips
