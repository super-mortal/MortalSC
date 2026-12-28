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
