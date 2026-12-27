#include "mortalsc/recording_library.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/markers.h"
#include "mortalsc/project.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>
#include <utility>

namespace mortalsc {

namespace {

constexpr uint64_t kWindowsEpochToUnixEpochSec = 11644473600ULL;
constexpr uint64_t kTicksPerSecond = 10'000'000ULL;
constexpr int kMaxSingleFileProbeMs = 5000;

// Bounds the time a single slow or unresponsive media file can occupy the scan thread.
// The detached probe checks its own abort flag once the underlying reader returns.
MediaProbeInfo ProbeMp4MediaInfoBounded(
    const std::string& mp4PathUtf8,
    const std::atomic<bool>* cancelFlag)
{
    struct ProbeState {
        std::atomic<bool> abort{ false };
        std::atomic<bool> done{ false };
        MediaProbeInfo info;
    };
    auto state = std::make_shared<ProbeState>();
    std::thread([state, mp4PathUtf8, cancelFlag]() {
        try {
            state->info = ProbeMp4MediaInfo(mp4PathUtf8, &state->abort);
        } catch (...) {
            state->info.filePath = mp4PathUtf8;
            state->info.error = ErrorInfo::Make(ErrorCode::RuntimeError, "媒体信息探测异常。");
        }
        state->done.store(true, std::memory_order_release);
    }).detach();

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kMaxSingleFileProbeMs);
    while (!state->done.load(std::memory_order_acquire)) {
        if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_relaxed)) {
            state->abort.store(true, std::memory_order_relaxed);
            MediaProbeInfo cancelled;
            cancelled.filePath = mp4PathUtf8;
            cancelled.error = ErrorInfo::Make(ErrorCode::Cancelled, "媒体信息探测已取消。");
            return cancelled;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            state->abort.store(true, std::memory_order_relaxed);
            MediaProbeInfo timedOut;
            timedOut.filePath = mp4PathUtf8;
            timedOut.error = ErrorInfo::Make(
                ErrorCode::RuntimeError,
                "单文件媒体信息探测超时，已继续扫描后续文件。");
            return timedOut;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return state->info;
}

int64_t FileTimeToUnixSeconds(const FILETIME& ft) noexcept {
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    const uint64_t totalSec = uli.QuadPart / kTicksPerSecond;
    if (totalSec <= kWindowsEpochToUnixEpochSec) {
        return 0;
    }
    return static_cast<int64_t>(totalSec - kWindowsEpochToUnixEpochSec);
}

bool QueryFileSizeAndMtime(const std::filesystem::path& fsPath, uint64_t& outSize, int64_t& outMtimeSec) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(fsPath.wstring().c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    ULARGE_INTEGER sz{};
    sz.LowPart = fad.nFileSizeLow;
    sz.HighPart = fad.nFileSizeHigh;
    outSize = sz.QuadPart;
    outMtimeSec = FileTimeToUnixSeconds(fad.ftLastWriteTime);
    return true;
}

bool HasExtensionIgnoreCase(const std::filesystem::path& p, const std::wstring& extLower) {
    std::wstring ext = p.extension().wstring();
    for (auto& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return ext == extLower;
}

bool DirectorySizeAndMtime(
    const std::filesystem::path& dir,
    uint64_t& outSize,
    int64_t& outMtimeSec)
{
    outSize = 0;
    outMtimeSec = 0;
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(
        dir, std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) {
        return false;
    }
    std::filesystem::recursive_directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        std::error_code fEc;
        if (!it->is_regular_file(fEc) || fEc) {
            continue;
        }
        uint64_t sz = 0;
        int64_t mt = 0;
        if (QueryFileSizeAndMtime(it->path(), sz, mt)) {
            outSize += sz;
            if (mt > outMtimeSec) {
                outMtimeSec = mt;
            }
        }
    }
    return true;
}

void PopulateProjectEntry(
    const std::filesystem::path& dirPath,
    const std::string& dirPathUtf8,
    bool probeMedia,
    RecordingLibraryEntry& item)
{
    item.isProject = true;
    item.projectPath = dirPathUtf8;
    item.filePath = dirPathUtf8;
    item.fileName = PathToUtf8(dirPath.filename());

    uint64_t dirSize = 0;
    int64_t dirMtime = 0;
    if (DirectorySizeAndMtime(dirPath, dirSize, dirMtime)) {
        item.fileSizeBytes = dirSize;
        item.modifiedTimeUnixSec = dirMtime;
    }
    uint64_t manifestSize = 0;
    int64_t manifestMtime = 0;
    if (QueryFileSizeAndMtime(dirPath / L"project.json", manifestSize, manifestMtime) &&
        manifestMtime > item.modifiedTimeUnixSec) {
        item.modifiedTimeUnixSec = manifestMtime;
    }

    auto manifestRes = ReadProjectManifest(dirPathUtf8);
    if (!manifestRes.Ok()) {
        item.mediaInfoValid = false;
        if (manifestRes.error.code == ErrorCode::SchemaUnsupported) {
            item.newerSchema = true;
            item.probeError = "项目由较新版本 MortalSC 创建，当前客户端只读保护，拒绝覆盖。";
        } else {
            item.probeError = manifestRes.error.message;
        }
        return;
    }
    const ProjectManifest& m = manifestRes.value;
    item.trackCount = static_cast<uint32_t>(m.tracks.size());
    item.recovered = m.recovered;
    item.keyHintsEnabled = m.keyHintsEnabled || m.recordKeysAndHints;
    item.durationSeconds = m.durationSec;
    item.videoWidth = m.width;
    item.videoHeight = m.height;
    item.fps = static_cast<double>(m.fps);
    item.videoCodec = m.videoCodec;
    item.markerCount = m.markers.size();
    for (const auto& t : m.tracks) {
        if (t.type == ProjectTrackType::SystemAudio || t.type == ProjectTrackType::Microphone) {
            item.hasAudio = true;
            item.audioCodec = "PCM";
            item.audioSampleRate = t.sampleRate;
            item.audioChannels = t.channels;
        }
    }
    if (probeMedia) {
        const std::filesystem::path screen = dirPath / L"tracks" / L"screen.mp4";
        std::error_code ec;
        const bool hasScreenFile = std::filesystem::exists(screen, ec);
        if (m.schemaVersion <= kCurrentProjectSchemaVersion &&
            (hasScreenFile || FindProjectTrack(m, ProjectTrackType::Screen) != nullptr)) {
            item.mediaInfoValid = m.width > 0 && m.height > 0;
            if (!item.mediaInfoValid) {
                item.probeError = "工程缺少有效的视频轨元数据。";
            }
        } else {
            item.mediaInfoValid = false;
            item.probeError = "工程缺少视频轨或工程文件不完整。";
        }
    } else {
        item.mediaInfoValid = true;
    }
}

} // namespace

bool IsMp4FilePath(const std::string& pathUtf8) noexcept {
    if (pathUtf8.size() < 4) {
        return false;
    }
    try {
        const std::filesystem::path p = PathFromUtf8(pathUtf8);
        std::wstring ext = p.extension().wstring();
        if (ext.size() != 4 || ext[0] != L'.') {
            return false;
        }
        auto lowerAscii = [](wchar_t c) noexcept -> wchar_t {
            return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
        };
        return lowerAscii(ext[1]) == L'm' &&
               lowerAscii(ext[2]) == L'p' &&
               ext[3] == L'4';
    } catch (...) {
        return false;
    }
}

Result<RecordingLibraryScanResult> ScanRecordingLibrary(
    const std::string& directoryUtf8,
    const RecordingLibraryScanOptions& options)
{
    RecordingLibraryScanResult result{};
    if (directoryUtf8.empty()) {
        return Result<RecordingLibraryScanResult>::Success(std::move(result));
    }

    auto isCancelled = [&]() noexcept -> bool {
        return options.cancelFlag != nullptr && options.cancelFlag->load(std::memory_order_relaxed);
    };

    try {
        const std::filesystem::path dirPath = PathFromUtf8(directoryUtf8);
        std::error_code ec;
        const bool dirExists = std::filesystem::exists(dirPath, ec);
        if (ec) {
            return Result<RecordingLibraryScanResult>::Failure(
                ErrorCode::IoError,
                "无法访问录制目录：" + directoryUtf8 + " (" + ec.message() + ")");
        }
        if (!dirExists) {
            result.directoryMissing = true;
            return Result<RecordingLibraryScanResult>::Success(std::move(result));
        }
        if (!std::filesystem::is_directory(dirPath, ec)) {
            return Result<RecordingLibraryScanResult>::Failure(
                ErrorCode::IoError,
                "录制库路径不是有效目录：" + directoryUtf8);
        }

        std::filesystem::directory_iterator it(
            dirPath,
            std::filesystem::directory_options::skip_permission_denied,
            ec);
        if (ec) {
            return Result<RecordingLibraryScanResult>::Failure(
                ErrorCode::IoError,
                "无法读取录制目录：" + directoryUtf8 + " (" + ec.message() + ")");
        }

        std::filesystem::directory_iterator endIt;
        for (; it != endIt; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            if (isCancelled()) {
                result.cancelled = true;
                return Result<RecordingLibraryScanResult>::Success(std::move(result));
            }

            std::error_code typeEc;
            const std::filesystem::path entryPath = it->path();
            const std::string entryPathUtf8 = PathToUtf8(entryPath);
            const std::wstring entryNameW = entryPath.filename().wstring();
            // 5s undo-delete staging entries left behind by a previous process
            // (e.g. the app was closed or crashed during the undo window) are
            // cleaned up here so they never become permanent hidden orphans.
            if (entryNameW.rfind(L".mortalsc_undo_", 0) == 0)
            {
                bool sameProcess = false;
                unsigned long stagingPid = 0;
                const size_t pidStart = std::wstring(L".mortalsc_undo_").size();
                const size_t pidEnd = entryNameW.find(L'_', pidStart);
                if (pidEnd != std::wstring::npos && pidEnd > pidStart)
                {
                    stagingPid = wcstoul(entryNameW.substr(pidStart, pidEnd - pidStart).c_str(), nullptr, 10);
                    sameProcess = stagingPid == GetCurrentProcessId();
                }
                if (!sameProcess)
                {
                    std::error_code ageEc;
                    const auto mtime = std::filesystem::last_write_time(entryPath, ageEc);
                    const int64_t ageSec = ageEc
                        ? 0
                        : std::chrono::duration_cast<std::chrono::seconds>(
                              std::filesystem::file_time_type::clock::now() - mtime)
                              .count();
                    if (ageSec > 60)
                    {
                        std::error_code delEc;
                        if (it->is_directory(typeEc) && !typeEc)
                        {
                            std::filesystem::remove_all(entryPath, delEc);
                        }
                        else
                        {
                            std::filesystem::remove(entryPath, delEc);
                        }
                        if (!delEc)
                        {
                            ++result.cleanedStaleStagingCount;
                            continue;
                        }
                    }
                }
                continue;
            }
            // Skip temporary in-flight recording staging artifacts so they never
            // appear as cards.
            if (entryNameW.find(L".partial") != std::wstring::npos)
            {
                continue;
            }
            const bool isRegular = it->is_regular_file(typeEc) && !typeEc;
            typeEc.clear();
            const bool isDir = it->is_directory(typeEc) && !typeEc;

            if (isDir && HasExtensionIgnoreCase(entryPath, L".mortalsc")) {
                if (!options.excludePathUtf8.empty() && AreSameFilePath(entryPathUtf8, options.excludePathUtf8)) {
                    continue;
                }
                if (isCancelled()) {
                    result.cancelled = true;
                    return Result<RecordingLibraryScanResult>::Success(std::move(result));
                }
                RecordingLibraryEntry item{};
                PopulateProjectEntry(entryPath, entryPathUtf8, options.probeMedia, item);
                result.totalSizeBytes += item.fileSizeBytes;
                if (item.mediaInfoValid && item.durationSeconds > 0.0) {
                    result.totalDurationSeconds += item.durationSeconds;
                }
                result.entries.push_back(std::move(item));
                continue;
            }
            if (!isRegular) {
                continue;
            }

            if (!IsMp4FilePath(entryPathUtf8)) {
                continue;
            }
            if (!options.excludePathUtf8.empty() && AreSameFilePath(entryPathUtf8, options.excludePathUtf8)) {
                continue;
            }

            RecordingLibraryEntry item{};
            item.filePath = entryPathUtf8;
            item.fileName = PathToUtf8(entryPath.filename());

            uint64_t fSize = 0;
            int64_t fMtime = 0;
            if (QueryFileSizeAndMtime(entryPath, fSize, fMtime)) {
                item.fileSizeBytes = fSize;
                item.modifiedTimeUnixSec = fMtime;
            } else {
                std::error_code szEc;
                const auto szVal = std::filesystem::file_size(entryPath, szEc);
                if (!szEc) {
                    item.fileSizeBytes = static_cast<uint64_t>(szVal);
                }
            }

            // Probe media metadata (corrupt/in-use files degrade gracefully with mediaInfoValid = false).
            // Cancellation is checked both before and after the potentially blocking probe.
            if (options.probeMedia) {
                if (isCancelled()) {
                    result.cancelled = true;
                    return Result<RecordingLibraryScanResult>::Success(std::move(result));
                }
                try {
                    const MediaProbeInfo probe = ProbeMp4MediaInfoBounded(
                        item.filePath, options.cancelFlag);
                    if (isCancelled()) {
                        result.cancelled = true;
                        return Result<RecordingLibraryScanResult>::Success(std::move(result));
                    }
                    if (probe.valid) {
                        item.mediaInfoValid = true;
                        item.durationSeconds = probe.durationSeconds;
                        item.videoWidth = probe.videoWidth;
                        item.videoHeight = probe.videoHeight;
                        item.fps = probe.nominalFps;
                        item.videoCodec = probe.videoCodec;
                        item.hasAudio = probe.hasAudio;
                        item.audioCodec = probe.audioCodec;
                        item.audioSampleRate = probe.audioSampleRate;
                        item.audioChannels = probe.audioChannels;
                        item.rotationDegrees = probe.rotationDegrees;
                    } else {
                        item.mediaInfoValid = false;
                        item.probeError = probe.error.message;
                    }
                } catch (...) {
                    if (isCancelled()) {
                        result.cancelled = true;
                        return Result<RecordingLibraryScanResult>::Success(std::move(result));
                    }
                    item.mediaInfoValid = false;
                    item.probeError = "媒体信息探测异常。";
                }
            }
            if (isCancelled()) {
                result.cancelled = true;
                return Result<RecordingLibraryScanResult>::Success(std::move(result));
            }

            // Count associated .markers.json markers (missing or malformed returns 0 without throwing)
            try {
                const std::string sidecarUtf8 = BuildMarkersSidecarPath(item.filePath);
                std::error_code mkEc;
                if (std::filesystem::exists(PathFromUtf8(sidecarUtf8), mkEc) && !mkEc) {
                    item.markersPath = sidecarUtf8;
                    auto mkRes = LoadSortedMarkersForVideo(item.filePath);
                    if (mkRes.Ok()) {
                        item.markerCount = mkRes.value.size();
                    } else {
                        item.markerCount = 0;
                    }
                }
            } catch (...) {
                item.markerCount = 0;
            }

            result.totalSizeBytes += item.fileSizeBytes;
            if (item.mediaInfoValid && item.durationSeconds > 0.0) {
                result.totalDurationSeconds += item.durationSeconds;
            }
            result.entries.push_back(std::move(item));
        }

        // Deterministic sort: modified time descending, then UTF-8 path ascending.
        std::sort(result.entries.begin(), result.entries.end(),
            [](const RecordingLibraryEntry& a, const RecordingLibraryEntry& b) {
                if (a.modifiedTimeUnixSec != b.modifiedTimeUnixSec) {
                    return a.modifiedTimeUnixSec > b.modifiedTimeUnixSec;
                }
                return a.filePath < b.filePath;
            });

        return Result<RecordingLibraryScanResult>::Success(std::move(result));
    } catch (const std::exception& ex) {
        return Result<RecordingLibraryScanResult>::Failure(
            ErrorCode::IoError,
            std::string("扫描录制库时发生异常：") + ex.what());
    } catch (...) {
        return Result<RecordingLibraryScanResult>::Failure(
            ErrorCode::IoError,
            "扫描录制库时发生未知异常。");
    }
}

std::vector<std::string> CollectRecordingDeleteTargets(const std::string& mp4PathUtf8) {
    std::vector<std::string> targets;
    if (mp4PathUtf8.empty()) {
        return targets;
    }
    targets.push_back(mp4PathUtf8);
    {
        std::error_code dirEc;
        if (std::filesystem::is_directory(PathFromUtf8(mp4PathUtf8), dirEc) && !dirEc) {
            return targets;
        }
    }

    const std::string sidecar = BuildMarkersSidecarPath(mp4PathUtf8);
    if (!sidecar.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(PathFromUtf8(sidecar), ec) && !ec) {
            targets.push_back(sidecar);
        }
    }
    return targets;
}

RecordingDeleteOutcome EvaluateRecordingDeleteOutcome(
    const std::vector<std::string>& targets,
    const std::vector<bool>& targetResults) noexcept
{
    RecordingDeleteOutcome outcome{};
    if (targets.empty()) {
        return outcome;
    }
    outcome.mp4Moved = !targetResults.empty() && targetResults[0];
    if (targets.size() > 1u) {
        outcome.sidecarPresent = true;
        outcome.sidecarPath = targets[1];
        outcome.sidecarMoved = targetResults.size() > 1u && targetResults[1];
    }
    return outcome;
}

std::string FormatLibraryTimestamp(int64_t unixTimeSeconds) {
    if (unixTimeSeconds <= 0) {
        return "--";
    }
    const std::time_t tt = static_cast<std::time_t>(unixTimeSeconds);
    std::tm localTm{};
    if (localtime_s(&localTm, &tt) != 0) {
        return "--";
    }
    char buf[32];
    std::snprintf(
        buf,
        sizeof(buf),
        "%04d-%02d-%02d %02d:%02d",
        localTm.tm_year + 1900,
        localTm.tm_mon + 1,
        localTm.tm_mday,
        localTm.tm_hour,
        localTm.tm_min);
    return std::string(buf);
}

std::string FormatFileSizeHuman(uint64_t bytes) {
    char buf[64];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return std::string(buf);
}

std::string FormatLibraryDuration(double seconds, bool valid) {
    if (!valid || !std::isfinite(seconds) || seconds < 0.0) {
        return "--:--";
    }
    return FormatClipTimestampDisplay(seconds, false);
}

std::string CompactVideoCodecLabel(const std::string& rawCodec) {
    if (rawCodec.find("H.264") != std::string::npos || rawCodec.find("AVC") != std::string::npos) {
        return "H.264";
    }
    if (rawCodec.find("HEVC") != std::string::npos || rawCodec.find("H.265") != std::string::npos) {
        return "HEVC";
    }
    return rawCodec.empty() ? "未知编码" : rawCodec;
}

std::string FormatLibraryVideoSpec(const RecordingLibraryEntry& entry) {
    if (entry.isProject) {
        if (entry.newerSchema) {
            return "较新版本工程 · 只读保护";
        }
        if (!entry.mediaInfoValid || entry.videoWidth == 0 || entry.videoHeight == 0) {
            return "工程 · 媒体信息不可用";
        }
        char buf[160];
        const int roundedFps = static_cast<int>(std::lround(entry.fps));
        const std::string codec = CompactVideoCodecLabel(entry.videoCodec);
        if (roundedFps > 0) {
            std::snprintf(
                buf,
                sizeof(buf),
                "工程 · %u 轨 · %u×%u · %d FPS · %s",
                entry.trackCount,
                entry.videoWidth,
                entry.videoHeight,
                roundedFps,
                codec.c_str());
        } else {
            std::snprintf(
                buf,
                sizeof(buf),
                "工程 · %u 轨 · %u×%u · %s",
                entry.trackCount,
                entry.videoWidth,
                entry.videoHeight,
                codec.c_str());
        }
        return std::string(buf);
    }
    if (!entry.mediaInfoValid || entry.videoWidth == 0 || entry.videoHeight == 0) {
        return "媒体信息不可用";
    }
    // Quarter-turn rotation metadata swaps visual width and height for display.
    const uint32_t rotation = entry.rotationDegrees % 360u;
    const bool swapDimensions = (rotation == 90u || rotation == 270u);
    const uint32_t displayWidth = swapDimensions ? entry.videoHeight : entry.videoWidth;
    const uint32_t displayHeight = swapDimensions ? entry.videoWidth : entry.videoHeight;
    char buf[128];
    const int roundedFps = static_cast<int>(std::lround(entry.fps));
    const std::string codec = CompactVideoCodecLabel(entry.videoCodec);
    if (roundedFps > 0) {
        std::snprintf(
            buf,
            sizeof(buf),
            "%u×%u · %d FPS · %s",
            displayWidth,
            displayHeight,
            roundedFps,
            codec.c_str());
    } else {
        std::snprintf(
            buf,
            sizeof(buf),
            "%u×%u · %s",
            displayWidth,
            displayHeight,
            codec.c_str());
    }
    return std::string(buf);
}

int64_t NowUnixMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

Result<std::string> RenameRecordingLibraryEntry(
    const std::string& entryPathUtf8,
    const std::string& newNameUtf8)
{
    if (entryPathUtf8.empty() || newNameUtf8.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "路径或新名称为空。");
    }
    std::string trimmed = newNameUtf8;
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '.')) {
        trimmed.pop_back();
    }
    if (trimmed.empty() || trimmed.find_first_of("<>:\"/\\|?*") != std::string::npos) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "名称包含非法字符。");
    }
    const std::filesystem::path src = PathFromUtf8(entryPathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(src, ec)) {
        return Result<std::string>::Failure(ErrorCode::IoError, "录制条目不存在。");
    }
    if (std::filesystem::is_directory(src, ec)) {
        std::filesystem::path requestedName = PathFromUtf8(trimmed);
        if (!HasExtensionIgnoreCase(requestedName, L".mortalsc")) {
            requestedName += L".mortalsc";
        }
        const std::filesystem::path target = src.parent_path() / requestedName.filename();
        if (AreSameFilePath(entryPathUtf8, PathToUtf8(target))) {
            return Result<std::string>::Success(entryPathUtf8);
        }
        ErrorInfo renameErr = RenameProjectPackage(entryPathUtf8, PathToUtf8(target));
        if (!renameErr.Ok()) {
            return Result<std::string>::Failure(renameErr);
        }
        return Result<std::string>::Success(PathToUtf8(target));
    }

    std::filesystem::path newNameFs = PathFromUtf8(trimmed);
    if (!HasExtensionIgnoreCase(newNameFs, L".mp4")) {
        newNameFs += L".mp4";
    }
    const std::filesystem::path target = src.parent_path() / newNameFs.filename();
    if (AreSameFilePath(entryPathUtf8, PathToUtf8(target))) {
        return Result<std::string>::Success(entryPathUtf8);
    }
    ec.clear();
    if (std::filesystem::exists(target, ec)) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "目标名称已存在。");
    }
    std::filesystem::rename(src, target, ec);
    if (ec) {
        return Result<std::string>::Failure(ErrorCode::IoError, "重命名失败：" + ec.message());
    }
    const std::string oldSidecar = BuildMarkersSidecarPath(entryPathUtf8);
    if (std::filesystem::exists(PathFromUtf8(oldSidecar), ec) && !ec) {
        std::filesystem::path newSidecar = target;
        newSidecar.replace_extension(L".markers.json");
        std::error_code mkEc;
        std::filesystem::rename(PathFromUtf8(oldSidecar), newSidecar, mkEc);
    }
    return Result<std::string>::Success(PathToUtf8(target));
}

ErrorInfo StageLibraryDeleteForUndo(
    const std::string& entryPathUtf8,
    int64_t nowUnixMs,
    StagedLibraryDelete& out)
{
    out = StagedLibraryDelete{};
    if (entryPathUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "待删除路径为空。");
    }
    const std::filesystem::path src = PathFromUtf8(entryPathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(src, ec)) {
        return ErrorInfo::Make(ErrorCode::IoError, "待删除文件不存在。");
    }
    out.originalPath = entryPathUtf8;
    out.displayName = PathToUtf8(src.filename());
    out.deletedAtUnixMs = nowUnixMs;
    out.isProject = std::filesystem::is_directory(src, ec) && HasExtensionIgnoreCase(src, L".mortalsc");

    const std::wstring token = L".mortalsc_undo_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                               std::to_wstring(GetTickCount64()) + L"_";
    auto makeStaged = [&](const std::filesystem::path& original, bool isDir) -> std::filesystem::path {
        std::filesystem::path staged = original.parent_path() / (token + original.filename().wstring());
        if (isDir) {
            staged += L".partial";
        }
        std::error_code existsEc;
        int suffix = 1;
        while (std::filesystem::exists(staged, existsEc)) {
            staged = original.parent_path() /
                     (token + std::to_wstring(suffix) + L"_" + original.filename().wstring());
            ++suffix;
        }
        return staged;
    };

    std::vector<std::pair<std::string, std::string>> moves;
    const std::filesystem::path stagedPrimary = makeStaged(src, out.isProject);
    moves.emplace_back(entryPathUtf8, PathToUtf8(stagedPrimary));
    if (!out.isProject) {
        const std::string sidecar = BuildMarkersSidecarPath(entryPathUtf8);
        const std::filesystem::path sidecarPath = PathFromUtf8(sidecar);
        if (std::filesystem::exists(sidecarPath, ec) && !ec) {
            const std::filesystem::path stagedSidecar = makeStaged(sidecarPath, false);
            moves.emplace_back(sidecar, PathToUtf8(stagedSidecar));
        }
    }
    for (const auto& pair : moves) {
        std::error_code mvEc;
        std::filesystem::rename(PathFromUtf8(pair.first), PathFromUtf8(pair.second), mvEc);
        if (mvEc) {
            for (auto it = out.movedPairs.rbegin(); it != out.movedPairs.rend(); ++it) {
                std::error_code rbEc;
                std::filesystem::rename(PathFromUtf8(it->second), PathFromUtf8(it->first), rbEc);
            }
            out.movedPairs.clear();
            out.active = false;
            return ErrorInfo::Make(ErrorCode::IoError, "暂存删除失败：" + mvEc.message());
        }
        out.movedPairs.push_back(pair);
    }
    out.stagedPath = moves.empty() ? std::string() : moves.front().second;
    out.active = !out.movedPairs.empty();
    return out.active ? ErrorInfo::Success()
                      : ErrorInfo::Make(ErrorCode::IoError, "无法暂存删除条目。");
}

bool CanUndoStagedDelete(const StagedLibraryDelete& staged, int64_t nowUnixMs) noexcept {
    return staged.active && nowUnixMs >= staged.deletedAtUnixMs &&
           (nowUnixMs - staged.deletedAtUnixMs) <= kLibraryUndoDeleteWindowMs;
}

ErrorInfo UndoStagedDelete(StagedLibraryDelete& staged) {
    if (!staged.active) {
        return ErrorInfo::Make(ErrorCode::InvalidState, "没有可撤销的删除。");
    }
    for (const auto& pair : staged.movedPairs) {
        std::error_code ec;
        if (std::filesystem::exists(PathFromUtf8(pair.first), ec)) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "原路径已被占用，无法撤销删除。");
        }
    }
    for (auto it = staged.movedPairs.rbegin(); it != staged.movedPairs.rend(); ++it) {
        std::error_code ec;
        std::filesystem::rename(PathFromUtf8(it->second), PathFromUtf8(it->first), ec);
        if (ec) {
            return ErrorInfo::Make(ErrorCode::IoError, "撤销删除失败：" + ec.message());
        }
    }
    staged.movedPairs.clear();
    staged.active = false;
    return ErrorInfo::Success();
}

ErrorInfo ExpireStagedDelete(StagedLibraryDelete& staged) {
    if (!staged.active) {
        return ErrorInfo::Success();
    }
    std::vector<std::pair<std::string, std::string>> remaining;
    std::string firstError;
    for (const auto& pair : staged.movedPairs) {
        const std::filesystem::path stagedPath = PathFromUtf8(pair.second);
        std::error_code probeEc;
        const bool isDir = std::filesystem::is_directory(stagedPath, probeEc);
        std::error_code ec;
        if (probeEc) {
            ec = probeEc;
        } else if (isDir) {
            std::filesystem::remove_all(stagedPath, ec);
        } else {
            std::error_code existsEc;
            if (std::filesystem::exists(stagedPath, existsEc) || existsEc) {
                std::filesystem::remove(stagedPath, ec);
            }
        }
        if (ec) {
            if (firstError.empty()) firstError = ec.message();
            remaining.push_back(pair);
        }
    }
    staged.movedPairs = std::move(remaining);
    staged.active = !staged.movedPairs.empty();
    if (staged.active) {
        return ErrorInfo::Make(ErrorCode::IoError, "暂存删除清理失败：" + firstError);
    }
    return ErrorInfo::Success();
}

} // namespace mortalsc
