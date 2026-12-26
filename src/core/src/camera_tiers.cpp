#include "mortalsc/camera_tiers.h"
#include "mortalsc/config.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>

namespace mortalsc {

namespace {

std::string LowerAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

int32_t TierIndex(CameraResolutionTier tier) noexcept {
    return static_cast<int32_t>(tier);
}

bool IsEligibleTierResolution(uint32_t width, uint32_t height) noexcept {
    if (width < 16 || height < 16) {
        return false;
    }
    const uint32_t shortSide = std::min(width, height);
    const uint32_t longSide = std::max(width, height);
    if (longSide < 1000 || shortSide < 650) {
        return false;
    }
    // Reject extreme aspect ratios that are not camera video formats.
    const double aspect = static_cast<double>(longSide) / static_cast<double>(shortSide);
    return aspect >= 1.2 && aspect <= 2.4;
}

int32_t TierFromShortSide(uint32_t shortSide) noexcept {
    if (shortSide >= 1800) return TierIndex(CameraResolutionTier::P2160);
    if (shortSide >= 1300) return TierIndex(CameraResolutionTier::P1440);
    if (shortSide >= 1000) return TierIndex(CameraResolutionTier::P1080);
    return TierIndex(CameraResolutionTier::P720);
}

double FpsPenalty(double fps, double targetFps) noexcept {
    if (fps <= 0.0) {
        return 1e6;
    }
    if (fps + 0.5 >= targetFps) {
        return fps - targetFps; // prefer the smallest cadence at or above target
    }
    return 1000.0 + (targetFps - fps); // fall back to the highest below target
}

bool CandidateBetter(
    const CameraFormatCandidate& a,
    const CameraFormatCandidate& b,
    CameraResolutionTier tier,
    double targetFps) noexcept
{
    const Dimensions target = TierTargetDimensions(tier);
    const int64_t aDiff = std::llabs(static_cast<int64_t>(a.width) - target.width) +
                          std::llabs(static_cast<int64_t>(a.height) - target.height);
    const int64_t bDiff = std::llabs(static_cast<int64_t>(b.width) - target.width) +
                          std::llabs(static_cast<int64_t>(b.height) - target.height);
    if (aDiff != bDiff) {
        return aDiff < bDiff;
    }
    if (a.formatPreference != b.formatPreference) {
        return a.formatPreference < b.formatPreference;
    }
    const double af = FpsPenalty(a.fps, targetFps);
    const double bf = FpsPenalty(b.fps, targetFps);
    if (std::fabs(af - bf) > 1e-6) {
        return af < bf;
    }
    const uint64_t aPixels = static_cast<uint64_t>(a.width) * a.height;
    const uint64_t bPixels = static_cast<uint64_t>(b.width) * b.height;
    if (aPixels != bPixels) {
        return aPixels > bPixels;
    }
    return a.fps > b.fps;
}

} // namespace

const char* ToString(CameraResolutionTier tier) noexcept {
    switch (tier) {
        case CameraResolutionTier::P720: return "720p";
        case CameraResolutionTier::P1080: return "1080p";
        case CameraResolutionTier::P1440: return "1440p";
        case CameraResolutionTier::P2160: return "4k";
        default: return "1080p";
    }
}

Result<CameraResolutionTier> ParseCameraResolutionTier(std::string_view text) {
    const std::string t = LowerAscii(text);
    if (t == "720" || t == "720p" || t == "hd") {
        return Result<CameraResolutionTier>::Success(CameraResolutionTier::P720);
    }
    if (t == "1080" || t == "1080p" || t == "fhd") {
        return Result<CameraResolutionTier>::Success(CameraResolutionTier::P1080);
    }
    if (t == "1440" || t == "1440p" || t == "2k") {
        return Result<CameraResolutionTier>::Success(CameraResolutionTier::P1440);
    }
    if (t == "4k" || t == "2160" || t == "2160p" || t == "uhd") {
        return Result<CameraResolutionTier>::Success(CameraResolutionTier::P2160);
    }
    return Result<CameraResolutionTier>::Failure(
        ErrorCode::InvalidArgument,
        "Invalid camera resolution tier (expected 720p|1080p|1440p|4k): " + std::string(text));
}

Dimensions TierTargetDimensions(CameraResolutionTier tier) noexcept {
    switch (tier) {
        case CameraResolutionTier::P720:  return Dimensions{1280, 720};
        case CameraResolutionTier::P1080: return Dimensions{1920, 1080};
        case CameraResolutionTier::P1440: return Dimensions{2560, 1440};
        case CameraResolutionTier::P2160: return Dimensions{3840, 2160};
        default: return Dimensions{1920, 1080};
    }
}

CameraResolutionTier TierForResolution(uint32_t width, uint32_t height) noexcept {
    if (width < 16 || height < 16) {
        return CameraResolutionTier::P720;
    }
    const uint32_t shortSide = std::min(width, height);
    const int32_t idx = TierFromShortSide(shortSide);
    return static_cast<CameraResolutionTier>(std::clamp(idx, 0, 3));
}

bool IsExactTierResolution(CameraResolutionTier tier, uint32_t width, uint32_t height) noexcept {
    const Dimensions target = TierTargetDimensions(tier);
    // Accept minor sensor rounding differences (<= 2%).
    const auto near = [](uint32_t value, uint32_t expected) {
        const uint32_t tol = std::max<uint32_t>(4, expected * 2 / 100);
        const uint32_t diff = (value > expected) ? (value - expected) : (expected - value);
        return diff <= tol;
    };
    const bool landscape = width >= height;
    if (landscape) {
        return near(width, target.width) && near(height, target.height);
    }
    return near(width, target.height) && near(height, target.width);
}

std::vector<CameraResolutionTier> AllCameraTiers() {
    return {
        CameraResolutionTier::P720,
        CameraResolutionTier::P1080,
        CameraResolutionTier::P1440,
        CameraResolutionTier::P2160
    };
}

std::vector<CameraResolutionTier> ListSupportedCameraTiers(const std::vector<CameraFormatCandidate>& available) {
    bool supported[4] = {false, false, false, false};
    for (const auto& candidate : available) {
        if (!IsEligibleTierResolution(candidate.width, candidate.height) || candidate.fps <= 0.0) {
            continue;
        }
        // Only list a tier when the native format actually matches that tier's
        // standard resolution (allowing minor sensor rounding tolerance). Non-standard
        // formats such as 1600x1200 must not masquerade as 1080p.
        for (int i = 0; i < 4; ++i) {
            const auto tier = static_cast<CameraResolutionTier>(i);
            if (IsExactTierResolution(tier, candidate.width, candidate.height)) {
                supported[i] = true;
            }
        }
    }
    std::vector<CameraResolutionTier> tiers;
    for (int i = 0; i < 4; ++i) {
        if (supported[i]) {
            tiers.push_back(static_cast<CameraResolutionTier>(i));
        }
    }
    return tiers;
}

CameraFormatSelection SelectCameraFormatForTier(
    const std::vector<CameraFormatCandidate>& available,
    CameraResolutionTier requestedTier,
    double targetFps)
{
    CameraFormatSelection result{};
    result.requestedTier = requestedTier;
    result.actualTier = requestedTier;

    const double fpsTarget = (targetFps > 0.5) ? targetFps : 30.0;

    bool tierBestFound[4] = {false, false, false, false};
    CameraFormatCandidate tierBest[4]{};

    const CameraFormatCandidate* bestOverall = nullptr;
    for (const auto& candidate : available) {
        if (candidate.width < 16 || candidate.height < 16 || candidate.fps <= 0.0) {
            continue;
        }
        if (bestOverall == nullptr) {
            bestOverall = &candidate;
        } else {
            const double aFps = FpsPenalty(candidate.fps, fpsTarget);
            const double bFps = FpsPenalty(bestOverall->fps, fpsTarget);
            const uint64_t aPixels = static_cast<uint64_t>(candidate.width) * candidate.height;
            const uint64_t bPixels = static_cast<uint64_t>(bestOverall->width) * bestOverall->height;
            if (aPixels > bPixels ||
                (aPixels == bPixels && candidate.formatPreference < bestOverall->formatPreference) ||
                (aPixels == bPixels && candidate.formatPreference == bestOverall->formatPreference && aFps < bFps)) {
                bestOverall = &candidate;
            }
        }
        if (!IsEligibleTierResolution(candidate.width, candidate.height)) {
            continue;
        }
        int32_t idx = -1;
        for (int i = 0; i < 4; ++i) {
            if (IsExactTierResolution(static_cast<CameraResolutionTier>(i), candidate.width, candidate.height)) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            continue; // Non-standard native format; kept only as bestOverall fallback.
        }
        const CameraResolutionTier candidateTier = static_cast<CameraResolutionTier>(idx);
        if (!tierBestFound[idx] || CandidateBetter(candidate, tierBest[idx], candidateTier, fpsTarget)) {
            tierBest[idx] = candidate;
            tierBestFound[idx] = true;
        }
    }

    const int32_t requestedIdx = std::clamp(TierIndex(requestedTier), 0, 3);
    int32_t chosenIdx = -1;
    if (tierBestFound[requestedIdx]) {
        chosenIdx = requestedIdx;
    } else {
        // Prefer the nearest lower tier, then the nearest higher tier.
        for (int i = requestedIdx - 1; i >= 0; --i) {
            if (tierBestFound[i]) {
                chosenIdx = i;
                break;
            }
        }
        if (chosenIdx < 0) {
            for (int i = requestedIdx + 1; i < 4; ++i) {
                if (tierBestFound[i]) {
                    chosenIdx = i;
                    break;
                }
            }
        }
    }

    if (chosenIdx >= 0) {
        result.found = true;
        result.format = tierBest[chosenIdx];
        result.actualTier = static_cast<CameraResolutionTier>(chosenIdx);
        result.exactTierMatch = IsExactTierResolution(requestedTier, result.format.width, result.format.height);
        result.usedFallback = (chosenIdx != requestedIdx) || !result.exactTierMatch;
        return result;
    }

    if (bestOverall != nullptr) {
        result.found = true;
        result.format = *bestOverall;
        result.actualTier = TierForResolution(bestOverall->width, bestOverall->height);
        result.exactTierMatch = false;
        result.usedFallback = true;
    }
    return result;
}

std::string FormatCameraTierFallbackWarning(
    CameraResolutionTier requestedTier,
    CameraResolutionTier actualTier,
    uint32_t width,
    uint32_t height,
    bool pictureInPicture)
{
    std::string message = "Requested camera resolution " + std::string(ToString(requestedTier)) +
                          " is not available";
    if (pictureInPicture) {
        message += " for PiP";
    }
    if (IsExactTierResolution(actualTier, width, height)) {
        message += "; using native " + std::string(ToString(actualTier)) + " (" +
                   std::to_string(width) + "x" + std::to_string(height) + ").";
    } else {
        message += "; using native camera resolution " +
                   std::to_string(width) + "x" + std::to_string(height) + ".";
    }
    return message;
}

} // namespace mortalsc
