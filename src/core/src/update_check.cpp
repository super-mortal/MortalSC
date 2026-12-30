#include "mortalsc/update_check.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/logger.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cctype>
#include <cwctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00 // FILE_RENAME_INFO / CryptHashCertificate2 (Windows 10+)
#endif
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <sddl.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>

namespace mortalsc {

namespace {

constexpr uint32_t kMaxVersionPart = 0xFFFFFFu;
constexpr size_t kIoChunkBytes = 1024 * 1024;
constexpr size_t kMaxVersionTextLength = 128;
constexpr const wchar_t* kStagingDownloadName = L"MortalSC-Setup.exe.download";
constexpr const wchar_t* kStagingFinalName = L"MortalSC-Setup.exe";

struct AlgorithmHandle {
    BCRYPT_ALG_HANDLE handle = nullptr;
    ~AlgorithmHandle() { if (handle) BCryptCloseAlgorithmProvider(handle, 0); }
};
struct HashHandle {
    BCRYPT_HASH_HANDLE handle = nullptr;
    ~HashHandle() { if (handle) BCryptDestroyHash(handle); }
};
struct HInternetHandle {
    HINTERNET handle = nullptr;
    ~HInternetHandle() { if (handle) WinHttpCloseHandle(handle); }
};
struct HandleGuard {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~HandleGuard() { if (handle != INVALID_HANDLE_VALUE && handle) CloseHandle(handle); }
};
struct LocalFreeGuard {
    HLOCAL ptr = nullptr;
    ~LocalFreeGuard() { if (ptr) LocalFree(ptr); }
};

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

char AsciiLower(char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

bool AsciiCaseEqual(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiLower(a[i]) != AsciiLower(b[i])) return false;
    }
    return true;
}

std::string HexEncode(const uint8_t* data, size_t size) {
    static const char* kDigits = "0123456789abcdef";
    std::string out;
    out.resize(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out[i * 2] = kDigits[data[i] >> 4];
        out[i * 2 + 1] = kDigits[data[i] & 0x0F];
    }
    return out;
}

std::string Win32ErrorMessage(const char* what, DWORD code) {
    return std::string(what) + " (Win32 error " + std::to_string(code) + ")";
}

// ---------------------------------------------------------------------------
// Strict SemVer 2.0.0 grammar helpers
// ---------------------------------------------------------------------------

bool IsSemVerIdentifierChar(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-';
}

bool IsNumericIdentifier(std::string_view id) noexcept {
    if (id.empty()) return false;
    return id.find_first_not_of("0123456789") == std::string_view::npos;
}

// Core numeric part: digits only, no leading zeros, at most 24 bits.
bool ParseCoreNumericPart(std::string_view text, uint32_t& out) {
    if (text.empty() || text.size() > 8) return false;
    if (text.size() > 1 && text.front() == '0') return false; // SemVer: no leading zeros
    uint32_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<uint32_t>(c - '0');
    }
    if (value > kMaxVersionPart) return false;
    out = value;
    return true;
}

// Dot-separated identifiers. Numeric identifiers may not carry leading zeros
// (prerelease rule; build metadata allows them). Every identifier is non-empty
// and uses only [0-9A-Za-z-], so separators, whitespace and control
// characters are rejected by construction.
bool ParseIdentifierList(std::string_view text, bool allowNumericLeadingZeros) {
    if (text.empty()) return false;
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '.') {
            const std::string_view id = text.substr(start, i - start);
            if (id.empty()) return false;
            for (char c : id) {
                if (!IsSemVerIdentifierChar(c)) return false;
            }
            if (!allowNumericLeadingZeros && IsNumericIdentifier(id) && id.size() > 1 && id.front() == '0') {
                return false;
            }
            start = i + 1;
        }
    }
    return true;
}

// Overflow-safe comparison of two decimal numeric identifiers (length first,
// then digit-wise). The parser already forbids leading zeros; stripped again
// defensively so hand-built structs compare sensibly too.
int CompareNumericIdentifiers(std::string_view a, std::string_view b) noexcept {
    while (a.size() > 1 && a.front() == '0') a.remove_prefix(1);
    while (b.size() > 1 && b.front() == '0') b.remove_prefix(1);
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    const int cmp = a.compare(b);
    return cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
}

struct ParsedUrl {
    std::wstring host;
    std::wstring pathAndQuery;
    INTERNET_PORT port = 0;
    bool https = false;
};

bool CrackHttpsUrl(const std::string& url, ParsedUrl& out) {
    if (!IsHttpsUrl(url)) return false;
    const std::wstring wide = Utf8ToWide(url);
    URL_COMPONENTS components{};
    components.dwStructSize = sizeof(components);
    components.dwSchemeLength = static_cast<DWORD>(-1);
    components.dwHostNameLength = static_cast<DWORD>(-1);
    components.dwUrlPathLength = static_cast<DWORD>(-1);
    components.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wide.c_str(), static_cast<DWORD>(wide.size()), 0, &components)) return false;
    if (components.nScheme != INTERNET_SCHEME_HTTPS) return false;
    out.host.assign(components.lpszHostName, components.dwHostNameLength);
    out.pathAndQuery.assign(components.lpszUrlPath, components.dwUrlPathLength);
    if (components.dwExtraInfoLength > 0 && components.lpszExtraInfo) {
        out.pathAndQuery.append(components.lpszExtraInfo, components.dwExtraInfoLength);
    }
    if (out.pathAndQuery.empty()) out.pathAndQuery = L"/";
    out.port = components.nPort;
    out.https = true;
    return true;
}

ErrorInfo WinHttpError(const char* stage) {
    const DWORD code = GetLastError();
    return ErrorInfo::Make(
        ErrorCode::RuntimeError,
        std::string(stage) + " failed (WinHTTP error " + std::to_string(code) + ")",
        static_cast<int32_t>(code));
}

// Streams a GET through sink(chunk, size). Returns ErrorInfo::Success() when the
// server answered 200 and every chunk was consumed; cancel aborts with Cancelled.
ErrorInfo HttpGetToSink(
    const std::string& url,
    uint64_t maxBytes,
    const std::atomic<bool>* cancel,
    const std::function<bool(const char*, DWORD)>& sink,
    const DownloadProgressFn& progress) {
    if (cancel && cancel->load(std::memory_order_acquire)) {
        return ErrorInfo::Make(ErrorCode::Cancelled, "update download cancelled");
    }
    ParsedUrl parsed;
    if (!CrackHttpsUrl(url, parsed)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "update URL must be a valid https:// address");
    }
    HInternetHandle session;
    session.handle = WinHttpOpen(
        L"MortalSC/0.16", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session.handle) return WinHttpError("WinHttpOpen");
    if (!WinHttpSetTimeouts(session.handle, 10000, 10000, 30000, 30000)) {
        return WinHttpError("WinHttpSetTimeouts");
    }

    HInternetHandle connect;
    connect.handle = WinHttpConnect(session.handle, parsed.host.c_str(), parsed.port, 0);
    if (!connect.handle) return WinHttpError("WinHttpConnect");

    HInternetHandle request;
    request.handle = WinHttpOpenRequest(
        connect.handle, L"GET", parsed.pathAndQuery.c_str(), nullptr /*HTTP/1.1*/, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!request.handle) return WinHttpError("WinHttpOpenRequest");
    // Refuse HTTPS -> HTTP downgrades. A failed policy write closes the request:
    // without the guarantee we do not talk to the server at all.
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    if (!WinHttpSetOption(request.handle, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy))) {
        return WinHttpError("WinHttpSetOption(redirect policy)");
    }

    if (!WinHttpSendRequest(request.handle, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        return WinHttpError("WinHttpSendRequest");
    }
    if (!WinHttpReceiveResponse(request.handle, nullptr)) {
        return WinHttpError("WinHttpReceiveResponse");
    }

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (!WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX) || status != 200) {
        return ErrorInfo::Make(ErrorCode::RuntimeError,
                               "update server returned HTTP " + std::to_string(status));
    }

    uint64_t total = 0;
    DWORD contentLength = 0;
    DWORD contentLengthSize = sizeof(contentLength);
    const bool hasLength = WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                               WINHTTP_HEADER_NAME_BY_INDEX, &contentLength, &contentLengthSize,
                                               WINHTTP_NO_HEADER_INDEX) != FALSE;
    if (hasLength) total = contentLength;
    if (maxBytes > 0 && total > maxBytes) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "update download exceeds the size limit");
    }

    std::vector<char> buffer(64 * 1024);
    uint64_t received = 0;
    for (;;) {
        if (cancel && cancel->load(std::memory_order_acquire)) {
            return ErrorInfo::Make(ErrorCode::Cancelled, "update download cancelled");
        }
        DWORD read = 0;
        if (!WinHttpReadData(request.handle, buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
            return WinHttpError("WinHttpReadData");
        }
        if (read == 0) break;
        received += read;
        if (maxBytes > 0 && received > maxBytes) {
            return ErrorInfo::Make(ErrorCode::RuntimeError, "update download exceeds the size limit");
        }
        if (!sink(buffer.data(), read)) {
            return ErrorInfo::Make(ErrorCode::IoError, "update download could not be written");
        }
        if (progress) progress(received, hasLength ? total : 0);
    }
    return ErrorInfo::Success();
}

// ---------------------------------------------------------------------------
// SHA-256 (BCrypt / CNG) stream helpers
// ---------------------------------------------------------------------------

bool Sha256StreamInit(AlgorithmHandle& alg, HashHandle& hash) {
    if (BCryptOpenAlgorithmProvider(&alg.handle, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
    if (BCryptCreateHash(alg.handle, &hash.handle, nullptr, 0, nullptr, 0, 0) < 0) return false;
    return true;
}

bool Sha256StreamUpdate(BCRYPT_HASH_HANDLE hash, const uint8_t* data, size_t size) {
    while (size > 0) {
        const ULONG chunk = static_cast<ULONG>(std::min<size_t>(size, 1u * 1024 * 1024));
        if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<uint8_t*>(data)), chunk, 0) < 0) return false;
        data += chunk;
        size -= chunk;
    }
    return true;
}

std::string Sha256StreamFinish(HashHandle& hash) {
    std::array<uint8_t, 32> digest{};
    if (BCryptFinishHash(hash.handle, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) return {};
    return HexEncode(digest.data(), digest.size());
}

// ---------------------------------------------------------------------------
// File-handle helpers for the exclusive staging flow
// ---------------------------------------------------------------------------

struct FileIdentity {
    DWORD volumeSerial = 0;
    DWORD indexHigh = 0;
    DWORD indexLow = 0;
    bool valid = false;
    bool operator==(const FileIdentity& o) const noexcept {
        return valid && o.valid && volumeSerial == o.volumeSerial && indexHigh == o.indexHigh && indexLow == o.indexLow;
    }
};

FileIdentity IdentifyHandle(HANDLE h) noexcept {
    FileIdentity id;
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(h, &info)) {
        id.volumeSerial = info.dwVolumeSerialNumber;
        id.indexHigh = info.nFileIndexHigh;
        id.indexLow = info.nFileIndexLow;
        id.valid = true;
    }
    return id;
}

bool HandleIsReparsePoint(HANDLE h) noexcept {
    BY_HANDLE_FILE_INFORMATION info{};
    return GetFileInformationByHandle(h, &info) && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

// Hashes the whole file through `h` (seeking to the start first). Returns the
// lowercase SHA-256 hex and the byte count; "" on I/O failure.
std::string Sha256HexHandle(HANDLE h, uint64_t* sizeOut) {
    if (sizeOut) *sizeOut = 0;
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(h, zero, nullptr, FILE_BEGIN)) return {};
    AlgorithmHandle alg;
    HashHandle hash;
    if (!Sha256StreamInit(alg, hash)) return {};
    std::vector<uint8_t> buffer(kIoChunkBytes);
    uint64_t total = 0;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr)) return {};
        if (got == 0) break;
        total += got;
        if (!Sha256StreamUpdate(hash.handle, buffer.data(), got)) return {};
    }
    const std::string hex = Sha256StreamFinish(hash);
    if (sizeOut) *sizeOut = total;
    return hex;
}

// Writes every byte through `h`; a short write or an error flips `ok`.
struct HandleWriter {
    HANDLE handle;
    bool ok = true;
    uint64_t written = 0;
    bool Write(const char* data, DWORD size) {
        while (size > 0) {
            DWORD wrote = 0;
            if (!WriteFile(handle, data, size, &wrote, nullptr) || wrote == 0) {
                ok = false;
                return false;
            }
            data += wrote;
            size -= wrote;
            written += wrote;
        }
        return true;
    }
};

// Renames the file behind `h` to a fully qualified `newPath` through the
// handle (the file was created with DELETE access), never replacing anything.
bool RenameByHandle(HANDLE h, const std::wstring& newPath) {
    const size_t bytes = sizeof(FILE_RENAME_INFO) + newPath.size() * sizeof(wchar_t);
    std::vector<BYTE> buffer(bytes, 0);
    auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
    info->ReplaceIfExists = FALSE;
    info->RootDirectory = nullptr;
    info->FileNameLength = static_cast<DWORD>(newPath.size() * sizeof(wchar_t));
    std::memcpy(info->FileName, newPath.c_str(), newPath.size() * sizeof(wchar_t));
    return SetFileInformationByHandle(h, FileRenameInfo, info, static_cast<DWORD>(bytes)) != FALSE;
}

// Security descriptor guard (LocalFree) + builder for the protected DACL used
// by the staging directory and file: SYSTEM / Administrators / current user,
// inheritance disabled on the object itself, container-inherit on the directory.
struct SecurityDescriptorGuard {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    ~SecurityDescriptorGuard() { if (descriptor) LocalFree(descriptor); }
};

bool BuildProtectedSecurityAttributes(bool forDirectory, SECURITY_ATTRIBUTES& sa, SecurityDescriptorGuard& guard, std::string* error) {
    HANDLE rawToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken)) {
        if (error) *error = Win32ErrorMessage("OpenProcessToken failed", GetLastError());
        return false;
    }
    HandleGuard token{ rawToken };
    DWORD size = 0;
    GetTokenInformation(token.handle, TokenUser, nullptr, 0, &size);
    std::vector<BYTE> tokenBuffer(size);
    if (size == 0 || !GetTokenInformation(token.handle, TokenUser, tokenBuffer.data(), size, &size)) {
        if (error) *error = Win32ErrorMessage("GetTokenInformation(TokenUser) failed", GetLastError());
        return false;
    }
    const auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(tokenBuffer.data());
    LPWSTR sidString = nullptr;
    if (!ConvertSidToStringSidW(tokenUser->User.Sid, &sidString)) {
        if (error) *error = Win32ErrorMessage("ConvertSidToStringSid failed", GetLastError());
        return false;
    }
    LocalFreeGuard sidGuard{ sidString };
    std::wstring sddl = forDirectory
        ? L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" + std::wstring(sidString) + L")"
        : L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;" + std::wstring(sidString) + L")";
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
        if (error) *error = Win32ErrorMessage("ConvertStringSecurityDescriptorToSecurityDescriptor failed", GetLastError());
        return false;
    }
    guard.descriptor = descriptor;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = descriptor;
    sa.bInheritHandle = FALSE;
    return true;
}

// Creates every missing component of `dir` with the protected DACL. Existing
// components are left untouched (their ACLs are the user's own).
bool EnsureDirectoryWithProtection(const std::filesystem::path& dir, SECURITY_ATTRIBUTES& sa, std::string* error) {
    std::vector<std::filesystem::path> missing;
    std::filesystem::path current = dir;
    std::error_code ec;
    while (!std::filesystem::exists(current, ec)) {
        missing.push_back(current);
        if (!current.has_parent_path() || current.parent_path() == current) break;
        current = current.parent_path();
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        if (!CreateDirectoryW(it->c_str(), &sa)) {
            const DWORD code = GetLastError();
            if (code != ERROR_ALREADY_EXISTS) {
                if (error) *error = Win32ErrorMessage("CreateDirectoryW failed for the update staging root", code);
                return false;
            }
        }
    }
    return true;
}

// True when `path` itself or any ancestor up to and including `top` (the
// application-controlled part of the tree) is a reparse point (symlink /
// junction / mount point). Directories above `top` are user-profile
// locations the user may legitimately redirect and are not inspected.
bool HasReparsePointInChain(const std::filesystem::path& path, const std::filesystem::path& top, std::filesystem::path* offender) {
    std::filesystem::path current = path;
    for (;;) {
        const DWORD attrs = GetFileAttributesW(current.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
            if (offender) *offender = current;
            return true;
        }
        if (!current.has_parent_path() || current.parent_path() == current) break;
        if (current == top) break;
        current = current.parent_path();
    }
    return false;
}

std::wstring MakeGuidDirectoryName() {
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) return {};
    wchar_t text[64] = {};
    if (!StringFromGUID2(guid, text, 64)) return {};
    std::wstring name(text);
    // "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" -> without braces
    if (name.size() >= 2 && name.front() == L'{' && name.back() == L'}') name = name.substr(1, name.size() - 2);
    return name;
}

bool IsGuidDirectoryName(const std::wstring& name) {
    if (name.size() != 36) return false;
    for (size_t i = 0; i < name.size(); ++i) {
        const wchar_t c = name[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != L'-') return false;
        } else if (!iswxdigit(c)) {
            return false;
        }
    }
    return true;
}

} // namespace

// Grants the staging factory access to StagedInstaller internals.
class StagedInstallerAccess {
public:
    static void InitDirectory(StagedInstaller& s, const std::wstring& dir) { s.dir_ = dir; }
    static void SetPath(StagedInstaller& s, const std::wstring& path) { s.path_ = path; }
    static void SetHandle(StagedInstaller& s, HANDLE h) { s.handle_ = h; }
    static void SetSha256(StagedInstaller& s, const std::string& hex) { s.sha256Hex_ = hex; }
    static void SetFinalized(StagedInstaller& s) { s.finalized_ = true; }
};

// ---------------------------------------------------------------------------
// Semantic version
// ---------------------------------------------------------------------------

bool ParseSemanticVersion(std::string_view text, SemanticVersion& out) {
    out = SemanticVersion{};
    if (text.empty() || text.size() > kMaxVersionTextLength) return false;
    if (text.front() == 'v' || text.front() == 'V') text.remove_prefix(1);
    if (text.empty()) return false;

    // Build metadata starts at the first '+' and may itself contain '-' but
    // never '+'. The prerelease starts at the first '-' of what remains.
    std::string_view coreAndPrerelease = text;
    std::string_view build;
    bool hasBuild = false;
    if (const size_t plus = text.find('+'); plus != std::string_view::npos) {
        coreAndPrerelease = text.substr(0, plus);
        build = text.substr(plus + 1);
        hasBuild = true;
        if (build.find('+') != std::string_view::npos) return false;
    }
    std::string_view core = coreAndPrerelease;
    std::string_view prerelease;
    bool hasPrerelease = false;
    if (const size_t dash = coreAndPrerelease.find('-'); dash != std::string_view::npos) {
        core = coreAndPrerelease.substr(0, dash);
        prerelease = coreAndPrerelease.substr(dash + 1);
        hasPrerelease = true;
    }

    uint32_t parts[3] = {0, 0, 0};
    int count = 0;
    size_t start = 0;
    for (size_t i = 0; i <= core.size(); ++i) {
        if (i == core.size() || core[i] == '.') {
            if (count >= 3) return false;
            if (!ParseCoreNumericPart(core.substr(start, i - start), parts[count])) return false;
            ++count;
            start = i + 1;
        }
    }
    if (count != 3) return false;

    if (hasPrerelease && !ParseIdentifierList(prerelease, false)) return false;
    if (hasBuild && !ParseIdentifierList(build, true)) return false;

    out.major = parts[0];
    out.minor = parts[1];
    out.patch = parts[2];
    out.prerelease.assign(prerelease);
    out.buildMetadata.assign(build);
    out.valid = true;
    return true;
}

namespace {

int ComparePrerelease(const std::string& a, const std::string& b) {
    if (a.empty() && b.empty()) return 0;
    if (a.empty()) return 1;  // release > prerelease
    if (b.empty()) return -1;
    size_t ai = 0, bi = 0;
    while (ai < a.size() && bi < b.size()) {
        size_t ae = a.find('.', ai);
        size_t be = b.find('.', bi);
        if (ae == std::string::npos) ae = a.size();
        if (be == std::string::npos) be = b.size();
        const std::string_view ia(a.data() + ai, ae - ai);
        const std::string_view ib(b.data() + bi, be - bi);
        const bool numA = IsNumericIdentifier(ia);
        const bool numB = IsNumericIdentifier(ib);
        int cmp = 0;
        if (numA && numB) {
            cmp = CompareNumericIdentifiers(ia, ib);
        } else if (numA != numB) {
            cmp = numA ? -1 : 1; // numeric identifiers < alphanumeric
        } else {
            const int c = ia.compare(ib);
            cmp = c < 0 ? -1 : (c > 0 ? 1 : 0);
        }
        if (cmp != 0) return cmp;
        ai = ae + 1;
        bi = be + 1;
    }
    // A larger set of identifiers has higher precedence when all preceding
    // identifiers are equal.
    if (ai < a.size()) return 1;
    if (bi < b.size()) return -1;
    return 0;
}

int CompareUint(uint32_t a, uint32_t b) { return a < b ? -1 : (a > b ? 1 : 0); }

} // namespace

int CompareSemanticVersions(const SemanticVersion& a, const SemanticVersion& b) {
    if (a.valid != b.valid) return a.valid ? 1 : -1;
    if (!a.valid) return 0;
    int cmp = CompareUint(a.major, b.major);
    if (cmp == 0) cmp = CompareUint(a.minor, b.minor);
    if (cmp == 0) cmp = CompareUint(a.patch, b.patch);
    if (cmp == 0) cmp = ComparePrerelease(a.prerelease, b.prerelease);
    return cmp;
}

bool IsNewerVersion(const SemanticVersion& candidate, const SemanticVersion& current) {
    return candidate.valid && CompareSemanticVersions(candidate, current) > 0;
}

std::string ToString(const SemanticVersion& v) {
    std::string s = std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.patch);
    if (!v.prerelease.empty()) s += "-" + v.prerelease;
    return s;
}

const char* ToString(UpdateChannel channel) noexcept {
    return channel == UpdateChannel::Dev ? "dev" : "stable";
}

UpdateChannel UpdateChannelFromString(std::string_view text, UpdateChannel fallback) {
    const std::string lower = ToLowerAscii(std::string(text));
    if (lower == "stable") return UpdateChannel::Stable;
    if (lower == "dev" || lower == "beta") return UpdateChannel::Dev;
    return fallback;
}

const char* ToString(UpdateManifestError error) noexcept {
    switch (error) {
        case UpdateManifestError::None: return "none";
        case UpdateManifestError::Malformed: return "malformed";
        case UpdateManifestError::InvalidVersion: return "invalid_version";
        case UpdateManifestError::ChannelMismatch: return "channel_mismatch";
        case UpdateManifestError::InsecureUrl: return "insecure_url";
        case UpdateManifestError::InvalidHash: return "invalid_hash";
        case UpdateManifestError::InvalidSize: return "invalid_size";
        default: return "unknown";
    }
}

const char* ToString(SignatureStatus status) noexcept {
    switch (status) {
        case SignatureStatus::Valid: return "valid";
        case SignatureStatus::NotSigned: return "not_signed";
        case SignatureStatus::Invalid: return "invalid";
        case SignatureStatus::PublisherMismatch: return "publisher_mismatch";
        case SignatureStatus::PublisherNotConfigured: return "publisher_not_configured";
        case SignatureStatus::Error: return "error";
        default: return "unknown";
    }
}

// ---------------------------------------------------------------------------
// Manifest
// ---------------------------------------------------------------------------

bool IsHttpsUrl(std::string_view url) {
    if (url.size() < 8) return false;
    const char prefix[] = "https://";
    for (size_t i = 0; i < 8; ++i) {
        if (AsciiLower(url[i]) != prefix[i]) return false;
    }
    return true;
}

bool IsValidSha256Hex(std::string_view hex) {
    if (hex.size() != 64) return false;
    for (char c : hex) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

std::string DefaultUpdateManifestUrl(UpdateChannel channel) {
    return std::string("https://raw.githubusercontent.com/super-mortal/MortalSC/updates/")
        + ToString(channel) + "/manifest.json";
}

Result<UpdateManifest> ParseUpdateManifest(
    const std::string& jsonText,
    UpdateChannel expectedChannel,
    std::string* outErrorDetail) {
    auto fail = [&](UpdateManifestError code, const std::string& detail) {
        if (outErrorDetail) *outErrorDetail = detail;
        return Result<UpdateManifest>::Failure(
            ErrorCode::InvalidArgument,
            std::string("manifest:") + ToString(code) + ":" + detail,
            static_cast<int32_t>(code));
    };

    JsonValue root;
    std::string parseError;
    if (!ParseJson(jsonText, root, &parseError) || !root.IsObject()) {
        return fail(UpdateManifestError::Malformed, parseError.empty() ? "not a JSON object" : parseError);
    }
    // The schema marker is mandatory and must be the number 1. A missing,
    // string or differently valued marker is rejected outright: guessing the
    // layout of an unknown manifest is how downgrade / mix-up bugs are born.
    if (const JsonValue* schema = root.Find("schema"); schema && schema->IsNumber()) {
        if (schema->numberVal != 1.0) {
            return fail(UpdateManifestError::Malformed, "unsupported manifest schema " + std::to_string(schema->numberVal));
        }
    } else {
        return fail(UpdateManifestError::Malformed, "manifest schema must be the number 1");
    }

    UpdateManifest manifest;
    manifest.channel = ToLowerAscii(root.GetString("channel"));
    if (manifest.channel.empty()) return fail(UpdateManifestError::Malformed, "missing channel");
    if (manifest.channel != ToString(expectedChannel)) {
        return fail(UpdateManifestError::ChannelMismatch,
                    "manifest channel '" + manifest.channel + "' does not match configured channel '" + ToString(expectedChannel) + "'");
    }

    manifest.version = root.GetString("version");
    SemanticVersion parsedVersion;
    if (!ParseSemanticVersion(manifest.version, parsedVersion)) {
        return fail(UpdateManifestError::InvalidVersion, "version '" + manifest.version + "'");
    }

    const JsonValue* installer = root.Find("installer");
    if (!installer || !installer->IsObject()) return fail(UpdateManifestError::Malformed, "missing installer object");
    manifest.installerUrl = installer->GetString("url");
    if (!IsHttpsUrl(manifest.installerUrl)) {
        return fail(UpdateManifestError::InsecureUrl, "installer url must be https://");
    }
    manifest.sha256 = ToLowerAscii(installer->GetString("sha256"));
    if (!IsValidSha256Hex(manifest.sha256)) {
        return fail(UpdateManifestError::InvalidHash, "sha256 must be 64 hex characters");
    }
    // sizeBytes is optional; when present it must be a positive integer within
    // the download cap and is enforced as both a cap and an exact match.
    if (const JsonValue* size = installer->Find("sizeBytes"); size && !size->IsNull()) {
        if (!size->IsNumber()) {
            return fail(UpdateManifestError::InvalidSize, "sizeBytes must be a number");
        }
        const double value = size->numberVal;
        if (!(value >= 1.0) || value != std::floor(value) || value > static_cast<double>(kUpdateMaxInstallerBytes)) {
            return fail(UpdateManifestError::InvalidSize, "sizeBytes out of range");
        }
        manifest.sizeBytes = static_cast<uint64_t>(value);
        manifest.hasSizeBytes = true;
    }
    manifest.notes = root.GetString("notes");
    manifest.publishedAt = root.GetString("publishedAt");

    if (outErrorDetail) outErrorDetail->clear();
    return Result<UpdateManifest>::Success(std::move(manifest));
}

// ---------------------------------------------------------------------------
// SHA-256 (BCrypt / CNG)
// ---------------------------------------------------------------------------

std::string Sha256Hex(const uint8_t* data, size_t size) {
    AlgorithmHandle alg;
    HashHandle hash;
    if (!Sha256StreamInit(alg, hash)) return {};
    if (size > 0 && !Sha256StreamUpdate(hash.handle, data, size)) return {};
    return Sha256StreamFinish(hash);
}

std::string Sha256HexFile(const std::string& pathUtf8, bool* ok) {
    if (ok) *ok = false;
    const HANDLE h = CreateFileW(Utf8ToWide(pathUtf8).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    HandleGuard guard{ h };
    const std::string hex = Sha256HexHandle(h, nullptr);
    if (ok) *ok = !hex.empty();
    return hex;
}

// ---------------------------------------------------------------------------
// Authenticode (WinVerifyTrust) + publisher pinning
// ---------------------------------------------------------------------------

namespace {

// Extracts the leaf signer certificate of a verified chain. The certificate
// context is owned by the trust state (freed by WTD_STATEACTION_CLOSE), so
// only derived values are copied out.
void ExtractSigner(HANDLE stateData, SignerInfo& signer) {
    CRYPT_PROVIDER_DATA* providerData = WTHelperProvDataFromStateData(stateData);
    if (!providerData) return;
    CRYPT_PROVIDER_SGNR* signerChain = WTHelperGetProvSignerFromChain(providerData, 0, FALSE, 0);
    if (!signerChain) return;
    CRYPT_PROVIDER_CERT* providerCert = WTHelperGetProvCertFromChain(signerChain, 0);
    if (!providerCert || !providerCert->pCert || !providerCert->pCert->pCertInfo) return;
    PCCERT_CONTEXT cert = providerCert->pCert;

    signer.valid = true;
    std::array<BYTE, 32> digest{};
    DWORD digestSize = static_cast<DWORD>(digest.size());
    if (CryptHashCertificate2(BCRYPT_SHA256_ALGORITHM, 0, nullptr, cert->pbCertEncoded, cert->cbCertEncoded, digest.data(), &digestSize)
        && digestSize == digest.size()) {
        signer.thumbprintSha256Hex = HexEncode(digest.data(), digest.size());
    }
    // SubjectPublicKeyInfo: re-encode the decoded struct to DER and hash it.
    DWORD spkiSize = 0;
    if (CryptEncodeObjectEx(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, &cert->pCertInfo->SubjectPublicKeyInfo, 0, nullptr, nullptr, &spkiSize)
        && spkiSize > 0) {
        std::vector<BYTE> spki(spkiSize);
        if (CryptEncodeObjectEx(X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO, &cert->pCertInfo->SubjectPublicKeyInfo, 0, nullptr, spki.data(), &spkiSize)) {
            signer.spkiSha256Hex = Sha256Hex(spki.data(), spkiSize);
        }
    }
    wchar_t commonName[256] = {};
    // CERT_NAME_ATTR_TYPE takes an ANSI OID string even in the wide variant.
    void* commonNameOid = static_cast<void*>(const_cast<char*>(szOID_COMMON_NAME));
    if (CertGetNameStringW(cert, CERT_NAME_ATTR_TYPE, 0, commonNameOid, commonName, 256) > 1) {
        signer.subjectCommonName = WideToUtf8(commonName);
    }
}

// One WinVerifyTrust invocation, run on a worker thread so a trust provider
// that stalls on a system service can never block the caller indefinitely.
struct WintrustCall {
    std::wstring path;
    SignatureVerifyResult result;
    std::mutex mutex;
    std::condition_variable done;
    bool finished = false;

    void Execute() {
        WINTRUST_FILE_INFO fileInfo{};
        fileInfo.cbStruct = sizeof(WINTRUST_FILE_INFO);
        fileInfo.pcwszFilePath = path.c_str();
        fileInfo.hFile = nullptr;
        fileInfo.pgKnownSubject = nullptr;
        WINTRUST_DATA trustData{};
        trustData.cbStruct = sizeof(WINTRUST_DATA);
        trustData.dwUIChoice = WTD_UI_NONE;                 // never show provider UI
        trustData.fdwRevocationChecks = WTD_REVOKE_NONE;
        trustData.dwUnionChoice = WTD_CHOICE_FILE;
        trustData.pFile = &fileInfo;
        trustData.dwStateAction = WTD_STATEACTION_VERIFY;
        trustData.dwUIContext = WTD_UICONTEXT_INSTALL;      // treated like an installer, not an execute prompt
        // Cache-only: the gate never depends on network retrieval (roots and
        // intermediates come from the local stores / the embedded PKCS#7 chain).
        trustData.dwProvFlags = WTD_REVOCATION_CHECK_NONE | WTD_CACHE_ONLY_URL_RETRIEVAL;
        GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
        const HWND noUiWindow = reinterpret_cast<HWND>(INVALID_HANDLE_VALUE);
        SignatureVerifyResult outcome;
        const LONG status = WinVerifyTrust(noUiWindow, &policy, &trustData);
        outcome.hresult = static_cast<int32_t>(status);
        if (status == ERROR_SUCCESS) {
            ExtractSigner(trustData.hWVTStateData, outcome.signer);
            outcome.status = SignatureStatus::Valid;
        } else if (status == TRUST_E_NOSIGNATURE) {
            outcome.status = SignatureStatus::NotSigned;
        } else {
            outcome.status = SignatureStatus::Invalid;
        }
        trustData.dwStateAction = WTD_STATEACTION_CLOSE;
        WinVerifyTrust(noUiWindow, &policy, &trustData);
        std::lock_guard<std::mutex> lock(mutex);
        result = outcome;
        finished = true;
        done.notify_all();
    }
};

// WinVerifyTrust is serialized process-wide: the provider is not documented
// as concurrently callable and a stalled call must not wedge a slot counter.
// Every caller waits at most its own budget for the lock, so a hung provider
// degrades into "busy after timeout" instead of unbounded blocking.
std::timed_mutex g_wintrustMutex;

} // namespace

PublisherPin DefaultPublisherPin() {
    // Intentionally empty until the release code-signing certificate exists.
    // An empty pin rejects every installer (SignatureStatus::PublisherNotConfigured)
    // so local / unsigned builds can never be auto-installed.
    PublisherPin pin;
    return pin;
}

bool SignerMatchesPin(const SignerInfo& signer, const PublisherPin& pin) noexcept {
    if (!signer.valid) return false;
    for (const auto& thumbprint : pin.sha256ThumbprintsHex) {
        if (!thumbprint.empty() && !signer.thumbprintSha256Hex.empty() && AsciiCaseEqual(thumbprint, signer.thumbprintSha256Hex)) {
            return true;
        }
    }
    for (const auto& spki : pin.spkiSha256Hex) {
        if (!spki.empty() && !signer.spkiSha256Hex.empty() && AsciiCaseEqual(spki, signer.spkiSha256Hex)) {
            return true;
        }
    }
    const bool noHashConfigured = pin.sha256ThumbprintsHex.empty() && pin.spkiSha256Hex.empty();
    if (noHashConfigured && !pin.subjectCommonName.empty()) {
        return AsciiCaseEqual(pin.subjectCommonName, signer.subjectCommonName);
    }
    return false;
}

SignatureVerifyResult VerifyAuthenticodeSignature(const std::string& pathUtf8, uint32_t timeoutMs) {
    SignatureVerifyResult result;
    const std::wstring path = Utf8ToWide(pathUtf8);
    if (path.empty()) {
        result.status = SignatureStatus::Error;
        result.hresult = static_cast<int32_t>(E_INVALIDARG);
        return result;
    }
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        // No point in waking the trust provider for a file that is not there.
        result.status = SignatureStatus::Error;
        result.hresult = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        return result;
    }
    if (timeoutMs == 0) timeoutMs = 1;

    // RAII lock: released on every return path below and if thread creation throws.
    std::unique_lock<std::timed_mutex> lock(g_wintrustMutex, std::defer_lock);
    if (!lock.try_lock_for(std::chrono::milliseconds(timeoutMs))) {
        result.status = SignatureStatus::Error;
        result.hresult = HRESULT_FROM_WIN32(ERROR_BUSY);
        result.timedOut = true;
        return result;
    }

    auto call = std::make_shared<WintrustCall>();
    call->path = path;
    std::thread verifierThread;
    try {
        verifierThread = std::thread([call] { call->Execute(); });
    } catch (const std::exception& e) {
        // Out of threads / memory: fail closed, nothing leaks (no detached
        // thread, lock released by the guard).
        result.status = SignatureStatus::Error;
        result.hresult = static_cast<int32_t>(E_FAIL);
        LogWarn(std::string("WinVerifyTrust verifier thread could not be started: ") + e.what());
        return result;
    }

    {
        std::unique_lock<std::mutex> callLock(call->mutex);
        if (!call->done.wait_for(callLock, std::chrono::milliseconds(timeoutMs), [call] { return call->finished; })) {
            // The provider is still running. Keep the thread alive (detached) so
            // it can finish and release the lock holder's resources on its own;
            // the caller already knows the outcome is unusable.
            result.status = SignatureStatus::Error;
            result.hresult = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
            result.timedOut = true;
            verifierThread.detach();
            return result;
        }
    }
    lock.unlock();
    verifierThread.join();
    return call->result;
}

namespace {

// Chain verification followed by the publisher pin. The trust step is
// injectable so the pin logic is unit-testable without a certificate.
SignatureVerifyResult VerifyInstallerSignature(const std::string& pathUtf8, const InstallerVerifyOptions& options) {
    SignatureVerifyResult raw = options.trustOverride
        ? options.trustOverride(Utf8ToWide(pathUtf8))
        : VerifyAuthenticodeSignature(pathUtf8, options.timeoutMs);
    if (raw.status != SignatureStatus::Valid) return raw;
    if (!options.requirePublisher) return raw;
    if (!options.publisher.Configured()) {
        raw.status = SignatureStatus::PublisherNotConfigured;
        raw.hresult = static_cast<int32_t>(E_FAIL);
        return raw;
    }
    if (!SignerMatchesPin(raw.signer, options.publisher)) {
        raw.status = SignatureStatus::PublisherMismatch;
        raw.hresult = static_cast<int32_t>(E_ACCESSDENIED);
        return raw;
    }
    return raw;
}

} // namespace

InstallerVerification VerifyDownloadedInstaller(
    const std::string& installerPathUtf8,
    std::string_view expectedSha256Hex,
    uint32_t signatureTimeoutMs) {
    InstallerVerification verification;
    bool ok = false;
    verification.actualSha256 = Sha256HexFile(installerPathUtf8, &ok);
    std::error_code ec;
    verification.actualSizeBytes = std::filesystem::file_size(PathFromUtf8(installerPathUtf8), ec);
    if (ec) verification.actualSizeBytes = 0;
    std::string expected = ToLowerAscii(std::string(expectedSha256Hex));
    verification.hashMatches = ok && IsValidSha256Hex(expected) && verification.actualSha256 == expected;
    InstallerVerifyOptions options;
    options.timeoutMs = signatureTimeoutMs;
    options.requirePublisher = false; // legacy API: chain-only, see DownloadAndVerifyInstaller()
    if (verification.hashMatches) {
        verification.signature = VerifyInstallerSignature(installerPathUtf8, options);
    } else {
        // Hash mismatch already closes the gate; record why no signature ran.
        verification.signature.status = SignatureStatus::Error;
        verification.signature.hresult = HRESULT_FROM_WIN32(ERROR_CRC);
    }
    return verification;
}

// ---------------------------------------------------------------------------
// Staged installer (exclusive directory, handle-locked, verified before launch)
// ---------------------------------------------------------------------------

StagedInstaller::StagedInstaller(StagedInstaller&& other) noexcept
    : dir_(std::move(other.dir_)), path_(std::move(other.path_)), sha256Hex_(std::move(other.sha256Hex_)),
      handle_(other.handle_), finalized_(other.finalized_) {
    other.handle_ = nullptr;
    other.finalized_ = false;
    other.dir_.clear();
    other.path_.clear();
}

StagedInstaller& StagedInstaller::operator=(StagedInstaller&& other) noexcept {
    if (this != &other) {
        Discard();
        dir_ = std::move(other.dir_);
        path_ = std::move(other.path_);
        sha256Hex_ = std::move(other.sha256Hex_);
        handle_ = other.handle_;
        finalized_ = other.finalized_;
        other.handle_ = nullptr;
        other.finalized_ = false;
        other.dir_.clear();
        other.path_.clear();
    }
    return *this;
}

StagedInstaller::~StagedInstaller() {
    Discard();
}

std::string StagedInstaller::PathUtf8() const {
    return WideToUtf8(path_);
}

bool StagedInstaller::Revalidate() const {
    if (!Valid() || handle_ == nullptr || sha256Hex_.empty()) return false;
    uint64_t size = 0;
    const std::string hex = Sha256HexHandle(static_cast<HANDLE>(handle_), &size);
    return !hex.empty() && hex == sha256Hex_;
}

void StagedInstaller::Discard() noexcept {
    if (handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
    if (!dir_.empty()) {
        std::error_code ec;
        // Only the directory this object created (random GUID name) is removed.
        std::filesystem::remove_all(std::filesystem::path(dir_), ec);
        dir_.clear();
        path_.clear();
    }
    finalized_ = false;
}

void StagedInstaller::Release() noexcept {
    if (handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
    finalized_ = false;
}

std::string DefaultUpdateStagingRootUtf8() {
    std::filesystem::path base;
    PWSTR localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        base = std::filesystem::path(localAppData);
        CoTaskMemFree(localAppData);
    } else {
        wchar_t buffer[MAX_PATH] = {};
        const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, MAX_PATH);
        if (length > 0 && length < MAX_PATH) base = std::filesystem::path(buffer);
    }
    if (base.empty()) {
        std::error_code ec;
        base = std::filesystem::temp_directory_path(ec);
    }
    return PathToUtf8(base / L"MortalSC" / L"update-staging");
}

size_t CleanUpStaleUpdateStagingDirectories(const std::string& stagingRootUtf8) {
    const std::string rootUtf8 = stagingRootUtf8.empty() ? DefaultUpdateStagingRootUtf8() : stagingRootUtf8;
    const std::filesystem::path root = PathFromUtf8(rootUtf8);
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) return 0;
    std::filesystem::path offender;
    if (HasReparsePointInChain(root, root.parent_path(), &offender)) return 0; // never follow a redirected root
    size_t removed = 0;
    for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const std::filesystem::directory_entry entry = *it;
        if (!entry.is_directory(ec)) continue;
        const std::wstring name = entry.path().filename().wstring();
        if (!IsGuidDirectoryName(name)) continue; // only our own GUID-named directories
        std::error_code removeEc;
        const bool gone = std::filesystem::remove_all(entry.path(), removeEc) != static_cast<uintmax_t>(-1)
            && !std::filesystem::exists(entry.path(), removeEc);
        if (gone) {
            ++removed;
        } else {
            // A running installer keeps its executable locked; try again next start.
            LogInfo("Update staging directory still in use, kept for now: " + PathToUtf8(entry.path()));
        }
    }
    return removed;
}

Result<std::shared_ptr<StagedInstaller>> DownloadAndVerifyInstaller(
    const std::string& url,
    const StagedDownloadOptions& options) {
    using StagedResult = Result<std::shared_ptr<StagedInstaller>>;
    auto fail = [](ErrorCode code, std::string message, int32_t hr = 0) {
        return StagedResult::Failure(code, std::move(message), hr);
    };
    auto failManifest = [&](UpdateManifestError code, const std::string& detail) {
        return StagedResult::Failure(ErrorCode::InvalidArgument,
                                     std::string("manifest:") + ToString(code) + ":" + detail,
                                     static_cast<int32_t>(code));
    };

    if (options.cancel && options.cancel->load(std::memory_order_acquire)) {
        return fail(ErrorCode::Cancelled, "update download cancelled");
    }
    const std::string expectedSha256 = ToLowerAscii(options.expectedSha256Hex);
    if (!IsValidSha256Hex(expectedSha256)) {
        return failManifest(UpdateManifestError::InvalidHash, "expected sha256 must be 64 hex characters");
    }
    if (!IsHttpsUrl(url)) {
        return fail(ErrorCode::InvalidArgument, "update URL must be a valid https:// address");
    }
    uint64_t cap = options.maxBytes > 0 ? options.maxBytes : kUpdateMaxInstallerBytes;
    if (options.expectedSizeBytes > 0 && options.expectedSizeBytes < cap) cap = options.expectedSizeBytes;

    std::string rootUtf8 = options.stagingRootUtf8.empty() ? DefaultUpdateStagingRootUtf8() : options.stagingRootUtf8;
    std::filesystem::path root = PathFromUtf8(rootUtf8);
    if (root.is_relative()) {
        return fail(ErrorCode::InvalidArgument, "update staging root must be an absolute path");
    }

    // 1. Staging root with a protected DACL; refuse redirected (reparse) roots.
    SECURITY_ATTRIBUTES dirAttributes{};
    SecurityDescriptorGuard dirDescriptor;
    std::string attributeError;
    if (!BuildProtectedSecurityAttributes(true, dirAttributes, dirDescriptor, &attributeError)) {
        return fail(ErrorCode::IoError, "update staging: " + attributeError);
    }
    SECURITY_ATTRIBUTES fileAttributes{};
    SecurityDescriptorGuard fileDescriptor;
    if (!BuildProtectedSecurityAttributes(false, fileAttributes, fileDescriptor, &attributeError)) {
        return fail(ErrorCode::IoError, "update staging: " + attributeError);
    }
    std::error_code ec;
    if (!EnsureDirectoryWithProtection(root, dirAttributes, &attributeError)) {
        return fail(ErrorCode::IoError, "update staging: " + attributeError);
    }
    std::filesystem::path offender;
    if (HasReparsePointInChain(root, root.parent_path(), &offender)) {
        return fail(ErrorCode::IoError, "update staging root passes through a reparse point: " + PathToUtf8(offender));
    }

    // 2. Fresh exclusive directory per download: a random GUID, never derived
    //    from anything the manifest says. The shared_ptr's destructor removes
    //    the directory on every failure path below.
    const std::wstring guidName = MakeGuidDirectoryName();
    if (guidName.empty()) return fail(ErrorCode::RuntimeError, "could not generate an update staging directory name");
    const std::filesystem::path dir = root / guidName;
    if (!CreateDirectoryW(dir.c_str(), &dirAttributes)) {
        const DWORD code = GetLastError();
        return fail(ErrorCode::IoError, Win32ErrorMessage("could not create the update staging directory", code),
                    static_cast<int32_t>(code));
    }
    auto staged = std::make_shared<StagedInstaller>();
    StagedInstallerAccess::InitDirectory(*staged, dir.wstring());
    if (HasReparsePointInChain(dir, root, &offender)) {
        return fail(ErrorCode::IoError, "update staging directory is a reparse point");
    }

    // 3. Exclusive handle: no share-write / share-delete, so the bytes written
    //    here cannot be rewritten or replaced by another opener while held.
    const std::filesystem::path downloadPath = dir / kStagingDownloadName;
    HANDLE handle = CreateFileW(
        downloadPath.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ, &fileAttributes, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        return fail(ErrorCode::IoError, Win32ErrorMessage("could not create the staged installer file", code),
                    static_cast<int32_t>(code));
    }
    StagedInstallerAccess::SetHandle(*staged, handle);
    StagedInstallerAccess::SetPath(*staged, downloadPath.wstring());
    if (HandleIsReparsePoint(handle)) {
        return fail(ErrorCode::IoError, "staged installer file is a reparse point");
    }

    // 4. Download straight into the handle.
    HandleWriter writer{ handle };
    const auto sink = [&](const char* chunk, DWORD size) { return writer.Write(chunk, size); };
    const ErrorInfo downloadError = options.fetchOverride
        ? options.fetchOverride(url, cap, options.cancel,
                                [&](const char* chunk, uint32_t size) { return sink(chunk, static_cast<DWORD>(size)); },
                                options.progress)
        : HttpGetToSink(url, cap, options.cancel, sink, options.progress);
    if (!downloadError.Ok()) return StagedResult::Failure(downloadError);
    if (!writer.ok || !FlushFileBuffers(handle)) {
        const DWORD code = GetLastError();
        return fail(ErrorCode::IoError, Win32ErrorMessage("staged installer could not be flushed", code),
                    static_cast<int32_t>(code));
    }
    if (options.cancel && options.cancel->load(std::memory_order_acquire)) {
        return fail(ErrorCode::Cancelled, "update download cancelled");
    }
    if (options.expectedSizeBytes > 0 && writer.written != options.expectedSizeBytes) {
        return failManifest(UpdateManifestError::InvalidSize,
                            "downloaded " + std::to_string(writer.written) + " bytes, manifest declares " +
                                std::to_string(options.expectedSizeBytes));
    }

    // 5. Bind the written bytes to the manifest hash through the same handle.
    uint64_t writtenBytes = 0;
    const std::string writtenHex = Sha256HexHandle(handle, &writtenBytes);
    if (writtenHex.empty()) {
        return fail(ErrorCode::IoError, "staged installer could not be hashed");
    }
    if (writtenHex != expectedSha256) {
        return fail(ErrorCode::RuntimeError, "manifest:hash_mismatch:downloaded installer does not match the manifest SHA-256",
                    static_cast<int32_t>(ERROR_CRC));
    }
    const FileIdentity identityBefore = IdentifyHandle(handle);
    if (!identityBefore.valid) {
        const DWORD code = GetLastError();
        return fail(ErrorCode::IoError, Win32ErrorMessage("could not identify the staged installer", code),
                    static_cast<int32_t>(code));
    }

    // 6. Authenticode + publisher pin. The trust provider opens the file by
    //    its own path (its share mode is not under our control), so the
    //    exclusive handle is closed for the call and the file is re-validated
    //    (identity + hash) through a fresh handle afterwards.
    StagedInstallerAccess::SetHandle(*staged, nullptr);
    CloseHandle(handle);
    const SignatureVerifyResult signature = VerifyInstallerSignature(PathToUtf8(downloadPath), options.verify);
    if (signature.status != SignatureStatus::Valid) {
        LogWarn(std::string("Update installer rejected: signature ") + ToString(signature.status) +
                " hr=" + std::to_string(signature.hresult) + " timeout=" + (signature.timedOut ? "1" : "0"));
        return fail(ErrorCode::RuntimeError,
                    std::string("signature:") + ToString(signature.status) + ":hr=" + std::to_string(signature.hresult),
                    signature.hresult);
    }

    // 7. Re-open with a launch-compatible handle (read + delete, share read +
    //    delete so the loader can map the image) and prove it is the same file.
    HANDLE verifyHandle = CreateFileW(
        downloadPath.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, &fileAttributes, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (verifyHandle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        return fail(ErrorCode::IoError, Win32ErrorMessage("could not re-open the staged installer", code),
                    static_cast<int32_t>(code));
    }
    StagedInstallerAccess::SetHandle(*staged, verifyHandle);
    if (HandleIsReparsePoint(verifyHandle) || !(IdentifyHandle(verifyHandle) == identityBefore)) {
        return fail(ErrorCode::RuntimeError, "staged installer was replaced during verification");
    }
    uint64_t verifiedBytes = 0;
    const std::string verifiedHex = Sha256HexHandle(verifyHandle, &verifiedBytes);
    if (verifiedHex.empty() || verifiedHex != expectedSha256 || verifiedBytes != writtenBytes) {
        return fail(ErrorCode::RuntimeError, "staged installer changed during verification");
    }
    if (options.cancel && options.cancel->load(std::memory_order_acquire)) {
        return fail(ErrorCode::Cancelled, "update download cancelled");
    }

    // 8. Only now does an ".exe" exist: rename through the handle inside the
    //    exclusive directory. The handle stays open until launch / discard.
    const std::filesystem::path finalPath = dir / kStagingFinalName;
    if (!RenameByHandle(verifyHandle, finalPath.wstring())) {
        const DWORD code = GetLastError();
        return fail(ErrorCode::IoError, Win32ErrorMessage("could not finalize the staged installer", code),
                    static_cast<int32_t>(code));
    }
    StagedInstallerAccess::SetPath(*staged, finalPath.wstring());
    StagedInstallerAccess::SetSha256(*staged, expectedSha256);
    StagedInstallerAccess::SetFinalized(*staged);
    return StagedResult::Success(std::move(staged));
}

// ---------------------------------------------------------------------------
// WinHTTP transport
// ---------------------------------------------------------------------------

Result<std::string> FetchHttpsText(
    const std::string& url,
    uint64_t maxBytes,
    const std::atomic<bool>* cancel) {
    std::string body;
    const ErrorInfo err = HttpGetToSink(url, maxBytes, cancel, [&](const char* chunk, DWORD size) {
        body.append(chunk, size);
        return true;
    }, nullptr);
    if (!err.Ok()) return Result<std::string>::Failure(err);
    return Result<std::string>::Success(std::move(body));
}

ErrorInfo DownloadHttpsToFile(
    const std::string& url,
    const std::string& destPathUtf8,
    uint64_t maxBytes,
    const DownloadProgressFn& progress,
    const std::atomic<bool>* cancel) {
    if (cancel && cancel->load(std::memory_order_acquire)) {
        return ErrorInfo::Make(ErrorCode::Cancelled, "update download cancelled");
    }
    const std::filesystem::path partPath = PathFromUtf8(destPathUtf8 + ".part");
    const std::filesystem::path destPath = PathFromUtf8(destPathUtf8);
    std::error_code ec;
    std::filesystem::create_directories(destPath.parent_path(), ec);
    // The destination is not touched before the download succeeded: an
    // existing file is replaced only by the final atomic move.

    std::ofstream file(partPath, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
        return ErrorInfo::Make(ErrorCode::IoError, "could not create " + destPathUtf8 + ".part");
    }
    const ErrorInfo err = HttpGetToSink(url, maxBytes, cancel, [&](const char* chunk, DWORD size) {
        file.write(chunk, size);
        return file.good();
    }, progress);
    file.flush();
    const bool writtenOk = file.good();
    file.close();
    if (!writtenOk || file.fail()) {
        std::filesystem::remove(partPath, ec);
        return ErrorInfo::Make(ErrorCode::IoError, "downloaded data could not be written to " + destPathUtf8);
    }
    if (!err.Ok()) {
        std::filesystem::remove(partPath, ec);
        return err;
    }
    // The user may have cancelled during the last read: never move a
    // cancelled transfer into place.
    if (cancel && cancel->load(std::memory_order_acquire)) {
        std::filesystem::remove(partPath, ec);
        return ErrorInfo::Make(ErrorCode::Cancelled, "update download cancelled");
    }
    if (!MoveFileExW(partPath.c_str(), destPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        std::filesystem::remove(partPath, ec);
        return ErrorInfo::Make(ErrorCode::IoError,
                               "could not move the downloaded installer into place (error " + std::to_string(code) + ")",
                               static_cast<int32_t>(code));
    }
    return ErrorInfo::Success();
}

} // namespace mortalsc
