#include "pch.h"
#include "AppIcon.h"
#include "mortalsc/logger.h"

#include <d2d1.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace mortalsc::ui {

namespace {

struct Rgba {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 0.0f;
};

inline Rgba BlendOver(const Rgba& dst, const Rgba& src) {
    const float outA = src.a + dst.a * (1.0f - src.a);
    if (outA <= 1e-5f) return Rgba{};
    return Rgba{
        (src.r * src.a + dst.r * dst.a * (1.0f - src.a)) / outA,
        (src.g * src.a + dst.g * dst.a * (1.0f - src.a)) / outA,
        (src.b * src.a + dst.b * dst.a * (1.0f - src.a)) / outA,
        outA
    };
}

inline float SdfRoundedBox(float px, float py, float halfW, float halfH, float radius) {
    const float qx = std::fabs(px) - halfW + radius;
    const float qy = std::fabs(py) - halfH + radius;
    const float outX = std::max(qx, 0.0f);
    const float outY = std::max(qy, 0.0f);
    return std::sqrt(outX * outX + outY * outY) + std::min(std::max(qx, qy), 0.0f) - radius;
}

inline float SdfCircle(float px, float py, float cx, float cy, float r) {
    const float dx = px - cx;
    const float dy = py - cy;
    return std::sqrt(dx * dx + dy * dy) - r;
}

inline float Coverage(float sdf, float aaWidth) {
    return std::clamp(0.5f - sdf / aaWidth, 0.0f, 1.0f);
}

Rgba SampleMortalSCIcon(float u, float v, IconVisualState state) {
    // u, v in [-1, 1]
    const float aa = 0.04f;
    Rgba col{};

    // Dark charcoal rounded squircle base (#151922 -> #1F2533 subtle diagonal gradient)
    const float baseSdf = SdfRoundedBox(u, v, 0.90f, 0.90f, 0.28f);
    const float baseCov = Coverage(baseSdf, aa);
    if (baseCov > 0.0f) {
        const float grad = std::clamp((u + v + 2.0f) * 0.25f, 0.0f, 1.0f);
        Rgba bg{
            0.09f + 0.05f * grad,
            0.11f + 0.05f * grad,
            0.15f + 0.07f * grad,
            baseCov
        };
        col = BlendOver(col, bg);

        // Subtle warm orange border ring
        const float borderCov = Coverage(std::fabs(baseSdf + 0.035f) - 0.035f, aa);
        if (borderCov > 0.0f) {
            Rgba ring{0.976f, 0.451f, 0.086f, borderCov * 0.72f * baseCov};
            col = BlendOver(col, ring);
        }
    }

    // Outer geometric lens ring (white / soft warm tint)
    const float outerRingSdf = std::fabs(SdfCircle(u, v, 0.0f, 0.0f, 0.48f)) - 0.075f;
    const float outerRingCov = Coverage(outerRingSdf, aa);
    if (outerRingCov > 0.0f) {
        Rgba ringCol{0.95f, 0.96f, 0.98f, outerRingCov * 0.94f};
        col = BlendOver(col, ringCol);
    }

    // Center record aperture dot — color reflects state
    Rgba centerColor{0.976f, 0.451f, 0.086f, 1.0f}; // Warm Orange #F97316
    if (state == IconVisualState::Recording) {
        centerColor = Rgba{0.937f, 0.267f, 0.267f, 1.0f}; // Recording Red #EF4444
    } else if (state == IconVisualState::Paused) {
        centerColor = Rgba{0.961f, 0.620f, 0.043f, 1.0f}; // Paused Amber #F59E0B
    }

    if (state == IconVisualState::Paused) {
        // Two crisp vertical pause bars inside lens
        const float bar1 = SdfRoundedBox(u + 0.12f, v, 0.065f, 0.21f, 0.03f);
        const float bar2 = SdfRoundedBox(u - 0.12f, v, 0.065f, 0.21f, 0.03f);
        const float barCov = Coverage(std::min(bar1, bar2), aa);
        if (barCov > 0.0f) {
            col = BlendOver(col, Rgba{centerColor.r, centerColor.g, centerColor.b, barCov});
        }
    } else {
        const float dotSdf = SdfCircle(u, v, 0.0f, 0.0f, 0.24f);
        const float dotCov = Coverage(dotSdf, aa);
        if (dotCov > 0.0f) {
            col = BlendOver(col, Rgba{centerColor.r, centerColor.g, centerColor.b, dotCov});
        }
    }

    // Corner status indicator badge when recording/paused
    if (state == IconVisualState::Recording || state == IconVisualState::Paused) {
        const float badgeBg = SdfCircle(u, v, 0.62f, 0.62f, 0.28f);
        const float badgeBgCov = Coverage(badgeBg, aa);
        if (badgeBgCov > 0.0f) {
            col = BlendOver(col, Rgba{0.08f, 0.09f, 0.12f, badgeBgCov});
        }
        const float badgeDot = SdfCircle(u, v, 0.62f, 0.62f, 0.19f);
        const float badgeDotCov = Coverage(badgeDot, aa);
        if (badgeDotCov > 0.0f) {
            col = BlendOver(col, Rgba{centerColor.r, centerColor.g, centerColor.b, badgeDotCov});
        }
    }

    return col;
}

} // namespace

HICON CreateMortalSCIcon(int sizePx, IconVisualState state) {
    sizePx = std::clamp(sizePx, 16, 256);

    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = sizePx;
    bi.bV5Height = -sizePx; // top-down DIB
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP colorBmp = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!colorBmp || !bits) {
        if (colorBmp) DeleteObject(colorBmp);
        return nullptr;
    }

    auto* pixels = static_cast<uint32_t*>(bits);
    // 2x2 supersampling per pixel for smooth edges
    constexpr int kSub = 2;
    for (int y = 0; y < sizePx; ++y) {
        for (int x = 0; x < sizePx; ++x) {
            float accR = 0.0f, accG = 0.0f, accB = 0.0f, accA = 0.0f;
            for (int sy = 0; sy < kSub; ++sy) {
                for (int sx = 0; sx < kSub; ++sx) {
                    const float fx = (static_cast<float>(x) + (sx + 0.5f) / kSub) / static_cast<float>(sizePx);
                    const float fy = (static_cast<float>(y) + (sy + 0.5f) / kSub) / static_cast<float>(sizePx);
                    const float u = fx * 2.0f - 1.0f;
                    const float v = fy * 2.0f - 1.0f;
                    Rgba s = SampleMortalSCIcon(u, v, state);
                    accR += s.r * s.a;
                    accG += s.g * s.a;
                    accB += s.b * s.a;
                    accA += s.a;
                }
            }
            const float inv = 1.0f / static_cast<float>(kSub * kSub);
            const float a = std::clamp(accA * inv, 0.0f, 1.0f);
            // Premultiplied BGRA works cleanly with CreateIconIndirect on Windows 10/11
            const uint32_t ba = static_cast<uint32_t>(std::lround(a * 255.0f));
            const uint32_t br = static_cast<uint32_t>(std::lround(std::clamp(accR * inv, 0.0f, 1.0f) * 255.0f));
            const uint32_t bg = static_cast<uint32_t>(std::lround(std::clamp(accG * inv, 0.0f, 1.0f) * 255.0f));
            const uint32_t bb = static_cast<uint32_t>(std::lround(std::clamp(accB * inv, 0.0f, 1.0f) * 255.0f));
            pixels[y * sizePx + x] = (ba << 24) | (br << 16) | (bg << 8) | bb;
        }
    }

    HBITMAP maskBmp = CreateBitmap(sizePx, sizePx, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = colorBmp;
    ii.hbmMask = maskBmp;
    HICON icon = CreateIconIndirect(&ii);

    DeleteObject(colorBmp);
    DeleteObject(maskBmp);
    return icon;
}

bool ExcludeWindowFromCapture(HWND hwnd, const char* windowTag) {
    if (!hwnd || !IsWindow(hwnd)) {
        return false;
    }
    const BOOL ok = SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    const std::string tag = windowTag ? windowTag : "window";
    if (ok) {
        mortalsc::LogInfo("SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) succeeded for " + tag);
    } else {
        mortalsc::LogWarn("SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) failed for " + tag +
                          " (GetLastError=" + std::to_string(GetLastError()) + ")");
    }
    return ok != FALSE;
}

bool PickFolderDialog(HWND ownerHwnd, const std::wstring& title, const std::wstring& initialDir, std::wstring& outFolderPath) {
    ComPtr<IFileOpenDialog> dialog;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
    if (FAILED(hr) || !dialog) {
        return false;
    }

    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options))) {
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    if (!title.empty()) {
        dialog->SetTitle(title.c_str());
    }

    if (!initialDir.empty()) {
        ComPtr<IShellItem> initItem;
        if (SUCCEEDED(SHCreateItemFromParsingName(initialDir.c_str(), nullptr, IID_PPV_ARGS(&initItem))) && initItem) {
            dialog->SetFolder(initItem.Get());
        }
    }

    hr = dialog->Show(ownerHwnd);
    if (FAILED(hr)) {
        return false;
    }

    ComPtr<IShellItem> resultItem;
    if (FAILED(dialog->GetResult(&resultItem)) || !resultItem) {
        return false;
    }

    PWSTR pszPath = nullptr;
    if (SUCCEEDED(resultItem->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
        outFolderPath = pszPath;
        CoTaskMemFree(pszPath);
        return true;
    }
    return false;
}

bool ShellOpenPath(const std::wstring& path) {
    if (path.empty()) return false;
    HINSTANCE res = ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(res) > 32;
}

bool RevealFileInExplorer(const std::wstring& filePath) {
    if (filePath.empty()) return false;
    const std::wstring args = L"/select,\"" + filePath + L"\"";
    HINSTANCE res = ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(res) > 32;
}

bool MoveFileToRecycleBin(HWND ownerHwnd, const std::wstring& filePath) {
    if (filePath.empty()) return false;
    // SHFileOperation requires double-null-terminated string
    std::wstring doubleNull = filePath;
    doubleNull.push_back(L'\0');
    doubleNull.push_back(L'\0');

    SHFILEOPSTRUCTW op{};
    op.hwnd = ownerHwnd;
    op.wFunc = FO_DELETE;
    op.pFrom = doubleNull.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

namespace
{
    // Per-process Direct2D/WIC surface for the onboarding halo. The animation runs
    // on a 16 ms timer, so the factories, the WIC bitmap and the render target are
    // created once and reused for every frame (only a size change recreates them).
    // Intentionally leaked: COM / D2D objects must outlive the XAML teardown.
    struct HaloSurface
    {
        ComPtr<IWICImagingFactory> wicFactory;
        ComPtr<ID2D1Factory> d2dFactory;
        ComPtr<IWICBitmap> bitmap;
        ComPtr<ID2D1RenderTarget> target;
        ComPtr<ID2D1SolidColorBrush> outerRingBrush; // created from `target`
        ComPtr<ID2D1SolidColorBrush> arcBrush;
        ComPtr<ID2D1SolidColorBrush> lensBrush;
        ComPtr<ID2D1SolidColorBrush> coreBrush;
        uint32_t width = 0;
        uint32_t height = 0;

        void ResetTarget()
        {
            outerRingBrush.Reset();
            arcBrush.Reset();
            lensBrush.Reset();
            coreBrush.Reset();
            target.Reset();
            bitmap.Reset();
        }
    };

    HaloSurface& HaloSurfaceCache()
    {
        static HaloSurface* instance = new HaloSurface();
        return *instance;
    }
}

bool RenderOnboardingHaloBgra(
    uint32_t width,
    uint32_t height,
    float progress,
    bool darkTheme,
    std::vector<uint8_t>& outBgra)
{
    if (width == 0 || height == 0) return false;
    const float t = std::clamp(progress, 0.0f, 1.0f);
    const float eased = 1.0f - std::pow(1.0f - t, 3.0f);

    HaloSurface& surface = HaloSurfaceCache();
    if (!surface.wicFactory &&
        FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&surface.wicFactory)))) {
        return false;
    }
    if (!surface.d2dFactory &&
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, surface.d2dFactory.GetAddressOf()))) {
        return false;
    }
    if (!surface.target || !surface.bitmap || surface.width != width || surface.height != height)
    {
        surface.ResetTarget();
        if (FAILED(surface.wicFactory->CreateBitmap(width, height, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &surface.bitmap))) {
            return false;
        }
        const D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(surface.d2dFactory->CreateWicBitmapRenderTarget(surface.bitmap.Get(), rtProps, &surface.target))) {
            surface.bitmap.Reset();
            return false;
        }
        surface.width = width;
        surface.height = height;
    }
    ID2D1RenderTarget* rt = surface.target.Get();
    ID2D1Factory* d2dFactory = surface.d2dFactory.Get();
    IWICBitmap* wicBitmap = surface.bitmap.Get();

    const float cx = static_cast<float>(width) * 0.5f;
    const float cy = static_cast<float>(height) * 0.5f;
    const float radius = std::min(cx, cy) * 0.92f;
    constexpr float kPi = 3.14159265358979323846f;

    rt->BeginDraw();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    // Soft radial ambient halo (warm orange #F97316) expanding during entrance.
    const float glowRadius = radius * (0.55f + 0.45f * eased);
    D2D1_GRADIENT_STOP stops[3]{};
    stops[0].position = 0.0f;
    stops[0].color = D2D1::ColorF(0.976f, 0.451f, 0.086f, (darkTheme ? 0.34f : 0.24f) * eased);
    stops[1].position = 0.58f;
    stops[1].color = D2D1::ColorF(0.976f, 0.451f, 0.086f, (darkTheme ? 0.14f : 0.10f) * eased);
    stops[2].position = 1.0f;
    stops[2].color = D2D1::ColorF(0.976f, 0.451f, 0.086f, 0.0f);
    ComPtr<ID2D1GradientStopCollection> stopCollection;
    if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, &stopCollection))) {
        ComPtr<ID2D1RadialGradientBrush> glowBrush;
        if (SUCCEEDED(rt->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(cx, cy), D2D1::Point2F(0, 0), glowRadius, glowRadius),
                stopCollection.Get(),
                &glowBrush))) {
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), glowRadius, glowRadius), glowBrush.Get());
        }
    }

    // Concentric geometric rings. Brushes are cached with the surface; only the
    // colour (alpha follows the animation) changes per frame.
    if (!surface.outerRingBrush) {
        rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0), &surface.outerRingBrush);
        rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0), &surface.arcBrush);
        rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0), &surface.lensBrush);
        rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0), &surface.coreBrush);
    }
    ID2D1SolidColorBrush* outerRingBrush = surface.outerRingBrush.Get();
    ID2D1SolidColorBrush* arcBrush = surface.arcBrush.Get();
    ID2D1SolidColorBrush* lensBrush = surface.lensBrush.Get();
    ID2D1SolidColorBrush* coreBrush = surface.coreBrush.Get();
    if (outerRingBrush) {
        outerRingBrush->SetColor(D2D1::ColorF(0.976f, 0.451f, 0.086f, (darkTheme ? 0.32f : 0.28f) * eased));
    }
    if (arcBrush) {
        arcBrush->SetColor(D2D1::ColorF(0.976f, 0.451f, 0.086f, (0.50f + 0.45f * eased)));
    }
    if (lensBrush) {
        lensBrush->SetColor(
            darkTheme ? D2D1::ColorF(0.95f, 0.96f, 0.98f, 0.92f * eased) : D2D1::ColorF(0.14f, 0.17f, 0.24f, 0.88f * eased));
    }
    if (coreBrush) {
        coreBrush->SetColor(D2D1::ColorF(0.976f, 0.451f, 0.086f, 0.98f * eased));
    }

    const float outerR = radius * (0.72f + 0.20f * eased);
    if (outerRingBrush) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), outerR, outerR), outerRingBrush, std::max(1.2f, radius * 0.032f));
    }

    // Two symmetric precision geometric halo arcs rotating gently into place.
    const float baseAngle = (-0.35f + 0.35f * eased) * kPi;
    const float sweep = (0.20f + 0.45f * eased) * kPi;
    const float arcR = radius * (0.64f + 0.14f * eased);
    if (arcBrush) {
        for (int i = 0; i < 2; ++i) {
            const float a0 = baseAngle + static_cast<float>(i) * kPi;
            const float a1 = a0 + sweep;
            const D2D1_POINT_2F p0 = D2D1::Point2F(cx + arcR * std::cos(a0), cy + arcR * std::sin(a0));
            const D2D1_POINT_2F p1 = D2D1::Point2F(cx + arcR * std::cos(a1), cy + arcR * std::sin(a1));
            ComPtr<ID2D1PathGeometry> arcGeo;
            if (SUCCEEDED(d2dFactory->CreatePathGeometry(&arcGeo))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(arcGeo->Open(&sink))) {
                    sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddArc(D2D1::ArcSegment(
                        p1, D2D1::SizeF(arcR, arcR), 0.0f,
                        D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    sink->Close();
                    rt->DrawGeometry(arcGeo.Get(), arcBrush, std::max(1.8f, radius * 0.055f));
                }
            }
        }
    }

    // Inner lens ring + central warm-orange recording aperture dot.
    const float lensR = radius * (0.40f + 0.08f * eased);
    if (lensBrush) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), lensR, lensR), lensBrush, std::max(2.0f, radius * 0.075f));
    }
    const float dotR = radius * (0.14f + 0.10f * eased);
    if (coreBrush) {
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), dotR, dotR), coreBrush);
    }

    const HRESULT endResult = rt->EndDraw();
    if (FAILED(endResult)) {
        // Device loss / remoting glitch: drop the cached target so the next frame
        // recreates it instead of failing for the rest of the session.
        surface.ResetTarget();
        return false;
    }

    const UINT stride = width * 4u;
    outBgra.resize(static_cast<size_t>(stride) * height);
    WICRect lockRect{ 0, 0, static_cast<INT>(width), static_cast<INT>(height) };
    return SUCCEEDED(wicBitmap->CopyPixels(&lockRect, stride, static_cast<UINT>(outBgra.size()), outBgra.data()));
}

} // namespace mortalsc::ui
