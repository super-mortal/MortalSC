#pragma once

#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.16 native update check (WinHTTP + BCrypt + WinVerifyTrust, no libraries)
//
// Security contract enforced before any installer is launched:
//   1. manifest URL and installer URL must be https:// (plaintext refused);
//   2. manifest channel must equal the configured channel (dev/stable isolated);
//   3. downloaded bytes must match the manifest SHA-256 exactly;
//   4. Authenticode verification of the installer must succeed (signed + valid).
// Automatic checks are off by default; the user triggers "Check now" or opts in.
// ---------------------------------------------------------------------------

struct SemanticVersion {
    uint32_t major = 0;
    uint32_t minor = 0;
    uint32_t patch = 0;
    std::string prerelease; // e.g. "beta.1" (optional)
    bool valid = false;
};

// Accepts "0.16.0", "v0.16.1", "0.16.0-beta.1". Rejects negative / overflow /
// garbage suffixes. Numeric parts are limited to 24 bits each.
bool ParseSemanticVersion(std::string_view text, SemanticVersion& out);
// -1 / 0 / 1 following semver precedence (release > prerelease of same triple;
// prerelease identifiers compared numerically when both numeric, else lexically).
int CompareSemanticVersions(const SemanticVersion& a, const SemanticVersion& b);
bool IsNewerVersion(const SemanticVersion& candidate, const SemanticVersion& current);
std::string ToString(const SemanticVersion& v);

enum class UpdateChannel {
    Stable = 0,
    Dev
};
const char* ToString(UpdateChannel channel) noexcept;
// Accepts "stable" / "dev" (case-insensitive; "beta" aliases dev). Anything else returns fallback.
UpdateChannel UpdateChannelFromString(std::string_view text, UpdateChannel fallback = UpdateChannel::Stable);

struct UpdateManifest {
    std::string version;       // "0.16.1"
    std::string channel;       // "stable" | "dev"
    std::string installerUrl;  // https://...
    std::string sha256;        // lowercase 64-hex
    uint64_t sizeBytes = 0;
    std::string notes;
    std::string publishedAt;   // ISO-8601 as provided
};

enum class UpdateManifestError {
    None,
    Malformed,
    InvalidVersion,
    ChannelMismatch,
    InsecureUrl,
    InvalidHash
};
const char* ToString(UpdateManifestError error) noexcept;

// Parses the manifest JSON for the expected channel. On failure returns
// UpdateManifestError in error.message (prefix "manifest:<code>:<detail>").
Result<UpdateManifest> ParseUpdateManifest(
    const std::string& jsonText,
    UpdateChannel expectedChannel,
    std::string* outErrorDetail = nullptr);

// Default manifest location per channel (overridable in settings; https only).
std::string DefaultUpdateManifestUrl(UpdateChannel channel);
bool IsHttpsUrl(std::string_view url);
bool IsValidSha256Hex(std::string_view hex);

// ---------------------------------------------------------------------------
// Hashing & signature verification (deterministic, unit-tested)
// ---------------------------------------------------------------------------

std::string Sha256Hex(const uint8_t* data, size_t size);
// Streams the file in 1 MiB chunks; ok receives false on I/O failure.
std::string Sha256HexFile(const std::string& pathUtf8, bool* ok);

enum class SignatureStatus {
    Valid,      // signed and chain verified
    NotSigned,  // TRUST_E_NOSIGNATURE
    Invalid,    // signed but verification failed
    Error       // WinVerifyTrust could not run (or did not finish in time)
};
const char* ToString(SignatureStatus status) noexcept;

// Wall-clock budget for one WinVerifyTrust call. The trust provider can block on
// system services; a verification that overruns the budget is reported as
// SignatureStatus::Error so the gate fails closed instead of hanging.
constexpr uint32_t kSignatureVerifyTimeoutMs = 15000;

struct SignatureVerifyResult {
    SignatureStatus status = SignatureStatus::Error;
    int32_t hresult = 0;
    bool timedOut = false;
};
// Authenticode verification with a hard time budget. Thread-safe; at most two
// verifications run concurrently, further callers fail closed with ERROR_BUSY.
SignatureVerifyResult VerifyAuthenticodeSignature(
    const std::string& pathUtf8,
    uint32_t timeoutMs = kSignatureVerifyTimeoutMs);

struct InstallerVerification {
    bool hashMatches = false;
    SignatureVerifyResult signature;
    std::string actualSha256;
    bool SafeToInstall() const noexcept {
        return hashMatches && signature.status == SignatureStatus::Valid;
    }
};
// Hash + signature gate over a downloaded installer. The signature step runs
// only when the hash matches (a mismatch already closes the gate).
InstallerVerification VerifyDownloadedInstaller(
    const std::string& installerPathUtf8,
    std::string_view expectedSha256Hex,
    uint32_t signatureTimeoutMs = kSignatureVerifyTimeoutMs);

// ---------------------------------------------------------------------------
// WinHTTP transport (synchronous; call from a worker thread)
// ---------------------------------------------------------------------------

constexpr uint64_t kUpdateMaxManifestBytes = 1ull * 1024 * 1024;    // 1 MiB
constexpr uint64_t kUpdateMaxInstallerBytes = 1024ull * 1024 * 1024; // 1 GiB cap

using DownloadProgressFn = std::function<void(uint64_t downloadedBytes, uint64_t totalBytes)>;

// GET https url into memory. Refuses non-https URLs (ErrorCode::InvalidArgument).
Result<std::string> FetchHttpsText(
    const std::string& url,
    uint64_t maxBytes = kUpdateMaxManifestBytes,
    const std::atomic<bool>* cancel = nullptr);

// GET https url to destPathUtf8 (written to "<dest>.part" then moved into
// place on success). Refuses non-https URLs; aborts when cancel becomes true.
ErrorInfo DownloadHttpsToFile(
    const std::string& url,
    const std::string& destPathUtf8,
    uint64_t maxBytes = kUpdateMaxInstallerBytes,
    const DownloadProgressFn& progress = nullptr,
    const std::atomic<bool>* cancel = nullptr);

} // namespace mortalsc
