// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "reader.h"

#include <ATen/ATen.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace lips {
namespace {

constexpr int beam = 20;
constexpr int eos = 2;
constexpr float blocked = -std::numeric_limits<float>::infinity();

struct Candidate {
    std::vector<int64_t> tokens;
    float score = 0;
};

// Reject the next piece if it would repeat one piece five times or a sequence
// of two to eight pieces three times. Other continuations remain eligible.
void block_repeats(const std::vector<int64_t>& tokens, float* scores) {
    for (int length = 1; length <= 8; ++length) {
        int needed = (length == 1 ? 5 : 3 * length) - 1;
        if (static_cast<int>(tokens.size()) < needed) continue;
        auto begin = tokens.end() - needed;
        if (std::equal(begin, tokens.end() - length, begin + length))
            scores[begin[length - 1]] = blocked;
    }
}

Tensor positions(int64_t count) {
    auto frequency = (at::arange(384, at::kFloat) * (-std::log(10000.0) / 383)).exp();
    auto angles = at::outer(at::arange(2, count + 2, at::kFloat), frequency);
    return at::cat({angles.sin(), angles.cos()}, 1);
}

Tensor heads(const Tensor& x) {
    return x.view({1, x.size(0), 4, 192}).transpose(1, 2);
}

struct Memory {
    Tensor keys, values;

    void append(const Attention& layer, const Tensor& input, const Tensor& keep = {}) {
        auto extend = [&](Tensor& past, const Affine& projection) {
            auto next = heads(projection(input));
            if (keep.defined()) past = past.index_select(2, keep);
            past = past.defined() ? at::cat({past, next}, 2) : next;
        };
        extend(keys, layer.key);
        extend(values, layer.value);
    }

    Tensor attend(const Attention& layer, const Tensor& input,
                  const std::optional<Tensor>& mask = std::nullopt) const {
        auto q = heads(layer.query(input));
        auto y = at::scaled_dot_product_attention(q, keys, values, mask);
        return layer.output(y.transpose(1, 2).reshape({input.size(0), 768}));
    }
};

// Store each prefix once. A row of the mask identifies the prefixes belonging
// to one candidate, including its own newest token. Compact the corresponding
// columns in every layer when too many prefixes have been discarded.
struct History {
    Tensor visible = at::zeros({1, 0}, at::kBool);
    Tensor keep;
    std::array<Memory, 6> past, video;

    Tensor grow(const std::vector<int64_t>& parents) {
        auto previous = visible.index_select(0, at::tensor(parents, at::kLong));
        keep = Tensor();
        if (previous.size(1) > 32) {
            auto used = previous.any(0).nonzero().flatten();
            if (10 * used.numel() < 7 * previous.size(1)) {
                keep = used;
                previous = previous.index_select(1, keep);
            }
        }
        visible = at::cat({previous, at::eye(previous.size(0), at::kBool)}, 1);
        return at::zeros(visible.sizes()).masked_fill_(visible.logical_not(), blocked);
    }
};

}  // namespace

// Predict each next piece from the preceding pieces and the video. The
// triangular mask prevents a token from seeing its own target or later words.
Tensor Decoder::loss(const Tensor& encoded, const std::vector<int64_t>& labels) const {
    auto input = labels, target = labels;
    input.insert(input.begin(), eos);
    target.push_back(eos);
    auto drop = [](const Tensor& x) { return at::dropout(x, 0.1, true); };
    auto x = drop(embeddings.index_select(0, at::tensor(input, at::kLong)) + positions(input.size()));
    auto mask = at::ones({x.size(0), x.size(0)}, at::kBool).tril();
    for (const auto& layer : layers) {
        auto y = layer.self.norm.normalize(x);
        Memory prefix, video;
        prefix.append(layer.self, y);
        video.append(layer.video, encoded);
        x = x + drop(prefix.attend(layer.self, y, mask));
        x = x + drop(video.attend(layer.video, layer.video.norm.normalize(x)));
        x = x + drop(layer.reduce(drop(at::relu(layer.expand(layer.norm.normalize(x))))));
    }
    auto scores = at::log_softmax(at::mm(norm.normalize(x), embeddings.t()), -1);
    auto truth = scores.gather(1, at::tensor(target, at::kLong).unsqueeze(1));
    return -0.9 * truth.sum() - 0.1 * scores.mean(1).sum();
}

std::string Decoder::decode(const Tensor& encoded) const {
    History history;
    for (size_t i = 0; i < layers.size(); ++i)
        history.video[i].append(layers[i].video, encoded);

    const int64_t limit = std::max<int64_t>(8, encoded.size(0));
    auto position = positions(limit + 1);
    std::vector<Candidate> active(1);
    std::vector<int64_t> parents{0};
    int finished = 0;
    double best = blocked;
    std::vector<int64_t> winner;

    for (int64_t step = 0; step <= limit; ++step) {
        auto mask = history.grow(parents);
        std::vector<int64_t> tokens;
        for (const auto& c : active) tokens.push_back(c.tokens.empty() ? eos : c.tokens.back());
        auto x = embeddings.index_select(0, at::tensor(tokens, at::kLong)) + position[step];
        for (size_t i = 0; i < layers.size(); ++i) {
            const auto& layer = layers[i];
            auto y = layer.self.norm.normalize(x);
            history.past[i].append(layer.self, y, history.keep);
            x = x + history.past[i].attend(layer.self, y, mask);
            x = x + history.video[i].attend(layer.video, layer.video.norm.normalize(x));
            x = x + layer.reduce(at::relu(layer.expand(layer.norm.normalize(x))));
        }

        auto scores = at::log_softmax(at::mm(norm.normalize(x), embeddings.t()), -1).contiguous();
        for (size_t row = 0; row < active.size(); ++row) {
            float* p = scores.data_ptr<float>() + row * pieces.size();
            if (step == limit) {
                float last = p[eos];
                std::fill_n(p, pieces.size(), blocked);
                p[eos] = last;
            } else {
                p[0] = p[1] = p[3] = blocked;
                block_repeats(active[row].tokens, p);
            }
            for (size_t col = 0; col < pieces.size(); ++col) p[col] += active[row].score;
        }

        // An end symbol completes a sentence only inside the top 20. Take 40
        // entries so there is space for both finished and continuing sentences.
        auto [values, indices] = scores.flatten().topk(2 * beam);
        std::vector<Candidate> next;
        parents.clear();
        for (int rank = 0; rank < 2 * beam; ++rank) {
            float score = values.data_ptr<float>()[rank];
            if (!std::isfinite(score)) continue;
            int64_t index = indices.data_ptr<int64_t>()[rank];
            int64_t row = index / scores.size(1), token = index % scores.size(1);
            if (token == eos) {
                if (rank >= beam) continue;
                ++finished;
                double average = static_cast<double>(score) / (step + 1);
                if (average > best || (average == best && active[row].tokens > winner)) {
                    best = average;
                    winner = active[row].tokens;
                }
            } else if (next.size() < beam) {
                parents.push_back(row);
                next.push_back({active[row].tokens, score});
                next.back().tokens.push_back(token);
            }
        }
        if (finished >= beam || next.empty()) break;
        active = std::move(next);
    }
    if (!finished) throw std::runtime_error("FLARE did not produce a valid sentence.");
    std::string text;
    for (auto token : winner) text += pieces[token];
    auto first = text.find_first_not_of(' ');
    return first == std::string::npos ? "" : text.substr(first, text.find_last_not_of(' ') - first + 1);
}

}  // namespace lips
