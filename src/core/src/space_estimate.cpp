#include "mortalsc/space_estimate.h"
#include "mortalsc/config.h"
#include "mortalsc/localization.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string_view>

namespace mortalsc {

SpaceEstimate EstimateRecordingSpace(
    uint32_t width,
    uint32_t height,
    uint32_t fps,
    QualityPreset quality,
    VideoCodec codec,
    bool compactHevc,
    uint32_t bitrateOverrideMbps,
    double audioBitrateMbps) noexcept
{
    SpaceEstimate est{};
    est.videoBitrateMbps = ComputeTargetBitrateMbps(
        width, height, fps, quality, codec, bitrateOverrideMbps, compactHevc);
    est.audioBitrateMbps = std::max(0.0, audioBitrateMbps);
    est.totalBitrateMbps = static_cast<double>(est.videoBitrateMbps) + est.audioBitrateMbps;

    const double bitsPerMinute = est.totalBitrateMbps * 1'000'000.0 * 60.0;
    est.bytesPerMinute = bitsPerMinute / 8.0;
    est.megabytesPerMinute = est.bytesPerMinute / (1024.0 * 1024.0);
    est.gigabytesPerHour = (est.bytesPerMinute * 60.0) / (1024.0 * 1024.0 * 1024.0);
    return est;
}

std::string FormatSpaceEstimateText(const SpaceEstimate& estimate) {
    const long long mb = std::max<long long>(1, std::llround(estimate.megabytesPerMinute));
    char buf[96];
    std::snprintf(buf, sizeof(buf), "预计每分钟约占 %lld MB", mb);
    return std::string(buf);
}

std::string FormatSpaceEstimateText(const SpaceEstimate& estimate, AppLanguage lang) {
    const long long mb = std::max<long long>(1, std::llround(estimate.megabytesPerMinute));
    std::string fmt(LocalizeKey("space.estimate.per_minute", lang));
    if (fmt.empty()) {
        return FormatSpaceEstimateText(estimate);
    }
    static constexpr std::string_view kPlaceholder = "{0}";
    const std::string number = std::to_string(mb);
    size_t pos = 0;
    while ((pos = fmt.find(kPlaceholder, pos)) != std::string::npos) {
        fmt.replace(pos, kPlaceholder.size(), number);
        pos += number.size();
    }
    return fmt;
}

} // namespace mortalsc
