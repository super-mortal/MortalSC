#include "mortalsc/frame_compositor.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/config.h"
#include "mortalsc/project.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

constexpr float kPiF = 3.14159265358979323846f;

D2D1_COLOR_F ColorFromRgba(uint32_t rgba, float alphaScale = 1.0f) noexcept {
    const float r = static_cast<float>((rgba >> 24) & 0xFFu) / 255.0f;
    const float g = static_cast<float>((rgba >> 16) & 0xFFu) / 255.0f;
    const float b = static_cast<float>((rgba >> 8) & 0xFFu) / 255.0f;
    const float a = (static_cast<float>(rgba & 0xFFu) / 255.0f) * std::clamp(alphaScale, 0.0f, 1.0f);
    return D2D1::ColorF(r, g, b, a);
}

inline uint8_t ClampByte(int v) noexcept {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return static_cast<uint8_t>(v);
}

// BT.709 limited-range NV12 -> BGRA32 conversion (fast integer math).
void ConvertNv12ToBgraBt709(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outBgra)
{
    const size_t yBytes = static_cast<size_t>(width) * height;
    const uint8_t* yPlane = nv12;
    const uint8_t* uvPlane = nv12 + yBytes;
    outBgra.resize(static_cast<size_t>(width) * height * 4u);
    uint8_t* dst = outBgra.data();

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* yRow = yPlane + static_cast<size_t>(y) * width;
        const uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2) * width;
        uint8_t* dstRow = dst + static_cast<size_t>(y) * width * 4u;
        for (uint32_t x = 0; x < width; ++x) {
            const int Y = static_cast<int>(yRow[x]) - 16;
            const int U = static_cast<int>(uvRow[(x & ~1u)]) - 128;
            const int V = static_cast<int>(uvRow[(x & ~1u) + 1u]) - 128;
            // BT.709: R = 1.164*Y + 1.793*V; G = 1.164*Y - 0.213*U - 0.533*V; B = 1.164*Y + 2.112*U
            const int c = Y * 298;
            const int r = (c + 459 * V + 128) >> 8;
            const int g = (c - 55 * U - 136 * V + 128) >> 8;
            const int b = (c + 541 * U + 128) >> 8;
            dstRow[x * 4u + 0u] = ClampByte(b);
            dstRow[x * 4u + 1u] = ClampByte(g);
            dstRow[x * 4u + 2u] = ClampByte(r);
            dstRow[x * 4u + 3u] = 255;
        }
    }
}

// BT.709 limited-range BGRA32 -> NV12 conversion (2x2 chroma averaging).
void ConvertBgraToNv12Bt709(
    const uint8_t* bgra,
    uint32_t width,
    uint32_t height,
    uint8_t* outNv12)
{
    const size_t yBytes = static_cast<size_t>(width) * height;
    uint8_t* yPlane = outNv12;
    uint8_t* uvPlane = outNv12 + yBytes;

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* srcRow = bgra + static_cast<size_t>(y) * width * 4u;
        uint8_t* yRow = yPlane + static_cast<size_t>(y) * width;
        for (uint32_t x = 0; x < width; ++x) {
            const int b = srcRow[x * 4u + 0u];
            const int g = srcRow[x * 4u + 1u];
            const int r = srcRow[x * 4u + 2u];
            // Y = 16 + (0.183*R + 0.614*G + 0.062*B)
            const int Y = ((47 * r + 157 * g + 16 * b + 128) >> 8) + 16;
            yRow[x] = static_cast<uint8_t>(std::clamp(Y, 16, 235));
        }
    }

    for (uint32_t y = 0; y < height; y += 2) {
        const uint8_t* row0 = bgra + static_cast<size_t>(y) * width * 4u;
        const uint8_t* row1 = bgra + static_cast<size_t>(std::min(y + 1u, height - 1u)) * width * 4u;
        uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2) * width;
        for (uint32_t x = 0; x < width; x += 2) {
            const uint32_t x1 = std::min(x + 1u, width - 1u);
            const int b = (row0[x * 4u + 0u] + row0[x1 * 4u + 0u] + row1[x * 4u + 0u] + row1[x1 * 4u + 0u] + 2) >> 2;
            const int g = (row0[x * 4u + 1u] + row0[x1 * 4u + 1u] + row1[x * 4u + 1u] + row1[x1 * 4u + 1u] + 2) >> 2;
            const int r = (row0[x * 4u + 2u] + row0[x1 * 4u + 2u] + row1[x * 4u + 2u] + row1[x1 * 4u + 2u] + 2) >> 2;
            // U = 128 + (-0.101*R - 0.339*G + 0.439*B)
            // V = 128 + ( 0.439*R - 0.399*G - 0.040*B)
            const int U = ((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128;
            const int V = ((112 * r - 102 * g - 10 * b + 128) >> 8) + 128;
            uvRow[x] = static_cast<uint8_t>(std::clamp(U, 16, 240));
            uvRow[x + 1u] = static_cast<uint8_t>(std::clamp(V, 16, 240));
        }
    }
}

// ---------------------------------------------------------------------------
// Direct2D Vector Drawing Helpers (Zero external assets or third-party fonts)
// ---------------------------------------------------------------------------

void DrawClickEffects(
    ID2D1DeviceContext* dc,
    const std::vector<ActiveClickEffect>& clicks)
{
    if (!dc || clicks.empty()) return;

    for (const auto& fx : clicks) {
        const float u = std::clamp(fx.progress, 0.0f, 1.0f);
        if (u >= 1.0f || fx.opacity <= 1e-3f || fx.style == ClickEffectStyle::None) {
            continue;
        }
        const float easeOut = 1.0f - (1.0f - u) * (1.0f - u) * (1.0f - u);
        const float baseR = std::clamp(fx.radiusPx, 12.0f, 160.0f);
        const D2D1_POINT_2F center = D2D1::Point2F(fx.x, fx.y);

        if (fx.style == ClickEffectStyle::Ripple) {
            const float radius = baseR * (0.18f + 0.82f * easeOut);
            const float fade = (1.0f - u) * (1.0f - u * 0.35f) * fx.opacity;
            const float strokeW = std::max(1.25f, (3.8f - 2.2f * u) * (baseR / 36.0f));

            // Subtle inner wash during the opening impact.
            if (u < 0.40f) {
                const float fillAlpha = (1.0f - u / 0.40f) * 0.24f * fx.opacity;
                ComPtr<ID2D1SolidColorBrush> fillBrush;
                if (SUCCEEDED(dc->CreateSolidColorBrush(ColorFromRgba(fx.colorRgba, fillAlpha), &fillBrush))) {
                    dc->FillEllipse(D2D1::Ellipse(center, radius * 0.92f, radius * 0.92f), fillBrush.Get());
                }
            }

            ComPtr<ID2D1SolidColorBrush> ringBrush;
            if (SUCCEEDED(dc->CreateSolidColorBrush(ColorFromRgba(fx.colorRgba, fade), &ringBrush))) {
                dc->DrawEllipse(D2D1::Ellipse(center, radius, radius), ringBrush.Get(), strokeW);
                if (fx.isSecondaryButton) {
                    const float outerR = radius * 1.22f;
                    ComPtr<ID2D1SolidColorBrush> secBrush;
                    if (SUCCEEDED(dc->CreateSolidColorBrush(ColorFromRgba(fx.colorRgba, fade * 0.55f), &secBrush))) {
                        dc->DrawEllipse(D2D1::Ellipse(center, outerR, outerR), secBrush.Get(), std::max(1.0f, strokeW * 0.55f));
                    }
                }
            }
        } else if (fx.style == ClickEffectStyle::SoftGlow) {
            const float radius = baseR * (0.30f + 0.85f * easeOut);
            const float fade = std::sin(std::min(1.0f, u * 4.5f) * (kPiF * 0.5f)) * (1.0f - u) * (1.0f - u * 0.25f) * fx.opacity;
            D2D1_GRADIENT_STOP stops[3] = {
                {0.0f, ColorFromRgba(fx.colorRgba, fade * 0.78f)},
                {0.50f, ColorFromRgba(fx.colorRgba, fade * 0.36f)},
                {1.0f, ColorFromRgba(fx.colorRgba, 0.0f)}
            };
            ComPtr<ID2D1GradientStopCollection> stopCol;
            if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 3, &stopCol))) {
                ComPtr<ID2D1RadialGradientBrush> radBrush;
                if (SUCCEEDED(dc->CreateRadialGradientBrush(
                        D2D1::RadialGradientBrushProperties(center, D2D1::Point2F(0, 0), radius, radius),
                        stopCol.Get(),
                        &radBrush))) {
                    dc->FillEllipse(D2D1::Ellipse(center, radius, radius), radBrush.Get());
                }
            }
        } else if (fx.style == ClickEffectStyle::DoubleRing) {
            // Primary outer elastic ring
            const float r1 = baseR * (0.20f + 0.85f * easeOut);
            const float a1 = (1.0f - u) * fx.opacity;
            const float sw1 = std::max(1.2f, 3.2f * (1.0f - 0.55f * u) * (baseR / 36.0f));
            ComPtr<ID2D1SolidColorBrush> b1;
            if (SUCCEEDED(dc->CreateSolidColorBrush(ColorFromRgba(fx.colorRgba, a1), &b1))) {
                dc->DrawEllipse(D2D1::Ellipse(center, r1, r1), b1.Get(), sw1);
            }
            // Delayed secondary elastic ring with slight spring overshoot
            if (u > 0.14f) {
                const float u2 = std::clamp((u - 0.14f) / 0.86f, 0.0f, 1.0f);
                const float elastic = 1.0f - std::exp(-5.5f * u2) * std::cos(9.0f * u2);
                const float r2 = baseR * (0.14f + 0.62f * std::clamp(elastic, 0.0f, 1.15f));
                const float a2 = (1.0f - u2) * 0.85f * fx.opacity;
                const float sw2 = std::max(1.0f, 2.4f * (1.0f - 0.45f * u2) * (baseR / 36.0f));
                ComPtr<ID2D1SolidColorBrush> b2;
                if (SUCCEEDED(dc->CreateSolidColorBrush(ColorFromRgba(fx.colorRgba, a2), &b2))) {
                    dc->DrawEllipse(D2D1::Ellipse(center, r2, r2), b2.Get(), sw2);
                }
            }
        } else if (fx.style == ClickEffectStyle::FocusFlash) {
            const float fade = (1.0f - u) * (1.0f - u) * fx.opacity;
            // Bright focus halo
            const float haloR = baseR * (0.55f - 0.18f * std::sin(u * kPiF) + 0.35f * easeOut);
            D2D1_GRADIENT_STOP stops[3] = {
                {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, fade * 0.68f)},
                {0.45f, ColorFromRgba(fx.colorRgba, fade * 0.55f)},
                {1.0f, ColorFromRgba(fx.colorRgba, 0.0f)}
            };
            ComPtr<ID2D1GradientStopCollection> stopCol;
            if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 3, &stopCol))) {
                ComPtr<ID2D1RadialGradientBrush> radBrush;
                if (SUCCEEDED(dc->CreateRadialGradientBrush(
                        D2D1::RadialGradientBrushProperties(center, D2D1::Point2F(0, 0), haloR, haloR),
                        stopCol.Get(),
                        &radBrush))) {
                    dc->FillEllipse(D2D1::Ellipse(center, haloR, haloR), radBrush.Get());
                }
            }
            // 8 crisp radial spark ticks
            ComPtr<ID2D1SolidColorBrush> tickBrush;
            if (SUCCEEDED(dc->CreateSolidColorBrush(ColorFromRgba(fx.colorRgba, fade * 0.95f), &tickBrush))) {
                const float inner = baseR * (0.28f + 0.45f * easeOut);
                const float outer = baseR * (0.58f + 0.50f * easeOut);
                const float sw = std::max(1.4f, 2.4f * (baseR / 36.0f));
                for (int i = 0; i < 8; ++i) {
                    const float ang = static_cast<float>(i) * (kPiF * 0.25f);
                    const float cs = std::cos(ang);
                    const float sn = std::sin(ang);
                    dc->DrawLine(
                        D2D1::Point2F(fx.x + cs * inner, fx.y + sn * inner),
                        D2D1::Point2F(fx.x + cs * outer, fx.y + sn * outer),
                        tickBrush.Get(),
                        sw);
                }
            }
        }
    }
}

void DrawPolygonPath(
    ID2D1Factory1* factory,
    ID2D1DeviceContext* dc,
    const D2D1_POINT_2F* pts,
    size_t count,
    ID2D1Brush* shadowBrush,
    ID2D1Brush* fillBrush,
    ID2D1Brush* strokeBrush,
    float strokeWidth,
    ID2D1StrokeStyle* strokeStyle)
{
    if (!factory || !dc || !pts || count < 3) return;
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory->CreatePathGeometry(&geo))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink))) return;
    sink->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLines(pts + 1, static_cast<UINT32>(count - 1));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();

    if (shadowBrush) {
        D2D1_MATRIX_3X2_F cur{};
        dc->GetTransform(&cur);
        dc->SetTransform(D2D1::Matrix3x2F::Translation(1.2f, 2.0f) * cur);
        dc->FillGeometry(geo.Get(), shadowBrush);
        dc->SetTransform(cur);
    }
    if (fillBrush) {
        dc->FillGeometry(geo.Get(), fillBrush);
    }
    if (strokeBrush && strokeWidth > 0.0f) {
        dc->DrawGeometry(geo.Get(), strokeBrush, strokeWidth, strokeStyle);
    }
}

void DrawVectorCursor(
    ID2D1Factory1* factory,
    ID2D1DeviceContext* dc,
    const EvaluatedCursorState& cur)
{
    if (!factory || !dc || !cur.visible || cur.shape == ResolvedCursorShape::None || cur.opacity <= 1e-3f) {
        return;
    }

    const float alpha = std::clamp(cur.opacity, 0.0f, 1.0f);
    const float scale = std::clamp(cur.scale, 0.15f, 8.0f);

    ComPtr<ID2D1SolidColorBrush> darkFill;
    ComPtr<ID2D1SolidColorBrush> whiteFill;
    ComPtr<ID2D1SolidColorBrush> shadowBrush;
    ComPtr<ID2D1SolidColorBrush> redBrush;
    ComPtr<ID2D1SolidColorBrush> touchFill;
    ComPtr<ID2D1StrokeStyle> roundStroke;

    dc->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.09f, 0.12f, alpha), &darkFill);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, alpha), &whiteFill);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.30f * alpha), &shadowBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.92f, 0.22f, 0.22f, alpha), &redBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.42f * alpha), &touchFill);

    D2D1_STROKE_STYLE_PROPERTIES strokeProps = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND, 4.0f, D2D1_DASH_STYLE_SOLID, 0.0f);
    factory->CreateStrokeStyle(&strokeProps, nullptr, 0, &roundStroke);

    D2D1_MATRIX_3X2_F savedTransform{};
    dc->GetTransform(&savedTransform);

    // Hotspot-anchored transform: scale & tilt around (0, 0) then translate to (cur.x, cur.y)
    // guarantees zero hotspot pixel drift during tilt or press-down bounce!
    const D2D1_MATRIX_3X2_F xform =
        D2D1::Matrix3x2F::Scale(scale, scale, D2D1::Point2F(0.0f, 0.0f)) *
        D2D1::Matrix3x2F::Rotation(cur.tiltDegrees, D2D1::Point2F(0.0f, 0.0f)) *
        D2D1::Matrix3x2F::Translation(cur.x, cur.y);
    dc->SetTransform(xform * savedTransform);

    switch (cur.shape) {
        case ResolvedCursorShape::Arrow:
        case ResolvedCursorShape::Help: {
            // Crisp modern vector arrow pointer, hotspot at tip (0, 0), height ~25px at 1.0x.
            const D2D1_POINT_2F arrowPts[] = {
                {0.0f, 0.0f},
                {0.0f, 22.5f},
                {5.4f, 17.6f},
                {9.2f, 25.0f},
                {12.6f, 23.4f},
                {8.8f, 16.0f},
                {15.8f, 15.6f}
            };
            DrawPolygonPath(factory, dc, arrowPts, std::size(arrowPts),
                shadowBrush.Get(), darkFill.Get(), whiteFill.Get(), 1.85f, roundStroke.Get());
            if (cur.shape == ResolvedCursorShape::Help) {
                const D2D1_ELLIPSE badge = D2D1::Ellipse(D2D1::Point2F(16.0f, 21.0f), 4.8f, 4.8f);
                dc->FillEllipse(badge, darkFill.Get());
                dc->DrawEllipse(badge, whiteFill.Get(), 1.3f);
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(16.0f, 23.2f), 0.9f, 0.9f), whiteFill.Get());
            }
            break;
        }
        case ResolvedCursorShape::Hand: {
            // Clean vector pointing hand silhouette, hotspot at index fingertip (0, 0).
            const D2D1_POINT_2F handPts[] = {
                {0.0f, 0.0f},
                {2.2f, 0.4f},
                {2.6f, 9.2f},
                {4.8f, 8.2f},
                {6.8f, 9.0f},
                {7.2f, 10.2f},
                {9.2f, 9.2f},
                {11.0f, 10.2f},
                {11.4f, 11.4f},
                {13.0f, 10.8f},
                {14.6f, 12.2f},
                {14.4f, 18.8f},
                {11.6f, 23.4f},
                {3.0f, 23.4f},
                {-2.0f, 18.6f},
                {-4.8f, 14.2f},
                {-3.8f, 12.0f},
                {-1.6f, 12.4f},
                {-0.6f, 14.2f},
                {-1.8f, 1.4f}
            };
            DrawPolygonPath(factory, dc, handPts, std::size(handPts),
                shadowBrush.Get(), whiteFill.Get(), darkFill.Get(), 1.65f, roundStroke.Get());
            break;
        }
        case ResolvedCursorShape::IBeam: {
            // Crisp serifed vertical I-Beam centered at hotspot (0, 0).
            auto drawBeam = [&](ID2D1Brush* b, float w) {
                dc->DrawLine(D2D1::Point2F(0.0f, -11.0f), D2D1::Point2F(0.0f, 11.0f), b, w, roundStroke.Get());
                dc->DrawLine(D2D1::Point2F(-4.8f, -11.0f), D2D1::Point2F(4.8f, -11.0f), b, w, roundStroke.Get());
                dc->DrawLine(D2D1::Point2F(-4.8f, 11.0f), D2D1::Point2F(4.8f, 11.0f), b, w, roundStroke.Get());
            };
            drawBeam(whiteFill.Get(), 4.2f);
            drawBeam(darkFill.Get(), 1.9f);
            break;
        }
        case ResolvedCursorShape::Cross: {
            // Precision crosshair with open 2.5px center gap around hotspot (0, 0).
            auto drawCross = [&](ID2D1Brush* b, float w) {
                dc->DrawLine(D2D1::Point2F(-12.0f, 0.0f), D2D1::Point2F(-2.5f, 0.0f), b, w, roundStroke.Get());
                dc->DrawLine(D2D1::Point2F(2.5f, 0.0f), D2D1::Point2F(12.0f, 0.0f), b, w, roundStroke.Get());
                dc->DrawLine(D2D1::Point2F(0.0f, -12.0f), D2D1::Point2F(0.0f, -2.5f), b, w, roundStroke.Get());
                dc->DrawLine(D2D1::Point2F(0.0f, 2.5f), D2D1::Point2F(0.0f, 12.0f), b, w, roundStroke.Get());
            };
            drawCross(whiteFill.Get(), 4.0f);
            drawCross(darkFill.Get(), 1.8f);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(0.0f, 0.0f), 1.3f, 1.3f), darkFill.Get());
            break;
        }
        case ResolvedCursorShape::Grab: {
            // Open/closed grab palm centered at hotspot (0, 0).
            const float closeOffset = cur.buttonDown ? 2.4f : 0.0f;
            const D2D1_POINT_2F grabPts[] = {
                {-6.0f, -6.5f + closeOffset},
                {-3.5f, -9.5f + closeOffset},
                {-1.5f, -3.5f + closeOffset},
                {-0.5f, -10.5f + closeOffset},
                {2.0f, -10.5f + closeOffset},
                {2.5f, -3.5f + closeOffset},
                {4.2f, -9.5f + closeOffset},
                {6.5f, -8.5f + closeOffset},
                {6.2f, -2.5f + closeOffset},
                {8.2f, -6.5f + closeOffset},
                {9.8f, -5.0f + closeOffset},
                {8.5f, 5.5f},
                {4.5f, 10.5f},
                {-4.5f, 10.5f},
                {-9.5f, 4.5f},
                {-9.0f, -2.0f + closeOffset}
            };
            DrawPolygonPath(factory, dc, grabPts, std::size(grabPts),
                shadowBrush.Get(), whiteFill.Get(), darkFill.Get(), 1.65f, roundStroke.Get());
            break;
        }
        case ResolvedCursorShape::Forbidden: {
            // High-contrast forbidden circle with diagonal slash centered at (0, 0).
            const D2D1_ELLIPSE e = D2D1::Ellipse(D2D1::Point2F(0.0f, 0.0f), 10.5f, 10.5f);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(1.0f, 1.8f), 11.2f, 11.2f), shadowBrush.Get());
            dc->FillEllipse(e, whiteFill.Get());
            dc->DrawEllipse(e, redBrush.Get(), 2.8f);
            dc->DrawLine(D2D1::Point2F(-7.2f, -7.2f), D2D1::Point2F(7.2f, 7.2f), redBrush.Get(), 2.8f, roundStroke.Get());
            break;
        }
        case ResolvedCursorShape::TouchDot: {
            // Clean translucent touch indicator dot centered at (0, 0).
            const float r = cur.buttonDown ? 10.2f : 12.0f;
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(0.8f, 1.6f), r + 0.8f, r + 0.8f), shadowBrush.Get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(0.0f, 0.0f), r, r), touchFill.Get());
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(0.0f, 0.0f), r, r), whiteFill.Get(), 2.0f);
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(0.0f, 0.0f), r + 1.2f, r + 1.2f), darkFill.Get(), 0.9f);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(0.0f, 0.0f), 2.8f, 2.8f), whiteFill.Get());
            break;
        }
        case ResolvedCursorShape::Wait: {
            const D2D1_ELLIPSE e = D2D1::Ellipse(D2D1::Point2F(0.0f, 0.0f), 10.0f, 10.0f);
            dc->DrawEllipse(e, whiteFill.Get(), 4.2f);
            dc->DrawEllipse(e, darkFill.Get(), 2.1f);
            dc->DrawLine(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, -5.5f), darkFill.Get(), 2.0f, roundStroke.Get());
            dc->DrawLine(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(4.2f, 2.2f), darkFill.Get(), 2.0f, roundStroke.Get());
            break;
        }
        case ResolvedCursorShape::ResizeNS:
        case ResolvedCursorShape::ResizeWE:
        case ResolvedCursorShape::ResizeNWSE:
        case ResolvedCursorShape::ResizeNESW: {
            float rot = 0.0f;
            if (cur.shape == ResolvedCursorShape::ResizeWE) rot = 90.0f;
            else if (cur.shape == ResolvedCursorShape::ResizeNWSE) rot = -45.0f;
            else if (cur.shape == ResolvedCursorShape::ResizeNESW) rot = 45.0f;
            dc->SetTransform(D2D1::Matrix3x2F::Rotation(rot, D2D1::Point2F(0.0f, 0.0f)) * xform * savedTransform);
            const D2D1_POINT_2F arrow2[] = {
                {0.0f, -12.0f},
                {4.6f, -6.5f},
                {1.8f, -6.5f},
                {1.8f, 6.5f},
                {4.6f, 6.5f},
                {0.0f, 12.0f},
                {-4.6f, 6.5f},
                {-1.8f, 6.5f},
                {-1.8f, -6.5f},
                {-4.6f, -6.5f}
            };
            DrawPolygonPath(factory, dc, arrow2, std::size(arrow2),
                shadowBrush.Get(), darkFill.Get(), whiteFill.Get(), 1.6f, roundStroke.Get());
            break;
        }
        case ResolvedCursorShape::None:
            break;
    }

    dc->SetTransform(savedTransform);
}

void DrawKeyHintCapsules(
    ID2D1DeviceContext* dc,
    IDWriteFactory* dwrite,
    uint32_t canvasW,
    uint32_t canvasH,
    const std::vector<ActiveKeyHint>& hints,
    const CompositorSettings& settings)
{
    if (!dc || !dwrite || hints.empty() || !settings.keyHintsVisible) return;

    const float fontSize = std::clamp(settings.keyHintFontSize, 12.0f, 40.0f);
    ComPtr<IDWriteTextFormat> textFormat;
    HRESULT hr = dwrite->CreateTextFormat(
        L"Segoe UI Variable",
        nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        fontSize,
        L"zh-CN",
        &textFormat);
    if (FAILED(hr) || !textFormat) {
        hr = dwrite->CreateTextFormat(
            L"Microsoft YaHei UI",
            nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            fontSize,
            L"zh-CN",
            &textFormat);
    }
    if (FAILED(hr) || !textFormat) return;
    textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    auto measureText = [&](const std::wstring& w) -> float {
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(dwrite->CreateTextLayout(w.c_str(), static_cast<UINT32>(w.size()),
                textFormat.Get(), 1000.0f, fontSize * 2.0f, &layout)) || !layout) {
            return static_cast<float>(w.size()) * fontSize * 0.62f;
        }
        DWRITE_TEXT_METRICS m{};
        layout->GetMetrics(&m);
        return std::max(m.widthIncludingTrailingWhitespace, fontSize * 0.6f);
    };

    const float padX = fontSize * 0.72f;
    const float padY = fontSize * 0.42f;
    const float capPadX = fontSize * 0.46f;
    const float capGap = fontSize * 0.34f;
    const float pillH = fontSize * 1.95f + padY * 0.5f;
    const float stackGap = fontSize * 0.45f;
    const float marginPx = std::clamp(static_cast<float>(std::min(canvasW, canvasH)) * 0.045f, 16.0f, 56.0f);

    const bool topAlign = (settings.keyHintPosition == KeyHintPosition::TopCenter);

    for (size_t idx = 0; idx < hints.size(); ++idx) {
        // Most recent hint sits closest to the anchor edge.
        const size_t revIdx = hints.size() - 1u - idx;
        const ActiveKeyHint& h = hints[revIdx];
        const float alpha = std::clamp(h.opacity, 0.0f, 1.0f);
        if (alpha <= 1e-3f) continue;

        float contentW = 0.0f;
        std::vector<std::pair<std::wstring, float>> capWidths;
        if (h.isTypingIndicator || h.keycaps.empty()) {
            const std::wstring labelW = Utf8ToWide(h.displayLabel.empty() ? "\xE6\xAD\xA3\xE5\x9C\xA8\xE8\xBE\x93\xE5\x85\xA5..." : h.displayLabel);
            const float tw = measureText(labelW);
            const float dotSpace = fontSize * 0.95f;
            contentW = dotSpace + tw;
            capWidths.emplace_back(labelW, tw);
        } else {
            const float plusW = measureText(L"+");
            for (size_t k = 0; k < h.keycaps.size(); ++k) {
                const std::wstring kw = Utf8ToWide(h.keycaps[k]);
                const float tw = std::max(measureText(kw), fontSize * 0.95f);
                const float boxW = tw + capPadX * 2.0f;
                capWidths.emplace_back(kw, boxW);
                contentW += boxW;
                if (k + 1 < h.keycaps.size()) {
                    contentW += capGap * 2.0f + plusW;
                }
            }
        }

        const float pillW = contentW + padX * 2.0f;
        KeyHintRect rect = ComputeKeyHintPillRect(
            canvasW, canvasH, pillW, pillH, settings.keyHintPosition, marginPx);
        const float stackOffset = static_cast<float>(idx) * (pillH + stackGap);
        if (topAlign) {
            rect.y = std::min(static_cast<float>(canvasH) - pillH - 8.0f, rect.y + stackOffset);
        } else {
            rect.y = std::max(8.0f, rect.y - stackOffset);
        }

        const D2D1_ROUNDED_RECT pillRR = D2D1::RoundedRect(
            D2D1::RectF(rect.x, rect.y, rect.x + rect.width, rect.y + rect.height),
            rect.height * 0.42f, rect.height * 0.42f);

        ComPtr<ID2D1SolidColorBrush> shadowBrush;
        ComPtr<ID2D1SolidColorBrush> bgBrush;
        ComPtr<ID2D1SolidColorBrush> borderBrush;
        ComPtr<ID2D1SolidColorBrush> capBgBrush;
        ComPtr<ID2D1SolidColorBrush> capBorderBrush;
        ComPtr<ID2D1SolidColorBrush> textBrush;
        ComPtr<ID2D1SolidColorBrush> mutedBrush;
        ComPtr<ID2D1SolidColorBrush> accentBrush;

        dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.34f * alpha), &shadowBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.10f, 0.14f, 0.88f * alpha), &bgBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f * alpha), &borderBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f * alpha), &capBgBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f * alpha), &capBorderBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.98f, 0.99f, alpha), &textBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.75f, 0.78f, 0.84f, 0.85f * alpha), &mutedBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.42f, 0.21f, alpha), &accentBrush);

        const D2D1_ROUNDED_RECT shadowRR = D2D1::RoundedRect(
            D2D1::RectF(rect.x, rect.y + 3.0f, rect.x + rect.width, rect.y + rect.height + 3.0f),
            rect.height * 0.42f, rect.height * 0.42f);
        dc->FillRoundedRectangle(shadowRR, shadowBrush.Get());
        dc->FillRoundedRectangle(pillRR, bgBrush.Get());
        dc->DrawRoundedRectangle(pillRR, borderBrush.Get(), 1.25f);

        if (h.isTypingIndicator || h.keycaps.empty()) {
            const float cy = rect.y + rect.height * 0.5f;
            const float dotR = std::max(3.5f, fontSize * 0.22f);
            const float dotX = rect.x + padX + dotR;
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, cy), dotR, dotR), accentBrush.Get());
            const D2D1_RECT_F tr = D2D1::RectF(
                dotX + dotR + fontSize * 0.35f, rect.y,
                rect.x + rect.width - padX * 0.5f, rect.y + rect.height);
            textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            dc->DrawTextW(
                capWidths[0].first.c_str(),
                static_cast<UINT32>(capWidths[0].first.size()),
                textFormat.Get(),
                tr,
                textBrush.Get());
            textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            const float plusW = measureText(L"+");
            const float capH = rect.height - padY * 1.15f;
            const float capY = rect.y + (rect.height - capH) * 0.5f;
            float cursorX = rect.x + (rect.width - contentW) * 0.5f;
            for (size_t k = 0; k < capWidths.size(); ++k) {
                const float boxW = capWidths[k].second;
                const D2D1_ROUNDED_RECT capRR = D2D1::RoundedRect(
                    D2D1::RectF(cursorX, capY, cursorX + boxW, capY + capH),
                    capH * 0.26f, capH * 0.26f);
                dc->FillRoundedRectangle(capRR, capBgBrush.Get());
                dc->DrawRoundedRectangle(capRR, capBorderBrush.Get(), 1.0f);
                dc->DrawTextW(
                    capWidths[k].first.c_str(),
                    static_cast<UINT32>(capWidths[k].first.size()),
                    textFormat.Get(),
                    D2D1::RectF(cursorX, capY, cursorX + boxW, capY + capH),
                    textBrush.Get());
                cursorX += boxW;
                if (k + 1 < capWidths.size()) {
                    const D2D1_RECT_F pr = D2D1::RectF(cursorX, rect.y, cursorX + capGap * 2.0f + plusW, rect.y + rect.height);
                    dc->DrawTextW(L"+", 1, textFormat.Get(), pr, mutedBrush.Get());
                    cursorX += capGap * 2.0f + plusW;
                }
            }
        }
    }
}

struct ScopedComInit {
    bool initialized = false;
    ScopedComInit() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        initialized = SUCCEEDED(hr);
    }
    ~ScopedComInit() {
        if (initialized) CoUninitialize();
    }
};

struct ScopedMfInit {
    bool initialized = false;
    ErrorInfo Init() {
        HRESULT hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::MediaFoundationError, "MFStartup failed: " + FormatHResult(hr), hr);
        }
        initialized = true;
        return ErrorInfo::Success();
    }
    ~ScopedMfInit() {
        if (initialized) MFShutdown();
    }
};

// Decodes a single BGRA32 frame at timeSec from an MP4 file via Media Foundation.
ErrorInfo DecodeVideoFrameBgraAt(
    const std::filesystem::path& videoPath,
    double timeSec,
    uint32_t& outW,
    uint32_t& outH,
    std::vector<uint8_t>& outBgra,
    const std::atomic<bool>* cancelFlag)
{
    if (cancelFlag && cancelFlag->load()) {
        return ErrorInfo::Make(ErrorCode::Cancelled, "预览解码已取消。");
    }

    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 2);
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(videoPath.wstring().c_str(), attrs.Get(), &reader);
    if (FAILED(hr) || !reader) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "无法打开视频流：" + FormatHResult(hr), hr);
    }

    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

    ComPtr<IMFMediaType> reqType;
    MFCreateMediaType(&reqType);
    reqType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    reqType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, reqType.Get());
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "无法解码为 BGRA32：" + FormatHResult(hr), hr);
    }

    ComPtr<IMFMediaType> nativeType;
    UINT32 visW = 0, visH = 0;
    UINT32 cropX = 0, cropY = 0;
    if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nativeType)) && nativeType) {
        MFGetAttributeSize(nativeType.Get(), MF_MT_FRAME_SIZE, &visW, &visH);
        MFVideoArea natArea{};
        UINT32 natAreaSize = 0;
        if (SUCCEEDED(nativeType->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&natArea), sizeof(natArea), &natAreaSize)) &&
            natAreaSize == sizeof(natArea) && natArea.Area.cx >= 2 && natArea.Area.cy >= 2) {
            cropX = static_cast<UINT32>(std::max<INT32>(0, natArea.OffsetX.value));
            cropY = static_cast<UINT32>(std::max<INT32>(0, natArea.OffsetY.value));
            visW = static_cast<UINT32>(natArea.Area.cx);
            visH = static_cast<UINT32>(natArea.Area.cy);
        }
    }

    ComPtr<IMFMediaType> curType;
    UINT32 codedW = 0, codedH = 0;
    LONG stride = 0;
    auto inspectCurType = [&](IMFMediaType* mt) {
        if (!mt) return;
        MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &codedW, &codedH);
        UINT32 rawStride = 0;
        if (SUCCEEDED(mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
            stride = static_cast<LONG>(rawStride);
        }
        MFVideoArea area{};
        UINT32 areaSize = 0;
        if (SUCCEEDED(mt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &areaSize)) &&
            areaSize == sizeof(area) && area.Area.cx >= 2 && area.Area.cy >= 2) {
            cropX = static_cast<UINT32>(std::max<INT32>(0, area.OffsetX.value));
            cropY = static_cast<UINT32>(std::max<INT32>(0, area.OffsetY.value));
            visW = static_cast<UINT32>(area.Area.cx);
            visH = static_cast<UINT32>(area.Area.cy);
        }
    };
    if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curType)) && curType) {
        inspectCurType(curType.Get());
    }
    if (codedW < 2 || codedH < 2) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "视频分辨率无效。");
    }
    if (visW < 2 || visH < 2) {
        visW = codedW;
        visH = codedH;
    }
    if (stride == 0) stride = static_cast<LONG>(codedW * 4u);

    const LONGLONG targetHns = static_cast<LONGLONG>(std::max(0.0, timeSec) * 1e7);
    if (targetHns > 0) {
        PROPVARIANT pos;
        PropVariantInit(&pos);
        pos.vt = VT_I8;
        pos.hVal.QuadPart = targetHns;
        reader->SetCurrentPosition(GUID_NULL, pos);
        PropVariantClear(&pos);
    }

    ComPtr<IMFSample> chosenSample;
    for (int i = 0; i < 600; ++i) {
        if (cancelFlag && cancelFlag->load()) {
            return ErrorInfo::Make(ErrorCode::Cancelled, "预览解码已取消。");
        }
        DWORD streamIdx = 0;
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &streamIdx, &flags, &ts, &sample);
        if (FAILED(hr)) break;
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            ComPtr<IMFMediaType> nt;
            if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &nt)) && nt) {
                inspectCurType(nt.Get());
            }
        }
        if (sample) {
            chosenSample = sample;
            if (ts >= targetHns - 100'000LL) {
                break;
            }
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }

    if (!chosenSample) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "未能从视频轨解码出预览帧。");
    }

    ComPtr<IMFMediaBuffer> buf;
    hr = chosenSample->ConvertToContiguousBuffer(&buf);
    if (FAILED(hr) || !buf) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "读取视频帧缓冲失败：" + FormatHResult(hr), hr);
    }
    BYTE* src = nullptr;
    DWORD len = 0;
    hr = buf->Lock(&src, nullptr, &len);
    if (FAILED(hr) || !src) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "锁定视频帧缓冲失败：" + FormatHResult(hr), hr);
    }

    const UINT32 offX = (cropX + 2u <= codedW) ? cropX : 0u;
    const UINT32 offY = (cropY + 2u <= codedH) ? cropY : 0u;
    const UINT32 w = std::min(visW, codedW - offX);
    const UINT32 h = std::min(visH, codedH - offY);
    const size_t absStride = static_cast<size_t>(stride < 0 ? -stride : stride);
    const size_t dstRowBytes = static_cast<size_t>(w) * 4u;
    const size_t srcOffsetBytes = static_cast<size_t>(offX) * 4u;
    const bool bottomUp = stride < 0;
    if (absStride < srcOffsetBytes + dstRowBytes || static_cast<uint64_t>(absStride) * codedH > static_cast<uint64_t>(len)) {
        buf->Unlock();
        return ErrorInfo::Make(ErrorCode::RuntimeError, "解码帧缓冲大小与分辨率不匹配。");
    }

    outW = w;
    outH = h;
    outBgra.resize(dstRowBytes * h);
    for (uint32_t y = 0; y < h; ++y) {
        const uint32_t srcRow = bottomUp ? (codedH - 1u - (offY + y)) : (offY + y);
        uint8_t* dstRow = outBgra.data() + static_cast<size_t>(y) * dstRowBytes;
        const uint8_t* sRow = src + static_cast<size_t>(srcRow) * absStride + srcOffsetBytes;
        std::memcpy(dstRow, sRow, dstRowBytes);
        // Ensure opaque alpha for RGB32 frames where alpha byte may be 0.
        for (uint32_t x = 0; x < w; ++x) {
            dstRow[x * 4u + 3u] = 255;
        }
    }
    buf->Unlock();
    return ErrorInfo::Success();
}

} // namespace

// ---------------------------------------------------------------------------
// SharedFrameCompositor::Impl
// ---------------------------------------------------------------------------

struct SharedFrameCompositor::Impl {
    bool initialized = false;
    bool hardwareAccelerated = false;
    uint32_t width = 0;
    uint32_t height = 0;

    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<ID3D11DeviceContext> d3dContext;
    ComPtr<ID2D1Factory1> d2dFactory;
    ComPtr<ID2D1Device> d2dDevice;
    ComPtr<ID2D1DeviceContext> d2dContext;
    ComPtr<IDWriteFactory> dwriteFactory;

    ComPtr<ID3D11Texture2D> renderTargetTex;
    ComPtr<ID3D11Texture2D> stagingReadbackTex;
    ComPtr<ID2D1Bitmap1> targetBitmap;
    ComPtr<ID2D1Bitmap1> sourceBitmap;

    std::vector<uint8_t> scratchBgra;

    ErrorInfo EnsureDevice() {
        if (d3dDevice && d2dContext && dwriteFactory) {
            return ErrorInfo::Success();
        }
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0
        };
        D3D_FEATURE_LEVEL createdLevel = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &d3dDevice,
            &createdLevel,
            &d3dContext);
        if (SUCCEEDED(hr) && d3dDevice) {
            hardwareAccelerated = true;
        } else {
            // Headless / CI / virtualized environment fallback: WARP still runs full D3D11 + Direct2D 1.1.
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                flags,
                levels,
                static_cast<UINT>(std::size(levels)),
                D3D11_SDK_VERSION,
                &d3dDevice,
                &createdLevel,
                &d3dContext);
            if (FAILED(hr) || !d3dDevice) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建 D3D11 合成设备失败：" + FormatHResult(hr), hr);
            }
            hardwareAccelerated = false;
        }

        D2D1_FACTORY_OPTIONS fopts{};
        hr = D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED,
            __uuidof(ID2D1Factory1),
            &fopts,
            reinterpret_cast<void**>(d2dFactory.GetAddressOf()));
        if (FAILED(hr) || !d2dFactory) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "创建 Direct2D 工厂失败：" + FormatHResult(hr), hr);
        }

        ComPtr<IDXGIDevice> dxgiDevice;
        hr = d3dDevice.As(&dxgiDevice);
        if (FAILED(hr) || !dxgiDevice) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "查询 DXGI 设备失败：" + FormatHResult(hr), hr);
        }

        hr = d2dFactory->CreateDevice(dxgiDevice.Get(), &d2dDevice);
        if (FAILED(hr) || !d2dDevice) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "创建 Direct2D 设备失败：" + FormatHResult(hr), hr);
        }

        hr = d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dContext);
        if (FAILED(hr) || !d2dContext) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "创建 Direct2D 上下文失败：" + FormatHResult(hr), hr);
        }

        hr = DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(dwriteFactory.GetAddressOf()));
        if (FAILED(hr) || !dwriteFactory) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "创建 DirectWrite 工厂失败：" + FormatHResult(hr), hr);
        }

        return ErrorInfo::Success();
    }

    ErrorInfo EnsureSize(uint32_t w, uint32_t h) {
        if (w < 2 || h < 2) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "合成画布尺寸无效。");
        }
        ErrorInfo devErr = EnsureDevice();
        if (!devErr.Ok()) return devErr;

        if (initialized && width == w && height == h && renderTargetTex && stagingReadbackTex && targetBitmap && sourceBitmap) {
            return ErrorInfo::Success();
        }

        // Roll back initialized state before releasing resources so a partial
        // allocation failure can never leave initialized==true with null GPU objects.
        initialized = false;
        width = 0;
        height = 0;
        d2dContext->SetTarget(nullptr);
        targetBitmap.Reset();
        sourceBitmap.Reset();
        renderTargetTex.Reset();
        stagingReadbackTex.Reset();

        D3D11_TEXTURE2D_DESC rtDesc{};
        rtDesc.Width = w;
        rtDesc.Height = h;
        rtDesc.MipLevels = 1;
        rtDesc.ArraySize = 1;
        rtDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        rtDesc.SampleDesc.Count = 1;
        rtDesc.Usage = D3D11_USAGE_DEFAULT;
        rtDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

        HRESULT hr = d3dDevice->CreateTexture2D(&rtDesc, nullptr, &renderTargetTex);
        if (FAILED(hr) || !renderTargetTex) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "创建合成渲染目标纹理失败：" + FormatHResult(hr), hr);
        }

        D3D11_TEXTURE2D_DESC stDesc = rtDesc;
        stDesc.Usage = D3D11_USAGE_STAGING;
        stDesc.BindFlags = 0;
        stDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = d3dDevice->CreateTexture2D(&stDesc, nullptr, &stagingReadbackTex);
        if (FAILED(hr) || !stagingReadbackTex) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "创建合成回读纹理失败：" + FormatHResult(hr), hr);
        }

        ComPtr<IDXGISurface> rtSurface;
        hr = renderTargetTex.As(&rtSurface);
        if (FAILED(hr) || !rtSurface) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "获取渲染目标 DXGI Surface 失败：" + FormatHResult(hr), hr);
        }

        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        hr = d2dContext->CreateBitmapFromDxgiSurface(rtSurface.Get(), &bp, &targetBitmap);
        if (FAILED(hr) || !targetBitmap) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "创建 Direct2D 目标位图失败：" + FormatHResult(hr), hr);
        }

        D2D1_BITMAP_PROPERTIES1 srcBp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            96.0f, 96.0f);
        hr = d2dContext->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, &srcBp, &sourceBitmap);
        if (FAILED(hr) || !sourceBitmap) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "创建 Direct2D 源帧位图失败：" + FormatHResult(hr), hr);
        }

        width = w;
        height = h;
        initialized = true;
        return ErrorInfo::Success();
    }

    // Core shared GPU rendering routine executed identically by preview & export.
    ErrorInfo RenderAndReadbackBgra(
        const uint8_t* inBgra,
        uint32_t w,
        uint32_t h,
        const CompositorFrameState& state,
        const CompositorSettings& settings,
        std::vector<uint8_t>& outBgra)
    {
        ErrorInfo szErr = EnsureSize(w, h);
        if (!szErr.Ok()) return szErr;

        const D2D1_RECT_U copyRect = D2D1::RectU(0, 0, w, h);
        HRESULT hr = sourceBitmap->CopyFromMemory(&copyRect, inBgra, w * 4u);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "上传底帧至 GPU 位图失败：" + FormatHResult(hr), hr);
        }

        d2dContext->SetTarget(targetBitmap.Get());
        d2dContext->SetDpi(96.0f, 96.0f);
        d2dContext->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        d2dContext->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());

        d2dContext->BeginDraw();
        d2dContext->DrawBitmap(
            sourceBitmap.Get(),
            D2D1::RectF(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)));

        // Layer 1: Click visual effects (underneath vector cursor).
        DrawClickEffects(d2dContext.Get(), state.cursor.activeClicks);

        // Layer 2: High-DPI lossless vector cursor.
        DrawVectorCursor(d2dFactory.Get(), d2dContext.Get(), state.cursor);

        // Layer 3: Privacy-safe screen key-hint capsule overlay.
        DrawKeyHintCapsules(d2dContext.Get(), dwriteFactory.Get(), w, h, state.keyHints, settings);

        hr = d2dContext->EndDraw();
        d2dContext->SetTarget(nullptr);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "Direct2D 合成渲染失败：" + FormatHResult(hr), hr);
        }

        d3dContext->CopyResource(stagingReadbackTex.Get(), renderTargetTex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        hr = d3dContext->Map(stagingReadbackTex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr) || !mapped.pData) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "映射 GPU 合成回读纹理失败：" + FormatHResult(hr), hr);
        }

        const size_t rowBytes = static_cast<size_t>(w) * 4u;
        outBgra.resize(rowBytes * h);
        const uint8_t* srcBase = static_cast<const uint8_t*>(mapped.pData);
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(
                outBgra.data() + static_cast<size_t>(y) * rowBytes,
                srcBase + static_cast<size_t>(y) * mapped.RowPitch,
                rowBytes);
        }
        d3dContext->Unmap(stagingReadbackTex.Get(), 0);
        return ErrorInfo::Success();
    }
};

SharedFrameCompositor::SharedFrameCompositor() : impl_(std::make_unique<Impl>()) {}
SharedFrameCompositor::~SharedFrameCompositor() = default;

ErrorInfo SharedFrameCompositor::Initialize(uint32_t width, uint32_t height) {
    return impl_->EnsureSize(width, height);
}

bool SharedFrameCompositor::IsInitialized() const noexcept { return impl_->initialized; }
bool SharedFrameCompositor::IsHardwareAccelerated() const noexcept { return impl_->hardwareAccelerated; }
uint32_t SharedFrameCompositor::Width() const noexcept { return impl_->width; }
uint32_t SharedFrameCompositor::Height() const noexcept { return impl_->height; }

ErrorInfo SharedFrameCompositor::CompositeBgraFrame(
    const uint8_t* inBgra,
    size_t inBytes,
    uint32_t width,
    uint32_t height,
    const CompositorFrameState& state,
    const CompositorSettings& settings,
    std::vector<uint8_t>& outBgra)
{
    if (!inBgra || width < 2 || height < 2) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "输入 BGRA 帧无效。");
    }
    const uint64_t needed = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 4u;
    if (static_cast<uint64_t>(inBytes) < needed) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "输入 BGRA 缓冲长度不足。");
    }
    return impl_->RenderAndReadbackBgra(inBgra, width, height, state, settings, outBgra);
}

ErrorInfo SharedFrameCompositor::CompositeNv12FrameInPlace(
    uint8_t* nv12Data,
    size_t nv12Bytes,
    uint32_t width,
    uint32_t height,
    const CompositorFrameState& state,
    const CompositorSettings& settings)
{
    if (!nv12Data || width < 2 || height < 2 || (width & 1u) != 0 || (height & 1u) != 0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "输入 NV12 帧无效。");
    }
    const uint64_t needed = static_cast<uint64_t>(width) * height + static_cast<uint64_t>(width) * (height / 2);
    if (static_cast<uint64_t>(nv12Bytes) < needed) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "输入 NV12 缓冲长度不足。");
    }
    ConvertNv12ToBgraBt709(nv12Data, width, height, impl_->scratchBgra);
    ErrorInfo err = impl_->RenderAndReadbackBgra(
        impl_->scratchBgra.data(), width, height, state, settings, impl_->scratchBgra);
    if (!err.Ok()) return err;
    ConvertBgraToNv12Bt709(impl_->scratchBgra.data(), width, height, nv12Data);
    return ErrorInfo::Success();
}

// ---------------------------------------------------------------------------
// WIC PNG Save / Load Helpers
// ---------------------------------------------------------------------------

ErrorInfo SaveBgraBufferToPng(
    const uint8_t* bgraData,
    uint32_t width,
    uint32_t height,
    const std::string& pngPathUtf8)
{
    if (!bgraData || width == 0 || height == 0 || pngPathUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "PNG 输出参数无效。");
    }
    ScopedComInit com;
    const std::filesystem::path outPath = PathFromUtf8(pngPathUtf8);
    if (outPath.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(outPath.parent_path()));
        if (!dirErr.Ok()) return dirErr;
    }

    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr) || !wic) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 WIC 工厂失败：" + FormatHResult(hr), hr);
    }

    ComPtr<IWICStream> stream;
    hr = wic->CreateStream(&stream);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "创建 WIC 流失败：" + FormatHResult(hr), hr);

    hr = stream->InitializeFromFilename(outPath.wstring().c_str(), GENERIC_WRITE);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "打开 PNG 输出文件失败：" + FormatHResult(hr), hr);

    ComPtr<IWICBitmapEncoder> encoder;
    hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 PNG 编码器失败：" + FormatHResult(hr), hr);

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "初始化 PNG 编码器失败：" + FormatHResult(hr), hr);

    ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 PNG 帧失败：" + FormatHResult(hr), hr);

    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "初始化 PNG 帧失败：" + FormatHResult(hr), hr);

    hr = frame->SetSize(width, height);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "设置 PNG 尺寸失败：" + FormatHResult(hr), hr);

    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&fmt);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "设置 PNG 像素格式失败：" + FormatHResult(hr), hr);

    const UINT stride = width * 4u;
    const UINT bufSize = stride * height;
    hr = frame->WritePixels(height, stride, bufSize, const_cast<BYTE*>(bgraData));
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "写入 PNG 像素失败：" + FormatHResult(hr), hr);

    hr = frame->Commit();
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "提交 PNG 帧失败：" + FormatHResult(hr), hr);

    hr = encoder->Commit();
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::IoError, "提交 PNG 文件失败：" + FormatHResult(hr), hr);

    return ErrorInfo::Success();
}

ErrorInfo LoadPngToBgraBuffer(
    const std::string& pngPathUtf8,
    uint32_t& outWidth,
    uint32_t& outHeight,
    std::vector<uint8_t>& outBgra)
{
    outWidth = 0;
    outHeight = 0;
    outBgra.clear();
    if (pngPathUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "PNG 路径为空。");
    }
    ScopedComInit com;
    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr) || !wic) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 WIC 工厂失败：" + FormatHResult(hr), hr);
    }

    ComPtr<IWICBitmapDecoder> decoder;
    hr = wic->CreateDecoderFromFilename(
        PathFromUtf8(pngPathUtf8).wstring().c_str(),
        nullptr,
        GENERIC_READ,
        WICDecodeMetadataCacheOnDemand,
        &decoder);
    if (FAILED(hr) || !decoder) {
        return ErrorInfo::Make(ErrorCode::IoError, "打开 PNG 文件失败：" + FormatHResult(hr), hr);
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "读取 PNG 帧失败：" + FormatHResult(hr), hr);
    }

    UINT w = 0, h = 0;
    hr = frame->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "PNG 尺寸无效。");
    }

    ComPtr<IWICFormatConverter> conv;
    hr = wic->CreateFormatConverter(&conv);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 WIC 转换器失败：" + FormatHResult(hr), hr);

    hr = conv->Initialize(
        frame.Get(),
        GUID_WICPixelFormat32bppBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0,
        WICBitmapPaletteTypeMedianCut);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "转换 PNG 为 BGRA32 失败：" + FormatHResult(hr), hr);

    const UINT stride = w * 4u;
    outBgra.resize(static_cast<size_t>(stride) * h);
    hr = conv->CopyPixels(nullptr, stride, static_cast<UINT>(outBgra.size()), outBgra.data());
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "复制 PNG 像素失败：" + FormatHResult(hr), hr);

    outWidth = w;
    outHeight = h;
    return ErrorInfo::Success();
}

// ---------------------------------------------------------------------------
// ProjectPreviewSession
// ---------------------------------------------------------------------------

struct ProjectPreviewSession::Impl {
    std::atomic<bool> open{ false };
    std::atomic<bool> hasMouseEvents{ false };
    std::atomic<bool> hasKeyEvents{ false };
    std::atomic<bool> hasBakedCursor{ false };
    std::atomic<double> durationSec{ 0.0 };
    std::atomic<uint32_t> baseWidthAtomic{ 0 };
    std::atomic<uint32_t> baseHeightAtomic{ 0 };
    std::atomic<uint32_t> manifestWidthAtomic{ 0 };
    std::atomic<uint32_t> manifestHeightAtomic{ 0 };

    std::string projectDirUtf8;
    ProjectManifest manifest{};
    std::filesystem::path screenPath;

    std::vector<MouseEventRecord> mouseEvents;
    std::vector<KeyEventRecord> keyEvents;
    KeyHintTrack keyHintTrack;
    CursorTrackCache trackCache{32u * 1024u * 1024u};
    SharedFrameCompositor compositor;

    // Base frame cache so parameter slider drags don't re-decode the MP4.
    double cachedBaseTimeSec = -1.0;
    uint32_t baseWidth = 0;
    uint32_t baseHeight = 0;
    std::vector<uint8_t> cachedBaseBgra;
    std::mutex mutex;
};

ProjectPreviewSession::ProjectPreviewSession() : impl_(std::make_unique<Impl>()) {}
ProjectPreviewSession::~ProjectPreviewSession() = default;

ErrorInfo ProjectPreviewSession::Open(const std::string& projectDirUtf8, const std::atomic<bool>* cancelFlag) {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    impl_->open.store(false);
    impl_->hasMouseEvents.store(false);
    impl_->hasKeyEvents.store(false);
    impl_->hasBakedCursor.store(false);
    impl_->durationSec.store(0.0);
    impl_->baseWidth = 0;
    impl_->baseHeight = 0;
    impl_->baseWidthAtomic.store(0);
    impl_->baseHeightAtomic.store(0);
    impl_->manifestWidthAtomic.store(0);
    impl_->manifestHeightAtomic.store(0);
    impl_->mouseEvents.clear();
    impl_->keyEvents.clear();
    impl_->keyHintTrack = KeyHintTrack{};
    impl_->trackCache.Clear();
    impl_->cachedBaseTimeSec = -1.0;
    impl_->cachedBaseBgra.clear();

    if (cancelFlag && cancelFlag->load()) {
        return ErrorInfo::Make(ErrorCode::Cancelled, "预览打开已取消。");
    }

    auto mRes = ReadProjectManifest(projectDirUtf8);
    if (!mRes.Ok()) return mRes.error;

    const std::filesystem::path projDir = PathFromUtf8(projectDirUtf8);
    const ProjectTrack* screenTrack = FindProjectTrack(mRes.value, ProjectTrackType::Screen);
    const std::string screenRel = screenTrack ? screenTrack->path : std::string("tracks/screen.mp4");
    const std::filesystem::path screenPath = projDir / PathFromUtf8(screenRel);
    std::error_code ec;
    if (!std::filesystem::exists(screenPath, ec) || !std::filesystem::is_regular_file(screenPath, ec)) {
        return ErrorInfo::Make(ErrorCode::IoError, "工程缺少屏幕视频轨：" + PathToUtf8(screenPath));
    }

    impl_->projectDirUtf8 = projectDirUtf8;
    impl_->manifest = std::move(mRes.value);
    impl_->screenPath = screenPath;
    impl_->hasBakedCursor.store(screenTrack && screenTrack->cursorMode == "baked");
    impl_->durationSec.store(impl_->manifest.durationSec);
    impl_->manifestWidthAtomic.store(impl_->manifest.width);
    impl_->manifestHeightAtomic.store(impl_->manifest.height);

    // Load mouse events if track exists.
    const ProjectTrack* mouseTrack = FindProjectTrack(impl_->manifest, ProjectTrackType::MouseEvents);
    const std::filesystem::path mousePath = projDir / PathFromUtf8(
        (mouseTrack && !mouseTrack->path.empty()) ? mouseTrack->path : std::string("events/mouse.jsonl"));
    if ((!mouseTrack || mouseTrack->enabled) &&
        std::filesystem::exists(mousePath, ec) && std::filesystem::is_regular_file(mousePath, ec)) {
        auto evRes = LoadMouseEventsJsonl(PathToUtf8(mousePath), cancelFlag);
        if (evRes.Ok()) {
            impl_->mouseEvents = std::move(evRes.value);
        } else if (evRes.error.code == ErrorCode::Cancelled) {
            return evRes.error;
        }
    }

    // Load key events if track exists (default-off in v0.6; absent when disabled).
    const ProjectTrack* keyTrack = FindProjectTrack(impl_->manifest, ProjectTrackType::KeyEvents);
    const std::filesystem::path keyPath = projDir / PathFromUtf8(
        (keyTrack && !keyTrack->path.empty()) ? keyTrack->path : std::string("events/keys.jsonl"));
    if ((!keyTrack || keyTrack->enabled) &&
        std::filesystem::exists(keyPath, ec) && std::filesystem::is_regular_file(keyPath, ec)) {
        auto kevRes = LoadKeyEventsJsonl(PathToUtf8(keyPath), cancelFlag);
        if (kevRes.Ok()) {
            impl_->keyEvents = std::move(kevRes.value);
            impl_->keyHintTrack.Build(impl_->keyEvents);
        } else if (kevRes.error.code == ErrorCode::Cancelled) {
            return kevRes.error;
        }
    }

    impl_->hasMouseEvents.store(!impl_->mouseEvents.empty());
    impl_->hasKeyEvents.store(!impl_->keyHintTrack.IsEmpty());
    impl_->open.store(true);
    return ErrorInfo::Success();
}

void ProjectPreviewSession::Close() {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    impl_->open.store(false);
    impl_->hasMouseEvents.store(false);
    impl_->hasKeyEvents.store(false);
    impl_->hasBakedCursor.store(false);
    impl_->durationSec.store(0.0);
    impl_->baseWidth = 0;
    impl_->baseHeight = 0;
    impl_->baseWidthAtomic.store(0);
    impl_->baseHeightAtomic.store(0);
    impl_->manifestWidthAtomic.store(0);
    impl_->manifestHeightAtomic.store(0);
    impl_->mouseEvents.clear();
    impl_->keyEvents.clear();
    impl_->trackCache.Clear();
    impl_->cachedBaseBgra.clear();
    impl_->cachedBaseTimeSec = -1.0;
}

bool ProjectPreviewSession::IsOpen() const noexcept { return impl_->open.load(); }
bool ProjectPreviewSession::HasMouseEvents() const noexcept { return impl_->hasMouseEvents.load(); }
bool ProjectPreviewSession::HasKeyEvents() const noexcept { return impl_->hasKeyEvents.load(); }
bool ProjectPreviewSession::HasBakedCursorTrack() const noexcept { return impl_->hasBakedCursor.load(); }
double ProjectPreviewSession::DurationSec() const noexcept { return impl_->durationSec.load(); }
uint32_t ProjectPreviewSession::Width() const noexcept {
    const uint32_t bw = impl_->baseWidthAtomic.load();
    return bw > 0 ? bw : impl_->manifestWidthAtomic.load();
}
uint32_t ProjectPreviewSession::Height() const noexcept {
    const uint32_t bh = impl_->baseHeightAtomic.load();
    return bh > 0 ? bh : impl_->manifestHeightAtomic.load();
}

ProjectPreviewFrameResult ProjectPreviewSession::RenderFrame(
    double timeSec,
    const CompositorSettings& rawSettings,
    const std::atomic<bool>* cancelFlag)
{
    std::lock_guard<std::mutex> lk(impl_->mutex);
    ProjectPreviewFrameResult res{};
    if (!impl_->open.load()) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidState, "预览会话尚未打开。");
        return res;
    }
    if (cancelFlag && cancelFlag->load()) {
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "预览渲染已取消。");
        return res;
    }

    const double clampedTime = std::max(0.0, timeSec);
    res.timestampSec = clampedTime;

    // Re-decode base frame only when timestamp changes significantly.
    if (impl_->cachedBaseBgra.empty() || std::abs(impl_->cachedBaseTimeSec - clampedTime) > 0.012) {
        ScopedComInit com;
        ScopedMfInit mf;
        ErrorInfo mfErr = mf.Init();
        if (!mfErr.Ok()) {
            res.error = mfErr;
            return res;
        }
        ErrorInfo decErr = DecodeVideoFrameBgraAt(
            impl_->screenPath, clampedTime, impl_->baseWidth, impl_->baseHeight, impl_->cachedBaseBgra, cancelFlag);
        if (!decErr.Ok()) {
            res.cancelled = (decErr.code == ErrorCode::Cancelled);
            res.error = decErr;
            return res;
        }
        impl_->baseWidthAtomic.store(impl_->baseWidth);
        impl_->baseHeightAtomic.store(impl_->baseHeight);
        impl_->cachedBaseTimeSec = clampedTime;
    }

    const bool hasCaptureMeta = ScreenTrackHasCaptureMetadata(impl_->manifest);
    res.legacyCaptureMetadataMissing = !hasCaptureMeta;

    CompositorSettings effective = SanitizeCompositorSettings(rawSettings);
    if (impl_->hasBakedCursor.load() && !effective.forceCursorOnBakedTrack && effective.cursorEnabled && !impl_->mouseEvents.empty()) {
        res.warnings.push_back("源屏幕轨已包含原始硬件光标（cursorMode=baked），预览已默认跳过后期矢量光标以避免重影。");
        effective.cursorEnabled = false;
    }
    if (!hasCaptureMeta && !impl_->mouseEvents.empty() &&
        (effective.cursorEnabled || effective.clickEffect != ClickEffectStyle::None)) {
        res.warnings.push_back("旧版工程缺少采集区域元数据，已手动启用后期光标/点击，若源素材为区域或非主屏录制可能存在坐标偏移。");
    }

    const bool cursorOverlayWanted =
        !impl_->mouseEvents.empty() &&
        effective.cursorEnabled &&
        effective.cursorShape != CursorShapeOverride::Hidden;
    const bool clickOverlayWanted =
        !impl_->mouseEvents.empty() &&
        effective.clickEffect != ClickEffectStyle::None &&
        effective.clickOpacity > 1e-3f;
    const bool keyHintOverlayWanted =
        !impl_->keyHintTrack.IsEmpty() &&
        effective.keyHintsVisible &&
        effective.keyHintOpacity > 1e-3f;

    CompositorFrameState frameState{};
    if (cursorOverlayWanted || clickOverlayWanted) {
        const ProjectTrack* screenTrack = FindProjectTrack(impl_->manifest, ProjectTrackType::Screen);
        CursorCoordinateMapper mapper{};
        mapper.captureOriginX = (screenTrack && hasCaptureMeta) ? screenTrack->captureOriginX : 0;
        mapper.captureOriginY = (screenTrack && hasCaptureMeta) ? screenTrack->captureOriginY : 0;
        if (screenTrack && screenTrack->captureWidth > 0 && screenTrack->captureHeight > 0) {
            mapper.captureWidth = screenTrack->captureWidth;
            mapper.captureHeight = screenTrack->captureHeight;
        } else if (screenTrack && screenTrack->width > 0 && screenTrack->height > 0) {
            // Conservative fallback when legacy project is manually enabled without capture metadata.
            mapper.captureWidth = screenTrack->width;
            mapper.captureHeight = screenTrack->height;
        } else {
            mapper.captureWidth = impl_->baseWidth;
            mapper.captureHeight = impl_->baseHeight;
        }
        mapper.outputWidth = impl_->baseWidth;
        mapper.outputHeight = impl_->baseHeight;

        std::ostringstream keyOss;
        keyOss << impl_->projectDirUtf8 << "|" << ToString(effective.smoothPreset)
               << "|" << impl_->baseWidth << "x" << impl_->baseHeight
               << "|" << mapper.captureOriginX << "," << mapper.captureOriginY
               << "|" << mapper.captureWidth << "x" << mapper.captureHeight
               << "|" << impl_->mouseEvents.size();

        ErrorInfo trackErr{};
        auto track = impl_->trackCache.GetOrBuild(
            keyOss.str(),
            impl_->mouseEvents,
            mapper,
            effective.smoothPreset,
            impl_->manifest.durationSec,
            cancelFlag,
            &trackErr);
        if (!trackErr.Ok()) {
            res.cancelled = (trackErr.code == ErrorCode::Cancelled);
            res.error = trackErr;
            return res;
        }
        if (track) {
            frameState.cursor = track->Evaluate(clampedTime, effective);
        }
    }

    if (keyHintOverlayWanted) {
        frameState.keyHints = impl_->keyHintTrack.Evaluate(clampedTime, effective);
    }

    ErrorInfo compErr = impl_->compositor.CompositeBgraFrame(
        impl_->cachedBaseBgra.data(),
        impl_->cachedBaseBgra.size(),
        impl_->baseWidth,
        impl_->baseHeight,
        frameState,
        effective,
        res.bgraPixels);
    if (!compErr.Ok()) {
        res.error = compErr;
        return res;
    }

    res.success = true;
    res.width = impl_->baseWidth;
    res.height = impl_->baseHeight;
    res.usedHardwareGpu = impl_->compositor.IsHardwareAccelerated();
    res.compositorApplied =
        frameState.cursor.visible ||
        !frameState.cursor.activeClicks.empty() ||
        !frameState.keyHints.empty();
    return res;
}

ProjectPreviewFrameResult RenderProjectPreviewFrame(
    const std::string& projectDirUtf8,
    double timeSec,
    const CompositorSettings* settingsOverride,
    const std::atomic<bool>* cancelFlag)
{
    ProjectPreviewFrameResult res{};
    auto mRes = ReadProjectManifest(projectDirUtf8);
    if (!mRes.Ok()) {
        res.error = mRes.error;
        return res;
    }
    const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(mRes.value, settingsOverride);
    ProjectPreviewSession session;
    ErrorInfo openErr = session.Open(projectDirUtf8, cancelFlag);
    if (!openErr.Ok()) {
        res.cancelled = (openErr.code == ErrorCode::Cancelled);
        res.error = openErr;
        return res;
    }
    res = session.RenderFrame(timeSec, resolved.settings, cancelFlag);
    res.legacyCaptureMetadataMissing = resolved.legacyCaptureMetadataMissing;
    if (!resolved.notice.empty()) {
        bool alreadyHas = false;
        for (const auto& w : res.warnings) {
            if (w == resolved.notice) {
                alreadyHas = true;
                break;
            }
        }
        if (!alreadyHas) {
            res.warnings.push_back(resolved.notice);
        }
    }
    return res;
}

} // namespace mortalsc
