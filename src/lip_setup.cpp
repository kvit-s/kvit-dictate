// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// See lip_setup.h.

#define KD_LOG_MODULE "lips"

#include "lip_setup.h"

#include <windows.h>
#include <shlobj.h>
#include <winioctl.h>

#include <condition_variable>
#include <fstream>
#include <mutex>
#include <system_error>
#include <vector>

#include "child_process.h"
#include "updater.h"
#include "util/json.h"
#include "util/log.h"
#include "util/utf8.h"

namespace kd::lips {
namespace {

namespace fs = std::filesystem;

struct Download {
    const char* folder;
    const char* name;
    uint64_t size;
    const char* sha256;
};

constexpr Download kFace =
    {"https://storage.googleapis.com/mediapipe-models/face_landmarker/face_landmarker/float16/1/",
     "face_landmarker.task",
     3758596, "64184e229b263107bc2b804c6625db1341ff2bb731874b0bcc2fe6544e0bc9ff"};

constexpr FilePart kModelParts[] = {
#include "lip_model_ranges.inc"
};
constexpr uint64_t kModelFileBytes = 4847720701ull;
constexpr const char* kModelUrl =
    "https://huggingface.co/Anony94/FLARE-checkpoints/resolve/"
    "4274a85d71186eda7ac425e13e0de27596b3265a/exp_22_2_large/finetuned/checkpoints/"
    "checkpoint_last.pt";

// Both the old converted model and the verified ranges load in the native helper.
constexpr const char* kVersion = "1";

std::string text_of(const fs::path& p) { return utf8::from_utf16_or_empty(p.wstring()); }

// Settings can be closed and opened again while an earlier install is still ending.
std::mutex g_files;

Status cancelled() { return Status{StatusCode::Unavailable, "Stopped."}; }

Status cannot_write(const fs::path& p, const std::error_code& ec) {
    return Status{StatusCode::OsError,
                  "Windows could not write " + text_of(p) + " (" + ec.message() + ")."};
}

std::error_code last_error() {
    return {static_cast<int>(GetLastError()), std::system_category()};
}

bool file_is(const fs::path& file, uint64_t size, const char* sha256) {
    std::error_code ec;
    if (fs::file_size(file, ec) != size || ec) return false;
    const Result<std::string> digest = sha256_file(file);
    return digest.is_ok() && *digest == sha256;
}

// Try again after a pause when a server or the connection drops out. Anything that arrives whole
// and wrong is not tried again by itself, because it would arrive the same way.
Status with_retries(const std::function<Status()>& attempt, const std::atomic<bool>& cancel) {
    Status st = Status::success();
    for (int n = 0; n < 5; ++n) {
        for (int i = 0; i < (n == 0 ? 0 : 5 << n) && !cancel.load(); ++i) Sleep(100);
        if (cancel.load()) return cancelled();
        st = attempt();
        if (st.ok() || st.code() != StatusCode::Unavailable) return st;
        KD_LOG_WARN("download attempt %d: %s", n + 1, st.to_string().c_str());
    }
    return cancel.load() ? cancelled() : st;
}

Status download_file(const Download& d, const fs::path& target,
                     const std::function<void(uint64_t)>& progress,
                     const std::atomic<bool>& cancel) {
    fs::path part = target;
    part += L".part";
    return with_retries(
        [&]() -> Status {
            std::ofstream out(part, std::ios::binary | std::ios::trunc);
            if (!out) return cannot_write(part, last_error());
            Sha256 hash;
            uint64_t got = 0;
            uint32_t http = 0;
            Status st = https_get(
                std::string(d.folder) + d.name, {},
                [&](const char* p, size_t n) {
                    got += n;
                    if (got > d.size) return false;
                    hash.update(p, n);
                    out.write(p, static_cast<std::streamsize>(n));
                    progress(got);
                    return static_cast<bool>(out);
                },
                cancel, http);
            out.close();
            std::error_code ec;
            if (st.ok() && got < d.size) {
                st = Status{StatusCode::Unavailable, std::string(d.name) + " arrived incomplete."};
            }
            if (st.ok() && hash.hex() != d.sha256) {
                st = Status{StatusCode::Malformed,
                            std::string(d.name) + " is not the file this version was tested "
                                                  "with. It was deleted."};
            }
            if (!st.ok()) {
                fs::remove(part, ec);
                return st;
            }
            fs::rename(part, target, ec);
            return ec ? cannot_write(target, ec) : Status::success();
        },
        cancel);
}

// Run a helper to its end. `why` gets the text of the last {"event":"error"} it printed.
Status run(ChildProcess::Options options, const std::atomic<bool>& cancel, std::string& why) {
    std::mutex mu;
    std::condition_variable ended;
    bool done = false;
    uint32_t code = 0;
    options.on_line = [&why](std::string_view line) {
        json::Value v;
        json::Error e;
        std::string_view event, text;
        if (!json::parse_object(line, v, e)) return;
        const json::Value* kind = v.find("event");
        const json::Value* words = v.find("text");
        if (kind != nullptr && kind->get_string(event) && event == "error" && words != nullptr &&
            words->get_string(text)) {
            why = std::string(text);
        }
    };
    options.on_exit = [&](uint32_t c) {
        std::lock_guard lock(mu);
        code = c;
        done = true;
        ended.notify_all();
    };
    const std::string name = text_of(options.image.filename());
    ChildProcess child;
    if (const Status st = child.start(std::move(options)); !st.ok()) return st;
    child.close_input();
    std::unique_lock lock(mu);
    while (!ended.wait_for(lock, std::chrono::milliseconds(100), [&] { return done; })) {
        if (cancel.load()) {
            lock.unlock();
            child.kill();
            return cancelled();
        }
    }
    lock.unlock();
    child.kill();  // it has ended; this waits for the thread that said so
    if (code == 0) return Status::success();
    return Status{StatusCode::Internal, name + " ended with code " + std::to_string(code), code};
}

fs::path version_file(const fs::path& root) { return root / L"installed.txt"; }

fs::path distribution() {
    std::wstring buf(32768, L'\0');
    buf.resize(GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size())));
    return fs::path(buf).parent_path() / L"lips";
}

struct Package {
    bool development = false;
    uint64_t bytes = 0;
    std::string digest, revision;
};

const Package& package() {
    static const Package info = [] {
        Package p;
        const auto dir = distribution();
        std::ifstream in(dir / L"download.txt");
        if (!in) {
            std::error_code ec;
            p.development = fs::is_regular_file(dir / L"kvit-lips.exe", ec);
            return p;
        }
        const auto hex = [](const std::string& s) {
            return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == std::string::npos;
        };
        if (!(in >> p.bytes >> p.digest >> p.revision) || !p.bytes || p.bytes > 500'000'000 ||
            !hex(p.digest) || !hex(p.revision)) return Package{};
        return p;
    }();
    return info;
}

bool have_files(const fs::path& dir) {
    std::error_code ec;
    for (const auto* file : {L"kvit-lips.exe", L"torch_cpu.dll", L"c10.dll", L"fbgemm.dll",
                             L"asmjit.dll", L"libiomp5md.dll", L"libmediapipe.dll", L"opencv_world4110.dll",
                             L"concrt140.dll", L"msvcp140.dll", L"vcruntime140.dll", L"vcruntime140_1.dll"}) {
        if (!fs::is_regular_file(dir / file, ec)) return false;
    }
    return true;
}

bool have_reader(const fs::path& root) {
    const auto& p = package();
    if (p.development) return true;
    std::string revision;
    const auto dir = reader_dir(root);
    return p.bytes && (std::ifstream(dir / L"revision.txt") >> revision) &&
           revision == p.revision && have_files(dir);
}

bool have_models(const fs::path& root) {
    std::string version;
    const Places at(root);
    std::error_code ec;
    return (std::ifstream(version_file(root)) >> version) && version == kVersion &&
           fs::is_regular_file(at.model, ec) && fs::is_regular_file(at.face, ec);
}

Status unpack_reader(const fs::path& parts, const Progress& progress, uint64_t total,
                     const std::atomic<bool>& cancel) {
    const auto& p = package();
    const auto archive = parts / L"reader.zip";
    if (!file_is(archive, p.bytes, p.digest.c_str())) {
        const std::string version(update::running_version());
        const auto folder = std::string(update::kReleasesPage) + "/download/v" + version + "/";
        const auto name = "kvit-dictate-" + version.substr(0, version.find('-')) + "-lips-x64.zip";
        const Download d{folder.c_str(), name.c_str(), p.bytes, p.digest.c_str()};
        const auto st = download_file(d, archive, [&](uint64_t n) {
            progress(Step::Downloading, n, total);
        }, cancel);
        if (!st.ok()) return st;
    }
    if (cancel.load()) return cancelled();
    progress(Step::Unpacking, 0, 1);
    std::error_code ec;
    const auto dir = parts / L"reader";
    fs::remove_all(dir, ec);
    if (ec) return cannot_write(dir, ec);
    fs::create_directory(dir, ec);
    if (ec) return cannot_write(dir, ec);
    wchar_t system[MAX_PATH]{};
    if (!GetSystemDirectoryW(system, MAX_PATH)) return Status{StatusCode::OsError, "Cannot find Windows."};
    ChildProcess::Options o;
    o.image = fs::path(system) / L"tar.exe";
    o.directory = dir;
    o.args = {L"-xf", L"..\\reader.zip"};
    o.log_name = "lips";
    std::string why;
    const auto st = run(std::move(o), cancel, why);
    if (!st.ok()) return st;
    if (!have_files(dir)) return Status{StatusCode::Malformed, "The lip reader download is incomplete."};
    std::ofstream out(dir / L"revision.txt");
    out << p.revision << '\n';
    out.close();
    if (!out) return cannot_write(dir, last_error());
    return Status::success();
}

}  // namespace

fs::path default_root() {
    PWSTR base = nullptr;
    fs::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) dir = base;
    CoTaskMemFree(base);
    return dir / L"kvit-dictate" / L"lips";
}

Places::Places(const fs::path& root)
    : model(root / L"model" / L"flare-large.pt"),
      face(root / L"model" / L"face_landmarker.task"),
      sessions(root / L"sessions") {}

fs::path reader_dir(const fs::path& root) {
    return package().development ? distribution() : root / L"reader";
}

bool installed(const fs::path& root) {
    return have_models(root) && have_reader(root);
}

std::span<const FilePart> model_parts() { return kModelParts; }
uint64_t model_file_bytes() { return kModelFileBytes; }

uint64_t download_bytes(const fs::path& root) {
    uint64_t n = have_reader(root) ? 0 : package().bytes;
    if (!have_models(root)) {
        n += kFace.size;
        for (const FilePart& p : kModelParts) n += p.length;
    }
    return n;
}

Status fetch_parts(const fs::path& file, uint64_t size, std::span<const FilePart> parts,
                   const FetchPart& fetch, const std::function<void(uint64_t)>& progress,
                   const std::atomic<bool>& cancel) {
    struct File {
        HANDLE h = INVALID_HANDLE_VALUE;
        ~File() {
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
        bool seek(uint64_t to) const {
            LARGE_INTEGER at{};
            at.QuadPart = static_cast<LONGLONG>(to);
            return SetFilePointerEx(h, at, nullptr, FILE_BEGIN) != FALSE;
        }
    } f;
    const auto failed = [&file] { return cannot_write(file, last_error()); };
    f.h = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f.h == INVALID_HANDLE_VALUE) return failed();
    // The gaps then take no space. A drive that cannot do this stores zeros, which is also right.
    DWORD unused = 0;
    DeviceIoControl(f.h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &unused, nullptr);
    if (!f.seek(size) || !SetEndOfFile(f.h)) return failed();

    std::vector<char> buf(1u << 20);
    uint64_t in_place = 0;
    for (const FilePart& p : parts) {
        if (cancel.load()) return cancelled();
        if (!f.seek(p.offset)) return failed();
        Sha256 there;
        for (uint32_t left = p.length; left != 0;) {
            DWORD got = 0;
            const DWORD want = left < buf.size() ? left : static_cast<DWORD>(buf.size());
            if (!ReadFile(f.h, buf.data(), want, &got, nullptr) || got == 0) break;
            there.update(buf.data(), got);
            left -= got;
        }
        if (there.hex() != p.sha256) {
            const auto attempt = [&]() -> Status {
                if (!f.seek(p.offset)) return failed();
                Sha256 hash;
                uint32_t got = 0;
                bool disk_failed = false;
                const Status one = fetch(p, [&](const char* data, size_t n) {
                    if (n > p.length - got) return false;
                    DWORD written = 0;
                    if (!WriteFile(f.h, data, static_cast<DWORD>(n), &written, nullptr) ||
                        written != n) {
                        disk_failed = true;
                        return false;
                    }
                    hash.update(data, n);
                    got += static_cast<uint32_t>(n);
                    progress(in_place + got);
                    return true;
                });
                if (disk_failed) return failed();
                if (!one.ok()) return one;
                if (got < p.length) {
                    return Status{StatusCode::Unavailable, "A part of the model arrived incomplete."};
                }
                if (hash.hex() != p.sha256) {
                    return Status{StatusCode::Malformed,
                                  "The model on its authors' page is not the one this version was "
                                  "tested with."};
                }
                return Status::success();
            };
            if (const Status st = with_retries(attempt, cancel); !st.ok()) return st;
        }
        in_place += p.length;
        progress(in_place);
    }
    return FlushFileBuffers(f.h) ? Status::success() : failed();
}

Status install(const fs::path& given_root, const Progress& progress, const std::atomic<bool>& cancel) {
    const std::lock_guard one_at_a_time(g_files);
    const fs::path root = fs::absolute(given_root);
    const bool need_reader = !have_reader(root);
    const bool need_models = !have_models(root);
    if (!need_reader && !need_models) return Status::success();
    if (cancel.load()) return cancelled();
    if (need_reader && !package().bytes) {
        return Status{StatusCode::NotFound, "The lip reader download details are missing. Install Kvit Dictate again."};
    }

    const Places at(root);
    const fs::path parts = root / L"parts";
    std::error_code ec;
    for (const fs::path& dir : {parts, at.model.parent_path()}) {
        fs::create_directories(dir, ec);
        if (ec) return cannot_write(dir, ec);
    }
    const fs::path checkpoint = parts / L"flare-checkpoint.pt";
    const fs::path face = parts / kFace.name;
    const uint64_t total = download_bytes(root);
    const uint64_t needed = total + (need_reader ? 400'000'000ull : 0);
    const fs::space_info disk = fs::space(root, ec);
    if (!ec && disk.available < needed && !fs::exists(checkpoint, ec) && !fs::exists(parts / L"reader.zip", ec)) {
        return Status{StatusCode::OsError,
                      "Free at least " + std::to_string(1 + needed / 1'000'000) + " MB for lip reading."};
    }

    uint64_t done = 0;
    if (need_reader) {
        const auto st = unpack_reader(parts, progress, total, cancel);
        if (!st.ok()) return st;
        done = package().bytes;
        progress(Step::Downloading, done, total);
    }
    if (need_models) {
        if (!file_is(face, kFace.size, kFace.sha256)) {
            const Status st = download_file(kFace, face, [&](uint64_t got) {
                progress(Step::Downloading, done + got, total);
            }, cancel);
            if (!st.ok()) return st;
        }
        done += kFace.size;
        progress(Step::Downloading, done, total);
        const Status st = fetch_parts(
            checkpoint, kModelFileBytes, kModelParts,
            [&cancel](const FilePart& p, const std::function<bool(const char*, size_t)>& sink) {
                uint32_t http = 0;
                return https_get(kModelUrl, {p.offset, p.length}, sink, cancel, http);
            },
            [&](uint64_t got) { progress(Step::Downloading, done + got, total); }, cancel);
        if (!st.ok()) return st;
    }

    // Test the new pieces together before replacing a working reader or model.
    if (cancel.load()) return cancelled();
    progress(Step::Checking, 0, 1);
    ChildProcess::Options options;
    options.directory = need_reader ? parts / L"reader" : reader_dir(root);
    options.image = options.directory / L"kvit-lips.exe";
    options.args = {L"check", (need_models ? checkpoint : at.model).wstring(),
                    (need_models ? face : at.face).wstring()};
    options.log_name = "lips";
    std::string why;
    const auto st = run(std::move(options), cancel, why);
    if (cancel.load()) return cancelled();
    if (!st.ok()) {
        return Status{st.code(), "The download finished, but lip reading did not start (" +
                      (why.empty() ? st.message() : why) + ").", st.os_error()};
    }
    if (need_reader) {
        const auto dir = reader_dir(root);
        fs::remove_all(dir, ec);
        if (ec) return cannot_write(dir, ec);
        fs::rename(parts / L"reader", dir, ec);
        if (ec) return cannot_write(dir, ec);
    }
    if (need_models) {
        fs::remove(version_file(root), ec);
        fs::copy_file(face, at.face, fs::copy_options::overwrite_existing, ec);
        if (ec) return cannot_write(at.face, ec);
        fs::rename(checkpoint, at.model, ec);
        if (ec) return cannot_write(at.model, ec);
        std::ofstream(version_file(root), std::ios::binary) << kVersion << "\n";
    }
    if (!installed(root)) return cannot_write(version_file(root), last_error());
    fs::remove_all(parts, ec);
    progress(Step::Checking, 1, 1);
    KD_LOG_INFO("lip reading is installed");
    return Status::success();
}

Status uninstall(const fs::path& root) {
    const std::lock_guard one_at_a_time(g_files);
    std::error_code ec, first;
    fs::remove(version_file(root), ec);
    for (const wchar_t* name : {L"parts", L"reader", L"model"}) {
        fs::remove_all(root / name, ec);
        if (ec && !first) first = ec;
    }
    if (first) {
        return Status{StatusCode::OsError,
                      "Some files are in use and were not deleted (" + first.message() + ")."};
    }
    return Status::success();
}

}  // namespace kd::lips
