// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "reader.h"

#include <ATen/ATen.h>

namespace lips {

Tensor Affine::operator()(const Tensor& x) const {
    return at::linear(x, weight, bias);
}

Tensor Affine::normalize(const Tensor& x, double epsilon) const {
    return at::layer_norm(x, weight.sizes(), weight, bias, epsilon);
}

Tensor FeedForward::operator()(const Tensor& x, bool training) const {
    auto y = at::silu(at::linear(x, gate)) * at::linear(x, up);
    return at::dropout(at::linear(at::dropout(y, 0.1, training), down), 0.1, training);
}

namespace {

Tensor channel_norm(const Tensor& x, const Affine& layer) {
    return layer.normalize(x.movedim(1, -1), 1e-6).movedim(-1, 1);
}

Tensor rms(const Tensor& x, const Tensor& weight) {
    return x * weight * (x.square().mean(-1, true) + 1e-6).rsqrt();
}

// Each attention head uses 32 pairs of channels. The rotation depends on
// the frame's position, so all 18 encoder layers can share the same angles.
struct Rotation {
    Tensor cosine, sine;

    explicit Rotation(int64_t frames) {
        auto frequencies = at::pow(1e6, at::arange(0, 64, 2, at::kFloat) / -64);
        auto angles = at::outer(at::arange(frames, at::kFloat), frequencies);
        angles = at::cat({angles, angles}, 1);
        cosine = angles.cos();
        sine = angles.sin();
    }

    Tensor operator()(const Tensor& x) const {
        auto halves = x.chunk(2, -1);
        return x * cosine + at::cat({-halves[1], halves[0]}, -1) * sine;
    }
};

Tensor attention(const Tensor& input, const EncoderLayer& layer, const Rotation& rotation) {
    auto heads = [](const Tensor& x) {
        return x.view({1, x.size(1), -1, 64}).transpose(1, 2);
    };
    auto x = rms(input, layer.attention_norm);
    auto q = rotation(heads(layer.query(x)));
    // Six query heads share each key and value head.
    auto k = rotation(heads(layer.key(x))).repeat_interleave(6, 1);
    auto v = heads(layer.value(x)).repeat_interleave(6, 1);
    auto mixed = at::scaled_dot_product_attention(q, k, v);
    return at::linear(mixed.transpose(1, 2).flatten(2), layer.output);
}

Tensor convolve(const Tensor& input, const EncoderLayer& layer) {
    auto x = at::glu(layer.expand(rms(input, layer.conv_norm)), -1).transpose(1, 2);
    x = at::conv1d(x, layer.depthwise.weight, layer.depthwise.bias, 1, 7, 1, 768);
    return layer.project(at::silu(rms(x.transpose(1, 2), layer.activation_norm)));
}

}  // namespace

Tensor Model::images(const Tensor& pixels) const {
    // From each 96 x 96 crop use the centre 88 x 88, in the range used for training.
    auto x = pixels;
    if (x.scalar_type() == at::kByte) {
        x = pixels.slice(1, 4, 92).slice(2, 4, 92).to(at::kFloat);
        x = (x / 255.0 - 0.421) / 0.165;
    }
    x = x.unsqueeze(0).unsqueeze(0);
    x = at::conv3d(x, stem, {}, {1, 4, 4}, {2, 0, 0});
    x = channel_norm(x, stem_norm).transpose(1, 2).flatten(0, 1);
    for (size_t i = 0; i < stages.size(); ++i) {
        const auto& stage = stages[i];
        if (i > 0) {
            const auto& down = stage.downsample;
            x = at::conv2d(channel_norm(x, stage.norm), down.weight, down.bias, 2, i == 2 ? 1 : 0);
        }
        for (const auto& block : stage.blocks) {
            const auto& conv = block.depthwise;
            auto y = at::conv2d(x, conv.weight, conv.bias, 1, conv.weight.size(2) / 2, 1, x.size(1));
            y = block.norm.normalize(y.permute({0, 2, 3, 1}));
            y = block.reduce(at::gelu(block.expand(y))) * block.scale;
            x = x + y.permute({0, 3, 1, 2});
        }
    }
    return image_norm.normalize(x.mean({-2, -1}), 1e-6).unsqueeze(0);
}

Tensor Model::encode(const Clip& clip, bool training) const {
    auto lips = mouth(images(clip.mouth));
    // FLARE expects audio, face and mouth in this order. Missing streams are
    // zero *after* projection. Running a black picture through it is different.
    auto silent = at::zeros_like(lips);
    auto faces = clip.face.defined() ? face(images(clip.face)) : silent;
    auto x = fusion(fusion_norm.normalize(at::cat({silent, faces, lips}, -1)));
    Rotation rotation(x.size(1));
    for (const auto& layer : layers) {
        x = x + 0.5 * layer.first(rms(x, layer.first_norm), training);
        x = x + at::dropout(attention(x, layer, rotation), 0.1, training);
        x = x + at::dropout(convolve(x, layer), 0.1, training);
        x = x + 0.5 * layer.second(rms(x, layer.second_norm), training);
        x = rms(x, layer.final_norm);
    }
    return x.squeeze(0);
}

std::string Model::read(const Clip& clip) const {
    return decoder.decode(encode(clip));
}

}  // namespace lips
