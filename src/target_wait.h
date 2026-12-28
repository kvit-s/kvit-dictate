// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
//
// What to do while the window being dictated into is not in the foreground. Pure: no Windows, no
// clock of its own. src/main.cpp asks on every tick; tests/test_target_wait.cpp has the rules.
//
// Another program can take the foreground for a moment without the user doing anything: a test
// run that opens windows, an updater, a console that flashes up. Windows then reports that
// program, or no foreground window at all, and gives the foreground back when it exits. Gaps of
// 0.06 to 2.8 s were measured on 2026-12-28. Only a longer absence means the user went elsewhere.

#include <cstdint>
#include <optional>

namespace kd {

// Above the longest interruption measured, and short enough that text never turns up in a window
// the user left a while ago.
inline constexpr uint64_t kTargetAwayMs = 5000;

// How long the target has been away during a session.
class TargetAbsence {
public:
    void reset() noexcept { since_.reset(); }

    void observe(bool in_front, uint64_t now_ms) noexcept {
        if (in_front) since_.reset();
        else if (!since_) since_ = now_ms;
    }

    // Away without a break for the whole allowance.
    [[nodiscard]] bool gone(uint64_t now_ms) const noexcept {
        return since_ && now_ms >= *since_ && now_ms - *since_ >= kTargetAwayMs;
    }

private:
    std::optional<uint64_t> since_;
};

// Finished text that is waiting for its window.
class DeliveryWait {
public:
    enum class Step : uint8_t {
        Wait,
        Insert,       // the window is in front
        RaiseWindow,  // nobody has the foreground, so asking for the window takes it from nobody
        GiveUp,       // offer the text instead
    };

    struct View {
        bool window_exists = false;
        bool in_front = false;        // the same window, thread, process and field as at the start
        bool any_foreground = false;  // some window has the foreground
        bool minimized = false;
    };

    explicit DeliveryWait(uint64_t now_ms) noexcept : deadline_ms_(now_ms + kTargetAwayMs) {}

    [[nodiscard]] bool expired(uint64_t now_ms) const noexcept { return now_ms >= deadline_ms_; }

    [[nodiscard]] Step next(const View& v, uint64_t now_ms) noexcept {
        if (!v.window_exists) return Step::GiveUp;
        if (v.in_front) return Step::Insert;
        if (expired(now_ms)) return Step::GiveUp;
        if (!v.any_foreground && !v.minimized && !raised_) {
            raised_ = true;
            return Step::RaiseWindow;
        }
        return Step::Wait;
    }

private:
    uint64_t deadline_ms_;
    bool raised_ = false;
};

}  // namespace kd
