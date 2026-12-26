#include "pch.h"
#include "AppIcon.h"
#include "mortalsc/logger.h"

#include <shellapi.h>
#include <shobjidl.h>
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

} // namespace mortalsc::ui
