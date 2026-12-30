#pragma once

#include "mortalsc/localization.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <string>

namespace mortalsc {

struct SpaceEstimate {
    uint32_t videoBitrateMbps = 0;
    double audioBitrateMbps = 0.0;
    double totalBitrateMbps = 0.0;
    double bytesPerMinute = 0.0;
    double megabytesPerMinute = 0.0; // 1 MB = 1024 * 1024 bytes
    double gigabytesPerHour = 0.0;   // 1 GB = 1024 * 1024 * 1024 bytes
};

// Estimates per-minute recording space from target resolution/fps/codec/quality/compact mode.
constexpr double kDefaultAacAudioBitrateMbps = 0.192; // 192 kbps AAC

SpaceEstimate EstimateRecordingSpace(
    uint32_t width,
    uint32_t height,
    uint32_t fps,
    QualityPreset quality,
    VideoCodec codec,
    bool compactHevc = false,
    uint32_t bitrateOverrideMbps = 0,
    double audioBitrateMbps = 0.0) noexcept;

// UTF-8 Chinese UI string: "预计每分钟约占 XX MB"
std::string FormatSpaceEstimateText(const SpaceEstimate& estimate);

// Same text selected from the localization dictionary for `lang` ("space.estimate.per_minute");
// `AppLanguage::System` resolves to the current app language. Falls back to the Chinese format
// when the dictionary entry is unavailable.
std::string FormatSpaceEstimateText(const SpaceEstimate& estimate, AppLanguage lang);

} // namespace mortalsc
