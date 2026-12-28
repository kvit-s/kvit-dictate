// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
// Getting the parts of lip reading onto this PC, with one button in Settings.
//
// Nothing here is in the installer. What is downloaded, and from whom:
//
//   python.org                    Python itself, the version meant for embedding in a program
//   files.pythonhosted.org        PyTorch and the ten other packages the reading needs
//   storage.googleapis.com        the model that finds a face (MediaPipe)
//   huggingface.co                FLARE Large, the lip reading model, from its authors' own page
//
// Python goes into a folder of its own and is not registered with Windows: no other program sees
// it, and an installed Python is neither used nor changed.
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
    std::filesystem::path python;    // runtime\python.exe
    std::filesystem::path model;     // model\flare-large.pt
    std::filesystem::path face;      // model\face_landmarker.task
    std::filesystem::path sessions;  // sessions\, what fine-tuning records and learns
    explicit Places(const std::filesystem::path& root);
};

// The model of the newest finished fine-tuning session, or an empty path. Session folders are named
// by the time they were started, so a session that is not finished yet never takes its place.
std::filesystem::path newest_personal(const std::filesystem::path& root);

// Ready to read lips: the version this build wants is complete.
bool installed(const std::filesystem::path& root);

// What a first press of the button downloads, in bytes.
uint64_t download_bytes();

enum class Step { Downloading, Unpacking, Checking };
using Progress = std::function<void(Step step, uint64_t done_bytes, uint64_t total_bytes)>;

// `scripts` is the folder with worker.py. Returns when lip reading is ready, or says in the
// status, in words for the person, what went wrong. Blocks for minutes; run it on its own thread.
Status install(const std::filesystem::path& root, const std::filesystem::path& scripts,
               const Progress& progress, const std::atomic<bool>& cancel);

// Delete what install() put there. Recordings and personal models are not touched.
Status uninstall(const std::filesystem::path& root);

// `lips\` next to kvit-dictate.exe, where worker.py is. The Visual C++ runtime that Python's
// packages need comes from `nemotron\` there, which has it for the speech model.
std::filesystem::path scripts_dir();
std::filesystem::path vc_runtime_dir();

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
