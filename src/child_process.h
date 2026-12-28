// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
// A helper process without a window, with pipes on all three of its handles.
//
// Lip reading runs three kinds: Windows' own tar.exe to unpack what was downloaded, the Python
// runtime once to convert the model, and the same runtime for as long as lip reading is on.
// kvit-asrd has its own launcher (translator.h), because it talks over a socket.
//
// The process dies with this one. It is in a job object that ends it when the handle closes, and
// that happens however this process ends.

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "util/result.h"

namespace kd {

class ChildProcess {
public:
    struct Options {
        std::filesystem::path image;  // absolute, and the only thing that decides what runs
        std::vector<std::wstring> args;
        std::filesystem::path directory;
        std::vector<std::pair<std::wstring, std::wstring>> environment;  // added to this process's own
        std::string log_name;  // what its stderr lines are logged under
        // One line of its stdout, without the line break. Called on a thread of its own.
        std::function<void(std::string_view)> on_line;
        // After the last line, on the same thread. Not called when kill() ended it.
        std::function<void(uint32_t exit_code)> on_exit;
        // Windows slows a process without a window down after a few seconds. Not one with this set.
        bool full_speed = false;
    };

    ChildProcess();
    ~ChildProcess();  // kill()
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    Status start(Options options);

    // Blocks while the pipe is full. False once the process is gone.
    bool write(const void* data, size_t size);
    void close_input();

    // Ends it at once and waits until both of its reader threads have returned.
    // Must not be called from on_line or on_exit.
    void kill();

    // True when it has exited by itself, with its exit code.
    bool wait(uint32_t milliseconds, uint32_t& exit_code);

    [[nodiscard]] bool running() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace kd
