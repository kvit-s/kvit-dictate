// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// Settings persistence, the models.json manifest, and the settings dialog.
//
// Specification: settings.h, which also carries the models.json schema (JSON cannot carry
// comments, so the schema lives next to the parser that enforces it). plan.md §1.1 (the manifest
// is on the C++ side), §1.4 (stability and cadence), §1.6 (the two silence timers), §1.7
// (injection method, per-app policy), §1.8 (hotkey), §1.9 (privacy defaults).
//
// ─── Three rules this file is built around ──────────────────────────────────────────────────
//
// 1. **The privacy defaults are policy, not preference.** They are stated once, in
//    `Settings{}`'s member initialisers and in the block below, and nothing here may quietly
//    relax them: no transcripts or audio persisted, no diagnostics file, no network access of
//    any kind (this file opens no socket and neither does anything it calls), and no model
//    auto-download — the manifest deliberately has no URL field to download *from*.
//
// 2. **A missing settings file is a first run; a malformed one is an error.** Silently reverting
//    to defaults is indistinguishable from losing the user's configuration, so a parse failure
//    is returned to the caller with the offending field named, and main.cpp refuses to overwrite
//    a file it could not read.
//
// 3. **The write is atomic.** Temp file in the same directory, FlushFileBuffers, then MoveFileEx
//    with MOVEFILE_REPLACE_EXISTING. Without the flush the rename can publish a file whose
//    contents are still in the cache, which is exactly the crash-mid-save case the atomic write
//    exists to survive.
//
// ─── On the dialog, and plan.md §1.3's Qt escape hatch ──────────────────────────────────────
//
// plan.md §1.3 allows Qt Widgets for the settings dialog alone "if the settings dialog and tray
// plumbing become a slog". They did not become a slog, but they were not free either: the
// programmatic-control approach below is roughly 400 lines to lay out and read back ~30 knobs,
// and it has no data binding, no validation framework and no scrolling. That is a fair price for
// keeping the dependency count at zero and the binary at a few hundred KB. The honest limit is
// recorded here rather than discovered: if this dialog grows a third page's worth of knobs again,
// or needs a live device/model list that updates while it is open, revisit the decision — the
// hot path (hooks, capture, injection, overlay) must stay native either way.

#define KD_LOG_MODULE "settings"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

// CryptProtectData and the base64 codec for `server.api_key_dpapi`. WIN32_LEAN_AND_MEAN leaves
// wincrypt.h out of windows.h, so it is named here.
#include <wincrypt.h>
// GetSaveFileNameW/GetOpenFileNameW for "Save settings…" and "Restore settings…"; likewise left
// out of windows.h by WIN32_LEAN_AND_MEAN.
#include <commdlg.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "settings.h"

#include "audio_capture.h"
#include "ipc_client.h"
#include "lip_session.h"
#include "lip_setup.h"
#include <shellapi.h>
#include "model_download.h"
#include "translator.h"
#include "updater.h"
#include "theme.h"
#include "util/json.h"
#include "util/log.h"
#include "util/utf8.h"

namespace kd {
namespace {

// ─── Sizes ──────────────────────────────────────────────────────────────────────────────────

// json.h's default max_bytes is the protocol's 64 KiB frame cap, which is the right bound for a
// control frame and the wrong one for a local file the user edits by hand: models.json already
// carries multi-paragraph `notes` per entry. Raised deliberately and still bounded — an
// unbounded parse of a file that a bad tool truncated into gigabytes is still a hang.
constexpr size_t kManifestMaxBytes = 4u * 1024u * 1024u;
constexpr size_t kSettingsMaxBytes = 1u * 1024u * 1024u;

// ─── Path <-> UTF-8 ─────────────────────────────────────────────────────────────────────────
//
// std::filesystem::path is wchar_t-native on Windows, and everything above the Win32 boundary in
// this program is UTF-8 (plan.md §1.2). path::string() would convert through the *active code
// page* and silently mangle any non-ASCII path, so the conversion goes through utf8.h — which is
// the only place in the project allowed to cross this boundary.

std::string path_to_utf8(const std::filesystem::path& p) {
    return utf8::from_utf16_or_empty(p.native());
}

std::filesystem::path path_from_utf8(std::string_view s) {
    std::wstring w;
    if (!utf8::to_utf16(s, w)) return {};  // malformed UTF-8: caller reports it as a field fault
    return std::filesystem::path(w);
}

bool file_exists(const std::filesystem::path& p) {
    if (p.empty()) return false;
    std::error_code ec;  // the throwing overload would turn "the drive is offline" into a crash
    return std::filesystem::is_regular_file(p, ec);
}

// ─── A small strict object reader ───────────────────────────────────────────────────────────
//
// Absent optional field  -> leave the struct's default in place. This is what makes an older
//                           settings file readable by a newer build.
// Present but wrong type -> a fault naming the field. Silently ignoring a field the user clearly
//                           meant to set is how a settings dialog becomes untrustworthy.
//
// The FIRST fault is kept, not the last: it is the one closest to what the user typed.
class Obj {
public:
    Obj(const json::Value& v, std::string ctx) : v_(&v), ctx_(std::move(ctx)) {}

    [[nodiscard]] bool failed() const noexcept { return !err_.empty(); }
    [[nodiscard]] const std::string& error() const noexcept { return err_; }

    void fail(std::string_view key, std::string_view what) {
        if (!err_.empty()) return;
        err_ = ctx_ + "." + std::string(key) + ": " + std::string(what);
    }

    [[nodiscard]] const json::Value* member(const char* key) const { return v_->find(key); }

    bool str_req(const char* key, std::string& out) {
        const json::Value* v = member(key);
        if (!v) {
            fail(key, "required field is missing");
            return false;
        }
        std::string_view sv;
        if (!v->get_string(sv)) {
            fail(key, "expected a string");
            return false;
        }
        out.assign(sv);
        return true;
    }

    void str_opt(const char* key, std::string& out) {
        const json::Value* v = member(key);
        if (!v) return;
        std::string_view sv;
        if (!v->get_string(sv)) {
            fail(key, "expected a string");
            return;
        }
        out.assign(sv);
    }

    void bool_opt(const char* key, bool& out) {
        const json::Value* v = member(key);
        if (!v) return;
        bool b = false;
        if (!v->get_bool(b)) {
            fail(key, "expected true or false");
            return;
        }
        out = b;
    }

    void u64_opt(const char* key, uint64_t& out, uint64_t lo, uint64_t hi) {
        const json::Value* v = member(key);
        if (!v) return;
        int64_t n = 0;
        if (!v->get_int(n)) {
            fail(key, "expected an integer");
            return;
        }
        if (n < 0 || static_cast<uint64_t>(n) < lo || static_cast<uint64_t>(n) > hi) {
            fail(key, "must be between " + std::to_string(lo) + " and " + std::to_string(hi));
            return;
        }
        out = static_cast<uint64_t>(n);
    }

    void u32_opt(const char* key, uint32_t& out, uint32_t lo, uint32_t hi) {
        uint64_t value64 = out;
        u64_opt(key, value64, lo, hi);
        out = static_cast<uint32_t>(value64);
    }

    void f32_opt(const char* key, float& out, float lo, float hi) {
        const json::Value* v = member(key);
        if (!v) return;
        double d = 0.0;
        int64_t n = 0;
        if (v->get_double(d)) {
            // fall through
        } else if (v->get_int(n)) {
            d = static_cast<double>(n);  // "14" is a legal spelling of 14.0 in a hand-edited file
        } else {
            fail(key, "expected a number");
            return;
        }
        if (d < static_cast<double>(lo) || d > static_cast<double>(hi)) {
            fail(key, "out of range");
            return;
        }
        out = static_cast<float>(d);
    }

    // Colours are 0xAARRGGBB written as "#AARRGGBB". A JSON number would work and would be
    // unreadable: nobody recognises 3858759678 as a colour, and 0xE6FFFFFF exceeds int32 so a
    // careless reader on the other side of a round trip could sign-extend it.
    void color_opt(const char* key, uint32_t& out) {
        const json::Value* v = member(key);
        if (!v) return;
        std::string_view sv;
        if (!v->get_string(sv)) {
            fail(key, "expected a color string like \"#AARRGGBB\"");
            return;
        }
        if (!sv.empty() && sv.front() == '#') sv.remove_prefix(1);
        if (sv.size() != 8) {
            fail(key, "expected 8 hex digits: \"#AARRGGBB\"");
            return;
        }
        uint32_t value = 0;
        for (char c : sv) {
            uint32_t digit;
            if (c >= '0' && c <= '9') digit = static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') digit = static_cast<uint32_t>(c - 'a') + 10u;
            else if (c >= 'A' && c <= 'F') digit = static_cast<uint32_t>(c - 'A') + 10u;
            else {
                fail(key, "contains a non-hex digit");
                return;
            }
            value = (value << 4) | digit;
        }
        out = value;
    }

    void strings_opt(const char* key, std::vector<std::string>& out, size_t max_items,
                     size_t max_item_bytes) {
        const json::Value* v = member(key);
        if (!v) return;
        if (!v->is_array()) {
            fail(key, "expected an array of strings");
            return;
        }
        if (v->size() > max_items) {
            fail(key, "at most " + std::to_string(max_items) + " entries");
            return;
        }
        std::vector<std::string> parsed;
        parsed.reserve(v->size());
        for (size_t i = 0; i < v->size(); ++i) {
            const json::Value* e = v->at(i);
            std::string_view sv;
            if (!e || !e->get_string(sv)) {
                fail(key, "element " + std::to_string(i) + " is not a string");
                return;
            }
            if (max_item_bytes && sv.size() > max_item_bytes) {
                fail(key, "element " + std::to_string(i) + " exceeds " +
                              std::to_string(max_item_bytes) + " bytes");
                return;
            }
            parsed.emplace_back(sv);
        }
        out = std::move(parsed);
    }

private:
    const json::Value* v_;
    std::string ctx_;
    std::string err_;
};

// ─── Serialisation helpers ──────────────────────────────────────────────────────────────────
//
// Every numeric setter casts explicitly: json::Value::number is overloaded on int64_t and double
// and an unsuffixed integer literal is ambiguous between them.

void put_str(json::Value& o, const char* k, std::string v) {
    o.set(k, json::Value::string(std::move(v)));
}
void put_bool(json::Value& o, const char* k, bool v) { o.set(k, json::Value::boolean(v)); }
void put_u64(json::Value& o, const char* k, uint64_t v) {
    o.set(k, json::Value::number(static_cast<int64_t>(v)));
}
void put_f32(json::Value& o, const char* k, float v) {
    o.set(k, json::Value::number(static_cast<double>(v)));
}
void put_color(json::Value& o, const char* k, uint32_t argb) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#%08X", argb);
    o.set(k, json::Value::string(std::string(buf)));
}
void put_strings(json::Value& o, const char* k, const std::vector<std::string>& v) {
    json::Value arr = json::Value::array();
    for (const std::string& s : v) arr.push_back(json::Value::string(s));
    o.set(k, std::move(arr));
}

// ─── Enum spellings owned by this file ──────────────────────────────────────────────────────
//
// OverlayMode, Cadence and anchor::Fallback each declare a to_string() in their own header but no
// inverse. Using half of a pair means the settings file's spelling would be defined by one module
// and its parser by another, and a rename on that side would silently reset a user's setting to
// the default on the next load. So both directions live here, in the file that owns the format.
//
// The three enums that DO declare an inverse in the same header as their to_string — InjectMethod
// (inject_method_from_string), log::Level (parse_level), proto::StreamingMode
// (streaming_mode_from_string) — use that pair, because there the two halves cannot drift apart.
//
// See the return note: `overlay_mode_from_string` / `cadence_from_string` /
// `fallback_from_string` would be a welcome addition to those headers, at which point these
// tables should be deleted rather than kept in parallel.

struct EnumName {
    const char* text;
    int value;
};

constexpr EnumName kOverlayModes[] = {
    {"hidden", static_cast<int>(OverlayMode::Hidden)},
    {"inline", static_cast<int>(OverlayMode::Inline)},
    {"floating-pill", static_cast<int>(OverlayMode::FloatingPill)},
    {"status-only", static_cast<int>(OverlayMode::StatusOnly)},
};

constexpr EnumName kLipRecordings[] = {
    {"off", static_cast<int>(LipRecording::Off)},
    {"lips", static_cast<int>(LipRecording::Lips)},
    {"lips-and-face", static_cast<int>(LipRecording::LipsAndFace)},
};

constexpr EnumName kThemeModes[] = {
    {"system", static_cast<int>(ThemeMode::System)},
    {"light", static_cast<int>(ThemeMode::Light)},
    {"dark", static_cast<int>(ThemeMode::Dark)},
    {"custom", static_cast<int>(ThemeMode::Custom)},
};

constexpr EnumName kCadences[] = {
    {"immediate", static_cast<int>(Cadence::Immediate)},
    {"periodic", static_cast<int>(Cadence::Periodic)},
    {"end-of-session", static_cast<int>(Cadence::EndOfSession)},
};

constexpr EnumName kFallbacks[] = {
    {"floating-pill", static_cast<int>(anchor::Fallback::FloatingPill)},
    {"no-preview", static_cast<int>(anchor::Fallback::NoPreview)},
};

// The settings-file spelling of a bare (unmodified) virtual key. Routed through HotkeySpec so
// that "enter" means exactly what it means in the `hotkey` string — the two are parsed by the
// same table and cannot drift apart — and lowercased because that is the spelling docs/editing.md
// §12 writes and JSON keys elsewhere in this file are lower case too.
std::string vk_setting_name(uint32_t v) {
    HotkeySpec spec;
    spec.vk = v;
    spec.mods = kModNone;
    std::string s = spec.to_display_string();
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

template <size_t N>
const char* enum_to_text(const EnumName (&table)[N], int value, const char* fallback) {
    for (const EnumName& e : table) {
        if (e.value == value) return e.text;
    }
    return fallback;
}

template <size_t N>
bool enum_from_text(const EnumName (&table)[N], std::string_view s, int& out) {
    for (const EnumName& e : table) {
        if (s == e.text) {
            out = e.value;
            return true;
        }
    }
    return false;
}

// ─── models.json entry parsing ──────────────────────────────────────────────────────────────

bool is_valid_model_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64) return false;
    for (char c : id) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '.' || c == '-';
        if (!ok) return false;
    }
    return true;
}

Status parse_model_entry(const json::Value& v, size_t index, ModelEntry& out) {
    const std::string ctx = "models[" + std::to_string(index) + "]";
    if (!v.is_object()) return Status{StatusCode::Malformed, ctx + " is not an object"};

    Obj o(v, ctx);

    o.str_req("id", out.id);
    if (!o.failed() && !is_valid_model_id(out.id)) {
        o.fail("id", "must be 1-64 characters from [A-Za-z0-9_.-]");
    }

    o.str_req("display_name", out.display_name);

    std::string interpreter;
    if (o.str_req("interpreter", interpreter)) {
        std::filesystem::path p = path_from_utf8(interpreter);
        if (p.empty()) {
            o.fail("interpreter", "is empty or is not well-formed UTF-8");
        } else if (!p.is_absolute()) {
            // plan.md §5.1's whole point is that different models run under different, non-default
            // interpreters. Resolving through PATH would silently pick whichever python.exe
            // happened to be first, which is the one failure mode this manifest exists to prevent.
            o.fail("interpreter",
                   "must be an ABSOLUTE path to a python.exe (got \"" + interpreter +
                       "\"); a bare name would be resolved through PATH, which defeats the "
                       "point of a per-model interpreter");
        } else {
            out.interpreter = std::move(p);
        }
    }

    o.str_opt("module", out.module);
    o.strings_opt("args", out.args, 256, 0);

    std::string mode;
    if (o.str_req("streaming_mode", mode)) {
        proto::StreamingMode parsed{};
        if (!proto::streaming_mode_from_string(mode, parsed)) {
            o.fail("streaming_mode",
                   "must be \"native-streaming\", \"stateful-chunked\" or \"pseudo-streaming\" "
                   "(got \"" + mode + "\")");
        } else {
            out.streaming_mode = parsed;
        }
    }

    // The JSON key is "requires"; the member is `requires_` because `requires` is a C++20 keyword.
    // This is the single most likely place in the file to introduce a silent mismatch.
    o.strings_opt("requires", out.requires_, 64, 0);

    o.str_opt("notes", out.notes);
    o.bool_opt("enabled", out.enabled);

    if (const json::Value* env = o.member("env")) {
        if (!env->is_object()) {
            o.fail("env", "expected an object of NAME -> value strings");
        } else {
            for (size_t i = 0; i < env->size(); ++i) {
                const json::Value* value = env->value_at(i);
                std::string_view sv;
                if (!value || !value->get_string(sv)) {
                    o.fail("env", "value of \"" + env->key_at(i) + "\" is not a string");
                    break;
                }
                out.env.emplace_back(env->key_at(i), std::string(sv));
            }
        }
    }

    if (o.failed()) return Status{StatusCode::Malformed, o.error()};
    return Status::success();
}

// ─── The API key at rest (ServerSettings::api_key) ──────────────────────────────────────────
//
// DPAPI under the current user, then base64. Windows holds the master key and unlocks it with
// the user's logon, so there is no second secret for this program to keep, and the same file
// read by another user or on another machine simply fails to decrypt. The entropy string binds a
// blob to this purpose: a DPAPI blob lifted from some other program's settings will not decrypt
// here as a key.

constexpr char kApiKeyEntropy[] = "kvit-dictate speech service API key";

// Empty on failure; the caller says so.
std::string protect_api_key(std::string_view key) {
    DATA_BLOB in{static_cast<DWORD>(key.size()),
                 reinterpret_cast<BYTE*>(const_cast<char*>(key.data()))};
    DATA_BLOB entropy{static_cast<DWORD>(sizeof kApiKeyEntropy - 1),
                      reinterpret_cast<BYTE*>(const_cast<char*>(kApiKeyEntropy))};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"kvit-dictate", &entropy, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return {};
    }
    constexpr DWORD kFlags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    std::string b64;
    DWORD chars = 0;
    if (CryptBinaryToStringA(out.pbData, out.cbData, kFlags, nullptr, &chars) && chars != 0) {
        b64.resize(chars);
        if (CryptBinaryToStringA(out.pbData, out.cbData, kFlags, b64.data(), &chars)) {
            b64.resize(chars);  // the second call reports the length without the terminator
        } else {
            b64.clear();
        }
    }
    LocalFree(out.pbData);
    return b64;
}

bool unprotect_api_key(std::string_view b64, std::string& key) {
    key.clear();
    DWORD bytes = 0;
    if (!CryptStringToBinaryA(b64.data(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64,
                              nullptr, &bytes, nullptr, nullptr) ||
        bytes == 0) {
        return false;
    }
    std::vector<BYTE> blob(bytes);
    if (!CryptStringToBinaryA(b64.data(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64,
                              blob.data(), &bytes, nullptr, nullptr)) {
        return false;
    }
    DATA_BLOB in{bytes, blob.data()};
    DATA_BLOB entropy{static_cast<DWORD>(sizeof kApiKeyEntropy - 1),
                      reinterpret_cast<BYTE*>(const_cast<char*>(kApiKeyEntropy))};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                            &out)) {
        return false;
    }
    key.assign(reinterpret_cast<const char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return true;
}

// ─── Atomic file write ──────────────────────────────────────────────────────────────────────

// RAII, because every path out of write_file_atomic() — including the failure paths — must close
// the handle, and a CloseHandle at the bottom of a function with five early returns closes it on
// exactly one of them.
class FileHandle {
public:
    explicit FileHandle(HANDLE h) noexcept : h_(h) {}
    ~FileHandle() {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    }
    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;

    [[nodiscard]] bool valid() const noexcept { return h_ != INVALID_HANDLE_VALUE; }
    [[nodiscard]] HANDLE get() const noexcept { return h_; }
    void close() noexcept {
        if (h_ != INVALID_HANDLE_VALUE) {
            CloseHandle(h_);
            h_ = INVALID_HANDLE_VALUE;
        }
    }

private:
    HANDLE h_;
};

Status write_file_atomic(const std::filesystem::path& file, const std::string& bytes) {
    std::error_code ec;
    if (file.has_parent_path()) {
        std::filesystem::create_directories(file.parent_path(), ec);
        if (ec) {
            return Status{StatusCode::OsError,
                          "could not create " + path_to_utf8(file.parent_path()) + ": " +
                              ec.message()};
        }
    }

    // The temp file must live in the SAME directory as the target: MoveFileEx can only be atomic
    // within one volume, and %TEMP% is frequently on a different one.
    std::filesystem::path tmp = file;
    tmp += L".tmp-" + std::to_wstring(GetCurrentProcessId());

    {
        FileHandle h(CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!h.valid()) {
            return Status{StatusCode::OsError, "could not create " + path_to_utf8(tmp),
                          GetLastError()};
        }
        const char* p = bytes.data();
        DWORD remaining = static_cast<DWORD>(bytes.size());
        while (remaining > 0) {
            DWORD written = 0;
            if (!WriteFile(h.get(), p, remaining, &written, nullptr) || written == 0) {
                const DWORD err = GetLastError();
                h.close();
                DeleteFileW(tmp.c_str());
                return Status{StatusCode::OsError, "write to " + path_to_utf8(tmp) + " failed",
                              err};
            }
            p += written;
            remaining -= written;
        }
        // Without this the rename below can publish a file whose contents are still only in the
        // cache. A crash between the two would then leave a settings.json of the right length and
        // the wrong (or zero) contents — precisely the outcome the atomic write exists to avoid.
        if (!FlushFileBuffers(h.get())) {
            const DWORD err = GetLastError();
            h.close();
            DeleteFileW(tmp.c_str());
            return Status{StatusCode::OsError, "flush of " + path_to_utf8(tmp) + " failed", err};
        }
    }

    if (!MoveFileExW(tmp.c_str(), file.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = GetLastError();
        DeleteFileW(tmp.c_str());
        return Status{StatusCode::OsError, "could not replace " + path_to_utf8(file), err};
    }
    return Status::success();
}

Result<std::string> read_file(const std::filesystem::path& file, size_t max_bytes) {
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) {
        return Status{StatusCode::NotFound, path_to_utf8(file) + " does not exist"};
    }
    const uintmax_t size = std::filesystem::file_size(file, ec);
    if (ec) {
        return Status{StatusCode::OsError, "could not stat " + path_to_utf8(file)};
    }
    if (size > max_bytes) {
        return Status{StatusCode::Malformed,
                      path_to_utf8(file) + " is " + std::to_string(size) +
                          " bytes, above the " + std::to_string(max_bytes) + " byte limit"};
    }

    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return Status{StatusCode::OsError, "could not open " + path_to_utf8(file)};
    }
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        return Status{StatusCode::OsError, "read of " + path_to_utf8(file) + " failed"};
    }

    // A BOM is not part of the JSON grammar and json.h rejects it. Notepad writes one; the user
    // editing models.json by hand should not have to know that.
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF) {
        bytes.erase(0, 3);
    }
    return bytes;
}

std::filesystem::path known_folder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    // KF_FLAG_CREATE: on a fresh profile the folder may not exist yet, and a settings path under a
    // directory that does not exist is a save failure the user cannot act on.
    const HRESULT hr = SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &raw);
    std::filesystem::path result;
    if (SUCCEEDED(hr) && raw) result = raw;
    if (raw) CoTaskMemFree(raw);
    return result;
}

// Match the executable name reported by the injector. Leave non-ASCII UTF-8 bytes intact.
void lowercase_app_name(std::string& name) {
    for (char& c : name) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
}

}  // namespace

// ═══════════════════════════════════════════════════════════════════════════════════════════
//  models.json
// ═══════════════════════════════════════════════════════════════════════════════════════════

bool ModelEntry::interpreter_available() const { return file_exists(interpreter); }

const ModelEntry* ModelManifest::find(std::string_view id) const {
    for (const ModelEntry& e : models) {
        if (e.id == id) return &e;
    }
    return nullptr;
}

Result<ModelManifest> parse_model_manifest(std::string_view json_text) {
    json::Value root;
    json::Error jerr;
    json::Options opts;
    opts.max_bytes = kManifestMaxBytes;

    if (!json::parse_object(json_text, root, jerr, opts)) {
        std::string msg = "models.json is not a valid JSON object: ";
        msg += json::to_string(jerr.code);
        msg += " at byte " + std::to_string(jerr.offset);
        if (!jerr.detail.empty()) msg += " (" + jerr.detail + ")";
        return Status{StatusCode::Malformed, std::move(msg)};
    }

    ModelManifest m;

    const json::Value* schema = root.find("schema");
    int64_t schema_value = 0;
    if (!schema || !schema->get_int(schema_value)) {
        return Status{StatusCode::Malformed,
                      "models.json: \"schema\" is required and must be an integer"};
    }
    if (schema_value != kModelManifestSchema) {
        // Refused rather than best-effort parsed. A future schema may give an existing key a new
        // meaning, and launching a child under an interpreter chosen by a misread manifest is a
        // worse outcome than refusing to launch at all.
        return Status{StatusCode::Malformed,
                      "models.json: schema " + std::to_string(schema_value) +
                          " is not supported; this build understands schema " +
                          std::to_string(kModelManifestSchema)};
    }
    m.schema = static_cast<int>(schema_value);

    {
        Obj top(root, "models.json");
        top.str_opt("default_model", m.default_model);
        if (top.failed()) return Status{StatusCode::Malformed, top.error()};
    }

    const json::Value* models = root.find("models");
    if (!models || !models->is_array()) {
        return Status{StatusCode::Malformed, "models.json: \"models\" must be an array"};
    }

    for (size_t i = 0; i < models->size(); ++i) {
        const json::Value* entry = models->at(i);
        if (!entry) continue;
        ModelEntry parsed;
        Status st = parse_model_entry(*entry, i, parsed);
        if (!st.is_ok()) return st;
        if (m.find(parsed.id) != nullptr) {
            return Status{StatusCode::Malformed,
                          "models.json: duplicate model id \"" + parsed.id + "\""};
        }
        m.models.push_back(std::move(parsed));
    }

    if (m.models.empty()) {
        return Status{StatusCode::Malformed, "models.json: \"models\" is empty"};
    }

    if (!m.default_model.empty() && m.find(m.default_model) == nullptr) {
        return Status{StatusCode::Malformed, "models.json: default_model \"" + m.default_model +
                                                 "\" names no entry in \"models\""};
    }

    return m;
}

Result<ModelManifest> load_model_manifest(const std::filesystem::path& file) {
    Result<std::string> bytes = read_file(file, kManifestMaxBytes);
    if (!bytes) return bytes.status();

    Result<ModelManifest> parsed = parse_model_manifest(*bytes);
    if (!parsed) {
        // Prefix the path: "models.json: ..." is ambiguous the moment there is one beside the
        // executable and one in the source tree.
        return Status{parsed.status().code(),
                      path_to_utf8(file) + " — " + parsed.status().message()};
    }
    return parsed;
}

std::string serialize_model_manifest(const ModelManifest& m) {
    json::Value root = json::Value::object();
    put_u64(root, "schema", static_cast<uint64_t>(m.schema));
    put_str(root, "default_model", m.default_model);

    json::Value models = json::Value::array();
    for (const ModelEntry& e : m.models) {
        json::Value o = json::Value::object();
        put_str(o, "id", e.id);
        put_str(o, "display_name", e.display_name);
        put_str(o, "interpreter", path_to_utf8(e.interpreter));
        put_str(o, "module", e.module);
        put_strings(o, "args", e.args);
        put_str(o, "streaming_mode", proto::to_string(e.streaming_mode));
        put_strings(o, "requires", e.requires_);  // JSON key "requires", member `requires_`

        json::Value env = json::Value::object();
        for (const auto& kv : e.env) put_str(env, kv.first.c_str(), kv.second);
        o.set("env", std::move(env));

        put_str(o, "notes", e.notes);
        put_bool(o, "enabled", e.enabled);
        models.push_back(std::move(o));
    }
    root.set("models", std::move(models));

    return json::serialize_pretty(root, 2);
}

Status check_model_launchable(const ModelManifest& m, std::string_view model_id) {
    if (model_id.empty()) {
        return Status{StatusCode::InvalidArgument, "no model is selected"};
    }
    const ModelEntry* e = m.find(model_id);
    if (!e) {
        return Status{StatusCode::NotFound, "models.json lists no model with id \"" +
                                                std::string(model_id) + "\""};
    }
    if (!e->enabled) {
        return Status{StatusCode::Unavailable,
                      "model \"" + e->display_name + "\" is disabled in models.json"};
    }
    if (!e->interpreter_available()) {
        // The clear error the task asks for, assembled once here so every caller reports the same
        // thing: which model, which absolute path, and what would have to be installed. plan.md
        // §1.9 forbids doing anything about it automatically — no download, no pip install — so
        // the only useful response is an accurate sentence.
        std::string msg = "model \"" + e->display_name + "\" cannot start: its interpreter " +
                          path_to_utf8(e->interpreter) + " does not exist.";
        if (!e->requires_.empty()) {
            msg += " That environment needs:";
            for (size_t i = 0; i < e->requires_.size(); ++i) {
                msg += (i == 0 ? " " : ", ");
                msg += e->requires_[i];
            }
            msg += ".";
        }
        msg +=
            " Create it yourself (plan.md §5.2 creates environments lazily and per backend); "
            "kvit-dictate never installs or downloads anything at runtime.";
        return Status{StatusCode::NotFound, std::move(msg)};
    }
    return Status::success();
}

// ═══════════════════════════════════════════════════════════════════════════════════════════
//  Settings
// ═══════════════════════════════════════════════════════════════════════════════════════════
//
// ─── settings.json — schema version 1 ───────────────────────────────────────────────────────
//
//   {
//     "schema": 1,
//     "model_id": "mock",
//     "hotkey": "Win+Y",                                  // HotkeySpec::to_display_string()
//     "push_to_talk": false,                              // true: hold to talk, release types it in
//     "lips": { "hotkey": "Win+J",                        // "" is none; the app needs the download too
//               "pause_ms": 1000, "keep_loaded": true, "camera_id": "",
//               "use_personal": true, "personal_session": "" },
//     "session":   { "endpoint_silence_ms": 800,          // plan.md §1.6 — ends an UTTERANCE
//                    "session_silence_ms": 120000,        //            — ends the SESSION
//                    "session_silence_never": false,
//                    "activation_grace_ms": 250 },
//     "stability": { "hypotheses_n": 2, "retract_clusters_m": 3, "hold_ms_t": 200,
//                    "honour_server_stable_bytes": true },
//     "cadence":   { "mode": "immediate", "ms": 0 },      // flush timing only, never eligibility
//     "inject":    { "method": "SendInput", "chars_per_batch": 32, "inter_batch_delay_us": 1000,
//                    "paste_settle_ms": 60, "refuse_password_fields": true,
//                    "refuse_elevated_targets": true, "paste_ctrl_shift_v_default": false },
//     "app_policies": [ { "process_name": "windowsterminal.exe", "method": "Clipboard",
//                         "use_ctrl_shift_v": true, "supported": true, "note": "" } ],
//     "anchor":    { "min_confidence": 0.5, "below_threshold": "floating-pill", ... },
//     "editing":   { "enabled": true, "mouse": true,      // docs/editing.md §12
//                    "on_foreign_key": "ignore", "commit_key": "enter" },
//     "overlay":   { "mode": "inline", "theme": "system",   // system | light | dark | custom
//                    "hide_from_capture": true,
//                    "font_family": "Segoe UI", "font_size_dip": 14.0,
//                    "color_pending": "#FF3C3C3C", ... },   // read only under theme "custom"
//     "audio_device_id": "",
//     "privacy":   { "log_level": "info", "diagnostics_file_enabled": false, "log_dir": "",
//                    "crash_recovery": false,
//                    "keep_last_submission": false,
//                    "corpus": { "enabled": false, "dir": "", "max_bytes": 8589934592,
//                                "max_age_days": 0, "video": false, "lip_recording": "off" },
//                    "transcript": { "enabled": false, "file": "", "max_bytes": 1048576,
//                                    "max_age_days": 7 } },
//     "start_with_windows": false,
//     "check_for_updates": true,                           // updater.h; asks, never installs
//     "context":   { "send": true, "terms": [ "llama.cpp", "Qwen3" ] },
//     "affix":     { "prefix": "[dictated: ", "suffix": "]" },  // put around the text, empty by
//                                                              // default; applied at injection
//     "normalizer":{ "enabled": false,                     // normalizer.h; off by default
//                    "url": "http://your-gpu-box.lan:10301/v1/text/normalize",
//                    "timeout_ms": 3000, "max_bytes": 4000,
//                    "styling": "semi-formal", "structure": "prose",
//                    "context": "general" }
//   }
//
// **Cadence is a sibling of stability, not a member of it**, even though StabilityParams carries
// both. The nesting is deliberate: plan.md §1.4 separates eligibility from cadence, and a file in
// which `cadence` sits inside `stability` invites exactly the merge the plan spent a revision
// undoing.

std::string TextAffix::wrap(std::string_view dictated) const {
    // Nothing said, nothing wrapped. The alternative — emitting "[dictated: ]" for a session
    // that produced no words — puts a marker into the document announcing text that is not
    // there, which is worse than the empty injection this program already does nothing about.
    if (dictated.empty()) return std::string{dictated};
    std::string out;
    out.reserve(prefix.size() + dictated.size() + suffix.size());
    out += prefix;
    out += dictated;
    out += suffix;
    return out;
}

void Settings::normalise() {
    if (corpus.enabled || corpus.saves_lips()) corpus.dir = recordings_directory();
    if (!corpus.enabled || lips.camera_id.empty()) corpus.video = false;

    // A `ws://` or `wss://` address in Local mode is never meaningful: `kvit-asrd` speaks
    // `/v1/audio/transcriptions` over HTTP and nothing else. It is what a settings file from
    // before the `protocol` mode was removed holds (ServerMode), and it is dropped rather than
    // refused, so that file still loads: the app then has no address and asks for one, as on a
    // first run.
    if (server.mode == ServerMode::Local && is_websocket_url(server.url)) {
        server.url.clear();
    }

    // The settings file is the single source; SessionConfig::context is derived. One place to
    // edit, one place to read.
    session.context = context_terms;
    session.send_context = send_context && !context_terms.empty();

    // Defensive clamps against the protocol's own limits (docs/protocol.md §6.1). validate()
    // reports these as errors so the user sees them; this clamp exists so that a Settings built
    // programmatically — by the bench harness, say — can never produce an illegal `start`.
    if (session.context.size() > proto::kMaxContextItems) {
        session.context.resize(proto::kMaxContextItems);
    }
    session.context.erase(
        std::remove_if(session.context.begin(), session.context.end(),
                       [](const std::string& s) {
                           return s.empty() || s.size() > proto::kMaxContextItemBytes;
                       }),
        session.context.end());

    // plan.md §1.9 is a promise about *persistence*, so the transcript file only gets a path when
    // the user has actually opted in. An unconditional default path would put a filename in the
    // settings file that reads like a file that exists.
    if (transcript.enabled && transcript.file.empty()) {
        transcript.file = log_directory() / L"transcript.log";
    }

    if (overlay_style.font_family.empty()) overlay_style.font_family = "Segoe UI";

    // Check the saved mode first. Switching to an editable preview must never turn on
    // remote text cleanup that was inactive under an older typing mode.
    if (server.mode == ServerMode::ThisPc || stability.cadence != Cadence::EndOfSession)
        normalizer.enabled = false;

    // Voice and lip reading both keep the text editable until the session ends.
    // Older files can request inline text, a hidden preview or just a listening icon.
    stability.cadence = Cadence::EndOfSession;
    stability.cadence_ms = 0;
    editing.enabled = true;
    overlay_mode = OverlayMode::FloatingPill;

    // Derived, exactly as `session.context` is: the terms the user maintains for the recogniser
    // are the terms the rewriter may not lose. One list to edit, two things protected.
    normalizer.protect_terms = context_terms;

    // The commit key is offered as "enter" and nothing else. A file that names some other key
    // still round-trips, but a file that names *no* key would silently disable the one gesture
    // that ends a composing session.
    if (editing.commit_vk == 0) editing.commit_vk = vk::kReturn;

    // One press cannot start two things. Voice keeps its keys, because it had them first.
    if (lips.hotkey.vk != 0 && lips.hotkey.same_keys(hotkey)) {
        lips.hotkey = first_run_lip_hotkey();
        if (lips.hotkey.same_keys(hotkey)) lips.hotkey = HotkeySpec{};
    }
    lips.hotkey.push_to_talk = hotkey.push_to_talk;
}

// ─── What each input makes of the settings ──────────────────────────────────────────────────

SessionConfig Settings::session_in_effect(InputKind kind) const {
    SessionConfig config = session;
    if (kind == InputKind::Lips) config.endpoint_silence_ms = lips.pause_ms;
    return config;
}

// ─── ServerMode (openai-translator.md §4.6) ─────────────────────────────────────────────────

const char* to_string(ServerMode m) noexcept {
    switch (m) {
        case ServerMode::Local:  return "local";
        case ServerMode::ThisPc: return "this-pc";
    }
    return "local";
}

bool server_mode_from_string(std::string_view s, ServerMode& out) noexcept {
    if (s == "local") {
        out = ServerMode::Local;
        return true;
    }
    // The removed mode (ServerMode), from a file written before it went. Read as Local.
    if (s == "protocol") {
        out = ServerMode::Local;
        return true;
    }
    if (s == "this-pc") {
        out = ServerMode::ThisPc;
        return true;
    }
    return false;
}

std::string validate_speech_service_url(std::string_view url) {
    if (url.empty()) return {};  // the first-run state, not an error

    // Case-insensitive on the scheme only. A locale-aware fold is deliberately not used, for the
    // reason normalizer.cpp gives: the Turkish dotless i in a comparison whose job is to be
    // predictable.
    std::string lower;
    lower.reserve(url.size());
    for (const char c : url) {
        const auto u = static_cast<unsigned char>(c);
        lower.push_back(u < 0x80 ? static_cast<char>(std::tolower(u)) : c);
    }
    if (lower.rfind("ws://", 0) == 0 || lower.rfind("wss://", 0) == 0) {
        return "WebSocket addresses aren't supported. Use http:// or https://.";
    }
    if (lower.rfind("http://", 0) != 0 && lower.rfind("https://", 0) != 0) {
        return "Start the address with http:// or https://.";
    }

    // The characters that would have to be quoted onto `kvit-asrd --service`. Rejected here, in
    // the dialog, rather than at spawn time: the user is looking at the field now.
    for (const char c : url) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) return "the address contains a control character";
        if (c == ' ' || c == '\t') return "the address contains a space";
        if (c == '"' || c == '\'' || c == '`') return "the address contains a quote character";
    }

    // Structure, borrowed from the same WinHTTP parser the translator uses, so the dialog and
    // the child agree about what is well formed.
    const Result<ParsedServerUrl> parsed = parse_server_url(utf8::to_utf16_or_empty(std::string(url)));
    if (!parsed) return parsed.status().message();
    return {};
}

std::string validate_api_key(std::string_view key, std::string_view url) {
    if (!key.empty() && !url.empty()) {
        const auto parsed = parse_server_url(utf8::to_utf16_or_empty(std::string(url)));
        if (!parsed || (!parsed->secure && parsed->host != L"localhost" &&
                        parsed->host != L"127.0.0.1" && parsed->host != L"::1"))
            return "Use HTTPS before sending an API key to another computer.";
    }
    if (key.size() > 1024) return "the API key is longer than 1024 characters";
    for (const char c : key) {
        const auto u = static_cast<unsigned char>(c);
        if (u <= 0x20 || u >= 0x7F) {
            return "the API key contains a space, a line break or a non-ASCII character";
        }
    }
    return {};
}

bool is_websocket_url(std::string_view url) noexcept {
    std::string lower;
    lower.reserve(url.size());
    for (const char c : url) {
        const auto u = static_cast<unsigned char>(c);
        lower.push_back(u < 0x80 ? static_cast<char>(std::tolower(u)) : c);
    }
    return lower.rfind("ws://", 0) == 0 || lower.rfind("wss://", 0) == 0;
}

Status Settings::validate() const {
    if (schema != kSettingsSchema) {
        return Status{StatusCode::Malformed,
                      "settings schema " + std::to_string(schema) + " is not supported; this "
                      "build understands schema " + std::to_string(kSettingsSchema)};
    }

    // plan.md §1.4: the speculative mode "is named unsafe, excluded from defaults, and never
    // shipped". It knowingly commits ahead of stability, i.e. it knowingly corrupts documents, so
    // the settings loader refuses it outright rather than honouring it. The bench harness sets
    // StabilityParams directly and never comes through here.
    if (stability.speculative_unsafe) {
        return Status{StatusCode::Unsupported,
                      "stability.speculative_unsafe is a bench-harness-only mode that commits "
                      "text ahead of stability (plan.md §1.4). It is never enabled from a "
                      "settings file."};
    }

    if (hotkey.vk == 0) {
        return Status{StatusCode::InvalidArgument, "hotkey: no key is bound"};
    }

    // Bounded rather than clamped, because a marker that was silently truncated would be typed
    // into the document half-written — an unclosed bracket is exactly the failure the suffix
    // exists to avoid — and the user would have no way to tell why.
    if (affix.prefix.size() > kMaxAffixBytes || affix.suffix.size() > kMaxAffixBytes) {
        return Status{StatusCode::InvalidArgument,
                      "affix.prefix and affix.suffix are limited to " +
                          std::to_string(kMaxAffixBytes) + " bytes each; this text is typed "
                          "into the document on every session"};
    }

    // normalizer.h owns its own rules; this is the one call site. The cadence is passed in
    // rather than read there, so that normalizer.h stays free of commit_engine.h and the rule
    // reads where it is enforced. normalise() has already forced `enabled` off under any other
    // cadence, so the cadence check below can only fire for a Settings built programmatically —
    // which is exactly the case that should not be able to skip it.
    if (const Status st =
            normalizer.validate(stability.cadence == Cadence::EndOfSession);
        !st.ok()) {
        return st;
    }

    // The endpoint timer ends an utterance; the session timer ends the session. They are unrelated
    // (plan.md §1.6) and the only relationship worth enforcing is that an endpoint longer than the
    // session timeout can never fire, which is a configuration that silently does nothing.
    if (session.endpoint_silence_ms < 100 || session.endpoint_silence_ms > 10000) {
        return Status{StatusCode::InvalidArgument,
                      "session.endpoint_silence_ms must be between 100 and 10000 (default 800)"};
    }
    if (lips.pause_ms < 500 || lips.pause_ms > 10000) {
        return Status{StatusCode::InvalidArgument,
                      "lips.pause_ms must be between 500 and 10000 (default 1000)"};
    }
    if (!session.session_silence_never) {
        if (session.session_silence_ms < 1000 || session.session_silence_ms > 24u * 3600u * 1000u) {
            return Status{StatusCode::InvalidArgument,
                          "session.session_silence_ms must be between 1000 and 86400000, or use "
                          "session_silence_never (plan.md §1.6 permits `never`)"};
        }
        if (session.session_silence_ms < session.endpoint_silence_ms) {
            return Status{StatusCode::InvalidArgument,
                          "session.session_silence_ms is below endpoint_silence_ms: the session "
                          "would end before an utterance could ever finish"};
        }
        if (session.session_silence_ms < lips.pause_ms) {
            return Status{StatusCode::InvalidArgument,
                          "The lip reading pause must fit within the time set for Stop listening."};
        }
    }

    if (stability.hypotheses_n < 1 || stability.hypotheses_n > 8) {
        return Status{StatusCode::InvalidArgument, "stability.hypotheses_n must be 1..8 (N)"};
    }
    if (stability.retract_clusters_m > 64) {
        return Status{StatusCode::InvalidArgument, "stability.retract_clusters_m must be 0..64 (M)"};
    }
    if (stability.hold_ms_t > 5000) {
        return Status{StatusCode::InvalidArgument, "stability.hold_ms_t must be 0..5000 ms (T)"};
    }
    if (stability.cadence == Cadence::Periodic &&
        (stability.cadence_ms < 50 || stability.cadence_ms > 5000)) {
        return Status{StatusCode::InvalidArgument,
                      "cadence.ms must be 50..5000 when cadence.mode is \"periodic\""};
    }

    // An empty URL is legal and is the first-run state (docs/protocol.md §10.6). A URL that is
    // *present and malformed* is not: it would fail at connect time, in the tray, minutes after
    // the dialog that accepted it closed.
    //
    // In This PC mode the URL is not used — it is what the user typed before switching, kept so
    // switching back restores it — so it is not judged.
    if (!server.url.empty() && server.mode == ServerMode::Local) {
        if (const std::string why = validate_speech_service_url(server.url); !why.empty()) {
            return Status{StatusCode::InvalidArgument, "server.url: " + why};
        }
    }
    if (const std::string why = validate_api_key(server.api_key); !why.empty()) {
        return Status{StatusCode::InvalidArgument, "server.api_key: " + why};
    }
    if (server.reconnect_max_ms < server.reconnect_initial_ms) {
        return Status{StatusCode::InvalidArgument,
                      "server.reconnect_max_ms must not be below reconnect_initial_ms"};
    }

    if (inject.chars_per_batch == 0 || inject.chars_per_batch > 4096) {
        return Status{StatusCode::InvalidArgument, "inject.chars_per_batch must be 1..4096"};
    }
    if (inject.paste_settle_ms > 5000) {
        return Status{StatusCode::InvalidArgument, "inject.paste_settle_ms must be 0..5000"};
    }
    for (const AppPolicy& p : app_policies) {
        if (p.process_name.empty()) {
            return Status{StatusCode::InvalidArgument,
                          "app_policies: an entry has an empty process_name"};
        }
    }

    if (anchor.min_confidence < 0.0f || anchor.min_confidence > 1.0f) {
        return Status{StatusCode::InvalidArgument, "anchor.min_confidence must be 0.0..1.0"};
    }
    if (overlay_style.font_size_dip < 6.0f || overlay_style.font_size_dip > 96.0f) {
        return Status{StatusCode::InvalidArgument, "overlay.font_size_dip must be 6..96"};
    }

    if (context_terms.size() > proto::kMaxContextItems) {
        return Status{StatusCode::InvalidArgument,
                      "context.terms holds " + std::to_string(context_terms.size()) +
                          " entries; docs/protocol.md §6.1 allows at most " +
                          std::to_string(proto::kMaxContextItems)};
    }
    for (const std::string& t : context_terms) {
        if (t.size() > proto::kMaxContextItemBytes) {
            return Status{StatusCode::InvalidArgument,
                          "context.terms: \"" + t.substr(0, 32) + "…\" exceeds " +
                              std::to_string(proto::kMaxContextItemBytes) + " bytes"};
        }
    }

    if (transcript.enabled) {
        if (transcript.max_bytes == 0 || transcript.max_age_days == 0) {
            // plan.md §1.9 says transcript logging is "retention-bounded". An unbounded switch
            // dressed as a bound is worse than no switch.
            return Status{StatusCode::InvalidArgument,
                          "privacy.transcript: retention must be bounded — max_bytes and "
                          "max_age_days must both be greater than zero (plan.md §1.9)"};
        }
    }

    return Status::success();
}

// ─── The silence timers in words (settings.h) ───────────────────────────────────────────────

std::string describe_duration_ms(uint32_t ms) {
    const auto plural = [](uint64_t n, const char* unit) {
        return std::to_string(n) + " " + unit + (n == 1 ? "" : "s");
    };
    constexpr uint32_t kMinute = 60u * 1000u;
    constexpr uint32_t kHour = 60u * kMinute;
    if (ms >= kHour && ms % kHour == 0) return plural(ms / kHour, "hour");
    if (ms >= kMinute && ms % kMinute == 0) return plural(ms / kMinute, "minute");
    if (ms % 1000 == 0) return plural(ms / 1000, "second");
    // A fraction of a second: the milliseconds as decimals, trailing zeros dropped. Always
    // "seconds", as English says "0.8 seconds" and "1.5 seconds".
    char frac[4];
    std::snprintf(frac, sizeof frac, "%03u", static_cast<unsigned>(ms % 1000));
    std::string digits = frac;
    while (!digits.empty() && digits.back() == '0') digits.pop_back();
    return std::to_string(ms / 1000) + "." + digits + " seconds";
}

std::vector<uint32_t> duration_choices(const uint32_t* presets, size_t count, uint32_t current) {
    std::vector<uint32_t> out(presets, presets + count);
    if (std::find(out.begin(), out.end(), current) == out.end()) {
        out.insert(std::upper_bound(out.begin(), out.end(), current), current);
    }
    return out;
}

// ─── Diagnostic logging, vocabulary and speech selection ───────────────────────────────────

void set_diagnostic_log(Settings& s, bool on) {
    s.diagnostics_file_enabled = on;
    if (on && s.log_level == log::Level::Off) s.log_level = log::Level::Info;
}

void set_vocabulary(Settings& s, std::vector<std::string> terms) {
    if (!terms.empty()) s.send_context = true;
    s.context_terms = std::move(terms);
}

ServerMode speech_choice_shown(const ServerSettings& server) {
    return server.configured() ? server.mode : ServerMode::ThisPc;
}

// ─── Paths ──────────────────────────────────────────────────────────────────────────────────

std::string suggested_settings_file_name(const Settings& s) {
    // The host: after the scheme, up to the port, path or query.
    std::string_view url = s.server.url;
    if (const size_t scheme = url.find("://"); scheme != std::string_view::npos) {
        url.remove_prefix(scheme + 3);
    }
    if (const size_t at = url.find('@'); at != std::string_view::npos) url.remove_prefix(at + 1);
    std::string name(url.substr(0, url.find_first_of(":/?#")));

    // The model's last path segment: `qwen/qwen3-asr-1.7b` says the same as `qwen3-asr-1.7b`.
    std::string_view model = s.server.model;
    if (const size_t slash = model.find_last_of('/'); slash != std::string_view::npos) {
        model.remove_prefix(slash + 1);
    }
    if (!model.empty()) {
        if (!name.empty()) name += ' ';
        name += model;
    }
    if (name.empty()) return "settings";

    for (char& c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || std::strchr("<>:\"/\\|?*", c) != nullptr) c = '_';
    }
    return name;
}

std::filesystem::path default_settings_path() {
    std::filesystem::path base = known_folder(FOLDERID_LocalAppData);
    if (base.empty()) return {};
    return base / L"kvit-dictate" / L"settings.json";
}

std::filesystem::path Settings::log_directory() const {
    return log_dir.empty() ? default_settings_path().parent_path() / L"logs" : log_dir;
}

std::filesystem::path Settings::recordings_directory() const {
    return corpus.dir.empty() ? default_settings_path().parent_path() / L"corpus" : corpus.dir;
}

log::Config Settings::diagnostic_log() const {
    log::Config cfg;
    cfg.level = log_level;
    if (diagnostics_file_enabled) cfg.file = log_directory() / L"kvit-dictate.log";
    return cfg;
}

void Settings::set_storage_folder(const std::filesystem::path& folder) {
    log_dir = folder.empty() ? folder : folder / L"logs";
    corpus.dir = folder.empty() ? folder : folder / L"corpus";
    if (transcript.enabled || !transcript.file.empty()) transcript.file = log_directory() / L"transcript.log";
}

std::filesystem::path executable_directory() {
    // GetModuleFileNameW's failure mode is a truncated path with ERROR_INSUFFICIENT_BUFFER and no
    // null terminator on some Windows versions, so the buffer grows until the call fits rather
    // than trusting MAX_PATH — long paths are ordinary on a machine with a deep source tree.
    std::vector<wchar_t> buf(MAX_PATH);
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1) {
            std::filesystem::path p(buf.data(), buf.data() + n);
            return p.parent_path();
        }
        if (buf.size() >= 32768) return {};  // the Win32 path ceiling; stop rather than spin
        buf.resize(buf.size() * 2);
    }
}

// ─── Settings serialisation ─────────────────────────────────────────────────────────────────

std::string serialize_settings(const Settings& s) {
    json::Value root = json::Value::object();
    put_u64(root, "schema", static_cast<uint64_t>(s.schema));
    put_str(root, "model_id", s.model_id);
    put_str(root, "hotkey", s.hotkey.to_display_string());
    // A sibling key rather than part of the spelling: `hotkey` names the keys and has to survive
    // HotkeySpec::parse() unchanged, which is only true while it says nothing about the gesture.
    put_bool(root, "push_to_talk", s.hotkey.push_to_talk);

    {
        // Always written, even when empty. A key that is present and blank says "there is no
        // server yet"; an absent key would be indistinguishable from a settings file written by
        // an older build, and the first-run path needs to tell those apart.
        json::Value o = json::Value::object();
        // `mode` is new and `kSettingsSchema` is deliberately NOT bumped for it: every settings
        // file written without it reads as Local (see ServerMode), and a bump would make those
        // files unreadable for a field that needs no migration dialog.
        put_str(o, "mode", to_string(s.server.mode));
        put_str(o, "url", s.server.url);
        put_str(o, "model", s.server.model);
        // Written only when there is a key, so a file without one is byte-for-byte what it was.
        // Never the key itself: see ServerSettings::api_key. DPAPI salts every call, so this is
        // the one field whose serialisation is not a fixed point — the *key* round-trips, the
        // bytes do not.
        if (!s.server.api_key.empty()) {
            std::string blob = protect_api_key(s.server.api_key);
            if (blob.empty()) {
                KD_LOG_ERROR("the API key could not be encrypted (error %lu), so it was not saved",
                             GetLastError());
            } else {
                put_str(o, "api_key_dpapi", std::move(blob));
            }
        }
        put_bool(o, "live_preview", s.server.live_preview);
        put_u64(o, "connect_timeout_ms", s.server.connect_timeout_ms);
        put_u64(o, "reconnect_initial_ms", s.server.reconnect_initial_ms);
        put_u64(o, "reconnect_max_ms", s.server.reconnect_max_ms);
        root.set("server", std::move(o));
    }

    {
        json::Value o = json::Value::object();
        put_str(o, "hotkey", s.lips.hotkey.vk == 0 ? std::string() : s.lips.hotkey.to_display_string());
        put_u64(o, "pause_ms", s.lips.pause_ms);
        put_bool(o, "keep_loaded", s.lips.keep_loaded);
        put_str(o, "camera_id", s.lips.camera_id);
        put_bool(o, "use_personal", s.lips.use_personal);
        put_str(o, "personal_session", s.lips.personal_session);
        root.set("lips", std::move(o));
    }

    {
        json::Value o = json::Value::object();
        put_u64(o, "endpoint_silence_ms", s.session.endpoint_silence_ms);
        put_u64(o, "session_silence_ms", s.session.session_silence_ms);
        put_bool(o, "session_silence_never", s.session.session_silence_never);
        put_u64(o, "activation_grace_ms", s.session.activation_grace_ms);
        root.set("session", std::move(o));
    }
    {
        json::Value o = json::Value::object();
        put_u64(o, "hypotheses_n", s.stability.hypotheses_n);
        put_u64(o, "retract_clusters_m", s.stability.retract_clusters_m);
        put_u64(o, "hold_ms_t", s.stability.hold_ms_t);
        put_bool(o, "honour_server_stable_bytes", s.stability.honour_server_stable_bytes);
        root.set("stability", std::move(o));
    }
    {
        json::Value o = json::Value::object();
        put_str(o, "mode",
                enum_to_text(kCadences, static_cast<int>(s.stability.cadence), "immediate"));
        put_u64(o, "ms", s.stability.cadence_ms);
        root.set("cadence", std::move(o));
    }
    {
        json::Value o = json::Value::object();
        put_str(o, "method", to_string(s.inject.method));
        put_u64(o, "chars_per_batch", s.inject.chars_per_batch);
        put_u64(o, "inter_batch_delay_us", s.inject.inter_batch_delay_us);
        put_u64(o, "paste_settle_ms", s.inject.paste_settle_ms);
        put_bool(o, "refuse_password_fields", s.inject.refuse_password_fields);
        put_bool(o, "refuse_elevated_targets", s.inject.refuse_elevated_targets);
        put_bool(o, "paste_ctrl_shift_v_default", s.paste_ctrl_shift_v_default);
        root.set("inject", std::move(o));
    }
    {
        json::Value arr = json::Value::array();
        for (const AppPolicy& p : s.app_policies) {
            json::Value o = json::Value::object();
            put_str(o, "process_name", p.process_name);
            put_str(o, "method", to_string(p.method));
            put_bool(o, "use_ctrl_shift_v", p.use_ctrl_shift_v);
            put_bool(o, "supported", p.supported);
            put_str(o, "note", p.note);
            arr.push_back(std::move(o));
        }
        root.set("app_policies", std::move(arr));
    }
    {
        json::Value o = json::Value::object();
        put_f32(o, "min_confidence", s.anchor.min_confidence);
        put_str(o, "below_threshold",
                enum_to_text(kFallbacks, static_cast<int>(s.anchor.below_threshold),
                             "floating-pill"));
        put_f32(o, "source_switch_margin", s.anchor.source_switch_margin);
        put_u64(o, "stale_after_ms", s.anchor.stale_after_ms);
        put_u64(o, "capture_width", static_cast<uint64_t>(s.anchor.capture_width));
        put_u64(o, "capture_height", static_cast<uint64_t>(s.anchor.capture_height));
        put_u64(o, "after_frame_poll_ms", s.anchor.after_frame_poll_ms);
        put_u64(o, "after_frame_poll_interval_ms", s.anchor.after_frame_poll_interval_ms);
        put_u64(o, "diff_tolerance", static_cast<uint64_t>(s.anchor.diff_tolerance));
        root.set("anchor", std::move(o));
    }
    {
        json::Value o = json::Value::object();
        put_bool(o, "enabled", s.editing.enabled);
        put_bool(o, "mouse", s.editing.mouse);
        put_str(o, "on_foreign_key", to_string(s.editing.on_foreign_key));
        put_str(o, "commit_key", vk_setting_name(s.editing.commit_vk));
        root.set("editing", std::move(o));
    }
    {
        json::Value o = json::Value::object();
        put_str(o, "mode", enum_to_text(kOverlayModes, static_cast<int>(s.overlay_mode), "inline"));
        put_bool(o, "hide_from_capture", s.overlay_hide_from_capture);
        put_str(o, "theme",
                enum_to_text(kThemeModes, static_cast<int>(s.overlay_style.theme), "system"));
        put_str(o, "font_family", s.overlay_style.font_family);
        put_f32(o, "font_size_dip", s.overlay_style.font_size_dip);
        put_color(o, "color_pending", s.overlay_style.color_pending);
        put_color(o, "color_unstable", s.overlay_style.color_unstable);
        put_color(o, "color_background", s.overlay_style.color_background);
        put_color(o, "color_warning", s.overlay_style.color_warning);
        put_color(o, "color_border", s.overlay_style.color_border);
        put_f32(o, "corner_radius_dip", s.overlay_style.corner_radius_dip);
        put_f32(o, "padding_dip", s.overlay_style.padding_dip);
        put_f32(o, "max_width_dip", s.overlay_style.max_width_dip);
        root.set("overlay", std::move(o));
    }

    put_str(root, "audio_device_id", s.audio_device_id);

    {
        json::Value o = json::Value::object();
        put_str(o, "log_level", log::to_string(s.log_level));
        put_bool(o, "diagnostics_file_enabled", s.diagnostics_file_enabled);
        put_str(o, "log_dir", path_to_utf8(s.log_dir));
        put_bool(o, "crash_recovery", s.crash_recovery);
        put_bool(o, "keep_last_submission", s.keep_last_submission);
        json::Value c = json::Value::object();
        put_bool(c, "enabled", s.corpus.enabled);
        put_str(c, "lip_recording", enum_to_text(kLipRecordings, static_cast<int>(s.corpus.lips), "off"));
        put_bool(c, "video", s.corpus.video);
        put_str(c, "dir", path_to_utf8(s.corpus.dir));
        put_u64(c, "max_bytes", s.corpus.max_bytes);
        put_u64(c, "max_age_days", s.corpus.max_age_days);
        o.set("corpus", std::move(c));
        json::Value t = json::Value::object();
        put_bool(t, "enabled", s.transcript.enabled);
        put_str(t, "file", path_to_utf8(s.transcript.file));
        put_u64(t, "max_bytes", s.transcript.max_bytes);
        put_u64(t, "max_age_days", s.transcript.max_age_days);
        o.set("transcript", std::move(t));
        root.set("privacy", std::move(o));
    }

    put_bool(root, "start_with_windows", s.start_with_windows);
    put_bool(root, "check_for_updates", s.check_for_updates);

    {
        json::Value o = json::Value::object();
        put_bool(o, "send", s.send_context);
        put_strings(o, "terms", s.context_terms);
        root.set("context", std::move(o));
    }
    {
        json::Value o = json::Value::object();
        put_str(o, "prefix", s.affix.prefix);
        put_str(o, "suffix", s.affix.suffix);
        root.set("affix", std::move(o));
    }
    {
        json::Value o = json::Value::object();
        put_bool(o, "enabled", s.normalizer.enabled);
        put_str(o, "url", s.normalizer.url);
        put_u64(o, "timeout_ms", s.normalizer.timeout_ms);
        put_u64(o, "max_bytes", static_cast<uint64_t>(s.normalizer.max_bytes));
        put_str(o, "styling", s.normalizer.styling);
        put_str(o, "structure", s.normalizer.structure);
        put_str(o, "context", s.normalizer.context);
        // `protect_terms` is deliberately NOT written: normalise() derives it from
        // `context_terms`, and persisting a derived field is how the two drift apart and the
        // file grows a second, stale answer to the same question.
        root.set("normalizer", std::move(o));
    }

    return json::serialize_pretty(root, 2);
}

Result<Settings> parse_settings(std::string_view json_text) {
    json::Value root;
    json::Error jerr;
    json::Options opts;
    opts.max_bytes = kSettingsMaxBytes;

    if (!json::parse_object(json_text, root, jerr, opts)) {
        std::string msg = "settings.json is not a valid JSON object: ";
        msg += json::to_string(jerr.code);
        msg += " at byte " + std::to_string(jerr.offset);
        if (!jerr.detail.empty()) msg += " (" + jerr.detail + ")";
        return Status{StatusCode::Malformed, std::move(msg)};
    }

    Settings s;  // every field starts at its documented default, including the privacy defaults

    Obj top(root, "settings");
    {
        uint32_t schema = static_cast<uint32_t>(s.schema);
        top.u32_opt("schema", schema, 1, 1000);
        s.schema = static_cast<int>(schema);
        if (top.failed()) return Status{StatusCode::Malformed, top.error()};
        if (s.schema != kSettingsSchema) {
            return Status{StatusCode::Malformed,
                          "settings.json: schema " + std::to_string(s.schema) +
                              " is not supported; this build understands schema " +
                              std::to_string(kSettingsSchema)};
        }
    }

    top.str_opt("model_id", s.model_id);
    top.str_opt("audio_device_id", s.audio_device_id);

    if (const json::Value* v = root.find("server")) {
        Obj o(*v, "settings.server");
        o.str_opt("url", s.server.url);
        o.str_opt("model", s.server.model);
        // A blob that will not decrypt — the file came from another user or machine — costs the
        // key, not the file: rule 2 is about the user's configuration being lost silently, and
        // refusing to load everything else over one field Windows will not open for this user
        // would be that, only louder. The warning is the "not silently".
        std::string key_blob;
        o.str_opt("api_key_dpapi", key_blob);
        if (!key_blob.empty()) {
            std::string key;
            if (!unprotect_api_key(key_blob, key)) {
                KD_LOG_WARN("settings.server.api_key_dpapi could not be decrypted by this Windows "
                            "user (was the file copied from elsewhere?); the API key must be "
                            "entered again");
            } else if (!validate_api_key(key).empty()) {
                SecureZeroMemory(key.data(), key.size());
                KD_LOG_WARN("settings.server.api_key_dpapi decrypted to something that is not an "
                            "API key; ignoring it");
            } else {
                s.server.api_key = std::move(key);
            }
        }
        // Absent `mode` means a settings file written before the translator existed: Local,
        // the default. A `ws://` address in it is dropped by normalise() (ServerMode).
        std::string mode_text;
        o.str_opt("mode", mode_text);
        if (!mode_text.empty()) {
            if (!server_mode_from_string(mode_text, s.server.mode)) {
                return Status{StatusCode::Malformed,
                              "settings.server.mode: expected \"local\" or \"this-pc\", "
                              "got \"" +
                                  mode_text + "\""};
            }
        }
        o.bool_opt("live_preview", s.server.live_preview);
        o.u32_opt("connect_timeout_ms", s.server.connect_timeout_ms, 1000, 120000);
        o.u32_opt("reconnect_initial_ms", s.server.reconnect_initial_ms, 100, 60000);
        o.u32_opt("reconnect_max_ms", s.server.reconnect_max_ms, 1000, 600000);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
    }
    top.bool_opt("start_with_windows", s.start_with_windows);
    top.bool_opt("check_for_updates", s.check_for_updates);
    if (top.failed()) return Status{StatusCode::Malformed, top.error()};

    {
        std::string spelled = s.hotkey.to_display_string();
        top.str_opt("hotkey", spelled);
        if (top.failed()) return Status{StatusCode::Malformed, top.error()};
        HotkeySpec parsed;
        if (!HotkeySpec::parse(spelled, parsed)) {
            return Status{StatusCode::Malformed,
                          "settings.hotkey: \"" + spelled +
                              "\" is not a binding this build understands"};
        }
        s.hotkey = parsed;
        // AFTER the assignment, never before: `parsed` is a fresh spec carrying the field's
        // default, so reading the mode first and assigning second would silently discard it.
        top.bool_opt("push_to_talk", s.hotkey.push_to_talk);
        if (top.failed()) return Status{StatusCode::Malformed, top.error()};
    }

    if (const json::Value* v = root.find("lips")) {
        Obj o(*v, "settings.lips");
        std::string keys = s.lips.hotkey.to_display_string();
        o.str_opt("hotkey", keys);
        if (keys.empty()) {
            s.lips.hotkey.vk = 0;
        } else if (!HotkeySpec::parse(keys, s.lips.hotkey)) {
            return Status{StatusCode::Malformed, "settings.lips.hotkey: \"" + keys +
                                                     "\" is not a binding this build understands"};
        }
        o.u32_opt("pause_ms", s.lips.pause_ms, 0, 60000);
        o.bool_opt("keep_loaded", s.lips.keep_loaded);
        o.str_opt("camera_id", s.lips.camera_id);
        o.bool_opt("use_personal", s.lips.use_personal);
        o.str_opt("personal_session", s.lips.personal_session);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
    }

    if (const json::Value* v = root.find("session")) {
        Obj o(*v, "settings.session");
        o.u32_opt("endpoint_silence_ms", s.session.endpoint_silence_ms, 0, 60000);
        o.u32_opt("session_silence_ms", s.session.session_silence_ms, 0, 24u * 3600u * 1000u);
        o.bool_opt("session_silence_never", s.session.session_silence_never);
        o.u32_opt("activation_grace_ms", s.session.activation_grace_ms, 0, 5000);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
    }

    if (const json::Value* v = root.find("stability")) {
        Obj o(*v, "settings.stability");
        o.u32_opt("hypotheses_n", s.stability.hypotheses_n, 1, 8);
        o.u32_opt("retract_clusters_m", s.stability.retract_clusters_m, 0, 64);
        o.u32_opt("hold_ms_t", s.stability.hold_ms_t, 0, 5000);
        o.bool_opt("honour_server_stable_bytes", s.stability.honour_server_stable_bytes);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
        // `speculative_unsafe` is deliberately NOT read. plan.md §1.4 excludes it from anything
        // that ships, and a key that is never read cannot be set by editing the file. validate()
        // still rejects it, for a Settings built in code.
    }

    if (const json::Value* v = root.find("cadence")) {
        Obj o(*v, "settings.cadence");
        std::string mode = enum_to_text(kCadences, static_cast<int>(s.stability.cadence),
                                        "immediate");
        o.str_opt("mode", mode);
        o.u32_opt("ms", s.stability.cadence_ms, 0, 5000);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
        int value = 0;
        if (!enum_from_text(kCadences, mode, value)) {
            return Status{StatusCode::Malformed,
                          "settings.cadence.mode: expected \"end-of-session\", got \"" + mode + "\""};
        }
        s.stability.cadence = static_cast<Cadence>(value);
    }

    if (const json::Value* v = root.find("inject")) {
        Obj o(*v, "settings.inject");
        std::string method = to_string(s.inject.method);
        o.str_opt("method", method);
        o.u32_opt("chars_per_batch", s.inject.chars_per_batch, 1, 4096);
        o.u32_opt("inter_batch_delay_us", s.inject.inter_batch_delay_us, 0, 100000);
        o.u32_opt("paste_settle_ms", s.inject.paste_settle_ms, 0, 5000);
        o.bool_opt("refuse_password_fields", s.inject.refuse_password_fields);
        o.bool_opt("refuse_elevated_targets", s.inject.refuse_elevated_targets);
        o.bool_opt("paste_ctrl_shift_v_default", s.paste_ctrl_shift_v_default);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
        InjectMethod parsed{};
        if (!inject_method_from_string(method, parsed)) {
            return Status{StatusCode::Malformed,
                          "settings.inject.method: \"" + method + "\" is not a known method"};
        }
        s.inject.method = parsed;
    }

    if (const json::Value* v = root.find("app_policies")) {
        if (!v->is_array()) {
            return Status{StatusCode::Malformed, "settings.app_policies: expected an array"};
        }
        s.app_policies.clear();
        for (size_t i = 0; i < v->size(); ++i) {
            const json::Value* e = v->at(i);
            if (!e || !e->is_object()) {
                return Status{StatusCode::Malformed,
                              "settings.app_policies[" + std::to_string(i) + "] is not an object"};
            }
            AppPolicy p;
            Obj o(*e, "settings.app_policies[" + std::to_string(i) + "]");
            o.str_req("process_name", p.process_name);
            std::string method = to_string(p.method);
            o.str_opt("method", method);
            o.bool_opt("use_ctrl_shift_v", p.use_ctrl_shift_v);
            o.bool_opt("supported", p.supported);
            o.str_opt("note", p.note);
            if (o.failed()) return Status{StatusCode::Malformed, o.error()};
            if (!inject_method_from_string(method, p.method)) {
                return Status{StatusCode::Malformed,
                              "settings.app_policies[" + std::to_string(i) + "].method: \"" +
                                  method + "\" is not a known method"};
            }
            // Keyed on the executable name, lowercased (injector.h): not the window title, which
            // changes with the document, and not the window class, which Electron apps share.
            lowercase_app_name(p.process_name);
            s.app_policies.push_back(std::move(p));
        }
    }

    if (const json::Value* v = root.find("anchor")) {
        Obj o(*v, "settings.anchor");
        o.f32_opt("min_confidence", s.anchor.min_confidence, 0.0f, 1.0f);
        std::string fb = enum_to_text(kFallbacks, static_cast<int>(s.anchor.below_threshold),
                                      "floating-pill");
        o.str_opt("below_threshold", fb);
        o.f32_opt("source_switch_margin", s.anchor.source_switch_margin, 0.0f, 1.0f);
        o.u32_opt("stale_after_ms", s.anchor.stale_after_ms, 100, 600000);
        uint32_t cw = static_cast<uint32_t>(s.anchor.capture_width);
        uint32_t ch = static_cast<uint32_t>(s.anchor.capture_height);
        o.u32_opt("capture_width", cw, 32, 8192);
        o.u32_opt("capture_height", ch, 16, 8192);
        o.u32_opt("after_frame_poll_ms", s.anchor.after_frame_poll_ms, 0, 2000);
        o.u32_opt("after_frame_poll_interval_ms", s.anchor.after_frame_poll_interval_ms, 1, 500);
        uint32_t tol = static_cast<uint32_t>(s.anchor.diff_tolerance);
        o.u32_opt("diff_tolerance", tol, 0, 255);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
        s.anchor.capture_width = static_cast<int32_t>(cw);
        s.anchor.capture_height = static_cast<int32_t>(ch);
        s.anchor.diff_tolerance = static_cast<int>(tol);
        int value = 0;
        if (!enum_from_text(kFallbacks, fb, value)) {
            return Status{StatusCode::Malformed,
                          "settings.anchor.below_threshold: expected \"floating-pill\" or "
                          "\"no-preview\", got \"" + fb + "\""};
        }
        s.anchor.below_threshold = static_cast<anchor::Fallback>(value);
    }

    if (const json::Value* v = root.find("editing")) {
        Obj o(*v, "settings.editing");
        o.bool_opt("enabled", s.editing.enabled);
        o.bool_opt("mouse", s.editing.mouse);
        std::string action = to_string(s.editing.on_foreign_key);
        o.str_opt("on_foreign_key", action);
        std::string key = vk_setting_name(s.editing.commit_vk);
        o.str_opt("commit_key", key);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
        if (!parse_foreign_key_action(action, s.editing.on_foreign_key)) {
            return Status{StatusCode::Malformed,
                          "settings.editing.on_foreign_key: expected \"ignore\" or "
                          "\"end-session\", got \"" + action + "\""};
        }
        // Parsed through the hotkey module's own key-name table, so "enter" means the same thing
        // here as it does in the `hotkey` string and the two cannot drift apart.
        HotkeySpec parsed_key;
        if (!HotkeySpec::parse(key, parsed_key) || parsed_key.mods != kModNone) {
            return Status{StatusCode::Malformed,
                          "settings.editing.commit_key: \"" + key +
                              "\" is not an unmodified key name (only \"enter\" is offered)"};
        }
        s.editing.commit_vk = parsed_key.vk;
    }

    if (const json::Value* v = root.find("overlay")) {
        Obj o(*v, "settings.overlay");
        std::string mode = enum_to_text(kOverlayModes, static_cast<int>(s.overlay_mode), "inline");
        o.str_opt("mode", mode);
        o.bool_opt("hide_from_capture", s.overlay_hide_from_capture);
        std::string theme =
            enum_to_text(kThemeModes, static_cast<int>(s.overlay_style.theme), "system");
        // Noted before the colours are read, because the migration below turns on exactly this:
        // a file written before `theme` existed.
        const bool file_names_a_theme = v->has("theme");
        o.str_opt("theme", theme);
        o.str_opt("font_family", s.overlay_style.font_family);
        o.f32_opt("font_size_dip", s.overlay_style.font_size_dip, 6.0f, 96.0f);
        o.color_opt("color_pending", s.overlay_style.color_pending);
        o.color_opt("color_unstable", s.overlay_style.color_unstable);
        o.color_opt("color_background", s.overlay_style.color_background);
        o.color_opt("color_warning", s.overlay_style.color_warning);
        o.color_opt("color_border", s.overlay_style.color_border);
        o.f32_opt("corner_radius_dip", s.overlay_style.corner_radius_dip, 0.0f, 64.0f);
        o.f32_opt("padding_dip", s.overlay_style.padding_dip, 0.0f, 64.0f);
        o.f32_opt("max_width_dip", s.overlay_style.max_width_dip, 80.0f, 4000.0f);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
        int value = 0;
        if (!enum_from_text(kOverlayModes, mode, value)) {
            return Status{StatusCode::Malformed,
                          "settings.overlay.mode: \"" + mode + "\" is not a known overlay mode"};
        }
        s.overlay_mode = static_cast<OverlayMode>(value);
        if (!enum_from_text(kThemeModes, theme, value)) {
            return Status{StatusCode::Malformed, "settings.overlay.theme: \"" + theme +
                                                     "\" is not one of system, light, dark, "
                                                     "custom"};
        }
        s.overlay_style.theme = static_cast<ThemeMode>(value);

        // ── Migration: a file written before the pill had a colour scheme ───────────────────
        //
        // The default is System, which is right for the overwhelming majority — a file whose
        // colours are the shipped defaults means "I never chose", and following Windows is the
        // better answer to that than repainting light forever.
        //
        // But a file that names colours *different* from the defaults is a choice someone made,
        // and a new key silently overriding it is exactly the "silently discarding a user's
        // configuration is indistinguishable from losing it" failure this parser is written to
        // avoid. So that file, and only that file, is migrated to Custom: it keeps painting what
        // it painted, and the dialog's scheme box tells the user which mode they are in and what
        // the alternative is.
        if (!file_names_a_theme && s.overlay_style.theme == ThemeMode::System) {
            const OverlayStyle shipped{};
            const bool colored = s.overlay_style.color_pending != shipped.color_pending ||
                                 s.overlay_style.color_unstable != shipped.color_unstable ||
                                 s.overlay_style.color_background != shipped.color_background ||
                                 s.overlay_style.color_warning != shipped.color_warning ||
                                 s.overlay_style.color_border != shipped.color_border;
            if (colored) {
                s.overlay_style.theme = ThemeMode::Custom;
                KD_LOG_INFO(
                    "settings.overlay has hand-picked colors and no theme; keeping them as "
                    "theme=custom rather than replacing them with the system scheme");
            }
        }
    }

    if (const json::Value* v = root.find("privacy")) {
        Obj o(*v, "settings.privacy");
        std::string level = log::to_string(s.log_level);
        o.str_opt("log_level", level);
        o.bool_opt("diagnostics_file_enabled", s.diagnostics_file_enabled);
        std::string log_dir;
        o.str_opt("log_dir", log_dir);
        s.log_dir = path_from_utf8(log_dir);
        o.bool_opt("crash_recovery", s.crash_recovery);
        o.bool_opt("keep_last_submission", s.keep_last_submission);
        if (const json::Value* cv = v->find("corpus")) {
            Obj c(*cv, "settings.privacy.corpus");
            c.bool_opt("enabled", s.corpus.enabled);
            // Old files opted into both crops. Never transfer an old video opt-in to a
            // different camera, even when the old one is unplugged.
            bool saved_lips = false;
            std::string old_camera;
            c.bool_opt("lips", saved_lips);
            c.str_opt("video_device_id", old_camera);
            s.corpus.video = !old_camera.empty() && old_camera == s.lips.camera_id;
            c.bool_opt("video", s.corpus.video);
            std::string mode = saved_lips ? "lips-and-face" : "off";
            c.str_opt("lip_recording", mode);
            int value = 0;
            if (!enum_from_text(kLipRecordings, mode, value))
                return Status{StatusCode::Malformed,
                              "settings.privacy.corpus.lip_recording: expected off, lips or lips-and-face"};
            s.corpus.lips = static_cast<LipRecording>(value);
            std::string dir = path_to_utf8(s.corpus.dir);
            c.str_opt("dir", dir);
            s.corpus.dir = path_from_utf8(dir);
            // 0 disables each bound rather than meaning "keep nothing" — corpus_prune_set is
            // explicit about that, and the ceiling here is only a guard against a typo that
            // would overflow the arithmetic downstream.
            c.u64_opt("max_bytes", s.corpus.max_bytes, 0, 1ull << 44);
            c.u32_opt("max_age_days", s.corpus.max_age_days, 0, 3650);
            if (c.failed()) return Status{StatusCode::Malformed, c.error()};
        }
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
        if (!log::parse_level(level, s.log_level)) {
            return Status{StatusCode::Malformed,
                          "settings.privacy.log_level: \"" + level + "\" is not a known level"};
        }
        if (const json::Value* t = v->find("transcript")) {
            Obj to(*t, "settings.privacy.transcript");
            to.bool_opt("enabled", s.transcript.enabled);
            std::string file = path_to_utf8(s.transcript.file);
            to.str_opt("file", file);
            to.u64_opt("max_bytes", s.transcript.max_bytes, 1, 1024ull * 1024ull * 1024ull);
            uint32_t days = s.transcript.max_age_days;
            to.u32_opt("max_age_days", days, 1, 3650);
            if (to.failed()) return Status{StatusCode::Malformed, to.error()};
            s.transcript.max_age_days = days;
            s.transcript.file = file.empty() ? std::filesystem::path{} : path_from_utf8(file);
        }
    }

    if (const json::Value* v = root.find("context")) {
        Obj o(*v, "settings.context");
        o.bool_opt("send", s.send_context);
        o.strings_opt("terms", s.context_terms, proto::kMaxContextItems,
                      proto::kMaxContextItemBytes);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
    }

    if (const json::Value* v = root.find("affix")) {
        Obj o(*v, "settings.affix");
        o.str_opt("prefix", s.affix.prefix);
        o.str_opt("suffix", s.affix.suffix);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
        // The length bound is Settings::validate()'s, reached at the end of this function, so
        // there is one rule in one place rather than a second opinion here.
    }

    if (const json::Value* v = root.find("normalizer")) {
        Obj o(*v, "settings.normalizer");
        o.bool_opt("enabled", s.normalizer.enabled);
        o.str_opt("url", s.normalizer.url);
        o.u32_opt("timeout_ms", s.normalizer.timeout_ms, 100, 30000);
        uint64_t max_bytes = static_cast<uint64_t>(s.normalizer.max_bytes);
        o.u64_opt("max_bytes", max_bytes, 64, 65536);
        s.normalizer.max_bytes = static_cast<size_t>(max_bytes);
        o.str_opt("styling", s.normalizer.styling);
        o.str_opt("structure", s.normalizer.structure);
        o.str_opt("context", s.normalizer.context);
        if (o.failed()) return Status{StatusCode::Malformed, o.error()};
        // The control values are checked by NormalizerConfig::validate(), reached through
        // Settings::validate() below, so that the endpoint's vocabulary is enforced in exactly
        // one place rather than once here and once there.
    }

    s.normalise();
    Status valid = s.validate();
    if (!valid.is_ok()) return valid;
    return s;
}

Result<Settings> load_settings(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) {
        // A missing file is a first run, not a fault. Defaults — which are the privacy-preserving
        // choices in every case — and nothing written until the user changes something.
        Settings s;
        s.normalise();
        return s;
    }

    Result<std::string> bytes = read_file(file, kSettingsMaxBytes);
    if (!bytes) return bytes.status();

    Result<Settings> parsed = parse_settings(*bytes);
    if (!parsed) {
        return Status{parsed.status().code(),
                      path_to_utf8(file) + " — " + parsed.status().message()};
    }
    return parsed;
}

bool settings_file_exists(const std::filesystem::path& file) {
    if (file.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(file, ec);
}

Status save_settings(const Settings& s, const std::filesystem::path& file) {
    Status valid = s.validate();
    if (!valid.is_ok()) return valid;  // never persist a file we would refuse to load
    if (file.empty()) {
        return Status{StatusCode::InvalidArgument, "no settings path (is %LOCALAPPDATA% set?)"};
    }
    return write_file_atomic(file, serialize_settings(s));
}

// ═══════════════════════════════════════════════════════════════════════════════════════════
//  The settings dialog
// ═══════════════════════════════════════════════════════════════════════════════════════════

namespace {

constexpr wchar_t kDialogClass[] = L"kvit-dictate.settings";

// ─── Settings pages ─────────────────────────────────────────────────────────────────────────
//
// All pages share one window, one working copy and the same OK and Cancel buttons.
// Switching pages changes which controls are visible.
enum : int {
    kIdOk = IDOK,
    kIdCancel = IDCANCEL,
    kIdDefaults = 100,
    kIdHotkey,
    kIdPushToTalk,
    kIdEndpointMs,
    kIdSessionMs,
    kIdInjectMethod,
    kIdPasteChord,
    kIdAudioDevice,
    // Settings::overlay_hide_from_capture. What it trades is who else can see the pill: off is
    // for the person who sees their own screen through Citrix.
    kIdHideFromCapture,
    kIdTheme,
    // "Keep a diagnostic log for bug reports" (settings.h, set_diagnostic_log).
    kIdDiagFile,
    kIdStartup,
    kIdUpdateCheck,
    kIdUpdateNow,
    kIdContextTerms,
    // The dictation marker (settings.h, TextAffix). Two boxes rather than one, because the
    // motivating marker is a bracket and a bracket has two ends.
    kIdAffixPrefix,
    kIdAffixSuffix,
    kIdEditingMouse,
    kIdEditingForeign,
    // Between the pages.
    kIdAdvanced,
    kIdBack,
    kIdServerUrl,
    kIdServerModel,
    kIdServerTest,
    kIdServerStatus,
    // openai-translator.md §4.6. Two radios rather than a scheme sniffer, because `http://` is a
    // legal WebSocket synonym (docs §2.6.1) and there is no way to tell the two meanings apart
    // by looking at the URL — which is the whole reason `ServerMode` exists.
    kIdServerModeLocal,
    // The model on this machine (ServerMode::ThisPc). A third radio rather than a separate page:
    // it is the same question — "what turns my speech into text?" — with an answer that needs
    // no address.
    kIdServerModeThisPc,
    kIdServerLivePreview,
    // The app downloads the model only when the user presses this button.
    kIdModelDownload,
    kIdServerApiKey,
    // Beside "Restore defaults": a copy of the whole dialog to a file, and back. For trying one
    // speech service after another and being able to return to the one that worked.
    kIdSaveSnapshot,
    kIdRestoreSnapshot,
    kIdSaveRecordings,
    kIdSaveVideo,
    kIdVoiceSize,
    kIdSaveLips,
    kIdLipsSize,
    kIdRecordingLimit,
    kIdLimitNote,
    kIdLogsPath,
    kIdRecordingsPath,
    kIdOpenLogs,
    kIdOpenRecordings,
    kIdChooseFolder,
    kIdDefaultFolder,
    // Lip reading (lip_reader.h): its hotkey on the first page and a page of its own.
    kIdLipsHotkey,
    kIdLipsKeep,
    kIdLipsPage,
    kIdLipsBack,
    kIdLipsDownload,
    kIdLipsCamera,
    kIdLipsPauseMs,
    kIdLipsSession,
    kIdLipsPersonal,
    kIdLipsModel,
    kIdLipsTune,
    kIdLipsForget,
    kIdLipsImport,
    kIdLipsExport,
    kIdCrashRecovery,
    kIdKeepLast,
    kIdLocalGuide,
    kIdMicrophonePrivacy,
    kIdMicCheck,
    kIdMicMeter,
    kIdMicStatus,
    kIdAppRules,
    kIdRulesBack,
    kIdRuleList,
    kIdRemoveRule,
    kIdRuleDefault,
    kIdOpenApps,
    kIdAppName,
    kIdBrowseApp,
    kIdAddApp,
    kIdAppHint,
    kIdSelectedApp,
    kIdRulePaste,
    kIdRuleType,
    kIdRuleOff,
    kIdRuleShift,
    kIdShiftHint,
    // The line under each section heading. They share the id: WM_CTLCOLORSTATIC colours them all.
    kIdRule,
    // Explanations with a fixed text. They share the id for the same reason.
    kIdNote,
};

constexpr int kPageMain = 0;
constexpr int kPageAdvanced = 1;
constexpr int kPageLips = 2;
constexpr int kPageRules = 3;
constexpr int kPageCount = 4;

// Posted by the Test worker when it has an answer. wParam is the generation the request was
// issued under, so a reply for a URL the user has since edited is discarded instead of
// overwriting the newer one.
constexpr UINT kMsgProbeDone = WM_APP + 41;

// The model download: progress (wParam MB done, lParam 1 for verification), and the end (wParam 1 when the
// model is there and checked, lParam a heap std::wstring for the status line).
constexpr UINT kMsgModelProgress = WM_APP + 43;
constexpr UINT kMsgModelDone = WM_APP + 44;

// The same two for lip reading: progress (wParam a lips::Step, lParam MB done), and the end of a
// download or of deleting it (lParam a heap std::wstring for any error).
constexpr UINT kMsgLipsProgress = WM_APP + 45;
constexpr UINT kMsgLipsDone = WM_APP + 46;
constexpr UINT kMsgLipsCopied = WM_APP + 47;  // wParam 1 on success, lParam export path or error

constexpr UINT_PTR kMicTimer = 1;
constexpr ULONGLONG kMicDurationMs = 15000;

// This sink has no connection to the recognizer, recording files or webcam.
// Only a level and a flag cross from the capture thread to the window.
struct MicrophoneCheck final : audio::IAudioSink {
    std::atomic<float> level{0};
    std::atomic<bool> heard_sound{false};
    ULONGLONG deadline = 0;
    unsigned seconds_shown = 0;
    audio::AudioCapture capture;  // destroyed first, so callbacks stop before the atomics go away

    void on_audio(const audio::AudioChunk& chunk) override {
        const float next = audio::input_level(chunk, level.load(std::memory_order_relaxed));
        level.store(next, std::memory_order_relaxed);
        if (next > 0.08f) heard_sound.store(true, std::memory_order_relaxed);
    }
    void on_device_change(const audio::DeviceInfo&, bool) override {}
    void on_discontinuity(uint32_t, const char*) override {}
};

enum class LipsTask { Idle, Download, Delete, Import, Export };

struct DownloadButton {
    // Only the cancellation flag is shared with the worker. Null when the button is idle.
    std::shared_ptr<std::atomic<bool>> cancel;
    int done_mb = 0;
    int total_mb = 0;
};

struct DialogState {
    Settings settings;                       // the working copy; only copied out on OK
    const ModelManifest* manifest = nullptr;
    std::vector<audio::DeviceInfo> devices;  // parallel to the audio combo's items, minus item 0
    std::vector<webcam::Device> cameras;
    std::vector<std::string> open_apps;  // filenames in drop-down order, excluding the prompt
    std::unique_ptr<MicrophoneCheck> mic;
    std::vector<HWND> page_controls[kPageCount];
    std::vector<HWND> service_controls;
    std::vector<HWND> local_controls;
    HFONT font = nullptr;
    int dpi = 96;
    // main.cpp's window, which runs the update flow. Kept here rather than asked of Windows:
    // it is a message-only window, and GW_OWNER is not something to rely on for one.
    HWND owner = nullptr;

    // ── The Test button (release-plan.md §2.2) ──────────────────────────────────────────────
    //
    // probe_server() blocks for as long as a cold model load takes, which can be minutes, so it
    // runs on a worker. The worker owns a copy of everything it needs and posts a string back;
    // it never touches this struct, because the dialog may have been destroyed by then.
    uint32_t probe_generation = 0;
    bool probe_running = false;

    DownloadButton speech_download;
    DownloadButton lips_download;
    LipsTask lips_task = LipsTask::Idle;
    std::vector<lips::SessionInfo> lips_sessions;
    int first_page = kPageMain;

    // The page on screen, kept by show_page().
    int page = 0;

    //: One line of `font`, in *logical* px, measured rather than assumed.
    //:
    //: The explanatory notes under each section are plain STATIC controls given a fixed height of
    //: `lines` × this. The height used to be the literal 13, which is smaller than Segoe UI 9pt
    //: actually occupies at 96 DPI — so the last line of every multi-line note was cut in half,
    //: and the dialog read as broken text rather than as a layout that had run out of room. It is
    //: measured because the whole point of laying labels out above their controls (see `Cursor`)
    //: is to survive a font or DPI this file did not anticipate.
    int line_h = 15;

    // Tallest column on each page, in logical px, measured by Cursor::mark().
    int content_h[kPageCount]{};
    bool accepted = false;
    bool running = true;

    // ── The colour scheme (theme.h) ─────────────────────────────────────────────────────────
    //
    // The dialog paints in whichever scheme the pill is set to, resolved once when it opens and
    // again whenever the user moves the combo or Windows moves underneath it. `dark` is the
    // answer; the two brushes exist only while it is true, because light mode takes the same
    // path it always took — the system's own COLOR_BTNFACE brush and the system's own control
    // colours — and a hand-written light palette here could only differ from the system's.
    bool dark = false;
    HBRUSH face_brush = nullptr;
    HBRUSH field_brush = nullptr;

    // Which push button the pointer is over, or null. Owner-drawn buttons are told whether they
    // are pressed, focused or disabled and are never told they are hot, so the hover state is
    // tracked here — one HWND, because the pointer is only ever over one of them.
    HWND hot_button = nullptr;

    // Use the same ID for the default button's appearance and the Enter key.
    // Starting the speech model download switches the default back to OK.
    int default_id = IDOK;
    // Given the keyboard focus once the window is on screen; 0 for none.
    int initial_focus_id = 0;
};

int px(const DialogState& st, int logical) { return MulDiv(logical, st.dpi, 96); }

std::wstring wide(std::string_view utf8_text) { return utf8::to_utf16_or_empty(utf8_text); }
std::string narrow(const std::wstring& w) { return utf8::from_utf16_or_empty(w); }

std::wstring get_text(HWND h) {
    const int n = GetWindowTextLengthW(h);
    if (n <= 0) return {};
    std::wstring s(static_cast<size_t>(n) + 1, L'\0');
    const int copied = GetWindowTextW(h, s.data(), n + 1);
    s.resize(copied > 0 ? static_cast<size_t>(copied) : 0u);
    return s;
}

// Store the value with each item since some lists include extra values from the file.
LRESULT combo_add_value(HWND combo, const wchar_t* text, LPARAM value) {
    const LRESULT i = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
    if (i >= 0) SendMessageW(combo, CB_SETITEMDATA, static_cast<WPARAM>(i), value);
    return i;
}

void combo_select_value(HWND combo, LPARAM value) {
    const LRESULT n = SendMessageW(combo, CB_GETCOUNT, 0, 0);
    for (LRESULT i = 0; i < n; ++i) {
        if (SendMessageW(combo, CB_GETITEMDATA, static_cast<WPARAM>(i), 0) == value) {
            SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(i), 0);
            return;
        }
    }
    SendMessageW(combo, CB_SETCURSEL, 0, 0);
}

LPARAM combo_selected_value(HWND combo, LPARAM fallback) {
    const LRESULT i = SendMessageW(combo, CB_GETCURSEL, 0, 0);
    if (i == CB_ERR) return fallback;
    return static_cast<LPARAM>(SendMessageW(combo, CB_GETITEMDATA, static_cast<WPARAM>(i), 0));
}

// A cursor that walks down one column of one page, creating controls as it goes. Labels sit above
// their controls rather than beside them: it costs vertical space and it is the only layout that
// survives translation and a 200 % DPI scale without measuring every string.
struct Cursor {
    HWND dlg = nullptr;
    HINSTANCE inst = nullptr;
    DialogState* st = nullptr;
    int page = 0;
    int x = 0;
    int y = 0;
    int top_y = 0;  // where this column started, so `mark()` measures content and not position
    int w = 0;
    int trailing = 0;  // device px of gap below the last control, for section()

    // The vertical rhythm, in logical px. A label sits close to its own field and the next one
    // further off, so that it is plain which of the two it names.
    static constexpr int kUnderLabel = 3;
    static constexpr int kUnderField = 8;
    static constexpr int kBetweenSections = 16;

    // The tallest any column has reached, in logical px below `top`. Recorded rather than
    // assumed, because the page height used to be a constant tuned against one font size and
    // every column's real height is a function of `st->line_h`, which is *measured* — so on a
    // machine whose message font is a point taller, prose that fitted here silently ran into the
    // button row. See `fit_page_height` for what is done with it.
    void mark() {
        if (st == nullptr) return;
        // `y` is in device px and `content_h` in logical px, which is what page_height() hands
        // back to px(). Recording device px there scaled the window twice above 100 %.
        const int logical = MulDiv(y - top_y, 96, st->dpi);
        if (logical > st->content_h[page]) st->content_h[page] = logical;
    }

    HWND add(const wchar_t* cls, const wchar_t* text, DWORD style, int logical_height, int id,
             DWORD ex = 0) {
        const int h = px(*st, logical_height);
        // Controls from different pages overlap. WS_CLIPSIBLINGS prevents one control
        // from painting over another. Leave them hidden until show_page selects a page.
        HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_CLIPSIBLINGS | style, x, y, w, h,
                                 dlg, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), inst,
                                 nullptr);
        if (c) {
            SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            st->page_controls[page].push_back(c);
        }
        y += h;
        trailing = 0;
        mark();
        return c;
    }

    void gap(int logical) {
        y += px(*st, logical);
        trailing += px(*st, logical);
        mark();
    }

    // Go on below whichever is longer, this column or `other`, which was laid out in its place.
    void below(const Cursor& other) {
        if (other.y <= y) return;
        y = other.y;
        trailing = other.trailing;
    }

    // Move the column's left edge in (positive) or back out (negative): the fields that belong to
    // one radio sit under it, so it is plain which choice they go with.
    void indent(int logical) {
        x += px(*st, logical);
        w -= px(*st, logical);
    }

    void section(const wchar_t* title) {
        if (y == top_y) {
            gap(10);
        } else {
            // The same distance whatever the section above ended with.
            y -= trailing;
            trailing = 0;
            gap(kBetweenSections);
        }
        add(L"STATIC", title, SS_LEFTNOWORDWRAP, 16, -1);
        // An empty label, filled by the WM_CTLCOLORSTATIC reply. SS_ETCHEDHORZ draws a second,
        // white line under the grey one, which on a dark face is the brightest thing there.
        add(L"STATIC", L"", 0, 1, kIdRule);
        gap(5);
    }

    // Explanatory text. The two silence timers get one each, because the single most likely UI
    // defect here is a user reading "silence" and assuming there is one of them (plan.md §1.6).
    //
    // As tall as the text turns out to be in this font and this width. A line count written here
    // by hand left a blank line under some notes, which read as uneven spacing.
    void note(const wchar_t* text) {
        RECT rc{0, 0, w, 0};
        if (HDC dc = GetDC(dlg)) {
            HGDIOBJ previous = SelectObject(dc, st->font);
            DrawTextW(dc, text, -1, &rc, DT_CALCRECT | DT_WORDBREAK | DT_EXPANDTABS | DT_NOPREFIX);
            SelectObject(dc, previous);
            ReleaseDC(dlg, dc);
        }
        // Rounded up, so that the last line is never cut.
        const int height = rc.bottom > 0 ? (static_cast<int>(rc.bottom) * 96 + st->dpi - 1) / st->dpi
                                         : st->line_h * 2;
        add(L"STATIC", text, SS_NOPREFIX, height, kIdNote);
        gap(6);
    }

    void label(const wchar_t* text) {
        add(L"STATIC", text, SS_LEFTNOWORDWRAP, st->line_h, -1);
        gap(kUnderLabel);
    }

    HWND label_edit(const wchar_t* text, int id, DWORD extra = 0) {
        label(text);
        HWND h = add(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | extra, 21, id,
                     WS_EX_CLIENTEDGE);
        gap(kUnderField);
        return h;
    }

    HWND label_combo(const wchar_t* text, int id) {
        label(text);
        // The height passed to a CBS_DROPDOWNLIST combo is the height of the window *including*
        // its dropped-down list, not of the closed control. A combo created 21 px tall drops open
        // to show nothing. So it is created tall and the layout cursor is then put back to the
        // closed height explicitly rather than by subtracting two separately-rounded MulDivs.
        return combo(id);
    }

    // A list with no label of its own, under a heading that already says what it is.
    HWND combo(int id) {
        const int top_of_combo = y;
        const int tallest = st->content_h[page];
        HWND h = add(L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 220, id);
        // add() measured the dropped-down list, which floats over whatever is below; the column
        // ends at the closed control. Without this a list at the foot of a column made the whole
        // window 200 px taller.
        st->content_h[page] = tallest;
        y = top_of_combo + px(*st, 24);
        mark();
        gap(kUnderField);
        return h;
    }

    // Keep the checkbox and its action in the same row and in keyboard order.
    void check_and_button(const wchar_t* text, int check_id, const wchar_t* label, int button_id) {
        Cursor button = *this;
        button.w = px(*st, 96);
        button.x = x + w - button.w;
        const int full = w;
        w -= button.w + px(*st, 8);
        add(L"BUTTON", text, WS_TABSTOP | BS_AUTOCHECKBOX, 26, check_id);
        w = full;
        button.add(L"BUTTON", label, WS_TABSTOP | BS_PUSHBUTTON, 26, button_id);
        gap(3);
    }

    // BS_AUTORADIOBUTTON groups by tab order: the first of a run carries WS_GROUP, and Windows
    // then unchecks its siblings for us. Getting the group wrong is how two radios end up both
    // checked, so the caller says which one starts the run.
    HWND radio(const wchar_t* label, int id, bool first_in_group) {
        HWND h = add(L"BUTTON", label,
                     WS_TABSTOP | BS_AUTORADIOBUTTON | (first_in_group ? WS_GROUP : 0u), 19, id);
        gap(3);
        return h;
    }

    HWND check(const wchar_t* label, int id) {
        HWND h = add(L"BUTTON", label, WS_TABSTOP | BS_AUTOCHECKBOX, 19, id);
        gap(3);
        return h;
    }

    // `wrap` false gives one entry per visible line, scrolling sideways instead of folding a
    // long line into what looks like several entries. That distinction is invisible in a list of
    // vocabulary terms and load-bearing in a list of policies, where every line is a rule and a
    // wrapped comment reads as three broken rules.
    HWND multiline(int id, int logical_height, bool wrap = true) {
        DWORD style = WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_WANTRETURN |
                      ES_AUTOVSCROLL;
        if (!wrap) style |= WS_HSCROLL | ES_AUTOHSCROLL;
        HWND h = add(L"EDIT", L"", style, logical_height, id, WS_EX_CLIENTEDGE);
        gap(6);
        return h;
    }
};

// The grey example text an empty EDIT shows. This is where "for example
// http://your-gpu-box.lan:10301" belongs: in the box it is an example *of*, shown exactly while the
// box is empty and gone the moment it is not — rather than as a paragraph underneath that is
// still there, still being read, long after the user has filled the box in.
//
// TRUE, so it stays visible when the box has focus: the user clicks into an empty box and the
// example is the thing they most want to still be able to see.
void set_cue(HWND edit, const wchar_t* text) {
    if (edit != nullptr) SendMessageW(edit, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(text));
}

void combo_add(HWND combo, const wchar_t* text) {
    SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
}

// ─── The vocabulary list as text ────────────────────────────────────────────────────────────

std::wstring terms_to_text(const std::vector<std::string>& terms) {
    std::wstring out;
    for (const std::string& t : terms) {
        out += wide(t);
        out += L"\r\n";
    }
    return out;
}

std::vector<std::string> terms_from_text(const std::wstring& text) {
    std::vector<std::string> out;
    std::wistringstream in(text);
    std::wstring line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        const size_t a = line.find_first_not_of(L" \t");
        if (a == std::wstring::npos) continue;
        line = line.substr(a);
        while (!line.empty() && (line.back() == L' ' || line.back() == L'\t')) line.pop_back();
        if (!line.empty()) out.push_back(narrow(line));
    }
    return out;
}

std::string selected_microphone(HWND dlg, const DialogState& st) {
    const auto i = SendDlgItemMessageW(dlg, kIdAudioDevice, CB_GETCURSEL, 0, 0);
    if (i <= 0 || static_cast<size_t>(i) > st.devices.size()) return {};
    return st.devices[static_cast<size_t>(i - 1)].id;
}

void stop_mic_check(HWND dlg, DialogState& st, const wchar_t* message = nullptr) {
    if (!st.mic) return;
    KillTimer(dlg, kMicTimer);
    st.mic->capture.stop();
    const bool sound = st.mic->heard_sound.load(std::memory_order_relaxed);
    st.mic.reset();
    if (st.owner) SendMessageW(st.owner, WM_COMMAND, kCommandMicrophoneCheck, 0);
    SetDlgItemTextW(dlg, kIdMicCheck, L"Check microphone");
    SendDlgItemMessageW(dlg, kIdMicMeter, PBM_SETPOS, 0, 0);
    if (!message) message = sound ? L"Check stopped. Sound detected."
                                  : L"No sound detected. Check mute and device.";
    SetDlgItemTextW(dlg, kIdMicStatus, message);
}

void update_mic_check(HWND dlg, DialogState& st) {
    if (!st.mic) return;
    auto& mic = *st.mic;
    const auto now = GetTickCount64();
    if (!mic.capture.is_running()) {
        stop_mic_check(dlg, st, L"Input stopped. Select a microphone and try again.");
        return;
    }
    if (now >= mic.deadline) {
        stop_mic_check(dlg, st);
        return;
    }
    const auto position = static_cast<WPARAM>(100 * mic.level.load(std::memory_order_relaxed));
    SendDlgItemMessageW(dlg, kIdMicMeter, PBM_SETPOS, position, 0);
    const auto left = static_cast<unsigned>((mic.deadline - now + 999) / 1000);
    if (left == mic.seconds_shown) return;
    mic.seconds_shown = left;
    const wchar_t* prompt = left > 12 ? L"Speak to check the level." : L"No input yet. Check mute.";
    if (mic.heard_sound.load(std::memory_order_relaxed)) prompt = L"Sound detected.";
    SetDlgItemTextW(dlg, kIdMicStatus, (std::wstring(prompt) + L" Stops in " + std::to_wstring(left) + L" s.").c_str());
}

void start_mic_check(HWND dlg, DialogState& st) {
    if (st.page != kPageMain || st.mic) return;
    if (st.owner && !SendMessageW(st.owner, WM_COMMAND, kCommandMicrophoneCheck, 1)) {
        SetDlgItemTextW(dlg, kIdMicStatus, L"Finish dictating before checking the microphone.");
        return;
    }
    st.mic = std::make_unique<MicrophoneCheck>();
    audio::CaptureConfig cfg;
    cfg.device_id = selected_microphone(dlg, st);
    if (!st.mic->capture.start(cfg, st.mic.get()).ok()) {
        stop_mic_check(dlg, st, L"Can't open mic. Check device and Windows permissions.");
        return;
    }
    if (!SetTimer(dlg, kMicTimer, 50, nullptr)) {
        stop_mic_check(dlg, st, L"Could not start the level meter. Try again.");
        return;
    }
    st.mic->deadline = GetTickCount64() + kMicDurationMs;
    SetDlgItemTextW(dlg, kIdMicCheck, L"Stop check");
    update_mic_check(dlg, st);
}

// ─── The Server page (release-plan.md §2.2) ─────────────────────────────────────────────────

// docs/protocol.md §2.8: a sentence, never a block. The user's network is not this program's to
// adjudicate, and an app that refused to talk to the endpoint its owner named would simply be
// replaced by one that did. What it is for is the realistic case, not an attack: somebody types
// a public hostname into a URL box, and dictates a password into it within a week.
// Which radio is picked. Read from the controls rather than from the working copy, because the
// user may have just clicked the other one.
ServerMode mode_of(HWND dlg) {
    return IsDlgButtonChecked(dlg, kIdServerModeThisPc) == BST_CHECKED ? ServerMode::ThisPc
                                                                      : ServerMode::Local;
}

// Both groups occupy the same space. Keep the values when switching and hide
// the inactive group, including its labels and tab stops.
void show_speech_controls(HWND dlg, const DialogState& st) {
    const bool local = mode_of(dlg) == ServerMode::ThisPc;
    for (HWND h : st.service_controls)
        ShowWindow(h, st.page == kPageMain && !local ? SW_SHOW : SW_HIDE);
    for (HWND h : st.local_controls)
        ShowWindow(h, st.page == kPageMain && local ? SW_SHOW : SW_HIDE);
}

void update_server_mode_ui(HWND dlg) {
    auto& st = *reinterpret_cast<DialogState*>(GetWindowLongPtrW(dlg, GWLP_USERDATA));
    const bool local = mode_of(dlg) == ServerMode::ThisPc;
    show_speech_controls(dlg, st);
    EnableWindow(GetDlgItem(dlg, kIdOk), !st.speech_download.cancel || !local);
    ++st.probe_generation;
    SetDlgItemTextW(dlg, kIdServerStatus, L"");
    RedrawWindow(dlg, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN);
}

// The key box, with the whitespace a paste brings along removed from both ends. Inside the key
// it is not trimmed but refused, by validate_api_key: a space in the middle is a wrong key, and
// quietly sending half of it would fail as "refused" with nothing to say why.
std::string trimmed_api_key(HWND dlg) {
    std::wstring key = get_text(GetDlgItem(dlg, kIdServerApiKey));
    const auto blank = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'; };
    while (!key.empty() && blank(key.front())) key.erase(0, 1);
    while (!key.empty() && blank(key.back())) key.pop_back();
    return narrow(key);
}

// Both downloads can run at once. Each button keeps its caption and fill across page changes.
void style_push_button(HWND button, const DialogState& st, int id);

const DownloadButton* active_download(const DialogState& st, int id) {
    if (id == kIdModelDownload && st.speech_download.cancel) return &st.speech_download;
    if (id == kIdLipsDownload && st.lips_download.cancel) return &st.lips_download;
    return nullptr;
}

void show_download_progress(HWND dlg, int id, DownloadButton& download, int mb,
                            const wchar_t* phase = nullptr, bool can_cancel = true) {
    if (!download.cancel || download.cancel->load()) return;
    download.done_mb = phase ? download.total_mb : mb;
    std::wstring text = phase ? phase : L"Downloading " + std::to_wstring(mb) + L" of " +
                                        std::to_wstring(download.total_mb) + L" MB";
    if (can_cancel) text += L"  ·  Click to cancel";
    else EnableWindow(GetDlgItem(dlg, id), FALSE);
    SetDlgItemTextW(dlg, id, text.c_str());
}

void cancel_download(HWND dlg, int id, DownloadButton& download) {
    download.cancel->store(true);
    EnableWindow(GetDlgItem(dlg, id), FALSE);
    SetDlgItemTextW(dlg, id, L"Stopping…");
}

// ─── The Nemotron model, for "This PC" ──────────────────────────────────────────────────────

// Whether the model is in its folder. By size only, which is a directory listing; the hashes
// were checked when it was downloaded.
bool nemotron_model_present() {
    return verify_model_dir(nemotron_en_catalog_model(), default_nemotron_model_dir(), false).ok();
}

int speech_download_mb() {
    return static_cast<int>(nemotron_en_catalog_model().total_bytes() / 1000000);
}

// Keep the current progress caption until the worker finishes.
void refresh_model_ui(HWND dlg, const DialogState& st) {
    HWND button = GetDlgItem(dlg, kIdModelDownload);
    style_push_button(button, st, kIdModelDownload);
    if (st.speech_download.cancel) return;
    const bool have = nemotron_model_present();
    const std::wstring size = std::to_wstring(speech_download_mb()) + L" MB";
    SetWindowTextW(button, have ? L"Speech model downloaded"
                                : (L"Download speech model (" + size + L")").c_str());
    EnableWindow(button, have ? FALSE : TRUE);
}

// The hotkey as the combo shows it, for a sentence that tells the user what to press.
std::wstring hotkey_shown(HWND dlg, int id = kIdHotkey) {
    HWND hk = GetDlgItem(dlg, id);
    const LRESULT i = SendMessageW(hk, CB_GETCURSEL, 0, 0);
    if (i == CB_ERR) return L"the hotkey";
    const LRESULT n = SendMessageW(hk, CB_GETLBTEXTLEN, static_cast<WPARAM>(i), 0);
    if (n <= 0) return L"the hotkey";
    std::wstring text(static_cast<size_t>(n) + 1, L'\0');
    SendMessageW(hk, CB_GETLBTEXT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(text.data()));
    text.resize(static_cast<size_t>(n));
    return text;
}

// Completed files stay in the partial folder for the next attempt.
void start_model_download(HWND dlg, DialogState& st) {
    ++st.probe_generation;
    if (mode_of(dlg) == ServerMode::ThisPc) {
        EnableWindow(GetDlgItem(dlg, kIdOk), FALSE);
        SetDlgItemTextW(dlg, kIdServerStatus, L"Keep Settings open until the download finishes.");
    }
    st.speech_download = {std::make_shared<std::atomic<bool>>(false), 0, speech_download_mb()};
    refresh_model_ui(dlg, st);
    show_download_progress(dlg, kIdModelDownload, st.speech_download, 0);

    std::thread([dlg, cancel = st.speech_download.cancel]() {
        const CatalogModel& model = nemotron_en_catalog_model();
        const std::filesystem::path dir = default_nemotron_model_dir();
        uint64_t last_percent = 101;
        Status result = download_catalog_model(
            model, dir,
            [&](uint64_t done, uint64_t total) {
                const uint64_t percent = total == 0 ? 100 : done * 100 / total;
                if (percent == last_percent) return;
                last_percent = percent;
                PostMessageW(dlg, kMsgModelProgress, static_cast<WPARAM>(done / 1000000), 0);
            },
            *cancel);
        // A folder that was already there was only checked by size; this is the full check.
        if (result.ok()) {
            PostMessageW(dlg, kMsgModelProgress, 0, 1);
            result = verify_model_dir(model, dir, true);
        }
        auto* text = new std::wstring(
            result.ok() ? L"Downloaded and checked. Choose \"On this PC\" to use it."
            : cancel->load() ? L"Download cancelled. Select Download speech model to resume."
                             : L"The download did not finish. " + wide(result.message()) +
                                   L" Select Download speech model to retry.");
        if (result.ok()) {
            KD_LOG_INFO("the Nemotron model is downloaded and checked");
        } else {
            KD_LOG_WARN("the Nemotron model download failed: %s", result.to_string().c_str());
        }
        if (!PostMessageW(dlg, kMsgModelDone, result.ok() ? 1 : 0,
                          reinterpret_cast<LPARAM>(text))) {
            delete text;
        }
    }).detach();
}

// ─── Lip reading (lip_setup.h, lip_session.h) ───────────────────────────────────────────────

constexpr LPARAM kNoHotkey = -1;

// The hotkey chosen for lip reading: "none", one of the presets, or the one set by hand in the file.
HotkeySpec lips_hotkey_shown(HWND dlg, const DialogState& st) {
    const std::vector<std::pair<std::string, HotkeySpec>> presets = hotkey_presets();
    const LPARAM i = combo_selected_value(GetDlgItem(dlg, kIdLipsHotkey), kNoHotkey);
    HotkeySpec k = st.settings.lips.hotkey;
    if (i == kNoHotkey) {
        k.vk = 0;
    } else if (static_cast<size_t>(i) < presets.size()) {
        k = presets[static_cast<size_t>(i)].second;
    }
    return k;
}

// The webcam in the list, or "" when there is none.
std::string lips_camera_shown(HWND dlg, const DialogState& st) {
    const LPARAM i = combo_selected_value(GetDlgItem(dlg, kIdLipsCamera), -1);
    return i >= 0 && static_cast<size_t>(i) < st.cameras.size() ? st.cameras[static_cast<size_t>(i)].id
                                                                : std::string();
}

LipRecording selected_lip_recording(HWND dlg) {
    return static_cast<LipRecording>(
        combo_selected_value(GetDlgItem(dlg, kIdSaveLips), static_cast<LPARAM>(LipRecording::Off)));
}

void fill_recording_limits(HWND combo, uint64_t current) {
    constexpr uint64_t mib = 1ull << 20, gib = 1ull << 30;
    std::vector<uint64_t> sizes;
    for (uint64_t bytes = 512 * mib; bytes <= 1024 * gib; bytes *= 2) sizes.push_back(bytes);
    // Keep a custom byte count exactly. Rounding down could delete recordings.
    const auto pos = std::lower_bound(sizes.begin(), sizes.end(), current);
    if (current && (pos == sizes.end() || *pos != current)) sizes.insert(pos, current);

    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    for (const auto bytes : sizes) {
        std::wstring label;
        if (bytes % gib == 0) label = std::to_wstring(bytes / gib) + L" GiB";
        else if (bytes % mib == 0) label = std::to_wstring(bytes / mib) + L" MiB";
        else label = std::to_wstring(bytes) + L" bytes";
        if (bytes == CorpusConfig{}.max_bytes) label += L" (default)";
        combo_add_value(combo, label.c_str(), static_cast<LPARAM>(bytes));
    }
    combo_add_value(combo, L"No size limit", 0);
    combo_select_value(combo, static_cast<LPARAM>(current));
}

uint64_t selected_recording_limit(HWND dlg, const DialogState& st) {
    return static_cast<uint64_t>(combo_selected_value(GetDlgItem(dlg, kIdRecordingLimit),
                                                      static_cast<LPARAM>(st.settings.corpus.max_bytes)));
}

void refresh_recordings(HWND dlg, const DialogState& st) {
    const bool voice = IsDlgButtonChecked(dlg, kIdSaveRecordings) == BST_CHECKED;
    const bool available = !lips_camera_shown(dlg, st).empty();
    const bool known = available || !st.settings.lips.camera_id.empty();
    if (!voice) CheckDlgButton(dlg, kIdSaveVideo, BST_UNCHECKED);
    EnableWindow(GetDlgItem(dlg, kIdSaveVideo), voice && known);
    const bool video = IsDlgButtonChecked(dlg, kIdSaveVideo) == BST_CHECKED;
    const wchar_t* size = L"Audio takes about 115 MB per hour.\r\n"
                          L"Video adds about 1.35 GB per hour at 720p.\r\n"
                          L"It includes the full camera view.";
    if (voice && !known)
        size = L"Audio takes about 115 MB per hour.\r\nTo save video, choose a webcam under Lip reading.";
    else if (video && !available)
        size = L"Camera unavailable. Dictate will save only audio and text until you reconnect it. "
               L"Video adds about 1.35 GB per hour at 720p.";
    SetDlgItemTextW(dlg, kIdVoiceSize, size);

    // 25 grayscale 96 x 96 frames per second, per crop.
    const wchar_t* detail = L"New lip reading sessions won’t take up disk space.";
    switch (selected_lip_recording(dlg)) {
        case LipRecording::Off: break;
        case LipRecording::Lips:
            detail = L"About 14 MB per minute of speech.\r\nSaves gray pictures of your lips and the corrected text.";
            break;
        case LipRecording::LipsAndFace:
            detail = L"About 28 MB per minute of speech.\r\nSaves both sets of gray pictures and the corrected text.";
            break;
    }
    SetDlgItemTextW(dlg, kIdLipsSize, detail);
    SetDlgItemTextW(dlg, kIdLimitNote, selected_recording_limit(dlg, st) == 0
        ? L"Voice and lip reading recordings can fill the drive."
        : L"Voice and lip reading share this limit.\r\nIf you go over it, Dictate deletes the oldest "
          L"recordings first when you next record.");
}

void show_storage_paths(HWND dlg, const Settings& s) {
    const auto logs = s.log_directory();
    const auto recordings = s.recordings_directory();
    // Show the last folder even when the full path needs horizontal scrolling.
    const auto show_path = [dlg](int id, const std::filesystem::path& path) {
        HWND edit = GetDlgItem(dlg, id);
        SetWindowTextW(edit, path.c_str());
        SendMessageW(edit, EM_SETSEL, path.native().size(), -1);
        SendMessageW(edit, EM_SCROLLCARET, 0, 0);
    };
    show_path(kIdLogsPath, logs);
    show_path(kIdRecordingsPath, recordings);
    const auto root = default_settings_path().parent_path();
    EnableWindow(GetDlgItem(dlg, kIdDefaultFolder), logs != root / L"logs" || recordings != root / L"corpus");
}

void open_storage_folder(HWND dlg, const std::filesystem::path& folder) {
    // The first recording or log entry might not have been written yet.
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (!ec && std::filesystem::is_directory(folder, ec) &&
        reinterpret_cast<INT_PTR>(ShellExecuteW(dlg, L"open", folder.c_str(), nullptr, nullptr,
                                               SW_SHOWNORMAL)) > 32) return;
    const auto message = L"Could not open this folder in File Explorer.\n\n" + folder.wstring();
    MessageBoxW(dlg, message.c_str(), L"Kvit Dictate", MB_OK | MB_ICONWARNING);
}

int lips_download_mb() {
    static const int total = static_cast<int>(lips::download_bytes() / 1000000);
    return total;
}

// Use the same compact date and time for model selection, export and deletion.
std::wstring session_label(const lips::SessionInfo& s) {
    const auto name = s.folder.filename().wstring();
    if (name.size() < 17 || lips::session_date(s).empty()) return name;
    return name.substr(0, 10) + L" " + name.substr(11, 2) + L":" + name.substr(13, 2) +
           L":" + name.substr(15);
}

constexpr LPARAM kNewestSession = -1;
constexpr LPARAM kMissingSession = -2;

void show_lips_selection(HWND dlg, const DialogState& st) {
    const HWND combo = GetDlgItem(dlg, kIdLipsModel);
    const LPARAM selected = combo_selected_value(combo, kNewestSession);
    const auto latest = lips::newest_finished(st.lips_sessions);
    const auto open = lips::newest_unfinished(st.lips_sessions);
    const bool enabled = IsDlgButtonChecked(dlg, kIdLipsPersonal) == BST_CHECKED;
    EnableWindow(combo, latest.has_value() && enabled);
    std::wstring text;
    if (selected == kMissingSession) {
        text = L"Selected model unavailable. Dictation uses the original model.";
    } else if (selected >= 0 && static_cast<size_t>(selected) < st.lips_sessions.size()) {
        text = lips::session_summary(st.lips_sessions[static_cast<size_t>(selected)]);
    } else if (latest) {
        text = lips::session_summary(*latest);
    }
    if (open) {
        if (!text.empty()) text += L"\r\n";
        text += L"Recorded " + std::to_wstring(open->recorded) + L" of " + std::to_wstring(open->lines) +
                L" sentences for the next model.";
    }
    if (text.empty()) text = L"Record 80 sentences to fine-tune the model.";
    if (st.lips_task == LipsTask::Import) text = L"Importing fine-tuned model…";
    if (st.lips_task == LipsTask::Export) text = L"Exporting fine-tuned model…";
    SetDlgItemTextW(dlg, kIdLipsSession, text.c_str());
}

// Changing the camera or restoring settings must preserve the current progress and cancel state.
void refresh_lips_ui(HWND dlg, DialogState& st) {
    const std::filesystem::path root = lips::default_root();
    const bool have = lips::installed(root);
    const bool busy = st.lips_task != LipsTask::Idle;
    HWND download = GetDlgItem(dlg, kIdLipsDownload);
    style_push_button(download, st, kIdLipsDownload);
    if (st.lips_task != LipsTask::Download) {
        const std::wstring label =
            st.lips_task == LipsTask::Delete ? L"Deleting…"
            : have ? L"Delete download…"
                   : L"Download lip reading (" + std::to_wstring(lips_download_mb()) + L" MB)";
        SetWindowTextW(download, label.c_str());
        EnableWindow(download, !busy);
    }

    st.lips_sessions = lips::list_sessions(root);
    const auto latest = lips::newest_finished(st.lips_sessions);
    const auto& choice = st.settings.lips.personal_session;
    HWND combo = GetDlgItem(dlg, kIdLipsModel);
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    const std::wstring automatic = latest ? L"Always use the newest (" + session_label(*latest) + L")"
                                         : L"No fine-tuned model yet";
    combo_add_value(combo, automatic.c_str(), kNewestSession);
    LPARAM selected = choice.empty() ? kNewestSession : kMissingSession;
    for (size_t i = st.lips_sessions.size(); i-- > 0;) {
        const auto& session = st.lips_sessions[i];
        if (!session.finished) continue;
        combo_add_value(combo, session_label(session).c_str(), static_cast<LPARAM>(i));
        if (narrow(session.folder.filename().wstring()) == choice) selected = static_cast<LPARAM>(i);
    }
    if (selected == kMissingSession) combo_add_value(combo, L"Selected model unavailable", selected);
    combo_select_value(combo, selected);
    show_lips_selection(dlg, st);
    EnableWindow(GetDlgItem(dlg, kIdLipsPersonal), latest.has_value());
    EnableWindow(GetDlgItem(dlg, kIdLipsTune), have && !busy && !lips_camera_shown(dlg, st).empty());
    EnableWindow(GetDlgItem(dlg, kIdLipsForget), !busy && !st.lips_sessions.empty());
    EnableWindow(GetDlgItem(dlg, kIdLipsImport), !busy);
    EnableWindow(GetDlgItem(dlg, kIdLipsExport), !busy && latest.has_value());
}

void start_lips_download(HWND dlg, DialogState& st) {
    st.lips_task = LipsTask::Download;
    st.lips_download = {std::make_shared<std::atomic<bool>>(false), 0, lips_download_mb()};
    refresh_lips_ui(dlg, st);
    show_download_progress(dlg, kIdLipsDownload, st.lips_download, 0);

    // As in start_model_download: the worker shares nothing with the dialog but the flag.
    std::thread([dlg, cancel = st.lips_download.cancel]() {
        uint64_t last = UINT64_MAX;
        const Status result = lips::install(
            lips::default_root(), lips::scripts_dir(),
            [&](lips::Step step, uint64_t done, uint64_t) {
                const uint64_t mb = step == lips::Step::Downloading ? done / 1000000 : 0;
                const uint64_t now = mb * 4 + static_cast<uint64_t>(step);
                if (now == last) return;
                last = now;
                PostMessageW(dlg, kMsgLipsProgress, static_cast<WPARAM>(step), static_cast<LPARAM>(mb));
            },
            *cancel);
        if (!result.ok()) KD_LOG_WARN("lip reading was not installed: %s", result.to_string().c_str());
        auto* text = new std::wstring(result.ok() || cancel->load() ? L"" : wide(result.message()));
        if (!PostMessageW(dlg, kMsgLipsDone, 0, reinterpret_cast<LPARAM>(text))) delete text;
    }).detach();
}

void pause_lips(const DialogState& st) {
    if (st.owner != nullptr) SendMessageW(st.owner, WM_COMMAND, kCommandPauseLips, 0);
}

void delete_lips_download(HWND dlg, DialogState& st) {
    if (MessageBoxW(dlg,
                    L"Delete the lip reading download?\n\nThis frees 1.5 GB and keeps your recordings "
                    L"and fine-tuned models. You'll need to download the files again to read lips.",
                    L"Kvit Dictate", MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2) != IDOK) {
        return;
    }
    pause_lips(st);
    st.lips_task = LipsTask::Delete;
    refresh_lips_ui(dlg, st);
    std::thread([dlg]() {
        const Status result = lips::uninstall(lips::default_root());
        auto* text = new std::wstring(result.ok() ? L"" : wide(result.message()));
        if (!PostMessageW(dlg, kMsgLipsDone, 0, reinterpret_cast<LPARAM>(text))) delete text;
    }).detach();
}

void delete_lips_recordings(HWND dlg, DialogState& st) {
    if (st.lips_task != LipsTask::Idle) return;
    // Keep the deletion choice independent of the model selected for dictation.
    const auto sessions = st.lips_sessions;
    if (sessions.empty()) return;
    const auto root = lips::default_root();
    const auto current = IsDlgButtonChecked(dlg, kIdLipsPersonal) == BST_CHECKED
                             ? lips::personal_model(root, st.settings.lips.personal_session).parent_path()
                             : std::filesystem::path{};
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    constexpr UINT kAll = 1, kFirst = 2;
    for (size_t i = sessions.size(); i-- > 0;) {
        std::wstring label = session_label(sessions[i]);
        if (!sessions[i].finished) label += L" (unfinished)";
        else if (sessions[i].folder == current) label += L" (current model)";
        label += L"…";
        AppendMenuW(menu, MF_STRING, kFirst + i, label.c_str());
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kAll, L"All fine-tuning sessions…");
    RECT button{};
    GetWindowRect(GetDlgItem(dlg, kIdLipsForget), &button);
    const UINT choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, button.left, button.bottom,
                                       0, dlg, nullptr);
    DestroyMenu(menu);
    if (!choice || !IsWindow(dlg) || st.lips_task != LipsTask::Idle) return;

    const bool all = choice == kAll;
    if (!all && choice - kFirst >= sessions.size()) return;
    const auto* session = all ? nullptr : &sessions[choice - kFirst];
    const bool selected = session &&
        narrow(session->folder.filename().wstring()) == st.settings.lips.personal_session;
    std::wstring message;
    if (session) {
        message = L"Delete the fine-tuning session from " + session_label(*session) + L"?\n\n";
        if (session->folder == current) message += L"This is the current model for dictation.\n\n";
        message += session->finished
            ? L"This permanently deletes the model, results and any recordings from this session. "
            : L"This permanently deletes the unfinished session and its recordings. ";
        message += L"You keep all other sessions and exported copies.";
        if (selected) message += L"\n\nDictation will use the original model until you choose another one.";
    } else {
        message = L"Delete all fine-tuning sessions in Kvit Dictate?\n\nThis permanently deletes the "
                  L"recordings of your face and mouth, results and fine-tuned models. "
                  L"You keep your exports, the original download and your dictation recordings.";
    }
    if (MessageBoxW(dlg, message.c_str(), L"Kvit Dictate",
                    MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) {
        return;
    }
    pause_lips(st);
    const bool deleted = session ? lips::delete_session(root, session->folder) : lips::delete_sessions(root);
    if (!deleted) {
        MessageBoxW(dlg, L"Could not finish deleting the files. They may be missing or in use.",
                    L"Kvit Dictate", MB_OK | MB_ICONWARNING);
    } else if (all || selected) {
        st.settings.lips.personal_session.clear();
        if (selected) CheckDlgButton(dlg, kIdLipsPersonal, BST_UNCHECKED);
    }
    refresh_lips_ui(dlg, st);
}

struct SessionFolderChoice {
    std::filesystem::path folder;
    std::filesystem::path session;
    bool include_recordings = false;
};

HRESULT selected_folder(IFileOpenDialog* picker, std::filesystem::path& folder) {
    Microsoft::WRL::ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(picker->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        return E_FAIL;
    }
    folder = path;
    CoTaskMemFree(path);
    return S_OK;
}

HRESULT choose_storage_folder(HWND dlg, const Settings& s, std::filesystem::path& folder) {
    Microsoft::WRL::ComPtr<IFileOpenDialog> picker;
    FILEOPENDIALOGOPTIONS opts{};
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&picker))) ||
        FAILED(picker->GetOptions(&opts)) ||
        FAILED(picker->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_DONTADDTORECENT)) ||
        FAILED(picker->SetTitle(L"Choose a folder for new logs and recordings"))) return E_FAIL;
    Microsoft::WRL::ComPtr<IShellItem> start;
    if (SUCCEEDED(SHCreateItemFromParsingName(s.recordings_directory().parent_path().c_str(), nullptr,
                                              IID_PPV_ARGS(&start)))) picker->SetFolder(start.Get());
    const HRESULT shown = picker->Show(dlg);
    return FAILED(shown) ? shown : selected_folder(picker.Get(), folder);
}

HRESULT choose_session_folder(HWND dlg, bool exporting, SessionFolderChoice& choice) {
    constexpr DWORD kRecordings = 1001, kSessions = 1002, kGroup = 1003;
    std::vector<lips::SessionInfo> sessions;
    Microsoft::WRL::ComPtr<IFileOpenDialog> picker;
    Microsoft::WRL::ComPtr<IFileDialogCustomize> options;
    FILEOPENDIALOGOPTIONS opts{};
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&picker))) ||
        FAILED(picker->GetOptions(&opts)) ||
        FAILED(picker->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM)) ||
        FAILED(picker->SetTitle(exporting ? L"Choose where to save the fine-tuned model"
                                         : L"Choose the fine-tuning folder containing plan.json")) ||
        FAILED(picker->SetOkButtonLabel(exporting ? L"Export" : L"Import"))) return E_FAIL;
    if (exporting) {
        sessions = lips::list_sessions(lips::default_root());
        std::erase_if(sessions, [](const auto& session) { return !session.finished; });
        std::reverse(sessions.begin(), sessions.end());
        if (sessions.empty()) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        if (FAILED(picker.As(&options)) || FAILED(options->StartVisualGroup(kGroup, L"Fine-tuning session")) ||
            FAILED(options->AddComboBox(kSessions))) return E_FAIL;
        for (size_t i = 0; i < sessions.size(); ++i) {
            const auto label = session_label(sessions[i]);
            if (FAILED(options->AddControlItem(kSessions, static_cast<DWORD>(i + 1), label.c_str()))) {
                return E_FAIL;
            }
        }
        if (FAILED(options->SetSelectedControlItem(kSessions, 1)) ||
            FAILED(options->AddCheckButton(kRecordings, L"Include face and mouth recordings", FALSE)) ||
            FAILED(options->EndVisualGroup())) return E_FAIL;
    }
    const HRESULT shown = picker->Show(dlg);
    if (FAILED(shown)) return shown;
    if (exporting) {
        DWORD selected = 0;
        BOOL include = FALSE;
        if (FAILED(options->GetSelectedControlItem(kSessions, &selected)) ||
            selected == 0 || selected > sessions.size() ||
            FAILED(options->GetCheckButtonState(kRecordings, &include))) return E_FAIL;
        const auto& session = sessions[selected - 1];
        choice.session = session.folder;
        choice.include_recordings = include && session.recorded > 0;
    }
    return selected_folder(picker.Get(), choice.folder);
}

// A session can be 250 MB. Keep the dialog responsive while copying in either direction.
void copy_lips_session(HWND dlg, DialogState& st, LipsTask task) {
    if (st.lips_task != LipsTask::Idle) return;
    const bool exporting = task == LipsTask::Export;
    SessionFolderChoice choice;
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const HRESULT picked = choose_session_folder(dlg, exporting, choice);
    if (SUCCEEDED(com)) CoUninitialize();
    if (!IsWindow(dlg) || picked == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return;
    if (FAILED(picked)) {
        refresh_lips_ui(dlg, st);
        MessageBoxW(dlg, picked == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
                             ? L"Finish fine-tuning before exporting a model."
                             : L"Could not read the folder selection. Please try again.",
                    L"Kvit Dictate", MB_OK | MB_ICONWARNING);
        return;
    }
    st.lips_task = task;
    refresh_lips_ui(dlg, st);
    std::thread([dlg, choice, exporting]() {
        const auto root = lips::default_root();
        const auto r = exporting ? lips::export_session(root, choice.folder, choice.include_recordings,
                                                       choice.session)
                                 : lips::import_session(root, choice.folder);
        auto* text = new std::wstring;
        if (!r) *text = wide(r.status().message());
        else if (exporting) {
            *text = r->recorded ? L"Saved the model, results and recordings in\n\n"
                                : L"Saved the model and results without recordings in\n\n";
            *text += r->folder.wstring();
        }
        if (!PostMessageW(dlg, kMsgLipsCopied, r.is_ok() ? 1 : 0, reinterpret_cast<LPARAM>(text))) {
            delete text;
        }
    }).detach();
}

void run_lips_session(HWND dlg, DialogState& st) {
    pause_lips(st);
    const bool learned = lips::show_session_window(
        static_cast<uintptr_t>(GetWindowLongPtrW(dlg, GWLP_HINSTANCE)), reinterpret_cast<uintptr_t>(dlg),
        lips::default_root(), lips::scripts_dir(), lips_camera_shown(dlg, st), st.dark);
    if (learned) CheckDlgButton(dlg, kIdLipsPersonal, BST_CHECKED);
    if (IsWindow(dlg)) refresh_lips_ui(dlg, st);
}

bool live_preview_selected(HWND dlg) {
    return combo_selected_value(GetDlgItem(dlg, kIdServerLivePreview), TRUE) != FALSE;
}

void start_server_test(HWND dlg, DialogState& st) {
    if (st.probe_running) return;

    const ServerMode mode = mode_of(dlg);
    const std::wstring url = get_text(GetDlgItem(dlg, kIdServerUrl));
    const std::string model = narrow(get_text(GetDlgItem(dlg, kIdServerModel)));
    const std::string api_key = trimmed_api_key(dlg);
    // As dictation will run it: always on for this PC (ServerSettings::live_preview_in_effect).
    const bool live_preview = mode == ServerMode::ThisPc || live_preview_selected(dlg);

    if (url.empty() && mode != ServerMode::ThisPc) {
        SetWindowTextW(GetDlgItem(dlg, kIdServerStatus),
                       L"Enter a speech service address first.");
        return;
    }
    if (mode == ServerMode::ThisPc) {
        // No address and no key to validate, but there has to be a model. Said here rather than
        // left to the translator, whose refusal would arrive after a launch and a handshake.
        if (!nemotron_model_present()) {
            SetWindowTextW(GetDlgItem(dlg, kIdServerStatus),
                           L"Download the speech model first.");
            return;
        }
    } else if (mode == ServerMode::Local) {
        if (const std::string why = validate_speech_service_url(narrow(url)); !why.empty()) {
            SetWindowTextW(GetDlgItem(dlg, kIdServerStatus), wide(why).c_str());
            return;
        }
        if (const std::string why = validate_api_key(api_key, narrow(url)); !why.empty()) {
            SetWindowTextW(GetDlgItem(dlg, kIdServerStatus), wide("API key: " + why).c_str());
            return;
        }
    } else if (const Result<ParsedServerUrl> u = parse_server_url(url); !u) {
        SetWindowTextW(GetDlgItem(dlg, kIdServerStatus), wide(u.status().message()).c_str());
        return;
    }

    st.probe_running = true;
    const uint32_t generation = ++st.probe_generation;
    SetWindowTextW(GetDlgItem(dlg, kIdServerStatus),
                   mode == ServerMode::ThisPc
                       ? L"Loading the speech model on this PC…"
                       : L"Connecting… This can take up to a minute.");
    EnableWindow(GetDlgItem(dlg, kIdServerTest), FALSE);

    // Use a separate speech process. Service tests submit a form without audio.
    // The worker owns everything it touches and hands back one heap-allocated string. It must
    // not read DialogState: by the time it finishes, the dialog may be gone. PostMessage to a
    // destroyed window fails harmlessly, and the string is freed by whoever wins.
    std::thread([dlg, generation, mode, url, model, api_key, live_preview]() {
        std::wstring text;
        // Declared here so the child outlives the probe and dies with this scope: its destructor
        // closes the job, which kills it. A Test that left a translator running would collide
        // with the real one the next time dictation started.
        Translator probe_child;

        ServerEndpoint ep;
        ep.model = mode == ServerMode::ThisPc ? std::string() : model;
        // The translator launched below may take seconds to start listening on a machine whose
        // security software inspects it first; Test waits for it as dictation does.
        ep.refused_retry_ms = kTranslatorListenWaitMs;
        bool launched = true;
        // The model is already downloaded (checked above, and downloaded only by its own
        // button). Loading it takes under a second warm; a cold disk reading 700 MB is slower.
        uint32_t probe_ms = 60000;
        if (mode == ServerMode::ThisPc) {
            TranslatorSpec spec;
            spec.on_device = true;
            spec.live_preview = live_preview;
            if (const Result<std::string> started = probe_child.start(spec); started) {
                ep.url = wide(*started);
            } else {
                launched = false;
                text = L"Could not start the speech engine.\r\n" + wide(started.status().message());
            }
        } else if (mode == ServerMode::Local) {
            TranslatorSpec spec;
            spec.service_url = narrow(url);
            spec.model = model;
            spec.api_key = api_key;
            spec.probe_service = true;
            spec.live_preview = live_preview;
            if (const Result<std::string> started = probe_child.start(spec); started) {
                ep.url = wide(*started);
            } else {
                launched = false;
                text = L"Could not start the speech engine.\r\n" + wide(started.status().message());
            }
        } else {
            ep.url = url;
        }

        if (launched) {
            if (const Result<ServerProbe> r = probe_server(ep, probe_ms); r) {
                text = mode == ServerMode::ThisPc
                    ? L"Speech model loaded."
                    : L"The service responded. Test doesn't verify the key, model or transcription.";
            } else {
                text = L"Test failed.\r\n" + wide(r.status().message());
            }
        }

        auto* payload = new std::wstring(std::move(text));
        if (!PostMessageW(dlg, kMsgProbeDone, static_cast<WPARAM>(generation),
                          reinterpret_cast<LPARAM>(payload))) {
            delete payload;
        }
    }).detach();
}

// ─── Populating the controls from a Settings ────────────────────────────────────────────────

void refresh_guide(HWND dlg) {
    const bool hold = IsDlgButtonChecked(dlg, kIdPushToTalk) == BST_CHECKED;
    const auto key = hotkey_shown(dlg);
    std::wstring guide = L"1. Download the model if needed, then choose OK and click in an empty document.\r\n\r\n";
    guide += hold ? L"2. Hold " + key + L" while you speak. Release to finish."
                  : L"2. Press " + key + L" once and speak.";
    if (!hold && IsDlgButtonChecked(dlg, kIdEditingMouse) == BST_CHECKED)
        guide += L" Click the preview to pause and edit. Press " + key + L" to resume.";
    if (!hold) guide += L"\r\n\r\n3. Press Enter to insert the text or Esc to discard it.";
    SetDlgItemTextW(dlg, kIdLocalGuide, guide.c_str());
}

// ─── Pause and timeout lists (settings.h, kSentencePausePresetsMs) ──────────────────────────
//
// Each item carries its value in milliseconds as item data, so reading one back is a lookup and
// not a parse of the text. The stop-listening list ends with "never", whose item data is
// kNeverItem: no duration in that list can be zero, because validate() floors it at one second.
constexpr LPARAM kNeverItem = 0;

void fill_duration_combo(HWND combo, const uint32_t* presets, size_t count, uint32_t current,
                         uint32_t fallback, bool offer_never, bool never_selected) {
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    int select = -1;
    for (const uint32_t ms : duration_choices(presets, count, current)) {
        std::wstring label = wide(describe_duration_ms(ms));
        if (ms == fallback) label += L" (default)";
        const LRESULT i = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        SendMessageW(combo, CB_SETITEMDATA, static_cast<WPARAM>(i), static_cast<LPARAM>(ms));
        if (ms == current && !never_selected) select = static_cast<int>(i);
    }
    if (offer_never) {
        const LRESULT i = SendMessageW(combo, CB_ADDSTRING, 0,
                                       reinterpret_cast<LPARAM>(L"never — only when I stop it"));
        SendMessageW(combo, CB_SETITEMDATA, static_cast<WPARAM>(i), kNeverItem);
        if (never_selected) select = static_cast<int>(i);
    }
    SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(select < 0 ? 0 : select), 0);
}

// The selected item's milliseconds, or kNeverItem.
LPARAM selected_duration(HWND combo) {
    const LRESULT i = SendMessageW(combo, CB_GETCURSEL, 0, 0);
    if (i == CB_ERR) return kNeverItem;
    return static_cast<LPARAM>(SendMessageW(combo, CB_GETITEMDATA, static_cast<WPARAM>(i), 0));
}

// ─── Push buttons, drawn by hand, and only in dark mode ─────────────────────────────────────
//
// The same hole as the tab strip had, in a different shape. There is no dark theme class that takes
// for a BS_PUSHBUTTON on this build: naming one that does not exist un-themes the control
// instead, and an unthemed button draws its 3D frame in COLOR_3DHIGHLIGHT and its label in
// COLOR_BTNTEXT — both system colours, neither of which WM_CTLCOLORBTN can change. The result
// was the giveaway: a correctly dark button face inside a white box, with a black label on it.
//
// So the buttons are BS_OWNERDRAW while the dialog is dark, and this draws them: a flat fill, a
// one-pixel border a step lighter than the face, and the label in the dialog's text colour. The
// three states Windows reports are honoured, plus hover, which it does not report — see
// button_hover_subclass.

// ─── Check boxes and radio buttons, drawn by hand, and only in dark mode ────────────────────
//
// **The same hole as the push buttons, found the same way and fixed differently.** A BUTTON in
// the check-box or radio family draws its own label, and once it is themed it does so with
// DrawThemeText and the *theme's* colour — so the parent's WM_CTLCOLORSTATIC reply, which is
// what makes every STATIC on this dialog light, is ignored. `DarkMode_Explorer` darkens the
// glyph and leaves the text at the light theme's near-black, which on our dark face is
// unreadable. Reported from use as "text is black on dark background"; it was true of every
// check box on every page, and the two new radios on the Server page merely made it obvious.
//
// Why a subclass and not BS_OWNERDRAW, which is what the push buttons use: BS_OWNERDRAW occupies
// the same style bits as BS_AUTOCHECKBOX and BS_AUTORADIOBUTTON, so turning it on takes the
// *auto* with it — the control stops toggling itself, stops answering BM_GETCHECK usefully, and
// every IsDlgButtonChecked call in this file would have to be replaced by state kept by hand.
// That is a large change to make for a colour. Painting inside a subclass leaves the style, the
// toggle, the keyboard handling and the group behaviour exactly as they were, and changes only
// the pixels.
//
// The glyph is drawn here too. The dark theme's own is a solid white box, with or without a tick.

// The box or the circle, drawn eight times too large and shrunk, because GDI does not smooth
// the edges of a curve or a slanted line.
void draw_check_glyph(HDC dc, const RECT& at, const DialogState& st, bool radio, bool checked,
                      bool disabled) {
    const theme::DialogPalette& p = theme::dialog_palette(true);
    constexpr int kScale = 8;
    const int w = at.right - at.left;
    const int big = w * kScale;
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, big, big);
    if (mem == nullptr || bitmap == nullptr) {
        if (bitmap) DeleteObject(bitmap);
        if (mem) DeleteDC(mem);
        return;
    }
    HGDIOBJ old_bitmap = SelectObject(mem, bitmap);
    const RECT all{0, 0, big, big};
    if (st.face_brush != nullptr) FillRect(mem, &all, st.face_brush);

    HGDIOBJ old_brush = SelectObject(mem, GetStockObject(DC_BRUSH));
    HGDIOBJ old_pen = SelectObject(mem, GetStockObject(NULL_PEN));
    const auto shape = [&](int inset, uint32_t colour) {
        SetDCBrushColor(mem, colour);
        const int far_edge = big - inset + 1;  // a shape without a pen stops a pixel short
        const int corner = std::max(0, big / 3 - inset * 2);
        if (radio) Ellipse(mem, inset, inset, far_edge, far_edge);
        else RoundRect(mem, inset, inset, far_edge, far_edge, corner, corner);
    };
    const uint32_t line = disabled ? p.field_border : p.glyph_border;
    if (checked) {
        shape(0, disabled ? line : p.accent);
        const uint32_t mark = disabled ? p.disabled_text : p.on_accent;
        if (radio) {
            shape(big * 3 / 10, mark);
        } else {
            const LOGBRUSH ink{BS_SOLID, mark, 0};
            HPEN pen = ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND,
                                    static_cast<DWORD>(big / 8), &ink, 0, nullptr);
            HGDIOBJ previous = SelectObject(mem, pen);
            const POINT tick[] = {{big * 24 / 100, big * 52 / 100},
                                  {big * 43 / 100, big * 70 / 100},
                                  {big * 77 / 100, big * 32 / 100}};
            Polyline(mem, tick, ARRAYSIZE(tick));
            SelectObject(mem, previous);
            DeleteObject(pen);
        }
    } else {
        shape(0, line);
        shape(px(st, 1) * kScale, disabled ? p.face : p.field);
    }

    const int old_mode = SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchBlt(dc, at.left, at.top, w, w, mem, 0, 0, big, big, SRCCOPY);
    SetStretchBltMode(dc, old_mode);
    SelectObject(mem, old_pen);
    SelectObject(mem, old_brush);
    SelectObject(mem, old_bitmap);
    DeleteObject(bitmap);
    DeleteDC(mem);
}

void paint_check_or_radio(HWND hwnd, DialogState& st) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    if (st.face_brush != nullptr) FillRect(dc, &rc, st.face_brush);

    const theme::DialogPalette& p = theme::dialog_palette(true);
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR type = style & BS_TYPEMASK;
    const bool radio = type == BS_RADIOBUTTON || type == BS_AUTORADIOBUTTON;
    const bool checked = SendMessageW(hwnd, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool disabled = IsWindowEnabled(hwnd) == FALSE;

    // 13 logical px is the size Windows has drawn these at since the beginning.
    const int box = px(st, 13);
    const int top = rc.top + ((rc.bottom - rc.top) - box) / 2;
    const RECT glyph{rc.left, top, rc.left + box, top + box};
    draw_check_glyph(dc, glyph, st, radio, checked, disabled);

    // The label, in the colour the rest of the dialog uses — which is the whole point of this
    // function. Disabled takes the palette's own grey rather than COLOR_GRAYTEXT, which is tuned
    // for a light face and disappears on a dark one.
    RECT text{glyph.right + px(st, 6), rc.top, rc.right, rc.bottom};
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, disabled ? p.disabled_text : p.text);
    HGDIOBJ previous_font = SelectObject(dc, st.font);
    wchar_t label[256]{};
    GetWindowTextW(hwnd, label, ARRAYSIZE(label));
    DrawTextW(dc, label, -1, &text,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

    // Keyboard focus. Windows draws this for us on an unowned button and cannot here, and a
    // dialog you can tab through without seeing where you are is worse than one that is light.
    if ((SendMessageW(hwnd, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS) == 0 &&
        GetFocus() == hwnd) {
        RECT focus = text;
        DrawTextW(dc, label, -1, &focus, DT_LEFT | DT_SINGLELINE | DT_CALCRECT | DT_NOPREFIX);
        focus.top = rc.top;
        focus.bottom = rc.bottom;
        InflateRect(&focus, px(st, 1), 0);
        SetTextColor(dc, p.text);
        DrawFocusRect(dc, &focus);
    }

    SelectObject(dc, previous_font);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK check_radio_subclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id,
                                      DWORD_PTR ref) {
    auto* st = reinterpret_cast<DialogState*>(ref);
    switch (msg) {
        case WM_PAINT:
            // Inert in light mode, like the button hover subclass: the
            // system's own painting is right there and a hand-drawn imitation of it could only
            // differ.
            if (st != nullptr && st->dark) {
                paint_check_or_radio(hwnd, *st);
                return 0;
            }
            break;

        case WM_ERASEBKGND:
            // The paint above fills the whole client rect. Letting the default erase run first
            // is a visible flash on every toggle.
            if (st != nullptr && st->dark) return 1;
            break;

        case BM_SETCHECK:
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
        case WM_ENABLE:
            // A state the paint reads but Windows does not know we are reading. Repainted after
            // the default handler has actually changed it.
            if (st != nullptr && st->dark) {
                const LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
                InvalidateRect(hwnd, nullptr, FALSE);
                return r;
            }
            break;

        case WM_NCDESTROY:
            RemoveWindowSubclass(hwnd, check_radio_subclass, id);
            break;

        default:
            break;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// ─── The borders of the fields ──────────────────────────────────────────────────────────────
//
// The dark theme class draws an edit's and a list's border in a light grey (#9B9B9B), which over
// a page of a dozen fields is what the eye goes to. So in dark mode the border is drawn here, one
// step above the face, and brighter only on the field that has the keyboard.

void frame_rect(HDC dc, const RECT& rc, uint32_t colour) {
    SetDCBrushColor(dc, colour);
    FrameRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

void paint_field_border(HWND hwnd) {
    const theme::DialogPalette& p = theme::dialog_palette(true);
    RECT window{};
    GetWindowRect(hwnd, &window);
    POINT client{};
    ClientToScreen(hwnd, &client);
    const int edge = client.y - window.top;  // 0 for the read-only box under Test
    if (edge <= 0) return;
    HDC dc = GetWindowDC(hwnd);
    if (dc == nullptr) return;
    RECT rc{0, 0, window.right - window.left, window.bottom - window.top};
    frame_rect(dc, rc, GetFocus() == hwnd ? p.field_focus : p.field_border);
    for (int i = 1; i < edge; ++i) {
        InflateRect(&rc, -1, -1);
        frame_rect(dc, rc, IsWindowEnabled(hwnd) ? p.field : p.face);
    }
    ReleaseDC(hwnd, dc);
}

// Show the scroll bar of a multi-line box only while its text does not fit. Windows shows it
// always, greyed, which puts two full-height bars on a page with nothing to scroll.
void fit_scroll_bar(HWND hwnd, const DialogState& st) {
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & ES_MULTILINE) == 0) return;
    RECT text{};
    SendMessageW(hwnd, EM_GETRECT, 0, reinterpret_cast<LPARAM>(&text));
    int line = px(st, st.line_h);
    if (HDC dc = GetDC(hwnd)) {
        HGDIOBJ previous = SelectObject(dc, st.font);
        TEXTMETRICW tm{};
        if (GetTextMetricsW(dc, &tm)) line = tm.tmHeight;
        SelectObject(dc, previous);
        ReleaseDC(hwnd, dc);
    }
    const LRESULT lines = SendMessageW(hwnd, EM_GETLINECOUNT, 0, 0);
    const bool needed = lines * line > text.bottom - text.top;
    if (needed != ((style & WS_VSCROLL) != 0)) ShowScrollBar(hwnd, SB_VERT, needed);
}

// The example text of an empty field (set_cue). Windows draws it in a grey made for a white
// field, 1.8:1 on this one, and offers no message to change the colour. False when there is
// none to draw and the control should paint itself.
bool paint_cue(HWND hwnd, const DialogState& st) {
    if (GetWindowTextLengthW(hwnd) != 0) return false;
    wchar_t cue[128]{};
    if (!SendMessageW(hwnd, EM_GETCUEBANNER, reinterpret_cast<WPARAM>(cue), ARRAYSIZE(cue)) ||
        cue[0] == L'\0') {
        return false;
    }
    const theme::DialogPalette& p = theme::dialog_palette(true);
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);  // hides the caret until EndPaint
    RECT rc{};
    GetClientRect(hwnd, &rc);
    SetDCBrushColor(dc, IsWindowEnabled(hwnd) ? p.field : p.face);
    FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    RECT text{};
    SendMessageW(hwnd, EM_GETRECT, 0, reinterpret_cast<LPARAM>(&text));
    HGDIOBJ previous = SelectObject(dc, st.font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, p.hint);
    DrawTextW(dc, cue, -1, &text, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, previous);
    EndPaint(hwnd, &ps);
    return true;
}

LRESULT CALLBACK edit_subclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id,
                               DWORD_PTR ref) {
    auto* st = reinterpret_cast<DialogState*>(ref);
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, edit_subclass, id);
    if (msg == WM_PAINT && wp == 0 && st->dark && paint_cue(hwnd, *st)) return 0;
    const LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
    switch (msg) {
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
        case WM_ENABLE:
            // The control may have drawn the hint itself just now, in its own grey.
            if (st->dark && GetWindowTextLengthW(hwnd) == 0) InvalidateRect(hwnd, nullptr, FALSE);
            [[fallthrough]];
        case WM_NCPAINT:
            if (st->dark) paint_field_border(hwnd);
            break;
        // Everything that can change the text of a box. EN_CHANGE would be shorter, but a
        // multi-line edit does not send it for WM_SETTEXT.
        case WM_SETTEXT:
            // Skip the empty result in keyboard navigation. A result can be selected and copied.
            if (GetDlgCtrlID(hwnd) == kIdServerStatus)
                EnableWindow(hwnd, GetWindowTextLengthW(hwnd) > 0);
            [[fallthrough]];
        case WM_CHAR:
        case WM_KEYDOWN:
        case WM_PASTE:
        case WM_CUT:
        case WM_CLEAR:
        case WM_UNDO:
        case EM_UNDO:
        case EM_REPLACESEL:
            fit_scroll_bar(hwnd, *st);
            break;
        default:
            break;
    }
    return r;
}

LRESULT CALLBACK list_border_subclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id,
                                      DWORD_PTR ref) {
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, list_border_subclass, id);
    const LRESULT result = DefSubclassProc(hwnd, msg, wp, lp);
    if ((msg == WM_NCPAINT || msg == WM_SETFOCUS || msg == WM_KILLFOCUS) &&
        reinterpret_cast<DialogState*>(ref)->dark) {
        paint_field_border(hwnd);
    }
    return result;
}

// Windows paints the list into a bitmap, the border is drawn over it there, and the result goes
// to the screen in one step, so the light border is never seen, not even for a frame.
void paint_combo(HWND hwnd) {
    const theme::DialogPalette& p = theme::dialog_palette(true);
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    HDC mem = nullptr;
    if (HPAINTBUFFER buffer = BeginBufferedPaint(dc, &rc, BPBF_COMPATIBLEBITMAP, nullptr, &mem)) {
        DefSubclassProc(hwnd, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(mem), PRF_CLIENT);
        frame_rect(mem, rc, GetFocus() == hwnd ? p.field_focus : p.field_border);
        EndBufferedPaint(buffer, TRUE);
    }
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK combo_subclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id,
                                DWORD_PTR ref) {
    auto* st = reinterpret_cast<DialogState*>(ref);
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, combo_subclass, id);
    if (st->dark && msg == WM_PAINT && wp == 0) {
        paint_combo(hwnd);
        return 0;
    }
    const LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
    // The control draws straight to the screen, with its own border, when its selection or its
    // focus changes.
    if (st->dark && (msg == WM_SETFOCUS || msg == WM_KILLFOCUS || msg == CB_SETCURSEL ||
                     msg == WM_ENABLE || msg == WM_LBUTTONUP || msg == WM_KEYDOWN ||
                     msg == WM_MOUSEWHEEL || msg == CB_SHOWDROPDOWN)) {
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return r;
}

// The microphone level. The theme's bar has a light frame and a white stub at zero.
LRESULT CALLBACK meter_subclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id,
                                DWORD_PTR ref) {
    auto* st = reinterpret_cast<DialogState*>(ref);
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, meter_subclass, id);
    if (st->dark && msg == WM_ERASEBKGND) return 1;
    if (st->dark && msg == WM_PAINT) {
        const theme::DialogPalette& p = theme::dialog_palette(true);
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        frame_rect(dc, rc, p.field_border);
        InflateRect(&rc, -1, -1);
        PBRANGE range{};
        SendMessageW(hwnd, PBM_GETRANGE, FALSE, reinterpret_cast<LPARAM>(&range));
        const int at = static_cast<int>(SendMessageW(hwnd, PBM_GETPOS, 0, 0));
        const int span = std::max(1, range.iHigh - range.iLow);
        RECT bar = rc;
        bar.right = rc.left + MulDiv(rc.right - rc.left, at - range.iLow, span);
        SetDCBrushColor(dc, p.accent);
        FillRect(dc, &bar, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        rc.left = bar.right;
        SetDCBrushColor(dc, p.field);
        FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        EndPaint(hwnd, &ps);
        return 0;
    }
    const LRESULT r = DefSubclassProc(hwnd, msg, wp, lp);
    if (st->dark && msg == PBM_SETPOS) InvalidateRect(hwnd, nullptr, FALSE);
    return r;
}

void draw_dialog_button(DialogState& st, const DRAWITEMSTRUCT* di) {
    if (di == nullptr) return;
    const theme::DialogPalette& p = theme::dialog_palette(st.dark);

    const bool pressed = (di->itemState & ODS_SELECTED) != 0;
    const bool disabled = (di->itemState & ODS_DISABLED) != 0;
    const bool focused = (di->itemState & ODS_FOCUS) != 0;
    const bool hot = di->hwndItem == st.hot_button;
    // Which button Enter presses. Read from the state and not from BS_DEFPUSHBUTTON, because
    // BS_OWNERDRAW *is* the type bits — turning it on is what removed that style in the first
    // place, and it is why dialog_proc answers DM_GETDEFID by hand.
    const bool is_default = static_cast<int>(di->CtlID) == st.default_id;

    uint32_t fill = p.button;
    if (is_default) fill = p.button_default;
    if (hot) fill = p.button_hot;
    if (pressed) fill = p.button_pressed;

    RECT rc = di->rcItem;
    if (HBRUSH brush = CreateSolidBrush(fill)) {
        FillRect(di->hDC, &rc, brush);
        DeleteObject(brush);
    }
    const DownloadButton* download = active_download(st, di->CtlID);
    if (download) {
        RECT progress = rc;
        progress.right = rc.left + MulDiv(rc.right - rc.left, download->done_mb, download->total_mb);
        // Keep the full caption readable on both sides of the moving edge.
        if (HBRUSH bar = CreateSolidBrush(st.dark ? RGB(10, 85, 145) : RGB(161, 212, 255))) {
            FillRect(di->hDC, &progress, bar);
            DeleteObject(bar);
        }
    }
    // The focus ring is the only place a bright line belongs: it is the answer to "where does
    // the keyboard go next", and it is drawn only while the button actually has the focus.
    if (HBRUSH edge = CreateSolidBrush(focused ? p.text : p.button_border)) {
        FrameRect(di->hDC, &rc, edge);
        DeleteObject(edge);
    }

    wchar_t text[128]{};
    GetWindowTextW(di->hwndItem, text, ARRAYSIZE(text));
    SetBkMode(di->hDC, TRANSPARENT);
    SetTextColor(di->hDC, disabled && !download ? p.disabled_text : p.text);
    HGDIOBJ previous = SelectObject(di->hDC, st.font);
    // Pressed buttons move their label a pixel down and right, which is the other half of what
    // makes a flat button feel like it was clicked.
    if (pressed) OffsetRect(&rc, 1, 1);
    DrawTextW(di->hDC, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(di->hDC, previous);
}

// Hover, which DRAWITEMSTRUCT does not carry.
//
// A themed button gets its hot state from the theme engine; an owner-drawn one gets nothing, and
// a button that does not react to the pointer at all reads as disabled. TrackMouseEvent is what
// turns "the pointer is here" into a WM_MOUSELEAVE when it is not, without a timer.
LRESULT CALLBACK button_hover_subclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id,
                                       DWORD_PTR ref) {
    auto* st = reinterpret_cast<DialogState*>(ref);
    if (st != nullptr && st->dark) {
        if (msg == WM_MOUSEMOVE && st->hot_button != hwnd) {
            st->hot_button = hwnd;
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&track);
            InvalidateRect(hwnd, nullptr, TRUE);
        } else if (msg == WM_MOUSELEAVE && st->hot_button == hwnd) {
            st->hot_button = nullptr;
            InvalidateRect(hwnd, nullptr, TRUE);
        }
    }
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, button_hover_subclass, id);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// Draw progress inside the same button in both themes. In light mode Windows draws the
// other buttons, including this one once the download ends.
void style_push_button(HWND button, const DialogState& st, int id) {
    const bool draw = st.dark || active_download(st, id);
    const LONG_PTR type = draw ? BS_OWNERDRAW : (id == st.default_id ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON);
    const LONG_PTR style = GetWindowLongPtrW(button, GWL_STYLE);
    if ((style & BS_TYPEMASK) != type) {
        SetWindowLongPtrW(button, GWL_STYLE, (style & ~static_cast<LONG_PTR>(BS_TYPEMASK)) | type);
        InvalidateRect(button, nullptr, TRUE);
    }
}

void restyle_push_buttons(HWND dlg, DialogState& st) {
    const int push_buttons[] = {kIdOk,           kIdCancel,          kIdDefaults,
                                kIdSaveSnapshot, kIdRestoreSnapshot, kIdAdvanced,
                                kIdBack,         kIdServerTest,      kIdModelDownload,
                                kIdUpdateNow,    kIdLipsPage,        kIdLipsBack,
                                kIdLipsDownload, kIdLipsTune,        kIdLipsForget,
                                kIdLipsImport,   kIdLipsExport,      kIdMicrophonePrivacy,
                                kIdMicCheck,      kIdChooseFolder,    kIdDefaultFolder,
                                kIdOpenLogs,      kIdOpenRecordings,  kIdAppRules,
                                kIdRulesBack,     kIdRemoveRule,      kIdBrowseApp,
                                kIdAddApp};
    for (const int id : push_buttons) {
        HWND h = GetDlgItem(dlg, id);
        if (h == nullptr) continue;
        style_push_button(h, st, id);
        // Inert while `dark` is false, and installed once: a subclass added and removed on every
        // scheme change is one more thing to get wrong for no gain.
        SetWindowSubclass(h, button_hover_subclass, 1, reinterpret_cast<DWORD_PTR>(&st));
        InvalidateRect(h, nullptr, TRUE);
    }
}

void set_default_button(HWND dlg, DialogState& st, int id) {
    if (st.default_id == id) return;
    st.default_id = id;
    restyle_push_buttons(dlg, st);
}

// Repaint the dialog itself in `dark` (or out of it). Called when the window is created, when
// the colour-scheme combo moves, and when Windows changes scheme while the dialog is open.
//
// Apply the theme to the title bar and control frames drawn by Windows. The dialog
// uses its own brushes for the background and the WM_CTLCOLOR* replies.
void apply_dialog_theme(HWND dlg, DialogState& st, bool dark) {
    st.dark = dark;

    if (st.face_brush) DeleteObject(st.face_brush);
    if (st.field_brush) DeleteObject(st.field_brush);
    st.face_brush = nullptr;
    st.field_brush = nullptr;
    if (dark) {
        const theme::DialogPalette& p = theme::dialog_palette(true);
        st.face_brush = CreateSolidBrush(p.face);
        st.field_brush = CreateSolidBrush(p.field);
    }

    theme::apply_window_dark_mode(reinterpret_cast<uintptr_t>(dlg), dark);

    restyle_push_buttons(dlg, st);
    st.hot_button = nullptr;

    // Every check box, radio button, field and list on every page. Enumerated rather than listed by id: a list
    // would go stale the first time one was
    // added, and "the one nobody updated the list for" is precisely the control that would still
    // be drawing black text on a dark face.
    //
    // Installed once and left in place, like the two subclasses above: it is inert while `dark`
    // is false, and adding and removing it on every scheme change is one more thing to get wrong
    // for no gain.
    EnumChildWindows(
        dlg,
        [](HWND child, LPARAM param) -> BOOL {
            wchar_t cls[32]{};
            if (GetClassNameW(child, cls, ARRAYSIZE(cls)) == 0) return TRUE;
            const auto state = static_cast<DWORD_PTR>(param);
            if (_wcsicmp(cls, L"Edit") == 0) {
                SetWindowSubclass(child, edit_subclass, 1, state);
                fit_scroll_bar(child, *reinterpret_cast<DialogState*>(param));
                // RedrawWindow below repaints the client areas, and the border is outside them.
                RedrawWindow(child, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
            } else if (_wcsicmp(cls, L"ComboBox") == 0) {
                SetWindowSubclass(child, combo_subclass, 1, state);
            } else if (GetDlgCtrlID(child) == kIdRuleList) {
                SetWindowSubclass(child, list_border_subclass, 1, state);
                RedrawWindow(child, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE);
            } else if (_wcsicmp(cls, PROGRESS_CLASSW) == 0) {
                SetWindowSubclass(child, meter_subclass, 1, state);
            }
            if (_wcsicmp(cls, L"Button") != 0) return TRUE;
            const LONG_PTR type = GetWindowLongPtrW(child, GWL_STYLE) & BS_TYPEMASK;
            if (type == BS_AUTOCHECKBOX || type == BS_CHECKBOX || type == BS_AUTORADIOBUTTON ||
                type == BS_RADIOBUTTON) {
                SetWindowSubclass(child, check_radio_subclass, 1, state);
                InvalidateRect(child, nullptr, TRUE);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&st));

    // RDW_ALLCHILDREN and UPDATENOW for the same reason show_page() spells out below: the erase
    // and the children's repaint have to happen in this call, not at the next idle, or the
    // window is briefly two schemes at once.
    RedrawWindow(dlg, nullptr, nullptr,
                 RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

// Put the dialog in whatever scheme the combo currently names, resolved against Windows.
//
// The *combo*, not st.settings: the scheme is the one setting in this dialog whose effect the
// user can see while choosing it, so it follows the selection immediately rather than waiting
// for OK. Nothing is written by this — cancelling still leaves the file untouched, and the
// dialog was only ever borrowing the colours.
//
// The dialog has no colour setting of its own. Two schemes for one application is a question
// nobody wants to be asked, so it takes the pill's. ThemeMode::Custom paints it light: those
// colours are the *pill's*, and there is nothing in them to derive a dialog face from (see
// theme_paints_dark in overlay.h).
void refresh_dialog_theme(HWND dlg, DialogState& st) {
    const auto chosen = static_cast<ThemeMode>(combo_selected_value(
        GetDlgItem(dlg, kIdTheme), static_cast<LPARAM>(ThemeMode::System)));
    apply_dialog_theme(dlg, st, theme_paints_dark(chosen, theme::system_prefers_dark()));
}

// ─── Rules for particular apps ──────────────────────────────────────────────────────────────
//
// Keep the list in file order. Edit the dialog's copy of each AppPolicy directly so notes
// (including those from "Send another way") and inactive options survive a change of method.
InjectMethod selected_method(HWND dlg) {
    return static_cast<InjectMethod>(combo_selected_value(
        GetDlgItem(dlg, kIdInjectMethod), static_cast<LPARAM>(InjectMethod::Clipboard)));
}

const wchar_t* rule_method(const AppPolicy& rule) {
    if (!rule.supported) return L"Off";
    return rule.method == InjectMethod::Clipboard ? L"Paste" : L"Type";
}

void draw_app_rule(const DialogState& st, const DRAWITEMSTRUCT& item) {
    if (item.itemID >= st.settings.app_policies.size()) return;
    const AppPolicy& rule = st.settings.app_policies[item.itemID];
    const bool selected = (item.itemState & ODS_SELECTED) != 0;
    const auto& colors = theme::dialog_palette(st.dark);
    HDC dc = item.hDC;
    const int saved = SaveDC(dc);
    SetDCBrushColor(dc, selected ? GetSysColor(COLOR_HIGHLIGHT) : colors.field);
    FillRect(dc, &item.rcItem, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, selected ? GetSysColor(COLOR_HIGHLIGHTTEXT) : colors.field_text);
    SelectObject(dc, st.font);
    RECT r = item.rcItem;
    InflateRect(&r, -px(st, 8), 0);
    constexpr UINT style = DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX;
    DrawTextW(dc, rule_method(rule), -1, &r, style | DT_RIGHT);
    r.right -= px(st, 54);
    DrawTextW(dc, wide(rule.process_name).c_str(), -1, &r, style | DT_END_ELLIPSIS);
    if (item.itemState & ODS_FOCUS) DrawFocusRect(dc, &item.rcItem);
    RestoreDC(dc, saved);
}

size_t selected_rule(HWND dlg) {
    return static_cast<size_t>(SendDlgItemMessageW(dlg, kIdRuleList, LB_GETCURSEL, 0, 0));
}

void show_selected_rule(HWND dlg, const DialogState& st) {
    const auto& rules = st.settings.app_policies;
    const size_t index = selected_rule(dlg);
    const AppPolicy* rule = index < rules.size() ? &rules[index] : nullptr;
    SetDlgItemTextW(dlg, kIdSelectedApp, rule ? wide(rule->process_name).c_str()
                                             : L"Add an app to choose how it receives text.");
    EnableWindow(GetDlgItem(dlg, kIdSelectedApp), rule != nullptr);
    for (int id : {kIdRemoveRule, kIdRulePaste, kIdRuleType, kIdRuleOff}) {
        EnableWindow(GetDlgItem(dlg, id), rule != nullptr);
    }
    int checked = 0;
    if (rule) {
        checked = rule->method == InjectMethod::Clipboard ? kIdRulePaste : kIdRuleType;
        if (!rule->supported) checked = kIdRuleOff;
    }
    CheckRadioButton(dlg, kIdRulePaste, kIdRuleOff, checked);
    const bool paste = checked == kIdRulePaste;
    const bool all = IsDlgButtonChecked(dlg, kIdPasteChord) == BST_CHECKED;
    EnableWindow(GetDlgItem(dlg, kIdRuleShift), paste && !all);
    const bool shift = paste && (all || rule->use_ctrl_shift_v);
    CheckDlgButton(dlg, kIdRuleShift, shift ? BST_CHECKED : BST_UNCHECKED);
    const wchar_t* hint = all ? L"You chose Ctrl+Shift+V for every app under Typing."
                              : L"Dictate already uses Ctrl+Shift+V in recognized terminals.";
    SetDlgItemTextW(dlg, kIdShiftHint, paste ? hint : L"");
}

void refresh_rules(HWND dlg, const DialogState& st, size_t index) {
    const auto& rules = st.settings.app_policies;
    const auto caption = L"Rules for particular apps (" + std::to_wstring(rules.size()) + L") \x203A";
    SetDlgItemTextW(dlg, kIdAppRules, caption.c_str());
    HWND list = GetDlgItem(dlg, kIdRuleList);
    const auto top = SendMessageW(list, LB_GETTOPINDEX, 0, 0);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (const auto& rule : rules) {
        // Also expose the method to screen readers and keep type-to-select by filename.
        const auto text = wide(rule.process_name) + L" — " + rule_method(rule);
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
    }
    if (!rules.empty()) {
        SendMessageW(list, LB_SETTOPINDEX, top, 0);
        SendMessageW(list, LB_SETCURSEL, std::min(index, rules.size() - 1), 0);
    }
    show_selected_rule(dlg, st);
}

// A pasted path (including Explorer's quoted "Copy as path") and Browse both identify
// the same program as a bare filename. Only the filename is available at dictation time.
std::string app_filename(HWND dlg) {
    auto name = get_text(GetDlgItem(dlg, kIdAppName));
    const auto start = name.find_first_not_of(L" \t");
    if (start == std::wstring::npos) return {};
    name = name.substr(start, name.find_last_not_of(L" \t") - start + 1);
    if (name.size() >= 2 && name.front() == L'"' && name.back() == L'"') {
        name = name.substr(1, name.size() - 2);
    }
    name = std::filesystem::path(name).filename().wstring();
    if (name.size() <= 4 || name.size() > 255 ||
        name.find_first_of(L"<>:\"|?*") != std::wstring::npos ||
        std::any_of(name.begin(), name.end(), [](wchar_t c) { return c < L' '; })) return {};
    std::string exe = narrow(name);
    lowercase_app_name(exe);
    if (!exe.ends_with(".exe")) return {};
    return exe;
}

void update_app_hint(HWND dlg) {
    const bool valid = !app_filename(dlg).empty();
    EnableWindow(GetDlgItem(dlg, kIdAddApp), valid);
    const wchar_t* hint = L"The rule applies to every window of the program, including all tabs in a browser.";
    if (valid) hint = L"Choose Add, then select how to send text to this app.";
    else if (GetWindowTextLengthW(GetDlgItem(dlg, kIdAppName)))
        hint = L"Enter a filename ending in .exe, such as example.exe.";
    SetDlgItemTextW(dlg, kIdAppHint, hint);
}

void browse_for_app(HWND dlg) {
    std::vector<wchar_t> file(32768);
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = dlg;
    ofn.lpstrFilter = L"Applications (*.exe)\0*.exe\0";
    ofn.lpstrFile = file.data();
    ofn.nMaxFile = static_cast<DWORD>(file.size());
    ofn.lpstrTitle = L"Choose an app";
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    SetDlgItemTextW(dlg, kIdAppName, file.data() + ofn.nFileOffset);
    SetFocus(GetDlgItem(dlg, kIdAddApp));
}

void add_app_rule(HWND dlg, DialogState& st, const std::string& exe) {
    if (exe.empty()) return;
    auto& rules = st.settings.app_policies;
    const AppPolicy* existing = find_app_policy(rules, exe);
    const size_t index = existing ? static_cast<size_t>(existing - rules.data()) : rules.size();
    if (!existing) {
        AppPolicy rule;
        rule.process_name = exe;
        rule.method = selected_method(dlg);
        rules.push_back(std::move(rule));
    }
    SetDlgItemTextW(dlg, kIdAppName, L"");
    refresh_rules(dlg, st, index);
    SetFocus(GetDlgItem(dlg, kIdRuleList));
}

// Enumerate only when the user opens the picker. Keep window titles in the control
// until it closes. Never derive a filename by parsing a title.
void reset_open_apps(HWND combo, DialogState& st) {
    st.open_apps.clear();
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    combo_add(combo, L"Choose an open window…");
    SendMessageW(combo, CB_SETCURSEL, 0, 0);
}

BOOL CALLBACK list_open_app(HWND window, LPARAM param) {
    if (!IsWindowVisible(window) || window == GetShellWindow()) return TRUE;
    DWORD pid = 0;
    if (!GetWindowThreadProcessId(window, &pid) || pid == GetCurrentProcessId()) return TRUE;
    const auto style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if (style & WS_EX_TOOLWINDOW) return TRUE;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked) return TRUE;
    wchar_t title[512]{};
    if (!GetWindowTextW(window, title, static_cast<int>(std::size(title)))) return TRUE;
    const auto exe = process_name_of(pid);
    if (exe.empty()) return TRUE;
    for (auto& c : title) {
        if (!c) break;
        if (c < L' ') c = L' ';
    }
    const auto label = wide(exe) + L" — " + title;
    HWND combo = reinterpret_cast<HWND>(param);
    auto& st = *reinterpret_cast<DialogState*>(GetWindowLongPtrW(GetParent(combo), GWLP_USERDATA));
    if (SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str())) >= 0) {
        st.open_apps.push_back(exe);
    }
    return TRUE;
}

void open_app_picker(HWND dlg, DialogState& st, int code) {
    HWND combo = GetDlgItem(dlg, kIdOpenApps);
    if (code == CBN_DROPDOWN) {
        reset_open_apps(combo, st);
        EnumWindows(list_open_app, reinterpret_cast<LPARAM>(combo));
        if (st.open_apps.empty()) combo_add(combo, L"No other open windows found");
    } else if (code == CBN_SELENDOK) {
        const auto i = SendMessageW(combo, CB_GETCURSEL, 0, 0);
        if (i > 0 && static_cast<size_t>(i) <= st.open_apps.size()) {
            add_app_rule(dlg, st, st.open_apps[static_cast<size_t>(i) - 1]);
        }
    } else if (code == CBN_CLOSEUP) {
        reset_open_apps(combo, st);
    }
}

void change_app_rule(HWND dlg, DialogState& st, int id) {
    auto& rules = st.settings.app_policies;
    const size_t index = selected_rule(dlg);
    if (index >= rules.size()) return;
    AppPolicy& rule = rules[index];
    if (id == kIdRemoveRule) {
        rules.erase(rules.begin() + index);
        SetFocus(GetDlgItem(dlg, rules.empty() ? kIdAppName : kIdRuleList));
    } else if (id == kIdRuleShift) {
        rule.use_ctrl_shift_v = IsDlgButtonChecked(dlg, id) == BST_CHECKED;
        return;
    } else {
        rule.supported = id != kIdRuleOff;
        if (rule.supported) {
            rule.method = id == kIdRulePaste ? InjectMethod::Clipboard : InjectMethod::SendInput;
        }
    }
    refresh_rules(dlg, st, index);
}

void load_controls(HWND dlg, DialogState& st) {
    const Settings& s = st.settings;

    // Activation.
    HWND hk = GetDlgItem(dlg, kIdHotkey);
    SendMessageW(hk, CB_RESETCONTENT, 0, 0);
    const std::vector<std::pair<std::string, HotkeySpec>> presets = hotkey_presets();
    const std::string current = s.hotkey.to_display_string();
    int hk_sel = -1;
    for (size_t i = 0; i < presets.size(); ++i) {
        combo_add(hk, wide(presets[i].first).c_str());
        if (presets[i].second.vk == s.hotkey.vk && presets[i].second.mods == s.hotkey.mods) {
            hk_sel = static_cast<int>(i);
        }
    }
    if (hk_sel < 0) {
        // A binding set by hand in the file that is not one of the offered presets is kept, not
        // silently replaced — the file is allowed to be ahead of the menu.
        combo_add(hk, wide(current).c_str());
        hk_sel = static_cast<int>(presets.size());
    }
    SendMessageW(hk, CB_SETCURSEL, static_cast<WPARAM>(hk_sel), 0);
    CheckDlgButton(dlg, kIdPushToTalk, s.hotkey.push_to_talk ? BST_CHECKED : BST_UNCHECKED);

    HWND lk = GetDlgItem(dlg, kIdLipsHotkey);
    SendMessageW(lk, CB_RESETCONTENT, 0, 0);
    combo_add_value(lk, L"none", kNoHotkey);
    LPARAM lips_key = s.lips.hotkey.vk == 0 ? kNoHotkey : static_cast<LPARAM>(presets.size());
    for (size_t i = 0; i < presets.size(); ++i) {
        combo_add_value(lk, wide(presets[i].first).c_str(), static_cast<LPARAM>(i));
        if (presets[i].second.same_keys(s.lips.hotkey)) lips_key = static_cast<LPARAM>(i);
    }
    if (lips_key == static_cast<LPARAM>(presets.size())) {
        combo_add_value(lk, wide(s.lips.hotkey.to_display_string()).c_str(), lips_key);
    }
    combo_select_value(lk, lips_key);

    {
        const SessionConfig fallback;
        fill_duration_combo(GetDlgItem(dlg, kIdEndpointMs), kSentencePausePresetsMs,
                            std::size(kSentencePausePresetsMs), s.session.endpoint_silence_ms,
                            fallback.endpoint_silence_ms, /*offer_never=*/false,
                            /*never_selected=*/false);
        fill_duration_combo(GetDlgItem(dlg, kIdLipsPauseMs), kSentencePausePresetsMs,
                            std::size(kSentencePausePresetsMs), s.lips.pause_ms,
                            LipSettings{}.pause_ms, /*offer_never=*/false, /*never_selected=*/false);
        fill_duration_combo(GetDlgItem(dlg, kIdSessionMs), kStopListeningPresetsMs,
                            std::size(kStopListeningPresetsMs), s.session.session_silence_ms,
                            fallback.session_silence_ms, /*offer_never=*/true,
                            s.session.session_silence_never);
    }

    // Editing in the pill (docs/editing.md §12), on the Advanced page.
    CheckDlgButton(dlg, kIdEditingMouse, s.editing.mouse ? BST_CHECKED : BST_UNCHECKED);
    HWND fk = GetDlgItem(dlg, kIdEditingForeign);
    SendMessageW(fk, CB_RESETCONTENT, 0, 0);
    combo_add(fk, L"are ignored \x2014 show the key in the pill");
    combo_add(fk, L"finish the session \x2014 the key reaches your document");
    SendMessageW(fk, CB_SETCURSEL,
                 s.editing.on_foreign_key == ForeignKeyAction::EndSession ? 1u : 0u, 0);
    refresh_guide(dlg);

    // Typing, on the Advanced page. Paste first: it is the default (settings.h,
    // first_run_inject), and simulated keys garble Windows 11 Notepad.
    HWND im = GetDlgItem(dlg, kIdInjectMethod);
    SendMessageW(im, CB_RESETCONTENT, 0, 0);
    combo_add_value(im, L"Paste", static_cast<LPARAM>(InjectMethod::Clipboard));
    combo_add_value(im, L"Type with keys", static_cast<LPARAM>(InjectMethod::SendInput));
    combo_select_value(im, static_cast<LPARAM>(s.inject.method));
    CheckDlgButton(dlg, kIdPasteChord, s.paste_ctrl_shift_v_default ? BST_CHECKED : BST_UNCHECKED);
    reset_open_apps(GetDlgItem(dlg, kIdOpenApps), st);
    SetDlgItemTextW(dlg, kIdAppName, L"");
    update_app_hint(dlg);
    refresh_rules(dlg, st, 0);

    // Show the saved speech mode, or "On this PC" until the user configures one.
    const ServerMode shown_mode = speech_choice_shown(s.server);
    CheckDlgButton(dlg, kIdServerModeLocal,
                   shown_mode == ServerMode::Local ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, kIdServerModeThisPc,
                   shown_mode == ServerMode::ThisPc ? BST_CHECKED : BST_UNCHECKED);
    HWND timing = GetDlgItem(dlg, kIdServerLivePreview);
    SendMessageW(timing, CB_RESETCONTENT, 0, 0);
    combo_add_value(timing, L"as I speak (extra requests may cost more)", TRUE);
    combo_add_value(timing, L"after each pause", FALSE);
    combo_select_value(timing, s.server.live_preview);
    SetWindowTextW(GetDlgItem(dlg, kIdServerUrl), wide(s.server.url).c_str());
    SetWindowTextW(GetDlgItem(dlg, kIdServerModel), wide(s.server.model).c_str());
    SetWindowTextW(GetDlgItem(dlg, kIdServerApiKey), wide(s.server.api_key).c_str());
    SetWindowTextW(GetDlgItem(dlg, kIdContextTerms), terms_to_text(s.context_terms).c_str());
    update_server_mode_ui(dlg);
    refresh_model_ui(dlg, st);

    // Audio.
    HWND dev = GetDlgItem(dlg, kIdAudioDevice);
    SendMessageW(dev, CB_RESETCONTENT, 0, 0);
    combo_add(dev, L"Windows default microphone");
    int dev_sel = 0;
    for (size_t i = 0; i < st.devices.size(); ++i) {
        std::wstring label = wide(st.devices[i].friendly_name);
        if (st.devices[i].is_default) label += L"  [default]";
        combo_add(dev, label.c_str());
        if (st.devices[i].id == s.audio_device_id) dev_sel = static_cast<int>(i) + 1;
    }
    SendMessageW(dev, CB_SETCURSEL, static_cast<WPARAM>(dev_sel), 0);
    SetDlgItemTextW(dlg, kIdMicStatus, L"");

    // Overlay.
    CheckDlgButton(dlg, kIdHideFromCapture,
                   s.overlay_hide_from_capture ? BST_CHECKED : BST_UNCHECKED);
    HWND th = GetDlgItem(dlg, kIdTheme);
    SendMessageW(th, CB_RESETCONTENT, 0, 0);
    // If the file selects custom colours, include that choice in the list so
    // pressing OK preserves the theme.
    combo_add_value(th, L"follow Windows", static_cast<LPARAM>(ThemeMode::System));
    combo_add_value(th, L"light", static_cast<LPARAM>(ThemeMode::Light));
    combo_add_value(th, L"dark", static_cast<LPARAM>(ThemeMode::Dark));
    if (s.overlay_style.theme == ThemeMode::Custom) {
        combo_add_value(th, L"custom colors from settings.json",
                        static_cast<LPARAM>(ThemeMode::Custom));
    }
    combo_select_value(th, static_cast<LPARAM>(s.overlay_style.theme));
    // Also on "Restore defaults", which is the other caller of load_controls and is entitled to
    // put the dialog back to following Windows in front of the user.
    refresh_dialog_theme(dlg, st);

    // The log-level list went to the settings file; the one switch is the log file
    // (settings.h, set_diagnostic_log).
    CheckDlgButton(dlg, kIdCrashRecovery, s.crash_recovery ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, kIdKeepLast, s.keep_last_submission ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, kIdDiagFile, s.diagnostics_file_enabled ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, kIdSaveRecordings, s.corpus.enabled ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, kIdSaveVideo, s.corpus.video ? BST_CHECKED : BST_UNCHECKED);
    HWND pictures = GetDlgItem(dlg, kIdSaveLips);
    SendMessageW(pictures, CB_RESETCONTENT, 0, 0);
    combo_add_value(pictures, L"Off", static_cast<LPARAM>(LipRecording::Off));
    combo_add_value(pictures, L"Lips only", static_cast<LPARAM>(LipRecording::Lips));
    combo_add_value(pictures, L"Lips and full face", static_cast<LPARAM>(LipRecording::LipsAndFace));
    combo_select_value(pictures, static_cast<LPARAM>(s.corpus.lips));
    fill_recording_limits(GetDlgItem(dlg, kIdRecordingLimit), s.corpus.max_bytes);
    show_storage_paths(dlg, s);
    CheckDlgButton(dlg, kIdStartup, s.start_with_windows ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, kIdUpdateCheck, s.check_for_updates ? BST_CHECKED : BST_UNCHECKED);

    HWND lips_camera = GetDlgItem(dlg, kIdLipsCamera);
    SendMessageW(lips_camera, CB_RESETCONTENT, 0, 0);
    if (st.cameras.empty()) combo_add_value(lips_camera, L"No webcam found", -1);
    // The one chosen before is not connected: say so, rather than open another by itself.
    LPARAM chosen = s.lips.camera_id.empty() ? 0 : -1;
    for (size_t i = 0; i < st.cameras.size(); ++i) {
        if (st.cameras[i].id == s.lips.camera_id) chosen = static_cast<LPARAM>(i);
    }
    if (chosen < 0 && !st.cameras.empty()) combo_add_value(lips_camera, L"Selected camera unavailable", -1);
    for (size_t i = 0; i < st.cameras.size(); ++i) {
        combo_add_value(lips_camera, st.cameras[i].name.c_str(), static_cast<LPARAM>(i));
    }
    combo_select_value(lips_camera, chosen);
    refresh_recordings(dlg, st);
    CheckDlgButton(dlg, kIdLipsPersonal, s.lips.use_personal ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dlg, kIdLipsKeep, s.lips.keep_loaded ? BST_CHECKED : BST_UNCHECKED);
    refresh_lips_ui(dlg, st);

    // The marker.
    SetWindowTextW(GetDlgItem(dlg, kIdAffixPrefix), wide(s.affix.prefix).c_str());
    SetWindowTextW(GetDlgItem(dlg, kIdAffixSuffix), wide(s.affix.suffix).c_str());
}

// Read every control back. Returns false with the offending control focused and a message box
// already shown; the dialog then stays open.
bool read_controls(HWND dlg, DialogState& st, Settings& out) {
    // Start from the working copy to preserve settings without controls, including
    // typing speed, clipboard restore delay, preview font and custom colours.
    Settings s = st.settings;

    // Snapshot export can include an unfinished configuration. OK checks readiness first.
    {
        std::wstring url = get_text(GetDlgItem(dlg, kIdServerUrl));
        while (!url.empty() && (url.front() == L' ' || url.front() == L'	')) url.erase(0, 1);
        while (!url.empty() && (url.back() == L' ' || url.back() == L'	')) url.pop_back();
        const ServerMode mode = mode_of(dlg);
        if (!url.empty() && mode != ServerMode::ThisPc) {
            // Which parser applies is the mode's whole job. In Local mode `parse_server_url`
            // would accept `http://` as a WebSocket synonym and the dialog would cheerfully
            // save an address the client then tries to upgrade.
            std::string why;
            if (mode == ServerMode::Local) {
                why = validate_speech_service_url(narrow(url));
            } else if (const Result<ParsedServerUrl> u = parse_server_url(url); !u) {
                why = u.status().message();
            }
            if (!why.empty()) {
                MessageBoxW(dlg,
                            ((mode == ServerMode::Local ? L"Speech service: " : L"Server address: ") +
                             wide(why))
                                .c_str(),
                            L"kvit-dictate settings", MB_OK | MB_ICONWARNING);
                SetFocus(GetDlgItem(dlg, kIdServerUrl));
                return false;
            }
        }
        const std::string api_key = trimmed_api_key(dlg);
        if (const std::string why = validate_api_key(api_key, mode == ServerMode::ThisPc ? std::string() : narrow(url)); !why.empty()) {
            MessageBoxW(dlg, (L"API key: " + wide(why)).c_str(), L"kvit-dictate settings",
                        MB_OK | MB_ICONWARNING);
            SetFocus(GetDlgItem(dlg, kIdServerApiKey));
            return false;
        }
        s.server.mode = mode;
        s.server.url = narrow(url);
        s.server.model = narrow(get_text(GetDlgItem(dlg, kIdServerModel)));
        s.server.api_key = api_key;
        // The hidden service control retains its value while On this PC is selected.
        s.server.live_preview = live_preview_selected(dlg);
    }

    const int hk_sel = static_cast<int>(SendMessageW(GetDlgItem(dlg, kIdHotkey), CB_GETCURSEL, 0, 0));
    const std::vector<std::pair<std::string, HotkeySpec>> presets = hotkey_presets();
    if (hk_sel >= 0 && static_cast<size_t>(hk_sel) < presets.size()) {
        s.hotkey = presets[static_cast<size_t>(hk_sel)].second;
    }  // else: the hand-set binding at the end of the list — leave s.hotkey as it was
    // After the preset assignment, which overwrites the whole spec: the presets are keys, and
    // the mode is the checkbox's to decide whichever branch above ran.
    s.hotkey.push_to_talk = IsDlgButtonChecked(dlg, kIdPushToTalk) == BST_CHECKED;
    s.lips.hotkey = lips_hotkey_shown(dlg, st);
    // Only once lip reading can be used. Before that nobody has chosen this key, and normalise()
    // moves it out of the way.
    if (s.lips.hotkey.vk != 0 && s.lips.hotkey.same_keys(s.hotkey) &&
        lips::installed(lips::default_root())) {
        MessageBoxW(dlg, L"Voice and lip reading need different hotkeys.", L"kvit-dictate settings",
                    MB_OK | MB_ICONWARNING);
        SetFocus(GetDlgItem(dlg, kIdLipsHotkey));
        return false;
    }

    if (const LPARAM ms = selected_duration(GetDlgItem(dlg, kIdEndpointMs)); ms != kNeverItem) {
        s.session.endpoint_silence_ms = static_cast<uint32_t>(ms);
    }
    if (const LPARAM ms = selected_duration(GetDlgItem(dlg, kIdLipsPauseMs)); ms != kNeverItem) {
        s.lips.pause_ms = static_cast<uint32_t>(ms);
    }
    {
        const LPARAM ms = selected_duration(GetDlgItem(dlg, kIdSessionMs));
        s.session.session_silence_never = ms == kNeverItem;
        if (ms != kNeverItem) s.session.session_silence_ms = static_cast<uint32_t>(ms);
    }

    s.editing.mouse = IsDlgButtonChecked(dlg, kIdEditingMouse) == BST_CHECKED;
    s.editing.on_foreign_key =
        SendMessageW(GetDlgItem(dlg, kIdEditingForeign), CB_GETCURSEL, 0, 0) == 1
            ? ForeignKeyAction::EndSession
            : ForeignKeyAction::Ignore;

    // Per-app edits are already in the working copy.
    s.inject.method = selected_method(dlg);
    s.paste_ctrl_shift_v_default = IsDlgButtonChecked(dlg, kIdPasteChord) == BST_CHECKED;

    s.audio_device_id = selected_microphone(dlg, st);

    s.overlay_hide_from_capture = IsDlgButtonChecked(dlg, kIdHideFromCapture) == BST_CHECKED;
    s.overlay_style.theme = static_cast<ThemeMode>(
        combo_selected_value(GetDlgItem(dlg, kIdTheme), static_cast<LPARAM>(s.overlay_style.theme)));

    s.crash_recovery = IsDlgButtonChecked(dlg, kIdCrashRecovery) == BST_CHECKED;
    s.keep_last_submission = IsDlgButtonChecked(dlg, kIdKeepLast) == BST_CHECKED;
    set_diagnostic_log(s, IsDlgButtonChecked(dlg, kIdDiagFile) == BST_CHECKED);
    s.corpus.enabled = IsDlgButtonChecked(dlg, kIdSaveRecordings) == BST_CHECKED;
    s.corpus.lips = selected_lip_recording(dlg);
    s.corpus.max_bytes = selected_recording_limit(dlg, st);
    s.corpus.video = IsDlgButtonChecked(dlg, kIdSaveVideo) == BST_CHECKED;
    // "" stands for a camera that is unplugged. The choice comes back with it.
    if (std::string id = lips_camera_shown(dlg, st); !id.empty()) s.lips.camera_id = std::move(id);
    s.lips.use_personal = IsDlgButtonChecked(dlg, kIdLipsPersonal) == BST_CHECKED;
    s.lips.keep_loaded = IsDlgButtonChecked(dlg, kIdLipsKeep) == BST_CHECKED;
    s.start_with_windows = IsDlgButtonChecked(dlg, kIdStartup) == BST_CHECKED;
    s.check_for_updates = IsDlgButtonChecked(dlg, kIdUpdateCheck) == BST_CHECKED;

    // Keep the vocabulary when switching to local recognition.
    set_vocabulary(s, terms_from_text(get_text(GetDlgItem(dlg, kIdContextTerms))));

    // Taken verbatim, leading and trailing spaces included: "[dictated: " ends in one on
    // purpose, and trimming it would run the marker into the first word.
    s.affix.prefix = narrow(get_text(GetDlgItem(dlg, kIdAffixPrefix)));
    s.affix.suffix = narrow(get_text(GetDlgItem(dlg, kIdAffixSuffix)));

    s.normalise();
    Status valid = s.validate();
    if (!valid.is_ok()) {
        MessageBoxW(dlg, wide(valid.message()).c_str(), L"kvit-dictate settings",
                    MB_OK | MB_ICONWARNING);
        return false;
    }

    out = std::move(s);
    return true;
}

// ─── Save settings… / Restore settings… ─────────────────────────────────────────────────────
//
// A saved copy is an ordinary settings.json, written by the same serialiser and read back by the
// same strict parser as the real one, so there is no second format to drift out of step. It is
// taken from the *controls*, not from the file on disk: what is saved is what the user is looking
// at, unapplied edits included. Restoring fills the controls and nothing else: OK applies it and
// Cancel still means Cancel, exactly as with "Restore defaults".
//
// The API key travels as the DPAPI blob settings.json itself holds, so a saved copy brings its
// key back for this Windows user on this machine and for nobody else (ServerSettings::api_key).

// %LOCALAPPDATA%\kvit-dictate\saved, beside the live file. Only a starting folder: the file
// dialog goes wherever the user takes it.
std::filesystem::path snapshot_directory() {
    const std::filesystem::path live = default_settings_path();
    return live.empty() ? std::filesystem::path{} : live.parent_path() / L"saved";
}

// Said in the title bar, because it is the one place visible from both pages — a restore, made
// from the Advanced page, fills in the first page too, where nothing would otherwise say so.
void set_dialog_note(HWND dlg, const std::wstring& note) {
    SetWindowTextW(dlg, (L"kvit-dictate settings — " + note).c_str());
}

void save_snapshot(HWND dlg, DialogState& st) {
    Settings s;
    if (!read_controls(dlg, st, s)) return;  // it has already said which field is wrong

    const std::filesystem::path dir = snapshot_directory();
    std::error_code ec;
    if (!dir.empty()) std::filesystem::create_directories(dir, ec);
    const std::wstring initial_dir = dir.wstring();

    wchar_t file[MAX_PATH * 2] = {};
    const std::wstring suggested = wide(suggested_settings_file_name(s));
    suggested.copy(file, (std::min)(suggested.size(), std::size(file) - 1));

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = dlg;
    ofn.lpstrFilter = L"Settings (*.json)\0*.json\0All files (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = static_cast<DWORD>(std::size(file));
    ofn.lpstrInitialDir = initial_dir.empty() ? nullptr : initial_dir.c_str();
    ofn.lpstrDefExt = L"json";
    ofn.lpstrTitle = L"Save settings";
    ofn.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&ofn)) return;  // cancelled

    const std::filesystem::path path(file);
    if (const Status w = save_settings(s, path); !w.ok()) {
        MessageBoxW(dlg, (L"The settings could not be saved.\r\n\r\n" + wide(w.message())).c_str(),
                    L"kvit-dictate settings", MB_OK | MB_ICONWARNING);
        return;
    }
    set_dialog_note(dlg, L"saved as " + path.filename().wstring());
}

void restore_snapshot(HWND dlg, DialogState& st) {
    const std::filesystem::path dir = snapshot_directory();
    const std::wstring initial_dir = dir.wstring();

    wchar_t file[MAX_PATH * 2] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = dlg;
    ofn.lpstrFilter = L"Settings (*.json)\0*.json\0All files (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = static_cast<DWORD>(std::size(file));
    ofn.lpstrInitialDir = initial_dir.empty() ? nullptr : initial_dir.c_str();
    ofn.lpstrTitle = L"Restore settings";
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;  // cancelled

    const std::filesystem::path path(file);
    Result<Settings> loaded = load_settings(path);
    if (!loaded) {
        // The strict parser's own message, which names the field — the same one a broken
        // settings.json gets at startup. Nothing in the dialog has changed.
        MessageBoxW(dlg,
                    (L"That file could not be used, so nothing was changed.\r\n\r\n" +
                     wide(loaded.status().message()))
                        .c_str(),
                    L"kvit-dictate settings", MB_OK | MB_ICONWARNING);
        return;
    }
    Settings s = std::move(*loaded);
    // Kept from the running configuration, for "Restore defaults"'s reason: which models.json
    // entry exists is a fact about this installation, not a preference a file can carry.
    s.model_id = st.settings.model_id;
    s.normalise();
    // parse_settings drops a key it cannot decrypt rather than refusing the file (it logs that),
    // and here the user is looking: say so, or the first sign is a refused key at Test.
    const Result<std::string> text = read_file(path, kSettingsMaxBytes);
    if (s.server.api_key.empty() && text &&
        text->find("\"api_key_dpapi\"") != std::string::npos) {
        MessageBoxW(dlg,
                    L"This file's API key was saved by another Windows user or on another "
                    L"machine, so it cannot be read here. Everything else was restored; type the "
                    L"key again under \"A speech service\".",
                    L"kvit-dictate settings", MB_OK | MB_ICONINFORMATION);
    }
    st.settings = std::move(s);
    load_controls(dlg, st);
    set_dialog_note(dlg, L"restored from " + path.filename().wstring() +
                             L" — OK applies it, Cancel keeps what you had");
}

// ─── Construction ───────────────────────────────────────────────────────────────────────────

constexpr int kPageWidth = 700;   // logical px, two columns

// The *minimum* page height, and not the actual one.
//
// The content's real height is a function of `DialogState::line_h`, which is **measured** from the
// system message font at run time, so the window is sized from the tallest column on either page
// (`page_height`) and this only stops a sparse page from producing a stubby window. It used to be
// the height itself, a constant tuned against one machine's font, and a font a point taller — a
// different DPI, a different Windows language — pushed the bottom of a column into the button
// row, silently.
constexpr int kPageHeightMin = 300;
constexpr int kMargin = 12;
// The first heading's own gap (Cursor::section opens with 10) is taken out of the top margin, so
// the first heading sits a margin from the title bar and not a margin and a gap.
constexpr int kTop = kMargin - 10;
constexpr int kButtonRow = 26;

// Only Main and Advanced share a height.
int page_height(const DialogState& st, int page) {
    const int content = page == kPageMain || page == kPageAdvanced
                            ? std::max(st.content_h[kPageMain], st.content_h[kPageAdvanced])
                            : st.content_h[page];
    return std::max(content, kPageHeightMin);
}

int button_row_y(const DialogState& st, int page) {
    return px(st, kTop) + px(st, page_height(st, page)) + px(st, kMargin);
}

// The client area's height, in logical px: the page, a margin, the button row, a margin.
int client_height(const DialogState& st) {
    return kTop + page_height(st, st.page) + kMargin + kButtonRow + kMargin;
}

// Keep the window centred vertically as the page changes. If the smaller window was moved,
// keep the title bar and the bottom buttons in the work area when going back.
void fit_page_height(HWND dlg, const DialogState& st, int page) {
    const int delta = px(st, page_height(st, page)) - px(st, page_height(st, st.page));
    if (!delta) return;
    for (int id : {kIdOk, kIdCancel}) {
        HWND button = GetDlgItem(dlg, id);
        RECT r{};
        GetWindowRect(button, &r);
        MapWindowPoints(nullptr, dlg, reinterpret_cast<POINT*>(&r), 2);
        SetWindowPos(button, nullptr, r.left, button_row_y(st, page), 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (!IsWindowVisible(dlg)) return;  // the initial size and position are set after WM_CREATE
    RECT r{};
    GetWindowRect(dlg, &r);
    const LONG height = r.bottom - r.top + delta;
    LONG y = r.top - delta / 2;
    MONITORINFO monitor{sizeof(monitor)};
    if (GetMonitorInfoW(MonitorFromWindow(dlg, MONITOR_DEFAULTTONEAREST), &monitor)) {
        y = std::max(monitor.rcWork.top, std::min(y, monitor.rcWork.bottom - height));
    }
    SetWindowPos(dlg, nullptr, r.left, y, r.right - r.left, height, SWP_NOZORDER | SWP_NOACTIVATE);
}

// A push button in the row along the bottom that belongs to one page, so that show_page() shows
// and hides it with that page's controls.
HWND add_page_button(HWND dlg, HINSTANCE inst, DialogState& st, int page, const wchar_t* text,
                     int id, int x, int y, int w) {
    HWND h = CreateWindowExW(0, L"BUTTON", text,
                             WS_CHILD | WS_CLIPSIBLINGS | WS_TABSTOP | BS_PUSHBUTTON, x, y, w,
                             px(st, kButtonRow), dlg,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), inst, nullptr);
    if (h) {
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
        st.page_controls[page].push_back(h);
    }
    return h;
}

void build_controls(HWND dlg, DialogState& st) {
    HINSTANCE inst = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(dlg, GWLP_HINSTANCE));

    const int col_w = px(st, (kPageWidth - kMargin * 2) / 2);
    const int col1_x = px(st, kMargin);
    const int col2_x = col1_x + col_w + px(st, kMargin * 2);
    const int top = px(st, kTop);
    // How far the fields that belong to one of the two speech radios sit in from it.
    constexpr int kUnderRadio = 20;

    // ── The Settings page ───────────────────────────────────────────────────────────────────
    //
    // The speech choice switches between first-use instructions for the local
    // model and the service address, model, API key and preview timing.
    {
        Cursor c{dlg, inst, &st, kPageMain, col1_x, top, top, col_w};
        c.section(L"Speech recognition");
        c.radio(L"On this PC (recommended)", kIdServerModeThisPc, true);
        c.indent(kUnderRadio);
        c.add(L"BUTTON", L"Download speech model", WS_TABSTOP | BS_PUSHBUTTON, 26,
              kIdModelDownload);
        c.gap(4);
        c.note(L"Nemotron Speech Streaming 0.6B (English only)");
        c.indent(-kUnderRadio);

        // No WS_GROUP on anything between the two radios, so Windows still treats them as one
        // group; the click handler unchecks the other one by hand as well, so the pair cannot
        // end up both ticked whatever the grouping does.
        c.radio(L"A speech service (OpenAI-compatible)", kIdServerModeLocal, false);
        c.indent(kUnderRadio);
        auto& controls = st.page_controls[kPageMain];
        const auto first = controls.size();
        Cursor guide = c;
        guide.indent(-kUnderRadio);
        set_cue(c.label_edit(L"Address", kIdServerUrl), L"https://api.example.org");
        // Masked, and stored encrypted (ServerSettings::api_key). Beside the model because the
        // two are what a hosted service asks for and a LAN box does not; the model is needed
        // for OpenRouter.
        set_cue(c.label_edit(L"API key (optional)", kIdServerApiKey, ES_PASSWORD),
                L"only if the service asks for one");
        set_cue(c.label_edit(L"Model (optional)", kIdServerModel),
                L"Qwen/Qwen3-ASR-1.7B");
        c.label_combo(L"Update preview", kIdServerLivePreview);
        c.indent(-kUnderRadio);

        st.service_controls.assign(controls.begin() + first, controls.end());
        const auto local_first = controls.size();
        guide.section(L"Your first dictation");
        guide.add(L"STATIC", L"", SS_NOPREFIX, st.line_h * 8, kIdLocalGuide);
        guide.note(L"To change settings later, open Kvit Dictate again or right-click its icon near the clock.");
        st.local_controls.assign(controls.begin() + local_first, controls.end());
        c.below(guide);

        // For whichever radio is chosen, so it is under both. WS_GROUP closes the radios' group.
        c.add(L"BUTTON", L"Test", WS_TABSTOP | WS_GROUP | BS_PUSHBUTTON, 26, kIdServerTest);
        c.gap(4);
        // Most results fit in two lines. Longer errors are scrollable and can be copied.
        c.add(L"EDIT", L"", WS_DISABLED | WS_TABSTOP | ES_MULTILINE | ES_READONLY | WS_VSCROLL,
              st.line_h * 2 + 4, kIdServerStatus);

        // In this column to keep the two about equally long: the longer one sets the window's height.
        c.section(L"General");
        c.check(L"Start with Windows", kIdStartup);
        c.gap(10);
        c.check_and_button(L"Automatically check for updates", kIdUpdateCheck,
                           L"Check now", kIdUpdateNow);
        c.gap(4);
        c.note((L"Installed version " + wide(update::running_version())).c_str());
        c.gap(14);
        c.label_combo(L"Color scheme", kIdTheme);
    }
    int vocabulary_top = 0;
    {
        Cursor c{dlg, inst, &st, kPageMain, col2_x, top, top, col_w};
        c.section(L"Dictation");
        c.label_combo(L"Hotkey for voice", kIdHotkey);
        c.label_combo(L"Hotkey for lip reading", kIdLipsHotkey);
        c.check(L"Hold to talk", kIdPushToTalk);
        c.gap(5);
        c.label_combo(L"Stop listening after this much silence", kIdSessionMs);

        c.section(L"Microphone");
        c.combo(kIdAudioDevice);
        Cursor button = c;
        button.w = (c.w - px(st, 6)) / 2;
        button.add(L"BUTTON", L"Check microphone", WS_TABSTOP | BS_PUSHBUTTON, 24, kIdMicCheck);
        button.x = c.x + c.w - button.w;
        button.y = c.y;
        button.add(L"BUTTON", L"Windows permissions", WS_TABSTOP | BS_PUSHBUTTON, 24, kIdMicrophonePrivacy);
        c.y = button.y;
        c.gap(6);
        c.add(PROGRESS_CLASSW, L"Microphone input level", PBS_SMOOTH, 10, kIdMicMeter);
        c.gap(3);
        c.add(L"STATIC", L"", SS_LEFTNOWORDWRAP, st.line_h, kIdMicStatus);
        auto& controls = st.page_controls[kPageMain];
        const auto first = controls.size();
        Cursor privacy = c;
        c.section(L"Vocabulary hints");
        c.note(L"One name or term per line.");
        vocabulary_top = c.y;
        // Reserve at least four lines. Extend the box after measuring both pages.
        c.multiline(kIdContextTerms, st.line_h * 4 + 8);
        st.service_controls.insert(st.service_controls.end(), controls.begin() + first, controls.end());
        const auto local_first = controls.size();
        privacy.section(L"On this PC");
        privacy.note(L"After the download, dictation works offline. The English model does not use a custom vocabulary.");
        privacy.note(L"Choose Advanced settings to manage recordings and text recovery.");
        st.local_controls.insert(st.local_controls.end(), controls.begin() + local_first, controls.end());
        c.below(privacy);
    }

    // ── The Advanced page ───────────────────────────────────────────────────────────────────
    //
    // Voice and lip reading have separate recording controls but share the storage
    // folder selection and size limit.
    {
        Cursor c{dlg, inst, &st, kPageAdvanced, col1_x, top, top, col_w};
        c.section(L"Voice dictation");
        c.label_combo(L"A pause this long ends a sentence", kIdEndpointMs);

        c.section(L"Voice recordings");
        c.check(L"Save audio and text", kIdSaveRecordings);
        c.indent(kUnderRadio);
        c.check(L"Also save video from the lip reading camera", kIdSaveVideo);
        c.indent(-kUnderRadio);
        c.add(L"STATIC", L"", SS_NOPREFIX, st.line_h * 3, kIdVoiceSize);

        c.section(L"Lip reading recordings");
        c.combo(kIdSaveLips);
        c.add(L"STATIC", L"", SS_NOPREFIX, st.line_h * 2, kIdLipsSize);

        c.section(L"Recording limit");
        c.combo(kIdRecordingLimit);
        c.add(L"STATIC", L"", SS_NOPREFIX, st.line_h * 3, kIdLimitNote);

        c.section(L"Folder for logs and recordings");
        const auto folder_row = [&](const wchar_t* label, int path_id, int open_id) {
            c.label(label);
            Cursor path = c, open = c;
            open.w = px(st, 40);
            open.x = c.x + c.w - open.w;
            path.w -= open.w + px(st, 6);
            path.add(L"EDIT", L"", WS_TABSTOP | ES_READONLY | ES_AUTOHSCROLL, 22, path_id, WS_EX_CLIENTEDGE);
            open.add(L"BUTTON", L"Open", WS_TABSTOP | BS_PUSHBUTTON, 22, open_id);
            c.below(open);
            c.gap(Cursor::kUnderField);
        };
        folder_row(L"Logs", kIdLogsPath, kIdOpenLogs);
        folder_row(L"Recordings", kIdRecordingsPath, kIdOpenRecordings);
        Cursor choose = c, reset = c;
        choose.w = (c.w - px(st, 8)) / 2;
        reset.x += choose.w + px(st, 8);
        reset.w = c.x + c.w - reset.x;
        choose.add(L"BUTTON", L"Choose folder…", WS_TABSTOP | BS_PUSHBUTTON, 26, kIdChooseFolder);
        reset.add(L"BUTTON", L"Use default folder", WS_TABSTOP | BS_PUSHBUTTON, 26, kIdDefaultFolder);
        c.below(reset);
        c.gap(4);
        c.note(L"Existing files stay in their original folder.");
    }
    {
        Cursor c{dlg, inst, &st, kPageAdvanced, col2_x, top, top, col_w};
        c.section(L"Typing");
        c.label(L"How text gets sent by default");
        Cursor method = c, rules = c;
        rules.w = px(st, 190);
        rules.x = c.x + c.w - rules.w;
        method.w -= rules.w + px(st, 8);
        method.combo(kIdInjectMethod);
        rules.add(L"BUTTON", L"", WS_TABSTOP | BS_PUSHBUTTON, 24, kIdAppRules);
        c.below(method);
        c.check(L"Use Ctrl+Shift+V to paste in every app", kIdPasteChord);

        c.section(L"Wrap the dictated text");
        c.note(L"Useful when dictating to agents.");
        set_cue(c.label_edit(L"Before", kIdAffixPrefix), L"[dictated: ");
        set_cue(c.label_edit(L"After", kIdAffixSuffix), L"]");

        c.section(L"Preview pill");
        c.note(L"Press Enter to insert the text or Esc to discard it.");
        c.label_combo(L"Other keys (Ctrl+S, F5, Alt+Tab)", kIdEditingForeign);
        c.check(L"Let me click and scroll inside the pill", kIdEditingMouse);
        c.check(L"Hide from screen sharing and screenshots", kIdHideFromCapture);
        c.note(L"Turn this off if the pill disappears when you use a remote desktop or a USB display dock.");

        c.section(L"Text recovery");
        c.check(L"Save pending text in case the app closes", kIdCrashRecovery);
        c.check(L"Keep the last dictation for copying", kIdKeepLast);
        c.note(L"Both files contain plain text. Turning an option off deletes its file. "
               L"You can also clear both from the tray menu.");

        c.section(L"Diagnostics");
        c.check(L"Keep a diagnostic log for bug reports", kIdDiagFile);
        c.note(L"Review before sharing.");
    }

    // ── Rules for particular apps ───────────────────────────────────────────────────────────
    {
        Cursor c{dlg, inst, &st, kPageRules, col1_x, top, top, col_w};
        c.section(L"Rules for particular apps");
        c.add(L"LISTBOX", L"", WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT |
                                  LBS_OWNERDRAWFIXED | LBS_HASSTRINGS,
              8 * (st.line_h + 10) + 4, kIdRuleList, WS_EX_CLIENTEDGE);
        c.gap(8);
        c.add(L"BUTTON", L"Remove rule", WS_TABSTOP | BS_PUSHBUTTON, 26, kIdRemoveRule);
        c.gap(6);
        c.add(L"STATIC", L"", SS_NOPREFIX, st.line_h, kIdRuleDefault);
        c.gap(3);
        c.note(L"“Send another way” also saves rules here.");
    }
    {
        Cursor c{dlg, inst, &st, kPageRules, col2_x, top, top, col_w};
        c.section(L"Add an app");
        HWND picker = c.combo(kIdOpenApps);
        SendMessageW(picker, CB_SETDROPPEDWIDTH, px(st, 520), 0);
        c.label(L"Or enter the app filename (.exe)");
        Cursor file = c, browse = c, add = c;
        add.w = px(st, 56);
        add.x += c.w - add.w;
        browse.w = px(st, 78);
        browse.x = add.x - px(st, 6) - browse.w;
        file.w = browse.x - c.x - px(st, 6);
        set_cue(file.add(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, 23, kIdAppName,
                         WS_EX_CLIENTEDGE), L"example.exe");
        browse.add(L"BUTTON", L"Browse…", WS_TABSTOP | BS_PUSHBUTTON, 24, kIdBrowseApp);
        add.add(L"BUTTON", L"Add", WS_TABSTOP | BS_PUSHBUTTON, 24, kIdAddApp);
        c.below(add);
        c.gap(5);
        c.add(L"STATIC", L"", SS_NOPREFIX, st.line_h * 2, kIdAppHint);

        c.section(L"Selected app");
        // The list shortens long filenames. Allow scrolling and copying the full name here.
        c.add(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL | ES_READONLY, st.line_h + 2,
              kIdSelectedApp);
        c.gap(6);
        c.radio(L"Paste from the clipboard", kIdRulePaste, true);
        c.radio(L"Type using simulated keys", kIdRuleType, false);
        c.radio(L"Turn off dictation in this app", kIdRuleOff, false);
        c.gap(5);
        c.add(L"BUTTON", L"Use Ctrl+Shift+V to paste in this app",
              WS_GROUP | WS_TABSTOP | BS_AUTOCHECKBOX, 19, kIdRuleShift);
        c.gap(3);
        c.add(L"STATIC", L"", SS_NOPREFIX, st.line_h * 2, kIdShiftHint);
    }

    // ── The Lip reading page ────────────────────────────────────────────────────────────────
    {
        Cursor c{dlg, inst, &st, kPageLips, col1_x, top, top, col_w};
        c.section(L"Download");
        c.note(L"Lip reading needs a model and a program to run it.\r\n"
               L"Together they take up 1.5 GB once installed.");
        c.gap(2);
        c.add(L"BUTTON", L"", WS_TABSTOP | BS_PUSHBUTTON, 26, kIdLipsDownload);

        c.section(L"Webcam");
        c.combo(kIdLipsCamera);
        c.note(L"Voice recordings use this camera if you save video.");

        c.section(L"Dictating by lips");
        c.label_combo(L"A pause this long ends a sentence", kIdLipsPauseMs);
        c.note(L"Rest your lips to see the text in the preview. If Dictate splits a sentence "
               L"too soon, choose a longer pause.");
        c.gap(6);
        c.check(L"Keep the model loaded, so that it starts at once", kIdLipsKeep);
        c.note(L"That takes 2.2 GB of memory. Otherwise the first press waits about 6 seconds.");
    }
    {
        Cursor c{dlg, inst, &st, kPageLips, col2_x, top, top, col_w};
        c.section(L"Fine-tuning");
        c.check(L"Use fine-tuned model", kIdLipsPersonal);
        c.combo(kIdLipsModel);
        c.add(L"STATIC", L"", SS_NOPREFIX, st.line_h * 3, kIdLipsSession);
        c.gap(4);
        c.add(L"BUTTON", L"Fine-tune", WS_TABSTOP | BS_PUSHBUTTON, 26, kIdLipsTune);
        c.gap(6);
        c.add(L"BUTTON", L"Import fine-tuned model…",
              WS_TABSTOP | BS_PUSHBUTTON, 26, kIdLipsImport);
        c.gap(6);
        c.add(L"BUTTON", L"Export fine-tuned model…",
              WS_TABSTOP | BS_PUSHBUTTON, 26, kIdLipsExport);
        c.gap(6);
        c.add(L"BUTTON", L"Delete fine-tuning sessions…",
              WS_TABSTOP | BS_PUSHBUTTON, 26, kIdLipsForget);

        c.section(L"Recordings");
        c.note(L"Fine-tuning saves pictures of your face and mouth on this PC. "
               L"You can include them when you export. To save dictations too, use Advanced settings.");
    }

    // ── The button row ──────────────────────────────────────────────────────────────────────
    //
    // OK and Cancel on the right, on both pages. On the left, the way between the pages, and on
    // the Advanced page the three that load or keep a whole set of values.
    const int button_w = px(st, 96);
    const int button_h = px(st, kButtonRow);
    const int button_y = button_row_y(st, kPageMain);
    const int vocabulary_bottom = button_y - px(st, kMargin + Cursor::kUnderField);
    SetWindowPos(GetDlgItem(dlg, kIdContextTerms), nullptr, 0, 0, col_w,
                 vocabulary_bottom - vocabulary_top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    const int right = px(st, kMargin + kPageWidth);
    const int gap = px(st, 8);

    struct Fixed {
        const wchar_t* text;
        int id;
        DWORD style;
    };
    const Fixed fixed[] = {{L"OK", kIdOk, BS_DEFPUSHBUTTON}, {L"Cancel", kIdCancel, BS_PUSHBUTTON}};
    for (int i = 0; i < 2; ++i) {
        const int x = right - button_w * (i + 1) - gap * i;
        HWND h = CreateWindowExW(0, L"BUTTON", fixed[i].text,
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | fixed[i].style, x, button_y,
                                 button_w, button_h, dlg,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(fixed[i].id)), inst,
                                 nullptr);
        if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
    }

    const int left = px(st, kMargin);
    add_page_button(dlg, inst, st, kPageMain, L"Advanced settings \x203A", kIdAdvanced, left,
                    button_y, px(st, 150));

    add_page_button(dlg, inst, st, kPageMain, L"Lip reading \x203A", kIdLipsPage, left + px(st, 150) + gap,
                    button_y, px(st, 110));
    add_page_button(dlg, inst, st, kPageLips, L"\x2039 Back", kIdLipsBack, left,
                    button_row_y(st, kPageLips), px(st, 80));
    add_page_button(dlg, inst, st, kPageRules, L"\x2039 Back", kIdRulesBack, left,
                    button_row_y(st, kPageRules), px(st, 80));

    struct Left {
        const wchar_t* text;
        int id;
        int w;
    };
    const Left advanced[] = {{L"\x2039 Back", kIdBack, 80},
                             {L"Restore defaults", kIdDefaults, 124},
                             {L"Save settings\x2026", kIdSaveSnapshot, 112},
                             {L"Restore settings\x2026", kIdRestoreSnapshot, 124}};
    int x = left;
    for (const Left& b : advanced) {
        add_page_button(dlg, inst, st, kPageAdvanced, b.text, b.id, x, button_y, px(st, b.w));
        x += px(st, b.w) + gap;
    }
}

// Every page's controls occupy the same rectangle, so the pages are stacked overlapping
// siblings and only one is ever visible. That makes the *order* of the show/hide calls, and the
// repaint afterwards, load-bearing rather than incidental — see the two comments below. Both were
// wrong, and the symptom was a tab page that rendered completely blank while every one of its
// controls reported `IsWindowVisible() == true` and sat at the right coordinates.
void show_page(HWND dlg, DialogState& st, int page) {
    // Hide the other pages FIRST. Hiding a control invalidates the parent region underneath it,
    // and the parent's erase of that region paints over whatever is there — including controls
    // shown a moment earlier. Showing first and hiding second therefore wipes the page that was
    // just made visible, which is why returning to a page left it blank.
    for (int p = 0; p < kPageCount; ++p) {
        if (p == page) continue;
        for (HWND h : st.page_controls[p]) ShowWindow(h, SW_HIDE);
    }
    fit_page_height(dlg, st, page);
    for (HWND h : st.page_controls[page]) ShowWindow(h, SW_SHOW);
    st.page = page;
    show_speech_controls(dlg, st);

    // ShowWindow only marks a control for painting; the erase still pending from the hides above
    // can be coalesced on top of it. One explicit, synchronous redraw of the dialog with
    // RDW_ALLCHILDREN is what makes the switch deterministic instead of dependent on the order
    // Windows happens to merge the invalid regions in. RDW_UPDATENOW rather than RDW_ERASENOW so
    // the children repaint in this call rather than at the next idle.
    RedrawWindow(dlg, nullptr, nullptr,
                 RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

LRESULT CALLBACK dialog_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    DialogState* st = reinterpret_cast<DialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            break;
        }
        case WM_CREATE:
            if (st) {
                build_controls(hwnd, *st);
                load_controls(hwnd, *st);
                show_page(hwnd, *st, st->first_page);
                // If the local speech model is missing, focus the download button
                // and let Enter start the download when the main page opens.
                if (st->first_page == kPageMain && mode_of(hwnd) == ServerMode::ThisPc &&
                    IsWindowEnabled(GetDlgItem(hwnd, kIdModelDownload))) {
                    set_default_button(hwnd, *st, kIdModelDownload);
                    st->initial_focus_id = kIdModelDownload;
                }
            }
            return 0;

        case WM_TIMER:
            if (st && wp == kMicTimer) {
                update_mic_check(hwnd, *st);
                return 0;
            }
            break;
        case WM_ACTIVATE:
            if (st && LOWORD(wp) == WA_INACTIVE) stop_mic_check(hwnd, *st);
            break;
        case WM_SIZE:
            if (st && wp == SIZE_MINIMIZED) stop_mic_check(hwnd, *st);
            break;
        case kMsgProbeDone: {
            auto* text = reinterpret_cast<std::wstring*>(lp);
            if (st) {
                st->probe_running = false;
                EnableWindow(GetDlgItem(hwnd, kIdServerTest), TRUE);
                // A reply for a URL the user has since edited and re-tested is stale; showing it
                // would answer a question they have stopped asking.
                if (static_cast<uint32_t>(wp) == st->probe_generation && text != nullptr) {
                    SetWindowTextW(GetDlgItem(hwnd, kIdServerStatus), text->c_str());
                }
            }
            delete text;
            return 0;
        }

        case kMsgModelProgress:
            if (st) {
                show_download_progress(hwnd, kIdModelDownload, st->speech_download, static_cast<int>(wp),
                                       lp ? L"Checking speech model…" : nullptr, !lp);
            }
            return 0;

        case kMsgModelDone: {
            auto* text = reinterpret_cast<std::wstring*>(lp);
            if (st) {
                st->speech_download = {};
                EnableWindow(GetDlgItem(hwnd, kIdOk), TRUE);
                refresh_model_ui(hwnd, *st);
                // Someone who downloaded the model and has typed no address wants This PC; making
                // them find the radio as well would be one more step for nothing. An address in
                // the box is a choice already made, and is left alone.
                if (wp == 1 && mode_of(hwnd) != ServerMode::ThisPc &&
                    get_text(GetDlgItem(hwnd, kIdServerUrl)).empty()) {
                    CheckDlgButton(hwnd, kIdServerModeLocal, BST_UNCHECKED);
                    CheckDlgButton(hwnd, kIdServerModeThisPc, BST_CHECKED);
                    update_server_mode_ui(hwnd);
                }
                if (wp == 1 && mode_of(hwnd) == ServerMode::ThisPc) {
                    SetDlgItemTextW(hwnd, kIdServerStatus, L"Downloaded and verified. Choose OK to start dictating.");
                    set_default_button(hwnd, *st, kIdOk);
                    if (st->page == kPageMain) SetFocus(GetDlgItem(hwnd, kIdOk));
                } else if (wp == 0 && text) {
                    SetDlgItemTextW(hwnd, kIdServerStatus, text->c_str());
                    if (mode_of(hwnd) == ServerMode::ThisPc)
                        set_default_button(hwnd, *st, kIdModelDownload);
                }
            }
            delete text;
            return 0;
        }

        case kMsgLipsProgress:
            if (st) {
                const auto step = static_cast<lips::Step>(wp);
                const wchar_t* phase = step == lips::Step::Checking ? L"Checking installation…"
                                       : step == lips::Step::Unpacking ? L"Unpacking…" : nullptr;
                show_download_progress(hwnd, kIdLipsDownload, st->lips_download, static_cast<int>(lp), phase);
            }
            return 0;

        case kMsgLipsCopied: {
            const std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lp));
            if (st) {
                const bool exported = st->lips_task == LipsTask::Export;
                st->lips_task = LipsTask::Idle;
                if (wp != 0 && !exported) CheckDlgButton(hwnd, kIdLipsPersonal, BST_CHECKED);
                refresh_lips_ui(hwnd, *st);
                if (wp == 0) {
                    MessageBoxW(hwnd, text->c_str(), L"Kvit Dictate", MB_OK | MB_ICONWARNING);
                } else if (exported) {
                    MessageBoxW(hwnd, text->c_str(), L"Kvit Dictate", MB_OK | MB_ICONINFORMATION);
                }
            }
            return 0;
        }

        case kMsgLipsDone: {
            const std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lp));
            if (st) {
                st->lips_task = LipsTask::Idle;
                st->lips_download = {};
                refresh_lips_ui(hwnd, *st);
                if (!text->empty()) MessageBoxW(hwnd, text->c_str(), L"Kvit Dictate", MB_OK | MB_ICONWARNING);
            }
            return 0;
        }

        case WM_COMMAND: {
            if (!st) break;
            const int id = LOWORD(wp);
            const int code = HIWORD(wp);
            switch (id) {
                case kIdOk: {
                    stop_mic_check(hwnd, *st);
                    // Lip reading alone is a complete setup, so then voice may stay without a model.
                    const bool lips_ready = lips::installed(lips::default_root()) &&
                                            !lips_camera_shown(hwnd, *st).empty();
                    if (mode_of(hwnd) == ServerMode::ThisPc &&
                        (st->speech_download.cancel || (!nemotron_model_present() && !lips_ready))) {
                        show_page(hwnd, *st, kPageMain);
                        if (!st->speech_download.cancel) {
                            refresh_model_ui(hwnd, *st);
                            SetDlgItemTextW(hwnd, kIdServerStatus,
                                L"Download the English speech model first, choose a speech service "
                                L"or select Cancel to finish later.");
                            set_default_button(hwnd, *st, kIdModelDownload);
                            SetFocus(GetDlgItem(hwnd, kIdModelDownload));
                        }
                        return 0;
                    }
                    if (mode_of(hwnd) == ServerMode::Local &&
                        get_text(GetDlgItem(hwnd, kIdServerUrl)).find_first_not_of(L" \t") == std::wstring::npos) {
                        show_page(hwnd, *st, kPageMain);
                        SetDlgItemTextW(hwnd, kIdServerStatus, L"Enter a speech service address or choose On this PC.");
                        SetFocus(GetDlgItem(hwnd, kIdServerUrl));
                        return 0;
                    }
                    Settings updated;
                    if (read_controls(hwnd, *st, updated)) {
                        st->settings = std::move(updated);
                        st->accepted = true;
                        st->running = false;
                        DestroyWindow(hwnd);
                    }
                    return 0;
                }
                case kIdCancel:
                    st->accepted = false;
                    st->running = false;
                    DestroyWindow(hwnd);
                    return 0;
                case kIdDefaults: {
                    // Defaults include the privacy defaults; that is the point of the button.
                    Settings fresh;
                    fresh.model_id = st->settings.model_id;  // not a preference — a manifest fact
                    // Nor is the server address. "Restore defaults" is about behaviour; a user
                    // who lost the address of their own server to it would have to go and find
                    // it again, which is not what they asked for.
                    fresh.server = st->settings.server;
                    fresh.normalise();
                    st->settings = std::move(fresh);
                    load_controls(hwnd, *st);
                    return 0;
                }
                case kIdSaveSnapshot:
                    save_snapshot(hwnd, *st);
                    return 0;
                case kIdRestoreSnapshot:
                    restore_snapshot(hwnd, *st);
                    return 0;
                case kIdAdvanced:
                    stop_mic_check(hwnd, *st);
                    show_page(hwnd, *st, kPageAdvanced);
                    // The button that had the focus is hidden now; the one that goes back is
                    // where it lands, in the same corner.
                    SetFocus(GetDlgItem(hwnd, kIdBack));
                    return 0;
                case kIdAppRules:
                    SetDlgItemTextW(hwnd, kIdRuleDefault,
                        selected_method(hwnd) == InjectMethod::Clipboard
                            ? L"Without a rule, Dictate pastes text."
                            : L"Without a rule, Dictate types text.");
                    show_selected_rule(hwnd, *st);
                    show_page(hwnd, *st, kPageRules);
                    SetFocus(GetDlgItem(hwnd, st->settings.app_policies.empty() ? kIdAppName
                                                                                : kIdRuleList));
                    return 0;
                case kIdRulesBack:
                    show_page(hwnd, *st, kPageAdvanced);
                    SetFocus(GetDlgItem(hwnd, kIdAppRules));
                    return 0;
                case kIdRuleList:
                    if (code == LBN_SELCHANGE) show_selected_rule(hwnd, *st);
                    return 0;
                case kIdAppName:
                    if (code == EN_CHANGE) update_app_hint(hwnd);
                    return 0;
                case kIdOpenApps:
                    open_app_picker(hwnd, *st, code);
                    return 0;
                case kIdBrowseApp:
                    browse_for_app(hwnd);
                    return 0;
                case kIdAddApp:
                    add_app_rule(hwnd, *st, app_filename(hwnd));
                    return 0;
                case kIdRemoveRule:
                case kIdRulePaste:
                case kIdRuleType:
                case kIdRuleOff:
                case kIdRuleShift:
                    if (code == BN_CLICKED) change_app_rule(hwnd, *st, id);
                    return 0;
                case kIdSaveRecordings:
                case kIdSaveVideo:
                case kIdSaveLips:
                case kIdRecordingLimit:
                    if (code == BN_CLICKED || code == CBN_SELCHANGE) refresh_recordings(hwnd, *st);
                    return 0;
                case kIdOpenLogs:
                    open_storage_folder(hwnd, st->settings.log_directory());
                    return 0;
                case kIdOpenRecordings:
                    open_storage_folder(hwnd, st->settings.recordings_directory());
                    return 0;
                case kIdChooseFolder:
                case kIdDefaultFolder: {
                    std::filesystem::path folder;
                    if (id == kIdChooseFolder) {
                        const HRESULT hr = choose_storage_folder(hwnd, st->settings, folder);
                        if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return 0;
                        if (FAILED(hr)) {
                            MessageBoxW(hwnd, L"Could not select a folder. Please try again.",
                                        L"Kvit Dictate", MB_OK | MB_ICONWARNING);
                            return 0;
                        }
                    }
                    st->settings.set_storage_folder(folder);
                    show_storage_paths(hwnd, st->settings);
                    return 0;
                }
                case kIdLipsPage:
                    stop_mic_check(hwnd, *st);
                    show_page(hwnd, *st, kPageLips);
                    SetFocus(GetDlgItem(hwnd, kIdLipsBack));
                    return 0;
                case kIdLipsBack:
                    show_page(hwnd, *st, kPageMain);
                    SetFocus(GetDlgItem(hwnd, kIdLipsPage));
                    return 0;
                case kIdLipsDownload:
                    if (st->lips_task == LipsTask::Download) {
                        cancel_download(hwnd, kIdLipsDownload, st->lips_download);
                    } else if (st->lips_task == LipsTask::Idle) {
                        if (lips::installed(lips::default_root())) delete_lips_download(hwnd, *st);
                        else start_lips_download(hwnd, *st);
                    }
                    return 0;
                case kIdLipsCamera:
                    if (code == CBN_SELCHANGE) {
                        refresh_lips_ui(hwnd, *st);
                        refresh_recordings(hwnd, *st);
                    }
                    return 0;
                case kIdLipsPersonal:
                    if (code == BN_CLICKED) show_lips_selection(hwnd, *st);
                    return 0;
                case kIdLipsModel:
                    if (code == CBN_SELCHANGE) {
                        HWND combo = GetDlgItem(hwnd, id);
                        const LPARAM i = combo_selected_value(combo, kNewestSession);
                        auto& choice = st->settings.lips.personal_session;
                        if (i == kNewestSession) choice.clear();
                        else if (i >= 0 && static_cast<size_t>(i) < st->lips_sessions.size()) {
                            choice = narrow(st->lips_sessions[static_cast<size_t>(i)].folder.filename().wstring());
                        }
                        // Once a replacement is chosen, the warning is no longer a valid option.
                        const auto last = SendMessageW(combo, CB_GETCOUNT, 0, 0) - 1;
                        if (i != kMissingSession && last >= 0 &&
                            SendMessageW(combo, CB_GETITEMDATA, last, 0) == kMissingSession) {
                            SendMessageW(combo, CB_DELETESTRING, last, 0);
                        }
                        show_lips_selection(hwnd, *st);
                    }
                    return 0;
                case kIdLipsForget:
                    delete_lips_recordings(hwnd, *st);
                    return 0;
                case kIdLipsImport:
                    copy_lips_session(hwnd, *st, LipsTask::Import);
                    return 0;
                case kIdLipsExport:
                    copy_lips_session(hwnd, *st, LipsTask::Export);
                    return 0;
                case kIdLipsTune:
                    run_lips_session(hwnd, *st);
                    return 0;
                case kIdBack:
                    show_page(hwnd, *st, kPageMain);
                    SetFocus(GetDlgItem(hwnd, kIdAdvanced));
                    return 0;
                case kIdAudioDevice:
                    if (code == CBN_SELCHANGE) {
                        stop_mic_check(hwnd, *st);
                        SetDlgItemTextW(hwnd, kIdMicStatus, L"");
                    }
                    return 0;
                case kIdMicCheck:
                    if (code == BN_CLICKED) {
                        if (st->mic) stop_mic_check(hwnd, *st);
                        else start_mic_check(hwnd, *st);
                    }
                    return 0;
                case kIdMicrophonePrivacy:
                    stop_mic_check(hwnd, *st);
                    ShellExecuteW(hwnd, L"open", L"ms-settings:privacy-microphone", nullptr, nullptr, SW_SHOWNORMAL);
                    return 0;
                case kIdHotkey:
                case kIdPushToTalk:
                case kIdEditingMouse:
                    if (code == CBN_SELCHANGE || code == BN_CLICKED) refresh_guide(hwnd);
                    return 0;
                case kIdServerTest:
                    stop_mic_check(hwnd, *st);
                    start_server_test(hwnd, *st);
                    return 0;
                case kIdModelDownload:
                    if (st->speech_download.cancel) {
                        cancel_download(hwnd, kIdModelDownload, st->speech_download);
                    } else {
                        set_default_button(hwnd, *st, kIdOk);
                        start_model_download(hwnd, *st);
                    }
                    return 0;
                case kIdUpdateNow:
                    // To the owner, which owns the update flow (main.cpp). Posted: the flow
                    // starts a thread and returns, and this dialog stays as it is.
                    if (st->owner != nullptr) {
                        PostMessageW(st->owner, WM_COMMAND, kCommandCheckForUpdates, 0);
                    }
                    return 0;
                case kIdServerUrl:
                case kIdServerApiKey:
                case kIdServerModel:
                    if (code == EN_CHANGE) {
                        ++st->probe_generation;
                        SetDlgItemTextW(hwnd, kIdServerStatus, L"");
                        if (id == kIdServerUrl) {
                            // load_controls sets the key after setting the address.
                            if (GetWindowTextLengthW(GetDlgItem(hwnd, kIdServerApiKey)) > 0) {
                                SetDlgItemTextW(hwnd, kIdServerApiKey, L"");
                                SetDlgItemTextW(hwnd, kIdServerStatus, L"Address changed. Enter a key for the new service if required.");
                            } else {
                                const auto url = narrow(get_text(GetDlgItem(hwnd, kIdServerUrl)));
                                SetDlgItemTextW(hwnd, kIdServerStatus, wide(validate_speech_service_url(url)).c_str());
                            }
                        }
                    }
                    return 0;
                case kIdServerModeLocal:
                case kIdServerModeThisPc:
                    // The other radio is unchecked by hand: the download button and the fields
                    // between the two sit inside their group, and a pair that could both end up
                    // ticked is not worth trusting the grouping for.
                    CheckDlgButton(hwnd, id == kIdServerModeLocal ? kIdServerModeThisPc
                                                                   : kIdServerModeLocal,
                                   BST_UNCHECKED);
                    CheckDlgButton(hwnd, id, BST_CHECKED);
                    update_server_mode_ui(hwnd);
                    // A first run's Download stays the default only while This PC is chosen.
                    set_default_button(hwnd, *st,
                        id == kIdServerModeThisPc && !st->speech_download.cancel &&
                            IsWindowEnabled(GetDlgItem(hwnd, kIdModelDownload))
                            ? kIdModelDownload : kIdOk);
                    return 0;
                case kIdTheme:
                    if (code == CBN_SELCHANGE) refresh_dialog_theme(hwnd, *st);
                    return 0;
                default:
                    break;
            }
            break;
        }

        case DM_GETDEFID:
            // Which button Enter presses. Normally IsDialogMessageW finds this from the
            // BS_DEFPUSHBUTTON style — and in dark mode there is no such style on any of them,
            // because BS_OWNERDRAW replaced it. Answered here so the answer does not depend on
            // the colour scheme: Enter is the same button in both.
            if (st && st->page == kPageRules && GetFocus() == GetDlgItem(hwnd, kIdAppName)) {
                return MAKELRESULT(kIdAddApp, DC_HASDEFID);
            }
            return MAKELRESULT(st != nullptr ? st->default_id : kIdOk, DC_HASDEFID);

        case WM_MEASUREITEM:
            if (st && wp == kIdRuleList) {
                reinterpret_cast<MEASUREITEMSTRUCT*>(lp)->itemHeight = px(*st, st->line_h + 10);
                return TRUE;
            }
            break;

        case WM_DRAWITEM:
            if (st && wp == kIdRuleList) {
                draw_app_rule(*st, *reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
                return TRUE;
            }
            if (st && (st->dark || active_download(*st, static_cast<int>(wp)))) {
                draw_dialog_button(*st, reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
                return TRUE;
            }
            break;

        case WM_ERASEBKGND:
            // Light mode keeps the class background brush (COLOR_BTNFACE) and this message is
            // not ours. Dark mode has no system brush to name, so the face is painted here — and
            // it must be *this* message rather than WM_PAINT, because show_page() below relies
            // on the parent's erase to clear the region a hidden page's control vacated.
            if (st && st->dark && st->face_brush) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                FillRect(reinterpret_cast<HDC>(wp), &rc, st->face_brush);
                return 1;
            }
            break;

        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
            // Static text and check-box text over the dialog face; without this the labels get a
            // white block. TRANSPARENT keeps the face — painted above, or by the class brush —
            // showing through the glyphs' own background.
            if (GetDlgCtrlID(reinterpret_cast<HWND>(lp)) == kIdRule) {
                if (!st || !st->dark) {
                    return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_3DSHADOW));
                }
                SetDCBrushColor(reinterpret_cast<HDC>(wp), theme::dialog_palette(true).rule);
                return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
            }
            SetBkMode(reinterpret_cast<HDC>(wp), TRANSPARENT);
            if (st && (GetDlgCtrlID(reinterpret_cast<HWND>(lp)) == kIdNote ||
                       GetDlgCtrlID(reinterpret_cast<HWND>(lp)) == kIdRuleDefault ||
                       GetDlgCtrlID(reinterpret_cast<HWND>(lp)) == kIdAppHint ||
                       GetDlgCtrlID(reinterpret_cast<HWND>(lp)) == kIdShiftHint ||
                       GetDlgCtrlID(reinterpret_cast<HWND>(lp)) == kIdVoiceSize ||
                       GetDlgCtrlID(reinterpret_cast<HWND>(lp)) == kIdLipsSize ||
                       GetDlgCtrlID(reinterpret_cast<HWND>(lp)) == kIdLimitNote)) {
                SetTextColor(reinterpret_cast<HDC>(wp), theme::dialog_palette(st->dark).note);
            } else if (st && st->dark) {
                SetTextColor(reinterpret_cast<HDC>(wp), theme::dialog_palette(true).text);
            }
            if (st && st->dark && st->face_brush) return reinterpret_cast<LRESULT>(st->face_brush);
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
            // The inside of an edit, of a combo's own field, and of its dropped-down list. A
            // *disabled* edit is not this message — it comes through WM_CTLCOLORSTATIC above and
            // so takes the face colour, which is exactly right: the three greyed colour fields
            // should read as part of the dialog rather than as wells you can type into.
            if (st && st->dark && st->field_brush) {
                const theme::DialogPalette& p = theme::dialog_palette(true);
                SetTextColor(reinterpret_cast<HDC>(wp), p.field_text);
                SetBkColor(reinterpret_cast<HDC>(wp), p.field);
                return reinterpret_cast<LRESULT>(st->field_brush);
            }
            break;

        case WM_SETTINGCHANGE:
            // Windows switched scheme under an open dialog. Only meaningful while the combo says
            // "follow Windows", and refresh_dialog_theme is what decides that — it re-reads both
            // halves of the answer, so a dialog set to "always dark" stays dark.
            if (st && theme::is_color_scheme_change(static_cast<intptr_t>(lp))) {
                refresh_dialog_theme(hwnd, *st);
            }
            break;

        case WM_CLOSE:
            if (st) {
                st->accepted = false;
                st->running = false;
            }
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            if (st) {
                stop_mic_check(hwnd, *st);
                st->running = false;
                // A download nobody can see any more stops after the read it is in; what it
                // fetched is kept, and the next press carries on from there.
                if (st->speech_download.cancel) st->speech_download.cancel->store(true);
                if (st->lips_download.cancel) st->lips_download.cancel->store(true);
            }
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// The one open dialog, published for open_settings_dialog_window(). Not atomic and not
// guarded: the dialog is created, pumped and destroyed on one thread, and the accessor is
// documented as belonging to that thread too.
HWND g_open_dialog = nullptr;

}  // namespace

uintptr_t open_settings_dialog_window() noexcept {
    return reinterpret_cast<uintptr_t>(g_open_dialog);
}

bool show_settings_dialog(uintptr_t instance, uintptr_t owner, Settings& s,
                          const ModelManifest& manifest, bool lips_page) {
    HINSTANCE inst = reinterpret_cast<HINSTANCE>(instance);
    HWND owner_hwnd = reinterpret_cast<HWND>(owner);

    // The progress bar comes from comctl32 and its class is not registered until this is called.
    // Called here as well as in main.cpp because a tools/ binary may open the dialog without the
    // tray, and a missing control class presents as a blank space, not as an error.
    INITCOMMONCONTROLSEX icc{sizeof(INITCOMMONCONTROLSEX),
                             ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);

    // Before any of this dialog's windows exist: theme.h is explicit that a control created
    // before the process was opted in stays light. Called here as well as at startup for the
    // same reason as the line above — a tools/ binary may open this dialog without main.cpp.
    theme::init_app_dark_mode();

    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = dialog_proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = kDialogClass;
        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            KD_LOG_ERROR("settings dialog class registration failed, err=%lu", GetLastError());
            return false;
        }
        registered = true;
    }

    DialogState st;
    st.settings = s;
    st.owner = owner_hwnd;
    st.manifest = &manifest;
    if (lips_page) st.first_page = kPageLips;

    // The device list is a snapshot taken when the dialog opens. It does not follow a device
    // arriving while the dialog is up; that is a known limit of the no-data-binding approach and
    // is why the "Windows default microphone" entry is first and is the default.
    st.cameras = webcam::devices();
    if (Result<std::vector<audio::DeviceInfo>> devices = audio::enumerate_capture_devices()) {
        st.devices = std::move(*devices);
    } else {
        KD_LOG_WARN("settings: capture device enumeration failed (%s)",
                    devices.status().to_string().c_str());
    }

    // GetDpiForWindow is per-monitor: the dialog is laid out for the monitor the tray window is
    // on, which is where it will appear. The process is PER_MONITOR_AWARE_V2, so nothing scales
    // this for us.
    st.dpi = owner_hwnd ? static_cast<int>(GetDpiForWindow(owner_hwnd))
                        : static_cast<int>(GetDpiForSystem());
    if (st.dpi <= 0) st.dpi = 96;

    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    if (!SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0,
                                    static_cast<UINT>(st.dpi))) {
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    }
    st.font = CreateFontIndirectW(&ncm.lfMessageFont);

    // Measure one line of that font and convert back to logical px, which is the unit `Cursor`
    // lays out in. Falls back to the previous constant if the DC cannot be had, so a measurement
    // failure costs the old clipping rather than a zero-height note.
    if (HDC dc = GetDC(nullptr)) {
        HGDIOBJ previous = SelectObject(dc, st.font);
        TEXTMETRICW tm{};
        if (GetTextMetricsW(dc, &tm)) {
            const int device_line = static_cast<int>(tm.tmHeight + tm.tmExternalLeading);
            const int logical_line = MulDiv(device_line, 96, st.dpi);
            if (logical_line > 0) st.line_h = logical_line;
        }
        SelectObject(dc, previous);
        ReleaseDC(nullptr, dc);
    }

    RECT client{0, 0, px(st, kMargin * 2 + kPageWidth), px(st, client_height(st))};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    AdjustWindowRectExForDpi(&client, style, FALSE, 0, static_cast<UINT>(st.dpi));

    HWND dlg = CreateWindowExW(WS_EX_CONTROLPARENT | WS_EX_DLGMODALFRAME, kDialogClass,
                               L"kvit-dictate settings", style, CW_USEDEFAULT, CW_USEDEFAULT,
                               client.right - client.left, client.bottom - client.top, owner_hwnd,
                               nullptr, inst, &st);
    if (!dlg) {
        KD_LOG_ERROR("settings dialog creation failed, err=%lu", GetLastError());
        if (st.font) DeleteObject(st.font);
        return false;
    }

    // ── Grow to what the content turned out to need ──────────────────────────────────────────
    //
    // The window has to exist before its controls can be parented to it, and the controls are
    // what reveal how tall the tallest column is — so the height above is a first guess from the
    // minimum and this is the correction. WM_CREATE has already run `build_controls`, which
    // filled `st.content_h` and placed the buttons from the same number, so only the frame is
    // out of date by the time we get here.
    {
        RECT grown{0, 0, px(st, kMargin * 2 + kPageWidth), px(st, client_height(st))};
        AdjustWindowRectExForDpi(&grown, style, FALSE, 0, static_cast<UINT>(st.dpi));
        SetWindowPos(dlg, nullptr, 0, 0, grown.right - grown.left, grown.bottom - grown.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        KD_LOG_DEBUG("settings dialog sized to %d logical px of page (line_h=%d)",
                     page_height(st, st.page), st.line_h);

        // A page taller than the screen is a content problem, not a layout one, and clipping it
        // silently is the failure this whole mechanism replaces. Say so; the window is still
        // usable because it can be moved.
        RECT work{};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0) &&
            (grown.bottom - grown.top) > (work.bottom - work.top)) {
            KD_LOG_WARN(
                "the settings dialog needs %d px and the work area is %d px tall; a page has more "
                "content than fits and some of it will be off screen",
                grown.bottom - grown.top, work.bottom - work.top);
        }
    }

    g_open_dialog = dlg;

    // ── Centre it ────────────────────────────────────────────────────────────────────────────
    //
    // CW_USEDEFAULT above lets Windows place the window, and Windows cascades from the *owner* —
    // which here is a message-only window with no position at all, so every launch landed in the
    // top-left corner of the primary monitor.
    //
    // The monitor under the pointer, not the primary one and not the owner's: the tray menu the
    // user just clicked is where the pointer is, and on a multi-monitor desktop that is the
    // screen they are looking at. Clamped to the work area rather than centred blindly, so a
    // dialog taller than the screen starts at the top with its first heading reachable instead
    // of hanging equally off both ends.
    {
        RECT frame{};
        POINT cursor{};
        if (GetWindowRect(dlg, &frame) && GetCursorPos(&cursor)) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &mi)) {
                const int w = frame.right - frame.left;
                const int h = frame.bottom - frame.top;
                int x = mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - w) / 2;
                int y = mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - h) / 2;
                if (x < mi.rcWork.left) x = mi.rcWork.left;
                if (y < mi.rcWork.top) y = mi.rcWork.top;
                SetWindowPos(dlg, nullptr, x, y, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
    }

    // Modal by hand rather than DialogBoxParam, because there is no dialog template: disable the
    // owner, pump until the dialog is destroyed, then re-enable. Re-enabling BEFORE the window is
    // destroyed is what stops Windows activating another application's window in between.
    const BOOL owner_was_enabled = owner_hwnd ? IsWindowEnabled(owner_hwnd) : FALSE;
    if (owner_hwnd && owner_was_enabled) EnableWindow(owner_hwnd, FALSE);

    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);
    // After it is on screen: focus given to a child of a hidden window does not stay given.
    if (st.initial_focus_id != 0) SetFocus(GetDlgItem(dlg, st.initial_focus_id));

    MSG msg;
    while (st.running) {
        const BOOL got = GetMessageW(&msg, nullptr, 0, 0);
        if (got == 0) {
            // WM_QUIT arrived while the dialog was up (session end, or the tray's Quit). Put it
            // back so the owner's loop sees it, and treat the dialog as cancelled.
            PostQuitMessage(static_cast<int>(msg.wParam));
            st.accepted = false;
            break;
        }
        if (got == -1) break;
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    g_open_dialog = nullptr;
    if (owner_hwnd && owner_was_enabled) EnableWindow(owner_hwnd, TRUE);
    if (IsWindow(dlg)) DestroyWindow(dlg);
    if (owner_hwnd) SetActiveWindow(owner_hwnd);
    if (st.font) DeleteObject(st.font);
    // After the window is gone, so nothing can be asked to paint with a deleted brush.
    if (st.face_brush) DeleteObject(st.face_brush);
    if (st.field_brush) DeleteObject(st.field_brush);

    if (st.accepted) s = st.settings;
    return st.accepted;
}

}  // namespace kd
