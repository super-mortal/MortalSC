#pragma once

#include "mortalsc/types.h"

#include <ctime>
#include <string>

namespace mortalsc {

struct Dimensions {
    uint32_t width = 0;
    uint32_t height = 0;
};

struct FittedRect {
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
};

struct PipLayout {
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    float cornerRadius = 0.0f;
    float borderWidth = 2.0f;
};

struct CropRectF {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

// Validates RecordingConfig fields before attempting hardware/system initialization.
ErrorInfo ValidateRecordingConfig(const RecordingConfig& config);

// Minimum / maximum requested recording duration accepted by CLI validation.
constexpr double kMinRecordDurationSec = 0.2;
constexpr double kMaxRecordDurationSec = 12.0 * 3600.0;

// Validates a requested recording duration (rejects NaN/Inf, non-positive, extreme-short < 0.2s, > 12h).
ErrorInfo ValidateRecordDuration(double durationSec);

// Rejects an output path that already exists unless allowOverwrite is true.
ErrorInfo ValidateOutputPathAvailable(const std::string& resolvedPathUtf8, bool allowOverwrite = false);

// Aligns width/height downward to even dimensions (>= 2) required by NV12/H.264/HEVC.
Dimensions AlignEvenDimensions(uint32_t width, uint32_t height) noexcept;

// Resolves output video dimensions from capture source size and preset/custom configuration.
Dimensions ResolveOutputDimensions(
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    ResolutionPreset preset,
    uint32_t customWidth,
    uint32_t customHeight) noexcept;

// Computes destination rectangle inside output frame, preserving aspect ratio (letterbox/pillarbox)
// when preserveAspectRatio is true.
FittedRect ComputeVideoDestRect(
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    uint32_t outputWidth,
    uint32_t outputHeight,
    bool preserveAspectRatio) noexcept;

// Clamps a monitor-local region rectangle to monitor bounds with even >=2 dimensions.
RegionRect ClampRegionToBounds(const RegionRect& localRegion, int32_t boundsWidth, int32_t boundsHeight) noexcept;

// Converts a logical DIP region to physical pixels given DPI scale factor.
RegionRect ScaleRegionByDpi(const RegionRect& logicalRegion, float scaleFactor) noexcept;

// Computes circular Picture-in-Picture overlay bounds, corner radius, and rim stroke width
// for the given output frame dimensions, corner position, and size preset.
PipLayout ComputePipLayout(
    uint32_t outputWidth,
    uint32_t outputHeight,
    CameraPosition position,
    CameraSizePreset sizePreset) noexcept;

// Computes centered "cover" source crop rectangle so source fills destination without distortion.
CropRectF ComputeCoverCropRect(
    uint32_t srcWidth,
    uint32_t srcHeight,
    uint32_t dstWidth,
    uint32_t dstHeight) noexcept;

// Computes recommended target video bitrate in Mbps based on resolution, fps, quality, and codec.
// compactHevc applies the HEVC-only space-saving bitrate (ignored for H.264).
uint32_t ComputeTargetBitrateMbps(
    uint32_t width,
    uint32_t height,
    uint32_t fps,
    QualityPreset quality,
    VideoCodec codec,
    uint32_t overrideMbps = 0,
    bool compactHevc = false) noexcept;

// Computes keyframe interval (GOP size in frames) for the given fps and quality preset.
// Master tier uses a short 0.5-second GOP for responsive editing; other tiers use 2 seconds.
uint32_t ComputeGopSize(uint32_t fps, QualityPreset quality) noexcept;

// Generates default timestamped file name: MortalSC_YYYYMMDD_HHMMSS.mp4
std::string BuildDefaultRecordingFilename(const std::tm& localTime);

// Resolves and normalizes output MP4 path (UTF-8).
// - Empty path -> "<defaultDir>/MortalSC_YYYYMMDD_HHMMSS.mp4"
// - Directory path (trailing separator or existing dir) -> "<dir>/MortalSC_YYYYMMDD_HHMMSS.mp4"
// - Missing .mp4 extension -> appends ".mp4"
std::string ResolveOutputFilePath(
    const std::string& requestedPathUtf8,
    const std::string& defaultDirUtf8,
    const std::tm* timeOverride = nullptr);

// True when the config records a .mortalsc multi-track project package.
// minimalMode ("仅直出单个 MP4") always overrides projectMode.
bool IsProjectRecordingMode(const RecordingConfig& config) noexcept;

// Resolves the .mortalsc output directory for project mode. Accepts .mortalsc,
// directory, or .mp4 paths (extension is replaced with .mortalsc).
std::string ResolveProjectOutputPath(
    const std::string& requestedPathUtf8,
    const std::string& defaultDirUtf8);

} // namespace mortalsc
