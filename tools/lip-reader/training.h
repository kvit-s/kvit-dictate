// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "reader.h"
#include "util/json.h"

#include <functional>

namespace lips {

using Progress = std::function<void(const char*, int, int)>;
using Labels = std::vector<std::vector<int64_t>>;

struct Session {
    fs::path folder;
    std::vector<std::string> prompts;
    int next() const;
    bool finished() const;
};

Session open_session(const fs::path& folder, const std::string& mode);
kd::json::Value report(const Session& session, const std::vector<std::string>& before,
                       const std::vector<std::string>& after);
kd::json::Value train(const fs::path& weights, const fs::path& folder, const Progress& progress);
void fit(Model& model, const fs::path& folder, const Labels& labels, const Progress& progress);

}  // namespace lips
