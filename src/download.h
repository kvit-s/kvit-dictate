// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
// What the two downloads have in common: one HTTPS GET and a running SHA-256. The speech model
// (model_download.cpp) and the lip reading parts (lip_setup.cpp) both pin a hash for everything
// they fetch, so a changed upstream is a failed download and never different code or a different
// model running silently.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

#include "util/result.h"

namespace kd {

class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    [[nodiscard]] bool valid() const noexcept { return hash_ != nullptr; }
    void update(const void* data, size_t n);
    // Lowercase hex. Ends the hash: nothing can be added after it.
    std::string hex();

private:
    void* alg_ = nullptr;
    void* hash_ = nullptr;
};

// SHA-256 of a file, lowercase hex.
Result<std::string> sha256_file(const std::filesystem::path& file);

// A part of a file on a server. A length of 0 asks for the whole file.
struct ByteRange {
    uint64_t offset = 0;
    uint64_t length = 0;
};

// `sink` returns false to stop. 30 s for every step: a connection that delivers nothing for
// that long has stalled. `cancel` is polled between reads.
Status https_get(const std::string& url, ByteRange range,
                 const std::function<bool(const char*, size_t)>& sink,
                 const std::atomic<bool>& cancel, uint32_t& status_out);

}  // namespace kd
