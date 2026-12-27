#include "mortalsc/recovery.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/mp4_duration.h"
#include "mortalsc/wav_writer.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <vector>

namespace mortalsc {

namespace {

int64_t NowUnixSec() {
    return static_cast<int64_t>(std::time(nullptr));
}

std::filesystem::path UniqueRecoveredPath(const std::filesystem::path& desired) {
    std::error_code ec;
    if (!std::filesystem::exists(desired, ec)) {
        return desired;
    }
    const std::filesystem::path parent = desired.parent_path();
    const std::wstring stem = desired.stem().wstring();
    const std::wstring ext = desired.extension().wstring();
    for (int i = 2; i < 10000; ++i) {
        const std::filesystem::path candidate =
            parent / (stem + L"_recovered" + std::to_wstring(i) + ext);
        if (!std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }
    return desired;
}

std::string ReadAllText(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

bool IsValidJournalPath(
    const std::string& raw,
    const char* which,
    std::filesystem::path& normalized,
    std::string& error)
{
    if (raw.empty()) {
        error = std::string("Recovery journal is missing ") + which + " path.";
        return false;
    }
    if (raw.find('\0') != std::string::npos) {
        error = std::string("Recovery journal ") + which + " path contains an invalid character.";
        return false;
    }
    if (raw.size() >= 2 &&
        ((raw[0] == '\\' && raw[1] == '\\') || (raw[0] == '/' && raw[1] == '/'))) {
        error = std::string("Recovery journal ") + which + " path must not be a UNC or device path.";
        return false;
    }
    if (raw.back() == '\\' || raw.back() == '/') {
        error = std::string("Recovery journal ") + which + " path must name a file or directory.";
        return false;
    }
    const std::filesystem::path p = PathFromUtf8(raw);
    const std::wstring rootName = p.root_name().wstring();
    const bool driveLetter =
        (rootName.size() == 2) &&
        (((rootName[0] >= L'A' && rootName[0] <= L'Z') ||
          (rootName[0] >= L'a' && rootName[0] <= L'z'))) &&
        rootName[1] == L':';
    if (!driveLetter || p.root_directory().empty()) {
        error = std::string("Recovery journal ") + which + " path must be an absolute drive path.";
        return false;
    }
    for (const auto& part : p) {
        if (part == L"..") {
            error = std::string("Recovery journal ") + which + " path must not contain '..'.";
            return false;
        }
    }
    normalized = p.lexically_normal();
    return true;
}

// Validates journal paths against the recorder's invariant: staging is the
// sibling "<output>.partial" of the final output, both absolute local drive
// paths without traversal components or UNC/device prefixes.
bool ValidateRecoveryJournalPaths(const RecoveryJournal& journal, std::string& error) {
    std::filesystem::path outPath;
    std::filesystem::path stagingPath;
    if (!IsValidJournalPath(journal.outputPath, "output", outPath, error)) return false;
    if (!IsValidJournalPath(journal.stagingPath, "staging", stagingPath, error)) return false;
    if (!outPath.has_filename() || outPath.parent_path().empty() ||
        outPath.parent_path() == outPath.root_path()) {
        error = "Recovery journal output path must be a non-root path.";
        return false;
    }
    std::wstring ext = outPath.extension().wstring();
    for (auto& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    if (ext == L".partial") {
        error = "Recovery journal output path must not end with .partial.";
        return false;
    }
    if (stagingPath.parent_path() != outPath.parent_path()) {
        error = "Recovery journal staging and output paths must share the same parent directory.";
        return false;
    }
    if (stagingPath.wstring() != outPath.wstring() + L".partial") {
        error = "Recovery journal staging path must be the output path plus .partial.";
        return false;
    }
    return true;
}

bool IsSafeProjectRelativePath(const std::string& rel) {
    if (rel.empty()) return false;
    if (rel.find(':') != std::string::npos) return false;
    const std::filesystem::path p = PathFromUtf8(rel);
    if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) return false;
    for (const auto& part : p) {
        if (part == L"..") return false;
    }
    return true;
}

} // namespace

bool PatchFmp4MovieDurationIfZero(
    const std::string& filePathUtf8,
    double durationSec,
    std::string* error)
{
    Mp4DurationFinalizeResult fin =
        FinalizeMp4ContainerDurations(filePathUtf8, durationSec, true);
    if (!fin.success) {
        if (error) *error = fin.error.empty() ? "MP4 duration finalization failed." : fin.error;
        return false;
    }
    return true;
}

const char* ToString(RecoveryJournalState state) noexcept {
    switch (state) {
        case RecoveryJournalState::Recording: return "recording";
        case RecoveryJournalState::Finalized: return "finalized";
        case RecoveryJournalState::Recovering: return "recovering";
        case RecoveryJournalState::Recovered: return "recovered";
        case RecoveryJournalState::Failed: return "failed";
    }
    return "recording";
}

bool ParseRecoveryJournalState(const std::string& text, RecoveryJournalState& out) noexcept {
    if (text == "recording") { out = RecoveryJournalState::Recording; return true; }
    if (text == "finalized") { out = RecoveryJournalState::Finalized; return true; }
    if (text == "recovering") { out = RecoveryJournalState::Recovering; return true; }
    if (text == "recovered") { out = RecoveryJournalState::Recovered; return true; }
    if (text == "failed") { out = RecoveryJournalState::Failed; return true; }
    return false;
}

void FrameIntervalHistogram::Reset() {
    samples_.clear();
    totalSamples_ = 0;
}

void FrameIntervalHistogram::AddIntervalMs(double intervalMs) {
    if (!std::isfinite(intervalMs) || intervalMs < 0.0) {
        return;
    }
    ++totalSamples_;
    if (samples_.size() < kMaxSamples) {
        samples_.push_back(intervalMs);
    } else {
        // Deterministic reservoir replacement keeps memory bounded for multi-hour recordings.
        const size_t idx = static_cast<size_t>((totalSamples_ - 1) % kMaxSamples);
        samples_[idx] = intervalMs;
    }
}

FrameIntervalSummary FrameIntervalHistogram::Summarize() const {
    return SummarizeFrameIntervalsMs(samples_);
}

FrameIntervalSummary SummarizeFrameIntervalsMs(std::vector<double> samplesMs) {
    FrameIntervalSummary s{};
    samplesMs.erase(
        std::remove_if(samplesMs.begin(), samplesMs.end(), [](double v) {
            return !std::isfinite(v) || v < 0.0;
        }),
        samplesMs.end());
    s.sampleCount = static_cast<uint64_t>(samplesMs.size());
    if (samplesMs.empty()) {
        return s;
    }
    std::sort(samplesMs.begin(), samplesMs.end());
    auto percentile = [&](double p) -> double {
        if (samplesMs.empty()) return 0.0;
        const double pos = p * static_cast<double>(samplesMs.size() - 1);
        const size_t lo = static_cast<size_t>(std::floor(pos));
        const size_t hi = static_cast<size_t>(std::ceil(pos));
        const double frac = pos - static_cast<double>(lo);
        return samplesMs[lo] * (1.0 - frac) + samplesMs[hi] * frac;
    };
    s.p50Ms = percentile(0.50);
    s.p90Ms = percentile(0.90);
    s.p95Ms = percentile(0.95);
    s.p99Ms = percentile(0.99);
    s.maxMs = samplesMs.back();
    double sum = 0.0;
    for (double v : samplesMs) sum += v;
    s.avgMs = sum / static_cast<double>(samplesMs.size());
    return s;
}

std::string MakeRecoveryJournalPath(const std::string& recoveryDirUtf8, const std::string& sessionId) {
    std::string safeId;
    safeId.reserve(sessionId.size());
    for (unsigned char c : sessionId) {
        if (std::isalnum(c) || c == '-' || c == '_') {
            safeId.push_back(static_cast<char>(c));
        } else {
            safeId.push_back('_');
        }
    }
    if (safeId.empty()) {
        safeId = "session";
    }
    return PathToUtf8(PathFromUtf8(recoveryDirUtf8) / PathFromUtf8(safeId + ".journal.json"));
}

bool IsUnfinishedRecoveryJournal(const RecoveryJournal& journal) noexcept {
    return journal.state == RecoveryJournalState::Recording ||
           journal.state == RecoveryJournalState::Recovering;
}

std::string SerializeRecoveryJournalJson(const RecoveryJournal& journal) {
    JsonValue root = JsonValue::MakeObject();
    root["schemaVersion"] = JsonValue::MakeNumber(journal.schemaVersion);
    root["sessionId"] = JsonValue::MakeString(journal.sessionId);
    root["state"] = JsonValue::MakeString(ToString(journal.state));
    root["projectMode"] = JsonValue::MakeBool(journal.projectMode);
    root["minimalMode"] = JsonValue::MakeBool(journal.minimalMode);
    root["outputPath"] = JsonValue::MakeString(journal.outputPath);
    root["stagingPath"] = JsonValue::MakeString(journal.stagingPath);
    root["startedUnixSec"] = JsonValue::MakeNumber(static_cast<double>(journal.startedUnixSec));
    root["updatedUnixSec"] = JsonValue::MakeNumber(static_cast<double>(journal.updatedUnixSec));
    root["heartbeatUnixSec"] = JsonValue::MakeNumber(static_cast<double>(journal.heartbeatUnixSec));
    root["activeDuration100ns"] = JsonValue::MakeNumber(static_cast<double>(journal.activeDuration100ns));
    root["framesArrived"] = JsonValue::MakeNumber(static_cast<double>(journal.framesArrived));
    root["framesEncoded"] = JsonValue::MakeNumber(static_cast<double>(journal.framesEncoded));
    root["framesDropped"] = JsonValue::MakeNumber(static_cast<double>(journal.framesDropped));
    root["width"] = JsonValue::MakeNumber(static_cast<double>(journal.width));
    root["height"] = JsonValue::MakeNumber(static_cast<double>(journal.height));
    root["fps"] = JsonValue::MakeNumber(static_cast<double>(journal.fps));
    root["codec"] = JsonValue::MakeString(journal.codec);
    JsonValue fi = JsonValue::MakeObject();
    fi["sampleCount"] = JsonValue::MakeNumber(static_cast<double>(journal.frameIntervals.sampleCount));
    fi["p50Ms"] = JsonValue::MakeNumber(journal.frameIntervals.p50Ms);
    fi["p90Ms"] = JsonValue::MakeNumber(journal.frameIntervals.p90Ms);
    fi["p95Ms"] = JsonValue::MakeNumber(journal.frameIntervals.p95Ms);
    fi["p99Ms"] = JsonValue::MakeNumber(journal.frameIntervals.p99Ms);
    fi["maxMs"] = JsonValue::MakeNumber(journal.frameIntervals.maxMs);
    fi["avgMs"] = JsonValue::MakeNumber(journal.frameIntervals.avgMs);
    root["frameIntervals"] = std::move(fi);
    return SerializeJson(root, 2);
}

Result<RecoveryJournal> ParseRecoveryJournalJson(const std::string& jsonText) {
    JsonValue root;
    std::string err;
    if (!ParseJson(jsonText, root, &err) || !root.IsObject()) {
        return Result<RecoveryJournal>::Failure(
            ErrorCode::InvalidArgument, "Invalid recovery journal JSON: " + err);
    }
    int64_t schema = 1;
    if (const JsonValue* sv = root.Find("schemaVersion")) {
        if (!sv->IsNumber() || !std::isfinite(sv->numberVal) ||
            !TryNumberToInt64(sv->numberVal, schema)) {
            char buf[64];
            const double shown = sv->IsNumber() ? sv->numberVal : 0.0;
            std::snprintf(buf, sizeof(buf), "%.17g", shown);
            std::string diag = sv->IsNumber()
                ? std::string("non-integer value ") + buf
                : std::string("non-numeric value");
            return Result<RecoveryJournal>::Failure(
                ErrorCode::InvalidArgument,
                "Invalid recovery journal schemaVersion: " + diag + ".");
        }
    }
    if (schema > 1) {
        return Result<RecoveryJournal>::Failure(
            ErrorCode::SchemaUnsupported,
            "Recovery journal was created by a newer client (schemaVersion " +
                std::to_string(schema) + ").");
    }
    if (schema < 1) {
        return Result<RecoveryJournal>::Failure(
            ErrorCode::InvalidArgument,
            "Invalid recovery journal schemaVersion " + std::to_string(schema) + ".");
    }
    RecoveryJournal j{};
    j.schemaVersion = static_cast<int>(schema);
    j.sessionId = root.GetString("sessionId", {});
    if (j.sessionId.empty()) {
        return Result<RecoveryJournal>::Failure(
            ErrorCode::InvalidArgument, "Recovery journal is missing sessionId.");
    }
    if (!ParseRecoveryJournalState(root.GetString("state", "recording"), j.state)) {
        return Result<RecoveryJournal>::Failure(
            ErrorCode::InvalidArgument, "Recovery journal has invalid state.");
    }
    j.projectMode = root.GetBool("projectMode", false);
    j.minimalMode = root.GetBool("minimalMode", !j.projectMode);
    j.outputPath = root.GetString("outputPath", {});
    j.stagingPath = root.GetString("stagingPath", {});
    j.startedUnixSec = root.GetInt("startedUnixSec", 0);
    j.updatedUnixSec = root.GetInt("updatedUnixSec", 0);
    j.heartbeatUnixSec = root.GetInt("heartbeatUnixSec", 0);
    j.activeDuration100ns = root.GetInt("activeDuration100ns", 0);
    j.framesArrived = static_cast<uint64_t>(std::max<int64_t>(0, root.GetInt("framesArrived", 0)));
    j.framesEncoded = static_cast<uint64_t>(std::max<int64_t>(0, root.GetInt("framesEncoded", 0)));
    j.framesDropped = static_cast<uint64_t>(std::max<int64_t>(0, root.GetInt("framesDropped", 0)));
    j.width = static_cast<uint32_t>(std::max<int64_t>(0, root.GetInt("width", 0)));
    j.height = static_cast<uint32_t>(std::max<int64_t>(0, root.GetInt("height", 0)));
    j.fps = static_cast<uint32_t>(std::max<int64_t>(0, root.GetInt("fps", 0)));
    j.codec = root.GetString("codec", "h264");
    if (const JsonValue* fi = root.Find("frameIntervals"); fi && fi->IsObject()) {
        j.frameIntervals.sampleCount = static_cast<uint64_t>(std::max<int64_t>(0, fi->GetInt("sampleCount", 0)));
        j.frameIntervals.p50Ms = fi->GetNumber("p50Ms", 0.0);
        j.frameIntervals.p90Ms = fi->GetNumber("p90Ms", 0.0);
        j.frameIntervals.p95Ms = fi->GetNumber("p95Ms", 0.0);
        j.frameIntervals.p99Ms = fi->GetNumber("p99Ms", 0.0);
        j.frameIntervals.maxMs = fi->GetNumber("maxMs", 0.0);
        j.frameIntervals.avgMs = fi->GetNumber("avgMs", 0.0);
    }
    return Result<RecoveryJournal>::Success(std::move(j));
}

ErrorInfo WriteRecoveryJournal(const std::string& recoveryDirUtf8, const RecoveryJournal& journal) {
    if (recoveryDirUtf8.empty() || journal.sessionId.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Invalid recovery journal path or session id.");
    }
    ErrorInfo dirErr = EnsureDirectoryExists(recoveryDirUtf8);
    if (!dirErr.Ok()) return dirErr;
    return WriteLocalTextFileUtf8(
        MakeRecoveryJournalPath(recoveryDirUtf8, journal.sessionId),
        SerializeRecoveryJournalJson(journal));
}

Result<RecoveryJournal> ReadRecoveryJournal(const std::string& pathUtf8) {
    const std::filesystem::path p = PathFromUtf8(pathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(p, ec) || !std::filesystem::is_regular_file(p, ec)) {
        return Result<RecoveryJournal>::Failure(
            ErrorCode::IoError, "Recovery journal not found: " + pathUtf8);
    }
    const std::string text = ReadAllText(p);
    if (text.empty()) {
        return Result<RecoveryJournal>::Failure(
            ErrorCode::InvalidArgument, "Recovery journal is empty or unreadable.");
    }
    return ParseRecoveryJournalJson(text);
}

Result<std::vector<RecoveryJournal>> ScanUnfinishedSessions(
    const std::string& recoveryDirUtf8,
    size_t* corruptCount,
    std::vector<std::string>* diagnostics)
{
    std::vector<RecoveryJournal> out;
    if (corruptCount) *corruptCount = 0;
    if (recoveryDirUtf8.empty()) {
        return Result<std::vector<RecoveryJournal>>::Success(std::move(out));
    }
    const std::filesystem::path dir = PathFromUtf8(recoveryDirUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return Result<std::vector<RecoveryJournal>>::Success(std::move(out));
    }
    std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) {
        return Result<std::vector<RecoveryJournal>>::Failure(
            ErrorCode::IoError, "Unable to scan recovery directory: " + ec.message());
    }
    size_t corrupt = 0;
    for (const auto& entry : it) {
        std::error_code fEc;
        if (!entry.is_regular_file(fEc) || fEc) continue;
        const std::string name = PathToUtf8(entry.path().filename());
        if (name.size() < 13 || name.substr(name.size() - 13) != ".journal.json") {
            continue;
        }
        auto parsed = ReadRecoveryJournal(PathToUtf8(entry.path()));
        if (!parsed.Ok()) {
            ++corrupt;
            if (diagnostics) {
                diagnostics->push_back(name + ": " + parsed.error.message);
            }
            continue;
        }
        if (IsUnfinishedRecoveryJournal(parsed.value)) {
            out.push_back(std::move(parsed.value));
        }
    }
    if (corruptCount) *corruptCount = corrupt;
    std::sort(out.begin(), out.end(), [](const RecoveryJournal& a, const RecoveryJournal& b) {
        if (a.updatedUnixSec != b.updatedUnixSec) return a.updatedUnixSec > b.updatedUnixSec;
        return a.sessionId < b.sessionId;
    });
    return Result<std::vector<RecoveryJournal>>::Success(std::move(out));
}

ErrorInfo RemoveRecoveryJournal(const std::string& recoveryDirUtf8, const std::string& sessionId) {
    if (recoveryDirUtf8.empty() || sessionId.empty()) {
        return ErrorInfo::Success();
    }
    std::error_code ec;
    std::filesystem::remove(PathFromUtf8(MakeRecoveryJournalPath(recoveryDirUtf8, sessionId)), ec);
    return ec ? ErrorInfo::Make(ErrorCode::IoError, "Failed to remove recovery journal: " + ec.message())
              : ErrorInfo::Success();
}

Fmp4ScanResult ScanFmp4CompleteFragmentsBuffer(const uint8_t* data, size_t size) {
    Fmp4ScanResult r{};
    r.fileSizeBytes = static_cast<uint64_t>(size);
    if (!data || size == 0) {
        return r;
    }
    size_t pos = 0;
    bool pendingMoof = false;
    while (pos + 8 <= size) {
        uint32_t size32 = 0;
        std::memcpy(&size32, data + pos, 4);
        size32 = ((size32 & 0xFFu) << 24) | ((size32 & 0xFF00u) << 8) |
                 ((size32 >> 8) & 0xFF00u) | ((size32 >> 24) & 0xFFu);
        const char* type = reinterpret_cast<const char*>(data + pos + 4);
        uint64_t boxSize = size32;
        size_t headerSize = 8;
        if (size32 == 1) {
            if (pos + 16 > size) break;
            uint64_t large = 0;
            for (int i = 0; i < 8; ++i) {
                large = (large << 8) | data[pos + 8 + static_cast<size_t>(i)];
            }
            boxSize = large;
            headerSize = 16;
        } else if (size32 == 0) {
            boxSize = static_cast<uint64_t>(size - pos);
        }
        if (boxSize < headerSize) {
            r.parseError = true;
            break;
        }
        const uint64_t boxEnd = static_cast<uint64_t>(pos) + boxSize;
        if (boxEnd > static_cast<uint64_t>(size)) {
            break; // incomplete trailing box
        }
        const bool isMoof = std::memcmp(type, "moof", 4) == 0;
        const bool isMdat = std::memcmp(type, "mdat", 4) == 0;
        if (isMoof) {
            ++r.moofCount;
            pendingMoof = true;
        } else if (isMdat && pendingMoof) {
            pendingMoof = false;
            ++r.completeFragments;
            r.validEndBytes = boxEnd;
        } else if (!pendingMoof) {
            // Keep metadata/top-level boxes only when no fragment is pending.
            r.validEndBytes = boxEnd;
        }
        pos = static_cast<size_t>(boxEnd);
    }
    if (pos < size) {
        // Trailing incomplete bytes exist.
        r.needsTruncation = true;
    }
    if (r.validEndBytes < r.fileSizeBytes) {
        r.needsTruncation = true;
    }
    return r;
}

Result<Fmp4ScanResult> ScanFmp4CompleteFragments(const std::string& filePathUtf8) {
    const std::filesystem::path p = PathFromUtf8(filePathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(p, ec) || !std::filesystem::is_regular_file(p, ec)) {
        return Result<Fmp4ScanResult>::Failure(
            ErrorCode::IoError, "Staging media file not found: " + filePathUtf8);
    }
    const uint64_t fileSize = std::filesystem::file_size(p, ec);
    if (ec) {
        return Result<Fmp4ScanResult>::Failure(
            ErrorCode::IoError, "Unable to size staging media file: " + ec.message());
    }
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<Fmp4ScanResult>::Failure(
            ErrorCode::IoError, "Unable to open staging media file: " + filePathUtf8);
    }

    Fmp4ScanResult r{};
    r.fileSizeBytes = fileSize;
    uint64_t pos = 0;
    bool pendingMoof = false;
    while (pos + 8 <= fileSize) {
        uint8_t hdr[16]{};
        ifs.seekg(static_cast<std::streamoff>(pos));
        ifs.read(reinterpret_cast<char*>(hdr), 8);
        if (!ifs.good()) break;
        uint32_t size32 = 0;
        std::memcpy(&size32, hdr, 4);
        size32 = ((size32 & 0xFFu) << 24) | ((size32 & 0xFF00u) << 8) |
                 ((size32 >> 8) & 0xFF00u) | ((size32 >> 24) & 0xFFu);
        const char* type = reinterpret_cast<const char*>(hdr + 4);
        uint64_t boxSize = size32;
        uint64_t headerSize = 8;
        if (size32 == 1) {
            if (pos + 16 > fileSize) break;
            ifs.read(reinterpret_cast<char*>(hdr + 8), 8);
            if (!ifs.good()) break;
            uint64_t large = 0;
            for (int i = 0; i < 8; ++i) {
                large = (large << 8) | hdr[8 + i];
            }
            boxSize = large;
            headerSize = 16;
        } else if (size32 == 0) {
            boxSize = fileSize - pos;
        }
        if (boxSize < headerSize || boxSize > std::numeric_limits<uint64_t>::max() - pos) {
            r.parseError = true;
            break;
        }
        const uint64_t boxEnd = pos + boxSize;
        if (boxEnd > fileSize) {
            break;
        }
        const bool isMoof = std::memcmp(type, "moof", 4) == 0;
        const bool isMdat = std::memcmp(type, "mdat", 4) == 0;
        if (isMoof) {
            ++r.moofCount;
            pendingMoof = true;
        } else if (isMdat && pendingMoof) {
            pendingMoof = false;
            ++r.completeFragments;
            r.validEndBytes = boxEnd;
        } else if (!pendingMoof) {
            r.validEndBytes = boxEnd;
        }
        pos = boxEnd;
    }
    if (pos < fileSize || r.validEndBytes < fileSize) {
        r.needsTruncation = true;
    }
    return Result<Fmp4ScanResult>::Success(std::move(r));
}

Result<Fmp4ScanResult> TruncateFmp4ToLastCompleteFragment(const std::string& filePathUtf8) {
    auto scanRes = ScanFmp4CompleteFragments(filePathUtf8);
    if (!scanRes.Ok()) {
        return scanRes;
    }
    Fmp4ScanResult scan = scanRes.value;
    if (scan.parseError) {
        return Result<Fmp4ScanResult>::Failure(
            ErrorCode::RuntimeError, "Fragmented MP4 box header is corrupt; cannot recover safely.");
    }
    if (scan.needsTruncation) {
        std::error_code ec;
        std::filesystem::resize_file(PathFromUtf8(filePathUtf8), scan.validEndBytes, ec);
        if (ec) {
            return Result<Fmp4ScanResult>::Failure(
                ErrorCode::IoError, "Failed to truncate fragmented MP4 to last complete fragment: " + ec.message());
        }
    }
    return Result<Fmp4ScanResult>::Success(std::move(scan));
}

RecoverSessionResult RecoverUnfinishedSession(
    const std::string& recoveryDirUtf8,
    const RecoveryJournal& inputJournal)
{
    RecoverSessionResult res{};
    res.journal = inputJournal;
    if (inputJournal.sessionId.empty()) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "Recovery journal has no sessionId.");
        return res;
    }
    if (!IsUnfinishedRecoveryJournal(inputJournal)) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidState, "Recovery journal is not in an unfinished state.");
        return res;
    }

    RecoveryJournal working = inputJournal;
    working.updatedUnixSec = NowUnixSec();

    auto persist = [&]() {
        if (!recoveryDirUtf8.empty()) {
            WriteRecoveryJournal(recoveryDirUtf8, working);
        }
        res.journal = working;
    };
    auto fail = [&](const ErrorInfo& err) -> RecoverSessionResult {
        res.success = false;
        res.error = err;
        working.state = RecoveryJournalState::Failed;
        working.updatedUnixSec = NowUnixSec();
        persist();
        return res;
    };

    std::string pathErr;
    if (!ValidateRecoveryJournalPaths(working, pathErr)) {
        return fail(ErrorInfo::Make(
            ErrorCode::InvalidArgument, "Unsafe recovery journal paths: " + pathErr));
    }

    working.state = RecoveryJournalState::Recovering;
    persist();

    std::error_code ec;
    const std::filesystem::path staging = PathFromUtf8(working.stagingPath).lexically_normal();
    const std::filesystem::path desiredFinal = PathFromUtf8(working.outputPath).lexically_normal();
    bool stagingExists = std::filesystem::exists(staging, ec);
    if (ec) {
        return fail(ErrorInfo::Make(
            ErrorCode::IoError, "Unable to inspect recovery staging path: " + ec.message()));
    }

    if (!stagingExists) {
        const bool finalExists = std::filesystem::exists(desiredFinal, ec);
        if (!ec && finalExists) {
            res.success = true;
            res.alreadyFinalized = true;
            res.finalPath = PathToUtf8(desiredFinal);
            working.state = RecoveryJournalState::Recovered;
            working.updatedUnixSec = NowUnixSec();
            persist();
            return res;
        }
        return fail(ErrorInfo::Make(
            ErrorCode::IoError,
            "Unfinished recording staging data was not found: " + working.stagingPath));
    }

    if (working.projectMode) {
        if (!std::filesystem::is_directory(staging, ec) || ec) {
            return fail(ErrorInfo::Make(ErrorCode::IoError, "Project staging path is not a directory."));
        }
        ProjectManifest manifest{};
        bool hasManifest = false;
        const std::filesystem::path manifestPath = staging / L"project.json";
        if (std::filesystem::exists(manifestPath, ec)) {
            auto parsed = ReadProjectManifest(PathToUtf8(staging));
            if (!parsed.Ok()) {
                // Strict schema guard: never downgrade/overwrite a newer project during recovery.
                return fail(parsed.error);
            }
            manifest = parsed.value;
            hasManifest = true;
        }
        const std::filesystem::path tracksDir = staging / L"tracks";
        uint64_t truncated = 0;
        uint64_t kept = 0;
        uint32_t fragments = 0;
        std::vector<std::string> mp4TrackPaths;
        if (std::filesystem::exists(tracksDir, ec) && std::filesystem::is_directory(tracksDir, ec)) {
            std::error_code iterEc;
            std::filesystem::directory_iterator trackIt(
                tracksDir, std::filesystem::directory_options::skip_permission_denied, iterEc);
            if (!iterEc) {
                for (const auto& entry : trackIt) {
                    std::error_code fEc;
                    if (!entry.is_regular_file(fEc) || fEc) continue;
                    std::wstring ext = entry.path().extension().wstring();
                    for (auto& ch : ext) {
                        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
                    }
                    if (ext == L".wav") {
                        ErrorInfo repairErr = RepairWavFile(PathToUtf8(entry.path()));
                        if (!repairErr.Ok()) {
                            res.warnings.push_back(
                                "WAV track repair failed (" +
                                PathToUtf8(entry.path().filename()) + "): " + repairErr.message);
                        }
                        continue;
                    }
                    if (ext != L".mp4") continue;
                    auto truncRes = TruncateFmp4ToLastCompleteFragment(PathToUtf8(entry.path()));
                    if (!truncRes.Ok()) {
                        return fail(truncRes.error);
                    }
                    truncated += truncRes.value.fileSizeBytes - truncRes.value.validEndBytes;
                    kept += truncRes.value.validEndBytes;
                    fragments += truncRes.value.completeFragments;
                    mp4TrackPaths.push_back(PathToUtf8(entry.path()));
                }
            }
        }
        if (!hasManifest) {
            // Reconstruct a minimal manifest if the crash happened before first save.
            manifest.projectId = working.sessionId;
            manifest.name = PathToUtf8(desiredFinal.stem());
            manifest.createdAtUnixSec = working.startedUnixSec;
            manifest.schemaVersion = kCurrentProjectSchemaVersion;
            manifest.width = working.width;
            manifest.height = working.height;
            manifest.fps = working.fps;
            manifest.videoCodec = working.codec;
        }
        // Drop tracks whose paths escape the package or whose files vanished.
        {
            std::vector<ProjectTrack> keptTracks;
            keptTracks.reserve(manifest.tracks.size());
            for (const auto& t : manifest.tracks) {
                if (!IsSafeProjectRelativePath(t.path)) {
                    res.warnings.push_back("Removed project track with unsafe path: " + t.path);
                    continue;
                }
                const std::filesystem::path trackFile = staging / PathFromUtf8(t.path);
                std::error_code tEc;
                if (!std::filesystem::is_regular_file(trackFile, tEc) || tEc) {
                    res.warnings.push_back("Removed project track whose file is missing: " + t.path);
                    continue;
                }
                keptTracks.push_back(t);
            }
            manifest.tracks = std::move(keptTracks);
        }
        const std::filesystem::path screenPath = tracksDir / L"screen.mp4";
        if (!FindProjectTrack(manifest, ProjectTrackType::Screen) &&
            std::filesystem::exists(screenPath, ec)) {
            ProjectTrack t{};
            t.id = "screen";
            t.type = ProjectTrackType::Screen;
            t.path = "tracks/screen.mp4";
            t.codec = working.codec;
            t.width = working.width;
            t.height = working.height;
            t.fps = static_cast<double>(working.fps);
            t.cursorMode = "none";
            UpsertProjectTrack(manifest, t);
        }
        manifest.schemaVersion = kCurrentProjectSchemaVersion;
        manifest.recovered = true;
        // Never overwrite a known manifest duration with a zero journal duration.
        if (working.activeDuration100ns > 0) {
            manifest.durationSec = static_cast<double>(working.activeDuration100ns) / 1e7;
        }
        const double finalizeDuration = manifest.durationSec;
        for (const auto& mp4Path : mp4TrackPaths) {
            std::string finErr;
            if (!PatchFmp4MovieDurationIfZero(mp4Path, finalizeDuration, &finErr)) {
                res.warnings.push_back(
                    "MP4 duration finalize skipped (" +
                    PathToUtf8(PathFromUtf8(mp4Path).filename()) + "): " + finErr);
            }
        }
        ErrorInfo saveErr = SaveProjectManifest(PathToUtf8(staging), manifest, true);
        if (!saveErr.Ok()) {
            return fail(saveErr);
        }
        const std::filesystem::path finalPath = UniqueRecoveredPath(desiredFinal);
        ErrorInfo packErr = PackProjectPackage(PathToUtf8(staging), PathToUtf8(finalPath));
        if (!packErr.Ok()) {
            return fail(packErr);
        }
        res.success = true;
        res.finalPath = PathToUtf8(finalPath);
        res.truncatedBytes = truncated;
        res.keptBytes = kept;
        res.completeFragments = fragments;
        working.outputPath = res.finalPath;
        working.state = RecoveryJournalState::Recovered;
        working.updatedUnixSec = NowUnixSec();
        persist();
        return res;
    }

    // Legacy single MP4 recovery.
    if (!std::filesystem::is_regular_file(staging, ec) || ec) {
        return fail(ErrorInfo::Make(ErrorCode::IoError, "MP4 staging path is not a regular file."));
    }
    auto truncRes = TruncateFmp4ToLastCompleteFragment(PathToUtf8(staging));
    if (!truncRes.Ok()) {
        return fail(truncRes.error);
    }
    if (truncRes.value.validEndBytes == 0) {
        return fail(ErrorInfo::Make(
            ErrorCode::RuntimeError, "No complete MP4 box found in staging file; cannot recover."));
    }
    {
        std::string finErr;
        if (!PatchFmp4MovieDurationIfZero(
                PathToUtf8(staging),
                static_cast<double>(working.activeDuration100ns) / 1e7,
                &finErr)) {
            res.warnings.push_back("MP4 duration finalize skipped: " + finErr);
        }
    }
    const std::filesystem::path finalPath = UniqueRecoveredPath(desiredFinal);
    if (finalPath.has_parent_path()) {
        std::error_code dirEc;
        std::filesystem::create_directories(finalPath.parent_path(), dirEc);
        if (dirEc) {
            return fail(ErrorInfo::Make(
                ErrorCode::IoError,
                "Failed to create recovery output directory: " + dirEc.message()));
        }
    }
    std::filesystem::rename(staging, finalPath, ec);
    if (ec) {
        return fail(ErrorInfo::Make(
            ErrorCode::IoError, "Failed to move recovered MP4 into place: " + ec.message()));
    }
    res.success = true;
    res.finalPath = PathToUtf8(finalPath);
    res.truncatedBytes = truncRes.value.fileSizeBytes - truncRes.value.validEndBytes;
    res.keptBytes = truncRes.value.validEndBytes;
    res.completeFragments = truncRes.value.completeFragments;
    working.outputPath = res.finalPath;
    working.state = RecoveryJournalState::Recovered;
    working.updatedUnixSec = NowUnixSec();
    persist();
    return res;
}

} // namespace mortalsc
