// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#define IDD_RECORDINGS 510
#define IDC_RECORDING_TOTALS 511
#define IDC_RECORDING_LIST 512
#define IDC_RECORDING_REFRESH 513
#define IDC_RECORDING_OPEN 514
#define IDC_RECORDING_STATUS 515
#define IDC_RECORDING_VOICE 516
#define IDC_RECORDING_BACKGROUND 517
#define IDC_RECORDING_APPLY 518
#define IDC_RECORDING_PAIRS 519
#define IDC_RECORDING_LABELS 520
#define IDC_RECORDING_HEADER 521
#define IDC_PAIRS_HEADER 522
#define IDC_LABELS_HEADER 523

#ifndef RC_INVOKED
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace kd::recordings {

enum class Voice { Unlabelled, Spoken, Soft, Whispered, Silent };
enum class Background { Unlabelled, Quiet, Noisy };

struct Clip {
    std::filesystem::path folder;
    uint64_t samples = 0;
    uint64_t paired = 0;
    uint64_t bytes = 0;
    double camera_fps = 0;
    int64_t first_frame_sample = -1;
    Voice voice = Voice::Unlabelled;
    Background background = Background::Unlabelled;
};

struct Summary {
    std::vector<Clip> clips;
    size_t pairs = 0;
    uint64_t samples = 0;
    uint64_t paired = 0;
    uint64_t bytes = 0;
    bool incomplete = false;
};

// One row per session. Times are sample counts in the 16 kHz WAV.
[[nodiscard]] Summary scan(const std::filesystem::path& root);
// Creates the dialog hidden on the calling thread, also used for offscreen checks.
[[nodiscard]] uintptr_t create_window(const std::filesystem::path& root);
void show(std::filesystem::path root);

}  // namespace kd::recordings
#endif
