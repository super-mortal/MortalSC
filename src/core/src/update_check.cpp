#include "mortalsc/update_check.h"
#include "mortalsc/json_lite.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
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
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>

namespace mortalsc {

namespace {

constexpr uint32_t kMaxVersionPart = 0xFFFFFFu;
constexpr size_t kIoChunkBytes = 1024 * 1024;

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

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

char AsciiLower(char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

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

bool ParseUint32Strict(std::string_view text, uint32_t& out) {
    if (text.empty() || text.size() > 8) return false;
    uint32_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<uint32_t>(c - '0');
    }
    out = value;
    return true;
}

bool IsPrereleaseIdentifierValid(std::string_view id) {
    if (id.empty()) return false;
    bool numeric = true;
    for (char c : id) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-';
        if (!ok) return false;
        if (!(c >= '0' && c <= '9')) numeric = false;
    }
    if (numeric && id.size() > 1 && id.front() == '0') return false; // no leading zeros
    return true;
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
    WinHttpSetTimeouts(session.handle, 10000, 10000, 30000, 30000);

    HInternetHandle connect;
    connect.handle = WinHttpConnect(session.handle, parsed.host.c_str(), parsed.port, 0);
    if (!connect.handle) return WinHttpError("WinHttpConnect");

    HInternetHandle request;
    request.handle = WinHttpOpenRequest(
        connect.handle, L"GET", parsed.pathAndQuery.c_str(), nullptr /*HTTP/1.1*/, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!request.handle) return WinHttpError("WinHttpOpenRequest");
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(request.handle, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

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

} // namespace

// ---------------------------------------------------------------------------
// Semantic version
// ---------------------------------------------------------------------------

bool ParseSemanticVersion(std::string_view text, SemanticVersion& out) {
    out = SemanticVersion{};
    // Build metadata ("+...") carries no precedence and is ignored entirely.
    if (const size_t plus = text.find('+'); plus != std::string_view::npos) text = text.substr(0, plus);
    if (!text.empty() && (text.front() == 'v' || text.front() == 'V')) text.remove_prefix(1);
    if (text.empty()) return false;

    std::string_view core = text;
    std::string_view prerelease;
    if (const size_t dash = text.find('-'); dash != std::string_view::npos) {
        core = text.substr(0, dash);
        prerelease = text.substr(dash + 1);
        if (prerelease.empty()) return false; // "1.2.3-" is not a valid version
    }

    uint32_t parts[3] = {0, 0, 0};
    int count = 0;
    size_t start = 0;
    for (size_t i = 0; i <= core.size(); ++i) {
        if (i == core.size() || core[i] == '.') {
            if (count >= 3) return false;
            uint32_t value = 0;
            if (!ParseUint32Strict(core.substr(start, i - start), value) || value > kMaxVersionPart) return false;
            parts[count++] = value;
            start = i + 1;
        }
    }
    if (count != 3) return false;

    if (!prerelease.empty()) {
        size_t idStart = 0;
        for (size_t i = 0; i <= prerelease.size(); ++i) {
            if (i == prerelease.size() || prerelease[i] == '.') {
                if (!IsPrereleaseIdentifierValid(prerelease.substr(idStart, i - idStart))) return false;
                idStart = i + 1;
            }
        }
    }

    out.major = parts[0];
    out.minor = parts[1];
    out.patch = parts[2];
    out.prerelease.assign(prerelease);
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
        const bool numA = !ia.empty() && ia.find_first_not_of("0123456789") == std::string_view::npos;
        const bool numB = !ib.empty() && ib.find_first_not_of("0123456789") == std::string_view::npos;
        int cmp = 0;
        if (numA && numB) {
            uint64_t va = 0, vb = 0;
            for (char c : ia) va = va * 10 + static_cast<uint64_t>(c - '0');
            for (char c : ib) vb = vb * 10 + static_cast<uint64_t>(c - '0');
            cmp = va < vb ? -1 : (va > vb ? 1 : 0);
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
        default: return "unknown";
    }
}

const char* ToString(SignatureStatus status) noexcept {
    switch (status) {
        case SignatureStatus::Valid: return "valid";
        case SignatureStatus::NotSigned: return "not_signed";
        case SignatureStatus::Invalid: return "invalid";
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
    if (const JsonValue* schema = root.Find("schema"); schema && schema->IsNumber()) {
        if (schema->numberVal != 1.0) {
            return fail(UpdateManifestError::Malformed, "unsupported manifest schema " + std::to_string(schema->numberVal));
        }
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
    if (const JsonValue* size = installer->Find("sizeBytes"); size && size->IsNumber()) {
        if (size->numberVal < 0 || size->numberVal > 1e12) {
            return fail(UpdateManifestError::Malformed, "sizeBytes out of range");
        }
        manifest.sizeBytes = static_cast<uint64_t>(size->numberVal);
    }
    manifest.notes = root.GetString("notes");
    manifest.publishedAt = root.GetString("publishedAt");

    if (outErrorDetail) outErrorDetail->clear();
    return Result<UpdateManifest>::Success(std::move(manifest));
}

// ---------------------------------------------------------------------------
// SHA-256 (BCrypt / CNG)
// ---------------------------------------------------------------------------

namespace {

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

} // namespace

std::string Sha256Hex(const uint8_t* data, size_t size) {
    AlgorithmHandle alg;
    HashHandle hash;
    if (!Sha256StreamInit(alg, hash)) return {};
    if (size > 0 && !Sha256StreamUpdate(hash.handle, data, size)) return {};
    return Sha256StreamFinish(hash);
}

std::string Sha256HexFile(const std::string& pathUtf8, bool* ok) {
    if (ok) *ok = false;
    std::ifstream file(PathFromUtf8(pathUtf8), std::ios::binary);
    if (!file.is_open()) return {};
    AlgorithmHandle alg;
    HashHandle hash;
    if (!Sha256StreamInit(alg, hash)) return {};
    std::vector<uint8_t> buffer(kIoChunkBytes);
    while (file) {
        file.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = file.gcount();
        if (got > 0 && !Sha256StreamUpdate(hash.handle, buffer.data(), static_cast<size_t>(got))) return {};
        if (got <= 0) break;
    }
    if (!file.eof()) return {}; // read error rather than end of file
    const std::string hex = Sha256StreamFinish(hash);
    if (ok) *ok = !hex.empty();
    return hex;
}

// ---------------------------------------------------------------------------
// Authenticode (WinVerifyTrust)
// ---------------------------------------------------------------------------

namespace {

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
        trustData.dwUIContext = WTD_UI_NONE;
        trustData.fdwRevocationChecks = WTD_REVOKE_NONE;
        trustData.dwUnionChoice = WTD_CHOICE_FILE;
        trustData.pFile = &fileInfo;
        trustData.dwStateAction = WTD_STATEACTION_VERIFY;
        // Cache-only: the gate never depends on network retrieval (roots and
        // intermediates come from the local stores / the embedded PKCS#7 chain).
        trustData.dwProvFlags = WTD_REVOCATION_CHECK_NONE | WTD_CACHE_ONLY_URL_RETRIEVAL;
        GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
        const HWND noUiWindow = reinterpret_cast<HWND>(INVALID_HANDLE_VALUE);
        SignatureVerifyResult outcome;
        const LONG status = WinVerifyTrust(noUiWindow, &policy, &trustData);
        outcome.hresult = static_cast<int32_t>(status);
        if (status == ERROR_SUCCESS) {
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

std::atomic<int> g_inflightWintrust{ 0 };

} // namespace

SignatureVerifyResult VerifyAuthenticodeSignature(const std::string& pathUtf8, uint32_t timeoutMs) {
    SignatureVerifyResult result;
    const std::wstring path = Utf8ToWide(pathUtf8);
    if (path.empty()) {
        result.status = SignatureStatus::Error;
        result.hresult = E_INVALIDARG;
        return result;
    }
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        // No point in waking the trust provider for a file that is not there.
        result.status = SignatureStatus::Error;
        result.hresult = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        return result;
    }
    if (g_inflightWintrust.load(std::memory_order_acquire) >= 2) {
        result.status = SignatureStatus::Error;
        result.hresult = HRESULT_FROM_WIN32(ERROR_BUSY);
        return result;
    }
    ++g_inflightWintrust;
    auto call = std::make_shared<WintrustCall>();
    call->path = path;
    // Detached on purpose: a stalled provider thread never blocks shutdown.
    std::thread([call] {
        call->Execute();
        --g_inflightWintrust;
    }).detach();

    std::unique_lock<std::mutex> lock(call->mutex);
    if (!call->done.wait_for(lock, std::chrono::milliseconds(timeoutMs), [call] { return call->finished; })) {
        result.status = SignatureStatus::Error;
        result.hresult = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        result.timedOut = true;
        return result;
    }
    return call->result;
}

InstallerVerification VerifyDownloadedInstaller(
    const std::string& installerPathUtf8,
    std::string_view expectedSha256Hex,
    uint32_t signatureTimeoutMs) {
    InstallerVerification verification;
    bool ok = false;
    verification.actualSha256 = Sha256HexFile(installerPathUtf8, &ok);
    std::string expected = ToLowerAscii(std::string(expectedSha256Hex));
    verification.hashMatches = ok && IsValidSha256Hex(expected) && verification.actualSha256 == expected;
    if (verification.hashMatches) {
        verification.signature = VerifyAuthenticodeSignature(installerPathUtf8, signatureTimeoutMs);
    } else {
        // Hash mismatch already closes the gate; record why no signature ran.
        verification.signature.status = SignatureStatus::Error;
        verification.signature.hresult = HRESULT_FROM_WIN32(ERROR_CRC);
    }
    return verification;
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
    if (std::filesystem::exists(destPath, ec)) {
        std::filesystem::remove(destPath, ec);
    }

    std::ofstream file(partPath, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
        return ErrorInfo::Make(ErrorCode::IoError, "could not create " + destPathUtf8 + ".part");
    }
    const ErrorInfo err = HttpGetToSink(url, maxBytes, cancel, [&](const char* chunk, DWORD size) {
        file.write(chunk, size);
        return file.good();
    }, progress);
    file.close();
    if (!err.Ok()) {
        std::filesystem::remove(partPath, ec);
        return err;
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
