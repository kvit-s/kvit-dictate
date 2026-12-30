// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "training.h"
#include "files.h"

#include <ATen/ATen.h>
#include <torch/nn/utils/clip_grad.h>
#include <torch/optim/adamw.h>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <random>

namespace lips {
namespace {

// Keep the timing, brightness and mirror changes identical for both views.
Clip augment(const Clip& clip, std::mt19937& rng) {
    auto pick = [&](int n) { return std::uniform_int_distribution<int>(0, n)(rng); };
    double gain = std::uniform_real_distribution<double>(0.85, 1.15)(rng);
    double offset = std::uniform_real_distribution<double>(-12, 12)(rng);
    bool mirror = pick(1) != 0;
    int frames = static_cast<int>(clip.mouth.size(0));
    std::pair<int, int> masks[2];
    for (auto& [start, count] : masks) {
        count = pick(std::max(1, int(0.08 * frames)));
        start = pick(frames - count);
    }
    auto view = [&](const Tensor& raw) {
        auto x = (raw.to(at::kFloat) * gain + offset).clamp(0, 255);
        if (mirror) x = x.flip(2);
        x = (x.narrow(1, pick(8), 88).narrow(2, pick(8), 88) / 255 - 0.421) / 0.165;
        for (auto [start, count] : masks) x.narrow(0, start, count).zero_();
        return x;
    };
    return {view(clip.mouth), view(clip.face)};
}

// One cosine cycle, increasing the learning rate for the first 15% of the updates.
void schedule(torch::optim::AdamWOptions& options, int step, int total) {
    constexpr double peak = 0.0001, initial = peak / 25;
    double turn = total * 0.15 - 1;
    double fraction = step <= turn ? step / turn : (step - turn) / (total - 1 - turn);
    double mix = 0.5 - 0.5 * std::cos(std::numbers::pi * fraction);
    options.lr(step <= turn ? std::lerp(initial, peak, mix) : std::lerp(peak, initial / 10000, mix));
    options.betas(std::make_tuple(step <= turn ? 0.95 - 0.1 * mix : 0.85 + 0.1 * mix, 0.999));
}

}  // namespace

void fit(Model& model, const fs::path& folder, const Labels& labels, const Progress& progress) {
    std::mt19937 rng(42);
    at::manual_seed(42);
    std::vector<int> order;
    for (int i = 0; i < 80; ++i) if (i % 4 != 3) order.push_back(i);
    std::vector<Tensor> params(model.personal.begin(), model.personal.end());
    for (auto& p : params) p.requires_grad_(true);
    torch::optim::AdamW optimizer(params, torch::optim::AdamWOptions().weight_decay(0));
    auto& options = static_cast<torch::optim::AdamWOptions&>(optimizer.param_groups()[0].options());
    int done = 0;
    constexpr int passes = 5;
    const int total = passes * static_cast<int>(order.size());
    for (int pass = 0; pass < passes; ++pass) {
        std::shuffle(order.begin(), order.end(), rng);
        for (int i : order) {
            progress("training", done, total);
            schedule(options, done, total);
            Clip clip = read_clip(numbered(folder, L"take", i + 1), i);
            auto encoded = model.encode(augment(clip, rng), true);
            auto loss = model.decoder.loss(encoded, labels.at(i));
            if (!std::isfinite(loss.item<float>())) throw std::runtime_error("Training became unstable.");
            loss.backward();
            torch::nn::utils::clip_grad_norm_(params, 5.0, 2.0, true);
            optimizer.step();
            optimizer.zero_grad();
            ++done;
        }
    }
    write_archive(folder / L"personal.pt", [&](const AddEntry& add) {
        constexpr std::string_view version = "FLARE-large-front-1";
        add("kvit/format", version.data(), version.size());
        for (size_t i = 0; i < params.size(); ++i) {
            auto p = params[i].contiguous();
            add(("kvit/data/" + std::to_string(i)).c_str(), p.data_ptr(), p.nbytes());
        }
    });
}

}  // namespace lips
