// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <string>

namespace kd::tools {

// Moves the calling thread to a desktop of its own, which nobody sees.
//
// A program that opens a window can take the foreground from whatever the person at the PC is
// typing or dictating into, and refusing the activation is no better: Windows then reports no
// foreground window at all until the program exits. A window on another desktop does neither.
//
// Call it first in main(): Windows refuses once the thread has a window or a hook. On failure the
// thread stays where it was. The desktop goes away with the process.
inline bool use_private_desktop() {
    const std::wstring name = L"kvit-dictate-" + std::to_wstring(GetCurrentProcessId());
    HDESK desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (desktop == nullptr) return false;
    if (SetThreadDesktop(desktop)) return true;
    CloseDesktop(desktop);
    return false;
}

}  // namespace kd::tools
