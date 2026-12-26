// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include <windows.h>
#include <commctrl.h>

#include <fstream>

#include "kd_test.h"
#include "recordings.h"
#include "util/wav.h"

namespace {
namespace fs = std::filesystem;
struct Store {
    fs::path root = fs::temp_directory_path() /
        ("kd-recordings-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    Store() { KD_REQUIRE(fs::create_directory(root)); }
    ~Store() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    fs::path session(const char* name) {
        const auto dir = root / name;
        KD_REQUIRE(fs::create_directory(dir));
        std::ofstream(dir / "events.jsonl") << "{}";
        const auto header = kd::wav::header(16000, 1, 32000);
        std::ofstream wav(dir / "audio.wav", std::ios::binary);
        wav.write(reinterpret_cast<const char*>(header.data()), header.size());
        wav << std::string(32000, '\0');
        return dir;
    }
};
constexpr char columns[] = "frame,video_100ns,audio_sample,clock\n";
}

KD_TEST(corpus, summary_counts_sessions_overlapping_time_and_disk_use) {
    Store store;
    KD_CHECK(kd::recordings::scan(store.root).clips.empty());
    store.session("revisions");
    store.session("20260601-100000-s1");
    const auto dir = store.session("20260602-130000-s2");
    std::ofstream(dir / "video.mp4") << "video";
    std::ofstream(dir / "video.csv") << columns
        << "0,0,-1,estimated\n1,400000,3200,device\n2,800000,3840,estimated\n"
        << "3,4800000,10240,device\n4,5200000,10880,device\n";
    std::ofstream(dir / "video-2.mp4") << "resumed";
    std::ofstream(dir / "video-2.csv") << columns
        << "0,0,15000,estimated\n1,400000,15640,estimated\n2,800000,16280,device\n";
    std::ofstream(dir / "video-3.csv") << columns << "0,0,0,device\n1,400000,640,device\n";
    std::ofstream(dir / "video-4.mp4") << "no timing";
    auto s = kd::recordings::scan(store.root);
    KD_REQUIRE_EQ(s.clips.size(), size_t{2});
    KD_CHECK(s.clips.front().folder == dir);
    KD_CHECK_EQ(s.samples, uint64_t{32000});
    KD_CHECK_EQ(s.pairs, size_t{1});
    KD_CHECK_EQ(s.paired, uint64_t{1920});
    // Six intervals in 0.60 seconds across two independent video parts.
    KD_CHECK_EQ(s.clips[0].camera_fps, 10.0);
    KD_CHECK_EQ(s.clips[0].first_frame_sample, int64_t{-1});
    uint64_t bytes = 32046;
    for (const auto& f : fs::directory_iterator(dir)) bytes += f.file_size();
    KD_CHECK_EQ(s.bytes, bytes);
    KD_CHECK(!s.incomplete);
}

KD_TEST(corpus, recording_window_shows_fresh_counts_and_folder_selection) {
    Store store;
    HWND dlg = reinterpret_cast<HWND>(kd::recordings::create_window(store.root));
    KD_REQUIRE(dlg != nullptr);
    HWND list = GetDlgItem(dlg, IDC_RECORDING_LIST);
    KD_CHECK_EQ(ListView_GetItemCount(list), 0);
    const auto dir = store.session("20260602-123400-s1");
    std::ofstream(dir / "video.mp4") << "video";
    std::ofstream(dir / "video.csv") << columns
        << "0,0,3200,device\n1,640000,4224,device\n2,1280000,5248,device\n"
        << "3,1920000,6272,device\n4,2720000,7552,device\n";
    SendMessageW(dlg, WM_COMMAND, IDC_RECORDING_REFRESH, 0);
    KD_CHECK_EQ(ListView_GetItemCount(list), 1);
    KD_CHECK(!IsWindowEnabled(GetDlgItem(dlg, IDC_RECORDING_OPEN)));
    ListView_SetItemState(list, 0, LVIS_SELECTED, LVIS_SELECTED);
    KD_CHECK(IsWindowEnabled(GetDlgItem(dlg, IDC_RECORDING_OPEN)));
    wchar_t cell[128]{};
    ListView_GetItemText(list, 0, 0, cell, 128);
    KD_CHECK(std::wstring_view(cell) == L"2026-06-02 12:34:00");
    ListView_GetItemText(list, 0, 1, cell, 128);
    KD_CHECK(std::wstring_view(cell) == L"1.0 s");
    ListView_GetItemText(list, 0, 6, cell, 128);
    KD_CHECK(std::wstring_view(cell) == L"14.7");
    ListView_GetItemText(list, 0, 7, cell, 128);
    KD_CHECK(std::wstring_view(cell) == L"0.20 s");
    DestroyWindow(dlg);
}

KD_TEST(corpus, whisper_labels_survive_refresh_and_apply_only_to_selected_rows) {
    using namespace kd::recordings;
    Store store;
    const auto older = store.session("20260602-130000-s1");
    const auto newer = store.session("20260602-130100-s2");
    std::ofstream(older / "labels.json") << R"({"background":"quiet","extra":7})";
    HWND dlg = reinterpret_cast<HWND>(create_window(store.root));
    KD_REQUIRE(dlg != nullptr);
    HWND list = GetDlgItem(dlg, IDC_RECORDING_LIST);
    HWND apply = GetDlgItem(dlg, IDC_RECORDING_APPLY);
    auto choose = [&](int id, const wchar_t* label) {
        const auto index = SendDlgItemMessageW(dlg, id, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
                                               reinterpret_cast<LPARAM>(label));
        KD_REQUIRE(index > 0);
        SendDlgItemMessageW(dlg, id, CB_SETCURSEL, static_cast<WPARAM>(index), 0);
        SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(id, CBN_SELCHANGE), 0);
    };
    ListView_SetItemState(list, -1, LVIS_SELECTED, LVIS_SELECTED);
    KD_CHECK(!IsWindowEnabled(apply));
    KD_CHECK(!IsWindowEnabled(GetDlgItem(dlg, IDC_RECORDING_OPEN)));
    choose(IDC_RECORDING_VOICE, L"Whispered");
    KD_CHECK(IsWindowEnabled(apply));
    SendMessageW(apply, BM_CLICK, 0, 0);
    KD_CHECK(!IsWindowEnabled(apply));
    ListView_SetItemState(list, 1, 0, LVIS_SELECTED);
    choose(IDC_RECORDING_BACKGROUND, L"Noisy");
    SendMessageW(apply, BM_CLICK, 0, 0);
    SendMessageW(dlg, WM_COMMAND, IDC_RECORDING_REFRESH, 0);
    const auto summary = scan(store.root);
    KD_REQUIRE_EQ(summary.clips.size(), size_t{2});
    KD_CHECK(summary.clips[0].background == Background::Noisy);
    KD_CHECK(summary.clips[1].background == Background::Quiet);
    KD_CHECK(summary.clips[0].voice == Voice::Whispered);
    KD_CHECK(summary.clips[1].voice == Voice::Whispered);
    wchar_t totals[300]{};
    GetDlgItemTextW(dlg, IDC_RECORDING_LABELS, totals, 300);
    KD_CHECK(std::wstring_view(totals).find(L"1 whispered in noise") != std::wstring_view::npos);
    std::string text;
    std::getline(std::ifstream(older / "labels.json"), text);
    KD_CHECK(text.find("\"extra\":7") != std::string::npos);
    ListView_SetItemState(list, 0, LVIS_SELECTED, LVIS_SELECTED);
    choose(IDC_RECORDING_VOICE, L"Unlabelled");
    SendMessageW(apply, BM_CLICK, 0, 0);
    KD_CHECK(scan(store.root).clips[0].voice == Voice::Unlabelled);
    // Never overwrite a broken label file or recreate a pruned folder.
    std::ofstream(newer / "labels.json") << "{broken";
    fs::remove_all(older);
    ListView_SetItemState(list, -1, LVIS_SELECTED, LVIS_SELECTED);
    choose(IDC_RECORDING_BACKGROUND, L"Quiet");
    SendMessageW(apply, BM_CLICK, 0, 0);
    KD_CHECK(!fs::exists(older));
    std::getline(std::ifstream(newer / "labels.json"), text);
    KD_CHECK_EQ(text, std::string("{broken"));
    KD_CHECK(scan(store.root).incomplete);
    DestroyWindow(dlg);
}
