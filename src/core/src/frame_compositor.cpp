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

#include "nv12_normalize.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <thread>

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

// Preview-only variant of ConvertNv12ToBgraBt709 processing 2x2 pixel blocks so
// each chroma pair is loaded and expanded once instead of four times. The
// per-pixel integer math is identical, so the output is bit-identical to the
// export conversion (asserted by the unit tests); only memory traffic differs.
void ConvertNv12ToBgraBt709Paired(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outBgra)
{
    const size_t yBytes = static_cast<size_t>(width) * height;
    const uint8_t* yPlane = nv12;
    const uint8_t* uvPlane = nv12 + yBytes;
    outBgra.resize(yBytes * 4u);
    uint8_t* dst = outBgra.data();

    for (uint32_t y = 0; y < height; y += 2) {
        const bool lastRow = (y + 1u >= height);
        const uint8_t* yRow0 = yPlane + static_cast<size_t>(y) * width;
        const uint8_t* yRow1 = lastRow ? yRow0 : yRow0 + width;
        const uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2) * width;
        uint8_t* dstRow0 = dst + static_cast<size_t>(y) * width * 4u;
        uint8_t* dstRow1 = lastRow ? dstRow0 : dstRow0 + static_cast<size_t>(width) * 4u;
        uint32_t x = 0;
        for (; x + 1u < width; x += 2) {
            const int U = static_cast<int>(uvRow[x]) - 128;
            const int V = static_cast<int>(uvRow[x + 1u]) - 128;
            const int rv = 459 * V;
            const int gu = -55 * U - 136 * V;
            const int bu = 541 * U;
            for (uint32_t k = 0; k < 4u; ++k) {
                const uint8_t* ySrc = (k < 2u) ? yRow0 : yRow1;
                uint8_t* d = ((k < 2u) ? dstRow0 : dstRow1) + (x + (k & 1u)) * 4u;
                const int c = (static_cast<int>(ySrc[x + (k & 1u)]) - 16) * 298;
                d[0] = ClampByte((c + bu + 128) >> 8);
                d[1] = ClampByte((c + gu + 128) >> 8);
                d[2] = ClampByte((c + rv + 128) >> 8);
                d[3] = 255;
            }
        }
        if (x < width) {
            // Odd trailing column: scalar path for the last pixel of both rows.
            for (uint32_t k = 0; k < 2u; ++k) {
                const uint8_t* ySrc = (k == 0u) ? yRow0 : yRow1;
                uint8_t* d = ((k == 0u) ? dstRow0 : dstRow1) + x * 4u;
                const int Y = static_cast<int>(ySrc[x]) - 16;
                const int U = static_cast<int>(uvRow[x & ~1u]) - 128;
                const int V = static_cast<int>(uvRow[(x & ~1u) + 1u]) - 128;
                const int c = Y * 298;
                d[0] = ClampByte((c + 541 * U + 128) >> 8);
                d[1] = ClampByte((c - 55 * U - 136 * V + 128) >> 8);
                d[2] = ClampByte((c + 459 * V + 128) >> 8);
                d[3] = 255;
            }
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

D2D1_COLOR_F ParseSubtitleHexColor(const std::string& hex, float alphaScale, D2D1_COLOR_F fallback) noexcept {
    if (hex.size() != 7 && hex.size() != 9) return fallback;
    if (hex[0] != '#') return fallback;
    auto hexByte = [](char hi, char lo) -> int {
        auto d = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int a = d(hi), b = d(lo);
        return (a < 0 || b < 0) ? -1 : ((a << 4) | b);
    };
    const int r = hexByte(hex[1], hex[2]);
    const int g = hexByte(hex[3], hex[4]);
    const int b = hexByte(hex[5], hex[6]);
    const int a = (hex.size() == 9) ? hexByte(hex[7], hex[8]) : 255;
    if (r < 0 || g < 0 || b < 0 || a < 0) return fallback;
    return D2D1::ColorF(
        static_cast<float>(r) / 255.0f,
        static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f,
        std::clamp((static_cast<float>(a) / 255.0f) * alphaScale, 0.0f, 1.0f));
}

void DrawSubtitleOverlay(
    ID2D1DeviceContext* dc,
    IDWriteFactory* dwrite,
    uint32_t canvasW,
    uint32_t canvasH,
    const EvaluatedSubtitleFrame& sub)
{
    if (!dc || !dwrite || !sub.visible) return;
    if (canvasW < 4 || canvasH < 4) return;
    if (sub.primaryText.empty() && sub.secondaryText.empty()) return;
    const float alpha = static_cast<float>(std::clamp(sub.opacity, 0.0, 1.0));
    if (alpha <= 1e-3f) return;

    const float cW = static_cast<float>(canvasW);
    const float cH = static_cast<float>(canvasH);
    const float maxBoxW = std::max(2.0f, cW - std::min(16.0f, cW * 0.10f));
    const float maxBoxH = std::max(2.0f, cH - std::min(12.0f, cH * 0.10f));
    const float scaleH = std::max(0.15f, cH / 1080.0f);
    const float fontScale = static_cast<float>(std::clamp(sub.style.fontSizeScale, 0.5, 2.5));
    float primaryPx = std::clamp(42.0f * scaleH * fontScale, 6.0f, 220.0f);
    float secondaryPx = std::clamp(30.0f * scaleH * fontScale, 5.0f, 160.0f);
    const float maxTextW = std::max(2.0f, std::min(maxBoxW - 4.0f, cW * 0.84f));

    const std::wstring fontFamW = Utf8ToWide(sub.style.fontFamily.empty() ? std::string("Microsoft YaHei UI") : sub.style.fontFamily);
    const DWRITE_FONT_WEIGHT pWeight = sub.style.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_SEMI_BOLD;
    const DWRITE_FONT_WEIGHT sWeight = sub.style.bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;

    auto makeFormat = [&](float px, DWRITE_FONT_WEIGHT weight) -> ComPtr<IDWriteTextFormat> {
        ComPtr<IDWriteTextFormat> fmt;
        HRESULT hr = dwrite->CreateTextFormat(
            fontFamW.c_str(), nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px, L"zh-CN", &fmt);
        if (FAILED(hr) || !fmt) {
            hr = dwrite->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px, L"zh-CN", &fmt);
        }
        if (FAILED(hr) || !fmt) {
            dwrite->CreateTextFormat(
                L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px, L"en-US", &fmt);
        }
        if (fmt) {
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        }
        return fmt;
    };

    ComPtr<IDWriteTextLayout> primaryLayout;
    ComPtr<IDWriteTextLayout> secondaryLayout;
    float pW = 0.0f, pH = 0.0f;
    float sW = 0.0f, sH = 0.0f;

    auto buildLayouts = [&](float pPx, float sPx) {
        primaryLayout.Reset();
        secondaryLayout.Reset();
        pW = pH = sW = sH = 0.0f;
        const float maxLayoutH = std::max(2.0f, maxBoxH);
        if (!sub.primaryText.empty()) {
            auto pFmt = makeFormat(pPx, pWeight);
            if (pFmt) {
                const std::wstring w = Utf8ToWide(sub.primaryText);
                if (SUCCEEDED(dwrite->CreateTextLayout(w.c_str(), static_cast<UINT32>(w.size()), pFmt.Get(), maxTextW, maxLayoutH, &primaryLayout)) && primaryLayout) {
                    DWRITE_TEXT_METRICS m{};
                    primaryLayout->GetMetrics(&m);
                    pW = std::min(maxTextW, m.widthIncludingTrailingWhitespace);
                    pH = m.height;
                }
            }
        }
        if (!sub.secondaryText.empty()) {
            auto sFmt = makeFormat(sPx, sWeight);
            if (sFmt) {
                const std::wstring w = Utf8ToWide(sub.secondaryText);
                if (SUCCEEDED(dwrite->CreateTextLayout(w.c_str(), static_cast<UINT32>(w.size()), sFmt.Get(), maxTextW, maxLayoutH, &secondaryLayout)) && secondaryLayout) {
                    DWRITE_TEXT_METRICS m{};
                    secondaryLayout->GetMetrics(&m);
                    sW = std::min(maxTextW, m.widthIncludingTrailingWhitespace);
                    sH = m.height;
                }
            }
        }
    };

    buildLayouts(primaryPx, secondaryPx);
    if (!primaryLayout && !secondaryLayout) return;

    // Fit oversized text smoothly onto small canvases so boxH never exceeds maxBoxH.
    {
        const float estGap = (primaryLayout && secondaryLayout) ? (primaryPx * 0.22f) : 0.0f;
        const float estPadY = std::clamp(primaryPx * 0.34f, 2.0f, 40.0f);
        const float estBoxH = pH + estGap + sH + estPadY * 2.0f;
        if (estBoxH > maxBoxH && estBoxH > 1.0f) {
            const float shrink = std::clamp((maxBoxH / estBoxH) * 0.92f, 0.20f, 1.0f);
            primaryPx = std::max(4.0f, primaryPx * shrink);
            secondaryPx = std::max(3.5f, secondaryPx * shrink);
            buildLayouts(primaryPx, secondaryPx);
            if (!primaryLayout && !secondaryLayout) return;
        }
    }

    const float lineGap = (primaryLayout && secondaryLayout) ? (primaryPx * 0.22f) : 0.0f;
    const float contentW = std::max(1.0f, std::max(pW, sW));
    const float contentH = std::max(1.0f, pH + lineGap + sH);
    const float padX = std::min(maxBoxW * 0.20f, std::clamp(primaryPx * 0.62f, 2.0f, 64.0f));
    const float padY = std::min(maxBoxH * 0.20f, std::clamp(primaryPx * 0.34f, 2.0f, 40.0f));
    const float boxW = std::clamp(contentW + padX * 2.0f, 2.0f, maxBoxW);
    const float boxH = std::clamp(contentH + padY * 2.0f, 2.0f, maxBoxH);

    const float bottomMarginPx = cH * static_cast<float>(std::clamp(sub.style.bottomMarginRatio, 0.01, 0.45));
    const float offsetY = static_cast<float>(sub.offsetYPxAt1080) * scaleH;
    const float boxX = std::max(0.0f, (cW - boxW) * 0.5f);
    const float loY = std::min(8.0f, std::max(0.0f, (cH - boxH) * 0.5f));
    const float hiY = std::max(loY, cH - boxH - std::min(4.0f, cH * 0.05f));
    const float boxY = std::clamp(cH - bottomMarginPx - boxH + offsetY, loY, hiY);

    D2D1_MATRIX_3X2_F savedTransform{};
    dc->GetTransform(&savedTransform);
    const float popScale = static_cast<float>(std::clamp(sub.scale, 0.5, 1.5));
    if (std::abs(popScale - 1.0f) > 1e-4f) {
        const D2D1_POINT_2F center = D2D1::Point2F(boxX + boxW * 0.5f, boxY + boxH * 0.5f);
        dc->SetTransform(D2D1::Matrix3x2F::Scale(popScale, popScale, center) * savedTransform);
    }

    const float backdropAlpha = static_cast<float>(std::clamp(sub.style.backdropOpacity, 0.0, 1.0)) * alpha;
    const float cornerR = std::clamp(primaryPx * 0.30f, 6.0f, 28.0f);
    if (backdropAlpha > 1e-3f) {
        ComPtr<ID2D1SolidColorBrush> bgBrush;
        ComPtr<ID2D1SolidColorBrush> borderBrush;
        const D2D1_COLOR_F bgColor = ParseSubtitleHexColor(
            sub.style.backdropColorHex, backdropAlpha, D2D1::ColorF(0.04f, 0.05f, 0.08f, backdropAlpha));
        dc->CreateSolidColorBrush(bgColor, &bgBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * backdropAlpha), &borderBrush);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(boxX, boxY, boxX + boxW, boxY + boxH), cornerR, cornerR);
        if (bgBrush) dc->FillRoundedRectangle(rr, bgBrush.Get());
        if (borderBrush) dc->DrawRoundedRectangle(rr, borderBrush.Get(), std::max(1.0f, scaleH));
    }

    ComPtr<ID2D1SolidColorBrush> shadowBrush;
    ComPtr<ID2D1SolidColorBrush> primaryBrush;
    ComPtr<ID2D1SolidColorBrush> secondaryBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.65f * alpha), &shadowBrush);
    dc->CreateSolidColorBrush(
        ParseSubtitleHexColor(sub.style.primaryColorHex, alpha, D2D1::ColorF(1.0f, 1.0f, 1.0f, alpha)),
        &primaryBrush);
    dc->CreateSolidColorBrush(
        ParseSubtitleHexColor(sub.style.secondaryColorHex, alpha, D2D1::ColorF(0.89f, 0.91f, 0.94f, alpha)),
        &secondaryBrush);

    const float textOriginX = (static_cast<float>(canvasW) - maxTextW) * 0.5f;
    float curY = boxY + padY;
    const float shadowOff = std::max(1.2f, 2.0f * scaleH);

    if (primaryLayout && primaryBrush) {
        if (shadowBrush) {
            dc->DrawTextLayout(D2D1::Point2F(textOriginX, curY + shadowOff), primaryLayout.Get(), shadowBrush.Get());
        }
        dc->DrawTextLayout(D2D1::Point2F(textOriginX, curY), primaryLayout.Get(), primaryBrush.Get());
        curY += pH + lineGap;
    }
    if (secondaryLayout && secondaryBrush) {
        if (shadowBrush) {
            dc->DrawTextLayout(D2D1::Point2F(textOriginX, curY + shadowOff * 0.85f), secondaryLayout.Get(), shadowBrush.Get());
        }
        dc->DrawTextLayout(D2D1::Point2F(textOriginX, curY), secondaryLayout.Get(), secondaryBrush.Get());
    }

    dc->SetTransform(savedTransform);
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

// ---------------------------------------------------------------------------
// Persistent NV12 scrub decoder (interactive timeline scrubbing)
//
// Before v0.7.1 every preview frame opened a *new* MF Source Reader and asked
// for RGB32, which routes the frame through the MF Video Processor: that
// converter runs on *every* frame between the preceding keyframe and the target
// (~15 ms/frame at 2560x1600, so a 1 s scrub cost ~1 s while the GPU composite
// itself needs ~12 ms). This decoder keeps one software NV12 reader open for
// the whole preview session - the very same decoder + NV12 layout path the
// exporter uses - and colour-converts only the selected frame:
//   * forward steps : sequential ReadSample, no seek (1-2.5 ms/frame)
//   * short rewinds : served from a bounded ring of recently decoded frames
//   * large jumps   : one seek + sequential decode; intermediate frames are
//                     never converted, only the tail is kept for the ring
//   * near clip end : MF may return no sample after a seek (the dead zone is
//                     encoder dependent: ~2 frames up to ~200 ms observed);
//                     retries with an exponential back-off (1,2,4,... frames)
// Frame selection semantics are unchanged: first sample with timestamp >=
// target - 10 ms, otherwise the last sample before end-of-stream.
// ---------------------------------------------------------------------------
class Nv12ScrubDecoder {
public:
    struct Statistics {
        uint64_t readerCreates = 0;  // MF Source Reader creations (expected: 1 per Open)
        uint64_t seeks = 0;          // SetCurrentPosition calls
        uint64_t framesDecoded = 0;  // samples pulled from the decoder
        uint64_t ringHits = 0;       // requests served from the recent-frame ring
        uint64_t endBackOffs = 0;    // near-end retries (seek returned no sample)
        uint64_t seekUs = 0;         // cumulative SetCurrentPosition + first-sample latency (microseconds)
        uint64_t readUs = 0;          // cumulative ReadSample time (steady_clock, microseconds)
        uint64_t normalizeUs = 0;    // cumulative NV12 de-stride/crop time (microseconds)
    };

    struct Frame {
        const uint8_t* nv12 = nullptr;  // tightly packed; valid until the next Decode/Close
        uint32_t width = 0;
        uint32_t height = 0;
        int64_t timestampHns = 0;
    };

    Nv12ScrubDecoder() = default;
    ~Nv12ScrubDecoder() { Close(); }
    Nv12ScrubDecoder(const Nv12ScrubDecoder&) = delete;
    Nv12ScrubDecoder& operator=(const Nv12ScrubDecoder&) = delete;

    ErrorInfo Open(const std::filesystem::path& videoPath, const std::atomic<bool>* cancelFlag);
    void Close();
    bool IsOpen() const noexcept { return static_cast<bool>(reader); }
    uint32_t Width() const noexcept { return width; }
    uint32_t Height() const noexcept { return height; }
    LONGLONG FrameIntervalHns() const noexcept { return frameIntervalHns; }
    size_t RingCapacity() const noexcept { return ring.size(); }
    size_t RingCount() const noexcept { return ringCount; }
    const Statistics& Stats() const noexcept { return stats; }

    // Returns the frame selected for timeSec (first sample with ts >= timeSec - 10 ms,
    // else the last sample of the stream). The returned pointer stays valid until
    // the next Decode()/Close() call.
    ErrorInfo Decode(double timeSec, Frame& out, const std::atomic<bool>* cancelFlag);

private:
    struct RingEntry {
        std::vector<uint8_t> nv12;
        int64_t tsHns = -1;
    };
    enum class ReadResult { Found, Eos, Failed };

    static constexpr LONGLONG kHnsPerSecond = 10'000'000LL;
    static constexpr LONGLONG kSelectToleranceHns = 100'000LL;  // 10 ms (unchanged frame rule)
    // Bounded ring of recently decoded NV12 frames (lazily allocated): serves
    // short rewinds and parameter drags without touching the decoder.
    static constexpr size_t kRingBudgetBytes = 64u * 1024u * 1024u;
    static constexpr size_t kRingMinFrames = 4;
    static constexpr size_t kRingMaxFrames = 64;
    static constexpr int kMaxEndBackOffSteps = 12;      // exponential: 1,2,4,...,2048 frames
    static constexpr int kMaxSequentialFrames = 8192;
    // Forward steps up to this distance are served by sequential reads (cheaper
    // than a seek + keyframe re-decode); larger forward jumps seek instead.
    static constexpr LONGLONG kMaxSequentialForwardHns = kHnsPerSecond;

    ComPtr<IMFSourceReader> reader;
    uint32_t width = 0;   // normalized output size (even-aligned visible size)
    uint32_t height = 0;
    uint32_t codedW = 0;
    uint32_t codedH = 0;
    LONG stride = 0;
    uint32_t cropX = 0;
    uint32_t cropY = 0;
    uint32_t visW = 0;
    uint32_t visH = 0;
    LONGLONG frameIntervalHns = kHnsPerSecond / 30;  // nominal cadence (near-end back-off step only)
    bool readerAtEos = false;
    bool readerNeedsSeek = true;
    bool firstSampleAfterSeek = false;
    bool mfStarted = false;
    bool comInited = false;
    std::thread::id comThread{};

    std::vector<RingEntry> ring;  // circular buffer of contiguous recent frames
    size_t ringHead = 0;          // index of the oldest entry
    size_t ringCount = 0;
    Statistics stats{};

    using Clock = std::chrono::steady_clock;
    static uint64_t ElapsedUs(Clock::time_point from, Clock::time_point to) {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(to - from).count());
    }

    RingEntry& RingAt(size_t i) { return ring[(ringHead + i) % ring.size()]; }
    const RingEntry& RingAt(size_t i) const { return ring[(ringHead + i) % ring.size()]; }
    RingEntry& RingNewest() { return RingAt(ringCount - 1); }
    const RingEntry& RingNewest() const { return RingAt(ringCount - 1); }
    void ClearRing() {
        ringHead = 0;
        ringCount = 0;
    }

    bool InspectCurrentType();
    bool PushSample(IMFSample* sample, int64_t tsHns);
    ErrorInfo SeekTo(double sec);
    ReadResult ReadForward(LONGLONG selectFromHns, const std::atomic<bool>* cancelFlag, ErrorInfo& err);
    static Frame ToFrame(const RingEntry& e, uint32_t w, uint32_t h) {
        Frame f{};
        f.nv12 = e.nv12.data();
        f.width = w;
        f.height = h;
        f.timestampHns = e.tsHns;
        return f;
    }
};

// Returns true when the normalized frame size changed (callers must drop any
// frames decoded with the previous layout).
bool Nv12ScrubDecoder::InspectCurrentType() {
    ComPtr<IMFMediaType> cur;
    if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) || !cur) return false;
    UINT32 cw = codedW, ch = codedH, cx = cropX, cy = cropY, vw = visW, vh = visH;
    LONG st = stride;
    InspectMfVideoType(cur.Get(), cw, ch, st, cx, cy, vw, vh);
    if (cw < 2 || ch < 2 || vw < 2 || vh < 2) return false;
    UINT32 fpsNum = 0, fpsDen = 1;
    if (SUCCEEDED(MFGetAttributeRatio(cur.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) &&
        fpsNum > 0 && fpsDen > 0) {
        frameIntervalHns = static_cast<LONGLONG>(static_cast<double>(kHnsPerSecond) * fpsDen / fpsNum);
    }
    codedW = cw;
    codedH = ch;
    stride = st;
    cropX = cx;
    cropY = cy;
    visW = vw;
    visH = vh;
    const uint32_t nw = vw & ~1u;
    const uint32_t nh = vh & ~1u;
    if (nw == width && nh == height) return false;
    width = nw;
    height = nh;
    for (auto& e : ring) e.nv12.clear();
    ClearRing();
    return true;
}

// De-strides / crops one decoded sample into the newest ring slot (same layout
// rules as the export path). On failure the ring state is left untouched.
bool Nv12ScrubDecoder::PushSample(IMFSample* sample, int64_t tsHns) {
    if (!sample || ring.empty() || width < 2 || height < 2) return false;
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return false;
    BYTE* data = nullptr;
    DWORD len = 0;
    if (FAILED(buf->Lock(&data, nullptr, &len)) || !data) return false;
    const size_t total = static_cast<size_t>(width) * height * 3u / 2u;
    RingEntry& slot = (ringCount < ring.size()) ? RingAt(ringCount) : RingAt(0);
    if (slot.nv12.size() != total) slot.nv12.resize(total);
    const Clock::time_point tNorm = Clock::now();
    const bool ok = NormalizeNv12Buffer(
        data, static_cast<size_t>(len), width, height, codedW, codedH, stride, cropX, cropY,
        slot.nv12.data(), total);
    stats.normalizeUs += ElapsedUs(tNorm, Clock::now());
    buf->Unlock();
    if (!ok) return false;
    slot.tsHns = tsHns;
    if (ringCount < ring.size()) {
        ++ringCount;
    } else {
        ringHead = (ringHead + 1) % ring.size();
    }
    return true;
}

ErrorInfo Nv12ScrubDecoder::SeekTo(double sec) {
    PROPVARIANT pos;
    PropVariantInit(&pos);
    pos.vt = VT_I8;
    pos.hVal.QuadPart = static_cast<LONGLONG>(std::max(0.0, sec) * 1e7);
    const Clock::time_point tSeek = Clock::now();
    const HRESULT hr = reader->SetCurrentPosition(GUID_NULL, pos);
    stats.seekUs += ElapsedUs(tSeek, Clock::now());
    PropVariantClear(&pos);
    if (FAILED(hr)) {
        readerNeedsSeek = true;
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "视频定位失败：" + FormatHResult(hr), hr);
    }
    ++stats.seeks;
    readerAtEos = false;
    readerNeedsSeek = false;
    firstSampleAfterSeek = true;
    return ErrorInfo::Success();
}

// Sequentially pulls samples from the reader until the selection rule is met.
// The trailing `ring capacity` decoded samples are remembered (by reference,
// no copies) and normalized into the ring once the target is reached, so a
// long seek never copies frames the ring would evict and no timing heuristic
// is needed to decide what to keep. When this returns Found or Eos the newest
// ring entry is always the frame to hand out.
Nv12ScrubDecoder::ReadResult Nv12ScrubDecoder::ReadForward(
    LONGLONG selectFromHns,
    const std::atomic<bool>* cancelFlag,
    ErrorInfo& err)
{
    std::vector<ComPtr<IMFSample>> recent;
    std::vector<int64_t> recentTs;
    const size_t cap = ring.size();
    recent.reserve(cap);
    recentTs.reserve(cap);
    bool reached = false;
    bool eos = false;
    for (int guard = 0; guard < kMaxSequentialFrames && !reached && !eos; ++guard) {
        if (cancelFlag && cancelFlag->load()) {
            err = ErrorInfo::Make(ErrorCode::Cancelled, "预览解码已取消。");
            return ReadResult::Failed;
        }
        DWORD streamIdx = 0;
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        const Clock::time_point tRead = Clock::now();
        const HRESULT hr = reader->ReadSample(
            MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &streamIdx, &flags, &ts, sample.GetAddressOf());
        {
            const uint64_t spent = ElapsedUs(tRead, Clock::now());
            if (firstSampleAfterSeek) {
                stats.seekUs += spent;
                firstSampleAfterSeek = false;
            } else {
                stats.readUs += spent;
            }
        }
        if (FAILED(hr)) {
            readerNeedsSeek = true;
            err = ErrorInfo::Make(ErrorCode::MediaFoundationError, "读取视频帧失败：" + FormatHResult(hr), hr);
            return ReadResult::Failed;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            if (InspectCurrentType()) {
                // Layout changed: frames read before the change must not be normalized
                // with the new stride/crop.
                recent.clear();
                recentTs.clear();
            }
        }
        if (flags & MF_SOURCE_READERF_ERROR) {
            readerNeedsSeek = true;
            err = ErrorInfo::Make(ErrorCode::MediaFoundationError, "视频轨解码器报告错误。");
            return ReadResult::Failed;
        }
        if (sample) {
            ++stats.framesDecoded;
            if (recent.size() >= cap) {
                recent.erase(recent.begin());
                recentTs.erase(recentTs.begin());
            }
            recent.push_back(sample);
            recentTs.push_back(ts);
            if (ts >= selectFromHns) {
                reached = true;
            }
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            readerAtEos = true;
            eos = true;
        }
    }
    if (!reached && !eos) {
        readerNeedsSeek = true;
        err = ErrorInfo::Make(ErrorCode::RuntimeError, "预览解码步数超出上限。");
        return ReadResult::Failed;
    }
    // Materialize the trailing frames into the ring (forward steps only add the
    // frames newer than what the ring already holds).
    for (size_t i = 0; i < recent.size(); ++i) {
        if (ringCount > 0 && recentTs[i] <= RingNewest().tsHns) continue;
        if (!PushSample(recent[i].Get(), recentTs[i])) {
            readerNeedsSeek = true;
            err = ErrorInfo::Make(ErrorCode::RuntimeError, "解码帧缓冲大小与分辨率不匹配。");
            return ReadResult::Failed;
        }
    }
    return reached ? ReadResult::Found : ReadResult::Eos;
}

ErrorInfo Nv12ScrubDecoder::Open(const std::filesystem::path& videoPath, const std::atomic<bool>* cancelFlag) {
    Close();
    stats = Statistics{};
    if (cancelFlag && cancelFlag->load()) {
        return ErrorInfo::Make(ErrorCode::Cancelled, "预览打开已取消。");
    }
    // COM + MF are initialized on the calling thread for the lifetime of the
    // reader (Open/Decode/Close all run on the preview worker thread).
    {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        comInited = SUCCEEDED(hr);
        comThread = std::this_thread::get_id();
        if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
            // RPC_E_CHANGED_MODE: the thread already runs COM in another apartment
            // (STA UI thread in smoke mode); MF objects still work there.
            return ErrorInfo::Make(ErrorCode::RuntimeError, "COM 初始化失败：" + FormatHResult(hr), hr);
        }
    }
    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        if (comInited) CoUninitialize();
        comInited = false;
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "MFStartup failed: " + FormatHResult(hr), hr);
    }
    mfStarted = true;

    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 2);
    // Identical reader attributes to the export decode path (software NV12).
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    ComPtr<IMFSourceReader> newReader;
    hr = MFCreateSourceReaderFromURL(videoPath.wstring().c_str(), attrs.Get(), &newReader);
    if (FAILED(hr) || !newReader) {
        Close();
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "无法打开视频流：" + FormatHResult(hr), hr);
    }
    ++stats.readerCreates;

    newReader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    newReader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

    // Visible size / crop from the native type (same fallbacks as export).
    ComPtr<IMFMediaType> nativeType;
    if (SUCCEEDED(newReader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nativeType)) && nativeType) {
        MFGetAttributeSize(nativeType.Get(), MF_MT_FRAME_SIZE, &visW, &visH);
        MFVideoArea natArea{};
        UINT32 natAreaSize = 0;
        if (SUCCEEDED(nativeType->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&natArea), sizeof(natArea), &natAreaSize)) &&
            natAreaSize == sizeof(natArea) && natArea.Area.cx >= 2 && natArea.Area.cy >= 2) {
            cropX = static_cast<UINT32>(std::max<INT32>(0, natArea.OffsetX.value)) & ~1u;
            cropY = static_cast<UINT32>(std::max<INT32>(0, natArea.OffsetY.value)) & ~1u;
            visW = static_cast<UINT32>(natArea.Area.cx);
            visH = static_cast<UINT32>(natArea.Area.cy);
        }
        UINT32 fpsNum = 0, fpsDen = 1;
        if (SUCCEEDED(MFGetAttributeRatio(nativeType.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) &&
            fpsNum > 0 && fpsDen > 0) {
            frameIntervalHns = static_cast<LONGLONG>(static_cast<double>(kHnsPerSecond) * fpsDen / fpsNum);
        }
    }
    codedW = (visW >= 2) ? visW : 0;
    codedH = (visH >= 2) ? visH : 0;
    nativeType.Reset();

    ComPtr<IMFMediaType> reqType;
    MFCreateMediaType(&reqType);
    reqType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    reqType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    hr = newReader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, reqType.Get());
    if (FAILED(hr)) {
        Close();
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "无法解码为 NV12：" + FormatHResult(hr), hr);
    }

    reader = newReader;
    InspectCurrentType();
    if (width < 2 || height < 2) {
        Close();
        return ErrorInfo::Make(ErrorCode::RuntimeError, "视频分辨率无效。");
    }

    const size_t frameBytes = static_cast<size_t>(width) * height * 3u / 2u;
    size_t cap = kRingBudgetBytes / std::max<size_t>(1u, frameBytes);
    cap = std::clamp(cap, kRingMinFrames, kRingMaxFrames);
    ring.assign(cap, RingEntry{});
    ClearRing();
    readerNeedsSeek = true;
    readerAtEos = false;
    firstSampleAfterSeek = false;
    return ErrorInfo::Success();
}

void Nv12ScrubDecoder::Close() {
    reader.Reset();
    ring.clear();
    ringHead = 0;
    ringCount = 0;
    width = 0;
    height = 0;
    codedW = 0;
    codedH = 0;
    visW = 0;
    visH = 0;
    cropX = 0;
    cropY = 0;
    stride = 0;
    readerAtEos = false;
    readerNeedsSeek = true;
    firstSampleAfterSeek = false;
    if (mfStarted) {
        MFShutdown();
        mfStarted = false;
    }
    if (comInited) {
        // CoUninitialize must run on the thread that initialized COM.
        if (std::this_thread::get_id() == comThread) {
            CoUninitialize();
        }
        comInited = false;
    }
}

ErrorInfo Nv12ScrubDecoder::Decode(double timeSec, Frame& out, const std::atomic<bool>* cancelFlag) {
    out = Frame{};
    if (!reader || ring.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidState, "预览解码器尚未打开。");
    }
    if (cancelFlag && cancelFlag->load()) {
        return ErrorInfo::Make(ErrorCode::Cancelled, "预览解码已取消。");
    }
    const LONGLONG targetHns = static_cast<LONGLONG>(std::max(0.0, timeSec) * 1e7);
    const LONGLONG selectFromHns = targetHns - kSelectToleranceHns;

    // 1. Ring lookup: the ring holds a contiguous window of the newest frames.
    //    Within (or at/after) that window the selection rule can be evaluated
    //    without touching the decoder at all (parameter drags, short rewinds).
    if (ringCount > 0) {
        const int64_t oldestTs = RingAt(0).tsHns;
        const int64_t newestTs = RingNewest().tsHns;
        if (selectFromHns >= oldestTs && (selectFromHns <= newestTs || readerAtEos)) {
            ++stats.ringHits;
            for (size_t i = 0; i < ringCount; ++i) {
                if (RingAt(i).tsHns >= selectFromHns) {
                    out = ToFrame(RingAt(i), width, height);
                    return ErrorInfo::Success();
                }
            }
            // Past the end of the stream: the last frame (unchanged rule).
            out = ToFrame(RingNewest(), width, height);
            return ErrorInfo::Success();
        }
        // 2. Sequential forward read: the reader sits right behind the newest
        //    ring frame, so a forward step needs no seek at all. Only worth it
        //    for short hops: beyond kMaxSequentialForwardHns the seek path
        //    (one keyframe re-decode) is cheaper than decoding every frame.
        if (selectFromHns > newestTs && selectFromHns - newestTs <= kMaxSequentialForwardHns &&
            !readerAtEos && !readerNeedsSeek) {
            ErrorInfo fwdErr{};
            const ReadResult rr = ReadForward(selectFromHns, cancelFlag, fwdErr);
            if (rr == ReadResult::Failed) return fwdErr;
            out = ToFrame(RingNewest(), width, height);
            return ErrorInfo::Success();
        }
    }

    // 3. Seek path: first decode, rewind beyond the ring, large forward jump,
    //    or after a decoder error. Near the clip end MF may hand back no sample
    //    at all for the requested position (the "dead zone" is encoder
    //    dependent and can reach ~200 ms); retry exponentially further back
    //    (1,2,4,... frames). ReadForward still selects the frame at/after the
    //    target, so back-off costs time but never frame accuracy.
    ErrorInfo err{};
    const LONGLONG intervalHns = std::max<LONGLONG>(1, frameIntervalHns);
    for (int backOff = 0; backOff <= kMaxEndBackOffSteps; ++backOff) {
        if (cancelFlag && cancelFlag->load()) {
            return ErrorInfo::Make(ErrorCode::Cancelled, "预览解码已取消。");
        }
        const double backOffSec =
            (backOff == 0) ? 0.0 : static_cast<double>(static_cast<LONGLONG>(1) << (backOff - 1)) * intervalHns / 1e7;
        const double seekSec = std::max(0.0, timeSec - backOffSec);
        ClearRing();
        ErrorInfo seekErr = SeekTo(seekSec);
        if (!seekErr.Ok()) return seekErr;
        const ReadResult rr = ReadForward(selectFromHns, cancelFlag, err);
        if (rr == ReadResult::Failed) return err;
        if (rr == ReadResult::Found || ringCount > 0) {
            if (backOff > 0) ++stats.endBackOffs;
            out = ToFrame(RingNewest(), width, height);
            return ErrorInfo::Success();
        }
        if (seekSec <= 0.0) break;
    }
    return ErrorInfo::Make(ErrorCode::RuntimeError, "未能从视频轨解码出预览帧。");
}

} // namespace

// ---------------------------------------------------------------------------
// SharedFrameCompositor::Impl
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// v0.9 camera-motion math (CPU, double precision)
//
// Conventions: every homography maps *pixel-centre* coordinates (output pixel
// centre -> input texel centre). All matrices are row-major 3x3 acting on
// column vectors (x, y, 1). The GPU warp uploads the inverse of the forward
// pose, so the composition below is described in drawing order while the
// shader performs the per-output-pixel lookup.
// ---------------------------------------------------------------------------

namespace {

struct Mat3 {
    double m[9];
};

Mat3 Mat3Identity() noexcept {
    return Mat3{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};
}

Mat3 Mat3Mul(const Mat3& a, const Mat3& b) noexcept {
    Mat3 r{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            r.m[i * 3 + j] = a.m[i * 3] * b.m[j] + a.m[i * 3 + 1] * b.m[3 + j] + a.m[i * 3 + 2] * b.m[6 + j];
        }
    }
    return r;
}

Mat3 Mat3Translate(double tx, double ty) noexcept {
    return Mat3{1.0, 0.0, tx, 0.0, 1.0, ty, 0.0, 0.0, 1.0};
}

Mat3 Mat3Scale(double s) noexcept {
    return Mat3{s, 0.0, 0.0, 0.0, s, 0.0, 0.0, 0.0, 1.0};
}

bool Mat3Invert(const Mat3& a, Mat3& out) noexcept {
    const double det = a.m[0] * (a.m[4] * a.m[8] - a.m[5] * a.m[7])
                     - a.m[1] * (a.m[3] * a.m[8] - a.m[5] * a.m[6])
                     + a.m[2] * (a.m[3] * a.m[7] - a.m[4] * a.m[6]);
    if (!std::isfinite(det) || std::fabs(det) < 1e-15) return false;
    const double inv = 1.0 / det;
    out.m[0] = (a.m[4] * a.m[8] - a.m[5] * a.m[7]) * inv;
    out.m[1] = (a.m[2] * a.m[7] - a.m[1] * a.m[8]) * inv;
    out.m[2] = (a.m[1] * a.m[5] - a.m[2] * a.m[4]) * inv;
    out.m[3] = (a.m[5] * a.m[6] - a.m[3] * a.m[8]) * inv;
    out.m[4] = (a.m[0] * a.m[8] - a.m[2] * a.m[6]) * inv;
    out.m[5] = (a.m[2] * a.m[3] - a.m[0] * a.m[5]) * inv;
    out.m[6] = (a.m[3] * a.m[7] - a.m[4] * a.m[6]) * inv;
    out.m[7] = (a.m[1] * a.m[6] - a.m[0] * a.m[7]) * inv;
    out.m[8] = (a.m[0] * a.m[4] - a.m[1] * a.m[3]) * inv;
    return true;
}

bool Mat3Apply(const Mat3& a, double x, double y, double& outX, double& outY) noexcept {
    const double w = a.m[6] * x + a.m[7] * y + a.m[8];
    if (!std::isfinite(w) || std::fabs(w) < 1e-12) return false;
    const double iw = 1.0 / w;
    outX = (a.m[0] * x + a.m[1] * y + a.m[2]) * iw;
    outY = (a.m[3] * x + a.m[4] * y + a.m[5]) * iw;
    return std::isfinite(outX) && std::isfinite(outY);
}

Mat3 ToMat3(const MotionHomography& h) noexcept {
    Mat3 a{};
    for (int i = 0; i < 9; ++i) a.m[i] = h.m[i];
    return a;
}

MotionHomography ToMotionHomography(const Mat3& a) noexcept {
    MotionHomography h{};
    for (int i = 0; i < 9; ++i) h.m[i] = a.m[i];
    return h;
}

constexpr double kDegToRad = 3.14159265358979323846 / 180.0;

// R = Rz(-roll) * Rx(-pitch) * Ry(yaw) in a y-up right-handed frame with the
// camera on +z: positive pitch tilts the top edge away, positive yaw the right
// edge, positive roll turns the picture clockwise.
Mat3 RotationMatrix(double pitchDeg, double yawDeg, double rollDeg) noexcept {
    const double p = -pitchDeg * kDegToRad;
    const double y = yawDeg * kDegToRad;
    const double r = -rollDeg * kDegToRad;
    const double cp = std::cos(p), sp = std::sin(p);
    const double cy = std::cos(y), sy = std::sin(y);
    const double cr = std::cos(r), sr = std::sin(r);
    const Mat3 rx{1.0, 0.0, 0.0, 0.0, cp, -sp, 0.0, sp, cp};
    const Mat3 ry{cy, 0.0, sy, 0.0, 1.0, 0.0, -sy, 0.0, cy};
    const Mat3 rz{cr, -sr, 0.0, sr, cr, 0.0, 0.0, 0.0, 1.0};
    return Mat3Mul(rz, Mat3Mul(rx, ry));
}

// Perspective pose of the z = 0 plane about the origin, expressed in canvas
// (y-down) pixel coordinates: the linear part is the y-conjugated rotation
// and the projective row encodes the distance from a camera at focal length
// 1.6 * canvasWidth / perspective. Identity for zero angles; affine when the
// perspective strength is zero.
Mat3 PoseHomography(const Mat3& R, double perspective, uint32_t canvasWidth) noexcept {
    Mat3 h = Mat3Identity();
    h.m[0] = R.m[0];
    h.m[1] = -R.m[1];
    h.m[3] = -R.m[3];
    h.m[4] = R.m[4];
    if (perspective > 1e-9 && canvasWidth > 0) {
        const double f = 1.6 * static_cast<double>(canvasWidth) / perspective;
        h.m[6] = -R.m[6] / f;
        h.m[7] = R.m[7] / f;
    }
    return h;
}

bool IsNeutralPose(double pitchDeg, double yawDeg, double rollDeg, double perspective) noexcept {
    return std::fabs(pitchDeg) < 1e-9 && std::fabs(yawDeg) < 1e-9 && std::fabs(rollDeg) < 1e-9
        && perspective < 1e-9;
}

// True when the quad transformed by `forward` still contains the four canvas
// corners (i.e. the warped picture exposes no uncovered canvas).
bool QuadCoversCanvas(const Mat3& forward, double w, double h) noexcept {
    Mat3 inv{};
    if (!Mat3Invert(forward, inv)) return false;
    const double tol = 1e-6;
    const double corners[4][2] = {{0.0, 0.0}, {w, 0.0}, {0.0, h}, {w, h}};
    for (const auto& c : corners) {
        double px = 0.0;
        double py = 0.0;
        if (!Mat3Apply(inv, c[0], c[1], px, py)) return false;
        if (px < -tol || px > w + tol || py < -tol || py > h + tol) return false;
    }
    return true;
}

// Screen quad pose about the canvas centre (cx, cy): T(C) * S(scale) * core * T(-C).
Mat3 CenteredPose(const Mat3& core, double scale, double cx, double cy) noexcept {
    return Mat3Mul(
        Mat3Translate(cx, cy),
        Mat3Mul(Mat3Scale(scale), Mat3Mul(core, Mat3Translate(-cx, -cy))));
}

// Smallest uniform coverage scale in [1, 64] so the posed quad covers the
// whole canvas (bisection; 1 when the pose already covers it).
Mat3 PoseWithOverscan(
    const Mat3& core,
    double cx,
    double cy,
    double w,
    double h,
    double& outOverscan) noexcept {
    outOverscan = 1.0;
    const Mat3 centered = CenteredPose(core, 1.0, cx, cy);
    if (QuadCoversCanvas(centered, w, h)) return centered;
    double lo = 1.0;
    double hi = 64.0;
    for (int i = 0; i < 40; ++i) {
        const double mid = 0.5 * (lo + hi);
        if (QuadCoversCanvas(CenteredPose(core, mid, cx, cy), w, h)) {
            hi = mid;
        } else {
            lo = mid;
        }
    }
    outOverscan = hi;
    return CenteredPose(core, hi, cx, cy);
}

// Forward pose of the screen quad for one view state (drawing order):
// zoom viewport -> 3D pose (with optional overscan) -> opening pose (no overscan).
Mat3 BuildScreenPose(
    const MotionHomographyInput& input,
    double* outOverscan,
    bool apply3dOverscan = true) noexcept {
    const double w = static_cast<double>(input.canvasWidth);
    const double h = static_cast<double>(input.canvasHeight);
    const double cx = w * 0.5;
    const double cy = h * 0.5;

    // Zoom: the viewport (letterbox aspect) is scaled uniformly about its
    // centre and centred on the canvas, so it never stretches the picture.
    double vw = input.viewport.width;
    double vh = input.viewport.height;
    double vcx = input.viewport.x + vw * 0.5;
    double vcy = input.viewport.y + vh * 0.5;
    if (!(vw > 0.0) || !(vh > 0.0) || !std::isfinite(vw) || !std::isfinite(vh)) {
        vw = w;
        vh = h;
        vcx = cx;
        vcy = cy;
    }
    if (!std::isfinite(vcx) || !std::isfinite(vcy)) {
        vcx = cx;
        vcy = cy;
    }
    const double fit = std::min(w / vw, h / vh);
    Mat3 pose = Mat3Mul(
        Mat3Translate(cx, cy),
        Mat3Mul(Mat3Scale(fit), Mat3Translate(-vcx, -vcy)));

    if (!IsNeutralPose(input.pitchDeg, input.yawDeg, input.rollDeg, input.perspective)) {
        const Mat3 R = RotationMatrix(input.pitchDeg, input.yawDeg, input.rollDeg);
        const Mat3 core = PoseHomography(R, input.perspective, input.canvasWidth);
        double overscan = 1.0;
        const Mat3 posed = apply3dOverscan
            ? PoseWithOverscan(core, cx, cy, w, h, overscan)
            : CenteredPose(core, 1.0, cx, cy);
        if (outOverscan) *outOverscan = overscan;
        pose = Mat3Mul(posed, pose);
    } else if (outOverscan) {
        *outOverscan = 1.0;
    }

    const bool openingActive =
        std::fabs(input.screenScale - 1.0) > 1e-9
        || std::fabs(input.screenOffsetX) > 1e-9
        || std::fabs(input.screenOffsetY) > 1e-9
        || !IsNeutralPose(input.screenPitchDeg, input.screenYawDeg, input.screenRollDeg, input.screenPerspective);
    if (openingActive) {
        Mat3 open = Mat3Mul(
            Mat3Translate(input.screenOffsetX * w, input.screenOffsetY * h),
            Mat3Translate(cx, cy));
        open = Mat3Mul(open, Mat3Scale(std::max(1e-6, input.screenScale)));
        if (!IsNeutralPose(input.screenPitchDeg, input.screenYawDeg, input.screenRollDeg, input.screenPerspective)) {
            const Mat3 R = RotationMatrix(input.screenPitchDeg, input.screenYawDeg, input.screenRollDeg);
            open = Mat3Mul(open, PoseHomography(R, input.screenPerspective, input.canvasWidth));
        }
        open = Mat3Mul(open, Mat3Translate(-cx, -cy));
        pose = Mat3Mul(open, pose);
    }
    return pose;
}

// ---------------------------------------------------------------------------
// GPU warp: shaders are compiled at run time through d3dcompiler_47.dll so
// the core library keeps its link dependencies unchanged (no d3dcompiler.lib).
// ---------------------------------------------------------------------------

constexpr char kMotionShaderSource[] = R"HLSL(
cbuffer MotionCB : register(b0) {
    float4 gH[24];    // up to 8 inverse homographies, 3 rows each (.w of row 0 = coverage alpha)
    float4 gSize;     // (1 / inputWidth, 1 / inputHeight, supersample, subframeCount)
    float4 gParams;   // (vignette strength, depth-of-field strength, max blur radius in texels, 1 = decal pass)
    float4 gCanvas;   // (canvasWidth, canvasHeight, focusX, focusY) in canvas pixels
};
Texture2D gInput : register(t0);
SamplerState gLinear : register(s0);

static const float2 kRingA[4] = { float2(1.0, 0.0), float2(0.0, 1.0), float2(-1.0, 0.0), float2(0.0, -1.0) };
static const float2 kRingB[4] = { float2(0.70710678, 0.70710678), float2(-0.70710678, 0.70710678),
                                  float2(-0.70710678, -0.70710678), float2(0.70710678, -0.70710678) };

float4 SamplePictureRgba(float2 p, float radius, float2 texel) {
    float2 uv = p * texel;
    if (radius < 0.35) {
        return gInput.SampleLevel(gLinear, uv, 0);
    }
    float4 c = gInput.SampleLevel(gLinear, uv, 0) * 0.2;
    [unroll]
    for (int i = 0; i < 4; ++i) {
        c += gInput.SampleLevel(gLinear, (p + kRingA[i] * radius) * texel, 0) * 0.1;
        c += gInput.SampleLevel(gLinear, (p + kRingB[i] * radius * 0.70710678) * texel, 0) * 0.1;
    }
    return c;
}

float3 SamplePicture(float2 p, float radius, float2 texel) {
    return SamplePictureRgba(p, radius, texel).rgb;
}

struct VsOut {
    float4 pos : SV_Position;
};

VsOut FullscreenVs(uint id : SV_VertexID) {
    VsOut o;
    float2 uv = float2(((id << 1) & 2), (id & 2));
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}

float4 WarpPs(VsOut input) : SV_Target {
    float ss = gSize.z;
    float2 canvas = input.pos.xy / ss;    // canvas pixel centres
    float2 texel = gSize.xy;
    float2 pictureSize = 1.0 / texel;
    float n = max(1.0, gSize.w);
    float dof = gParams.y;
    float radius = 0.0;
    if (dof > 0.0) {
        float2 d = (canvas - gCanvas.zw) / (0.5 * gCanvas.xy * 1.41421356);
        float dn = saturate(length(d));
        radius = dof * gParams.z * dn * dn;
    }
    bool premulSource = (gParams.w > 1.5);
    float3 acc = float3(0.0, 0.0, 0.0);
    float covSum = 0.0;
    [loop]
    for (int k = 0; k < 8; ++k) {
        if ((float)k >= n) break;
        float4 r0 = gH[k * 3];
        float4 r1 = gH[k * 3 + 1];
        float4 r2 = gH[k * 3 + 2];
        float3 q = float3(canvas, 1.0);
        float w = dot(r2.xyz, q);
        if (w < 1e-6) continue;
        float2 p = float2(dot(r0.xyz, q), dot(r1.xyz, q)) / w;
        // Coverage: 1 inside the picture ([0, size] in texel-centre
        // coordinates), fading to 0 one texel outside either border.
        float edge = min(min(p.x + 0.5, pictureSize.x + 0.5 - p.x),
                         min(p.y + 0.5, pictureSize.y + 0.5 - p.y));
        float cov = saturate(edge + 0.5) * r0.w;
        if (cov <= 0.0) continue;
        if (premulSource) {
            float4 s = SamplePictureRgba(p, radius, texel);
            acc += s.rgb * cov;
            covSum += s.a * cov;
        } else {
            acc += SamplePicture(p, radius, texel) * cov;
            covSum += cov;
        }
    }
    acc *= 1.0 / n;
    float2 nd = (canvas - 0.5 * gCanvas.xy) / (0.5 * gCanvas.xy * 1.41421356);
    float vignette = 1.0 - gParams.x * smoothstep(0.35, 1.0, length(nd));
    // gParams.w = 0: opaque screen pass; 1: decal pass; 2: premultiplied RGBA card+mockup pass.
    float outAlpha = (gParams.w > 0.5) ? covSum / n : 1.0;
    return float4(acc * vignette, outAlpha);
}

float4 DownsamplePs(VsOut input) : SV_Target {
    // 2x2 box filter: the four supersampled pixel centres of each canvas pixel.
    float ss = gSize.z;
    float2 base = input.pos.xy * ss;
    float2 texel = gSize.xy;
    float3 c = gInput.SampleLevel(gLinear, (base + float2(-0.5, -0.5)) * texel, 0).rgb
             + gInput.SampleLevel(gLinear, (base + float2( 0.5, -0.5)) * texel, 0).rgb
             + gInput.SampleLevel(gLinear, (base + float2(-0.5,  0.5)) * texel, 0).rgb
             + gInput.SampleLevel(gLinear, (base + float2( 0.5,  0.5)) * texel, 0).rgb;
    return float4(c * 0.25, 1.0);
}
)HLSL";

typedef HRESULT(WINAPI* D3DCompileFn)(
    LPCSTR pSrcData,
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

constexpr UINT kCompileStrictness = 0x800u;          // D3DCOMPILE_ENABLE_STRICTNESS
constexpr UINT kCompileOptimizationLevel3 = 3u << 14; // D3DCOMPILE_OPTIMIZATION_LEVEL3

// Loads d3dcompiler_47.dll lazily; the handle is kept for the process
// lifetime (the DLL is a system component, never unloaded).
D3DCompileFn LoadD3DCompile() noexcept {
    static D3DCompileFn fn = nullptr;
    static std::once_flag once;
    std::call_once(once, []() {
        HMODULE mod = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!mod) mod = LoadLibraryW(L"d3dcompiler_43.dll");
        if (mod) {
            fn = reinterpret_cast<D3DCompileFn>(
                reinterpret_cast<void*>(GetProcAddress(mod, "D3DCompile")));
        }
    });
    return fn;
}

HRESULT CompileMotionShader(
    const char* entryPoint,
    const char* target,
    ComPtr<ID3DBlob>& outCode)
{
    D3DCompileFn compile = LoadD3DCompile();
    if (!compile) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> errors;
    const SIZE_T len = sizeof(kMotionShaderSource) - 1;
    const HRESULT hr = compile(
        kMotionShaderSource,
        len,
        "motion_warp.hlsl",
        nullptr,
        nullptr,
        entryPoint,
        target,
        kCompileStrictness | kCompileOptimizationLevel3,
        0,
        &code,
        &errors);
    if (FAILED(hr) || !code) return FAILED(hr) ? hr : E_FAIL;
    outCode = code;
    return S_OK;
}

// Constant buffer layout mirrored by the shader (float4 rows).
struct MotionConstantBuffer {
    float h[24][4];   // [subframe * 3 + row]: (h0, h1, h2, alpha) for row 0
    float size[4];    // (1 / inputW, 1 / inputH, supersample, subframes)
    float params[4];  // (vignette, dof, dofMaxRadius, 0)
    float canvas[4];  // (canvasW, canvasH, focusX, focusY)
};
static_assert(sizeof(MotionConstantBuffer) == 432, "motion constant buffer layout");

// Depth-of-field disc radius (input texels) at the canvas corners for
// strength 1; the radius falls off quadratically towards the focus centre.
constexpr float kDofMaxRadiusTexels = 10.0f;

} // namespace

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

    // v0.9 motion pipeline (created lazily by EnsureMotionResources).
    ComPtr<ID3D11Texture2D> motionInputTex;      // 1x picture (+ source-aligned overlays)
    ComPtr<ID3D11Texture2D> posterTex;           // first-frame poster decal
    ComPtr<ID3D11Texture2D> motionSsTex;         // 2x supersampled warp target
    ComPtr<ID3D11ShaderResourceView> motionInputSrv;
    ComPtr<ID3D11ShaderResourceView> posterSrv;
    ComPtr<ID3D11ShaderResourceView> motionSsSrv;
    ComPtr<ID3D11RenderTargetView> motionSsRtv;
    ComPtr<ID3D11RenderTargetView> renderTargetView;
    ComPtr<ID3D11VertexShader> motionVs;
    ComPtr<ID3D11PixelShader> warpPs;
    ComPtr<ID3D11PixelShader> downsamplePs;
    ComPtr<ID3D11Buffer> motionCb;
    ComPtr<ID3D11SamplerState> motionSampler;
    ComPtr<ID3D11RasterizerState> motionRasterizer;
    ComPtr<ID3D11BlendState> blendOpaque;
    ComPtr<ID3D11BlendState> blendPremultiplied;
    ComPtr<ID2D1Bitmap1> cameraBitmap;
    uint32_t cameraW = 0;
    uint32_t cameraH = 0;
    std::vector<uint8_t> cameraScratch;
    int motionSs = 0;          // supersample factor of motionSsTex (0 = none)
    bool motionReady = false;  // shaders / states compiled
    bool hasPoster = false;

    // v0.10 scene composition resources (created lazily on demand).
    ComPtr<ID2D1Bitmap1> sceneBgBitmap;
    ComPtr<ID2D1Bitmap1> sceneSourceBitmap;
    uint32_t sceneSrcW = 0;
    uint32_t sceneSrcH = 0;
    CanvasBackgroundGpuRenderer bgGpuRenderer;
    bool bgGpuTried = false;
    CameraBeautyGpuProcessor beautyGpuProcessor;
    bool beautyGpuTried = false;
    std::vector<uint8_t> sceneBgBgra;
    std::vector<uint8_t> sceneBgBgra2;
    std::vector<uint8_t> sceneSrcBgra;
    std::vector<uint8_t> sceneBeautyBgra;

    // v0.12 visual overlay resources (created lazily on demand).
    ComPtr<ID2D1Bitmap1> scenePrivacyBitmap;      // PREMULTIPLIED blur patch upload
    uint32_t privacyW = 0;
    uint32_t privacyH = 0;
    ComPtr<ID2D1Bitmap1> sceneSpotMaskBitmap;     // A8 spotlight opacity mask
    uint32_t spotMaskW = 0;
    uint32_t spotMaskH = 0;
    ComPtr<ID2D1BitmapBrush1> sceneSpotBrush;     // wraps sceneSpotMaskBitmap
    ComPtr<ID2D1Bitmap1> sceneBackdropBitmap;     // PREMULTIPLIED frosted-glass patch upload
    uint32_t backdropW = 0;
    uint32_t backdropH = 0;
    std::vector<uint8_t> backdropRoiBgra;         // scratch: read-back ROI under a backdrop sticker
    struct StickerBitmapEntry {
        const uint8_t* src = nullptr;
        uint32_t w = 0;
        uint32_t h = 0;
        uint64_t serial = 0;        // VisualBitmapRef::serial (0 = pointer-keyed)
        uint64_t lastUse = 0;
        ComPtr<ID2D1Bitmap1> bitmap;
    };
    std::vector<StickerBitmapEntry> stickerBitmaps;      // tiny LRU keyed by (serial | pointer, size)
    std::vector<ComPtr<ID2D1Bitmap1>> overlayBitmaps;    // per layer slot (content changes every frame)
    std::vector<ComPtr<ID2D1Bitmap1>> htmlBitmaps;       // v0.14 per HTML layer slot (new pixels every frame)
    uint64_t stickerUseCounter = 0;
    std::vector<PrivacyPatch> privacyPatches;

    void ResetMotionResources() {
        motionInputSrv.Reset();
        posterSrv.Reset();
        motionSsSrv.Reset();
        motionSsRtv.Reset();
        renderTargetView.Reset();
        motionInputTex.Reset();
        posterTex.Reset();
        motionSsTex.Reset();
        cameraBitmap.Reset();
        sceneBgBitmap.Reset();
        sceneSourceBitmap.Reset();
        sceneSrcW = 0;
        sceneSrcH = 0;
        cameraW = 0;
        cameraH = 0;
        motionSs = 0;
        hasPoster = false;
        scenePrivacyBitmap.Reset();
        privacyW = 0;
        privacyH = 0;
        sceneSpotBrush.Reset();
        sceneSpotMaskBitmap.Reset();
        spotMaskW = 0;
        spotMaskH = 0;
        sceneBackdropBitmap.Reset();
        backdropW = 0;
        backdropH = 0;
        stickerBitmaps.clear();
        overlayBitmaps.clear();
        htmlBitmaps.clear();
    }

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
        ResetMotionResources();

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
        // Layer 4: v0.13 bilingual subtitle overlay.
        DrawSubtitleOverlay(d2dContext.Get(), dwriteFactory.Get(), w, h, state.subtitle);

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

    // Copies renderTargetTex into the staging texture and reads the rows
    // back into a tight B8G8R8A8 buffer.
    ErrorInfo ReadbackBgra(std::vector<uint8_t>& outBgra) {
        d3dContext->CopyResource(stagingReadbackTex.Get(), renderTargetTex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = d3dContext->Map(stagingReadbackTex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr) || !mapped.pData) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "映射 GPU 合成回读纹理失败：" + FormatHResult(hr), hr);
        }
        const size_t rowBytes = static_cast<size_t>(width) * 4u;
        outBgra.resize(rowBytes * height);
        const uint8_t* srcBase = static_cast<const uint8_t*>(mapped.pData);
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(
                outBgra.data() + static_cast<size_t>(y) * rowBytes,
                srcBase + static_cast<size_t>(y) * mapped.RowPitch,
                rowBytes);
        }
        d3dContext->Unmap(stagingReadbackTex.Get(), 0);
        return ErrorInfo::Success();
    }

    // Compiles the warp shaders and creates the immutable pipeline state once,
    // then the size dependent textures (motion input / poster / optional 2x
    // supersampled target) for the current canvas size.
    ErrorInfo EnsureMotionResources(int supersample) {
        if (!initialized) {
            return ErrorInfo::Make(ErrorCode::InvalidState, "合成器尚未初始化。");
        }
        if (!motionReady) {
            ComPtr<ID3DBlob> vsCode;
            ComPtr<ID3DBlob> warpCode;
            ComPtr<ID3DBlob> dsCode;
            HRESULT hr = CompileMotionShader("FullscreenVs", "vs_4_0", vsCode);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "编译运镜顶点着色器失败：" + FormatHResult(hr), hr);
            }
            hr = CompileMotionShader("WarpPs", "ps_4_0", warpCode);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "编译运镜像素着色器失败：" + FormatHResult(hr), hr);
            }
            hr = CompileMotionShader("DownsamplePs", "ps_4_0", dsCode);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "编译超采样像素着色器失败：" + FormatHResult(hr), hr);
            }
            hr = d3dDevice->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &motionVs);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建运镜顶点着色器失败：" + FormatHResult(hr), hr);
            }
            hr = d3dDevice->CreatePixelShader(warpCode->GetBufferPointer(), warpCode->GetBufferSize(), nullptr, &warpPs);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建运镜像素着色器失败：" + FormatHResult(hr), hr);
            }
            hr = d3dDevice->CreatePixelShader(dsCode->GetBufferPointer(), dsCode->GetBufferSize(), nullptr, &downsamplePs);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建超采样像素着色器失败：" + FormatHResult(hr), hr);
            }

            D3D11_BUFFER_DESC cbDesc{};
            cbDesc.ByteWidth = sizeof(MotionConstantBuffer);
            cbDesc.Usage = D3D11_USAGE_DEFAULT;
            cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            hr = d3dDevice->CreateBuffer(&cbDesc, nullptr, &motionCb);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建运镜常量缓冲失败：" + FormatHResult(hr), hr);
            }

            D3D11_SAMPLER_DESC sd{};
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.MaxAnisotropy = 1;
            sd.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
            sd.MaxLOD = D3D11_FLOAT32_MAX;
            hr = d3dDevice->CreateSamplerState(&sd, &motionSampler);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建运镜采样器失败：" + FormatHResult(hr), hr);
            }

            D3D11_RASTERIZER_DESC rd{};
            rd.FillMode = D3D11_FILL_SOLID;
            rd.CullMode = D3D11_CULL_NONE;
            rd.DepthClipEnable = TRUE;
            hr = d3dDevice->CreateRasterizerState(&rd, &motionRasterizer);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建运镜光栅化状态失败：" + FormatHResult(hr), hr);
            }

            D3D11_BLEND_DESC bd{};
            bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            hr = d3dDevice->CreateBlendState(&bd, &blendOpaque);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建运镜混合状态失败：" + FormatHResult(hr), hr);
            }
            D3D11_BLEND_DESC pbd = bd;
            pbd.RenderTarget[0].BlendEnable = TRUE;
            pbd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
            pbd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
            pbd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
            pbd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
            pbd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
            pbd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            hr = d3dDevice->CreateBlendState(&pbd, &blendPremultiplied);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建贴图混合状态失败：" + FormatHResult(hr), hr);
            }
            motionReady = true;
        }

        if (!motionInputTex || !posterTex || !renderTargetView) {
            motionInputSrv.Reset();
            posterSrv.Reset();
            motionInputTex.Reset();
            posterTex.Reset();
            renderTargetView.Reset();
            hasPoster = false;
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            HRESULT hr = d3dDevice->CreateTexture2D(&desc, nullptr, &motionInputTex);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建运镜输入纹理失败：" + FormatHResult(hr), hr);
            }
            hr = d3dDevice->CreateShaderResourceView(motionInputTex.Get(), nullptr, &motionInputSrv);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建运镜输入视图失败：" + FormatHResult(hr), hr);
            }
            hr = d3dDevice->CreateTexture2D(&desc, nullptr, &posterTex);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建首帧贴图纹理失败：" + FormatHResult(hr), hr);
            }
            hr = d3dDevice->CreateShaderResourceView(posterTex.Get(), nullptr, &posterSrv);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建首帧贴图视图失败：" + FormatHResult(hr), hr);
            }
            hr = d3dDevice->CreateRenderTargetView(renderTargetTex.Get(), nullptr, &renderTargetView);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建合成渲染目标视图失败：" + FormatHResult(hr), hr);
            }
        }

        const int ss = (supersample == 2) ? 2 : 1;
        if (ss == 2 && motionSs != 2) {
            motionSsSrv.Reset();
            motionSsRtv.Reset();
            motionSsTex.Reset();
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = width * 2u;
            desc.Height = height * 2u;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            HRESULT hr = d3dDevice->CreateTexture2D(&desc, nullptr, &motionSsTex);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建超采样渲染目标失败：" + FormatHResult(hr), hr);
            }
            hr = d3dDevice->CreateShaderResourceView(motionSsTex.Get(), nullptr, &motionSsSrv);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建超采样视图失败：" + FormatHResult(hr), hr);
            }
            hr = d3dDevice->CreateRenderTargetView(motionSsTex.Get(), nullptr, &motionSsRtv);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建超采样渲染视图失败：" + FormatHResult(hr), hr);
            }
            motionSs = 2;
        }
        return ErrorInfo::Success();
    }

    // Uploads the camera frame into the D2D bitmap (recreated when the size
    // changes). Mirror is applied on the CPU (horizontal flip) so the draw
    // call keeps a plain scale / translate transform.
    ErrorInfo EnsureCameraBitmap(const uint8_t* bgra, uint32_t cw, uint32_t ch, bool mirror) {
        if (!cameraBitmap || cameraW != cw || cameraH != ch) {
            cameraBitmap.Reset();
            D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                96.0f, 96.0f);
            HRESULT hr = d2dContext->CreateBitmap(D2D1::SizeU(cw, ch), nullptr, 0, &bp, &cameraBitmap);
            if (FAILED(hr) || !cameraBitmap) {
                cameraW = 0;
                cameraH = 0;
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建摄像头位图失败：" + FormatHResult(hr), hr);
            }
            cameraW = cw;
            cameraH = ch;
        }
        const D2D1_RECT_U copyRect = D2D1::RectU(0, 0, cw, ch);
        HRESULT hr = S_OK;
        if (mirror) {
            cameraScratch.resize(static_cast<size_t>(cw) * ch * 4u);
            for (uint32_t y = 0; y < ch; ++y) {
                const uint8_t* srcRow = bgra + static_cast<size_t>(y) * cw * 4u;
                uint8_t* dstRow = cameraScratch.data() + static_cast<size_t>(y) * cw * 4u;
                for (uint32_t x = 0; x < cw; ++x) {
                    const uint8_t* s = srcRow + static_cast<size_t>(cw - 1u - x) * 4u;
                    uint8_t* d = dstRow + static_cast<size_t>(x) * 4u;
                    d[0] = s[0];
                    d[1] = s[1];
                    d[2] = s[2];
                    d[3] = 255;
                }
            }
            hr = cameraBitmap->CopyFromMemory(&copyRect, cameraScratch.data(), cw * 4u);
        } else {
            hr = cameraBitmap->CopyFromMemory(&copyRect, bgra, cw * 4u);
        }
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "上传摄像头帧至 GPU 失败：" + FormatHResult(hr), hr);
        }
        return ErrorInfo::Success();
    }

    // GPU camera PiP: circular mask (radius min(w, h) / 2), cover-cropped
    // camera picture, opacity / scale / offset from the opening sequence.
    void DrawCameraPip(const MotionCompositeRequest& req) {
        const PipLayout& pip = req.pip;
        if (!cameraBitmap || pip.width < 8 || pip.height < 8) return;
        const float w = static_cast<float>(width);
        const float h = static_cast<float>(height);
        const OpeningElementState& cam = req.motion.camera;
        const float scale = std::clamp(static_cast<float>(cam.scale), 0.01f, 4.0f);
        const float pipCx = static_cast<float>(pip.x) + static_cast<float>(pip.width) * 0.5f;
        const float pipCy = static_cast<float>(pip.y) + static_cast<float>(pip.height) * 0.5f;
        const float offX = std::clamp(static_cast<float>(cam.offsetX), -2.0f, 2.0f) * w;
        const float offY = std::clamp(static_cast<float>(cam.offsetY), -2.0f, 2.0f) * h;
        const float radius = std::min(static_cast<float>(pip.width), static_cast<float>(pip.height)) * 0.5f * scale;
        const float opacity = std::clamp(static_cast<float>(cam.alpha), 0.0f, 1.0f);
        if (radius < 1.0f || opacity <= 0.0f) return;

        ComPtr<ID2D1EllipseGeometry> geom;
        HRESULT hr = d2dFactory->CreateEllipseGeometry(
            D2D1::Ellipse(D2D1::Point2F(pipCx + offX, pipCy + offY), radius, radius), &geom);
        if (FAILED(hr) || !geom) return;

        D2D1_LAYER_PARAMETERS1 lp{};
        lp.contentBounds = D2D1::InfiniteRect();
        lp.geometricMask = geom.Get();
        lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
        lp.maskTransform = D2D1::Matrix3x2F::Identity();
        lp.opacity = 1.0f;
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->PushLayer(lp, nullptr);

        const D2D1_POINT_2F centre = D2D1::Point2F(pipCx, pipCy);
        d2dContext->SetTransform(
            D2D1::Matrix3x2F::Scale(scale, scale, centre)
            * D2D1::Matrix3x2F::Translation(offX, offY));

        const CropRectF cover = ComputeCoverCropRect(cameraW, cameraH, pip.width, pip.height);
        const D2D1_RECT_F dest = D2D1::RectF(
            static_cast<float>(pip.x), static_cast<float>(pip.y),
            static_cast<float>(pip.x + pip.width), static_cast<float>(pip.y + pip.height));
        const D2D1_RECT_F src = D2D1::RectF(cover.x, cover.y, cover.x + cover.width, cover.y + cover.height);
        d2dContext->DrawBitmap(
            cameraBitmap.Get(),
            dest,
            opacity,
            D2D1_INTERPOLATION_MODE_LINEAR,
            &src,
            nullptr);

        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->PopLayer();
    }

    // v0.9 motion frame: 1x picture + source-aligned overlays -> GPU warp
    // per sub-frame (zoom viewport / 3D pose / opening, vignette, DoF) ->
    // poster decal -> GPU camera PiP + canvas-aligned key hints -> readback.
    ErrorInfo RenderMotionFrame(const MotionCompositeRequest& req) {
        const uint32_t w = req.width;
        const uint32_t h = req.height;
        ErrorInfo szErr = EnsureSize(w, h);
        if (!szErr.Ok()) return szErr;
        const int ss = (req.supersample == 2) ? 2 : 1;
        ErrorInfo mrErr = EnsureMotionResources(ss);
        if (!mrErr.Ok()) return mrErr;

        const size_t frameCount = req.motion.subframes.size();
        const int n = static_cast<int>(std::max<size_t>(1, std::min<size_t>(8, frameCount)));

        ConvertNv12ToBgraBt709(req.nv12Data, w, h, scratchBgra);

        // 1. Base picture with the source-aligned overlays (cursor, clicks).
        const D2D1_RECT_U copyRect = D2D1::RectU(0, 0, w, h);
        HRESULT hr = sourceBitmap->CopyFromMemory(&copyRect, scratchBgra.data(), w * 4u);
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
        DrawClickEffects(d2dContext.Get(), req.frame.cursor.activeClicks);
        DrawVectorCursor(d2dFactory.Get(), d2dContext.Get(), req.frame.cursor);
        hr = d2dContext->EndDraw();
        d2dContext->SetTarget(nullptr);
        d3dContext->OMSetRenderTargets(0, nullptr, nullptr);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "运镜底帧渲染失败：" + FormatHResult(hr), hr);
        }

        // 2. Snapshot the 1x picture as the warp input (and the poster).
        d3dContext->CopyResource(motionInputTex.Get(), renderTargetTex.Get());
        if (req.capturePoster) {
            d3dContext->CopyResource(posterTex.Get(), renderTargetTex.Get());
            hasPoster = true;
        }

        // 3. Inverse homographies of every sub-frame (output -> input).
        MotionEvalContext viewCtx{};
        viewCtx.canvasWidth = w;
        viewCtx.canvasHeight = h;
        viewCtx.letterbox = req.letterbox;
        MotionConstantBuffer cb{};
        double vignette = 0.0;
        double dof = 0.0;
        for (int k = 0; k < n; ++k) {
            const MotionViewState& view = req.motion.subframes[static_cast<size_t>(
                std::min<int>(k, static_cast<int>(frameCount) - 1))];
            MotionHomographyInput in{};
            in.canvasWidth = w;
            in.canvasHeight = h;
            in.viewport = ComputeMotionViewport(view, viewCtx);
            in.pitchDeg = view.pitchDeg;
            in.yawDeg = view.yawDeg;
            in.rollDeg = view.rollDeg;
            in.perspective = view.perspective;
            in.screenScale = view.screenScale;
            in.screenOffsetX = view.screenOffsetX;
            in.screenOffsetY = view.screenOffsetY;
            in.screenPitchDeg = view.screenPitchDeg;
            in.screenYawDeg = view.screenYawDeg;
            in.screenRollDeg = view.screenRollDeg;
            in.screenPerspective = view.screenPerspective;
            const Mat3 forward = BuildScreenPose(in, nullptr);
            Mat3 inverse{};
            if (!Mat3Invert(forward, inverse)) inverse = Mat3Identity();
            const float alpha = static_cast<float>(std::clamp(view.screenAlpha, 0.0, 1.0));
            for (int r = 0; r < 3; ++r) {
                cb.h[k * 3 + r][0] = static_cast<float>(inverse.m[r * 3 + 0]);
                cb.h[k * 3 + r][1] = static_cast<float>(inverse.m[r * 3 + 1]);
                cb.h[k * 3 + r][2] = static_cast<float>(inverse.m[r * 3 + 2]);
                cb.h[k * 3 + r][3] = (r == 0) ? alpha : 0.0f;
            }
            vignette = std::max(vignette, view.vignette);
            dof = std::max(dof, view.dof);
        }
        // Software rasterizers skip the disc blur (documented degradation
        // rule, see ResolveMotionQuality).
        if (!hardwareAccelerated) dof = 0.0;

        const float invW = 1.0f / static_cast<float>(w);
        const float invH = 1.0f / static_cast<float>(h);
        cb.size[0] = invW;
        cb.size[1] = invH;
        cb.size[2] = static_cast<float>(ss);
        cb.size[3] = static_cast<float>(n);
        cb.params[0] = static_cast<float>(std::clamp(vignette, 0.0, 1.0));
        cb.params[1] = static_cast<float>(std::clamp(dof, 0.0, 1.0));
        cb.params[2] = kDofMaxRadiusTexels;
        cb.params[3] = 0.0f;
        cb.canvas[0] = static_cast<float>(w);
        cb.canvas[1] = static_cast<float>(h);
        cb.canvas[2] = static_cast<float>(w) * 0.5f;
        cb.canvas[3] = static_cast<float>(h) * 0.5f;
        d3dContext->UpdateSubresource(motionCb.Get(), 0, nullptr, &cb, 0, 0);

        d3dContext->IASetInputLayout(nullptr);
        d3dContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3dContext->VSSetShader(motionVs.Get(), nullptr, 0);
        ID3D11Buffer* cbPtr = motionCb.Get();
        d3dContext->VSSetConstantBuffers(0, 1, &cbPtr);
        d3dContext->PSSetShader(warpPs.Get(), nullptr, 0);
        d3dContext->PSSetConstantBuffers(0, 1, &cbPtr);
        ID3D11SamplerState* samplerPtr = motionSampler.Get();
        d3dContext->PSSetSamplers(0, 1, &samplerPtr);
        d3dContext->RSSetState(motionRasterizer.Get());
        ID3D11ShaderResourceView* inputSrv = motionInputSrv.Get();
        d3dContext->PSSetShaderResources(0, 1, &inputSrv);
        d3dContext->OMSetBlendState(blendOpaque.Get(), nullptr, 0xffffffffu);

        if (ss == 2) {
            D3D11_VIEWPORT vp{};
            vp.Width = static_cast<FLOAT>(w) * 2.0f;
            vp.Height = static_cast<FLOAT>(h) * 2.0f;
            vp.MaxDepth = 1.0f;
            d3dContext->RSSetViewports(1, &vp);
            ID3D11RenderTargetView* ssRtv = motionSsRtv.Get();
            d3dContext->OMSetRenderTargets(1, &ssRtv, nullptr);
            d3dContext->Draw(3, 0);

            // Unbind the supersampled target before using it as an input: a
            // resource bound as output cannot be bound as a shader resource
            // (the runtime would null the slot and the downsample would read
            // nothing).
            d3dContext->OMSetRenderTargets(0, nullptr, nullptr);

            // 2x2 box downsample onto the canvas-sized render target.
            ID3D11ShaderResourceView* ssSrv = motionSsSrv.Get();
            d3dContext->PSSetShaderResources(0, 1, &ssSrv);
            d3dContext->PSSetShader(downsamplePs.Get(), nullptr, 0);
            cb.size[0] = 0.5f * invW;
            cb.size[1] = 0.5f * invH;
            cb.size[2] = 2.0f;
            cb.size[3] = 1.0f;
            d3dContext->UpdateSubresource(motionCb.Get(), 0, nullptr, &cb, 0, 0);
            vp.Width = static_cast<FLOAT>(w);
            vp.Height = static_cast<FLOAT>(h);
            d3dContext->RSSetViewports(1, &vp);
        } else {
            D3D11_VIEWPORT vp{};
            vp.Width = static_cast<FLOAT>(w);
            vp.Height = static_cast<FLOAT>(h);
            vp.MaxDepth = 1.0f;
            d3dContext->RSSetViewports(1, &vp);
        }
        ID3D11RenderTargetView* rtv = renderTargetView.Get();
        d3dContext->OMSetRenderTargets(1, &rtv, nullptr);
        d3dContext->Draw(3, 0);

        // 4. First-frame poster decal of the opening (premultiplied over).
        if (req.motion.poster.enabled && hasPoster && req.motion.poster.alpha > 0.0) {
            const MotionHomography hp = ComputePosterHomography(w, h, req.motion.poster);
            std::memset(cb.h, 0, sizeof(cb.h));
            for (int r = 0; r < 3; ++r) {
                cb.h[r][0] = static_cast<float>(hp.m[r * 3 + 0]);
                cb.h[r][1] = static_cast<float>(hp.m[r * 3 + 1]);
                cb.h[r][2] = static_cast<float>(hp.m[r * 3 + 2]);
            }
            cb.h[0][3] = static_cast<float>(std::clamp(req.motion.poster.alpha, 0.0, 1.0));
            cb.size[0] = invW;
            cb.size[1] = invH;
            cb.size[2] = 1.0f;
            cb.size[3] = 1.0f;
            cb.params[0] = 0.0f;
            cb.params[1] = 0.0f;
            cb.params[2] = 0.0f;
            cb.params[3] = 1.0f;
            d3dContext->UpdateSubresource(motionCb.Get(), 0, nullptr, &cb, 0, 0);
            ID3D11ShaderResourceView* posterSrvPtr = posterSrv.Get();
            d3dContext->PSSetShaderResources(0, 1, &posterSrvPtr);
            d3dContext->PSSetShader(warpPs.Get(), nullptr, 0);
            d3dContext->OMSetBlendState(blendPremultiplied.Get(), nullptr, 0xffffffffu);
            d3dContext->Draw(3, 0);
        }

        ID3D11ShaderResourceView* nullSrv = nullptr;
        d3dContext->PSSetShaderResources(0, 1, &nullSrv);
        d3dContext->OMSetRenderTargets(0, nullptr, nullptr);

        // 5. Canvas-aligned elements on top: GPU camera PiP + key hints.
        d2dContext->SetTarget(targetBitmap.Get());
        d2dContext->SetDpi(96.0f, 96.0f);
        d2dContext->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        d2dContext->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->BeginDraw();
        if (req.drawCameraPip && req.cameraBgra && req.cameraWidth >= 2 && req.cameraHeight >= 2) {
            ErrorInfo camErr = EnsureCameraBitmap(
                req.cameraBgra, req.cameraWidth, req.cameraHeight, req.cameraMirror);
            if (!camErr.Ok()) {
                d2dContext->EndDraw();
                d2dContext->SetTarget(nullptr);
                return camErr;
            }
            DrawCameraPip(req);
        }
        DrawKeyHintCapsules(d2dContext.Get(), dwriteFactory.Get(), w, h, req.frame.keyHints, req.settings);
        DrawSubtitleOverlay(d2dContext.Get(), dwriteFactory.Get(), w, h, req.frame.subtitle);
        hr = d2dContext->EndDraw();
        d2dContext->SetTarget(nullptr);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "运镜画面元素渲染失败：" + FormatHResult(hr), hr);
        }

        // 6. Readback and colour-space conversion.
        if (req.writeNv12InPlace) {
            ErrorInfo rbErr = ReadbackBgra(scratchBgra);
            if (!rbErr.Ok()) return rbErr;
            ConvertBgraToNv12Bt709(scratchBgra.data(), w, h, req.nv12Data);
        } else {
            if (!req.outBgra) {
                return ErrorInfo::Make(ErrorCode::InvalidArgument, "运镜输出缓冲为空。");
            }
            ErrorInfo rbErr = ReadbackBgra(*req.outBgra);
            if (!rbErr.Ok()) return rbErr;
        }
        return ErrorInfo::Success();
    }

    // -----------------------------------------------------------------------
    // v0.10 unified scene composition helpers
    // -----------------------------------------------------------------------

    static void RenderWallpaperFittedBgra(
        const uint8_t* srcBgra,
        uint32_t sw,
        uint32_t sh,
        uint32_t dstW,
        uint32_t dstH,
        WallpaperFitMode fitMode,
        float tileScale,
        uint32_t fallbackRgba,
        std::vector<uint8_t>& outBgra)
    {
        outBgra.resize(static_cast<size_t>(dstW) * dstH * 4u);
        const RgbaColorF fb = UnpackRgbaColorF(fallbackRgba);
        const uint8_t fbB = ClampByte(static_cast<int>(std::lround(fb.b * 255.0f)));
        const uint8_t fbG = ClampByte(static_cast<int>(std::lround(fb.g * 255.0f)));
        const uint8_t fbR = ClampByte(static_cast<int>(std::lround(fb.r * 255.0f)));
        if (!srcBgra || sw == 0u || sh == 0u) {
            for (size_t i = 0; i < outBgra.size(); i += 4u) {
                outBgra[i + 0u] = fbB;
                outBgra[i + 1u] = fbG;
                outBgra[i + 2u] = fbR;
                outBgra[i + 3u] = 255u;
            }
            return;
        }

        const double srcAspect = static_cast<double>(sw) / static_cast<double>(sh);
        const double dstAspect = static_cast<double>(dstW) / static_cast<double>(dstH);
        const double safeTile = std::clamp(static_cast<double>(tileScale), 0.25, 4.0);

        auto sampleBilinear = [&](double sx, double sy, uint8_t* dstPx) {
            const double cx = std::clamp(sx, 0.0, static_cast<double>(sw - 1u));
            const double cy = std::clamp(sy, 0.0, static_cast<double>(sh - 1u));
            const uint32_t x0 = static_cast<uint32_t>(std::floor(cx));
            const uint32_t y0 = static_cast<uint32_t>(std::floor(cy));
            const uint32_t x1 = std::min(x0 + 1u, sw - 1u);
            const uint32_t y1 = std::min(y0 + 1u, sh - 1u);
            const double fx = cx - static_cast<double>(x0);
            const double fy = cy - static_cast<double>(y0);
            const uint8_t* p00 = srcBgra + (static_cast<size_t>(y0) * sw + x0) * 4u;
            const uint8_t* p10 = srcBgra + (static_cast<size_t>(y0) * sw + x1) * 4u;
            const uint8_t* p01 = srcBgra + (static_cast<size_t>(y1) * sw + x0) * 4u;
            const uint8_t* p11 = srcBgra + (static_cast<size_t>(y1) * sw + x1) * 4u;
            for (int c = 0; c < 3; ++c) {
                const double top = p00[c] * (1.0 - fx) + p10[c] * fx;
                const double bot = p01[c] * (1.0 - fx) + p11[c] * fx;
                dstPx[c] = ClampByte(static_cast<int>(std::lround(top * (1.0 - fy) + bot * fy)));
            }
            dstPx[3] = 255u;
        };

        for (uint32_t y = 0; y < dstH; ++y) {
            uint8_t* row = outBgra.data() + static_cast<size_t>(y) * dstW * 4u;
            const double v = (static_cast<double>(y) + 0.5) / static_cast<double>(dstH);
            for (uint32_t x = 0; x < dstW; ++x) {
                const double u = (static_cast<double>(x) + 0.5) / static_cast<double>(dstW);
                uint8_t* dstPx = row + static_cast<size_t>(x) * 4u;
                double sx = 0.0;
                double sy = 0.0;
                bool inside = true;
                if (fitMode == WallpaperFitMode::Stretch) {
                    sx = u * static_cast<double>(sw) - 0.5;
                    sy = v * static_cast<double>(sh) - 0.5;
                } else if (fitMode == WallpaperFitMode::Tile) {
                    const double tx = std::fmod(static_cast<double>(x) / safeTile, static_cast<double>(sw));
                    const double ty = std::fmod(static_cast<double>(y) / safeTile, static_cast<double>(sh));
                    sx = tx < 0.0 ? tx + sw : tx;
                    sy = ty < 0.0 ? ty + sh : ty;
                } else if (fitMode == WallpaperFitMode::Center) {
                    sx = static_cast<double>(x) - (static_cast<double>(dstW) - static_cast<double>(sw)) * 0.5;
                    sy = static_cast<double>(y) - (static_cast<double>(dstH) - static_cast<double>(sh)) * 0.5;
                    inside = (sx >= 0.0 && sx < static_cast<double>(sw) && sy >= 0.0 && sy < static_cast<double>(sh));
                } else if (fitMode == WallpaperFitMode::Contain) {
                    double fitW = static_cast<double>(dstW);
                    double fitH = static_cast<double>(dstH);
                    if (srcAspect > dstAspect) {
                        fitH = fitW / srcAspect;
                    } else {
                        fitW = fitH * srcAspect;
                    }
                    const double ox = (static_cast<double>(dstW) - fitW) * 0.5;
                    const double oy = (static_cast<double>(dstH) - fitH) * 0.5;
                    const double lx = (static_cast<double>(x) + 0.5 - ox) / std::max(1.0, fitW);
                    const double ly = (static_cast<double>(y) + 0.5 - oy) / std::max(1.0, fitH);
                    inside = (lx >= 0.0 && lx <= 1.0 && ly >= 0.0 && ly <= 1.0);
                    sx = lx * static_cast<double>(sw) - 0.5;
                    sy = ly * static_cast<double>(sh) - 0.5;
                } else {
                    // Cover
                    double cropW = static_cast<double>(sw);
                    double cropH = static_cast<double>(sh);
                    if (srcAspect > dstAspect) {
                        cropW = static_cast<double>(sh) * dstAspect;
                    } else {
                        cropH = static_cast<double>(sw) / dstAspect;
                    }
                    const double ox = (static_cast<double>(sw) - cropW) * 0.5;
                    const double oy = (static_cast<double>(sh) - cropH) * 0.5;
                    sx = ox + u * cropW - 0.5;
                    sy = oy + v * cropH - 0.5;
                }

                if (inside) {
                    sampleBilinear(sx, sy, dstPx);
                } else {
                    dstPx[0] = fbB;
                    dstPx[1] = fbG;
                    dstPx[2] = fbR;
                    dstPx[3] = 255u;
                }
            }
        }
    }

    static void ApplyFastBlurBgra(std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, double radiusPx) {
        const int r = static_cast<int>(std::clamp(std::lround(radiusPx * 0.65), 1L, 48L));
        if (w < 2u || h < 2u || bgra.size() < static_cast<size_t>(w) * h * 4u) return;
        std::vector<uint8_t> tmp(bgra.size());
        const int span = 2 * r + 1;
        for (int pass = 0; pass < 2; ++pass) {
            // Horizontal pass
            for (uint32_t y = 0; y < h; ++y) {
                const uint8_t* srcRow = bgra.data() + static_cast<size_t>(y) * w * 4u;
                uint8_t* dstRow = tmp.data() + static_cast<size_t>(y) * w * 4u;
                int sumB = 0, sumG = 0, sumR = 0;
                for (int k = -r; k <= r; ++k) {
                    const int cx = std::clamp(k, 0, static_cast<int>(w) - 1);
                    sumB += srcRow[cx * 4 + 0];
                    sumG += srcRow[cx * 4 + 1];
                    sumR += srcRow[cx * 4 + 2];
                }
                for (uint32_t x = 0; x < w; ++x) {
                    dstRow[x * 4u + 0u] = static_cast<uint8_t>(sumB / span);
                    dstRow[x * 4u + 1u] = static_cast<uint8_t>(sumG / span);
                    dstRow[x * 4u + 2u] = static_cast<uint8_t>(sumR / span);
                    dstRow[x * 4u + 3u] = 255u;
                    const int remX = std::clamp(static_cast<int>(x) - r, 0, static_cast<int>(w) - 1);
                    const int addX = std::clamp(static_cast<int>(x) + r + 1, 0, static_cast<int>(w) - 1);
                    sumB += srcRow[addX * 4 + 0] - srcRow[remX * 4 + 0];
                    sumG += srcRow[addX * 4 + 1] - srcRow[remX * 4 + 1];
                    sumR += srcRow[addX * 4 + 2] - srcRow[remX * 4 + 2];
                }
            }
            // Vertical pass
            for (uint32_t x = 0; x < w; ++x) {
                int sumB = 0, sumG = 0, sumR = 0;
                for (int k = -r; k <= r; ++k) {
                    const int cy = std::clamp(k, 0, static_cast<int>(h) - 1);
                    const uint8_t* p = tmp.data() + (static_cast<size_t>(cy) * w + x) * 4u;
                    sumB += p[0];
                    sumG += p[1];
                    sumR += p[2];
                }
                for (uint32_t y = 0; y < h; ++y) {
                    uint8_t* dst = bgra.data() + (static_cast<size_t>(y) * w + x) * 4u;
                    dst[0] = static_cast<uint8_t>(sumB / span);
                    dst[1] = static_cast<uint8_t>(sumG / span);
                    dst[2] = static_cast<uint8_t>(sumR / span);
                    dst[3] = 255u;
                    const int remY = std::clamp(static_cast<int>(y) - r, 0, static_cast<int>(h) - 1);
                    const int addY = std::clamp(static_cast<int>(y) + r + 1, 0, static_cast<int>(h) - 1);
                    const uint8_t* pRem = tmp.data() + (static_cast<size_t>(remY) * w + x) * 4u;
                    const uint8_t* pAdd = tmp.data() + (static_cast<size_t>(addY) * w + x) * 4u;
                    sumB += pAdd[0] - pRem[0];
                    sumG += pAdd[1] - pRem[1];
                    sumR += pAdd[2] - pRem[2];
                }
            }
        }
    }

    ErrorInfo RenderSingleBackgroundBgra(
        uint32_t w,
        uint32_t h,
        const CanvasBackgroundConfig& bg,
        bool bgEnabled,
        double timeSec,
        const uint8_t* wallpaperBgra,
        uint32_t wallpaperW,
        uint32_t wallpaperH,
        std::vector<uint8_t>& outBgra)
    {
        if (!bgEnabled) {
            outBgra.resize(static_cast<size_t>(w) * h * 4u);
            for (size_t i = 0; i < outBgra.size(); i += 4u) {
                outBgra[i + 0u] = 0u;
                outBgra[i + 1u] = 0u;
                outBgra[i + 2u] = 0u;
                outBgra[i + 3u] = 255u;
            }
            return ErrorInfo::Success();
        }
        if (bg.kind == BackgroundKind::ImageFile ||
            bg.kind == BackgroundKind::LoopVideo ||
            bg.kind == BackgroundKind::WindowsWallpaper) {
            RenderWallpaperFittedBgra(
                wallpaperBgra, wallpaperW, wallpaperH, w, h,
                bg.media.fitMode, bg.media.tileScale, bg.solidColorRgba, outBgra);
            return ErrorInfo::Success();
        }
        if (bg.kind == BackgroundKind::Pattern || bg.kind == BackgroundKind::DynamicShader) {
            if (!bgGpuTried) {
                bgGpuTried = true;
                bgGpuRenderer.Initialize(!hardwareAccelerated);
            }
            if (bgGpuRenderer.IsInitialized()) {
                ErrorInfo gpuErr = bgGpuRenderer.RenderBackgroundBgra(w, h, bg, timeSec, outBgra);
                if (gpuErr.Ok()) return ErrorInfo::Success();
            }
        }
        return RenderBackgroundCpu(w, h, bg, timeSec, outBgra);
    }

    void DrawMockupVectorSceneOnD2D(const MockupVectorScene& scene) {
        if (scene.primitives.empty() && scene.textSlots.empty()) return;
        ComPtr<ID2D1SolidColorBrush> brush;
        if (FAILED(d2dContext->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &brush)) || !brush) {
            return;
        }
        for (const MockupPrimitive& prim : scene.primitives) {
            if (prim.kind == MockupPrimitiveKind::RoundedRect ||
                prim.kind == MockupPrimitiveKind::Capsule) {
                const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                    D2D1::RectF(
                        static_cast<float>(prim.rect.left),
                        static_cast<float>(prim.rect.top),
                        static_cast<float>(prim.rect.Right()),
                        static_cast<float>(prim.rect.Bottom())),
                    static_cast<float>(prim.radiusPx),
                    static_cast<float>(prim.radiusPx));
                if ((prim.fillColorRgba & 0xFFu) > 0u) {
                    brush->SetColor(ColorFromRgba(prim.fillColorRgba));
                    d2dContext->FillRoundedRectangle(rr, brush.Get());
                }
                if (prim.strokeWidthPx > 0.0 && (prim.strokeColorRgba & 0xFFu) > 0u) {
                    brush->SetColor(ColorFromRgba(prim.strokeColorRgba));
                    d2dContext->DrawRoundedRectangle(rr, brush.Get(), static_cast<float>(prim.strokeWidthPx));
                }
            } else if (prim.kind == MockupPrimitiveKind::Line) {
                if (prim.strokeWidthPx > 0.0 && (prim.strokeColorRgba & 0xFFu) > 0u) {
                    brush->SetColor(ColorFromRgba(prim.strokeColorRgba));
                    d2dContext->DrawLine(
                        D2D1::Point2F(static_cast<float>(prim.p0.x), static_cast<float>(prim.p0.y)),
                        D2D1::Point2F(static_cast<float>(prim.p1.x), static_cast<float>(prim.p1.y)),
                        brush.Get(),
                        static_cast<float>(prim.strokeWidthPx));
                }
            } else if (prim.kind == MockupPrimitiveKind::Circle) {
                const D2D1_ELLIPSE el = D2D1::Ellipse(
                    D2D1::Point2F(static_cast<float>(prim.p0.x), static_cast<float>(prim.p0.y)),
                    static_cast<float>(prim.radiusPx),
                    static_cast<float>(prim.radiusPx));
                if ((prim.fillColorRgba & 0xFFu) > 0u) {
                    brush->SetColor(ColorFromRgba(prim.fillColorRgba));
                    d2dContext->FillEllipse(el, brush.Get());
                }
                if (prim.strokeWidthPx > 0.0 && (prim.strokeColorRgba & 0xFFu) > 0u) {
                    brush->SetColor(ColorFromRgba(prim.strokeColorRgba));
                    d2dContext->DrawEllipse(el, brush.Get(), static_cast<float>(prim.strokeWidthPx));
                }
            }
        }
        for (const MockupTextSlot& slot : scene.textSlots) {
            if (slot.textUtf8.empty()) continue;
            const std::wstring textW = Utf8ToWide(slot.textUtf8);
            ComPtr<IDWriteTextFormat> textFormat;
            if (SUCCEEDED(dwriteFactory->CreateTextFormat(
                    L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    static_cast<float>(slot.fontSizePx), L"", &textFormat)) && textFormat) {
                textFormat->SetTextAlignment(
                    slot.centerAligned ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
                textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                brush->SetColor(ColorFromRgba(slot.colorRgba));
                const D2D1_RECT_F rectF = D2D1::RectF(
                    static_cast<float>(slot.boundsPx.left),
                    static_cast<float>(slot.boundsPx.top),
                    static_cast<float>(slot.boundsPx.Right()),
                    static_cast<float>(slot.boundsPx.Bottom()));
                d2dContext->DrawTextW(
                    textW.c_str(), static_cast<UINT32>(textW.size()),
                    textFormat.Get(), rectF, brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
    }

    static EvaluatedCursorState MapCursorToCroppedViewport(
        const EvaluatedCursorState& srcCursor,
        uint32_t srcW,
        uint32_t srcH,
        const NormalizedRect2D& cropRect,
        const NormalizedRect2D& screenRectNorm,
        uint32_t canvasW,
        uint32_t canvasH) noexcept
    {
        EvaluatedCursorState mapped = srcCursor;
        if (srcW == 0u || srcH == 0u || canvasW == 0u || canvasH == 0u) return mapped;
        const double scaleFactor =
            (screenRectNorm.width * static_cast<double>(canvasW)) /
            std::max(1.0, cropRect.width * static_cast<double>(srcW));
        const NormalizedPoint2D srcNorm{
            static_cast<double>(srcCursor.x) / static_cast<double>(srcW),
            static_cast<double>(srcCursor.y) / static_cast<double>(srcH)};
        const PixelPoint2D dstPx = MapSourceNormalizedToCanvasPixel(
            srcNorm, cropRect, screenRectNorm, canvasW, canvasH);
        mapped.x = static_cast<float>(dstPx.x);
        mapped.y = static_cast<float>(dstPx.y);
        mapped.scale = static_cast<float>(std::clamp(static_cast<double>(srcCursor.scale) * scaleFactor, 0.2, 8.0));
        for (auto& click : mapped.activeClicks) {
            const NormalizedPoint2D cNorm{
                static_cast<double>(click.x) / static_cast<double>(srcW),
                static_cast<double>(click.y) / static_cast<double>(srcH)};
            const PixelPoint2D cPx = MapSourceNormalizedToCanvasPixel(
                cNorm, cropRect, screenRectNorm, canvasW, canvasH);
            click.x = static_cast<float>(cPx.x);
            click.y = static_cast<float>(cPx.y);
            click.radiusPx = static_cast<float>(std::max(4.0, static_cast<double>(click.radiusPx) * scaleFactor));
        }
        return mapped;
    }

    // ---------------------------------------------------------------------
    // v0.12 visual overlays: privacy masks (inside the card clip) and
    // B-Roll / sticker layers (before or after the warp).
    // ---------------------------------------------------------------------

    // Maps a source-pixel rect through the lossless crop into the card screen rect.
    static D2D1_RECT_F MapSourceRectToScreen(
        const PixelRect2D& screenRectPx,
        const NormalizedRect2D& crop,
        uint32_t sourceWidth,
        uint32_t sourceHeight,
        double sx0, double sy0, double sx1, double sy1) noexcept
    {
        const double cw = std::max(1e-9, crop.width);
        const double ch = std::max(1e-9, crop.height);
        const auto mx = [&](double sx) {
            const double u = sx / static_cast<double>(std::max<uint32_t>(1u, sourceWidth));
            return screenRectPx.left + (u - crop.left) / cw * screenRectPx.width;
        };
        const auto my = [&](double sy) {
            const double v = sy / static_cast<double>(std::max<uint32_t>(1u, sourceHeight));
            return screenRectPx.top + (v - crop.top) / ch * screenRectPx.height;
        };
        return D2D1::RectF(
            static_cast<float>(mx(sx0)), static_cast<float>(my(sy0)),
            static_cast<float>(mx(sx1)), static_cast<float>(my(sy1)));
    }

    static D2D1_RECT_F NormalizedToPixelRect(const NormalizedRect2D& r, const PixelRect2D& space) noexcept {
        return D2D1::RectF(
            static_cast<float>(space.left + r.left * space.width),
            static_cast<float>(space.top + r.top * space.height),
            static_cast<float>(space.left + r.Right() * space.width),
            static_cast<float>(space.top + r.Bottom() * space.height));
    }

    static const VisualBitmapRef* FindVisualBitmap(const std::vector<VisualBitmapRef>& list, const std::string& id) noexcept {
        for (const auto& b : list) {
            if (b.id == id) return &b;
        }
        return nullptr;
    }

    ErrorInfo UploadPrivacyPatch(const PrivacyPatch& p) {
        if (!scenePrivacyBitmap || privacyW != p.width || privacyH != p.height) {
            scenePrivacyBitmap.Reset();
            D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            HRESULT hr = d2dContext->CreateBitmap(D2D1::SizeU(p.width, p.height), nullptr, 0, &bp, &scenePrivacyBitmap);
            if (FAILED(hr) || !scenePrivacyBitmap) {
                privacyW = 0;
                privacyH = 0;
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建隐私模糊位图失败：" + FormatHResult(hr), hr);
            }
            privacyW = p.width;
            privacyH = p.height;
        }
        const D2D1_RECT_U r = D2D1::RectU(0, 0, p.width, p.height);
        HRESULT hr = scenePrivacyBitmap->CopyFromMemory(&r, p.bgra.data(), p.width * 4u);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "上传隐私模糊区域失败：" + FormatHResult(hr), hr);
        }
        return ErrorInfo::Success();
    }

    ErrorInfo UploadSpotlightMask(const SpotlightMask& mask) {
        if (!sceneSpotMaskBitmap || spotMaskW != mask.width || spotMaskH != mask.height) {
            sceneSpotBrush.Reset();
            sceneSpotMaskBitmap.Reset();
            D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_A8_UNORM, D2D1_ALPHA_MODE_STRAIGHT),
                96.0f, 96.0f);
            HRESULT hr = d2dContext->CreateBitmap(D2D1::SizeU(mask.width, mask.height), nullptr, 0, &bp, &sceneSpotMaskBitmap);
            if (FAILED(hr) || !sceneSpotMaskBitmap) {
                spotMaskW = 0;
                spotMaskH = 0;
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建聚光灯遮罩位图失败：" + FormatHResult(hr), hr);
            }
            spotMaskW = mask.width;
            spotMaskH = mask.height;
            const D2D1_BITMAP_BRUSH_PROPERTIES1 bbp = D2D1::BitmapBrushProperties1(
                D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_INTERPOLATION_MODE_LINEAR);
            hr = d2dContext->CreateBitmapBrush(sceneSpotMaskBitmap.Get(), &bbp, nullptr, &sceneSpotBrush);
            if (FAILED(hr) || !sceneSpotBrush) {
                sceneSpotMaskBitmap.Reset();
                spotMaskW = 0;
                spotMaskH = 0;
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建聚光灯画刷失败：" + FormatHResult(hr), hr);
            }
        }
        const D2D1_RECT_U r = D2D1::RectU(0, 0, mask.width, mask.height);
        HRESULT hr = sceneSpotMaskBitmap->CopyFromMemory(&r, mask.a8.data(), mask.width);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "上传聚光灯遮罩失败：" + FormatHResult(hr), hr);
        }
        return ErrorInfo::Success();
    }

    // Blur patches (CPU, source pixel space) + spotlight darkening layers.
    // Must be called inside an open D2D draw batch with the card clip pushed.
    ErrorInfo DrawPrivacyMasksD2D(const SceneCompositeRequest& req, const PixelRect2D& screenRectPx, const NormalizedRect2D& crop) {
        if (!req.visual.blurs.empty()) {
            privacyPatches.clear();
            BuildBlurPatches(req.visual, sceneSrcBgra.data(), req.sourceWidth, req.sourceHeight, privacyPatches);
            for (const PrivacyPatch& p : privacyPatches) {
                ErrorInfo pErr = UploadPrivacyPatch(p);
                if (!pErr.Ok()) return pErr;
                // Source rect is in the patch bitmap's own pixel space.
                const D2D1_RECT_F srcRect = D2D1::RectF(
                    0.0f, 0.0f, static_cast<float>(p.width), static_cast<float>(p.height));
                const double patchX1 = p.x + static_cast<double>(p.width);
                const double patchY1 = p.y + static_cast<double>(p.height);
                const D2D1_RECT_F destRect = MapSourceRectToScreen(
                    screenRectPx, crop, req.sourceWidth, req.sourceHeight, p.x, p.y, patchX1, patchY1);
                d2dContext->DrawBitmap(
                    scenePrivacyBitmap.Get(), destRect, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, &srcRect, nullptr);
            }
        }
        if (req.visual.spotlights.empty()) return ErrorInfo::Success();
        const D2D1_RECT_F screenRect = D2D1::RectF(
            static_cast<float>(screenRectPx.left), static_cast<float>(screenRectPx.top),
            static_cast<float>(screenRectPx.Right()), static_cast<float>(screenRectPx.Bottom()));
        for (const EvaluatedSpotlight& sp : req.visual.spotlights) {
            SpotlightMask mask;
            if (!BuildSpotlightMask(sp, req.sourceWidth, req.sourceHeight, mask) || mask.a8.empty()) continue;
            ErrorInfo mErr = UploadSpotlightMask(mask);
            if (!mErr.Ok()) return mErr;
            ComPtr<ID2D1SolidColorBrush> dimBrush;
            HRESULT hr = d2dContext->CreateSolidColorBrush(
                D2D1::ColorF(0.0f, 0.0f, 0.0f, static_cast<float>(std::clamp(sp.dimming * sp.fade, 0.0, 1.0))), &dimBrush);
            if (FAILED(hr) || !dimBrush) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建聚光灯画刷失败：" + FormatHResult(hr), hr);
            }
            // Brush space = mask pixels -> the screen image of the mask's source
            // rect [0, mw*ds] x [0, mh*ds] (through the lossless crop, exactly
            // like the blur patches), so the spotlight stays glued to the same
            // source position as the picture under crop / zoom / 3D.
            const double ds = (mask.sourcePxPerMaskPx > 0.0) ? mask.sourcePxPerMaskPx : 1.0;
            const D2D1_RECT_F mapped = MapSourceRectToScreen(
                screenRectPx, crop, req.sourceWidth, req.sourceHeight,
                0.0, 0.0, static_cast<double>(mask.width) * ds, static_cast<double>(mask.height) * ds);
            const float sx = static_cast<float>((static_cast<double>(mapped.right) - mapped.left) / static_cast<double>(std::max<uint32_t>(1u, mask.width)));
            const float sy = static_cast<float>((static_cast<double>(mapped.bottom) - mapped.top) / static_cast<double>(std::max<uint32_t>(1u, mask.height)));
            sceneSpotBrush->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy) * D2D1::Matrix3x2F::Translation(mapped.left, mapped.top));
            D2D1_LAYER_PARAMETERS1 lp{};
            lp.contentBounds = screenRect;
            lp.geometricMask = nullptr;
            lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
            lp.maskTransform = D2D1::Matrix3x2F::Identity();
            lp.opacity = 1.0f;
            lp.opacityBrush = sceneSpotBrush.Get();
            d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
            d2dContext->PushLayer(lp, nullptr);
            d2dContext->FillRectangle(screenRect, dimBrush.Get());
            d2dContext->PopLayer();
        }
        return ErrorInfo::Success();
    }

    // Reads back the canvas rect [x0,y0,x0+w,x0+h) of everything drawn so far
    // onto the current target in this pass (premultiplied BGRA, tightly packed).
    // Standard D2D/D3D11 interop: Flush() first so every pending D2D command
    // has reached the device, then copy the sub-rect into the staging texture.
    ErrorInfo ReadbackTargetRect(int x0, int y0, int w, int h, std::vector<uint8_t>& outBgra) {
        outBgra.clear();
        if (!d3dContext || !renderTargetTex || !stagingReadbackTex) return ErrorInfo::Success();
        if (w <= 0 || h <= 0) return ErrorInfo::Success();
        d2dContext->Flush();
        const D3D11_BOX box{
            static_cast<UINT>(x0), static_cast<UINT>(y0), 0u,
            static_cast<UINT>(x0 + w), static_cast<UINT>(y0 + h), 1u};
        d3dContext->CopySubresourceRegion(stagingReadbackTex.Get(), 0, 0u, 0u, 0u, renderTargetTex.Get(), 0, &box);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = d3dContext->Map(stagingReadbackTex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr) || !mapped.pData) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "贴纸背景回读失败：" + FormatHResult(hr), hr);
        }
        outBgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
        const uint8_t* src = static_cast<const uint8_t*>(mapped.pData);
        for (int y = 0; y < h; ++y) {
            std::memcpy(outBgra.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4u,
                        src + static_cast<size_t>(y) * mapped.RowPitch, static_cast<size_t>(w) * 4u);
        }
        d3dContext->Unmap(stagingReadbackTex.Get(), 0);
        return ErrorInfo::Success();
    }

    // Uploads a frosted-glass patch (same pattern as the privacy blur patch).
    ErrorInfo UploadBackdropPatch(const BackdropBlurPatch& p) {
        if (!sceneBackdropBitmap || backdropW != p.width || backdropH != p.height) {
            sceneBackdropBitmap.Reset();
            D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            HRESULT hr = d2dContext->CreateBitmap(D2D1::SizeU(p.width, p.height), nullptr, 0, &bp, &sceneBackdropBitmap);
            if (FAILED(hr) || !sceneBackdropBitmap) {
                backdropW = 0;
                backdropH = 0;
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建贴纸背景模糊位图失败：" + FormatHResult(hr), hr);
            }
            backdropW = p.width;
            backdropH = p.height;
        }
        const D2D1_RECT_U r = D2D1::RectU(0, 0, p.width, p.height);
        HRESULT hr = sceneBackdropBitmap->CopyFromMemory(&r, p.bgra.data(), p.width * 4u);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "上传贴纸背景模糊区域失败：" + FormatHResult(hr), hr);
        }
        return ErrorInfo::Success();
    }

    // GPU bitmap of a visual layer. Overlay video frames change every frame
    // (slot-indexed, always re-uploaded); sticker images are static and cached
    // by (pointer, size) with a tiny LRU.
    ErrorInfo EnsureVisualBitmap(const VisualBitmapRef& ref, bool premultiplied, size_t slotIndex, ID2D1Bitmap1** outBitmap) {
        *outBitmap = nullptr;
        if (!ref.bgra || ref.width < 1u || ref.height < 1u) return ErrorInfo::Success();
        if (!premultiplied) {
            if (overlayBitmaps.size() <= slotIndex) overlayBitmaps.resize(slotIndex + 1);
            ComPtr<ID2D1Bitmap1>& slot = overlayBitmaps[slotIndex];
            if (!slot) {
                D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                    96.0f, 96.0f);
                HRESULT hr = d2dContext->CreateBitmap(D2D1::SizeU(ref.width, ref.height), nullptr, 0, &bp, &slot);
                if (FAILED(hr) || !slot) {
                    return ErrorInfo::Make(ErrorCode::Direct3DError, "创建画中画位图失败：" + FormatHResult(hr), hr);
                }
            } else {
                const D2D1_SIZE_U sz = slot->GetPixelSize();
                if (sz.width != ref.width || sz.height != ref.height) {
                    slot.Reset();
                    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                        D2D1_BITMAP_OPTIONS_NONE,
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                        96.0f, 96.0f);
                    HRESULT hr = d2dContext->CreateBitmap(D2D1::SizeU(ref.width, ref.height), nullptr, 0, &bp, &slot);
                    if (FAILED(hr) || !slot) {
                        return ErrorInfo::Make(ErrorCode::Direct3DError, "创建画中画位图失败：" + FormatHResult(hr), hr);
                    }
                }
            }
            const D2D1_RECT_U r = D2D1::RectU(0, 0, ref.width, ref.height);
            HRESULT hr = slot->CopyFromMemory(&r, ref.bgra, ref.width * 4u);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "上传画中画帧失败：" + FormatHResult(hr), hr);
            }
            *outBitmap = slot.Get();
            return ErrorInfo::Success();
        }
        ++stickerUseCounter;
        for (auto& e : stickerBitmaps) {
            // Identity first: a non-zero serial matches only the same load; the
            // pointer+size key is the fallback for refs without an asset cookie.
            const bool sameImage = (ref.serial != 0) ? (e.serial == ref.serial)
                                                     : (e.serial == 0 && e.src == ref.bgra);
            if (sameImage && e.w == ref.width && e.h == ref.height && e.bitmap) {
                e.lastUse = stickerUseCounter;
                *outBitmap = e.bitmap.Get();
                return ErrorInfo::Success();
            }
        }
        StickerBitmapEntry entry;
        entry.src = ref.bgra;
        entry.serial = ref.serial;
        entry.w = ref.width;
        entry.h = ref.height;
        entry.lastUse = stickerUseCounter;
        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        HRESULT hr = d2dContext->CreateBitmap(D2D1::SizeU(ref.width, ref.height), nullptr, 0, &bp, &entry.bitmap);
        if (FAILED(hr) || !entry.bitmap) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "创建贴纸位图失败：" + FormatHResult(hr), hr);
        }
        const D2D1_RECT_U r = D2D1::RectU(0, 0, ref.width, ref.height);
        hr = entry.bitmap->CopyFromMemory(&r, ref.bgra, ref.width * 4u);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "上传贴纸图像失败：" + FormatHResult(hr), hr);
        }
        constexpr size_t kMaxStickerBitmaps = 16;
        if (stickerBitmaps.size() >= kMaxStickerBitmaps) {
            auto lru = std::min_element(stickerBitmaps.begin(), stickerBitmaps.end(),
                [](const StickerBitmapEntry& a, const StickerBitmapEntry& b) { return a.lastUse < b.lastUse; });
            stickerBitmaps.erase(lru);
        }
        stickerBitmaps.push_back(std::move(entry));
        *outBitmap = stickerBitmaps.back().bitmap.Get();
        return ErrorInfo::Success();
    }

    // v0.14: uploads one premultiplied HTML motion layer (canvas-sized, new
    // pixels every frame) into its slot bitmap.
    ErrorInfo EnsureHtmlBitmap(const HtmlLayerBitmapRef& ref, size_t slotIndex, ID2D1Bitmap1** outBitmap) {
        *outBitmap = nullptr;
        if (!ref.bgra || ref.width < 1u || ref.height < 1u) return ErrorInfo::Success();
        if (htmlBitmaps.size() <= slotIndex) htmlBitmaps.resize(slotIndex + 1);
        ComPtr<ID2D1Bitmap1>& slot = htmlBitmaps[slotIndex];
        bool reuse = static_cast<bool>(slot);
        if (reuse) {
            const D2D1_SIZE_U sz = slot->GetPixelSize();
            reuse = (sz.width == ref.width && sz.height == ref.height);
        }
        if (!reuse) {
            slot.Reset();
            D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            HRESULT hr = d2dContext->CreateBitmap(D2D1::SizeU(ref.width, ref.height), nullptr, 0, &bp, &slot);
            if (FAILED(hr) || !slot) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建 HTML 动效位图失败：" + FormatHResult(hr), hr);
            }
        }
        const D2D1_RECT_U r = D2D1::RectU(0, 0, ref.width, ref.height);
        HRESULT hr = slot->CopyFromMemory(&r, ref.bgra, ref.width * 4u);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "上传 HTML 动效帧失败：" + FormatHResult(hr), hr);
        }
        *outBitmap = slot.Get();
        return ErrorInfo::Success();
    }

    // v0.14: draws the HTML motion layers (full canvas, premultiplied, opacity
    // = layer alpha) and -- when requested -- the camera picture inside the
    // active layer's camera slot (rounded clip, aspect-fill) underneath them,
    // so the template's slot frame borders overlay the picture.
    ErrorInfo DrawHtmlLayersD2D(const SceneCompositeRequest& req, uint32_t w, uint32_t h) {
        if (req.htmlLayers.empty()) return ErrorInfo::Success();
        size_t slotIndex = 0;
        for (const HtmlLayerBitmapRef& layer : req.htmlLayers) {
            if (!layer.bgra || layer.alpha <= 1e-4) continue;
            ID2D1Bitmap1* bitmap = nullptr;
            ErrorInfo bmErr = EnsureHtmlBitmap(layer, slotIndex++, &bitmap);
            if (!bmErr.Ok()) return bmErr;
            if (!bitmap) continue;
            const float alpha = static_cast<float>(std::clamp(layer.alpha, 0.0, 1.0));
            d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
            d2dContext->DrawBitmap(
                bitmap,
                D2D1::RectF(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)),
                alpha,
                D2D1_INTERPOLATION_MODE_LINEAR,
                nullptr,
                nullptr);
        }
        return ErrorInfo::Success();
    }

    ErrorInfo DrawCameraIntoHtmlSlot(const SceneCompositeRequest& req, uint32_t w, uint32_t h) {
        if (!req.cameraBgra || req.cameraWidth < 2u || req.cameraHeight < 2u) return ErrorInfo::Success();
        ErrorInfo camErr = EnsureCameraBitmap(
            req.cameraBgra, req.cameraWidth, req.cameraHeight, req.scene.cameraGeometry.mirrorHorizontal);
        if (!camErr.Ok()) return camErr;
        if (!cameraBitmap) return ErrorInfo::Success();
        const NormalizedRect2D& nr = req.htmlCameraSlotRect;
        const float sx = static_cast<float>(w), sy = static_cast<float>(h);
        D2D1_RECT_F dest = D2D1::RectF(
            static_cast<float>(nr.left) * sx, static_cast<float>(nr.top) * sy,
            static_cast<float>(nr.Right()) * sx, static_cast<float>(nr.Bottom()) * sy);
        if (dest.right - dest.left < 2.0f || dest.bottom - dest.top < 2.0f) return ErrorInfo::Success();
        const float radius = std::clamp(static_cast<float>(req.htmlCameraSlotRadius), 0.0f, 0.5f) *
            std::min(dest.right - dest.left, dest.bottom - dest.top);
        ComPtr<ID2D1RoundedRectangleGeometry> geom;
        HRESULT hr = d2dFactory->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(dest, radius, radius), &geom);
        D2D1_LAYER_PARAMETERS1 lp{};
        lp.contentBounds = D2D1::InfiniteRect();
        lp.geometricMask = SUCCEEDED(hr) ? geom.Get() : nullptr;
        lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
        lp.maskTransform = D2D1::Matrix3x2F::Identity();
        lp.opacity = 1.0f;
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->PushLayer(lp, nullptr);
        const CropRectF cover = ComputeCoverCropRect(cameraW, cameraH,
            static_cast<uint32_t>(dest.right - dest.left), static_cast<uint32_t>(dest.bottom - dest.top));
        const D2D1_RECT_F src = D2D1::RectF(cover.x, cover.y, cover.x + cover.width, cover.y + cover.height);
        d2dContext->DrawBitmap(cameraBitmap.Get(), dest, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, &src, nullptr);
        d2dContext->PopLayer();
        return ErrorInfo::Success();
    }

    // Draws one visual layer (overlay video or sticker) into `destRect`.
    ErrorInfo DrawVisualLayerD2D(
        const EvaluatedVisualLayer& layer,
        const VisualBitmapRef& bmp,
        const D2D1_RECT_F& destRect,
        uint32_t canvasW,
        uint32_t canvasH,
        double alphaScale,
        size_t slotIndex)
    {
        const float alpha = static_cast<float>(std::clamp(layer.alpha * layer.visibility * alphaScale, 0.0, 1.0));
        const float dw = destRect.right - destRect.left;
        const float dh = destRect.bottom - destRect.top;
        if (alpha <= 1e-4f || dw < 0.5f || dh < 0.5f) return ErrorInfo::Success();

        const StickerClip* sticker = layer.sticker;
        const OverlayVideoClip* overlay = layer.overlay;

        // Local space: rect centred at the origin, then scale/flip, rotate, translate.
        const float cx = (destRect.left + destRect.right) * 0.5f + static_cast<float>(layer.animOffsetX) * static_cast<float>(canvasW);
        const float cy = (destRect.top + destRect.bottom) * 0.5f + static_cast<float>(layer.animOffsetY) * static_cast<float>(canvasH);
        const float scaleX = std::max(0.001f, static_cast<float>(layer.animScale * layer.flipScaleX));
        const float scaleY = std::max(0.001f, static_cast<float>(layer.animScale));
        const double rad = layer.rotationDeg * 3.14159265358979323846 / 180.0;
        const float cosR = static_cast<float>(std::cos(rad));
        const float sinR = static_cast<float>(std::sin(rad));
        const D2D1::Matrix3x2F xf = D2D1::Matrix3x2F(scaleX * cosR, scaleX * sinR, -scaleY * sinR, scaleY * cosR, cx, cy);
        const D2D1_RECT_F localRect = D2D1::RectF(-dw * 0.5f, -dh * 0.5f, dw * 0.5f, dh * 0.5f);

        // Mask geometry (local space).
        double radiusFrac = 0.0;
        bool ellipse = false;
        if (sticker) radiusFrac = sticker->cornerRadius;
        if (overlay) {
            switch (overlay->mask) {
                case OverlayMaskShape::Rounded: radiusFrac = overlay->maskCornerRadius; break;
                case OverlayMaskShape::Circle: ellipse = true; break;
                case OverlayMaskShape::Rect: break;
            }
        }
        const float minSide = std::min(dw, dh);
        // cornerRadius in [0, 1] = fraction of half the shorter side (1 = full
        // capsule). Same definition as the editor's selection box.
        const float radius = std::clamp(
            static_cast<float>(LayerCornerRadiusPx(radiusFrac, static_cast<double>(dw), static_cast<double>(dh))),
            0.0f, minSide * 0.5f);
        const D2D1_ROUNDED_RECT localRR = D2D1::RoundedRect(localRect, radius, radius);

        ComPtr<ID2D1Geometry> maskGeom;
        ComPtr<ID2D1TransformedGeometry> transformedMask;
        bool haveMask = false;
        if (ellipse) {
            ComPtr<ID2D1EllipseGeometry> eg;
            if (SUCCEEDED(d2dFactory->CreateEllipseGeometry(
                    D2D1::Ellipse(D2D1::Point2F(0.0f, 0.0f), minSide * 0.5f, minSide * 0.5f), &eg)) && eg) {
                maskGeom = eg;
            }
        } else if (radius > 0.25f) {
            ComPtr<ID2D1RoundedRectangleGeometry> rg;
            if (SUCCEEDED(d2dFactory->CreateRoundedRectangleGeometry(localRR, &rg)) && rg) {
                maskGeom = rg;
            }
        } else {
            ComPtr<ID2D1RectangleGeometry> rct;
            if (SUCCEEDED(d2dFactory->CreateRectangleGeometry(localRect, &rct)) && rct) {
                maskGeom = rct;
            }
        }
        if (maskGeom) {
            if (SUCCEEDED(d2dFactory->CreateTransformedGeometry(maskGeom.Get(), xf, &transformedMask)) && transformedMask) {
                haveMask = true;
            }
        }

        // Frosted-glass backdrop: read back what is already under the sticker
        // (its transformed bounding box plus the blur support), blur it on the
        // CPU with the same 3-pass box blur as the privacy regions, and upload
        // it as a patch that is drawn 1:1 inside the sticker's masked layer.
        // Taken before the shadow and before the clip layer so the read-back
        // lands on a clean D2D/D3D11 interop point and never contains the
        // sticker's own shadow. Preview and export share this exact path.
        D2D1_RECT_F backdropRect = D2D1::RectF(0, 0, 0, 0);
        if (sticker && sticker->backdropBlur > 1e-3) {
            d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
            const D2D1_POINT_2F corners[4] = {
                xf.TransformPoint(D2D1::Point2F(localRect.left, localRect.top)),
                xf.TransformPoint(D2D1::Point2F(localRect.right, localRect.top)),
                xf.TransformPoint(D2D1::Point2F(localRect.left, localRect.bottom)),
                xf.TransformPoint(D2D1::Point2F(localRect.right, localRect.bottom))};
            float minCxf = corners[0].x, maxCxf = corners[0].x, minCyf = corners[0].y, maxCyf = corners[0].y;
            for (int i = 1; i < 4; ++i) {
                minCxf = std::min(minCxf, corners[i].x);
                maxCxf = std::max(maxCxf, corners[i].x);
                minCyf = std::min(minCyf, corners[i].y);
                maxCyf = std::max(maxCyf, corners[i].y);
            }
            const int cw = static_cast<int>(canvasW);
            const int ch = static_cast<int>(canvasH);
            int ox0 = std::clamp(static_cast<int>(std::floor(minCxf)) - 2, 0, cw);
            int oy0 = std::clamp(static_cast<int>(std::floor(minCyf)) - 2, 0, ch);
            int ox1 = std::clamp(static_cast<int>(std::ceil(maxCxf)) + 2, 0, cw);
            int oy1 = std::clamp(static_cast<int>(std::ceil(maxCyf)) + 2, 0, ch);
            const double blurRadius = std::clamp(sticker->backdropBlur, 0.0, 1.0) * kVisualBackdropMaxRadiusRatio * static_cast<double>(canvasH);
            const int pad = std::max(1, static_cast<int>(std::ceil(blurRadius * 3.0)));
            int rx0 = std::max(0, ox0 - pad), ry0 = std::max(0, oy0 - pad);
            int rx1 = std::min(cw, ox1 + pad), ry1 = std::min(ch, oy1 + pad);
            if (ox1 > ox0 && oy1 > oy0 && rx1 > rx0 && ry1 > ry0 && blurRadius >= 0.35) {
                ErrorInfo rErr = ReadbackTargetRect(rx0, ry0, rx1 - rx0, ry1 - ry0, backdropRoiBgra);
                if (!rErr.Ok()) {
                    d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
                    return rErr;
                }
                BackdropBlurPatch patch;
                if (!backdropRoiBgra.empty() &&
                    BlurBackdropRegion(backdropRoiBgra.data(), static_cast<uint32_t>(rx1 - rx0), static_cast<uint32_t>(ry1 - ry0),
                                       ox0 - rx0, oy0 - ry0, ox1 - rx0, oy1 - ry0, blurRadius, patch)) {
                    ErrorInfo uErr = UploadBackdropPatch(patch);
                    if (!uErr.Ok()) {
                        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
                        return uErr;
                    }
                    backdropRect = D2D1::RectF(
                        static_cast<float>(ox0), static_cast<float>(oy0), static_cast<float>(ox1), static_cast<float>(oy1));
                }
            }
        }

        // Soft drop shadow (stickers), rotated with the layer.
        if (sticker && sticker->shadow > 1e-3) {
            ComPtr<ID2D1SolidColorBrush> shadowBrush;
            if (SUCCEEDED(d2dContext->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0), &shadowBrush)) && shadowBrush) {
                d2dContext->SetTransform(xf);
                const float intensity = static_cast<float>(std::clamp(sticker->shadow, 0.0, 1.0));
                for (int k = 4; k >= 1; --k) {
                    const float expand = intensity * 22.0f * (static_cast<float>(k) / 4.0f);
                    shadowBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, intensity * alpha * (0.22f / static_cast<float>(k))));
                    const D2D1_ROUNDED_RECT sr = D2D1::RoundedRect(
                        D2D1::RectF(localRect.left - expand, localRect.top - expand + 3.0f,
                                    localRect.right + expand, localRect.bottom + expand + 3.0f),
                        radius + expand * 0.5f, radius + expand * 0.5f);
                    d2dContext->FillRoundedRectangle(sr, shadowBrush.Get());
                }
                d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
            }
        }

        // Clip layer with the (rotated) mask; opacity applies to the whole layer.
        D2D1_LAYER_PARAMETERS1 lp{};
        lp.contentBounds = D2D1::InfiniteRect();
        lp.geometricMask = haveMask ? transformedMask.Get() : nullptr;
        lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
        lp.maskTransform = D2D1::Matrix3x2F::Identity();
        lp.opacity = alpha;
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->PushLayer(lp, nullptr);

        // Frosted-glass backdrop: the blurred patch, drawn 1:1 (canvas pixels)
        // inside the sticker's masked layer so it is confined to the sticker.
        if (sticker && sticker->backdropBlur > 1e-3 && sceneBackdropBitmap && backdropRect.right > backdropRect.left) {
            d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
            d2dContext->DrawBitmap(
                sceneBackdropBitmap.Get(), backdropRect, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
        }

        d2dContext->SetTransform(xf);
        if (bmp.bgra) {
            ID2D1Bitmap1* bitmap = nullptr;
            ErrorInfo bmErr = EnsureVisualBitmap(bmp, bmp.premultiplied, slotIndex, &bitmap);
            if (!bmErr.Ok()) {
                d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
                d2dContext->PopLayer();
                return bmErr;
            }
            if (bitmap) {
                d2dContext->DrawBitmap(bitmap, localRect, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
            }
        }
        if (sticker && sticker->strokeWidth > 0.05 && (sticker->strokeColorRgba & 0xFFu) > 0u) {
            ComPtr<ID2D1SolidColorBrush> strokeBrush;
            if (SUCCEEDED(d2dContext->CreateSolidColorBrush(ColorFromRgba(sticker->strokeColorRgba), &strokeBrush)) && strokeBrush) {
                d2dContext->DrawRoundedRectangle(localRR, strokeBrush.Get(), static_cast<float>(sticker->strokeWidth));
            }
        }
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->PopLayer();
        return ErrorInfo::Success();
    }

    // Draws every visual layer with followMotion == `preWarp` in z-order.
    ErrorInfo DrawVisualLayersD2D(
        const SceneCompositeRequest& req,
        bool preWarp,
        const PixelRect2D& screenRectPx,
        const NormalizedRect2D& crop,
        uint32_t canvasW,
        uint32_t canvasH)
    {
        const PixelRect2D canvasRect{0.0, 0.0, static_cast<double>(canvasW), static_cast<double>(canvasH)};
        size_t overlaySlot = 0;
        for (const EvaluatedVisualLayer& layer : req.visual.layers) {
            if (layer.followMotion != preWarp) continue;
            VisualBitmapRef bmp;
            bmp.premultiplied = (layer.sticker != nullptr);
            if (layer.sticker) {
                const VisualBitmapRef* found = FindVisualBitmap(req.stickerImages, layer.id);
                if (found) bmp = *found;
            } else {
                const VisualBitmapRef* found = FindVisualBitmap(req.overlayFrames, layer.id);
                if (found) bmp = *found;
            }
            const size_t slot = overlaySlot++;
            // A missing sticker/overlay bitmap still draws the stroke / frosted backdrop.
            const D2D1_RECT_F destRect = preWarp
                ? MapSourceRectToScreen(screenRectPx, crop, req.sourceWidth, req.sourceHeight,
                      layer.rect.left * req.sourceWidth, layer.rect.top * req.sourceHeight,
                      layer.rect.Right() * req.sourceWidth, layer.rect.Bottom() * req.sourceHeight)
                : NormalizedToPixelRect(layer.rect, canvasRect);
            ErrorInfo lErr = DrawVisualLayerD2D(layer, bmp, destRect, canvasW, canvasH, 1.0, slot);
            if (!lErr.Ok()) return lErr;
        }
        return ErrorInfo::Success();
    }

    void DrawPostCameraLayerD2D(
        const EvaluatedCameraGeometry& geom,
        const OpeningElementState& openingCam,
        double opacityScale = 1.0)
    {
        if (!cameraBitmap || !geom.visible || geom.rectPx.width < 4.0 || geom.rectPx.height < 4.0) return;
        const float cw = static_cast<float>(width);
        const float ch = static_cast<float>(height);
        const float openScale = openingCam.enabled ? std::clamp(static_cast<float>(openingCam.scale), 0.01f, 4.0f) : 1.0f;
        const float openAlpha = openingCam.enabled ? std::clamp(static_cast<float>(openingCam.alpha), 0.0f, 1.0f) : 1.0f;
        const float offX = openingCam.enabled ? std::clamp(static_cast<float>(openingCam.offsetX), -2.0f, 2.0f) * cw : 0.0f;
        const float offY = openingCam.enabled ? std::clamp(static_cast<float>(openingCam.offsetY), -2.0f, 2.0f) * ch : 0.0f;
        const float finalOpacity = std::clamp(static_cast<float>(geom.opacity * opacityScale) * openAlpha, 0.0f, 1.0f);
        if (finalOpacity <= 1e-4f) return;

        const float cx = static_cast<float>(geom.rectPx.CenterX()) + offX;
        const float cy = static_cast<float>(geom.rectPx.CenterY()) + offY;
        const float rw = static_cast<float>(geom.rectPx.width) * openScale;
        const float rh = static_cast<float>(geom.rectPx.height) * openScale;
        const float left = cx - rw * 0.5f;
        const float top = cy - rh * 0.5f;
        const float radius = std::min(
            std::min(rw, rh) * 0.5f,
            static_cast<float>(geom.effectiveCornerRadiusPx) * openScale);

        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(left, top, left + rw, top + rh), radius, radius);

        // Soft drop shadow beneath camera PiP
        if (geom.shadowIntensity > 1e-3 && rw < cw - 2.0f) {
            ComPtr<ID2D1SolidColorBrush> shadowBrush;
            if (SUCCEEDED(d2dContext->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0), &shadowBrush)) && shadowBrush) {
                for (int layer = 3; layer >= 1; --layer) {
                    const float expand = static_cast<float>(layer) * 4.5f;
                    const float a = static_cast<float>(geom.shadowIntensity) * finalOpacity * (0.14f / static_cast<float>(layer));
                    shadowBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, a));
                    const D2D1_ROUNDED_RECT sr = D2D1::RoundedRect(
                        D2D1::RectF(left - expand, top - expand + 4.0f, left + rw + expand, top + rh + expand + 4.0f),
                        radius + expand * 0.5f, radius + expand * 0.5f);
                    d2dContext->FillRoundedRectangle(sr, shadowBrush.Get());
                }
            }
        }

        // Clipped rounded-rectangle camera feed with in-mask pan/zoom UV crop
        ComPtr<ID2D1RoundedRectangleGeometry> maskGeom;
        if (FAILED(d2dFactory->CreateRoundedRectangleGeometry(rr, &maskGeom)) || !maskGeom) return;

        D2D1_LAYER_PARAMETERS1 lp{};
        lp.contentBounds = D2D1::InfiniteRect();
        lp.geometricMask = maskGeom.Get();
        lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
        lp.maskTransform = D2D1::Matrix3x2F::Identity();
        lp.opacity = 1.0f;
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->PushLayer(lp, nullptr);

        // If mirrored horizontally on upload, mirror UV X span as well so panX stays intuitive.
        const double uvL = geom.mirrorHorizontal ? (1.0 - geom.sourceUvRect.Right()) : geom.sourceUvRect.left;
        const double uvR = geom.mirrorHorizontal ? (1.0 - geom.sourceUvRect.left) : geom.sourceUvRect.Right();
        const D2D1_RECT_F srcRect = D2D1::RectF(
            static_cast<float>(std::clamp(uvL, 0.0, 1.0) * cameraW),
            static_cast<float>(std::clamp(geom.sourceUvRect.top, 0.0, 1.0) * cameraH),
            static_cast<float>(std::clamp(uvR, 0.0, 1.0) * cameraW),
            static_cast<float>(std::clamp(geom.sourceUvRect.Bottom(), 0.0, 1.0) * cameraH));

        d2dContext->DrawBitmap(
            cameraBitmap.Get(),
            D2D1::RectF(left, top, left + rw, top + rh),
            finalOpacity,
            D2D1_INTERPOLATION_MODE_LINEAR,
            &srcRect,
            nullptr);
        d2dContext->PopLayer();

        if (geom.borderWidthPx > 0.0 && (geom.borderColorRgba & 0xFFu) > 0u) {
            ComPtr<ID2D1SolidColorBrush> borderBrush;
            if (SUCCEEDED(d2dContext->CreateSolidColorBrush(
                    ColorFromRgba(geom.borderColorRgba, finalOpacity), &borderBrush)) && borderBrush) {
                d2dContext->DrawRoundedRectangle(rr, borderBrush.Get(), static_cast<float>(geom.borderWidthPx));
            }
        }
    }

    ErrorInfo RenderSceneFrame(const SceneCompositeRequest& req) {
        const uint32_t w = req.canvasWidth;
        const uint32_t h = req.canvasHeight;
        ErrorInfo szErr = EnsureSize(w, h);
        if (!szErr.Ok()) return szErr;
        const int ss = (req.motion.motionActive && req.supersample == 2) ? 2 : 1;
        ErrorInfo mrErr = EnsureMotionResources(ss);
        if (!mrErr.Ok()) return mrErr;

        // 1. Render background layer (primary + optional cross-cut blend + optional blur).
        ErrorInfo bgErr = RenderSingleBackgroundBgra(
            w, h, req.scene.background, req.scene.backgroundEnabled, req.timelineSec,
            req.wallpaperBgra, req.wallpaperWidth, req.wallpaperHeight, sceneBgBgra);
        if (!bgErr.Ok()) return bgErr;

        if (req.scene.hasSecondaryBackground &&
            req.scene.secondaryBackgroundWeight > 1e-4 &&
            req.scene.secondaryBackgroundWeight < 1.0 - 1e-4) {
            ErrorInfo bg2Err = RenderSingleBackgroundBgra(
                w, h, req.scene.secondaryBackground, true, req.timelineSec,
                req.secondaryWallpaperBgra, req.secondaryWallpaperWidth, req.secondaryWallpaperHeight, sceneBgBgra2);
            if (bg2Err.Ok() && sceneBgBgra2.size() == sceneBgBgra.size()) {
                const float alpha = static_cast<float>(std::clamp(req.scene.secondaryBackgroundWeight, 0.0, 1.0));
                const float inv = 1.0f - alpha;
                for (size_t i = 0; i < sceneBgBgra.size(); i += 4u) {
                    sceneBgBgra[i + 0u] = ClampByte(static_cast<int>(std::lround(sceneBgBgra[i + 0u] * inv + sceneBgBgra2[i + 0u] * alpha)));
                    sceneBgBgra[i + 1u] = ClampByte(static_cast<int>(std::lround(sceneBgBgra[i + 1u] * inv + sceneBgBgra2[i + 1u] * alpha)));
                    sceneBgBgra[i + 2u] = ClampByte(static_cast<int>(std::lround(sceneBgBgra[i + 2u] * inv + sceneBgBgra2[i + 2u] * alpha)));
                    sceneBgBgra[i + 3u] = 255u;
                }
            }
        }
        if (req.scene.backgroundEnabled && req.scene.card.backgroundBlurRadiusPx > 0.5) {
            ApplyFastBlurBgra(sceneBgBgra, w, h, req.scene.card.backgroundBlurRadiusPx);
        }

        if (!sceneBgBitmap) {
            D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                96.0f, 96.0f);
            HRESULT hr = d2dContext->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, &bp, &sceneBgBitmap);
            if (FAILED(hr) || !sceneBgBitmap) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "创建场景背景位图失败：" + FormatHResult(hr), hr);
            }
        }
        {
            const D2D1_RECT_U bgRect = D2D1::RectU(0, 0, w, h);
            HRESULT hr = sceneBgBitmap->CopyFromMemory(&bgRect, sceneBgBgra.data(), w * 4u);
            if (FAILED(hr)) {
                return ErrorInfo::Make(ErrorCode::Direct3DError, "上传场景背景至 GPU 失败：" + FormatHResult(hr), hr);
            }
        }

        // 2. Render cropped screen + source-aligned cursor/clicks + card + mockup onto transparent targetBitmap.
        EvaluatedCardGeometry cardGeom{};
        EvaluatedMockupLayout mockupLayout{};
        PixelRect2D screenRectPx{0.0, 0.0, static_cast<double>(w), static_cast<double>(h)};
        const bool drawMockupBeforeWarp =
            (req.scene.mockup.preset != MockupPreset::None) &&
            (req.scene.mockupFollow3dMotion || !req.motion.motionActive);
        const bool drawMockupAfterWarp =
            (req.scene.mockup.preset != MockupPreset::None) && !drawMockupBeforeWarp;

        d2dContext->SetTarget(targetBitmap.Get());
        d2dContext->SetDpi(96.0f, 96.0f);
        d2dContext->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        d2dContext->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->BeginDraw();
        d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        NormalizedRect2D crop{};   // lossless crop of the source frame (full frame when no source)
        if (!req.blackFrame && req.sourceNv12 && req.sourceWidth >= 2u && req.sourceHeight >= 2u) {
            ConvertNv12ToBgraBt709(req.sourceNv12, req.sourceWidth, req.sourceHeight, sceneSrcBgra);
            if (!sceneSourceBitmap || sceneSrcW != req.sourceWidth || sceneSrcH != req.sourceHeight) {
                sceneSourceBitmap.Reset();
                D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                    96.0f, 96.0f);
                HRESULT hr = d2dContext->CreateBitmap(
                    D2D1::SizeU(req.sourceWidth, req.sourceHeight), nullptr, 0, &bp, &sceneSourceBitmap);
                if (FAILED(hr) || !sceneSourceBitmap) {
                    d2dContext->EndDraw();
                    d2dContext->SetTarget(nullptr);
                    return ErrorInfo::Make(ErrorCode::Direct3DError, "创建源画面位图失败：" + FormatHResult(hr), hr);
                }
                sceneSrcW = req.sourceWidth;
                sceneSrcH = req.sourceHeight;
            }
            const D2D1_RECT_U srcCopy = D2D1::RectU(0, 0, req.sourceWidth, req.sourceHeight);
            HRESULT hr = sceneSourceBitmap->CopyFromMemory(&srcCopy, sceneSrcBgra.data(), req.sourceWidth * 4u);
            if (FAILED(hr)) {
                d2dContext->EndDraw();
                d2dContext->SetTarget(nullptr);
                return ErrorInfo::Make(ErrorCode::Direct3DError, "上传源画面至 GPU 失败：" + FormatHResult(hr), hr);
            }

            // crop -> card -> mockup -> shrink-to-fit: one shared definition
            // with the editor's monitor mapping (EvaluateSceneScreenLayout).
            const SceneScreenLayout layout = EvaluateSceneScreenLayout(
                w, h, req.sourceWidth, req.sourceHeight, true, req.scene.cropRect, req.scene.card, req.scene.mockup);
            crop = layout.crop;
            cardGeom = layout.card;
            mockupLayout = layout.mockup;
            screenRectPx = layout.screenRectPx;
            const PixelRect2D outerRectPx = layout.outerRectPx;
            const double outerRadius = layout.outerRadiusPx;
            const double screenRadius = layout.screenRadiusPx;

            // Card drop shadow
            if (cardGeom.effectiveShadowAlpha > 1e-3 && cardGeom.effectiveShadowBlurPx > 0.5) {
                ComPtr<ID2D1SolidColorBrush> shBrush;
                if (SUCCEEDED(d2dContext->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0), &shBrush)) && shBrush) {
                    constexpr int kLayers = 4;
                    for (int k = kLayers; k >= 1; --k) {
                        const float frac = static_cast<float>(k) / static_cast<float>(kLayers);
                        const float expand = static_cast<float>(cardGeom.effectiveShadowBlurPx) * 0.35f * frac;
                        const float alpha = static_cast<float>(cardGeom.effectiveShadowAlpha) * (0.24f / static_cast<float>(k));
                        shBrush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, alpha));
                        const D2D1_ROUNDED_RECT sr = D2D1::RoundedRect(
                            D2D1::RectF(
                                static_cast<float>(outerRectPx.left) - expand,
                                static_cast<float>(outerRectPx.top + cardGeom.effectiveShadowOffsetYPx) - expand,
                                static_cast<float>(outerRectPx.Right()) + expand,
                                static_cast<float>(outerRectPx.Bottom() + cardGeom.effectiveShadowOffsetYPx) + expand),
                            static_cast<float>(outerRadius) + expand * 0.4f,
                            static_cast<float>(outerRadius) + expand * 0.4f);
                        d2dContext->FillRoundedRectangle(sr, shBrush.Get());
                    }
                }
            }

            // Mockup chrome (behind/around screen)
            if (drawMockupBeforeWarp) {
                DrawMockupVectorSceneOnD2D(mockupLayout.vectorScene);
            }

            // Rounded-rect clipped screen content + mapped cursor & clicks
            const D2D1_ROUNDED_RECT screenRR = D2D1::RoundedRect(
                D2D1::RectF(
                    static_cast<float>(screenRectPx.left),
                    static_cast<float>(screenRectPx.top),
                    static_cast<float>(screenRectPx.Right()),
                    static_cast<float>(screenRectPx.Bottom())),
                static_cast<float>(screenRadius),
                static_cast<float>(screenRadius));
            ComPtr<ID2D1RoundedRectangleGeometry> screenClipGeom;
            bool pushedClip = false;
            if (screenRadius > 0.25 &&
                SUCCEEDED(d2dFactory->CreateRoundedRectangleGeometry(screenRR, &screenClipGeom)) &&
                screenClipGeom) {
                D2D1_LAYER_PARAMETERS1 lp{};
                lp.contentBounds = D2D1::InfiniteRect();
                lp.geometricMask = screenClipGeom.Get();
                lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
                lp.maskTransform = D2D1::Matrix3x2F::Identity();
                lp.opacity = 1.0f;
                d2dContext->PushLayer(lp, nullptr);
                pushedClip = true;
            } else {
                d2dContext->PushAxisAlignedClip(screenRR.rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            }

            const D2D1_RECT_F srcCropF = D2D1::RectF(
                static_cast<float>(crop.left * req.sourceWidth),
                static_cast<float>(crop.top * req.sourceHeight),
                static_cast<float>(crop.Right() * req.sourceWidth),
                static_cast<float>(crop.Bottom() * req.sourceHeight));
            d2dContext->DrawBitmap(
                sceneSourceBitmap.Get(),
                screenRR.rect,
                1.0f,
                D2D1_INTERPOLATION_MODE_LINEAR,
                &srcCropF,
                nullptr);

            // v0.12 privacy masks: CPU blur patches + spotlight darkening in
            // source pixel space, mapped through the same crop (so they follow
            // zoom / 3D warp like the screen content). Cursor stays on top.
            if (req.visual.active && (!req.visual.blurs.empty() || !req.visual.spotlights.empty())) {
                ErrorInfo pvErr = DrawPrivacyMasksD2D(req, screenRectPx, crop);
                if (!pvErr.Ok()) {
                    d2dContext->EndDraw();
                    d2dContext->SetTarget(nullptr);
                    return pvErr;
                }
            }

            const NormalizedRect2D screenNorm{
                screenRectPx.left / static_cast<double>(w),
                screenRectPx.top / static_cast<double>(h),
                screenRectPx.width / static_cast<double>(w),
                screenRectPx.height / static_cast<double>(h)};
            const EvaluatedCursorState mappedCursor = req.cursorInSourcePixels
                ? MapCursorToCroppedViewport(
                      req.frame.cursor, req.sourceWidth, req.sourceHeight, crop, screenNorm, w, h)
                : req.frame.cursor;
            DrawClickEffects(d2dContext.Get(), mappedCursor.activeClicks);
            DrawVectorCursor(d2dFactory.Get(), d2dContext.Get(), mappedCursor);

            // v0.12 source-space overlays / stickers (followMotion): drawn inside
            // the card clip so they are warped together with the screen.
            if (req.visual.active && !req.visual.layers.empty()) {
                bool anyPreWarp = false;
                for (const auto& layer : req.visual.layers) {
                    if (layer.followMotion) { anyPreWarp = true; break; }
                }
                if (anyPreWarp) {
                    ErrorInfo lvErr = DrawVisualLayersD2D(req, true, screenRectPx, crop, w, h);
                    if (!lvErr.Ok()) {
                        d2dContext->EndDraw();
                        d2dContext->SetTarget(nullptr);
                        return lvErr;
                    }
                }
            }

            if (pushedClip) {
                d2dContext->PopLayer();
            } else {
                d2dContext->PopAxisAlignedClip();
            }

            // Card border stroke (when no mockup overrides the border)
            if (req.scene.mockup.preset == MockupPreset::None &&
                cardGeom.outerStrokeSpec.strokeWidthPx > 0.0 &&
                (cardGeom.outerStrokeSpec.strokeColorRgba & 0xFFu) > 0u) {
                ComPtr<ID2D1SolidColorBrush> borderBrush;
                if (SUCCEEDED(d2dContext->CreateSolidColorBrush(
                        ColorFromRgba(cardGeom.outerStrokeSpec.strokeColorRgba), &borderBrush)) && borderBrush) {
                    d2dContext->DrawRoundedRectangle(
                        screenRR, borderBrush.Get(), static_cast<float>(cardGeom.outerStrokeSpec.strokeWidthPx));
                }
            }
        }

        HRESULT hr = d2dContext->EndDraw();
        d2dContext->SetTarget(nullptr);
        d3dContext->OMSetRenderTargets(0, nullptr, nullptr);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "场景卡片层渲染失败：" + FormatHResult(hr), hr);
        }

        // Snapshot card+mockup+screen layer into motionInputTex (and poster if requested).
        d3dContext->CopyResource(motionInputTex.Get(), renderTargetTex.Get());
        if (req.capturePoster) {
            d3dContext->CopyResource(posterTex.Get(), renderTargetTex.Get());
            hasPoster = true;
        }

        // 3. Draw background onto renderTargetTex first.
        d2dContext->SetTarget(targetBitmap.Get());
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->BeginDraw();
        d2dContext->DrawBitmap(
            sceneBgBitmap.Get(),
            D2D1::RectF(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)));
        hr = d2dContext->EndDraw();
        d2dContext->SetTarget(nullptr);
        d3dContext->OMSetRenderTargets(0, nullptr, nullptr);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "绘制场景背景失败：" + FormatHResult(hr), hr);
        }

        // 4. Composite card+mockup layer over background (warped if v0.9 motion is active, else identity).
        const float invW = 1.0f / static_cast<float>(w);
        const float invH = 1.0f / static_cast<float>(h);
        MotionConstantBuffer cb{};
        int n = 1;
        double vignette = 0.0;
        double dof = 0.0;
        // v0.12 "hide layers below": canvas-aligned stickers may fade the card.
        const double cardAlpha = req.visual.active ? std::clamp(req.visual.cardVisibility, 0.0, 1.0) : 1.0;
        if (req.motion.motionActive && !req.motion.subframes.empty()) {
            const size_t frameCount = req.motion.subframes.size();
            n = static_cast<int>(std::max<size_t>(1, std::min<size_t>(8, frameCount)));
            MotionEvalContext viewCtx{};
            viewCtx.canvasWidth = w;
            viewCtx.canvasHeight = h;
            viewCtx.letterbox = FittedRect{
                static_cast<int32_t>(std::lround(screenRectPx.left)),
                static_cast<int32_t>(std::lround(screenRectPx.top)),
                static_cast<int32_t>(std::lround(screenRectPx.Right())),
                static_cast<int32_t>(std::lround(screenRectPx.Bottom()))};
            // When background is visible, tilt the card+mockup cleanly over the background
            // without forcing full-canvas overscan.
            const bool overscan3d = !req.scene.backgroundEnabled && (req.scene.mockup.preset == MockupPreset::None);
            for (int k = 0; k < n; ++k) {
                const MotionViewState& view = req.motion.subframes[static_cast<size_t>(
                    std::min<int>(k, static_cast<int>(frameCount) - 1))];
                MotionHomographyInput in{};
                in.canvasWidth = w;
                in.canvasHeight = h;
                in.viewport = ComputeMotionViewport(view, viewCtx);
                in.pitchDeg = view.pitchDeg;
                in.yawDeg = view.yawDeg;
                in.rollDeg = view.rollDeg;
                in.perspective = view.perspective;
                in.screenScale = view.screenScale;
                in.screenOffsetX = view.screenOffsetX;
                in.screenOffsetY = view.screenOffsetY;
                in.screenPitchDeg = view.screenPitchDeg;
                in.screenYawDeg = view.screenYawDeg;
                in.screenRollDeg = view.screenRollDeg;
                in.screenPerspective = view.screenPerspective;
                const Mat3 forward = BuildScreenPose(in, nullptr, overscan3d);
                Mat3 inverse{};
                if (!Mat3Invert(forward, inverse)) inverse = Mat3Identity();
                const float alpha = static_cast<float>(std::clamp(view.screenAlpha * cardAlpha, 0.0, 1.0));
                for (int r = 0; r < 3; ++r) {
                    cb.h[k * 3 + r][0] = static_cast<float>(inverse.m[r * 3 + 0]);
                    cb.h[k * 3 + r][1] = static_cast<float>(inverse.m[r * 3 + 1]);
                    cb.h[k * 3 + r][2] = static_cast<float>(inverse.m[r * 3 + 2]);
                    cb.h[k * 3 + r][3] = (r == 0) ? alpha : 0.0f;
                }
                vignette = std::max(vignette, view.vignette);
                dof = std::max(dof, view.dof);
            }
            if (!hardwareAccelerated) dof = 0.0;
        } else {
            cb.h[0][0] = 1.0f; cb.h[0][1] = 0.0f; cb.h[0][2] = 0.0f; cb.h[0][3] = static_cast<float>(cardAlpha);
            cb.h[1][0] = 0.0f; cb.h[1][1] = 1.0f; cb.h[1][2] = 0.0f; cb.h[1][3] = 0.0f;
            cb.h[2][0] = 0.0f; cb.h[2][1] = 0.0f; cb.h[2][2] = 1.0f; cb.h[2][3] = 0.0f;
        }

        cb.size[0] = invW;
        cb.size[1] = invH;
        cb.size[2] = 1.0f;
        cb.size[3] = static_cast<float>(n);
        cb.params[0] = static_cast<float>(std::clamp(vignette, 0.0, 1.0));
        cb.params[1] = static_cast<float>(std::clamp(dof, 0.0, 1.0));
        cb.params[2] = kDofMaxRadiusTexels;
        cb.params[3] = 2.0f; // Premultiplied RGBA source composited over background
        cb.canvas[0] = static_cast<float>(w);
        cb.canvas[1] = static_cast<float>(h);
        cb.canvas[2] = static_cast<float>(w) * 0.5f;
        cb.canvas[3] = static_cast<float>(h) * 0.5f;
        d3dContext->UpdateSubresource(motionCb.Get(), 0, nullptr, &cb, 0, 0);

        d3dContext->IASetInputLayout(nullptr);
        d3dContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3dContext->VSSetShader(motionVs.Get(), nullptr, 0);
        ID3D11Buffer* cbPtr = motionCb.Get();
        d3dContext->VSSetConstantBuffers(0, 1, &cbPtr);
        d3dContext->PSSetShader(warpPs.Get(), nullptr, 0);
        d3dContext->PSSetConstantBuffers(0, 1, &cbPtr);
        ID3D11SamplerState* samplerPtr = motionSampler.Get();
        d3dContext->PSSetSamplers(0, 1, &samplerPtr);
        d3dContext->RSSetState(motionRasterizer.Get());
        ID3D11ShaderResourceView* inputSrv = motionInputSrv.Get();
        d3dContext->PSSetShaderResources(0, 1, &inputSrv);
        d3dContext->OMSetBlendState(blendPremultiplied.Get(), nullptr, 0xffffffffu);

        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<FLOAT>(w);
        vp.Height = static_cast<FLOAT>(h);
        vp.MaxDepth = 1.0f;
        d3dContext->RSSetViewports(1, &vp);
        ID3D11RenderTargetView* rtv = renderTargetView.Get();
        d3dContext->OMSetRenderTargets(1, &rtv, nullptr);
        d3dContext->Draw(3, 0);

        // Optional opening poster decal
        if (req.motion.poster.enabled && hasPoster && req.motion.poster.alpha > 0.0) {
            const MotionHomography hp = ComputePosterHomography(w, h, req.motion.poster);
            std::memset(cb.h, 0, sizeof(cb.h));
            for (int r = 0; r < 3; ++r) {
                cb.h[r][0] = static_cast<float>(hp.m[r * 3 + 0]);
                cb.h[r][1] = static_cast<float>(hp.m[r * 3 + 1]);
                cb.h[r][2] = static_cast<float>(hp.m[r * 3 + 2]);
            }
            cb.h[0][3] = static_cast<float>(std::clamp(req.motion.poster.alpha, 0.0, 1.0));
            cb.size[2] = 1.0f;
            cb.size[3] = 1.0f;
            cb.params[0] = 0.0f;
            cb.params[1] = 0.0f;
            cb.params[2] = 0.0f;
            cb.params[3] = 2.0f;
            d3dContext->UpdateSubresource(motionCb.Get(), 0, nullptr, &cb, 0, 0);
            ID3D11ShaderResourceView* posterSrvPtr = posterSrv.Get();
            d3dContext->PSSetShaderResources(0, 1, &posterSrvPtr);
            d3dContext->Draw(3, 0);
        }

        ID3D11ShaderResourceView* nullSrv = nullptr;
        d3dContext->PSSetShaderResources(0, 1, &nullSrv);
        d3dContext->OMSetRenderTargets(0, nullptr, nullptr);

        // 5. Static mockup (if follow3dMotion == false), post-production camera (with HLSL beauty), and key hints.
        d2dContext->SetTarget(targetBitmap.Get());
        d2dContext->SetDpi(96.0f, 96.0f);
        d2dContext->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        d2dContext->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->BeginDraw();

        if (drawMockupAfterWarp && cardAlpha > 1e-3) {
            // The static mockup is not part of the warped card layer, so apply
            // the "hide layers below" card visibility here as well.
            if (cardAlpha < 1.0 - 1e-6) {
                D2D1_LAYER_PARAMETERS1 lp{};
                lp.contentBounds = D2D1::InfiniteRect();
                lp.geometricMask = nullptr;
                lp.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
                lp.maskTransform = D2D1::Matrix3x2F::Identity();
                lp.opacity = static_cast<float>(cardAlpha);
                d2dContext->PushLayer(lp, nullptr);
                DrawMockupVectorSceneOnD2D(mockupLayout.vectorScene);
                d2dContext->PopLayer();
            } else {
                DrawMockupVectorSceneOnD2D(mockupLayout.vectorScene);
            }
        }

        // v0.12 canvas-aligned overlays / stickers (default: below the camera PiP).
        const bool visualLayersActive = req.visual.active && !req.visual.layers.empty();
        if (visualLayersActive && !req.visual.overlaysAboveCamera) {
            ErrorInfo lvErr = DrawVisualLayersD2D(req, false, screenRectPx, crop, w, h);
            if (!lvErr.Ok()) {
                d2dContext->EndDraw();
                d2dContext->SetTarget(nullptr);
                return lvErr;
            }
        }

        // v0.14: with an HTML layer carrying a visible camera slot the camera
        // picture goes INSIDE that slot (under the template, so the slot frame
        // borders it) instead of the scene camera post geometry.
        const bool cameraIntoHtmlSlot = req.htmlCameraSlotActive && req.drawCamera && req.cameraBgra &&
            req.cameraWidth >= 2u && req.cameraHeight >= 2u && !req.htmlLayers.empty();

        if (req.drawCamera && req.cameraBgra && req.cameraWidth >= 2u && req.cameraHeight >= 2u &&
            req.scene.cameraGeometry.visible && !cameraIntoHtmlSlot) {
            const uint8_t* camSrc = req.cameraBgra;
            if (req.scene.beauty.enabled &&
                (req.scene.beauty.smoothStrength > 1e-4f || req.scene.beauty.brightenStrength > 1e-4f)) {
                if (!beautyGpuTried) {
                    beautyGpuTried = true;
                    beautyGpuProcessor.Initialize(!hardwareAccelerated);
                }
                ErrorInfo bErr{};
                if (beautyGpuProcessor.IsInitialized()) {
                    bErr = beautyGpuProcessor.ProcessBgra(
                        req.cameraBgra, req.cameraWidth, req.cameraHeight, req.scene.beauty, sceneBeautyBgra);
                } else {
                    bErr = ApplyCameraBeautyCpu(
                        req.cameraBgra, req.cameraWidth, req.cameraHeight, req.scene.beauty, sceneBeautyBgra);
                }
                if (bErr.Ok() && sceneBeautyBgra.size() == static_cast<size_t>(req.cameraWidth) * req.cameraHeight * 4u) {
                    camSrc = sceneBeautyBgra.data();
                }
            }
            ErrorInfo camErr = EnsureCameraBitmap(
                camSrc, req.cameraWidth, req.cameraHeight, req.scene.cameraGeometry.mirrorHorizontal);
            if (!camErr.Ok()) {
                d2dContext->EndDraw();
                d2dContext->SetTarget(nullptr);
                return camErr;
            }
            DrawPostCameraLayerD2D(
                req.scene.cameraGeometry, req.motion.camera,
                req.visual.active ? std::clamp(req.visual.cameraVisibility, 0.0, 1.0) : 1.0);
        }

        // v0.12 canvas-aligned layers above the camera (overlaysAboveCamera).
        if (visualLayersActive && req.visual.overlaysAboveCamera) {
            ErrorInfo lvErr = DrawVisualLayersD2D(req, false, screenRectPx, crop, w, h);
            if (!lvErr.Ok()) {
                d2dContext->EndDraw();
                d2dContext->SetTarget(nullptr);
                return lvErr;
            }
        }

        // v0.14 HTML motion layers (camera slot picture first, then the
        // templates: transition layer, overlay lanes).
        if (cameraIntoHtmlSlot) {
            ErrorInfo slotErr = DrawCameraIntoHtmlSlot(req, w, h);
            if (!slotErr.Ok()) {
                d2dContext->EndDraw();
                d2dContext->SetTarget(nullptr);
                return slotErr;
            }
        }
        if (!req.htmlLayers.empty()) {
            ErrorInfo htmlErr = DrawHtmlLayersD2D(req, w, h);
            if (!htmlErr.Ok()) {
                d2dContext->EndDraw();
                d2dContext->SetTarget(nullptr);
                return htmlErr;
            }
        }

        DrawKeyHintCapsules(d2dContext.Get(), dwriteFactory.Get(), w, h, req.frame.keyHints, req.settings);
        DrawSubtitleOverlay(d2dContext.Get(), dwriteFactory.Get(), w, h, req.frame.subtitle);
        hr = d2dContext->EndDraw();
        d2dContext->SetTarget(nullptr);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "场景前景层渲染失败：" + FormatHResult(hr), hr);
        }

        // 6. Readback BGRA and/or NV12.
        if (req.outBgra) {
            ErrorInfo rbErr = ReadbackBgra(*req.outBgra);
            if (!rbErr.Ok()) return rbErr;
            if (req.outNv12) {
                ConvertBgraToNv12Bt709(req.outBgra->data(), w, h, req.outNv12);
            }
        } else if (req.outNv12) {
            ErrorInfo rbErr = ReadbackBgra(scratchBgra);
            if (!rbErr.Ok()) return rbErr;
            ConvertBgraToNv12Bt709(scratchBgra.data(), w, h, req.outNv12);
        }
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
// v0.9 camera-motion compositing
// ---------------------------------------------------------------------------

MotionQuality ResolveMotionQuality(bool hardwareAccelerated, const MotionTrack& track) noexcept {
    MotionQuality q{};
    if (hardwareAccelerated) {
        // 2x supersampling only when neither multi-sample effect is on (they
        // average several samples per pixel already); 4 sub-frames with DoF.
        const bool blur = track.motionBlur.enabled;
        const bool dof = track.dof.enabled;
        q.supersample = (!blur && !dof) ? 2 : 1;
        q.maxSubframes = dof ? 4 : kMotionMaxMotionBlurSubframes;
        q.allowDof = true;
    } else {
        // WARP: no supersampling, at most 2 sub-frames, no depth of field.
        q.supersample = 1;
        q.maxSubframes = 2;
        q.allowDof = false;
    }
    return q;
}

bool MotionHomography::Apply(double x, double y, double& outX, double& outY) const noexcept {
    return Mat3Apply(ToMat3(*this), x, y, outX, outY);
}

MotionHomography MotionHomography::Inverse() const noexcept {
    Mat3 inv{};
    if (!Mat3Invert(ToMat3(*this), inv)) return MotionHomography{};
    return ToMotionHomography(inv);
}

MotionHomography ComputeMotionHomography(
    const MotionHomographyInput& input,
    double* outOverscan) noexcept {
    const Mat3 forward = BuildScreenPose(input, outOverscan);
    Mat3 inverse{};
    if (!Mat3Invert(forward, inverse)) return MotionHomography{};
    return ToMotionHomography(inverse);
}

MotionHomography ComputePosterHomography(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    const PosterElementState& poster) noexcept {
    const double w = static_cast<double>(canvasWidth);
    const double h = static_cast<double>(canvasHeight);
    const double cx = w * 0.5;
    const double cy = h * 0.5;
    Mat3 forward = Mat3Mul(
        Mat3Translate(poster.offsetX * w, poster.offsetY * h),
        Mat3Translate(cx, cy));
    forward = Mat3Mul(forward, Mat3Scale(std::max(1e-6, poster.scale)));
    if (!IsNeutralPose(poster.pitchDeg, poster.yawDeg, 0.0, poster.perspective)) {
        const Mat3 R = RotationMatrix(poster.pitchDeg, poster.yawDeg, 0.0);
        forward = Mat3Mul(forward, PoseHomography(R, poster.perspective, canvasWidth));
    }
    forward = Mat3Mul(forward, Mat3Translate(-cx, -cy));
    Mat3 inverse{};
    if (!Mat3Invert(forward, inverse)) return MotionHomography{};
    return ToMotionHomography(inverse);
}

void ConvertPlanarNv12ToBgraBt709(
    const uint8_t* yPlane,
    const uint8_t* uvPlane,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outBgra)
{
    outBgra.clear();
    if (!yPlane || !uvPlane || width < 2 || height < 2) return;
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

ErrorInfo SharedFrameCompositor::CompositeMotionFrame(const MotionCompositeRequest& request) {
    if (!request.nv12Data || request.width < 2 || request.height < 2
        || (request.width & 1u) != 0 || (request.height & 1u) != 0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "运镜输入 NV12 帧无效。");
    }
    const uint64_t needed = static_cast<uint64_t>(request.width) * request.height
                          + static_cast<uint64_t>(request.width) * (request.height / 2u);
    if (static_cast<uint64_t>(request.nv12Bytes) < needed) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "运镜输入 NV12 缓冲长度不足。");
    }
    if (request.motion.subframes.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "运镜帧状态为空。");
    }
    if (request.drawCameraPip && request.cameraBgra && (request.cameraWidth & 1u) != 0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "摄像头帧宽度必须为偶数。");
    }
    return impl_->RenderMotionFrame(request);
}

ErrorInfo SharedFrameCompositor::CompositeSceneFrame(const SceneCompositeRequest& request) {
    if (request.canvasWidth < 2u || request.canvasHeight < 2u ||
        (request.canvasWidth & 1u) != 0u || (request.canvasHeight & 1u) != 0u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "场景合成输出画布尺寸必须为 >=2 的偶数。");
    }
    if (!request.outNv12 && !request.outBgra) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "场景合成必须提供 outNv12 或 outBgra 输出缓冲。");
    }
    if (request.outNv12) {
        const uint64_t neededOut = static_cast<uint64_t>(request.canvasWidth) * request.canvasHeight
                                 + static_cast<uint64_t>(request.canvasWidth) * (request.canvasHeight / 2u);
        if (static_cast<uint64_t>(request.outNv12Bytes) < neededOut) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "场景合成输出 NV12 缓冲长度不足。");
        }
    }
    if (!request.blackFrame && request.sourceNv12) {
        if (request.sourceWidth < 2u || request.sourceHeight < 2u ||
            (request.sourceWidth & 1u) != 0u || (request.sourceHeight & 1u) != 0u) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "场景合成源画面 NV12 尺寸无效。");
        }
        const uint64_t neededSrc = static_cast<uint64_t>(request.sourceWidth) * request.sourceHeight
                                 + static_cast<uint64_t>(request.sourceWidth) * (request.sourceHeight / 2u);
        if (static_cast<uint64_t>(request.sourceNv12Bytes) < neededSrc) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "场景合成源画面 NV12 缓冲长度不足。");
        }
    }
    return impl_->RenderSceneFrame(request);
}

bool SharedFrameCompositor::HasPoster() const noexcept {
    return impl_->hasPoster;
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

ErrorInfo LoadImageFileToBgra(
    const std::string& imagePathUtf8,
    uint32_t& outWidth,
    uint32_t& outHeight,
    std::vector<uint8_t>& outBgra)
{
    return LoadPngToBgraBuffer(imagePathUtf8, outWidth, outHeight, outBgra);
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

    // Persistent NV12 scrub decoder (one MF Source Reader per session; sequential
    // forward steps + recent-frame ring instead of a full re-decode per frame).
    Nv12ScrubDecoder decoder;

    // Base frame cache so parameter slider drags don't re-convert the NV12 frame.
    int64_t cachedBaseTsHns = -1;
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
    impl_->decoder.Close();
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
    impl_->cachedBaseTsHns = -1;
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

    // The persistent reader is opened once per session so the first scrub does
    // not pay the MF Source Reader start-up (~1.5-20 ms) inside the render.
    ErrorInfo decErr = impl_->decoder.Open(screenPath, cancelFlag);
    if (!decErr.Ok()) return decErr;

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
    impl_->decoder.Close();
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
    impl_->cachedBaseTsHns = -1;
}

bool ProjectPreviewSession::IsOpen() const noexcept { return impl_->open.load(); }
bool ProjectPreviewSession::HasMouseEvents() const noexcept { return impl_->hasMouseEvents.load(); }
bool ProjectPreviewSession::HasKeyEvents() const noexcept { return impl_->hasKeyEvents.load(); }
bool ProjectPreviewSession::HasBakedCursorTrack() const noexcept { return impl_->hasBakedCursor.load(); }
double ProjectPreviewSession::DurationSec() const noexcept { return impl_->durationSec.load(); }
ProjectPreviewDecodeStats ProjectPreviewSession::DecodeStats() const {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    const Nv12ScrubDecoder::Statistics& s = impl_->decoder.Stats();
    ProjectPreviewDecodeStats out{};
    out.readerCreates = s.readerCreates;
    out.seeks = s.seeks;
    out.framesDecoded = s.framesDecoded;
    out.ringHits = s.ringHits;
    out.endBackOffs = s.endBackOffs;
    out.frameIntervalHns = impl_->decoder.FrameIntervalHns();
    out.ringCapacity = static_cast<uint32_t>(impl_->decoder.RingCapacity());
    out.seekUs = s.seekUs;
    out.readUs = s.readUs;
    out.normalizeUs = s.normalizeUs;
    return out;
}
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

    // Fetch the base frame from the persistent scrub decoder (sequential step /
    // ring hit / seek) and convert NV12 -> BGRA only when the selected frame
    // actually changed (parameter drags reuse the cached BGRA base frame).
    {
        Nv12ScrubDecoder::Frame base{};
        ErrorInfo decErr = impl_->decoder.Decode(clampedTime, base, cancelFlag);
        if (!decErr.Ok()) {
            res.cancelled = (decErr.code == ErrorCode::Cancelled);
            res.error = decErr;
            return res;
        }
        if (impl_->cachedBaseTsHns != base.timestampHns ||
            impl_->baseWidth != base.width || impl_->baseHeight != base.height ||
            impl_->cachedBaseBgra.empty()) {
            ConvertNv12ToBgraBt709Paired(base.nv12, base.width, base.height, impl_->cachedBaseBgra);
            impl_->baseWidth = base.width;
            impl_->baseHeight = base.height;
            impl_->baseWidthAtomic.store(impl_->baseWidth);
            impl_->baseHeightAtomic.store(impl_->baseHeight);
            impl_->cachedBaseTsHns = base.timestampHns;
        }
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

namespace frame_compositor_test {

bool Nv12ToBgraConversionsMatchForTest(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outReference)
{
    outReference.clear();
    if (!nv12 || width < 2 || height < 2) return false;
    std::vector<uint8_t> paired;
    ConvertNv12ToBgraBt709(nv12, width, height, outReference);
    ConvertNv12ToBgraBt709Paired(nv12, width, height, paired);
    return outReference.size() == paired.size() && outReference == paired;
}

} // namespace frame_compositor_test

void ConvertNv12FrameToBgra(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outBgra)
{
    outBgra.clear();
    if (!nv12 || width < 2 || height < 2) return;
    ConvertNv12ToBgraBt709Paired(nv12, width, height, outBgra);
}

} // namespace mortalsc
