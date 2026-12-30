// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "reader.h"

#include <functional>

namespace lips {

// Write to a sibling temporary file and publish only after the ZIP is complete.
// Each add call finishes reading its input before returning.
using AddEntry = std::function<void(const char*, const void*, size_t)>;
void write_archive(const fs::path& path, const std::function<void(const AddEntry&)>& fill);

struct Take {
    int index;
    double seconds, fps, tracked;
};
void save_clip(const fs::path& file, const Clip& clip, const std::string& text, const Take* take = nullptr);
fs::path numbered(const fs::path& folder, const wchar_t* prefix, int number);

}  // namespace lips
