// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "recordings.h"

#include <windows.h>
#include <objbase.h>
#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <format>
#include <fstream>
#include <string_view>
#include <thread>
#include <type_traits>

#include "history.h"
#include "util/json.h"
#include "util/utf8.h"
#include "util/wav.h"

namespace kd::recordings {
namespace {
namespace fs = std::filesystem;
constexpr uint64_t rate = 16'000;

struct Label {
    const char* value;
    const wchar_t* caption;
};
constexpr std::array voices{
    Label{"", L"Unlabelled"}, Label{"spoken", L"Normal speech"}, Label{"soft", L"Soft voice"},
    Label{"whispered", L"Whispered"}, Label{"silent", L"Silent"}};
constexpr std::array backgrounds{
    Label{"", L"Unlabelled"}, Label{"quiet", L"Quiet"}, Label{"noisy", L"Noisy"}};

bool read_label(const json::Value& object, const char* key, const auto& choices, auto& result) {
    const auto* field = object.find(key);
    if (!field) return true;
    if (!field->is_string()) return false;
    for (size_t i = 0; i < choices.size(); ++i) {
        if (choices[i].value == field->as_string()) {
            result = static_cast<std::remove_reference_t<decltype(result)>>(i);
            return true;
        }
    }
    return false;
}

bool load_labels(Clip& clip, json::Value& data) {
    data = json::Value::object();
    clip.voice = Voice::Unlabelled;
    clip.background = Background::Unlabelled;
    const auto path = clip.folder / "labels.json";
    std::error_code ec;
    if (!fs::exists(path, ec)) return !ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size > 65536) return false;
    std::ifstream file(path, std::ios::binary);
    std::string text(static_cast<size_t>(size), '\0');
    if (!file.read(text.data(), static_cast<std::streamsize>(size))) return false;
    json::Error error;
    return json::parse_object(text, data, error) &&
           read_label(data, "voice", voices, clip.voice) &&
           read_label(data, "background", backgrounds, clip.background);
}

// Combo item zero preserves that field for every selected row. Read each
// file again before writing so batch changes keep existing labels intact.
bool apply_labels(Clip& clip, size_t voice, size_t background) {
    if (voice > voices.size() || background > backgrounds.size()) return false;
    Clip next = clip;
    json::Value data;
    if (!load_labels(next, data)) return false;
    if (voice) next.voice = static_cast<Voice>(voice - 1);
    if (background) next.background = static_cast<Background>(background - 1);
    data.set("voice", json::Value::string(voices[static_cast<size_t>(next.voice)].value));
    data.set("background", json::Value::string(backgrounds[static_cast<size_t>(next.background)].value));
    const auto path = clip.folder / "labels.json";
    const auto temp = clip.folder / ("labels-" + std::to_string(GetCurrentProcessId()) + ".tmp");
    std::error_code ec;
    if (!fs::is_regular_file(clip.folder / "events.jsonl", ec) ||
        !fs::is_regular_file(clip.folder / "audio.wav", ec) ||
        (GetFileAttributesW(clip.folder.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    const auto bytes = json::serialize(data) + "\n";
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    const bool ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr)
                    && wrote == bytes.size();
    CloseHandle(file);
    if (!ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp.c_str());
        return false;
    }
    clip = std::move(next);
    return true;
}

bool video_name(std::wstring_view name) {
    if (name == L"video.mp4") return true;
    if (!name.starts_with(L"video-") || !name.ends_with(L".mp4") || name.size() <= 10) return false;
    return name.substr(6, name.size() - 10).find_first_not_of(L"0123456789") == name.npos;
}

// Camera timestamps are recorded before encoding. A nominal 30 fps MP4 can
// contain only 15 new images per second. Never count its repeated pictures.
struct CameraTiming {
    uint64_t intervals = 0;
    uint64_t ticks = 0;
};

void measure_part(fs::path video, Clip& clip, CameraTiming& timing) {
    const bool first_part = video.filename() == "video.mp4";
    std::ifstream input(video.replace_extension(".csv"));
    char row[160]{};
    if (!input.getline(row, sizeof(row)) ||
        std::string_view(row) != "frame,video_100ns,audio_sample,clock") return;
    uint64_t previous = clip.samples;
    uint64_t last_tick = 0;
    bool have_time = false;
    while (input.getline(row, sizeof(row))) {
        std::string_view line(row);
        const size_t a = line.find(',');
        const size_t b = line.find(',', a + 1);
        const size_t c = line.find(',', b + 1);
        uint64_t pos = 0;
        if (a == line.npos || b == line.npos || c == line.npos ||
            (line.substr(c + 1) != "device" && line.substr(c + 1) != "estimated")) {
            previous = clip.samples;
            have_time = false;
            continue;
        }
        uint64_t tick = 0;
        const auto time = std::from_chars(row + a + 1, row + b, tick);
        if (time.ec != std::errc{} || time.ptr != row + b) {
            previous = clip.samples;
            have_time = false;
            continue;
        }
        if (have_time && tick > last_tick) {
            ++timing.intervals;
            timing.ticks += tick - last_tick;
        }
        last_tick = tick;
        have_time = true;
        const auto parsed = std::from_chars(row + b + 1, row + c, pos);
        if (parsed.ec != std::errc{} || parsed.ptr != row + c || pos >= clip.samples) {
            previous = clip.samples;
            continue;
        }
        if (first_part && !tick && line.substr(0, a) == "0")
            clip.first_frame_sample = static_cast<int64_t>(pos);
        // Exclude long stalls from paired time, but include them in measured fps.
        if (pos > previous && pos - previous <= rate / 4) clip.paired += pos - previous;
        previous = pos;
    }
}

void add_session(Summary& summary, const fs::path& dir) {
    std::error_code ec;
    if (!fs::is_regular_file(dir / "events.jsonl", ec)) return;
    Clip clip;
    clip.folder = dir;
    std::vector<fs::path> videos;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const auto size = it->file_size(ec);
        if (ec) { summary.incomplete = true; continue; }
        clip.bytes += size;
        const auto name = it->path().filename().wstring();
        if (name == L"audio.wav" && size > wav::kHeaderBytes)
            clip.samples = (size - wav::kHeaderBytes) / sizeof(int16_t);
        if (size > 0 && video_name(name)) videos.push_back(it->path());
    }
    if (ec) summary.incomplete = true;
    summary.bytes += clip.bytes;
    if (!clip.samples) return;
    json::Value data;
    if (!load_labels(clip, data)) summary.incomplete = true;
    CameraTiming timing;
    for (const auto& path : videos) measure_part(path, clip, timing);
    if (timing.ticks) clip.camera_fps = timing.intervals * 10'000'000.0 / timing.ticks;
    clip.paired = std::min(clip.samples, clip.paired);
    summary.samples += clip.samples;
    summary.paired += clip.paired;
    if (clip.paired) ++summary.pairs;
    summary.clips.push_back(std::move(clip));
}

std::wstring size_text(uint64_t bytes) {
    if (bytes >= 1'000'000'000) return std::format(L"{:.2f} GB", bytes / 1e9);
    if (bytes >= 1'000'000) return std::format(L"{:.1f} MB", bytes / 1e6);
    return std::format(L"{} KB", (bytes + 999) / 1000);
}

std::wstring duration(uint64_t samples) {
    if (!samples) return L"—";
    const auto seconds = (samples + rate / 2) / rate;
    if (seconds < 60) return std::format(L"{:.1f} s", samples / 16000.0);
    return std::format(L"{} min {:02} s", seconds / 60, seconds % 60);
}

struct Dialog {
    fs::path root;
    Summary summary;
    HFONT heading = nullptr;
    ~Dialog() { if (heading) DeleteObject(heading); }

    void headings(HWND dlg) {
        LOGFONTW font{};
        const auto base = reinterpret_cast<HFONT>(SendMessageW(dlg, WM_GETFONT, 0, 0));
        if (!GetObjectW(base, sizeof(font), &font)) return;
        font.lfWeight = FW_SEMIBOLD;
        heading = CreateFontIndirectW(&font);
        if (!heading) return;
        for (int id : {IDC_RECORDING_HEADER, IDC_PAIRS_HEADER, IDC_LABELS_HEADER})
            SendDlgItemMessageW(dlg, id, WM_SETFONT, reinterpret_cast<WPARAM>(heading), TRUE);
    }

    void update_totals(HWND dlg) const {
        size_t whispers = 0, noisy = 0, both = 0;
        for (const auto& clip : summary.clips) {
            if (clip.voice == Voice::Whispered) ++whispers;
            if (clip.background == Background::Noisy) ++noisy;
            if (clip.voice == Voice::Whispered && clip.background == Background::Noisy) ++both;
        }
        const auto totals = std::format(L"{} total  ·  {} on disk\r\n{} of audio",
            summary.clips.size(), size_text(summary.bytes),
            summary.samples ? duration(summary.samples) : L"0 s");
        const auto pairs = std::format(L"{} paired  ·  {} unpaired\r\n{} of paired time",
            summary.pairs, summary.clips.size() - summary.pairs,
            summary.paired ? duration(summary.paired) : L"0 s");
        const auto labels = std::format(L"{} whispered  ·  {} noisy\r\n{} whispered in noise",
                                         whispers, noisy, both);
        SetDlgItemTextW(dlg, IDC_RECORDING_TOTALS, totals.c_str());
        SetDlgItemTextW(dlg, IDC_RECORDING_PAIRS, pairs.c_str());
        SetDlgItemTextW(dlg, IDC_RECORDING_LABELS, labels.c_str());
    }

    static void set_row_labels(HWND list, int i, const Clip& clip) {
        const auto speech = voices[static_cast<size_t>(clip.voice)].caption;
        const auto noise = backgrounds[static_cast<size_t>(clip.background)].caption;
        ListView_SetItemText(list, i, 4, const_cast<wchar_t*>(speech));
        ListView_SetItemText(list, i, 5, const_cast<wchar_t*>(noise));
    }

    static void selection(HWND dlg, bool reset) {
        if (reset) {
            for (int id : {IDC_RECORDING_VOICE, IDC_RECORDING_BACKGROUND})
                SendDlgItemMessageW(dlg, id, CB_SETCURSEL, 0, 0);
        }
        const auto count = ListView_GetSelectedCount(GetDlgItem(dlg, IDC_RECORDING_LIST));
        const bool changed = SendDlgItemMessageW(dlg, IDC_RECORDING_VOICE, CB_GETCURSEL, 0, 0) > 0 ||
            SendDlgItemMessageW(dlg, IDC_RECORDING_BACKGROUND, CB_GETCURSEL, 0, 0) > 0;
        EnableWindow(GetDlgItem(dlg, IDC_RECORDING_OPEN), count == 1);
        EnableWindow(GetDlgItem(dlg, IDC_RECORDING_APPLY), count > 0 && changed);
        const auto caption = count ? std::format(L"Apply to {} selected", count) : L"Apply to selection";
        SetDlgItemTextW(dlg, IDC_RECORDING_APPLY, caption.c_str());
    }

    void apply(HWND dlg) {
        HWND list = GetDlgItem(dlg, IDC_RECORDING_LIST);
        const auto voice = SendDlgItemMessageW(dlg, IDC_RECORDING_VOICE, CB_GETCURSEL, 0, 0);
        const auto background = SendDlgItemMessageW(dlg, IDC_RECORDING_BACKGROUND, CB_GETCURSEL, 0, 0);
        if (voice < 0 || background < 0 || !(voice || background)) return;
        size_t saved = 0, failed = 0;
        int i = -1;
        while ((i = ListView_GetNextItem(list, i, LVNI_SELECTED)) >= 0) {
            auto& clip = summary.clips[static_cast<size_t>(i)];
            std::error_code ec;
            const auto before = fs::file_size(clip.folder / "labels.json", ec);
            const auto previous = ec ? uintmax_t{0} : before;
            if (apply_labels(clip, static_cast<size_t>(voice), static_cast<size_t>(background))) {
                set_row_labels(list, i, clip);
                const auto after = fs::file_size(clip.folder / "labels.json", ec);
                if (!ec && previous <= clip.bytes) {
                    summary.bytes = summary.bytes - previous + after;
                    clip.bytes = clip.bytes - previous + after;
                    auto size = size_text(clip.bytes);
                    ListView_SetItemText(list, i, 3, size.data());
                }
                ++saved;
            } else {
                ++failed;
            }
        }
        update_totals(dlg);
        selection(dlg, true);
        const auto note = failed
            ? std::format(L"Saved {}. Could not update {}. Refresh and check the recording folders.", saved, failed)
            : std::format(L"Saved labels for {} recording{}.", saved, saved == 1 ? L"" : L"s");
        SetDlgItemTextW(dlg, IDC_RECORDING_STATUS, note.c_str());
    }

    void refresh(HWND dlg) {
        HWND list = GetDlgItem(dlg, IDC_RECORDING_LIST);
        SetDlgItemTextW(dlg, IDC_RECORDING_STATUS, L"Reading recording folders…");
        UpdateWindow(dlg);
        summary = scan(root);
        update_totals(dlg);
        SendMessageW(list, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(list);
        int i = 0;
        for (const auto& clip : summary.clips) {
            std::wstring name = clip.folder.filename().wstring();
            const auto stamp = started_from_folder(utf8::from_utf16_or_empty(name));
            if (!stamp.empty()) {
                name = utf8::to_utf16_or_empty(stamp);
                name[10] = L' ';
            }
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = i;
            item.pszText = name.data();
            ListView_InsertItem(list, &item);
            // The ListView macro assigns a pointer before sending the message.
            auto audio = duration(clip.samples);
            auto paired = duration(clip.paired);
            auto size = size_text(clip.bytes);
            ListView_SetItemText(list, i, 1, audio.data());
            ListView_SetItemText(list, i, 2, paired.data());
            ListView_SetItemText(list, i, 3, size.data());
            set_row_labels(list, i, clip);
            auto speed = clip.camera_fps > 0 ? std::format(L"{:.1f}", clip.camera_fps) : L"—";
            auto delay = clip.first_frame_sample >= 0
                ? std::format(L"{:.2f} s", clip.first_frame_sample / 16000.0) : L"—";
            ListView_SetItemText(list, i, 6, speed.data());
            ListView_SetItemText(list, i, 7, delay.data());
            ++i;
        }
        SendMessageW(list, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(list, nullptr, TRUE);
        selection(dlg, true);
        SetDlgItemTextW(dlg, IDC_RECORDING_STATUS, summary.incomplete
            ? L"Some folders or labels could not be read. Totals may be incomplete."
            : i ? L"Select recordings to label. Use Ctrl or Shift to select more than one."
                : L"Record a dictation, then choose Refresh.");
    }
};

INT_PTR CALLBACK dialog_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    auto* view = reinterpret_cast<Dialog*>(GetWindowLongPtrW(dlg, DWLP_USER));
    HWND list = GetDlgItem(dlg, IDC_RECORDING_LIST);
    if (msg == WM_INITDIALOG) {
        view = new Dialog{*reinterpret_cast<const fs::path*>(lp), {}};
        SetWindowLongPtrW(dlg, DWLP_USER, reinterpret_cast<LONG_PTR>(view));
        view->headings(dlg);
        ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        RECT area{};
        GetClientRect(list, &area);
        int i = 0;
        for (const auto& [label, width] : {std::pair{L"Recorded", 20}, {L"Audio", 11},
                                          {L"Paired time", 12}, {L"Size", 9},
                                          {L"Voice", 12}, {L"Background", 12},
                                          {L"Camera fps", 10}, {L"Start delay", 10}}) {
            LVCOLUMNW col{};
            col.mask = LVCF_TEXT | LVCF_WIDTH;
            col.pszText = const_cast<wchar_t*>(label);
            col.cx = MulDiv(area.right, width, 100);
            ListView_InsertColumn(list, i++, &col);
        }
        auto fill = [dlg](int id, const auto& choices) {
            HWND box = GetDlgItem(dlg, id);
            SendMessageW(box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Leave unchanged"));
            for (const auto& label : choices)
                SendMessageW(box, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.caption));
        };
        fill(IDC_RECORDING_VOICE, voices);
        fill(IDC_RECORDING_BACKGROUND, backgrounds);
        view->refresh(dlg);
        return TRUE;
    }
    if (!view) return FALSE;
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(dlg, DWLP_USER, 0);
        delete view;
    } else if (msg == WM_NOTIFY && reinterpret_cast<NMHDR*>(lp)->hwndFrom == list &&
               reinterpret_cast<NMHDR*>(lp)->code == LVN_ITEMCHANGED) {
        const auto* change = reinterpret_cast<NMLISTVIEW*>(lp);
        if ((change->uOldState ^ change->uNewState) & LVIS_SELECTED)
            Dialog::selection(dlg, false);
    } else if (msg == WM_COMMAND && HIWORD(wp) == CBN_SELCHANGE) {
        Dialog::selection(dlg, false);
        return TRUE;
    } else if (msg == WM_COMMAND && LOWORD(wp) == IDC_RECORDING_APPLY) {
        view->apply(dlg);
        return TRUE;
    } else if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(wp) == IDCANCEL)) {
        DestroyWindow(dlg);
        return TRUE;
    } else if (msg == WM_COMMAND && LOWORD(wp) == IDC_RECORDING_REFRESH) {
        view->refresh(dlg);
        return TRUE;
    } else if (msg == WM_COMMAND && LOWORD(wp) == IDC_RECORDING_OPEN) {
        const int i = ListView_GetNextItem(list, -1, LVNI_SELECTED);
        if (i >= 0 && static_cast<size_t>(i) < view->summary.clips.size()) {
            const auto& folder = view->summary.clips[static_cast<size_t>(i)].folder;
            ShellExecuteW(dlg, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        return TRUE;
    }
    return FALSE;
}
}  // namespace

Summary scan(const fs::path& root) {
    Summary summary;
    std::error_code ec;
    if (!fs::exists(root, ec) && !ec) return summary;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_directory(ec) && it->path().filename() != "revisions")
            add_session(summary, it->path());
    }
    if (ec) summary.incomplete = true;
    std::sort(summary.clips.begin(), summary.clips.end(),
              [](const Clip& a, const Clip& b) { return a.folder > b.folder; });
    return summary;
}

uintptr_t create_window(const fs::path& root) {
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&controls);
    return reinterpret_cast<uintptr_t>(CreateDialogParamW(GetModuleHandleW(nullptr),
        MAKEINTRESOURCEW(IDD_RECORDINGS), nullptr, dialog_proc, reinterpret_cast<LPARAM>(&root)));
}

void show(fs::path root) {
    // Keep folder scans off the hotkey thread, including when a disk is waking up.
    static std::atomic<HWND> current{};
    if (const auto dlg = current.load()) {
        ShowWindowAsync(dlg, SW_RESTORE);
        SetForegroundWindow(dlg);
        return;
    }
    std::thread([root = std::move(root)] {
        const auto hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const auto dlg = reinterpret_cast<HWND>(create_window(root));
        HWND expected = nullptr;
        if (dlg && current.compare_exchange_strong(expected, dlg)) {
            ShowWindow(dlg, SW_SHOW);
            MSG msg{};
            while (IsWindow(dlg) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
                if (!IsDialogMessageW(dlg, &msg)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
            current = nullptr;
        } else if (dlg) {
            DestroyWindow(dlg);
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    }).detach();
}
}  // namespace kd::recordings
