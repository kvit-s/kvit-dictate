// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include <windows.h>

#include "kd_test.h"
#include "settings.h"

namespace {

// Run inside the real Settings message loop on the test executable's private desktop.
// Only the caller of show_settings_dialog can save the result to disk.
HWND visible_control(HWND dlg, const wchar_t* cls, const wchar_t* caption = nullptr) {
    HWND child = nullptr;
    while ((child = FindWindowExW(dlg, child, cls, caption)) != nullptr) {
        if (IsWindowVisible(child)) return child;
    }
    KD_CHECK(child != nullptr);
    return nullptr;
}

HWND button(HWND dlg, const wchar_t* caption) {
    return visible_control(dlg, L"Button", caption);
}

void click(HWND dlg, const wchar_t* caption) {
    HWND h = button(dlg, caption);
    KD_CHECK(IsWindowEnabled(h));
    SendMessageW(h, BM_CLICK, 0, 0);
}

void CALLBACK edit_rules(HWND, UINT, UINT_PTR timer, DWORD) {
    HWND dlg = reinterpret_cast<HWND>(kd::open_settings_dialog_window());
    if (!dlg) return;
    KillTimer(nullptr, timer);
    click(dlg, L"Advanced settings \x203A");
    click(dlg, L"Rules for particular apps (2) \x203A");
    HWND list = visible_control(dlg, L"ListBox");
    HWND name = visible_control(dlg, L"Edit");
    const auto count = [list] { return SendMessageW(list, LB_GETCOUNT, 0, 0); };
    KD_CHECK_EQ(count(), 2);
    KD_CHECK_EQ(SendMessageW(button(dlg, L"Paste from the clipboard"), BM_GETCHECK, 0, 0), BST_CHECKED);
    click(dlg, L"Type using simulated keys");
    KD_CHECK(!IsWindowEnabled(button(dlg, L"Use Ctrl+Shift+V to paste in this app")));

    SetWindowTextW(name, L"*.exe");
    KD_CHECK(!IsWindowEnabled(button(dlg, L"Add")));
    SetWindowTextW(name, L"example.txt");
    KD_CHECK(!IsWindowEnabled(button(dlg, L"Add")));
    SetWindowTextW(name, L"  \"C:\\Program Files\\Demo\\Notes App.EXE\"  ");
    click(dlg, L"Add");
    KD_CHECK_EQ(count(), 3);
    KD_CHECK_EQ(SendMessageW(list, LB_GETCURSEL, 0, 0), 2);
    click(dlg, L"Use Ctrl+Shift+V to paste in this app");

    // A duplicate selects the original, keeping the method just chosen for it.
    SetWindowTextW(name, L"WRITER.exe");
    click(dlg, L"Add");
    KD_CHECK_EQ(count(), 3);
    KD_CHECK_EQ(SendMessageW(list, LB_GETCURSEL, 0, 0), 0);
    KD_CHECK_EQ(SendMessageW(button(dlg, L"Type using simulated keys"), BM_GETCHECK, 0, 0), BST_CHECKED);
    SendMessageW(list, LB_SETCURSEL, 1, 0);
    SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(list), LBN_SELCHANGE), reinterpret_cast<LPARAM>(list));
    KD_CHECK_EQ(SendMessageW(button(dlg, L"Turn off dictation in this app"), BM_GETCHECK, 0, 0), BST_CHECKED);
    click(dlg, L"Remove rule");
    click(dlg, L"\x2039 Back");
    click(dlg, L"Rules for particular apps (2) \x203A");
    KD_CHECK_EQ(count(), 2);
    click(dlg, L"OK");
    if (IsWindow(dlg)) PostMessageW(dlg, WM_CLOSE, 0, 0);
}

void CALLBACK cancel_rules(HWND, UINT, UINT_PTR timer, DWORD) {
    HWND dlg = reinterpret_cast<HWND>(kd::open_settings_dialog_window());
    if (!dlg) return;
    KillTimer(nullptr, timer);
    click(dlg, L"Advanced settings \x203A");
    click(dlg, L"Rules for particular apps (1) \x203A");
    HWND shift = button(dlg, L"Use Ctrl+Shift+V to paste in this app");
    KD_CHECK(!IsWindowEnabled(shift));
    KD_CHECK_EQ(SendMessageW(shift, BM_GETCHECK, 0, 0), BST_CHECKED);
    click(dlg, L"Remove rule");
    KD_CHECK(!IsWindowEnabled(button(dlg, L"Remove rule")));
    KD_CHECK(!IsWindowEnabled(button(dlg, L"Type using simulated keys")));
    click(dlg, L"\x2039 Back");
    click(dlg, L"Rules for particular apps (0) \x203A");
    SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
}

void CALLBACK pick_window(HWND, UINT, UINT_PTR timer, DWORD) {
    HWND dlg = reinterpret_cast<HWND>(kd::open_settings_dialog_window());
    if (!dlg) return;
    KillTimer(nullptr, timer);
    click(dlg, L"Advanced settings \x203A");
    click(dlg, L"Rules for particular apps (0) \x203A");
    HWND list = visible_control(dlg, L"ListBox");
    HWND picker = visible_control(dlg, L"ComboBox");
    SetFocus(picker);
    const auto choose = [picker](WPARAM key) {
        SendMessageW(picker, CB_SHOWDROPDOWN, TRUE, 0);
        const auto index = SendMessageW(picker, CB_FINDSTRING, static_cast<WPARAM>(-1),
                                       reinterpret_cast<LPARAM>(L"kd_testtarget.exe"));
        KD_CHECK(index > 0);
        if (index > 0) {
            const auto length = SendMessageW(picker, CB_GETLBTEXTLEN, index, 0);
            std::wstring label(static_cast<size_t>(length + 1), L'\0');
            SendMessageW(picker, CB_GETLBTEXT, index, reinterpret_cast<LPARAM>(label.data()));
            KD_CHECK(label.find(L"calibration target") != std::wstring::npos);
            SendMessageW(picker, CB_SETCURSEL, index, 0);
        }
        SendMessageW(picker, WM_KEYDOWN, key, 1);
        KD_CHECK_EQ(SendMessageW(picker, CB_GETCOUNT, 0, 0), 1);
    };
    choose(VK_ESCAPE);
    KD_CHECK_EQ(SendMessageW(list, LB_GETCOUNT, 0, 0), 0);
    choose(VK_RETURN);
    KD_CHECK_EQ(SendMessageW(list, LB_GETCOUNT, 0, 0), 1);
    click(dlg, L"Type using simulated keys");
    SetFocus(picker);
    choose(VK_RETURN);
    KD_CHECK_EQ(SendMessageW(list, LB_GETCOUNT, 0, 0), 1);
    click(dlg, L"OK");
    if (IsWindow(dlg)) PostMessageW(dlg, WM_CLOSE, 0, 0);
}

bool run_dialog(kd::Settings& s, TIMERPROC action) {
    s.server.url = "https://speech.example.org";
    const auto timer = SetTimer(nullptr, 0, 20, action);
    KD_REQUIRE(timer != 0);
    const bool accepted = kd::show_settings_dialog(
        reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)), 0, s, kd::ModelManifest{});
    KillTimer(nullptr, timer);
    return accepted;
}
}  // namespace

KD_TEST(settings, app_rules_edit_add_remove_and_round_trip) {
    kd::Settings s;
    s.app_policies.push_back({"writer.exe", kd::InjectMethod::Clipboard, true, true, "saved note"});
    s.app_policies.push_back({"other.exe", kd::InjectMethod::SendInput, false, false, ""});
    KD_REQUIRE(run_dialog(s, edit_rules));
    const auto saved = kd::parse_settings(kd::serialize_settings(s));
    KD_REQUIRE(saved);
    KD_REQUIRE_EQ(saved->app_policies.size(), 2u);
    const auto& first = saved->app_policies[0];
    KD_CHECK_EQ(first.process_name, "writer.exe");
    KD_CHECK(first.supported && first.method == kd::InjectMethod::SendInput);
    KD_CHECK(first.use_ctrl_shift_v);
    KD_CHECK_EQ(first.note, "saved note");
    const auto& added = saved->app_policies[1];
    KD_CHECK_EQ(added.process_name, "notes app.exe");
    KD_CHECK(added.supported && added.method == kd::InjectMethod::Clipboard);
    KD_CHECK(added.use_ctrl_shift_v);
    KD_CHECK(!saved->paste_ctrl_shift_v_default);
}

KD_TEST(settings, app_rules_cancel_keeps_the_original_list) {
    kd::Settings s;
    s.paste_ctrl_shift_v_default = true;
    s.app_policies.push_back({"editor.exe", kd::InjectMethod::Clipboard, false, true, ""});
    KD_CHECK(!run_dialog(s, cancel_rules));
    KD_REQUIRE_EQ(s.app_policies.size(), 1u);
    KD_CHECK_EQ(s.app_policies.front().process_name, "editor.exe");
    KD_CHECK(!s.app_policies.front().use_ctrl_shift_v);
}

KD_TEST(settings, app_rules_pick_a_window_by_title_and_keep_only_the_filename) {
    // Put the test app on the test runner's own desktop, never on the user's.
    wchar_t desktop[128]{};
    DWORD bytes = 0;
    const auto image = kd::executable_directory() / L"kd_testtarget.exe";
    if (!std::filesystem::exists(image) ||
        !GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
                                   desktop, sizeof(desktop), &bytes) ||
        std::wstring_view(desktop) != L"kvit-dictate-" + std::to_wstring(GetCurrentProcessId())) {
        KD_INFO("skipped: the window picker needs kd_testtarget.exe and a private desktop");
        KD_CHECK(true);
        return;
    }
    STARTUPINFOW startup{sizeof(startup)};
    startup.lpDesktop = desktop;
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_SHOWNOACTIVATE;
    PROCESS_INFORMATION child{};
    KD_REQUIRE(CreateProcessW(image.c_str(), nullptr, nullptr, nullptr, FALSE, 0, nullptr,
                              nullptr, &startup, &child));
    KD_CHECK_EQ(WaitForInputIdle(child.hProcess, 5000), 0u);
    kd::Settings s;
    const bool accepted = run_dialog(s, pick_window);
    PostThreadMessageW(child.dwThreadId, WM_QUIT, 0, 0);
    if (WaitForSingleObject(child.hProcess, 3000) == WAIT_TIMEOUT) TerminateProcess(child.hProcess, 1);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    KD_REQUIRE(accepted);
    KD_REQUIRE_EQ(s.app_policies.size(), 1u);
    KD_CHECK_EQ(s.app_policies.front().process_name, "kd_testtarget.exe");
    KD_CHECK(s.app_policies.front().method == kd::InjectMethod::SendInput);
    KD_CHECK(kd::serialize_settings(s).find("calibration target") == std::string::npos);
}
