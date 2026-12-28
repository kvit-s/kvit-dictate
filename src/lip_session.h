// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
// Fine-tuning the lip reading model on one person's lips, as a guided window.
//
// It shows 80 sentences one after another and records the person saying each of them. Sixty are
// for learning. The other twenty, every fourth, are only read, once before and once after, and the
// two numbers of mistakes are what the window ends with. The work is done by src/lips/session.py in
// the helper process; this file is the window, the camera and the order of things.
//
// A session is a folder in `sessions\` (lip_setup.h) named by the time it was started. It can be
// left and gone on with later. Unlike dictation, it saves pictures: small grey ones of the face and
// the mouth. They stay on this PC until the person deletes them, and the window says so first.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "util/result.h"
#include "webcam.h"

namespace kd::lips {

inline constexpr const char* kSpeakingWays[] = {"Read aloud", "Whisper", "Mouth silently"};

struct SessionInfo {
    std::filesystem::path folder;
    std::string way;     // one of kSpeakingWays
    int recorded = 0;    // of `lines`
    int lines = 0;
    bool finished = false;
    // Only when it is finished: wrong words out of `words`, before and after.
    int words = 0;
    int before = 0;
    int after = 0;
    // Excludes the test sentences. Zero if the plan doesn't identify them.
    int training_lines = 0;
    int training_words = 0;
};

// Oldest first. A folder this program cannot read is left out.
std::vector<SessionInfo> list_sessions(const std::filesystem::path& root);

// An empty name selects the newest finished session. If the chosen session is unavailable,
// an empty path tells the reader to use the original model.
std::filesystem::path personal_model(const std::filesystem::path& root, std::string_view session = {});

// The default model for dictation and the session still being recorded.
std::optional<SessionInfo> newest_finished(const std::vector<SessionInfo>& all);
std::optional<SessionInfo> newest_unfinished(const std::vector<SessionInfo>& all);

// "28 December 2026", from the folder's name. Empty for a name of another form.
std::wstring session_date(const SessionInfo& s);

// The comparison and training set size for a finished session in Settings.
std::wstring session_summary(const SessionInfo& s);

// Remove one listed session, including its recordings, or clear the entire session folder.
bool delete_session(const std::filesystem::path& root, const std::filesystem::path& selected);
bool delete_sessions(const std::filesystem::path& root);

// Copies a fine-tuned session from another folder, such as a copy kept from another PC or one made
// with tools/lipreading: its plan, clips, model and result, and nothing else that is there. The
// folder it comes from is only read. The copy is named by the time the session was started, and
// appears whole or not at all. The error says in words for the person why not.
Result<SessionInfo> import_session(const std::filesystem::path& root, const std::filesystem::path& from);

// Save a finished session in a new folder under destination, ready for import.
// Without an explicit selection, use the newest finished session.
// Existing copies and the original session are left untouched. Without recordings, only
// the model, plan and results are saved. These are sufficient for import and dictation.
Result<SessionInfo> export_session(const std::filesystem::path& root,
                                   const std::filesystem::path& destination, bool include_recordings,
                                   const std::filesystem::path& selected = {});

// Opens the window over `owner` and returns when it is closed. True when a new model is ready.
bool show_session_window(uintptr_t instance, uintptr_t owner, const std::filesystem::path& root,
                         const std::filesystem::path& scripts, const std::string& camera_id,
                         bool dark);

// The same without a webcam: `play` delivers the pictures until it is asked to stop
// (tools/lip-check). Nothing in the app calls this.
using PictureSource = std::function<void(const webcam::Viewer::Sink&, std::stop_token)>;
bool show_session_window_with(uintptr_t instance, uintptr_t owner, const std::filesystem::path& root,
                              const std::filesystem::path& scripts, PictureSource play);

// For pictures of the window without a camera, a helper or a person (tools/settings-preview).
// `scene` is one of choose, ready, recording, complete, tuning, result. The caller destroys the window.
uintptr_t create_session_preview(uintptr_t instance, const std::string& scene, bool dark);

}  // namespace kd::lips
