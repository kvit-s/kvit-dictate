// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "reader.h"

#include <ATen/ops/empty.h>
#include <miniz.h>
#include <windows.h>
#include <bcrypt.h>

#include <charconv>
#include <cstdio>
#include <cstring>
#include <share.h>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace lips {
namespace {

using std::runtime_error;
using std::string;
using std::string_view;
using namespace std::string_view_literals;

// Both PyTorch and NumPy store the arrays in ZIP entries. Read only the entries we
// need, with a size limit before extraction. Never run the pickle in a checkpoint.
class Archive {
    std::unique_ptr<FILE, decltype(&fclose)> file_;
    mz_zip_archive zip_{};

public:
    explicit Archive(const fs::path& path) : file_(_wfsopen(path.c_str(), L"rb", _SH_DENYWR), fclose) {
        if (!file_) throw runtime_error("Cannot open the file.");
        if (!mz_zip_reader_init_cfile(&zip_, file_.get(), 0, 0))
            throw runtime_error("Cannot read the ZIP directory.");
    }

    ~Archive() { mz_zip_reader_end(&zip_); }

    string first_name() {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&zip_, 0, &stat)) throw runtime_error("Empty archive.");
        return stat.m_filename;
    }

    int find(const string& name) {
        return mz_zip_reader_locate_file(&zip_, name.c_str(), nullptr, MZ_ZIP_FLAG_CASE_SENSITIVE);
    }

    size_t size(int index) {
        mz_zip_archive_file_stat stat{};
        if (index < 0 || !mz_zip_reader_file_stat(&zip_, index, &stat))
            throw runtime_error("Missing archive entry.");
        return stat.m_uncomp_size;
    }

    void extract(int index, void* dst, size_t bytes) {
        if (size(index) != bytes || !mz_zip_reader_extract_to_mem(&zip_, index, dst, bytes, 0))
            throw runtime_error("Unexpected size or damaged archive entry.");
    }

    string read(int index, size_t limit) {
        size_t bytes = size(index);
        if (!bytes || bytes > limit) throw runtime_error("Unexpected archive entry size.");
        string data(bytes, '\0');
        extract(index, data.data(), bytes);
        return data;
    }
};

Tensor pictures(Archive& zip, int index) {
    // np.savez writes a NumPy v1 header followed by contiguous unsigned bytes.
    constexpr size_t pixels = 96 * 96;
    constexpr size_t max_frames = 512;  // Dictate cuts sentences at about 375 frames
    string data = zip.read(index, 65536 + pixels * max_frames);
    if (!data.starts_with("\x93NUMPY\x01\x00"sv) || data.size() < 10)
        throw runtime_error("Expected a NumPy v1 array.");
    const size_t header = uint8_t(data[8]) + 256u * uint8_t(data[9]);
    if (header > data.size() - 10) throw runtime_error("Incomplete NumPy header.");
    string_view shape(data.data() + 10, header);
    constexpr string_view prefix = "{'descr': '|u1', 'fortran_order': False, 'shape': (";
    if (!shape.starts_with(prefix)) throw runtime_error("Expected unsigned 8-bit images in row order.");
    shape.remove_prefix(prefix.size());
    size_t count = 0;
    const char* end = shape.data() + shape.size();
    auto [ptr, ec] = std::from_chars(shape.data(), end, count);
    if (ec != std::errc{} || count == 0 || count > max_frames ||
        !string_view(ptr, end - ptr).starts_with(", 96, 96), }") ||
        data.size() - header - 10 != count * pixels)
        throw runtime_error("Expected 1 to 512 frames of 96 by 96 pixels.");
    auto result = at::empty({static_cast<int64_t>(count), 96, 96}, at::kByte);
    std::memcpy(result.data_ptr(), data.data() + 10 + header, count * pixels);
    return result;
}

string sha256(string_view data) {
    unsigned char digest[32];
    auto bytes = reinterpret_cast<const unsigned char*>(data.data());
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(bytes),
                   static_cast<ULONG>(data.size()), digest, sizeof digest) < 0)
        throw runtime_error("Could not identify the checkpoint layout.");
    string result;
    constexpr char hex[] = "0123456789abcdef";
    for (auto b : digest) {
        result += hex[b >> 4];
        result += hex[b & 15];
    }
    return result;
}

// In the original PyTorch archives, data.pkl describes the names, shapes,
// order, types and strides, not the trained values. In particular the personal
// layout is common to all sessions made with the current training recipe.
enum class Layout { Authors, Installed, Personal };

class Checkpoint {
    Archive zip_;
    string prefix_, metadata_;

public:
    Layout layout;

    explicit Checkpoint(const fs::path& path) : zip_(path) {
        string first = zip_.first_name();
        if (first == "kvit/format" && zip_.read(0, 64) == "FLARE-large-front-1") {
            layout = Layout::Personal;
            prefix_ = "kvit/";
            return;
        }
        if (!first.ends_with("/data.pkl")) throw runtime_error("Expected a FLARE checkpoint.");
        prefix_ = first.substr(0, first.size() - 8);
        metadata_ = zip_.read(0, 600000);
        auto id = sha256(metadata_);
        if (id == "07ff2636ec8b1e5e6f38c6effccb75a5cfab84cb266b508af434026140606e72")
            layout = Layout::Authors;
        else if (id == "e7c0df3c24e68dbbc3d5e2812367fcb6df66aeb8bf2fe68d750823286b4e896a")
            layout = Layout::Installed;
        else if (id == "8f842650c96479787c572ef44088047d9c446caaad3874f38ca06e816212a844")
            layout = Layout::Personal;
        else
            throw runtime_error("Unknown checkpoint layout. Use FLARE Large or a Dictate personal model.");
    }

    void vocabulary(Decoder& decoder) const {
        // Start after the four reserved symbols. Each remaining entry in these
        // exact layouts is BINUNICODE, its bytes and a five-byte LONG_BINPUT.
        size_t pos = layout == Layout::Authors ? 137446 : 82518;
        for (size_t i = 4; i < decoder.pieces.size(); ++i) {
            if (metadata_.at(pos) != 'X') throw runtime_error("Unexpected FLARE vocabulary.");
            uint32_t length;
            std::memcpy(&length, metadata_.data() + pos + 1, sizeof length);
            auto piece = metadata_.substr(pos + 5, length);
            if (piece.starts_with("\xe2\x96\x81")) piece.replace(0, 3, " ");
            decoder.pieces[i] = std::move(piece);
            pos += 10 + length;
        }
    }

    Tensor read(int index, at::IntArrayRef shape) {
        const bool installed = layout == Layout::Installed;
        auto x = at::empty(shape, installed ? at::kHalf : at::kFloat);
        zip_.extract(zip_.find(prefix_ + "data/" + std::to_string(index)), x.data_ptr(), x.nbytes());
        // Dictate stores the base model in half precision, then runs it in float.
        // Match that rounding even when reading the authors' float32 download.
        if (layout == Layout::Authors) x = x.to(at::kHalf);
        return x.to(at::kFloat);
    }
};

// Storage numbers below follow flare-large.pt. The original checkpoint also
// contains the audio input, a duplicate image network and unused training data.
int original_index(int i) {
    if (i < 91) return i + 4;
    if (i < 547) return i + 93;
    if (i == 547) return 644;
    return i + 98;
}

// Personal training replaces the image network, fusion and six normalization
// vectors per encoder layer. All other weights still come from the base model.
int personal_index(int i) {
    if (i < 93) return i;
    if (i < 95) return i + 2;
    if (i < 545) {
        constexpr int norms[] = {13, 18, 21, 22, 23, 24};
        for (int n = 0; n < 6; ++n)
            if ((i - 95) % 25 == norms[n]) return 97 + 6 * ((i - 95) / 25) + n;
    }
    if (i == 545 || i == 546) return i - 452;
    return -1;
}

}  // namespace

Clip read_clip(const fs::path& path, int expected_line) {
    Archive zip(path);
    int lip = zip.find("lip.npy"), face = zip.find("face.npy");
    if (lip < 0) throw runtime_error("Missing lip.npy. Use a saved Dictate clip.");
    Clip clip{pictures(zip, lip), {}};
    if (face >= 0) {
        clip.face = pictures(zip, face);
        if (clip.face.size(0) != clip.mouth.size(0))
            throw runtime_error("Mouth and face frame counts differ.");
    }
    if (expected_line >= 0) {
        string index = zip.read(zip.find("index.npy"), 1024);
        if (!clip.face.defined() || clip.mouth.size(0) < 10 || index.size() < 10 ||
            !index.starts_with("\x93NUMPY\x01\x00"sv))
            throw runtime_error("Incomplete guided recording.");
        size_t header = uint8_t(index[8]) + 256u * uint8_t(index[9]);
        const auto shape = index.substr(10, header);
        size_t width = shape.starts_with("{'descr': '<i8',") ? 8 : 4;
        if ((width == 4 && !shape.starts_with("{'descr': '<i4',")) ||
            shape.find("'shape': ()") == string::npos || index.size() != 10 + header + width)
            throw runtime_error("Invalid recording number.");
        uint64_t line = 0;
        std::memcpy(&line, index.data() + 10 + header, width);
        if (line != static_cast<uint64_t>(expected_line))
            throw runtime_error("The recording belongs to another line.");
    }
    return clip;
}

Model load_model(const fs::path& path, const fs::path& personal) {
    Checkpoint base(path);
    if (base.layout == Layout::Personal) throw runtime_error("A personal model also needs the base model.");
    std::unique_ptr<Checkpoint> trained;
    if (!personal.empty()) {
        trained = std::make_unique<Checkpoint>(personal);
        if (trained->layout != Layout::Personal) throw runtime_error("Expected personal.pt after --personal.");
    }

    Model m;
    auto get = [&](int i, at::IntArrayRef shape) {
        int p = personal_index(i);
        auto t = trained && p >= 0 ? trained->read(p, shape)
                                   : base.read(base.layout == Layout::Authors ? original_index(i) : i, shape);
        if (p >= 0) m.personal.at(p) = t;
        return t;
    };
    auto pair = [&](int i, at::IntArrayRef shape) -> Affine {
        return {get(i, shape), get(i + 1, {shape[0]})};
    };

    base.vocabulary(m.decoder);
    m.stem = get(0, {96, 1, 5, 4, 4});
    m.stem_norm = pair(1, {96});
    for (int s = 0; s < 4; ++s) {
        int channels = 96 << s;
        int kernel = s < 2 ? 7 : s == 2 ? 5 : 3;
        auto& stage = m.stages[s];
        if (s) {
            stage.norm = pair(3 + 4 * (s - 1), {channels / 2});
            stage.downsample = pair(5 + 4 * (s - 1), {channels, channels / 2, 2, 2});
        }
        for (int b = 0; b < 2; ++b) {
            int i = 15 + 9 * (2 * s + b);
            stage.blocks[b] = {get(i, {channels}), pair(i + 1, {channels, 1, kernel, kernel}),
                               pair(i + 3, {channels}), pair(i + 5, {4 * channels, channels}),
                               pair(i + 7, {channels, 4 * channels})};
        }
    }
    constexpr int d = 768;
    m.image_norm = pair(87, {d});
    m.face = pair(89, {d, d});
    m.mouth = pair(91, {d, d});
    m.fusion = pair(93, {d, 3 * d});
    m.fusion_norm = pair(545, {3 * d});

    auto ff = [&](int i) -> FeedForward {
        return {get(i, {4 * d, d}), get(i + 1, {4 * d, d}), get(i + 2, {d, 4 * d})};
    };
    int i = 95;
    for (auto& layer : m.layers) {
        layer = {pair(i, {d, d}), pair(i + 2, {128, d}), pair(i + 4, {128, d}),
                 get(i + 6, {d, d}), ff(i + 7), ff(i + 10),
                 get(i + 13, {d}), get(i + 18, {d}), pair(i + 14, {2 * d, d}),
                 pair(i + 16, {d, 1, 15}), pair(i + 19, {d, d}),
                 get(i + 21, {d}), get(i + 22, {d}), get(i + 23, {d}), get(i + 24, {d})};
        i += 25;
    }
    m.decoder.embeddings = get(547, {1000, d});
    auto attention = [&](int j) -> Attention {
        return {pair(j, {d, d}), pair(j + 2, {d, d}), pair(j + 4, {d, d}),
                pair(j + 6, {d, d}), pair(j + 8, {d})};
    };
    i = 548;
    for (auto& layer : m.decoder.layers) {
        layer = {attention(i), attention(i + 10), pair(i + 20, {4 * d, d}),
                 pair(i + 22, {d, 4 * d}), pair(i + 24, {d})};
        i += 26;
    }
    m.decoder.norm = pair(704, {d});
    return m;
}

}  // namespace lips
