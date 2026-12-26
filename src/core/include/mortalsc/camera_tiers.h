#pragma once

#include "mortalsc/config.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mortalsc {

struct CameraFormatCandidate {
    uint32_t width = 0;
    uint32_t height = 0;
    double fps = 30.0;
    uint32_t mediaSubtype = 0; // FourCC value (e.g. 'NV12'); 0 when unknown
    int32_t formatPreference = 0; // lower is better (0 = best)
};

struct CameraFormatSelection {
    bool found = false;
    CameraFormatCandidate format{};
    CameraResolutionTier requestedTier = CameraResolutionTier::P1080;
    CameraResolutionTier actualTier = CameraResolutionTier::P1080;
    bool exactTierMatch = false;
    bool usedFallback = false;
};

const char* ToString(CameraResolutionTier tier) noexcept;

// Enum name in ToString: "720p", "1080p", "1440p", "4k".
Result<CameraResolutionTier> ParseCameraResolutionTier(std::string_view text);

CameraResolutionTier TierForResolution(uint32_t width, uint32_t height) noexcept;
bool IsExactTierResolution(CameraResolutionTier tier, uint32_t width, uint32_t height) noexcept;
Dimensions TierTargetDimensions(CameraResolutionTier tier) noexcept;

std::vector<CameraResolutionTier> AllCameraTiers();
std::vector<CameraResolutionTier> ListSupportedCameraTiers(const std::vector<CameraFormatCandidate>& available);

// Picks the best available native camera format for the requested tier.
// Prefers exact tier resolution, native uncompressed formats, and ~targetFps cadence.
// Falls back to the nearest available tier when the requested one is absent.
CameraFormatSelection SelectCameraFormatForTier(
    const std::vector<CameraFormatCandidate>& available,
    CameraResolutionTier requestedTier,
    double targetFps = 30.0);

// Formats a fallback warning that always reports the actual native resolution and
// only prints a tier label when the format exactly matches that tier.
std::string FormatCameraTierFallbackWarning(
    CameraResolutionTier requestedTier,
    CameraResolutionTier actualTier,
    uint32_t width,
    uint32_t height,
    bool pictureInPicture = false);

} // namespace mortalsc
