#pragma once

#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.16 native update check (WinHTTP + BCrypt + WinVerifyTrust, no libraries)
//
// Security contract enforced before any installer is launched:
//   1. manifest URL and installer URL must be https:// (plaintext refused);
//   2. manifest channel must equal the configured channel (dev/stable isolated);
//   3. the manifest version must be a strict SemVer 2.0 string (it is never
//      used to build a file path -- staging paths are program-generated);
//   4. the download is written into an exclusive, randomly named, ACL-protected
//      staging directory through a handle that stays open until launch;
//   5. downloaded bytes must match the manifest SHA-256 (and sizeBytes when the
//      manifest declares one) exactly;
//   6. Authenticode verification of the installer must succeed AND the signer
//      must match the pinned MortalSC publisher identity (fail closed).
// Automatic checks are off by default; the user triggers "Check now" or opts in.
// ---------------------------------------------------------------------------

struct SemanticVersion {
    uint32_t major = 0;
    uint32_t minor = 0;
    uint32_t patch = 0;
    std::string prerelease;   // e.g. "beta.1" (optional)
    std::string buildMetadata; // e.g. "build.7" (optional; no precedence)
    bool valid = false;
};

// Strict SemVer 2.0.0: accepts "0.16.0" and an optional leading "v". Rejects
// leading zeros in numeric parts, empty / leading-zero / overlong numeric
// prerelease identifiers, build metadata with characters outside
// [0-9A-Za-z-], whitespace, path separators, control characters and anything
// else the grammar does not allow. Numeric parts are limited to 24 bits each.
bool ParseSemanticVersion(std::string_view text, SemanticVersion& out);
// -1 / 0 / 1 following semver precedence (release > prerelease of same triple;
// prerelease identifiers compared numerically when both numeric -- by decimal
// string length then digits, so arbitrarily long numbers never overflow --
// else lexically). Build metadata never affects precedence.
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
    std::string version;       // "0.16.1" (strict SemVer, validated)
    std::string channel;       // "stable" | "dev"
    std::string installerUrl;  // https://...
    std::string sha256;        // lowercase 64-hex
    uint64_t sizeBytes = 0;    // 0 = manifest declared no size
    bool hasSizeBytes = false; // sizeBytes present and must match the download exactly
    std::string notes;
    std::string publishedAt;   // ISO-8601 as provided
};

enum class UpdateManifestError {
    None,
    Malformed,
    InvalidVersion,
    ChannelMismatch,
    InsecureUrl,
    InvalidHash,
    InvalidSize
};
const char* ToString(UpdateManifestError error) noexcept;

// Parses the manifest JSON for the expected channel. On failure returns
// UpdateManifestError in error.message (prefix "manifest:<code>:<detail>") and
// error.hresult = (int32_t) code.
// Requirements: "schema" must be the number 1 (missing / string / other value
// rejected); "version" strict SemVer; "installer.sha256" 64 hex;
// "installer.sizeBytes" optional but, when present, a positive integer within
// kUpdateMaxInstallerBytes.
Result<UpdateManifest> ParseUpdateManifest(
    const std::string& jsonText,
    UpdateChannel expectedChannel,
    std::string* outErrorDetail = nullptr);

// Default manifest location per channel (overridable in settings; https only).
std::string DefaultUpdateManifestUrl(UpdateChannel channel);
bool IsHttpsUrl(std::string_view url);
bool IsValidSha256Hex(std::string_view hex);

// ---------------------------------------------------------------------------
// Hashing (deterministic, unit-tested)
// ---------------------------------------------------------------------------

using DownloadProgressFn = std::function<void(uint64_t downloadedBytes, uint64_t totalBytes)>;

std::string Sha256Hex(const uint8_t* data, size_t size);
// Streams the file in 1 MiB chunks; ok receives false on I/O failure.
std::string Sha256HexFile(const std::string& pathUtf8, bool* ok);

// ---------------------------------------------------------------------------
// Authenticode (WinVerifyTrust) + publisher pinning
// ---------------------------------------------------------------------------

enum class SignatureStatus {
    Valid,                 // signed, chain verified, signer matches the pinned publisher
    NotSigned,             // TRUST_E_NOSIGNATURE
    Invalid,               // signed but verification failed (bad digest, untrusted root, ...)
    PublisherMismatch,     // chain valid but the signer is not the pinned MortalSC publisher
    PublisherNotConfigured,// no publisher pin compiled in: fail closed
    Error                  // WinVerifyTrust could not run (or did not finish in time)
};
const char* ToString(SignatureStatus status) noexcept;

// Wall-clock budget for one WinVerifyTrust call. The trust provider can block on
// system services; a verification that overruns the budget is reported as
// SignatureStatus::Error so the gate fails closed instead of hanging.
constexpr uint32_t kSignatureVerifyTimeoutMs = 15000;

// Identity of the signer certificate extracted from a successful trust chain.
struct SignerInfo {
    std::string thumbprintSha256Hex; // SHA-256 over the DER certificate
    std::string spkiSha256Hex;       // SHA-256 over the SubjectPublicKeyInfo
    std::string subjectCommonName;   // CN attribute ("" when absent)
    bool valid = false;              // a signer certificate was extracted
};

// The expected MortalSC publisher. The compiled-in default is EMPTY until a
// code-signing certificate exists (see DefaultPublisherPin); an empty pin never
// accepts an installer (SignatureStatus::PublisherNotConfigured).
struct PublisherPin {
    std::vector<std::string> sha256ThumbprintsHex; // accepted signer certificate hashes
    std::vector<std::string> spkiSha256Hex;         // accepted subject public key hashes
    std::string subjectCommonName;                  // used only when no hash is configured
    bool Configured() const noexcept {
        return !sha256ThumbprintsHex.empty() || !spkiSha256Hex.empty() || !subjectCommonName.empty();
    }
};
PublisherPin DefaultPublisherPin();
// Pure: hash (thumbprint / SPKI) match wins; the common name is consulted only
// when the pin carries no hash at all. Case-insensitive on hex / CN.
bool SignerMatchesPin(const SignerInfo& signer, const PublisherPin& pin) noexcept;

struct SignatureVerifyResult {
    SignatureStatus status = SignatureStatus::Error;
    int32_t hresult = 0;       // WinVerifyTrust / Win32 outcome
    bool timedOut = false;
    SignerInfo signer;         // populated when the trust chain validated
};

// Raw Authenticode chain verification with a hard time budget and the pinned
// publisher check applied. Thread-safe; concurrent calls are serialized with a
// bounded wait so a stalled provider can neither hang nor wedge later callers.
// `publisher` is applied after the chain check (see InstallerVerifyOptions).
SignatureVerifyResult VerifyAuthenticodeSignature(
    const std::string& pathUtf8,
    uint32_t timeoutMs = kSignatureVerifyTimeoutMs);

// Replaces the raw trust step in tests (deterministic "valid chain" samples
// without a test certificate in the release trust chain). Production leaves
// it empty and WinVerifyTrust runs.
using TrustVerifyFn = std::function<SignatureVerifyResult(const std::wstring& path)>;

struct InstallerVerifyOptions {
    PublisherPin publisher = DefaultPublisherPin();
    TrustVerifyFn trustOverride;                    // test hook only
    uint32_t timeoutMs = kSignatureVerifyTimeoutMs;
    bool requirePublisher = true;                   // false = chain-only (legacy API)
};

struct InstallerVerification {
    bool hashMatches = false;
    bool sizeMatches = true;      // false only when an expected size was given and differs
    SignatureVerifyResult signature;
    std::string actualSha256;
    uint64_t actualSizeBytes = 0;
    bool SafeToInstall() const noexcept {
        return hashMatches && sizeMatches && signature.status == SignatureStatus::Valid;
    }
};
// Hash + signature gate over an already-verified staging file. Chain-only
// (publisher pin not applied) for backward compatibility of the legacy API;
// the staging path below always applies the pin.
InstallerVerification VerifyDownloadedInstaller(
    const std::string& installerPathUtf8,
    std::string_view expectedSha256Hex,
    uint32_t signatureTimeoutMs = kSignatureVerifyTimeoutMs);

// ---------------------------------------------------------------------------
// Staged installer download (exclusive, random, handle-locked)
// ---------------------------------------------------------------------------

// One downloaded, fully verified installer. The file lives in a randomly named
// (GUID) directory under the staging root, created with a protected DACL
// (SYSTEM / Administrators / current user only, inheritance disabled) and
// checked for reparse points along every ancestor. The staging handle stays
// open from creation until Discard()/Launch() so the verified bytes cannot be
// replaced or rewritten underneath the gate.
class StagedInstaller {
public:
    StagedInstaller() = default;
    ~StagedInstaller();
    StagedInstaller(const StagedInstaller&) = delete;
    StagedInstaller& operator=(const StagedInstaller&) = delete;
    StagedInstaller(StagedInstaller&& other) noexcept;
    StagedInstaller& operator=(StagedInstaller&& other) noexcept;

    bool Valid() const noexcept { return !path_.empty(); }
    // Final installer path (".exe", inside the exclusive directory).
    const std::wstring& Path() const noexcept { return path_; }
    const std::wstring& Directory() const noexcept { return dir_; }
    std::string PathUtf8() const;
    // Re-hashes the staged bytes through the open handle and compares with the
    // hash the gate accepted. Call immediately before launching.
    bool Revalidate() const;
    // True when the staged file is an .exe (download + gate + rename completed).
    bool Finalized() const noexcept { return finalized_; }

    // Delete the staged directory and file (also the destructor's default).
    void Discard() noexcept;
    // Keep the file for a running installer; release the handle. The directory
    // is removed on the next start by CleanUpStaleUpdateStagingDirectories().
    void Release() noexcept;

private:
    friend class StagedInstallerAccess;
    std::wstring dir_;    // exclusive GUID directory
    std::wstring path_;   // current file path inside dir_
    std::string sha256Hex_;  // accepted hash (lowercase)
    void* handle_ = nullptr; // HANDLE kept open from creation until Discard/Release (windows.h not pulled into this header)
    bool finalized_ = false;
};

// Consumes one downloaded chunk; returns false to abort the transfer.
using DownloadChunkSinkFn = std::function<bool(const char*, uint32_t)>;

// Replaces the network transfer in tests: feeds the installer bytes through
// `sink` exactly like the WinHTTP path (several chunks, progress callbacks).
// Production leaves it empty and WinHTTP runs.
using FetchToSinkFn = std::function<ErrorInfo(
    const std::string& url,
    uint64_t maxBytes,
    const std::atomic<bool>* cancel,
    const DownloadChunkSinkFn& sink,
    const DownloadProgressFn& progress)>;

struct StagedDownloadOptions {
    std::string expectedSha256Hex;      // required: manifest sha256 (hex, case-insensitive)
    uint64_t expectedSizeBytes = 0;     // 0 = not declared by the manifest
    uint64_t maxBytes = 0;              // 0 = kUpdateMaxInstallerBytes
    InstallerVerifyOptions verify;      // publisher pin / trust override / timeout
    FetchToSinkFn fetchOverride;        // test hook only
    std::string stagingRootUtf8;        // "" = %LOCALAPPDATA%\MortalSC\update-staging
    DownloadProgressFn progress;
    const std::atomic<bool>* cancel = nullptr;
};

// Root directory holding one random GUID sub-directory per download.
std::string DefaultUpdateStagingRootUtf8();
// Removes GUID-named staging directories left behind by earlier runs (a
// running installer's directory is locked and skipped). Never touches any
// entry that is not a GUID name. Returns the number of directories removed.
size_t CleanUpStaleUpdateStagingDirectories(const std::string& stagingRootUtf8 = std::string());

// Downloads url into a fresh exclusive staging directory and runs the full
// gate (size cap, exact sizeBytes, SHA-256, Authenticode chain, publisher pin)
// before the file is renamed to its final ".exe" name. Any failure cancels the
// transfer, deletes the whole staging directory and returns a Failure whose
// hresult carries the manifest code (UpdateManifestError) or Win32 error.
// The returned StagedInstaller keeps its handle open until Discard()/Release().
Result<std::shared_ptr<StagedInstaller>> DownloadAndVerifyInstaller(
    const std::string& url,
    const StagedDownloadOptions& options);

// ---------------------------------------------------------------------------
// WinHTTP transport (synchronous; call from a worker thread)
// ---------------------------------------------------------------------------

constexpr uint64_t kUpdateMaxManifestBytes = 1ull * 1024 * 1024;    // 1 MiB
constexpr uint64_t kUpdateMaxInstallerBytes = 1024ull * 1024 * 1024; // 1 GiB cap

// GET https url into memory. Refuses non-https URLs (ErrorCode::InvalidArgument).
Result<std::string> FetchHttpsText(
    const std::string& url,
    uint64_t maxBytes = kUpdateMaxManifestBytes,
    const std::atomic<bool>* cancel = nullptr);

// GET https url to destPathUtf8 written to "<dest>.part" then moved into
// place on success. Refuses non-https URLs; aborts when cancel becomes true.
// Legacy helper kept for callers that only need a plain file; the update flow
// uses DownloadAndVerifyInstaller() (exclusive staging + handle lock).
ErrorInfo DownloadHttpsToFile(
    const std::string& url,
    const std::string& destPathUtf8,
    uint64_t maxBytes = kUpdateMaxInstallerBytes,
    const DownloadProgressFn& progress = nullptr,
    const std::atomic<bool>* cancel = nullptr);

} // namespace mortalsc
