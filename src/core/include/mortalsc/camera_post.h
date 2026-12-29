#pragma once

#include "mortalsc/canvas_layout.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.10 Post-Production Camera Geometry, Avoidance, Sync Anchors & Beauty
// ---------------------------------------------------------------------------

constexpr double kMinCameraSizeRatio = 0.08;
constexpr double kMaxCameraSizeRatio = 1.0;
constexpr double kMaxCameraMaskZoom = 4.0;
constexpr double kMaxCameraSyncOffsetSec = 10.0;

enum class CameraShapePreset {
    RoundedSquare = 0, // 1:1 with continuous cornerRadiusRatio in [0.0, 0.5]
    Landscape = 1,     // 16:9 horizontal card
    Portrait = 2,      // 9:16 vertical card
    Original = 3,      // Matches native camera source aspect ratio
    Circle = 4,        // 1:1 with cornerRadiusRatio = 0.5
    FullScreen = 5     // Full-canvas presenter mode (1.0 x 1.0, radius = 0.0)
};

struct CameraMaskFraming {
    double zoom = 1.0; // 1.0 .. 4.0
    double panX = 0.0; // -1.0 .. 1.0 within available slack
    double panY = 0.0; // -1.0 .. 1.0 within available slack
};

struct CameraAvoidanceRule {
    bool enabled = true;
    double zoomThreshold = 1.15;        // Screen zoom above this triggers avoidance
    double maxZoomForFullShrink = 2.5;  // Screen zoom at which minShrinkScale is reached
    double minShrinkScale = 0.62;       // 0.30 .. 1.0
    bool pushAwayFromFocus = true;
    double safeMarginNorm = 0.025;      // 0.0 .. 0.20
};

struct ScreenFocusRegion {
    double zoomFactor = 1.0;            // >= 1.0
    double focusCenterX = 0.5;          // Normalized canvas X in [0, 1]
    double focusCenterY = 0.5;          // Normalized canvas Y in [0, 1]
    double focusRadiusNorm = 0.22;      // Effective radius of the zoomed focus area
};

struct CameraSyncAnchor {
    double timelineSec = 0.0;           // >= 0.0
    double offsetSec = 0.0;             // [-10.0, +10.0]
};

struct CameraSyncOffsetCurve {
    std::vector<CameraSyncAnchor> anchors;
};

struct CameraPostLayout {
    bool enabled = true;
    CameraShapePreset shape = CameraShapePreset::Circle;
    double cornerRadiusRatio = 0.20;    // 0.0 .. 0.5 (continuous rounding for non-Circle/FullScreen)
    double centerX = 0.86;              // 0.0 .. 1.0
    double centerY = 0.80;              // 0.0 .. 1.0
    double sizeRatio = 0.24;            // 0.08 .. 1.0 (fraction of canvas short edge)
    double opacity = 1.0;               // 0.0 .. 1.0
    bool mirrorHorizontal = true;
    double borderWidthPx = 2.0;         // 0.0 .. 24.0
    uint32_t borderColorRgba = 0xFFFFFFCCu;
    double shadowIntensity = 0.35;      // 0.0 .. 1.0
    CameraMaskFraming framing{};
    CameraAvoidanceRule avoidance{};
    CameraSyncOffsetCurve syncCurve{};
};

struct EvaluatedCameraGeometry {
    bool visible = false;
    NormalizedRect2D rectNorm{};
    PixelRect2D rectPx{};
    double effectiveCornerRadiusRatio = 0.0; // Continuous [0.0, 0.5]
    double effectiveCornerRadiusPx = 0.0;
    NormalizedRect2D sourceUvRect{0.0, 0.0, 1.0, 1.0};
    double opacity = 1.0;
    bool mirrorHorizontal = true;
    double borderWidthPx = 0.0;
    uint32_t borderColorRgba = 0u;
    double shadowIntensity = 0.0;
};

struct CameraAvoidanceResult {
    CameraPostLayout adjustedLayout{};
    EvaluatedCameraGeometry adjustedGeometry{};
    double shrinkFactor = 1.0;
    bool wasAvoided = false;
    double overlapBefore = 0.0;
    double overlapAfter = 0.0;
};

// Lightweight edge-preserving bilateral skin smoothing & gentle luminance lift (no external ML/SDK).
struct CameraBeautySettings {
    bool enabled = false;
    float smoothStrength = 0.35f;   // 0.0 .. 1.0
    float brightenStrength = 0.20f; // 0.0 .. 1.0
    float spatialSigmaPx = 2.5f;    // 1.0 .. 6.0
    float rangeSigma = 0.10f;       // 0.02 .. 0.35
};

// Enum string conversions & strict parsers.
const char* ToString(CameraShapePreset shape) noexcept;
bool ParseCameraShapePreset(const std::string& text, CameraShapePreset& out) noexcept;

// Validation helpers.
ErrorInfo ValidateCameraMaskFraming(const CameraMaskFraming& framing);
ErrorInfo ValidateCameraAvoidanceRule(const CameraAvoidanceRule& rule);
ErrorInfo ValidateCameraSyncCurve(const CameraSyncOffsetCurve& curve);
ErrorInfo ValidateCameraPostLayout(const CameraPostLayout& layout);
ErrorInfo ValidateCameraBeautySettings(const CameraBeautySettings& settings);

// Computes the normalized source UV crop rect inside [0, 1]^2 for in-mask pan & zoom framing.
NormalizedRect2D ComputeCameraSourceUvRect(
    double cameraSourceAspect,
    double maskAspect,
    const CameraMaskFraming& framing) noexcept;

// Maps a point inside the camera mask [0, 1]^2 to camera source normalized UV [0, 1]^2.
NormalizedPoint2D MapMaskPointToCameraSourceUv(
    const NormalizedPoint2D& maskNormPoint,
    const NormalizedRect2D& sourceUvRect,
    bool mirrorHorizontal) noexcept;

// Evaluates concrete camera geometry on the canvas with boundary clamping.
EvaluatedCameraGeometry EvaluateCameraGeometry(
    const CameraPostLayout& layout,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    double safeMarginNorm = 0.025) noexcept;

// Interactive arbitrary drag & resize helpers (respect canvas boundary constraints).
CameraPostLayout DragCameraLayout(
    const CameraPostLayout& layout,
    double dxNorm,
    double dyNorm,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    double safeMarginNorm = 0.025) noexcept;

CameraPostLayout ResizeCameraLayout(
    const CameraPostLayout& layout,
    double newSizeRatio,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    double safeMarginNorm = 0.025) noexcept;

// Continuous geometric interpolation between any two camera states (including FullScreen <-> Circle PiP).
EvaluatedCameraGeometry InterpolateCameraGeometry(
    const EvaluatedCameraGeometry& from,
    const EvaluatedCameraGeometry& to,
    double t,
    uint32_t canvasWidth,
    uint32_t canvasHeight) noexcept;

// Deterministic auto-shrink & focus avoidance during screen zoom.
CameraAvoidanceResult ApplyCameraZoomAvoidance(
    const CameraPostLayout& layout,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    const ScreenFocusRegion& focusRegion) noexcept;

// Multi-anchor ±10s audio/video sync offset helpers.
ErrorInfo UpsertCameraSyncAnchor(CameraSyncOffsetCurve& curve, const CameraSyncAnchor& anchor);
double EvaluateCameraSyncOffsetSec(const CameraSyncOffsetCurve& curve, double timelineSec) noexcept;
double MapTimelineToCameraSourceSec(const CameraSyncOffsetCurve& curve, double timelineSec) noexcept;

// Lightweight beauty filter: CPU reference, HLSL source, and D3D11 GPU executor.
const char* GetCameraBeautyHlslSource() noexcept;

ErrorInfo ApplyCameraBeautyCpu(
    const uint8_t* inBgra,
    uint32_t width,
    uint32_t height,
    const CameraBeautySettings& settings,
    std::vector<uint8_t>& outBgra);

class CameraBeautyGpuProcessor {
public:
    CameraBeautyGpuProcessor();
    ~CameraBeautyGpuProcessor();

    CameraBeautyGpuProcessor(const CameraBeautyGpuProcessor&) = delete;
    CameraBeautyGpuProcessor& operator=(const CameraBeautyGpuProcessor&) = delete;

    ErrorInfo Initialize(bool forceWarp = false);
    bool IsInitialized() const noexcept;
    bool IsHardwareAccelerated() const noexcept;

    ErrorInfo ProcessBgra(
        const uint8_t* inBgra,
        uint32_t width,
        uint32_t height,
        const CameraBeautySettings& settings,
        std::vector<uint8_t>& outBgra);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mortalsc
