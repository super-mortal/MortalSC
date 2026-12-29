#include "mortalsc/canvas_layout.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>

namespace mortalsc {

namespace {

std::string ToLowerAscii(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool IsFinitePositive(double v) noexcept {
    return std::isfinite(v) && v > 0.0;
}

} // namespace

const char* ToString(CanvasAspectPreset preset) noexcept {
    switch (preset) {
        case CanvasAspectPreset::Adaptive: return "adaptive";
        case CanvasAspectPreset::Ratio16x9: return "16:9";
        case CanvasAspectPreset::Ratio9x16: return "9:16";
        case CanvasAspectPreset::Ratio4x3: return "4:3";
        case CanvasAspectPreset::Ratio3x4: return "3:4";
        case CanvasAspectPreset::Ratio1x1: return "1:1";
        case CanvasAspectPreset::Ratio239x100: return "2.39:1";
        case CanvasAspectPreset::Ratio100x239: return "1:2.39";
        case CanvasAspectPreset::Custom: return "custom";
    }
    return "adaptive";
}

bool ParseCanvasAspectPreset(const std::string& text, CanvasAspectPreset& out) noexcept {
    const std::string lower = ToLowerAscii(text);
    if (lower == "adaptive" || lower == "auto") {
        out = CanvasAspectPreset::Adaptive;
        return true;
    }
    if (lower == "16:9") {
        out = CanvasAspectPreset::Ratio16x9;
        return true;
    }
    if (lower == "9:16") {
        out = CanvasAspectPreset::Ratio9x16;
        return true;
    }
    if (lower == "4:3") {
        out = CanvasAspectPreset::Ratio4x3;
        return true;
    }
    if (lower == "3:4") {
        out = CanvasAspectPreset::Ratio3x4;
        return true;
    }
    if (lower == "1:1") {
        out = CanvasAspectPreset::Ratio1x1;
        return true;
    }
    if (lower == "2.39:1") {
        out = CanvasAspectPreset::Ratio239x100;
        return true;
    }
    if (lower == "1:2.39") {
        out = CanvasAspectPreset::Ratio100x239;
        return true;
    }
    if (lower == "custom") {
        out = CanvasAspectPreset::Custom;
        return true;
    }
    return false;
}

const char* ToString(CropScope scope) noexcept {
    switch (scope) {
        case CropScope::SourceWide: return "source";
        case CropScope::ClipOverride: return "clip";
    }
    return "source";
}

bool ParseCropScope(const std::string& text, CropScope& out) noexcept {
    const std::string lower = ToLowerAscii(text);
    if (lower == "source" || lower == "source_wide" || lower == "sourcewide") {
        out = CropScope::SourceWide;
        return true;
    }
    if (lower == "clip" || lower == "clip_override" || lower == "clipoverride") {
        out = CropScope::ClipOverride;
        return true;
    }
    return false;
}

double GetPresetAspectRatio(CanvasAspectPreset preset) noexcept {
    switch (preset) {
        case CanvasAspectPreset::Ratio16x9: return 16.0 / 9.0;
        case CanvasAspectPreset::Ratio9x16: return 9.0 / 16.0;
        case CanvasAspectPreset::Ratio4x3: return 4.0 / 3.0;
        case CanvasAspectPreset::Ratio3x4: return 3.0 / 4.0;
        case CanvasAspectPreset::Ratio1x1: return 1.0;
        case CanvasAspectPreset::Ratio239x100: return 2.39;
        case CanvasAspectPreset::Ratio100x239: return 1.0 / 2.39;
        case CanvasAspectPreset::Adaptive:
        case CanvasAspectPreset::Custom:
        default:
            return 0.0;
    }
}

uint32_t AlignEvenFloor(uint32_t value, uint32_t minEven) noexcept {
    const uint32_t minVal = (minEven < 2u) ? 2u : (minEven & ~1u);
    if (value <= minVal) {
        return minVal;
    }
    return value & ~1u;
}

uint32_t AlignEvenNearest(double value, uint32_t minEven) noexcept {
    const uint32_t minVal = (minEven < 2u) ? 2u : (minEven & ~1u);
    if (!std::isfinite(value) || value <= static_cast<double>(minVal)) {
        return minVal;
    }
    const double clamped = std::min(value, static_cast<double>(kHevcSanityMaxCanvasEdgePx));
    const double roundedPairs = std::round(clamped * 0.5);
    const uint32_t evenVal = static_cast<uint32_t>(std::max(1.0, roundedPairs)) * 2u;
    return std::max(evenVal, minVal);
}

ResolvedCanvasDimensions ApplyCodecDimensionPolicy(
    uint32_t width,
    uint32_t height,
    VideoCodec codec) noexcept
{
    ResolvedCanvasDimensions result{};
    const uint32_t rawW = AlignEvenFloor(width, 2u);
    const uint32_t rawH = AlignEvenFloor(height, 2u);
    result.rawWidth = rawW;
    result.rawHeight = rawH;

    const uint32_t maxEdgeLimit =
        (codec == VideoCodec::H264) ? kH264MaxCanvasEdgePx : kHevcSanityMaxCanvasEdgePx;
    const uint32_t currentMaxEdge = std::max(rawW, rawH);

    if (currentMaxEdge > maxEdgeLimit) {
        const double scale = static_cast<double>(maxEdgeLimit) / static_cast<double>(currentMaxEdge);
        uint32_t scaledW = AlignEvenFloor(
            static_cast<uint32_t>(std::floor(static_cast<double>(rawW) * scale + 1e-9)), 2u);
        uint32_t scaledH = AlignEvenFloor(
            static_cast<uint32_t>(std::floor(static_cast<double>(rawH) * scale + 1e-9)), 2u);
        scaledW = std::min(scaledW, maxEdgeLimit);
        scaledH = std::min(scaledH, maxEdgeLimit);
        result.width = scaledW;
        result.height = scaledH;
        result.clampedForCodec = true;
        result.scaleFactor = static_cast<double>(std::max(scaledW, scaledH)) /
                             static_cast<double>(currentMaxEdge);
    } else {
        result.width = rawW;
        result.height = rawH;
        result.clampedForCodec = false;
        result.scaleFactor = 1.0;
    }

    result.effectiveAspect = static_cast<double>(result.width) / static_cast<double>(result.height);
    return result;
}

ErrorInfo ValidateCropRect(
    const NormalizedRect2D& rect,
    double minWidth,
    double minHeight)
{
    if (!std::isfinite(rect.left) || !std::isfinite(rect.top) ||
        !std::isfinite(rect.width) || !std::isfinite(rect.height)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Crop rectangle contains non-finite values.");
    }
    const double minW = std::clamp(minWidth, 1e-4, 1.0);
    const double minH = std::clamp(minHeight, 1e-4, 1.0);
    constexpr double kEps = 1e-6;
    if (rect.left < -kEps || rect.top < -kEps) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Crop rectangle origin must be >= 0.");
    }
    if (rect.width < minW - kEps || rect.height < minH - kEps) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Crop rectangle is smaller than the minimum size.");
    }
    if (rect.Right() > 1.0 + kEps || rect.Bottom() > 1.0 + kEps) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Crop rectangle exceeds normalized [0, 1] bounds.");
    }
    return ErrorInfo::Success();
}

NormalizedRect2D ClampCropRect(
    const NormalizedRect2D& rect,
    double minWidth,
    double minHeight) noexcept
{
    const double minW = std::clamp(std::isfinite(minWidth) ? minWidth : kMinCropNormalizedSize, 1e-4, 1.0);
    const double minH = std::clamp(std::isfinite(minHeight) ? minHeight : kMinCropNormalizedSize, 1e-4, 1.0);

    double w = std::isfinite(rect.width) ? std::clamp(rect.width, minW, 1.0) : 1.0;
    double h = std::isfinite(rect.height) ? std::clamp(rect.height, minH, 1.0) : 1.0;
    double l = std::isfinite(rect.left) ? std::clamp(rect.left, 0.0, 1.0 - w) : 0.0;
    double t = std::isfinite(rect.top) ? std::clamp(rect.top, 0.0, 1.0 - h) : 0.0;
    return NormalizedRect2D{l, t, w, h};
}

bool IsIdentityCrop(const NormalizedRect2D& rect, double epsilon) noexcept {
    return std::abs(rect.left) <= epsilon &&
           std::abs(rect.top) <= epsilon &&
           std::abs(rect.width - 1.0) <= epsilon &&
           std::abs(rect.height - 1.0) <= epsilon;
}

ErrorInfo ValidateCanvasLayoutConfig(const CanvasLayoutConfig& config) {
    if (!std::isfinite(config.paddingRatio) ||
        config.paddingRatio < 0.0 ||
        config.paddingRatio > kMaxCanvasPaddingRatio + 1e-9) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            "Canvas paddingRatio must be finite and within [0.0, 0.40].");
    }

    if (config.aspectPreset == CanvasAspectPreset::Custom) {
        const bool hasExplicitPixels = (config.customWidth > 0u || config.customHeight > 0u);
        if (hasExplicitPixels) {
            if (config.customWidth < 2u || config.customHeight < 2u ||
                config.customWidth > kHevcSanityMaxCanvasEdgePx ||
                config.customHeight > kHevcSanityMaxCanvasEdgePx) {
                return ErrorInfo::Make(
                    ErrorCode::InvalidArgument,
                    "Custom canvas dimensions must be between 2 and 16384 pixels.");
            }
        } else {
            if (!IsFinitePositive(config.customAspectWidth) ||
                !IsFinitePositive(config.customAspectHeight)) {
                return ErrorInfo::Make(
                    ErrorCode::InvalidArgument,
                    "Custom aspect ratio width and height must be positive finite numbers.");
            }
            const double ratio = config.customAspectWidth / config.customAspectHeight;
            if (ratio < 0.1 || ratio > 10.0) {
                return ErrorInfo::Make(
                    ErrorCode::InvalidArgument,
                    "Custom aspect ratio is out of supported range [0.1, 10.0].");
            }
        }
    }

    return ValidateCropRect(config.crop.rect);
}

Result<ResolvedCanvasDimensions> ResolveCanvasDimensions(
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    const CanvasLayoutConfig& config,
    VideoCodec codec)
{
    if (sourceWidth < 2u || sourceHeight < 2u) {
        return Result<ResolvedCanvasDimensions>::Failure(
            ErrorCode::InvalidArgument,
            "Source dimensions must be at least 2x2 pixels.");
    }
    const ErrorInfo cfgErr = ValidateCanvasLayoutConfig(config);
    if (!cfgErr.Ok()) {
        return Result<ResolvedCanvasDimensions>::Failure(cfgErr);
    }

    const NormalizedRect2D crop = ClampCropRect(config.crop.rect);
    const double croppedW = std::max(2.0, static_cast<double>(sourceWidth) * crop.width);
    const double croppedH = std::max(2.0, static_cast<double>(sourceHeight) * crop.height);
    const double croppedAspect = croppedW / croppedH;
    const double pad = std::clamp(config.paddingRatio, 0.0, kMaxCanvasPaddingRatio);
    const double innerFraction = std::max(0.20, 1.0 - 2.0 * pad);

    double desiredW = croppedW;
    double desiredH = croppedH;

    if (config.aspectPreset == CanvasAspectPreset::Custom &&
        config.customWidth >= 2u && config.customHeight >= 2u) {
        desiredW = static_cast<double>(config.customWidth);
        desiredH = static_cast<double>(config.customHeight);
    } else {
        double targetAspect = croppedAspect;
        if (config.aspectPreset == CanvasAspectPreset::Custom) {
            targetAspect = config.customAspectWidth / config.customAspectHeight;
        } else if (config.aspectPreset != CanvasAspectPreset::Adaptive) {
            targetAspect = GetPresetAspectRatio(config.aspectPreset);
        }

        // Preserve cropped source pixel density inside the padded content box.
        // Because padding is defined as a fraction of the canvas short edge on each side:
        //   innerW = W - 2 * pad * min(W, H)
        //   innerH = H - 2 * pad * min(W, H)
        // Solve for (W, H) with W / H = targetAspect such that innerW >= croppedW and innerH >= croppedH.
        if (targetAspect >= 1.0) {
            // Short edge is H.
            // innerH = H * (1 - 2 * pad) >= croppedH -> H >= croppedH / (1 - 2 * pad)
            // innerW = H * (targetAspect - 2 * pad) >= croppedW -> H >= croppedW / (targetAspect - 2 * pad)
            const double hFromHeight = croppedH / innerFraction;
            const double hFromWidth = croppedW / std::max(0.20, targetAspect - 2.0 * pad);
            desiredH = std::max(hFromHeight, hFromWidth);
            desiredW = desiredH * targetAspect;
        } else {
            // Short edge is W.
            // innerW = W * (1 - 2 * pad) >= croppedW -> W >= croppedW / (1 - 2 * pad)
            // innerH = W * (1 / targetAspect - 2 * pad) >= croppedH
            const double wFromWidth = croppedW / innerFraction;
            const double wFromHeight = croppedH / std::max(0.20, (1.0 / targetAspect) - 2.0 * pad);
            desiredW = std::max(wFromWidth, wFromHeight);
            desiredH = desiredW / targetAspect;
        }
    }

    const uint32_t rawEvenW = AlignEvenNearest(desiredW, 2u);
    const uint32_t rawEvenH = AlignEvenNearest(desiredH, 2u);
    return Result<ResolvedCanvasDimensions>::Success(
        ApplyCodecDimensionPolicy(rawEvenW, rawEvenH, codec));
}

NormalizedRect2D ComputeFittedContentViewportNorm(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& containerInCanvasNorm) noexcept
{
    if (canvasWidth == 0u || canvasHeight == 0u || sourceWidth == 0u || sourceHeight == 0u) {
        return containerInCanvasNorm;
    }

    const NormalizedRect2D crop = ClampCropRect(cropRect);
    const double croppedPxW = std::max(1.0, static_cast<double>(sourceWidth) * crop.width);
    const double croppedPxH = std::max(1.0, static_cast<double>(sourceHeight) * crop.height);
    const double contentAspect = croppedPxW / croppedPxH;

    const double containerPxW = std::max(1.0, containerInCanvasNorm.width * static_cast<double>(canvasWidth));
    const double containerPxH = std::max(1.0, containerInCanvasNorm.height * static_cast<double>(canvasHeight));
    const double containerAspect = containerPxW / containerPxH;

    double fittedPxW = containerPxW;
    double fittedPxH = containerPxH;
    if (contentAspect > containerAspect) {
        fittedPxH = containerPxW / contentAspect;
    } else {
        fittedPxW = containerPxH * contentAspect;
    }

    const double normW = fittedPxW / static_cast<double>(canvasWidth);
    const double normH = fittedPxH / static_cast<double>(canvasHeight);
    const double normL = containerInCanvasNorm.left + (containerInCanvasNorm.width - normW) * 0.5;
    const double normT = containerInCanvasNorm.top + (containerInCanvasNorm.height - normH) * 0.5;
    return NormalizedRect2D{normL, normT, normW, normH};
}

CanvasMappedPoint MapSourceNormalizedToCanvasNormalized(
    const NormalizedPoint2D& sourceNorm,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm) noexcept
{
    CanvasMappedPoint out{};
    const double cropW = std::max(1e-9, cropRect.width);
    const double cropH = std::max(1e-9, cropRect.height);

    const double localU = (sourceNorm.x - cropRect.left) / cropW;
    const double localV = (sourceNorm.y - cropRect.top) / cropH;
    constexpr double kEps = 1e-6;
    out.insideBounds = (localU >= -kEps && localU <= 1.0 + kEps &&
                        localV >= -kEps && localV <= 1.0 + kEps);
    out.point.x = contentViewportInCanvasNorm.left + localU * contentViewportInCanvasNorm.width;
    out.point.y = contentViewportInCanvasNorm.top + localV * contentViewportInCanvasNorm.height;
    return out;
}

CanvasMappedPoint MapCanvasNormalizedToSourceNormalized(
    const NormalizedPoint2D& canvasNorm,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm) noexcept
{
    CanvasMappedPoint out{};
    const double vpW = std::max(1e-9, contentViewportInCanvasNorm.width);
    const double vpH = std::max(1e-9, contentViewportInCanvasNorm.height);

    const double localU = (canvasNorm.x - contentViewportInCanvasNorm.left) / vpW;
    const double localV = (canvasNorm.y - contentViewportInCanvasNorm.top) / vpH;
    constexpr double kEps = 1e-6;
    out.insideBounds = (localU >= -kEps && localU <= 1.0 + kEps &&
                        localV >= -kEps && localV <= 1.0 + kEps);
    out.point.x = cropRect.left + localU * cropRect.width;
    out.point.y = cropRect.top + localV * cropRect.height;
    return out;
}

PixelPoint2D MapSourceNormalizedToCanvasPixel(
    const NormalizedPoint2D& sourceNorm,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm,
    uint32_t canvasWidth,
    uint32_t canvasHeight) noexcept
{
    const auto mapped = MapSourceNormalizedToCanvasNormalized(
        sourceNorm, cropRect, contentViewportInCanvasNorm);
    return PixelPoint2D{
        mapped.point.x * static_cast<double>(canvasWidth),
        mapped.point.y * static_cast<double>(canvasHeight)};
}

CanvasMappedPoint MapCanvasPixelToSourceNormalized(
    const PixelPoint2D& canvasPixel,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm,
    uint32_t canvasWidth,
    uint32_t canvasHeight) noexcept
{
    if (canvasWidth == 0u || canvasHeight == 0u) {
        return CanvasMappedPoint{};
    }
    const NormalizedPoint2D canvasNorm{
        canvasPixel.x / static_cast<double>(canvasWidth),
        canvasPixel.y / static_cast<double>(canvasHeight)};
    return MapCanvasNormalizedToSourceNormalized(canvasNorm, cropRect, contentViewportInCanvasNorm);
}

NormalizedRect2D MapSourceRectToCanvasRect(
    const NormalizedRect2D& sourceRectNorm,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm) noexcept
{
    const auto tl = MapSourceNormalizedToCanvasNormalized(
        NormalizedPoint2D{sourceRectNorm.left, sourceRectNorm.top},
        cropRect,
        contentViewportInCanvasNorm);
    const auto br = MapSourceNormalizedToCanvasNormalized(
        NormalizedPoint2D{sourceRectNorm.Right(), sourceRectNorm.Bottom()},
        cropRect,
        contentViewportInCanvasNorm);
    return NormalizedRect2D{
        tl.point.x,
        tl.point.y,
        br.point.x - tl.point.x,
        br.point.y - tl.point.y};
}

NormalizedRect2D MapCanvasRectToSourceRect(
    const NormalizedRect2D& canvasRectNorm,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm) noexcept
{
    const auto tl = MapCanvasNormalizedToSourceNormalized(
        NormalizedPoint2D{canvasRectNorm.left, canvasRectNorm.top},
        cropRect,
        contentViewportInCanvasNorm);
    const auto br = MapCanvasNormalizedToSourceNormalized(
        NormalizedPoint2D{canvasRectNorm.Right(), canvasRectNorm.Bottom()},
        cropRect,
        contentViewportInCanvasNorm);
    return NormalizedRect2D{
        tl.point.x,
        tl.point.y,
        br.point.x - tl.point.x,
        br.point.y - tl.point.y};
}

NormalizedRect2D DragCropRect(
    const NormalizedRect2D& original,
    CropDragHandle handle,
    double dxNorm,
    double dyNorm,
    double minWidthNorm,
    double minHeightNorm,
    double lockedAspectRatio,
    uint32_t sourceWidth,
    uint32_t sourceHeight) noexcept
{
    const double minW = std::clamp(std::isfinite(minWidthNorm) ? minWidthNorm : kMinCropNormalizedSize, 1e-4, 1.0);
    const double minH = std::clamp(std::isfinite(minHeightNorm) ? minHeightNorm : kMinCropNormalizedSize, 1e-4, 1.0);
    const NormalizedRect2D orig = ClampCropRect(original, minW, minH);
    const double dx = std::isfinite(dxNorm) ? dxNorm : 0.0;
    const double dy = std::isfinite(dyNorm) ? dyNorm : 0.0;

    if (handle == CropDragHandle::None) {
        return orig;
    }

    if (handle == CropDragHandle::Move) {
        const double newL = std::clamp(orig.left + dx, 0.0, 1.0 - orig.width);
        const double newT = std::clamp(orig.top + dy, 0.0, 1.0 - orig.height);
        return NormalizedRect2D{newL, newT, orig.width, orig.height};
    }

    double left = orig.left;
    double top = orig.top;
    double right = orig.Right();
    double bottom = orig.Bottom();

    const bool movesLeft = (handle == CropDragHandle::Left ||
                            handle == CropDragHandle::TopLeft ||
                            handle == CropDragHandle::BottomLeft);
    const bool movesRight = (handle == CropDragHandle::Right ||
                             handle == CropDragHandle::TopRight ||
                             handle == CropDragHandle::BottomRight);
    const bool movesTop = (handle == CropDragHandle::Top ||
                           handle == CropDragHandle::TopLeft ||
                           handle == CropDragHandle::TopRight);
    const bool movesBottom = (handle == CropDragHandle::Bottom ||
                              handle == CropDragHandle::BottomLeft ||
                              handle == CropDragHandle::BottomRight);

    if (movesLeft) {
        left = std::clamp(orig.left + dx, 0.0, right - minW);
    }
    if (movesRight) {
        right = std::clamp(orig.Right() + dx, left + minW, 1.0);
    }
    if (movesTop) {
        top = std::clamp(orig.top + dy, 0.0, bottom - minH);
    }
    if (movesBottom) {
        bottom = std::clamp(orig.Bottom() + dy, top + minH, 1.0);
    }

    if (lockedAspectRatio > 0.0 && std::isfinite(lockedAspectRatio) &&
        sourceWidth > 0u && sourceHeight > 0u) {
        // Convert pixel aspect ratio into normalized-space width/height ratio:
        // (wNorm * srcW) / (hNorm * srcH) = lockedAspectRatio
        // => wNorm / hNorm = lockedAspectRatio * srcH / srcW
        const double normRatio = lockedAspectRatio *
                                 static_cast<double>(sourceHeight) /
                                 static_cast<double>(sourceWidth);
        if (normRatio > 1e-6) {
            const bool horizontalOnly = (handle == CropDragHandle::Left || handle == CropDragHandle::Right);
            const bool verticalOnly = (handle == CropDragHandle::Top || handle == CropDragHandle::Bottom);

            double w = right - left;
            double h = bottom - top;

            if (horizontalOnly) {
                const double cy = orig.CenterY();
                const double maxH = 2.0 * std::min(cy, 1.0 - cy);
                h = std::clamp(w / normRatio, minH, std::max(minH, maxH));
                w = h * normRatio;
                if (movesLeft) {
                    const double maxW = right;
                    if (w > maxW) {
                        w = maxW;
                        h = w / normRatio;
                    }
                    left = right - w;
                } else {
                    const double maxW = 1.0 - left;
                    if (w > maxW) {
                        w = maxW;
                        h = w / normRatio;
                    }
                    right = left + w;
                }
                top = std::clamp(cy - h * 0.5, 0.0, 1.0 - h);
                bottom = top + h;
            } else if (verticalOnly) {
                const double cx = orig.CenterX();
                const double maxW = 2.0 * std::min(cx, 1.0 - cx);
                w = std::clamp(h * normRatio, minW, std::max(minW, maxW));
                h = w / normRatio;
                if (movesTop) {
                    const double maxH = bottom;
                    if (h > maxH) {
                        h = maxH;
                        w = h * normRatio;
                    }
                    top = bottom - h;
                } else {
                    const double maxH = 1.0 - top;
                    if (h > maxH) {
                        h = maxH;
                        w = h * normRatio;
                    }
                    bottom = top + h;
                }
                left = std::clamp(cx - w * 0.5, 0.0, 1.0 - w);
                right = left + w;
            } else {
                // Corner drag: anchor opposite corner.
                const double maxW = movesLeft ? right : (1.0 - left);
                const double maxH = movesTop ? bottom : (1.0 - top);
                const double targetHFromW = w / normRatio;
                const double targetWFromH = h * normRatio;
                if (std::abs(dx) >= std::abs(dy)) {
                    h = targetHFromW;
                } else {
                    w = targetWFromH;
                }
                // Respect minimum sizes and bounds simultaneously.
                if (w < minW) {
                    w = minW;
                    h = w / normRatio;
                }
                if (h < minH) {
                    h = minH;
                    w = h * normRatio;
                }
                if (w > maxW) {
                    w = maxW;
                    h = w / normRatio;
                }
                if (h > maxH) {
                    h = maxH;
                    w = h * normRatio;
                }
                if (movesLeft) {
                    left = right - w;
                } else {
                    right = left + w;
                }
                if (movesTop) {
                    top = bottom - h;
                } else {
                    bottom = top + h;
                }
            }
        }
    }

    return ClampCropRect(NormalizedRect2D{left, top, right - left, bottom - top}, minW, minH);
}

RuleOfThirdsGuides ComputeRuleOfThirdsGuides(const NormalizedRect2D& rect) noexcept {
    RuleOfThirdsGuides guides{};
    guides.verticalX[0] = rect.left + rect.width / 3.0;
    guides.verticalX[1] = rect.left + (rect.width * 2.0) / 3.0;
    guides.horizontalY[0] = rect.top + rect.height / 3.0;
    guides.horizontalY[1] = rect.top + (rect.height * 2.0) / 3.0;
    return guides;
}

RuleOfThirdsGuides ComputeRuleOfThirdsGuidesPx(const PixelRect2D& rectPx) noexcept {
    RuleOfThirdsGuides guides{};
    guides.verticalX[0] = rectPx.left + rectPx.width / 3.0;
    guides.verticalX[1] = rectPx.left + (rectPx.width * 2.0) / 3.0;
    guides.horizontalY[0] = rectPx.top + rectPx.height / 3.0;
    guides.horizontalY[1] = rectPx.top + (rectPx.height * 2.0) / 3.0;
    return guides;
}

} // namespace mortalsc
