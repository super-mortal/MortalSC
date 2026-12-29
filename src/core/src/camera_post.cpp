#include "mortalsc/camera_post.h"

#include "mortalsc/canvas_background.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcommon.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

using PfnD3DCompile = HRESULT(WINAPI*)(
    LPCVOID pSrcData,
    SIZE_T SrcDataSize,
    LPCSTR pSourceName,
    const D3D_SHADER_MACRO* pDefines,
    ID3DInclude* pInclude,
    LPCSTR pEntrypoint,
    LPCSTR pTarget,
    UINT Flags1,
    UINT Flags2,
    ID3DBlob** ppCode,
    ID3DBlob** ppErrorMsgs);

std::string ToLowerAscii(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

double SmoothStepD(double edge0, double edge1, double x) noexcept {
    if (std::abs(edge1 - edge0) < 1e-12) {
        return x >= edge1 ? 1.0 : 0.0;
    }
    const double t = std::clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

float SmoothStepF(float edge0, float edge1, float x) noexcept {
    if (std::abs(edge1 - edge0) < 1e-6f) {
        return x >= edge1 ? 1.0f : 0.0f;
    }
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

double ComputeRectOverlapArea(const NormalizedRect2D& a, const NormalizedRect2D& b) noexcept {
    const double x0 = std::max(a.left, b.left);
    const double y0 = std::max(a.top, b.top);
    const double x1 = std::min(a.Right(), b.Right());
    const double y1 = std::min(a.Bottom(), b.Bottom());
    if (x1 <= x0 || y1 <= y0) {
        return 0.0;
    }
    return (x1 - x0) * (y1 - y0);
}

double ResolveShapeAspect(CameraShapePreset shape, double camSrcAspect, double canvasAspect) noexcept {
    switch (shape) {
        case CameraShapePreset::RoundedSquare:
        case CameraShapePreset::Circle:
            return 1.0;
        case CameraShapePreset::Landscape:
            return 16.0 / 9.0;
        case CameraShapePreset::Portrait:
            return 9.0 / 16.0;
        case CameraShapePreset::Original:
            return (camSrcAspect > 1e-4) ? camSrcAspect : (16.0 / 9.0);
        case CameraShapePreset::FullScreen:
            return (canvasAspect > 1e-4) ? canvasAspect : (16.0 / 9.0);
    }
    return 1.0;
}

// Soft analytic skin-tone likelihood in YCbCr (zero external ML/face SDK dependencies).
float EstimateSkinMask(float r, float g, float b) noexcept {
    const float y = 0.299f * r + 0.587f * g + 0.114f * b;
    const float cb = 0.5f - 0.168736f * r - 0.331264f * g + 0.5f * b;
    const float cr = 0.5f + 0.5f * r - 0.418688f * g - 0.081312f * b;

    const float cbMask = SmoothStepF(0.28f, 0.34f, cb) * (1.0f - SmoothStepF(0.49f, 0.55f, cb));
    const float crMask = SmoothStepF(0.50f, 0.55f, cr) * (1.0f - SmoothStepF(0.68f, 0.75f, cr));
    const float yMask = SmoothStepF(0.08f, 0.18f, y);
    return std::clamp(cbMask * crMask * yMask, 0.0f, 1.0f);
}

uint8_t FloatToByte(float v) noexcept {
    return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
}

constexpr const char* kBeautyPsHlsl = R"(
Texture2D<float4> srcTex : register(t0);
SamplerState linearClamp : register(s0);

cbuffer BeautyCB : register(b0) {
    float2 texelSize;
    float  smoothStrength;
    float  brightenStrength;
    float  spatialSigma;
    float  rangeSigma;
    float  enabled;
    float  _pad;
};

struct PSIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float EstimateSkinMask(float3 rgb) {
    float y  = dot(rgb, float3(0.299, 0.587, 0.114));
    float cb = 0.5 + dot(rgb, float3(-0.168736, -0.331264, 0.5));
    float cr = 0.5 + dot(rgb, float3(0.5, -0.418688, -0.081312));
    float cbMask = smoothstep(0.28, 0.34, cb) * (1.0 - smoothstep(0.49, 0.55, cb));
    float crMask = smoothstep(0.50, 0.55, cr) * (1.0 - smoothstep(0.68, 0.75, cr));
    float yMask  = smoothstep(0.08, 0.18, y);
    return saturate(cbMask * crMask * yMask);
}

float4 PSMain(PSIn i) : SV_Target {
    float4 center = srcTex.Sample(linearClamp, i.uv);
    if (enabled < 0.5 || (smoothStrength <= 1e-4 && brightenStrength <= 1e-4)) {
        return center;
    }

    float invTwoSpatialSq = 1.0 / max(1e-4, 2.0 * spatialSigma * spatialSigma);
    float invTwoRangeSq   = 1.0 / max(1e-5, 2.0 * rangeSigma * rangeSigma);

    float3 sumRgb = float3(0.0, 0.0, 0.0);
    float  sumW   = 0.0;

    [unroll]
    for (int dy = -2; dy <= 2; ++dy) {
        [unroll]
        for (int dx = -2; dx <= 2; ++dx) {
            float2 offset = float2((float)dx, (float)dy) * texelSize;
            float3 sampleRgb = srcTex.Sample(linearClamp, i.uv + offset).rgb;
            float spatialD2 = (float)(dx * dx + dy * dy);
            float3 diff = sampleRgb - center.rgb;
            float rangeD2 = dot(diff, diff) * 0.3333333;
            float w = exp(-spatialD2 * invTwoSpatialSq - rangeD2 * invTwoRangeSq);
            sumRgb += sampleRgb * w;
            sumW   += w;
        }
    }

    float3 filtered = sumRgb / max(1e-5, sumW);
    float skinMask = EstimateSkinMask(center.rgb);
    float effectiveSmooth = saturate(smoothStrength * (0.25 + 0.75 * skinMask));
    float3 rgb = lerp(center.rgb, filtered, effectiveSmooth);

    // Gentle highlight-preserving luminance lift on skin tones
    float luma = dot(rgb, float3(0.299, 0.587, 0.114));
    float midtoneBell = saturate(luma * 1.4) * saturate((1.0 - luma) * 1.45);
    float lift = brightenStrength * 0.22 * (0.25 + 0.75 * skinMask) * midtoneBell;
    rgb = saturate(rgb + float3(lift * 1.04, lift * 1.00, lift * 0.94));
    return float4(rgb, center.a);
}
)";

struct alignas(16) BeautyConstants {
    float texelSize[2];
    float smoothStrength;
    float brightenStrength;
    float spatialSigma;
    float rangeSigma;
    float enabled;
    float pad;
};

} // namespace

const char* ToString(CameraShapePreset shape) noexcept {
    switch (shape) {
        case CameraShapePreset::RoundedSquare: return "rounded_square";
        case CameraShapePreset::Landscape: return "landscape";
        case CameraShapePreset::Portrait: return "portrait";
        case CameraShapePreset::Original: return "original";
        case CameraShapePreset::Circle: return "circle";
        case CameraShapePreset::FullScreen: return "fullscreen";
    }
    return "circle";
}

bool ParseCameraShapePreset(const std::string& text, CameraShapePreset& out) noexcept {
    const std::string lower = ToLowerAscii(text);
    if (lower == "rounded_square" || lower == "square") { out = CameraShapePreset::RoundedSquare; return true; }
    if (lower == "landscape") { out = CameraShapePreset::Landscape; return true; }
    if (lower == "portrait") { out = CameraShapePreset::Portrait; return true; }
    if (lower == "original" || lower == "native") { out = CameraShapePreset::Original; return true; }
    if (lower == "circle") { out = CameraShapePreset::Circle; return true; }
    if (lower == "fullscreen" || lower == "full_screen") { out = CameraShapePreset::FullScreen; return true; }
    return false;
}

ErrorInfo ValidateCameraMaskFraming(const CameraMaskFraming& framing) {
    if (!std::isfinite(framing.zoom) || framing.zoom < 1.0 || framing.zoom > kMaxCameraMaskZoom) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera mask zoom must be within [1.0, 4.0].");
    }
    if (!std::isfinite(framing.panX) || framing.panX < -1.0 || framing.panX > 1.0 ||
        !std::isfinite(framing.panY) || framing.panY < -1.0 || framing.panY > 1.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera mask panX/panY must be within [-1.0, 1.0].");
    }
    return ErrorInfo::Success();
}

ErrorInfo ValidateCameraAvoidanceRule(const CameraAvoidanceRule& rule) {
    if (!std::isfinite(rule.zoomThreshold) || rule.zoomThreshold < 1.0 || rule.zoomThreshold > 6.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera avoidance zoomThreshold must be within [1.0, 6.0].");
    }
    if (!std::isfinite(rule.maxZoomForFullShrink) ||
        rule.maxZoomForFullShrink < rule.zoomThreshold ||
        rule.maxZoomForFullShrink > 10.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera avoidance maxZoomForFullShrink must be >= zoomThreshold and <= 10.0.");
    }
    if (!std::isfinite(rule.minShrinkScale) || rule.minShrinkScale < 0.30 || rule.minShrinkScale > 1.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera avoidance minShrinkScale must be within [0.30, 1.0].");
    }
    if (!std::isfinite(rule.safeMarginNorm) || rule.safeMarginNorm < 0.0 || rule.safeMarginNorm > 0.20) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera avoidance safeMarginNorm must be within [0.0, 0.20].");
    }
    return ErrorInfo::Success();
}

ErrorInfo ValidateCameraSyncCurve(const CameraSyncOffsetCurve& curve) {
    double prevTime = -1.0;
    for (size_t i = 0; i < curve.anchors.size(); ++i) {
        const auto& a = curve.anchors[i];
        if (!std::isfinite(a.timelineSec) || a.timelineSec < 0.0) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera sync anchor timelineSec must be finite and >= 0.");
        }
        if (!std::isfinite(a.offsetSec) ||
            a.offsetSec < -kMaxCameraSyncOffsetSec - 1e-9 ||
            a.offsetSec > kMaxCameraSyncOffsetSec + 1e-9) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera sync anchor offsetSec must be within [-10.0, +10.0] seconds.");
        }
        if (i > 0u && a.timelineSec <= prevTime) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera sync anchors must be strictly ordered by timelineSec.");
        }
        prevTime = a.timelineSec;
    }
    return ErrorInfo::Success();
}

ErrorInfo ValidateCameraPostLayout(const CameraPostLayout& layout) {
    if (!std::isfinite(layout.cornerRadiusRatio) || layout.cornerRadiusRatio < 0.0 || layout.cornerRadiusRatio > 0.5) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera cornerRadiusRatio must be within [0.0, 0.5].");
    }
    if (!std::isfinite(layout.centerX) || layout.centerX < 0.0 || layout.centerX > 1.0 ||
        !std::isfinite(layout.centerY) || layout.centerY < 0.0 || layout.centerY > 1.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera centerX/centerY must be within [0.0, 1.0].");
    }
    if (!std::isfinite(layout.sizeRatio) || layout.sizeRatio < kMinCameraSizeRatio || layout.sizeRatio > kMaxCameraSizeRatio) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera sizeRatio must be within [0.08, 1.0].");
    }
    if (!std::isfinite(layout.opacity) || layout.opacity < 0.0 || layout.opacity > 1.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera opacity must be within [0.0, 1.0].");
    }
    if (!std::isfinite(layout.borderWidthPx) || layout.borderWidthPx < 0.0 || layout.borderWidthPx > 24.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera borderWidthPx must be within [0.0, 24.0].");
    }
    if (!std::isfinite(layout.shadowIntensity) || layout.shadowIntensity < 0.0 || layout.shadowIntensity > 1.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera shadowIntensity must be within [0.0, 1.0].");
    }
    ErrorInfo err = ValidateCameraMaskFraming(layout.framing);
    if (!err.Ok()) return err;
    err = ValidateCameraAvoidanceRule(layout.avoidance);
    if (!err.Ok()) return err;
    return ValidateCameraSyncCurve(layout.syncCurve);
}

ErrorInfo ValidateCameraBeautySettings(const CameraBeautySettings& settings) {
    if (!std::isfinite(settings.smoothStrength) || settings.smoothStrength < 0.0f || settings.smoothStrength > 1.0f) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera beauty smoothStrength must be within [0.0, 1.0].");
    }
    if (!std::isfinite(settings.brightenStrength) || settings.brightenStrength < 0.0f || settings.brightenStrength > 1.0f) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera beauty brightenStrength must be within [0.0, 1.0].");
    }
    if (!std::isfinite(settings.spatialSigmaPx) || settings.spatialSigmaPx < 1.0f || settings.spatialSigmaPx > 6.0f) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera beauty spatialSigmaPx must be within [1.0, 6.0].");
    }
    if (!std::isfinite(settings.rangeSigma) || settings.rangeSigma < 0.02f || settings.rangeSigma > 0.35f) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Camera beauty rangeSigma must be within [0.02, 0.35].");
    }
    return ErrorInfo::Success();
}

NormalizedRect2D ComputeCameraSourceUvRect(
    double cameraSourceAspect,
    double maskAspect,
    const CameraMaskFraming& framing) noexcept
{
    const double srcAspect = (std::isfinite(cameraSourceAspect) && cameraSourceAspect > 1e-4)
                                 ? cameraSourceAspect
                                 : (16.0 / 9.0);
    const double dstAspect = (std::isfinite(maskAspect) && maskAspect > 1e-4)
                                 ? maskAspect
                                 : 1.0;

    // Cover-fit camera source into mask aspect so no letterboxing occurs inside the mask.
    double baseW = 1.0;
    double baseH = 1.0;
    if (srcAspect > dstAspect) {
        baseW = dstAspect / srcAspect;
    } else {
        baseH = srcAspect / dstAspect;
    }

    const double zoom = std::clamp(std::isfinite(framing.zoom) ? framing.zoom : 1.0, 1.0, kMaxCameraMaskZoom);
    const double uvW = std::clamp(baseW / zoom, 1e-4, 1.0);
    const double uvH = std::clamp(baseH / zoom, 1e-4, 1.0);

    const double maxShiftX = (1.0 - uvW) * 0.5;
    const double maxShiftY = (1.0 - uvH) * 0.5;
    const double panX = std::clamp(std::isfinite(framing.panX) ? framing.panX : 0.0, -1.0, 1.0);
    const double panY = std::clamp(std::isfinite(framing.panY) ? framing.panY : 0.0, -1.0, 1.0);

    const double left = std::clamp(0.5 - uvW * 0.5 + panX * maxShiftX, 0.0, 1.0 - uvW);
    const double top = std::clamp(0.5 - uvH * 0.5 + panY * maxShiftY, 0.0, 1.0 - uvH);
    return NormalizedRect2D{left, top, uvW, uvH};
}

NormalizedPoint2D MapMaskPointToCameraSourceUv(
    const NormalizedPoint2D& maskNormPoint,
    const NormalizedRect2D& sourceUvRect,
    bool mirrorHorizontal) noexcept
{
    const double mx = mirrorHorizontal ? (1.0 - maskNormPoint.x) : maskNormPoint.x;
    return NormalizedPoint2D{
        sourceUvRect.left + mx * sourceUvRect.width,
        sourceUvRect.top + maskNormPoint.y * sourceUvRect.height};
}

EvaluatedCameraGeometry EvaluateCameraGeometry(
    const CameraPostLayout& layout,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    double safeMarginNorm) noexcept
{
    EvaluatedCameraGeometry out{};
    if (canvasWidth == 0u || canvasHeight == 0u) {
        return out;
    }

    const double cw = static_cast<double>(canvasWidth);
    const double ch = static_cast<double>(canvasHeight);
    const double canvasAspect = cw / ch;
    const double camAspect = (cameraSourceWidth > 0u && cameraSourceHeight > 0u)
                                 ? (static_cast<double>(cameraSourceWidth) / static_cast<double>(cameraSourceHeight))
                                 : (16.0 / 9.0);

    out.visible = layout.enabled && layout.opacity > 1e-4;
    out.opacity = std::clamp(std::isfinite(layout.opacity) ? layout.opacity : 1.0, 0.0, 1.0);
    out.mirrorHorizontal = layout.mirrorHorizontal;
    out.borderColorRgba = layout.borderColorRgba;

    if (layout.shape == CameraShapePreset::FullScreen) {
        out.rectNorm = NormalizedRect2D{0.0, 0.0, 1.0, 1.0};
        out.rectPx = PixelRect2D{0.0, 0.0, cw, ch};
        out.effectiveCornerRadiusRatio = 0.0;
        out.effectiveCornerRadiusPx = 0.0;
        out.sourceUvRect = ComputeCameraSourceUvRect(camAspect, canvasAspect, layout.framing);
        out.borderWidthPx = 0.0;
        out.shadowIntensity = 0.0;
        return out;
    }

    const double shortEdge = std::min(cw, ch);
    const double margin = std::clamp(std::isfinite(safeMarginNorm) ? safeMarginNorm : 0.025, 0.0, 0.20);
    const double sizeRatio = std::clamp(
        std::isfinite(layout.sizeRatio) ? layout.sizeRatio : 0.24,
        kMinCameraSizeRatio,
        kMaxCameraSizeRatio);
    const double maskAspect = ResolveShapeAspect(layout.shape, camAspect, canvasAspect);

    double pxW = 0.0;
    double pxH = 0.0;
    if (maskAspect >= 1.0) {
        pxH = shortEdge * sizeRatio;
        pxW = pxH * maskAspect;
    } else {
        pxW = shortEdge * sizeRatio;
        pxH = pxW / maskAspect;
    }

    const double maxW = cw * std::max(0.1, 1.0 - 2.0 * margin);
    const double maxH = ch * std::max(0.1, 1.0 - 2.0 * margin);
    if (pxW > maxW) {
        const double s = maxW / pxW;
        pxW *= s;
        pxH *= s;
    }
    if (pxH > maxH) {
        const double s = maxH / pxH;
        pxW *= s;
        pxH *= s;
    }

    const double normW = pxW / cw;
    const double normH = pxH / ch;

    const double minCx = std::min(0.5, margin + normW * 0.5);
    const double maxCx = std::max(0.5, 1.0 - margin - normW * 0.5);
    const double minCy = std::min(0.5, margin + normH * 0.5);
    const double maxCy = std::max(0.5, 1.0 - margin - normH * 0.5);

    const double cx = std::clamp(std::isfinite(layout.centerX) ? layout.centerX : 0.5, minCx, maxCx);
    const double cy = std::clamp(std::isfinite(layout.centerY) ? layout.centerY : 0.5, minCy, maxCy);

    out.rectNorm = NormalizedRect2D{cx - normW * 0.5, cy - normH * 0.5, normW, normH};
    out.rectPx = PixelRect2D{out.rectNorm.left * cw, out.rectNorm.top * ch, pxW, pxH};

    if (layout.shape == CameraShapePreset::Circle) {
        out.effectiveCornerRadiusRatio = 0.5;
    } else {
        out.effectiveCornerRadiusRatio = std::clamp(
            std::isfinite(layout.cornerRadiusRatio) ? layout.cornerRadiusRatio : 0.20, 0.0, 0.5);
    }
    out.effectiveCornerRadiusPx = std::min(pxW, pxH) * out.effectiveCornerRadiusRatio;
    out.sourceUvRect = ComputeCameraSourceUvRect(camAspect, pxW / std::max(1.0, pxH), layout.framing);
    out.borderWidthPx = std::clamp(std::isfinite(layout.borderWidthPx) ? layout.borderWidthPx : 0.0, 0.0, 24.0);
    out.shadowIntensity = std::clamp(std::isfinite(layout.shadowIntensity) ? layout.shadowIntensity : 0.0, 0.0, 1.0);
    return out;
}

CameraPostLayout DragCameraLayout(
    const CameraPostLayout& layout,
    double dxNorm,
    double dyNorm,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    double safeMarginNorm) noexcept
{
    CameraPostLayout next = layout;
    if (layout.shape == CameraShapePreset::FullScreen) {
        next.centerX = 0.5;
        next.centerY = 0.5;
        return next;
    }
    next.centerX = std::clamp(layout.centerX + (std::isfinite(dxNorm) ? dxNorm : 0.0), 0.0, 1.0);
    next.centerY = std::clamp(layout.centerY + (std::isfinite(dyNorm) ? dyNorm : 0.0), 0.0, 1.0);
    const auto geom = EvaluateCameraGeometry(
        next, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight, safeMarginNorm);
    next.centerX = geom.rectNorm.CenterX();
    next.centerY = geom.rectNorm.CenterY();
    return next;
}

CameraPostLayout ResizeCameraLayout(
    const CameraPostLayout& layout,
    double newSizeRatio,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    double safeMarginNorm) noexcept
{
    CameraPostLayout next = layout;
    next.sizeRatio = std::clamp(
        std::isfinite(newSizeRatio) ? newSizeRatio : layout.sizeRatio,
        kMinCameraSizeRatio,
        kMaxCameraSizeRatio);
    const auto geom = EvaluateCameraGeometry(
        next, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight, safeMarginNorm);
    next.centerX = geom.rectNorm.CenterX();
    next.centerY = geom.rectNorm.CenterY();
    return next;
}

EvaluatedCameraGeometry InterpolateCameraGeometry(
    const EvaluatedCameraGeometry& from,
    const EvaluatedCameraGeometry& to,
    double t,
    uint32_t canvasWidth,
    uint32_t canvasHeight) noexcept
{
    const double w = std::clamp(std::isfinite(t) ? t : 0.0, 0.0, 1.0);
    auto lerp = [w](double a, double b) noexcept { return a + (b - a) * w; };

    EvaluatedCameraGeometry out{};
    out.rectNorm = NormalizedRect2D{
        lerp(from.rectNorm.left, to.rectNorm.left),
        lerp(from.rectNorm.top, to.rectNorm.top),
        lerp(from.rectNorm.width, to.rectNorm.width),
        lerp(from.rectNorm.height, to.rectNorm.height)};

    const double cw = static_cast<double>(canvasWidth);
    const double ch = static_cast<double>(canvasHeight);
    out.rectPx = PixelRect2D{
        out.rectNorm.left * cw,
        out.rectNorm.top * ch,
        out.rectNorm.width * cw,
        out.rectNorm.height * ch};

    out.effectiveCornerRadiusRatio = std::clamp(
        lerp(from.effectiveCornerRadiusRatio, to.effectiveCornerRadiusRatio), 0.0, 0.5);
    out.effectiveCornerRadiusPx = std::min(out.rectPx.width, out.rectPx.height) * out.effectiveCornerRadiusRatio;

    out.sourceUvRect = NormalizedRect2D{
        lerp(from.sourceUvRect.left, to.sourceUvRect.left),
        lerp(from.sourceUvRect.top, to.sourceUvRect.top),
        lerp(from.sourceUvRect.width, to.sourceUvRect.width),
        lerp(from.sourceUvRect.height, to.sourceUvRect.height)};

    out.opacity = std::clamp(lerp(from.opacity, to.opacity), 0.0, 1.0);
    out.visible = (from.visible || to.visible) && out.opacity > 1e-4;
    out.mirrorHorizontal = (w < 0.5) ? from.mirrorHorizontal : to.mirrorHorizontal;
    out.borderWidthPx = lerp(from.borderWidthPx, to.borderWidthPx);
    out.borderColorRgba = LerpRgbaColor(from.borderColorRgba, to.borderColorRgba, w);
    out.shadowIntensity = std::clamp(lerp(from.shadowIntensity, to.shadowIntensity), 0.0, 1.0);
    return out;
}

CameraAvoidanceResult ApplyCameraZoomAvoidance(
    const CameraPostLayout& layout,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    const ScreenFocusRegion& focusRegion) noexcept
{
    CameraAvoidanceResult result{};
    result.adjustedLayout = layout;
    result.adjustedGeometry = EvaluateCameraGeometry(
        layout, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight, layout.avoidance.safeMarginNorm);

    if (!layout.enabled || !layout.avoidance.enabled || layout.shape == CameraShapePreset::FullScreen) {
        return result;
    }

    const double zoom = std::isfinite(focusRegion.zoomFactor) ? focusRegion.zoomFactor : 1.0;
    const double threshold = std::clamp(layout.avoidance.zoomThreshold, 1.0, 6.0);
    const double fullZoom = std::max(threshold + 1e-3, layout.avoidance.maxZoomForFullShrink);
    if (zoom <= threshold) {
        return result;
    }

    const double radius = std::clamp(
        std::isfinite(focusRegion.focusRadiusNorm) ? focusRegion.focusRadiusNorm : 0.22,
        0.02,
        0.50);
    const double fx = std::clamp(std::isfinite(focusRegion.focusCenterX) ? focusRegion.focusCenterX : 0.5, 0.0, 1.0);
    const double fy = std::clamp(std::isfinite(focusRegion.focusCenterY) ? focusRegion.focusCenterY : 0.5, 0.0, 1.0);
    const NormalizedRect2D focusBox{
        std::max(0.0, fx - radius),
        std::max(0.0, fy - radius),
        std::min(1.0, fx + radius) - std::max(0.0, fx - radius),
        std::min(1.0, fy + radius) - std::max(0.0, fy - radius)};

    const double origArea = std::max(1e-9, result.adjustedGeometry.rectNorm.width * result.adjustedGeometry.rectNorm.height);
    result.overlapBefore = ComputeRectOverlapArea(result.adjustedGeometry.rectNorm, focusBox) / origArea;

    const double zoomAlpha = SmoothStepD(threshold, fullZoom, zoom);
    const double minScale = std::clamp(layout.avoidance.minShrinkScale, 0.30, 1.0);
    result.shrinkFactor = 1.0 - (1.0 - minScale) * zoomAlpha;
    result.wasAvoided = true;

    CameraPostLayout adjusted = layout;
    adjusted.sizeRatio = std::clamp(layout.sizeRatio * result.shrinkFactor, kMinCameraSizeRatio, kMaxCameraSizeRatio);

    EvaluatedCameraGeometry shrunkGeom = EvaluateCameraGeometry(
        adjusted, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight, layout.avoidance.safeMarginNorm);

    if (layout.avoidance.pushAwayFromFocus &&
        ComputeRectOverlapArea(shrunkGeom.rectNorm, focusBox) > 1e-6) {
        // Choose the opposite corner from the focus region if pushing smoothly still overlaps.
        const double camCx = shrunkGeom.rectNorm.CenterX();
        const double camCy = shrunkGeom.rectNorm.CenterY();
        const double targetX = (fx >= 0.5) ? (layout.avoidance.safeMarginNorm + shrunkGeom.rectNorm.width * 0.5)
                                           : (1.0 - layout.avoidance.safeMarginNorm - shrunkGeom.rectNorm.width * 0.5);
        const double targetY = (fy >= 0.5) ? (layout.avoidance.safeMarginNorm + shrunkGeom.rectNorm.height * 0.5)
                                           : (1.0 - layout.avoidance.safeMarginNorm - shrunkGeom.rectNorm.height * 0.5);
        adjusted.centerX = camCx + (targetX - camCx) * zoomAlpha;
        adjusted.centerY = camCy + (targetY - camCy) * zoomAlpha;
        shrunkGeom = EvaluateCameraGeometry(
            adjusted, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight, layout.avoidance.safeMarginNorm);
        adjusted.centerX = shrunkGeom.rectNorm.CenterX();
        adjusted.centerY = shrunkGeom.rectNorm.CenterY();
    }

    const double newArea = std::max(1e-9, shrunkGeom.rectNorm.width * shrunkGeom.rectNorm.height);
    result.overlapAfter = ComputeRectOverlapArea(shrunkGeom.rectNorm, focusBox) / newArea;
    result.adjustedLayout = adjusted;
    result.adjustedGeometry = shrunkGeom;
    return result;
}

ErrorInfo UpsertCameraSyncAnchor(CameraSyncOffsetCurve& curve, const CameraSyncAnchor& anchor) {
    if (!std::isfinite(anchor.timelineSec) || anchor.timelineSec < 0.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Sync anchor timelineSec must be finite and >= 0.");
    }
    if (!std::isfinite(anchor.offsetSec) ||
        anchor.offsetSec < -kMaxCameraSyncOffsetSec - 1e-9 ||
        anchor.offsetSec > kMaxCameraSyncOffsetSec + 1e-9) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Sync anchor offsetSec must be within [-10.0, +10.0] seconds.");
    }

    constexpr double kMergeEps = 1e-6;
    for (auto& existing : curve.anchors) {
        if (std::abs(existing.timelineSec - anchor.timelineSec) <= kMergeEps) {
            existing.offsetSec = std::clamp(anchor.offsetSec, -kMaxCameraSyncOffsetSec, kMaxCameraSyncOffsetSec);
            return ErrorInfo::Success();
        }
    }

    CameraSyncAnchor clean = anchor;
    clean.offsetSec = std::clamp(anchor.offsetSec, -kMaxCameraSyncOffsetSec, kMaxCameraSyncOffsetSec);
    curve.anchors.push_back(clean);
    std::sort(
        curve.anchors.begin(),
        curve.anchors.end(),
        [](const CameraSyncAnchor& a, const CameraSyncAnchor& b) {
            return a.timelineSec < b.timelineSec;
        });
    return ErrorInfo::Success();
}

double EvaluateCameraSyncOffsetSec(const CameraSyncOffsetCurve& curve, double timelineSec) noexcept {
    if (curve.anchors.empty() || !std::isfinite(timelineSec)) {
        return 0.0;
    }
    if (curve.anchors.size() == 1u || timelineSec <= curve.anchors.front().timelineSec) {
        return std::clamp(curve.anchors.front().offsetSec, -kMaxCameraSyncOffsetSec, kMaxCameraSyncOffsetSec);
    }
    if (timelineSec >= curve.anchors.back().timelineSec) {
        return std::clamp(curve.anchors.back().offsetSec, -kMaxCameraSyncOffsetSec, kMaxCameraSyncOffsetSec);
    }

    auto upper = std::upper_bound(
        curve.anchors.begin(),
        curve.anchors.end(),
        timelineSec,
        [](double t, const CameraSyncAnchor& a) { return t < a.timelineSec; });
    const auto& right = *upper;
    const auto& left = *(upper - 1);
    const double span = std::max(1e-9, right.timelineSec - left.timelineSec);
    const double frac = std::clamp((timelineSec - left.timelineSec) / span, 0.0, 1.0);
    const double interpolated = left.offsetSec + (right.offsetSec - left.offsetSec) * frac;
    return std::clamp(interpolated, -kMaxCameraSyncOffsetSec, kMaxCameraSyncOffsetSec);
}

double MapTimelineToCameraSourceSec(const CameraSyncOffsetCurve& curve, double timelineSec) noexcept {
    if (!std::isfinite(timelineSec)) {
        return 0.0;
    }
    return std::max(0.0, timelineSec + EvaluateCameraSyncOffsetSec(curve, timelineSec));
}

const char* GetCameraBeautyHlslSource() noexcept {
    return kBeautyPsHlsl;
}

ErrorInfo ApplyCameraBeautyCpu(
    const uint8_t* inBgra,
    uint32_t width,
    uint32_t height,
    const CameraBeautySettings& settings,
    std::vector<uint8_t>& outBgra)
{
    if (!inBgra || width == 0u || height == 0u || width > 4096u || height > 4096u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Invalid input buffer or dimensions for camera beauty.");
    }
    const ErrorInfo err = ValidateCameraBeautySettings(settings);
    if (!err.Ok()) {
        return err;
    }

    const size_t totalBytes = static_cast<size_t>(width) * height * 4u;
    std::vector<uint8_t> output(totalBytes);

    if (!settings.enabled ||
        (settings.smoothStrength <= 1e-4f && settings.brightenStrength <= 1e-4f)) {
        std::memcpy(output.data(), inBgra, totalBytes);
        outBgra = std::move(output);
        return ErrorInfo::Success();
    }

    const float invTwoSpatialSq = 1.0f / std::max(1e-4f, 2.0f * settings.spatialSigmaPx * settings.spatialSigmaPx);
    const float invTwoRangeSq = 1.0f / std::max(1e-5f, 2.0f * settings.rangeSigma * settings.rangeSigma);

    auto loadRgb = [&](int x, int y, float& r, float& g, float& b, uint8_t& a) {
        const uint32_t cx = static_cast<uint32_t>(std::clamp(x, 0, static_cast<int>(width) - 1));
        const uint32_t cy = static_cast<uint32_t>(std::clamp(y, 0, static_cast<int>(height) - 1));
        const uint8_t* p = inBgra + (static_cast<size_t>(cy) * width + cx) * 4u;
        b = static_cast<float>(p[0]) / 255.0f;
        g = static_cast<float>(p[1]) / 255.0f;
        r = static_cast<float>(p[2]) / 255.0f;
        a = p[3];
    };

    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            float cr = 0.0f, cg = 0.0f, cb = 0.0f;
            uint8_t ca = 255u;
            loadRgb(static_cast<int>(x), static_cast<int>(y), cr, cg, cb, ca);

            float sumR = 0.0f, sumG = 0.0f, sumB = 0.0f, sumW = 0.0f;
            for (int dy = -2; dy <= 2; ++dy) {
                for (int dx = -2; dx <= 2; ++dx) {
                    float sr = 0.0f, sg = 0.0f, sb = 0.0f;
                    uint8_t sa = 255u;
                    loadRgb(static_cast<int>(x) + dx, static_cast<int>(y) + dy, sr, sg, sb, sa);
                    const float spatialD2 = static_cast<float>(dx * dx + dy * dy);
                    const float dr = sr - cr;
                    const float dg = sg - cg;
                    const float db = sb - cb;
                    const float rangeD2 = (dr * dr + dg * dg + db * db) * (1.0f / 3.0f);
                    const float w = std::exp(-spatialD2 * invTwoSpatialSq - rangeD2 * invTwoRangeSq);
                    sumR += sr * w;
                    sumG += sg * w;
                    sumB += sb * w;
                    sumW += w;
                }
            }

            const float invW = 1.0f / std::max(1e-5f, sumW);
            const float fr = sumR * invW;
            const float fg = sumG * invW;
            const float fb = sumB * invW;

            const float skinMask = EstimateSkinMask(cr, cg, cb);
            const float effSmooth = std::clamp(settings.smoothStrength * (0.25f + 0.75f * skinMask), 0.0f, 1.0f);
            float outR = cr + (fr - cr) * effSmooth;
            float outG = cg + (fg - cg) * effSmooth;
            float outB = cb + (fb - cb) * effSmooth;

            const float luma = 0.299f * outR + 0.587f * outG + 0.114f * outB;
            const float midtoneBell = std::clamp(luma * 1.4f, 0.0f, 1.0f) *
                                      std::clamp((1.0f - luma) * 1.45f, 0.0f, 1.0f);
            const float lift = settings.brightenStrength * 0.22f * (0.25f + 0.75f * skinMask) * midtoneBell;
            outR = std::clamp(outR + lift * 1.04f, 0.0f, 1.0f);
            outG = std::clamp(outG + lift * 1.00f, 0.0f, 1.0f);
            outB = std::clamp(outB + lift * 0.94f, 0.0f, 1.0f);

            uint8_t* dst = output.data() + (static_cast<size_t>(y) * width + x) * 4u;
            dst[0] = FloatToByte(outB);
            dst[1] = FloatToByte(outG);
            dst[2] = FloatToByte(outR);
            dst[3] = ca;
        }
    }

    outBgra = std::move(output);
    return ErrorInfo::Success();
}

struct CameraBeautyGpuProcessor::Impl {
    HMODULE compilerModule = nullptr;
    PfnD3DCompile compileFn = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> fullscreenVs;
    ComPtr<ID3D11PixelShader> beautyPs;
    ComPtr<ID3D11Buffer> beautyCb;
    ComPtr<ID3D11SamplerState> sampler;
    bool hardwareAccelerated = false;
    bool initialized = false;

    ~Impl() {
        sampler.Reset();
        beautyCb.Reset();
        beautyPs.Reset();
        fullscreenVs.Reset();
        context.Reset();
        device.Reset();
        if (compilerModule) {
            FreeLibrary(compilerModule);
            compilerModule = nullptr;
        }
    }

    ErrorInfo CompileShader(const char* src, const char* entry, const char* target, ComPtr<ID3DBlob>& outBlob) {
        ComPtr<ID3DBlob> errors;
        const HRESULT hr = compileFn(
            src,
            std::strlen(src),
            "mortalsc_camera_beauty.hlsl",
            nullptr,
            nullptr,
            entry,
            target,
            0u,
            0u,
            &outBlob,
            &errors);
        if (FAILED(hr) || !outBlob) {
            std::string msg = "Failed to compile camera beauty HLSL shader (" + std::string(entry) + ")";
            if (errors && errors->GetBufferPointer() && errors->GetBufferSize() > 0) {
                msg += ": ";
                msg.append(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
            }
            return ErrorInfo::Make(ErrorCode::Direct3DError, std::move(msg), static_cast<int32_t>(hr));
        }
        return ErrorInfo::Success();
    }
};

CameraBeautyGpuProcessor::CameraBeautyGpuProcessor()
    : impl_(std::make_unique<Impl>()) {}

CameraBeautyGpuProcessor::~CameraBeautyGpuProcessor() = default;

ErrorInfo CameraBeautyGpuProcessor::Initialize(bool forceWarp) {
    if (impl_->initialized) {
        return ErrorInfo::Success();
    }
    impl_->compilerModule = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!impl_->compilerModule) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "d3dcompiler_47.dll is unavailable.");
    }
    impl_->compileFn = reinterpret_cast<PfnD3DCompile>(
        GetProcAddress(impl_->compilerModule, "D3DCompile"));
    if (!impl_->compileFn) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "Failed to resolve D3DCompile.");
    }

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0
    };
    D3D_FEATURE_LEVEL achieved = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = E_FAIL;

    if (!forceWarp) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            &impl_->device, &achieved, &impl_->context);
        if (SUCCEEDED(hr)) {
            impl_->hardwareAccelerated = true;
        }
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            &impl_->device, &achieved, &impl_->context);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "Failed to create D3D11 device for camera beauty.", static_cast<int32_t>(hr));
        }
        impl_->hardwareAccelerated = false;
    }

    ComPtr<ID3DBlob> vsBlob;
    ErrorInfo err = impl_->CompileShader(GetBackgroundFullscreenVertexHlslSource(), "VSMain", "vs_5_0", vsBlob);
    if (!err.Ok()) return err;
    hr = impl_->device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &impl_->fullscreenVs);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateVertexShader failed.", static_cast<int32_t>(hr));
    }

    ComPtr<ID3DBlob> psBlob;
    err = impl_->CompileShader(kBeautyPsHlsl, "PSMain", "ps_5_0", psBlob);
    if (!err.Ok()) return err;
    hr = impl_->device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &impl_->beautyPs);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreatePixelShader (beauty) failed.", static_cast<int32_t>(hr));
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(BeautyConstants);
    cbDesc.Usage = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = impl_->device->CreateBuffer(&cbDesc, nullptr, &impl_->beautyCb);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateBuffer (beauty CB) failed.", static_cast<int32_t>(hr));
    }

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    hr = impl_->device->CreateSamplerState(&sampDesc, &impl_->sampler);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateSamplerState failed.", static_cast<int32_t>(hr));
    }

    impl_->initialized = true;
    return ErrorInfo::Success();
}

bool CameraBeautyGpuProcessor::IsInitialized() const noexcept {
    return impl_->initialized;
}

bool CameraBeautyGpuProcessor::IsHardwareAccelerated() const noexcept {
    return impl_->hardwareAccelerated;
}

ErrorInfo CameraBeautyGpuProcessor::ProcessBgra(
    const uint8_t* inBgra,
    uint32_t width,
    uint32_t height,
    const CameraBeautySettings& settings,
    std::vector<uint8_t>& outBgra)
{
    if (!impl_->initialized) {
        return ErrorInfo::Make(ErrorCode::InvalidState, "CameraBeautyGpuProcessor is not initialized.");
    }
    if (!inBgra || width == 0u || height == 0u || width > 4096u || height > 4096u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Invalid input buffer or dimensions.");
    }
    const ErrorInfo err = ValidateCameraBeautySettings(settings);
    if (!err.Ok()) {
        return err;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcDesc.Width = width;
    srcDesc.Height = height;
    srcDesc.MipLevels = 1;
    srcDesc.ArraySize = 1;
    srcDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    srcDesc.SampleDesc.Count = 1;
    srcDesc.Usage = D3D11_USAGE_IMMUTABLE;
    srcDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = inBgra;
    initData.SysMemPitch = width * 4u;

    ComPtr<ID3D11Texture2D> srcTex;
    HRESULT hr = impl_->device->CreateTexture2D(&srcDesc, &initData, &srcTex);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateTexture2D (beauty src) failed.", static_cast<int32_t>(hr));
    }
    ComPtr<ID3D11ShaderResourceView> srv;
    hr = impl_->device->CreateShaderResourceView(srcTex.Get(), nullptr, &srv);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateShaderResourceView failed.", static_cast<int32_t>(hr));
    }

    D3D11_TEXTURE2D_DESC rtDesc = srcDesc;
    rtDesc.Usage = D3D11_USAGE_DEFAULT;
    rtDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> rtTex;
    hr = impl_->device->CreateTexture2D(&rtDesc, nullptr, &rtTex);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateTexture2D (beauty RT) failed.", static_cast<int32_t>(hr));
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = impl_->device->CreateRenderTargetView(rtTex.Get(), nullptr, &rtv);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateRenderTargetView failed.", static_cast<int32_t>(hr));
    }

    D3D11_TEXTURE2D_DESC stgDesc = rtDesc;
    stgDesc.Usage = D3D11_USAGE_STAGING;
    stgDesc.BindFlags = 0;
    stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stagingTex;
    hr = impl_->device->CreateTexture2D(&stgDesc, nullptr, &stagingTex);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateTexture2D (beauty staging) failed.", static_cast<int32_t>(hr));
    }

    BeautyConstants cb{};
    cb.texelSize[0] = 1.0f / static_cast<float>(width);
    cb.texelSize[1] = 1.0f / static_cast<float>(height);
    cb.smoothStrength = settings.smoothStrength;
    cb.brightenStrength = settings.brightenStrength;
    cb.spatialSigma = settings.spatialSigmaPx;
    cb.rangeSigma = settings.rangeSigma;
    cb.enabled = settings.enabled ? 1.0f : 0.0f;
    impl_->context->UpdateSubresource(impl_->beautyCb.Get(), 0, nullptr, &cb, 0, 0);

    ID3D11RenderTargetView* rtvs[] = {rtv.Get()};
    impl_->context->OMSetRenderTargets(1, rtvs, nullptr);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MaxDepth = 1.0f;
    impl_->context->RSSetViewports(1, &vp);
    impl_->context->IASetInputLayout(nullptr);
    impl_->context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    impl_->context->VSSetShader(impl_->fullscreenVs.Get(), nullptr, 0);
    impl_->context->PSSetShader(impl_->beautyPs.Get(), nullptr, 0);
    ID3D11Buffer* cbs[] = {impl_->beautyCb.Get()};
    impl_->context->PSSetConstantBuffers(0, 1, cbs);
    ID3D11ShaderResourceView* srvs[] = {srv.Get()};
    impl_->context->PSSetShaderResources(0, 1, srvs);
    ID3D11SamplerState* samps[] = {impl_->sampler.Get()};
    impl_->context->PSSetSamplers(0, 1, samps);

    impl_->context->Draw(3, 0);

    // Unbind SRV cleanly
    ID3D11ShaderResourceView* nullSrvs[] = {nullptr};
    impl_->context->PSSetShaderResources(0, 1, nullSrvs);

    impl_->context->CopyResource(stagingTex.Get(), rtTex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = impl_->context->Map(stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "Map(beauty staging) failed.", static_cast<int32_t>(hr));
    }

    outBgra.resize(static_cast<size_t>(width) * height * 4u);
    const size_t rowBytes = static_cast<size_t>(width) * 4u;
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(
            outBgra.data() + static_cast<size_t>(y) * rowBytes,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
            rowBytes);
    }
    impl_->context->Unmap(stagingTex.Get(), 0);
    return ErrorInfo::Success();
}

} // namespace mortalsc
