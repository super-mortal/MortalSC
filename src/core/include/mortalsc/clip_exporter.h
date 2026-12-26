#pragma once

#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mortalsc {

// Minimum allowed clip duration in seconds to avoid degenerate zero-frame outputs.
inline constexpr double kMinClipDurationSeconds = 0.2;

struct ClipRangeValidation {
    bool valid = false;
    double startSeconds = 0.0;
    double endSeconds = 0.0;
    double durationSeconds = 0.0;
    bool endClampedToSource = false;
    ErrorInfo error{};
};

struct MediaProbeInfo {
    bool valid = false;
    ErrorInfo error{};
    std::string filePath;
    uint64_t fileSizeBytes = 0;
    double durationSeconds = 0.0;

    bool hasVideo = false;
    std::string videoCodec;
    uint32_t videoWidth = 0;
    uint32_t videoHeight = 0;
    uint32_t fpsNum = 30;
    uint32_t fpsDen = 1;
    double nominalFps = 0.0;
    uint32_t rotationDegrees = 0;

    bool hasAudio = false;
    std::string audioCodec;
    uint32_t audioSampleRate = 0;
    uint32_t audioChannels = 0;
};

struct ClipExportRequest {
    std::string sourcePath;
    std::string outputPath;
    double startSeconds = 0.0;
    double endSeconds = 0.0;
    uint32_t videoBitrateMbps = 0; // 0 = automatic from resolution and frame rate
};

struct ClipExportResult {
    bool success = false;
    bool cancelled = false;
    ErrorInfo error{};
    std::string outputPath;
    uint64_t fileSizeBytes = 0;

    double sourceDurationSeconds = 0.0;
    double actualStartSeconds = 0.0;
    double actualEndSeconds = 0.0;
    double exportedDurationSeconds = 0.0;
    bool endClampedToSource = false;

    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    double outputFps = 0.0;
    bool hasAudio = false;

    uint64_t videoFramesWritten = 0;
    uint64_t audioSamplesWritten = 0;
    std::string encoderName;
    bool hardwareAccelerated = false;
    std::vector<std::string> warnings;
};

using ClipProgressCallback = std::function<void(double progress01)>;

// Validates and normalizes a [startSeconds, endSeconds] clip interval.
// When sourceDurationSeconds >= 0 and endSeconds exceeds sourceDurationSeconds,
// endSeconds is clamped to sourceDurationSeconds and endClampedToSource is set to true.
ClipRangeValidation ValidateAndNormalizeClipRange(
    double startSeconds,
    double endSeconds,
    double sourceDurationSeconds = -1.0,
    double minDurationSeconds = kMinClipDurationSeconds) noexcept;

// Sanitizes a filename stem so it contains no Windows reserved path characters.
std::string SanitizeFilenameStem(const std::string& rawStemUtf8);

// Formats a timestamp in compact filename-safe digits: "mmss" (< 1 hour) or "hhmmss" (>= 1 hour).
std::string FormatClipTimeCompact(double seconds);

// Formats a timestamp for human display: "MM:SS.t" (or "H:MM:SS.t" when >= 1 hour).
std::string FormatClipTimestampDisplay(double seconds, bool includeTenths = true);

// Generates a readable, Windows-safe clip filename: "<stem>_clip_<mmss>-<mmss>.mp4".
std::string BuildClipOutputFilename(
    const std::string& sourceFilePathUtf8,
    double startSeconds,
    double endSeconds);

// Resolves a unique output path inside exportDirUtf8 without overwriting existing files
// (appends _2, _3, ... on filename collision).
std::string BuildUniqueClipOutputPath(
    const std::string& sourceFilePathUtf8,
    const std::string& exportDirUtf8,
    double startSeconds,
    double endSeconds);

// Computes normalized streaming progress in [0.0, 0.99] before Finalize() completes.
double ComputeClipExportProgress(
    int64_t currentTimestamp100ns,
    int64_t start100ns,
    int64_t end100ns) noexcept;

// Resolves output MF_MT_VIDEO_ROTATION degrees after SourceReader video processing.
// Clears passthrough rotation when decoded frames are already physically rotated
// (dimensions swapped on 90/270 deg, or current media type reports rotation = 0).
uint32_t ResolveOutputVideoRotation(
    uint32_t nativeRotationDegrees,
    uint32_t nativeWidth,
    uint32_t nativeHeight,
    uint32_t decodedWidth,
    uint32_t decodedHeight,
    bool hasCurrentRotationAttr,
    uint32_t currentRotationDegrees) noexcept;

// Converts interleaved PCM (8/16/24/32-bit int or 32-bit IEEE float, 1..8 channels,
// arbitrary sample rate) into stereo 16-bit signed PCM at outSampleRate (default 48000 Hz).
std::vector<int16_t> ConvertPcmToStereoInt16(
    const uint8_t* inputData,
    size_t inputBytes,
    uint32_t inSampleRate,
    uint32_t inChannels,
    uint32_t inBitsPerSample,
    bool isFloat,
    uint32_t outSampleRate = 48000);

// Queries container duration and stream metadata via native Media Foundation without full decoding.
MediaProbeInfo ProbeMp4MediaInfo(const std::string& mp4PathUtf8);

// Blocking clip transcode & export via Media Foundation (IMFSourceReader -> IMFSinkWriter).
// Outputs H.264 (hardware MFT preferred with automatic software MFT fallback) + AAC 48kHz stereo
// (or video-only if the source has no audio track). Removes partial output files on error or cancel.
ClipExportResult ExportClip(
    const ClipExportRequest& request,
    ClipProgressCallback onProgress = nullptr,
    const std::atomic<bool>* cancelFlag = nullptr);

} // namespace mortalsc
