// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// See download.h.

#include "download.h"

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <fstream>
#include <vector>

#include "util/utf8.h"

namespace kd {

Sha256::Sha256() {
    if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        alg_ = nullptr;
        return;
    }
    if (BCryptCreateHash(alg_, &hash_, nullptr, 0, nullptr, 0, 0) != 0) hash_ = nullptr;
}

Sha256::~Sha256() {
    if (hash_ != nullptr) BCryptDestroyHash(hash_);
    if (alg_ != nullptr) BCryptCloseAlgorithmProvider(alg_, 0);
}

void Sha256::update(const void* data, size_t n) {
    BCryptHashData(hash_, static_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(n), 0);
}

std::string Sha256::hex() {
    uint8_t digest[32] = {};
    BCryptFinishHash(hash_, digest, sizeof digest, 0);
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(sizeof digest * 2);
    for (const uint8_t byte : digest) {
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0xF]);
    }
    return out;
}

Result<std::string> sha256_file(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return Status{StatusCode::NotFound,
                      "cannot open " + utf8::from_utf16_or_empty(file.wstring())};
    }
    Sha256 h;
    if (!h.valid()) return Status{StatusCode::Internal, "BCrypt SHA-256 is unavailable"};
    std::vector<char> buf(1u << 20);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize n = in.gcount();
        if (n > 0) h.update(buf.data(), static_cast<size_t>(n));
    }
    return h.hex();
}

namespace {

struct InternetHandle {
    HINTERNET h = nullptr;
    InternetHandle() = default;
    explicit InternetHandle(HINTERNET x) : h(x) {}
    ~InternetHandle() {
        if (h != nullptr) WinHttpCloseHandle(h);
    }
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
};

}  // namespace

Status https_get(const std::string& url, ByteRange range,
                 const std::function<bool(const char*, size_t)>& sink,
                 const std::atomic<bool>& cancel, uint32_t& status_out) {
    status_out = 0;
    const std::wstring wurl = utf8::to_utf16_or_empty(url);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof parts;
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) {
        return Status{StatusCode::InvalidArgument, "not an https:// URL"};
    }
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
    if (parts.lpszExtraInfo != nullptr) path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);

    // The product and nothing else: no version, no machine, no user.
    InternetHandle session(WinHttpOpen(L"WinHTTP", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (session.h == nullptr) {
        return Status{StatusCode::Unavailable, "WinHttpOpen failed", GetLastError()};
    }
    WinHttpSetTimeouts(session.h, 30000, 30000, 30000, 30000);
    InternetHandle connect(WinHttpConnect(session.h, host.c_str(), parts.nPort, 0));
    if (connect.h == nullptr) {
        return Status{StatusCode::Unavailable, "cannot connect to " + utf8::from_utf16_or_empty(host),
                      GetLastError()};
    }
    InternetHandle request(WinHttpOpenRequest(connect.h, L"GET", path.c_str(), nullptr,
                                              WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                              WINHTTP_FLAG_SECURE));
    if (request.h == nullptr) {
        return Status{StatusCode::Unavailable, "WinHttpOpenRequest failed", GetLastError()};
    }
    if (range.length != 0) {
        // Survives the redirect that a model host answers with: WinHTTP repeats added headers.
        const std::wstring header = L"Range: bytes=" + std::to_wstring(range.offset) + L"-" +
                                    std::to_wstring(range.offset + range.length - 1);
        WinHttpAddRequestHeaders(request.h, header.c_str(), static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD);
    }
    // The registry asks for a TLS client certificate and accepts none (measured 2026-11-23:
    // ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED on the first send). Saying "no certificate" and
    // sending again is WinHTTP's documented answer to that; curl and browsers do it silently.
    bool sent = false;
    for (int attempt = 0; attempt < 2 && !sent; ++attempt) {
        sent = WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                  WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
               WinHttpReceiveResponse(request.h, nullptr);
        if (!sent && GetLastError() == ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED) {
            WinHttpSetOption(request.h, WINHTTP_OPTION_CLIENT_CERT_CONTEXT,
                             WINHTTP_NO_CLIENT_CERT_CONTEXT, 0);
            continue;
        }
        break;
    }
    if (!sent) {
        return Status{StatusCode::Unavailable,
                      "no answer from " + utf8::from_utf16_or_empty(host), GetLastError()};
    }
    DWORD status = 0;
    DWORD size = sizeof status;
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
    status_out = status;
    // 200 to a request for a part means the whole file is coming, which would be the wrong bytes.
    if (status != (range.length != 0 ? 206u : 200u)) {
        return Status{StatusCode::Unavailable, utf8::from_utf16_or_empty(host) + " answered HTTP " +
                                                   std::to_string(status)};
    }
    std::vector<char> buf(1u << 20);
    for (;;) {
        if (cancel.load()) return Status{StatusCode::Unavailable, "the download was cancelled"};
        DWORD got = 0;
        if (!WinHttpReadData(request.h, buf.data(), static_cast<DWORD>(buf.size()), &got)) {
            return Status{StatusCode::Unavailable,
                          "the download from " + utf8::from_utf16_or_empty(host) + " broke off",
                          GetLastError()};
        }
        if (got == 0) return Status::success();
        if (!sink(buf.data(), got)) return Status{StatusCode::Malformed, "rejected by the sink"};
    }
}

}  // namespace kd
