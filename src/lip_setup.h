// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
// Getting the parts of lip reading onto this PC, with one button in Settings.
//
// Settings downloads the matching C++ reader from this project's GitHub release,
// the face model from Google and FLARE Large from its authors on Hugging Face.
// The main package pins the size and SHA-256 of the optional reader ZIP.
//
// The size and SHA-256 of every file are pinned in lip_setup.cpp. The lip reading model is one
// 4.8 GB file of which a third is the model, so only those parts are fetched, each with a pinned
// SHA-256 of its own (lip_model_ranges.inc), into a file that takes no space where it is empty.
//
// What has arrived is kept in `parts\` until the whole is ready, so pressing the button again
// after a cancel, a lost connection or a restart goes on from there.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>

#include "download.h"
#include "util/result.h"

namespace kd::lips {

// The folder everything about lip reading is in: %LOCALAPPDATA%\kvit-dictate\lips
std::filesystem::path default_root();

struct Places {
    std::filesystem::path model;     // model\flare-large.pt
    std::filesystem::path face;      // model\face_landmarker.task
    std::filesystem::path sessions;  // sessions\, what fine-tuning records and learns
    explicit Places(const std::filesystem::path& root);
};

// Ready to read lips: the version this build wants is complete.
bool installed(const std::filesystem::path& root);

// Only count the reader or models if they are needed.
uint64_t download_bytes(const std::filesystem::path& root);

enum class Step { Downloading, Unpacking, Checking };
using Progress = std::function<void(Step step, uint64_t done_bytes, uint64_t total_bytes)>;

// Check both models with the reader before enabling lip reading. Run on a worker thread.
Status install(const std::filesystem::path& root, const Progress& progress, const std::atomic<bool>& cancel);

// Delete what install() put there. Recordings and personal models are not touched.
Status uninstall(const std::filesystem::path& root);

// Released builds use the optional download. Development builds run their local helper.
std::filesystem::path reader_dir(const std::filesystem::path& root);

// ── For the tests ───────────────────────────────────────────────────────────────────────────

struct FilePart {
    uint64_t offset;
    uint32_t length;
    const char* sha256;
};

std::span<const FilePart> model_parts();
uint64_t model_file_bytes();

using FetchPart = std::function<Status(const FilePart&, const std::function<bool(const char*, size_t)>&)>;

// Fill `file`, `size` bytes long, with the parts `fetch` returns. Parts that are already there and
// match their hash are not fetched again. `progress` gets the bytes that are in place.
Status fetch_parts(const std::filesystem::path& file, uint64_t size, std::span<const FilePart> parts,
                   const FetchPart& fetch, const std::function<void(uint64_t)>& progress,
                   const std::atomic<bool>& cancel);

}  // namespace kd::lips
