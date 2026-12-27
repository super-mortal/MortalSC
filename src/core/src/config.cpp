#include "mortalsc/config.h"
#include "mortalsc/project.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <limits>

namespace mortalsc {

namespace {

std::string ToLowerAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::tm GetCurrentLocalTime() {
    std::time_t now = std::time(nullptr);
    std::tm localTm{};
    localtime_s(&localTm, &now);
    return localTm;
}

} // namespace

ErrorInfo ValidateRecordingConfig(const RecordingConfig& config) {
    if (config.fps < 1 || config.fps > 240) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "FPS must be between 1 and 240.");
    }
    if (config.mode == CaptureMode::Region && !config.region.IsValid()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Region capture requires width >= 2 and height >= 2.");
    }
    if (config.mode == CaptureMode::Window && config.windowHandle == 0 && config.windowTitleQuery.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Window capture requires windowHandle or windowTitleQuery.");
    }
    if (config.resolutionPreset == ResolutionPreset::Custom &&
        (config.customWidth < 16 || config.customHeight < 16)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Custom resolution requires width >= 16 and height >= 16.");
    }
    if (config.systemAudioGain < 0.0f || config.systemAudioGain > 4.0f ||
        config.microphoneGain < 0.0f || config.microphoneGain > 4.0f) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Audio gain must be between 0.0 and 4.0.");
    }
    if (config.bitrateMbpsOverride > 200) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Bitrate override exceeds 200 Mbps limit.");
    }
    const int audioSourceVal = static_cast<int>(config.audioSource);
    if (audioSourceVal < static_cast<int>(AudioSourceMode::System) ||
        audioSourceVal > static_cast<int>(AudioSourceMode::SelectedApp)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Invalid audio source mode.");
    }
    if (config.audioSource == AudioSourceMode::SelectedApp && config.audioAppPid == 0) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            "Selected-app audio capture requires a valid target process ID.");
    }
    const int posVal = static_cast<int>(config.cameraPosition);
    if (posVal < static_cast<int>(CameraPosition::BottomRight) ||
        posVal > static_cast<int>(CameraPosition::TopLeft)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Invalid camera PiP position.");
    }
    const int sizeVal = static_cast<int>(config.cameraSize);
    if (sizeVal < static_cast<int>(CameraSizePreset::Small) ||
        sizeVal > static_cast<int>(CameraSizePreset::Large)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Invalid camera PiP size preset.");
    }
    const int modeVal = static_cast<int>(config.mode);
    if (modeVal < static_cast<int>(CaptureMode::Screen) ||
        modeVal > static_cast<int>(CaptureMode::Camera)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Invalid capture mode.");
    }
    const int tierVal = static_cast<int>(config.cameraTier);
    if (tierVal < static_cast<int>(CameraResolutionTier::P720) ||
        tierVal > static_cast<int>(CameraResolutionTier::P2160)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Invalid camera resolution tier.");
    }
    if (config.compactHevc && config.codec != VideoCodec::Hevc) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Compact HEVC bitrate requires HEVC codec.");
    }
    return ErrorInfo::Success();
}

ErrorInfo ValidateRecordDuration(double durationSec) {
    if (!std::isfinite(durationSec)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Duration must be a finite number.");
    }
    if (durationSec <= 0.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Duration must be > 0 seconds.");
    }
    if (durationSec < kMinRecordDurationSec) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            "Duration is too short (minimum 0.2 seconds).");
    }
    if (durationSec > kMaxRecordDurationSec) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            "Duration exceeds maximum of 12 hours.");
    }
    return ErrorInfo::Success();
}

ErrorInfo ValidateOutputPathAvailable(const std::string& resolvedPathUtf8, bool allowOverwrite) {
    if (resolvedPathUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Output path is empty.");
    }
    const std::filesystem::path p = PathFromUtf8(resolvedPathUtf8);
    std::error_code ec;
    if (std::filesystem::exists(p, ec)) {
        if (allowOverwrite) {
            return ErrorInfo::Success();
        }
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            "Output file already exists (duplicate path overwrite rejected): " + resolvedPathUtf8);
    }
    if (ec) {
        return ErrorInfo::Make(
            ErrorCode::IoError,
            "Failed to inspect output path: " + resolvedPathUtf8 + " (" + ec.message() + ")");
    }
    return ErrorInfo::Success();
}

Dimensions AlignEvenDimensions(uint32_t width, uint32_t height) noexcept {
    uint32_t w = width & ~1u;
    uint32_t h = height & ~1u;
    if (w < 2) w = 2;
    if (h < 2) h = 2;
    return Dimensions{w, h};
}

Dimensions ResolveOutputDimensions(
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    ResolutionPreset preset,
    uint32_t customWidth,
    uint32_t customHeight) noexcept
{
    uint32_t w = sourceWidth;
    uint32_t h = sourceHeight;
    switch (preset) {
        case ResolutionPreset::Original:
            break;
        case ResolutionPreset::P1080:
            w = 1920;
            h = 1080;
            break;
        case ResolutionPreset::P1440:
            w = 2560;
            h = 1440;
            break;
        case ResolutionPreset::P2160:
            w = 3840;
            h = 2160;
            break;
        case ResolutionPreset::Custom:
            w = (customWidth > 0) ? customWidth : sourceWidth;
            h = (customHeight > 0) ? customHeight : sourceHeight;
            break;
    }
    return AlignEvenDimensions(w, h);
}

FittedRect ComputeVideoDestRect(
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    uint32_t outputWidth,
    uint32_t outputHeight,
    bool preserveAspectRatio) noexcept
{
    if (!preserveAspectRatio || sourceWidth == 0 || sourceHeight == 0 || outputWidth == 0 || outputHeight == 0) {
        return FittedRect{0, 0, static_cast<int32_t>(outputWidth), static_cast<int32_t>(outputHeight)};
    }

    const double srcAspect = static_cast<double>(sourceWidth) / static_cast<double>(sourceHeight);
    const double dstAspect = static_cast<double>(outputWidth) / static_cast<double>(outputHeight);
    if (std::fabs(srcAspect - dstAspect) < 1e-3) {
        return FittedRect{0, 0, static_cast<int32_t>(outputWidth), static_cast<int32_t>(outputHeight)};
    }

    uint32_t fitW = outputWidth;
    uint32_t fitH = outputHeight;
    if (srcAspect > dstAspect) {
        // Source is wider than destination -> letterbox top/bottom
        fitW = outputWidth;
        fitH = static_cast<uint32_t>(std::llround(static_cast<double>(outputWidth) / srcAspect));
    } else {
        // Source is taller than destination -> pillarbox left/right
        fitH = outputHeight;
        fitW = static_cast<uint32_t>(std::llround(static_cast<double>(outputHeight) * srcAspect));
    }
    fitW = std::clamp<uint32_t>(fitW & ~1u, 2u, outputWidth);
    fitH = std::clamp<uint32_t>(fitH & ~1u, 2u, outputHeight);

    const int32_t left = static_cast<int32_t>((outputWidth - fitW) / 2) & ~1;
    const int32_t top = static_cast<int32_t>((outputHeight - fitH) / 2) & ~1;
    return FittedRect{left, top, left + static_cast<int32_t>(fitW), top + static_cast<int32_t>(fitH)};
}

RegionRect ClampRegionToBounds(const RegionRect& localRegion, int32_t boundsWidth, int32_t boundsHeight) noexcept {
    if (boundsWidth < 2 || boundsHeight < 2) {
        return RegionRect{0, 0, 0, 0};
    }
    int32_t x0 = std::clamp<int32_t>(localRegion.x, 0, boundsWidth - 2);
    int32_t y0 = std::clamp<int32_t>(localRegion.y, 0, boundsHeight - 2);
    int32_t x1 = std::clamp<int32_t>(localRegion.x + localRegion.width, x0 + 2, boundsWidth);
    int32_t y1 = std::clamp<int32_t>(localRegion.y + localRegion.height, y0 + 2, boundsHeight);
    int32_t w = (x1 - x0) & ~1;
    int32_t h = (y1 - y0) & ~1;
    if (w < 2) w = 2;
    if (h < 2) h = 2;
    return RegionRect{x0, y0, w, h};
}

RegionRect ScaleRegionByDpi(const RegionRect& logicalRegion, float scaleFactor) noexcept {
    if (scaleFactor <= 0.0f) {
        return logicalRegion;
    }
    return RegionRect{
        static_cast<int32_t>(std::llround(logicalRegion.x * scaleFactor)),
        static_cast<int32_t>(std::llround(logicalRegion.y * scaleFactor)),
        static_cast<int32_t>(std::llround(logicalRegion.width * scaleFactor)),
        static_cast<int32_t>(std::llround(logicalRegion.height * scaleFactor))
    };
}

PipLayout ComputePipLayout(
    uint32_t outputWidth,
    uint32_t outputHeight,
    CameraPosition position,
    CameraSizePreset sizePreset) noexcept
{
    PipLayout layout{};
    if (outputWidth < 4 || outputHeight < 4) {
        return layout;
    }

    const int32_t outW = static_cast<int32_t>(outputWidth);
    const int32_t outH = static_cast<int32_t>(outputHeight);
    const int32_t minDim = std::min(outW, outH);

    double ratio = 0.21; // Medium
    switch (sizePreset) {
        case CameraSizePreset::Small:  ratio = 0.15; break;
        case CameraSizePreset::Medium: ratio = 0.21; break;
        case CameraSizePreset::Large:  ratio = 0.28; break;
    }

    int32_t margin = static_cast<int32_t>(std::llround(minDim * 0.032));
    margin = std::clamp(margin, 12, std::max(12, minDim / 6));
    if (margin * 2 >= minDim - 16) {
        margin = std::max(2, minDim / 10);
    }

    const int32_t maxDiameter = std::max(16, minDim - margin * 2);
    int32_t diameter = static_cast<int32_t>(std::llround(minDim * ratio));
    diameter = std::clamp(diameter, std::min(48, maxDiameter), maxDiameter);
    diameter &= ~1; // keep even
    if (diameter < 16) {
        diameter = std::min(maxDiameter, std::max(4, minDim - margin * 2));
    }

    int32_t x = margin;
    int32_t y = margin;
    switch (position) {
        case CameraPosition::TopLeft:
            x = margin;
            y = margin;
            break;
        case CameraPosition::TopRight:
            x = outW - margin - diameter;
            y = margin;
            break;
        case CameraPosition::BottomLeft:
            x = margin;
            y = outH - margin - diameter;
            break;
        case CameraPosition::BottomRight:
        default:
            x = outW - margin - diameter;
            y = outH - margin - diameter;
            break;
    }

    layout.x = std::clamp(x, 0, std::max(0, outW - diameter));
    layout.y = std::clamp(y, 0, std::max(0, outH - diameter));
    layout.width = diameter;
    layout.height = diameter;
    layout.cornerRadius = static_cast<float>(diameter) * 0.5f;
    layout.borderWidth = std::clamp(static_cast<float>(diameter) * 0.012f, 1.5f, 3.5f);
    return layout;
}

CropRectF ComputeCoverCropRect(
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t dstWidth,
    uint32_t dstHeight) noexcept
{
    if (srcWidth == 0 || srcHeight == 0 || dstWidth == 0 || dstHeight == 0) {
        return CropRectF{0.0f, 0.0f, static_cast<float>(srcWidth), static_cast<float>(srcHeight)};
    }

    const double srcAspect = static_cast<double>(srcWidth) / static_cast<double>(srcHeight);
    const double dstAspect = static_cast<double>(dstWidth) / static_cast<double>(dstHeight);

    if (std::fabs(srcAspect - dstAspect) < 1e-4) {
        return CropRectF{0.0f, 0.0f, static_cast<float>(srcWidth), static_cast<float>(srcHeight)};
    }

    if (srcAspect > dstAspect) {
        const float cropW = static_cast<float>(static_cast<double>(srcHeight) * dstAspect);
        const float offsetX = (static_cast<float>(srcWidth) - cropW) * 0.5f;
        return CropRectF{offsetX, 0.0f, cropW, static_cast<float>(srcHeight)};
    }

    const float cropH = static_cast<float>(static_cast<double>(srcWidth) / dstAspect);
    const float offsetY = (static_cast<float>(srcHeight) - cropH) * 0.5f;
    return CropRectF{0.0f, offsetY, static_cast<float>(srcWidth), cropH};
}

uint32_t ComputeTargetBitrateMbps(
    uint32_t width,
    uint32_t height,
    uint32_t fps,
    QualityPreset quality,
    VideoCodec codec,
    uint32_t overrideMbps,
    bool compactHevc) noexcept
{
    if (overrideMbps > 0) {
        return std::clamp<uint32_t>(overrideMbps, 1u, 200u);
    }

    // Reference: 1920x1080 @ 60fps H.264 -> Low=6, Medium=10, High=16, Master=40 Mbps
    const double pixelRatio = (static_cast<double>(width) * static_cast<double>(height)) / (1920.0 * 1080.0);
    const double fpsRatio = (fps >= 45) ? 1.0 : 0.68;

    double base1080p60 = 10.0;
    switch (quality) {
        case QualityPreset::Low:    base1080p60 = 6.0;  break;
        case QualityPreset::Medium: base1080p60 = 10.0; break;
        case QualityPreset::High:   base1080p60 = 16.0; break;
        case QualityPreset::Master: base1080p60 = 40.0; break;
    }

    // HEVC normal = 0.72x of H.264; HEVC compact space-saving = 0.55x (~24% lower than normal HEVC).
    double codecFactor = 1.0;
    if (codec == VideoCodec::Hevc) {
        codecFactor = compactHevc ? 0.55 : 0.72;
    }
    // Sublinear scaling with pixel count (pixels^0.85) so 4K is reasonable without exploding file size
    const double scaled = base1080p60 * std::pow(std::max(0.25, pixelRatio), 0.85) * fpsRatio * codecFactor;
    const uint32_t mbps = static_cast<uint32_t>(std::llround(scaled));
    const uint32_t maxMbps = (quality == QualityPreset::Master) ? 200u : 80u;
    return std::clamp<uint32_t>(mbps, 2u, maxMbps);
}

uint32_t ComputeGopSize(uint32_t fps, QualityPreset quality) noexcept {
    if (fps == 0) {
        return 1;
    }
    if (quality == QualityPreset::Master) {
        return std::max<uint32_t>(1u, fps / 2);
    }
    return std::max<uint32_t>(1u, fps * 2);
}

std::string BuildDefaultRecordingFilename(const std::tm& localTime) {
    char buf[64];
    std::snprintf(
        buf,
        sizeof(buf),
        "MortalSC_%04d%02d%02d_%02d%02d%02d.mp4",
        localTime.tm_year + 1900,
        localTime.tm_mon + 1,
        localTime.tm_mday,
        localTime.tm_hour,
        localTime.tm_min,
        localTime.tm_sec);
    return std::string(buf);
}

std::string ResolveOutputFilePath(
    const std::string& requestedPathUtf8,
    const std::string& defaultDirUtf8,
    const std::tm* timeOverride)
{
    const std::tm tmVal = timeOverride ? *timeOverride : GetCurrentLocalTime();
    const std::string defaultName = BuildDefaultRecordingFilename(tmVal);

    if (requestedPathUtf8.empty()) {
        std::filesystem::path dir = defaultDirUtf8.empty()
            ? std::filesystem::current_path()
            : PathFromUtf8(defaultDirUtf8);
        return PathToUtf8(dir / PathFromUtf8(defaultName));
    }

    const bool trailingSep = (requestedPathUtf8.back() == '/' || requestedPathUtf8.back() == '\\');
    std::filesystem::path p = PathFromUtf8(requestedPathUtf8);

    std::error_code ec;
    if (trailingSep || std::filesystem::is_directory(p, ec)) {
        return PathToUtf8(p / PathFromUtf8(defaultName));
    }

    std::string ext = ToLowerAscii(PathToUtf8(p.extension()));
    if (ext != ".mp4") {
        p += L".mp4";
    }
    return PathToUtf8(p);
}

bool IsProjectRecordingMode(const RecordingConfig& config) noexcept {
    return config.projectMode && !config.minimalMode;
}

std::string ResolveProjectOutputPath(
    const std::string& requestedPathUtf8,
    const std::string& defaultDirUtf8)
{
    return ResolveProjectOutputDirectory(requestedPathUtf8, defaultDirUtf8);
}

} // namespace mortalsc
