// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// See child_process.h. The Windows facts behind the launch (a suspended start, the handle list,
// closing our copies of the pipe ends) are written down once, at the top of translator.cpp.

#define KD_LOG_MODULE "child"

#include "child_process.h"

#include <windows.h>

#include <atomic>
#include <map>
#include <thread>

#include "util/log.h"
#include "util/utf8.h"

namespace kd {
namespace {

class Handle {
public:
    Handle() = default;
    ~Handle() { close(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    void reset(HANDLE h) {
        close();
        h_ = h;
    }
    void close() {
        if (h_ != nullptr && h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
        h_ = nullptr;
    }
    [[nodiscard]] HANDLE get() const noexcept { return h_; }
    [[nodiscard]] bool valid() const noexcept { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE h_ = nullptr;
};

void append_quoted(std::wstring& out, const std::wstring& arg) {
    if (!out.empty()) out.push_back(L' ');
    out.push_back(L'"');
    size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        // Backslashes count double in front of a quote and once everywhere else.
        out.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        backslashes = 0;
        out.push_back(c);
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
}

std::wstring environment_block(const std::vector<std::pair<std::wstring, std::wstring>>& added) {
    struct Less {
        bool operator()(const std::wstring& a, const std::wstring& b) const {
            return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
        }
    };
    std::map<std::wstring, std::wstring, Less> all;
    if (wchar_t* own = GetEnvironmentStringsW()) {
        for (const wchar_t* p = own; *p != L'\0'; p += wcslen(p) + 1) {
            const std::wstring entry = p;
            const size_t eq = entry.find(L'=', 1);  // "=C:=C:\dir" is a real entry
            if (eq != std::wstring::npos) all[entry.substr(0, eq)] = entry.substr(eq + 1);
        }
        FreeEnvironmentStringsW(own);
    }
    for (const auto& [name, value] : added) all[name] = value;
    std::wstring block;
    for (const auto& [name, value] : all) block.append(name + L"=" + value).push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

// Hand out the lines of a pipe until its other end closes.
void read_lines(HANDLE pipe, const std::function<void(std::string_view)>& line) {
    std::string pending;
    char buf[4096];
    DWORD read = 0;
    while (ReadFile(pipe, buf, sizeof buf, &read, nullptr) && read != 0) {
        pending.append(buf, read);
        size_t from = 0;
        for (size_t eol; (eol = pending.find('\n', from)) != std::string::npos; from = eol + 1) {
            std::string_view one(pending.data() + from, eol - from);
            if (!one.empty() && one.back() == '\r') one.remove_suffix(1);
            if (!one.empty()) line(one);
        }
        pending.erase(0, from);
        if (pending.size() > (1u << 20)) pending.clear();  // not a line of ours, whatever it is
    }
    if (!pending.empty()) line(pending);
}

Status os_failure(const char* what) {
    const DWORD err = GetLastError();
    return Status{StatusCode::OsError, std::string(what) + " failed", err};
}

}  // namespace

struct ChildProcess::Impl {
    Handle job, process, input, output, errors;
    std::thread out_thread, err_thread;
    std::atomic<bool> running{false};
    std::atomic<bool> killing{false};
};

ChildProcess::ChildProcess() : impl_(std::make_unique<Impl>()) {}

ChildProcess::~ChildProcess() { kill(); }

bool ChildProcess::running() const noexcept { return impl_->running.load(); }

Status ChildProcess::start(Options o) {
    kill();
    Impl& im = *impl_;
    im.killing.store(false);

    im.job.reset(CreateJobObjectW(nullptr, nullptr));
    if (!im.job.valid()) return os_failure("CreateJobObjectW");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(im.job.get(), JobObjectExtendedLimitInformation, &limits,
                                 sizeof limits)) {
        return os_failure("SetInformationJobObject");
    }

    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    Handle child_in, child_out, child_err;
    const auto pipe = [&inherit](Handle& read, Handle& write, Handle& ours, DWORD size) {
        HANDLE r = nullptr, w = nullptr;
        if (!CreatePipe(&r, &w, &inherit, size)) return false;
        read.reset(r);
        write.reset(w);
        return SetHandleInformation(ours.get(), HANDLE_FLAG_INHERIT, 0) != FALSE;
    };
    // Room for one 720p picture, so that the writer rarely waits for the reader.
    if (!pipe(child_in, im.input, im.input, 4u << 20) ||
        !pipe(im.output, child_out, im.output, 0) || !pipe(im.errors, child_err, im.errors, 0)) {
        return os_failure("CreatePipe");
    }

    std::wstring command;
    append_quoted(command, o.image.wstring());
    for (const std::wstring& arg : o.args) append_quoted(command, arg);
    std::wstring block = environment_block(o.environment);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = child_in.get();
    si.StartupInfo.hStdOutput = child_out.get();
    si.StartupInfo.hStdError = child_err.get();
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<uint8_t> attributes(size);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    HANDLE inherited[] = {child_in.get(), child_out.get(), child_err.get()};
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size) ||
        !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherited, sizeof inherited, nullptr, nullptr)) {
        return os_failure("InitializeProcThreadAttributeList");
    }
    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(
        o.image.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT |
            EXTENDED_STARTUPINFO_PRESENT,
        block.data(), o.directory.empty() ? nullptr : o.directory.c_str(), &si.StartupInfo, &pi);
    const Status failed = created ? Status::success() : os_failure("CreateProcessW");
    DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!created) return failed;

    im.process.reset(pi.hProcess);
    Handle thread;
    thread.reset(pi.hThread);
    if (o.full_speed) {
        PROCESS_POWER_THROTTLING_STATE state{};
        state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        SetProcessInformation(im.process.get(), ProcessPowerThrottling, &state, sizeof state);
    }
    if (!AssignProcessToJobObject(im.job.get(), im.process.get()) ||
        ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
        const Status st = os_failure("starting the helper process");
        TerminateProcess(im.process.get(), 1);
        im.process.close();
        return st;
    }
    child_in.close();
    child_out.close();
    child_err.close();
    im.running.store(true);

    im.err_thread = std::thread([&im, name = o.log_name] {
        read_lines(im.errors.get(), [&name](std::string_view line) {
            KD_LOG_INFO("%s: %.*s", name.c_str(), static_cast<int>(line.size() < 480 ? line.size() : 480),
                        line.data());
        });
    });
    im.out_thread = std::thread([&im, line = std::move(o.on_line), exit = std::move(o.on_exit)] {
        read_lines(im.output.get(), [&](std::string_view one) {
            if (line && !im.killing.load()) line(one);
        });
        WaitForSingleObject(im.process.get(), INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(im.process.get(), &code);
        im.running.store(false);
        if (exit && !im.killing.load()) exit(code);
    });
    return Status::success();
}

bool ChildProcess::write(const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (size != 0) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(size < (1u << 20) ? size : (1u << 20));
        if (!impl_->input.valid() || !WriteFile(impl_->input.get(), p, chunk, &written, nullptr)) {
            return false;
        }
        p += written;
        size -= written;
    }
    return true;
}

void ChildProcess::close_input() { impl_->input.close(); }

void ChildProcess::kill() {
    Impl& im = *impl_;
    im.killing.store(true);
    im.job.close();  // ends the process, and anything it started
    if (im.out_thread.joinable()) im.out_thread.join();
    if (im.err_thread.joinable()) im.err_thread.join();
    // `input` stays open until the next start: another thread may be inside write(), which fails
    // now that the process is gone.
    im.output.close();
    im.errors.close();
    im.process.close();
    im.running.store(false);
}

bool ChildProcess::wait(uint32_t milliseconds, uint32_t& exit_code) {
    if (!impl_->process.valid()) return false;
    if (WaitForSingleObject(impl_->process.get(), milliseconds) != WAIT_OBJECT_0) return false;
    DWORD code = 0;
    GetExitCodeProcess(impl_->process.get(), &code);
    exit_code = code;
    return true;
}

}  // namespace kd
