// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "reader.h"

#include <ATen/Parallel.h>
#include <c10/core/InferenceMode.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <thread>

namespace {

using Clock = std::chrono::steady_clock;
using lips::fs::path;

int usage(int code) {
    std::cerr << "Usage: kd_lip_reader [--personal personal.pt] MODEL CLIP.npz [CLIP.npz ...]\n"
                 "MODEL is flare-large.pt or the original FLARE Large checkpoint_last.pt.\n"
                 "Prints one transcript per clip in argument order. Timings go to stderr.\n";
    return code;
}

long long elapsed(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

}  // namespace

int wmain(int argc, wchar_t* argv[]) {
    int arg = 1;
    path personal;
    if (argc > 1 && std::wstring_view(argv[1]) == L"--help") return usage(0);
    if (argc > 2 && std::wstring_view(argv[1]) == L"--personal") {
        personal = argv[2];
        arg += 2;
    }
    if (argc - arg < 2) return usage(2);

    int clip_number = 0;
    try {
        c10::InferenceMode guard;
        at::set_num_threads(std::clamp(std::thread::hardware_concurrency() / 2, 2u, 8u));
        auto start = Clock::now();
        auto model = lips::load_model(argv[arg++], personal);
        std::cerr << "Model loaded in " << elapsed(start) << " ms\n";
        for (; arg < argc; ++arg) {
            ++clip_number;
            start = Clock::now();
            const auto clip = lips::read_clip(argv[arg]);
            std::cout << model.read(clip) << std::endl;
            if (!std::cout) throw std::runtime_error("Cannot write the transcript.");
            std::cerr << "Clip " << clip_number << ", " << clip.mouth.size(0) << " frames, "
                      << elapsed(start) << " ms\n";
        }
        return 0;
    } catch (const std::exception& e) {
        if (clip_number) std::cerr << "Clip " << clip_number << " failed. ";
        else std::cerr << "Model load failed. ";
        std::cerr << e.what() << '\n';
        return 1;
    }
}
