#pragma once

#include "mortalsc/types.h"

#include <array>
#include <cstdint>
#include <string>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.10 Canvas Aspect Ratio Presets, Codec Dimension Policy & Lossless Crop
// ---------------------------------------------------------------------------

constexpr uint32_t kH264MaxCanvasEdgePx = 4096u;
constexpr uint32_t kHevcSanityMaxCanvasEdgePx = 16384u;
constexpr double kMinCropNormalizedSize = 0.05;
constexpr double kMaxCanvasPaddingRatio = 0.40;

enum class CanvasAspectPreset {
    Adaptive = 0,     // Match cropped source aspect ratio
    Ratio16x9 = 1,    // 16:9 widescreen
    Ratio9x16 = 2,    // 9:16 vertical short-form
    Ratio4x3 = 3,     // 4:3 classic landscape
    Ratio3x4 = 4,     // 3:4 classic portrait
    Ratio1x1 = 5,     // 1:1 square
    Ratio239x100 = 6, // 2.39:1 cinema widescreen
    Ratio100x239 = 7, // 1:2.39 vertical ultrawide
    Custom = 8        // User-specified pixel dimensions or custom ratio
};

enum class CropScope {
    SourceWide = 0,  // Applies to the entire recording source
    ClipOverride = 1 // Independent crop override for a single timeline clip
};

enum class CropDragHandle {
    None = 0,
    Left,
    Right,
    Top,
    Bottom,
    TopLeft,
    TopRight,
    BottomLeft,
    BottomRight,
    Move
};

struct NormalizedPoint2D {
    double x = 0.0;
    double y = 0.0;
};

struct NormalizedRect2D {
    double left = 0.0;
    double top = 0.0;
    double width = 1.0;
    double height = 1.0;

    double Right() const noexcept { return left + width; }
    double Bottom() const noexcept { return top + height; }
    double CenterX() const noexcept { return left + width * 0.5; }
    double CenterY() const noexcept { return top + height * 0.5; }
};

struct PixelPoint2D {
    double x = 0.0;
    double y = 0.0;
};

struct PixelRect2D {
    double left = 0.0;
    double top = 0.0;
    double width = 0.0;
    double height = 0.0;

    double Right() const noexcept { return left + width; }
    double Bottom() const noexcept { return top + height; }
    double CenterX() const noexcept { return left + width * 0.5; }
    double CenterY() const noexcept { return top + height * 0.5; }
};

struct CropSettings {
    CropScope scope = CropScope::SourceWide;
    std::string sourceId;
    std::string clipId; // Populated when scope == CropScope::ClipOverride
    NormalizedRect2D rect{0.0, 0.0, 1.0, 1.0};
};

struct CanvasLayoutConfig {
    CanvasAspectPreset aspectPreset = CanvasAspectPreset::Adaptive;
    // Explicit custom pixel dimensions (used when aspectPreset == Custom and both >= 2).
    uint32_t customWidth = 0;
    uint32_t customHeight = 0;
    // Custom aspect ratio (used when aspectPreset == Custom and explicit pixel dimensions are 0).
    double customAspectWidth = 16.0;
    double customAspectHeight = 9.0;
    // Fraction of canvas short edge reserved per side for card padding (0.0 .. 0.40).
    double paddingRatio = 0.0;
    // Non-destructive normalized crop applied to the source frame.
    CropSettings crop{};
};

struct ResolvedCanvasDimensions {
    uint32_t width = 2;
    uint32_t height = 2;
    uint32_t rawWidth = 2;
    uint32_t rawHeight = 2;
    bool clampedForCodec = false;
    double scaleFactor = 1.0;
    double effectiveAspect = 1.0;
};

struct RuleOfThirdsGuides {
    std::array<double, 2> verticalX{1.0 / 3.0, 2.0 / 3.0};
    std::array<double, 2> horizontalY{1.0 / 3.0, 2.0 / 3.0};
};

struct CanvasMappedPoint {
    NormalizedPoint2D point{};
    bool insideBounds = false;
};

// String / enum helpers
const char* ToString(CanvasAspectPreset preset) noexcept;
bool ParseCanvasAspectPreset(const std::string& text, CanvasAspectPreset& out) noexcept;

const char* ToString(CropScope scope) noexcept;
bool ParseCropScope(const std::string& text, CropScope& out) noexcept;

// Returns the target width/height aspect ratio for a fixed preset, or <= 0.0 for Adaptive/Custom.
double GetPresetAspectRatio(CanvasAspectPreset preset) noexcept;

// Even-alignment helpers (always >= minEven and divisible by 2).
uint32_t AlignEvenFloor(uint32_t value, uint32_t minEven = 2u) noexcept;
uint32_t AlignEvenNearest(double value, uint32_t minEven = 2u) noexcept;

// Pure codec dimension policy:
// - H.264: proportionally scales down if max(width, height) > 4096, keeping even dimensions.
// - HEVC: preserves native ultra-high dimensions above 4096 (even-aligned, bounded by sanity cap).
ResolvedCanvasDimensions ApplyCodecDimensionPolicy(
    uint32_t width,
    uint32_t height,
    VideoCodec codec) noexcept;

// Validation & clamping for crop and layout configs.
ErrorInfo ValidateCropRect(
    const NormalizedRect2D& rect,
    double minWidth = kMinCropNormalizedSize,
    double minHeight = kMinCropNormalizedSize);
NormalizedRect2D ClampCropRect(
    const NormalizedRect2D& rect,
    double minWidth = kMinCropNormalizedSize,
    double minHeight = kMinCropNormalizedSize) noexcept;
bool IsIdentityCrop(const NormalizedRect2D& rect, double epsilon = 1e-6) noexcept;

ErrorInfo ValidateCanvasLayoutConfig(const CanvasLayoutConfig& config);

// Resolves final even-aligned canvas pixel dimensions from source size, crop, aspect preset,
// padding ratio, and target codec policy (pure deterministic math, independent of encoder).
Result<ResolvedCanvasDimensions> ResolveCanvasDimensions(
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    const CanvasLayoutConfig& config,
    VideoCodec codec);

// Computes the normalized viewport rectangle in canvas [0, 1]^2 where the cropped source frame
// fits (aspect-preserving, centered) inside containerInCanvasNorm.
NormalizedRect2D ComputeFittedContentViewportNorm(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& containerInCanvasNorm = NormalizedRect2D{0.0, 0.0, 1.0, 1.0}) noexcept;

// Source normalized [0,1]^2 <-> Canvas normalized [0,1]^2 coordinate mapping.
CanvasMappedPoint MapSourceNormalizedToCanvasNormalized(
    const NormalizedPoint2D& sourceNorm,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm) noexcept;

CanvasMappedPoint MapCanvasNormalizedToSourceNormalized(
    const NormalizedPoint2D& canvasNorm,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm) noexcept;

// Source normalized [0,1]^2 <-> Canvas pixel [0,W]x[0,H] coordinate mapping.
PixelPoint2D MapSourceNormalizedToCanvasPixel(
    const NormalizedPoint2D& sourceNorm,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm,
    uint32_t canvasWidth,
    uint32_t canvasHeight) noexcept;

CanvasMappedPoint MapCanvasPixelToSourceNormalized(
    const PixelPoint2D& canvasPixel,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm,
    uint32_t canvasWidth,
    uint32_t canvasHeight) noexcept;

// Rectangle mapping helpers (e.g., binding overlays or privacy masks to source normalized space).
NormalizedRect2D MapSourceRectToCanvasRect(
    const NormalizedRect2D& sourceRectNorm,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm) noexcept;

NormalizedRect2D MapCanvasRectToSourceRect(
    const NormalizedRect2D& canvasRectNorm,
    const NormalizedRect2D& cropRect,
    const NormalizedRect2D& contentViewportInCanvasNorm) noexcept;

// Interactive crop tool geometry: handles edge/corner drag constraints, minimum size,
// [0, 1] boundary clamping, and optional aspect ratio locking (in source pixel space).
NormalizedRect2D DragCropRect(
    const NormalizedRect2D& original,
    CropDragHandle handle,
    double dxNorm,
    double dyNorm,
    double minWidthNorm = kMinCropNormalizedSize,
    double minHeightNorm = kMinCropNormalizedSize,
    double lockedAspectRatio = 0.0,
    uint32_t sourceWidth = 1920u,
    uint32_t sourceHeight = 1080u) noexcept;

// Computes rule-of-thirds composition guide positions inside a normalized crop rectangle
// or inside a canvas pixel rectangle.
RuleOfThirdsGuides ComputeRuleOfThirdsGuides(const NormalizedRect2D& rect) noexcept;
RuleOfThirdsGuides ComputeRuleOfThirdsGuidesPx(const PixelRect2D& rectPx) noexcept;

} // namespace mortalsc
