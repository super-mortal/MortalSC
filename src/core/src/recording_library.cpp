#include "mortalsc/recording_library.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/markers.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>

namespace mortalsc {

namespace {

constexpr uint64_t kWindowsEpochToUnixEpochSec = 11644473600ULL;
constexpr uint64_t kTicksPerSecond = 10'000'000ULL;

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
        if (!std::filesystem::exists(dirPath, ec)) {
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
            if (!it->is_regular_file(typeEc) || typeEc) {
                continue;
            }

            const std::filesystem::path entryPath = it->path();
            const std::string entryPathUtf8 = PathToUtf8(entryPath);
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

            // Probe media metadata (corrupt/in-use files degrade gracefully with mediaInfoValid = false)
            if (options.probeMedia) {
                try {
                    const MediaProbeInfo probe = ProbeMp4MediaInfo(item.filePath);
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
                    } else {
                        item.mediaInfoValid = false;
                        item.probeError = probe.error.message;
                    }
                } catch (...) {
                    item.mediaInfoValid = false;
                    item.probeError = "媒体信息探测异常。";
                }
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

    const std::string sidecar = BuildMarkersSidecarPath(mp4PathUtf8);
    if (!sidecar.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(PathFromUtf8(sidecar), ec) && !ec) {
            targets.push_back(sidecar);
        }
    }
    return targets;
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
    if (!entry.mediaInfoValid || entry.videoWidth == 0 || entry.videoHeight == 0) {
        return "媒体信息不可用";
    }
    char buf[128];
    const int roundedFps = static_cast<int>(std::lround(entry.fps));
    const std::string codec = CompactVideoCodecLabel(entry.videoCodec);
    if (roundedFps > 0) {
        std::snprintf(
            buf,
            sizeof(buf),
            "%u×%u · %d FPS · %s",
            entry.videoWidth,
            entry.videoHeight,
            roundedFps,
            codec.c_str());
    } else {
        std::snprintf(
            buf,
            sizeof(buf),
            "%u×%u · %s",
            entry.videoWidth,
            entry.videoHeight,
            codec.c_str());
    }
    return std::string(buf);
}

} // namespace mortalsc
