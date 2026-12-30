// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <ATen/core/Tensor.h>

#include <array>
#include <filesystem>
#include <string>
#include <vector>

namespace lips {

using at::Tensor;
namespace fs = std::filesystem;

// Raw 96 x 96 greyscale crops at 25 fps. The face is absent for "Lips only".
struct Clip {
    Tensor mouth, face;
};
Clip read_clip(const fs::path& file, int expected_line = -1);

struct Affine {
    Tensor weight, bias;
    Tensor operator()(const Tensor& x) const;
    Tensor normalize(const Tensor& x, double epsilon = 1e-5) const;
};

struct ImageBlock {
    Tensor scale;
    Affine depthwise, norm, expand, reduce;
};

struct ImageStage {
    Affine norm, downsample;  // unused for the first stage
    std::array<ImageBlock, 2> blocks;
};

struct FeedForward {
    Tensor gate, up, down;
    Tensor operator()(const Tensor& x, bool training) const;
};

struct EncoderLayer {
    Affine query, key, value;
    Tensor output;
    FeedForward first, second;
    Tensor conv_norm, activation_norm;
    Affine expand, depthwise, project;
    Tensor first_norm, attention_norm, second_norm, final_norm;
};

struct Attention {
    Affine key, value, query, output, norm;
};

struct DecoderLayer {
    Attention self, video;
    Affine expand, reduce, norm;
};

struct Decoder {
    Tensor embeddings;
    std::array<DecoderLayer, 6> layers;
    Affine norm;
    std::array<std::string, 1000> pieces;
    std::string decode(const Tensor& encoded) const;
    Tensor loss(const Tensor& encoded, const std::vector<int64_t>& labels) const;
};

struct Model {
    Tensor stem;
    Affine stem_norm, image_norm;
    std::array<ImageStage, 4> stages;
    Affine face, mouth, fusion, fusion_norm;
    std::array<EncoderLayer, 18> layers;
    Decoder decoder;
    // References to the subset updated by the five training passes, in file order.
    std::array<Tensor, 205> personal;

    Tensor images(const Tensor& pixels) const;
    Tensor encode(const Clip& clip, bool training = false) const;
    std::string read(const Clip& clip) const;
};

Model load_model(const fs::path& file, const fs::path& personal = {});

}  // namespace lips
