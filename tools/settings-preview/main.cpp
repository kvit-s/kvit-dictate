// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// kd_settings_preview — a picture of the Settings window, from a settings file you name.
//
//     kd_settings_preview --settings C:\temp\try.json --page main|advanced --out shot.png
//     kd_settings_preview --recordings FIXTURE_FOLDER --out shot.png
//
// Opens the real dialog (show_settings_dialog) on the file given, never on the user's own
// %LOCALAPPDATA%\kvit-dictate\settings.json, and writes nothing back: the file is only read, and
// the window is closed with Cancel's message once the picture is taken. The colour scheme is the
// file's `overlay.theme`, which is the one the window paints itself in.
//
// For documentation and review, so a change to the window can be seen without installing it over
// a working copy. Two things it does so as not to get in the way of whoever is at the PC:
//
//   * the window is never activated (a CBT hook refuses it), so it cannot take the focus;
//   * it is placed beyond the left edge of the desktop, where PrintWindow can still render it
//     (PW_RENDERFULLCONTENT asks DWM, which keeps the surface of a window that is off screen).
//
// The title bar is therefore drawn inactive. Everything else is what the user would see.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <commctrl.h>
#include <objbase.h>
#include <wincodec.h>

#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <string>

#include "settings.h"
#include "recordings.h"

// Common controls 6, as kvit-dictate.exe gets from its manifest: without it every control is
// drawn in the Windows 2000 style and the picture shows a window nobody will ever see.
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

constexpr wchar_t kDialogClass[] = L"kvit-dictate.settings";
constexpr UINT kTickMs = 400;

bool g_advanced = false;
std::wstring g_out;
int g_tick = 0;
bool g_saved = false;
HHOOK g_hook = nullptr;
UINT_PTR g_timer = 0;

bool is_dialog(HWND h) {
    wchar_t cls[64]{};
    return GetClassNameW(h, cls, ARRAYSIZE(cls)) > 0 && wcscmp(cls, kDialogClass) == 0;
}

// Off the left edge of the whole desktop, whatever the dialog's own code asks for.
LRESULT CALLBACK offscreen_subclass(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_WINDOWPOSCHANGING) {
        auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        if ((pos->flags & SWP_NOMOVE) == 0) {
            pos->x = GetSystemMetrics(SM_XVIRTUALSCREEN) - 4000;
            pos->y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        }
        pos->flags |= SWP_NOACTIVATE;
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(h, offscreen_subclass, id);
    }
    return DefSubclassProc(h, msg, wp, lp);
}

LRESULT CALLBACK cbt_hook(int code, WPARAM wp, LPARAM lp) {
    if (code == HCBT_CREATEWND && is_dialog(reinterpret_cast<HWND>(wp))) {
        SetWindowSubclass(reinterpret_cast<HWND>(wp), offscreen_subclass, 1, 0);
    }
    if (code == HCBT_ACTIVATE && is_dialog(reinterpret_cast<HWND>(wp))) return 1;  // refused
    return CallNextHookEx(g_hook, code, wp, lp);
}

BOOL CALLBACK find_advanced(HWND child, LPARAM out) {
    wchar_t text[64]{};
    GetWindowTextW(child, text, ARRAYSIZE(text));
    if (wcsncmp(text, L"Advanced settings", 17) == 0) {
        *reinterpret_cast<HWND*>(out) = child;
        return FALSE;
    }
    return TRUE;
}

bool save_png(HWND dlg, const std::wstring& path) {
    RECT rc{};
    GetWindowRect(dlg, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    const BOOL printed = PrintWindow(dlg, mem, PW_RENDERFULLCONTENT);
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    if (!printed) {
        DeleteObject(bmp);
        std::fwprintf(stderr, L"PrintWindow failed (%lu)\n", GetLastError());
        return false;
    }

    bool ok = false;
    IWICImagingFactory* factory = nullptr;
    IWICBitmap* source = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->CreateBitmapFromHBITMAP(bmp, nullptr, WICBitmapIgnoreAlpha, &source)) &&
        SUCCEEDED(factory->CreateStream(&stream)) &&
        SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
        SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) &&
        SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->WriteSource(source, nullptr)) &&
        SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit())) {
        ok = true;
    }
    if (frame) frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    if (source) source->Release();
    if (factory) factory->Release();
    DeleteObject(bmp);
    if (!ok) std::fwprintf(stderr, L"could not write %ls\n", path.c_str());
    return ok;
}

// Runs inside the dialog's own message loop: a thread timer is dispatched by any loop on the
// thread, and show_settings_dialog's is the one running.
void CALLBACK on_tick(HWND, UINT, UINT_PTR, DWORD) {
    HWND dlg = reinterpret_cast<HWND>(kd::open_settings_dialog_window());
    if (dlg == nullptr) return;
    ++g_tick;
    if (g_tick == 1 && g_advanced) {
        HWND button = nullptr;
        EnumChildWindows(dlg, find_advanced, reinterpret_cast<LPARAM>(&button));
        if (button != nullptr) {
            SendMessageW(dlg, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(button), BN_CLICKED),
                         reinterpret_cast<LPARAM>(button));
        } else {
            std::fwprintf(stderr, L"no \"Advanced settings\" button found\n");
        }
        return;
    }
    if (g_tick >= 3) {
        RedrawWindow(dlg, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        g_saved = save_png(dlg, g_out);
        KillTimer(nullptr, g_timer);
        PostMessageW(dlg, WM_CLOSE, 0, 0);  // Cancel: nothing is written anywhere
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring settings_path;
    std::wstring recordings;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::wstring key = argv[i];
        if (key == L"--settings") settings_path = argv[i + 1];
        else if (key == L"--recordings") recordings = argv[i + 1];
        else if (key == L"--out") g_out = argv[i + 1];
        else if (key == L"--page") g_advanced = std::wstring(argv[i + 1]) == L"advanced";
    }
    if (!recordings.empty() && !g_out.empty()) {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const auto dlg = reinterpret_cast<HWND>(kd::recordings::create_window(recordings));
        if (!dlg) return 1;
        SetWindowPos(dlg, nullptr, GetSystemMetrics(SM_XVIRTUALSCREEN) - 4000, 0, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
        RedrawWindow(dlg, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        const bool saved = save_png(dlg, g_out);
        DestroyWindow(dlg);
        CoUninitialize();
        return saved ? 0 : 1;
    }
    if (settings_path.empty() || g_out.empty()) {
        std::fwprintf(stderr,
                      L"usage: kd_settings_preview --settings FILE --out FILE.png "
                      L"[--page main|advanced]\n");
        return 2;
    }
    // The user's own file is never the one opened: this tool is for pictures, and a picture of
    // somebody's real settings shows their server address.
    std::error_code ec;
    if (std::filesystem::equivalent(settings_path, kd::default_settings_path(), ec)) {
        std::fwprintf(stderr, L"refusing to open the live settings file; copy it first\n");
        return 2;
    }
    if (!std::filesystem::exists(settings_path, ec)) {
        std::fwprintf(stderr, L"%ls does not exist\n", settings_path.c_str());
        return 2;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    kd::Result<kd::Settings> loaded = kd::load_settings(settings_path);
    if (!loaded) {
        std::fprintf(stderr, "%s\n", loaded.status().message().c_str());
        return 1;
    }
    kd::Settings s = std::move(*loaded);
    s.normalise();
    const kd::ModelManifest manifest;

    g_hook = SetWindowsHookExW(WH_CBT, cbt_hook, nullptr, GetCurrentThreadId());
    // A thread timer: the id passed is ignored and the one returned is the one to kill.
    g_timer = SetTimer(nullptr, 0, kTickMs, on_tick);
    kd::show_settings_dialog(reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)), 0, s,
                             manifest);
    if (g_hook) UnhookWindowsHookEx(g_hook);
    CoUninitialize();

    if (!g_saved) return 1;
    std::wprintf(L"%ls\n", g_out.c_str());
    return 0;
}
