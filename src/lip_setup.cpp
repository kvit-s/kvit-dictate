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

// Pinned 2026-12-28. The first is Python, the last the face model, and between them the packages,
// which are zip files with another ending. Two of them ask for more packages than are listed here
// (plotting, audio, JAX). Reading and fine-tuning never use those: worker.py stands in for them.
constexpr Download kDownloads[] = {
    {"https://www.python.org/ftp/python/3.12.10/",
     "python-3.12.10-embed-amd64.zip",
     11133606, "4acbed6dd1c744b0376e3b1cf57ce906f9dc9e95e68824584c8099a63025a3c3"},
    {"https://files.pythonhosted.org/packages/af/8a/5c87f08e3abd825c7dfecef5a0f1d9aa5df5dd0e3fd1fa2f490a8e512402/",
     "torch-2.8.0-cp312-cp312-win_amd64.whl",
     241326087, "2f4ac52f0130275d7517b03a33d2493bab3693c83dcfadf4f81688ea82147d2e"},
    {"https://files.pythonhosted.org/packages/16/2e/86f24451c2d530c88daf997cb8d6ac622c1d40d19f5a031ed68a4b73a374/",
     "numpy-1.26.4-cp312-cp312-win_amd64.whl",
     15517754, "08beddf13648eb95f8d867350f6a018a4be2e5ad54c8d8caed89ebca558b2818"},
    {"https://files.pythonhosted.org/packages/b7/79/b77808f8195f229ef0c15875540dfdd36724748a4b3de53d993f23336839/",
     "mediapipe-0.10.21-cp312-cp312-win_amd64.whl",
     50967082, "d07b5e69308411161286ea4e48be2ea3e9ab62745143fcb0cb4acced0517e341"},
    {"https://files.pythonhosted.org/packages/86/8a/69176a64335aed183529207ba8bc3d329c2999d852b4f3818027203f50e6/",
     "opencv_python_headless-4.11.0.86-cp37-abi3-win_amd64.whl",
     39402386, "6c304df9caa7a6a5710b91709dd4786bf20a74d57672b3c31f7033cc638174ca"},
    {"https://files.pythonhosted.org/packages/c6/97/d159c32642306ee2b70732077632895438867b3b6df282354bd550cf2a67/",
     "sentencepiece-0.2.0-cp312-cp312-win_amd64.whl",
     991994, "7a673a72aab81fef5ebe755c6e0cc60087d1f3a4700835d40537183c1703a45f"},
    {"https://files.pythonhosted.org/packages/f3/16/42a5c7f1001783d2b5bfcecde10127f09010f78982c86ae409122ce3ece6/",
     "protobuf-4.25.9-cp310-abi3-win_amd64.whl",
     413900, "3683c05154252206f7cb2d371626514b3708199d9bcf683b503dabf3a2e38e06"},
    {"https://files.pythonhosted.org/packages/b3/7d/01e62f59e4166af1be6238d9f2b7f3453630c51b8044b412d05b5606532a/",
     "absl_py-2.5.1-py3-none-any.whl",
     137673, "721200f2f0e9960f2ca9dc3a2a706b201f5f75d812c158f059cbbe29eeafbdb8"},
    {"https://files.pythonhosted.org/packages/64/b4/17d4b0b2a2dc85a6df63d1157e028ed19f90d4cd97c36717afef2bc2f395/",
     "attrs-26.1.0-py3-none-any.whl",
     67548, "c647aa4a12dfbad9333ca4e71fe62ddc36f4e63b2d260a37a8b83d2f043ac309"},
    {"https://files.pythonhosted.org/packages/e6/7f/bcc7654037a71c703a330be75a85a76b0b548c8d0edbfe092a662d268724/",
     "flatbuffers-26.12.11-py3-none-any.whl",
     30962, "d66fbef33012bcb895eed8254f91ced8c3d5ef4ed6019ae3fe96195edd53e6b3"},
    {"https://files.pythonhosted.org/packages/49/d3/b8441a820a491ddfc024b0b0cf0393375b75ea13866d9c66727e54c2fc80/",
     "typing_extensions-4.16.0-py3-none-any.whl",
     45571, "481caa481374e813c1b176ada14e97f1f67a4539ce9cfeb3f350d78d6370c2e8"},
    {"https://files.pythonhosted.org/packages/a2/09/77d55d46fd61b4a135c444fc97158ef34a095e5681d0a6c10b75bf356191/",
     "sympy-1.14.0-py3-none-any.whl",
     6299353, "e091cc3e99d2141a0ba2847328f5479b05d94a6635cb96148ccb3f34671bd8f5"},
    {"https://files.pythonhosted.org/packages/43/e3/7d92a15f894aa0c9c4b49b8ee9ac9850d6e63b03c9c32c0367a13ae62209/",
     "mpmath-1.3.0-py3-none-any.whl",
     536198, "a0b2b9fe80bbcd81a6647ff13108738cfb482d481d826cc0e02f5b35e5c88d2c"},
    {"https://storage.googleapis.com/mediapipe-models/face_landmarker/face_landmarker/float16/1/",
     "face_landmarker.task",
     3758596, "64184e229b263107bc2b804c6625db1341ff2bb731874b0bcc2fe6544e0bc9ff"},
};
constexpr size_t kPackages = std::size(kDownloads) - 2;

constexpr FilePart kModelParts[] = {
#include "lip_model_ranges.inc"
};
constexpr uint64_t kModelFileBytes = 4847720701ull;
constexpr const char* kModelUrl =
    "https://huggingface.co/Anony94/FLARE-checkpoints/resolve/"
    "4274a85d71186eda7ac425e13e0de27596b3265a/exp_22_2_large/finetuned/checkpoints/"
    "checkpoint_last.pt";

// Written last, once everything has been tried. Change it whenever the list above changes: an
// install made from another list is then brought up to date by the same button.
constexpr const char* kVersion = "1";

// The parts, the unpacked runtime and the two forms of the model, at the moment they all exist.
constexpr uint64_t kDiskNeeded = 4'000'000'000ull;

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

Status unpack(const fs::path& archive, const fs::path& into, const std::atomic<bool>& cancel) {
    wchar_t system[MAX_PATH]{};
    GetSystemDirectoryW(system, MAX_PATH);
    std::error_code ec;
    ChildProcess::Options o;
    o.image = fs::path(system) / L"tar.exe";
    // Relative, and from inside the target: tar reads its arguments in the system's code page,
    // so a user name it cannot spell must not be in them.
    o.directory = into;
    o.args = {L"-xf", fs::relative(archive, into, ec).wstring(),
              // What only somebody building on PyTorch needs. It is 300 MB.
              L"--exclude", L"torch/include/*", L"--exclude", L"torch/lib/*.lib",
              L"--exclude", L"torch/test/*", L"--exclude", L"*/tests/*"};
    o.log_name = "tar";
    std::string unused;
    return run(std::move(o), cancel, unused);
}

ChildProcess::Options python(const Places& at, std::vector<std::wstring> args) {
    ChildProcess::Options o;
    o.image = at.python;
    o.args = std::move(args);
    o.args.insert(o.args.begin(), L"-I");  // nothing from the environment or another Python
    o.directory = at.python.parent_path();
    o.environment = {{L"KVIT_VC_RUNTIME", vc_runtime_dir().wstring()}};
    o.log_name = "lips";
    o.full_speed = true;
    return o;
}

fs::path version_file(const fs::path& root) { return root / L"installed.txt"; }

}  // namespace

fs::path default_root() {
    PWSTR base = nullptr;
    fs::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) dir = base;
    CoTaskMemFree(base);
    return dir / L"kvit-dictate" / L"lips";
}

Places::Places(const fs::path& root)
    : python(root / L"runtime" / L"python.exe"),
      model(root / L"model" / L"flare-large.pt"),
      face(root / L"model" / L"face_landmarker.task"),
      sessions(root / L"sessions") {}

fs::path scripts_dir() {
    std::wstring buf(32768, L'\0');
    buf.resize(GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size())));
    return fs::path(buf).parent_path() / L"lips";
}

fs::path vc_runtime_dir() { return scripts_dir().parent_path() / L"nemotron"; }

fs::path newest_personal(const fs::path& root) {
    fs::path newest;
    std::error_code ec;
    for (fs::directory_iterator it(Places(root).sessions, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() == L".partial") continue;  // import_session is copying it
        const fs::path model = it->path() / "personal.pt";
        std::error_code ignored;
        // results.json is written last, so a session with one has a whole model.
        if (!fs::is_regular_file(model, ignored) ||
            !fs::is_regular_file(it->path() / "results.json", ignored)) {
            continue;
        }
        if (newest.empty() || it->path().filename() > newest.parent_path().filename()) newest = model;
    }
    return newest;
}

bool installed(const fs::path& root) {
    std::ifstream in(version_file(root));
    std::string version;
    std::getline(in, version);
    const Places at(root);
    std::error_code ec;
    return version == kVersion && fs::exists(at.python, ec) && fs::exists(at.model, ec) &&
           fs::exists(at.face, ec);
}

std::span<const FilePart> model_parts() { return kModelParts; }
uint64_t model_file_bytes() { return kModelFileBytes; }

uint64_t download_bytes() {
    uint64_t n = 0;
    for (const Download& d : kDownloads) n += d.size;
    for (const FilePart& p : kModelParts) n += p.length;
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

Status install(const fs::path& given_root, const fs::path& scripts, const Progress& progress,
               const std::atomic<bool>& cancel) {
    const std::lock_guard one_at_a_time(g_files);
    const fs::path root = fs::absolute(given_root);  // the helpers run in a folder of their own
    if (installed(root)) return Status::success();
    const Places at(root);
    const fs::path parts = root / L"parts";
    const fs::path runtime = at.python.parent_path();
    const fs::path worker = scripts / L"worker.py";
    std::error_code ec;
    if (!fs::exists(worker, ec)) {
        return Status{StatusCode::NotFound,
                      text_of(worker) + " is missing. Install Kvit Dictate again."};
    }
    for (const fs::path& dir : {parts, at.model.parent_path()}) {
        fs::create_directories(dir, ec);
        if (ec) return cannot_write(dir, ec);
    }
    const fs::path checkpoint = parts / L"flare-checkpoint.pt";
    const fs::space_info disk = fs::space(root, ec);
    if (!ec && disk.available < kDiskNeeded && !fs::exists(checkpoint, ec)) {
        return Status{StatusCode::OsError,
                      "This needs 4 GB of free disk space while it runs, and " +
                          std::to_string(disk.available / 1'000'000'000) +
                          " GB is free. Afterwards it keeps 1.5 GB."};
    }

    const uint64_t total = download_bytes();
    uint64_t done = 0;
    KD_LOG_INFO("installing lip reading into %s, %llu MB to download", text_of(root).c_str(),
                static_cast<unsigned long long>(total / 1'000'000));
    for (const Download& d : kDownloads) {
        if (cancel.load()) return cancelled();
        const fs::path target = parts / d.name;
        if (!file_is(target, d.size, d.sha256)) {
            const Status st = download_file(
                d, target, [&](uint64_t got) { progress(Step::Downloading, done + got, total); },
                cancel);
            if (!st.ok()) return st;
        }
        done += d.size;
        progress(Step::Downloading, done, total);
    }
    Status st = fetch_parts(
        checkpoint, kModelFileBytes, kModelParts,
        [&cancel](const FilePart& p, const std::function<bool(const char*, size_t)>& sink) {
            uint32_t http = 0;
            return https_get(kModelUrl, {p.offset, p.length}, sink, cancel, http);
        },
        [&](uint64_t got) { progress(Step::Downloading, done + got, total); }, cancel);
    if (!st.ok()) return st;

    // A runtime that was half unpacked is started over; it takes seconds.
    fs::remove(version_file(root), ec);
    fs::remove_all(runtime, ec);
    const fs::path packages = runtime / L"Lib" / L"site-packages";
    fs::create_directories(packages, ec);
    if (ec) return cannot_write(packages, ec);
    for (size_t i = 0; i <= kPackages; ++i) {
        progress(Step::Unpacking, i, kPackages + 1);
        st = unpack(parts / kDownloads[i].name, i == 0 ? runtime : packages, cancel);
        if (!st.ok()) return st;
    }
    // Where this Python looks for code: its own library and the packages, and nowhere else.
    std::ofstream(runtime / L"python312._pth", std::ios::binary)
        << "python312.zip\r\n.\r\nLib\\site-packages\r\n";
    fs::copy_file(parts / kDownloads[kPackages + 1].name, at.face,
                  fs::copy_options::overwrite_existing, ec);
    if (ec) return cannot_write(at.face, ec);

    std::string why;
    progress(Step::Checking, 0, 3);
    // Python starts faster from this form of its code. Without it, every start takes 8 s more.
    st = run(python(at, {L"-m", L"compileall", L"-q", L"-j", L"0", packages.wstring()}), cancel, why);
    if (cancel.load()) return cancelled();
    if (!st.ok()) KD_LOG_WARN("compiling the packages: %s", st.to_string().c_str());
    progress(Step::Checking, 1, 3);
    st = run(python(at, {L"-B", worker.wstring(), L"convert", checkpoint.wstring(), at.model.wstring()}),
             cancel, why);
    if (st.ok()) {
        progress(Step::Checking, 2, 3);
        st = run(python(at, {L"-B", worker.wstring(), L"check", at.model.wstring(), at.face.wstring()}),
                 cancel, why);
    }
    if (cancel.load()) return cancelled();
    if (!st.ok()) {
        return Status{st.code(),
                      "The download is complete, but lip reading did not start (" +
                          (why.empty() ? st.message() : why) + ").",
                      st.os_error()};
    }
    std::ofstream(version_file(root), std::ios::binary) << kVersion << "\n";
    if (!installed(root)) return cannot_write(version_file(root), last_error());
    fs::remove_all(parts, ec);
    progress(Step::Checking, 3, 3);
    KD_LOG_INFO("lip reading is installed");
    return Status::success();
}

Status uninstall(const fs::path& root) {
    const std::lock_guard one_at_a_time(g_files);
    std::error_code ec, first;
    fs::remove(version_file(root), ec);
    for (const wchar_t* name : {L"parts", L"runtime", L"model"}) {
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
