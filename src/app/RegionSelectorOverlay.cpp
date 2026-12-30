#include "pch.h"
#include "RegionSelectorOverlay.h"
#include "AppIcon.h"

#include <windowsx.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace mortalsc::ui {

namespace {

constexpr wchar_t kRegionOverlayClassName[] = L"MortalSC_RegionSelectorOverlay_v1";

inline D2D1_RECT_F ToRectF(const RECT& r) {
    return D2D1::RectF(
        static_cast<float>(r.left),
        static_cast<float>(r.top),
        static_cast<float>(r.right),
        static_cast<float>(r.bottom));
}

inline bool PtInRectSimple(const RECT& r, POINT pt) {
    return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom;
}

inline bool RectEmpty(const RECT& r) {
    return r.right <= r.left || r.bottom <= r.top;
}

const wchar_t* const kRatioLabels[5] = {L"\u81EA\u7531", L"16:9", L"9:16", L"4:3", L"1:1"};
std::wstring RatioLabel(int i) { return i == 0 ? TrSource(L"自由") : std::wstring(kRatioLabels[i]); }
const int kRatioWidthsDip[5] = {46, 52, 52, 44, 42};

struct MonitorWorkAreaEnumContext {
    int virtLeft = 0;
    int virtTop = 0;
    std::vector<mortalsc::RegionRect>* areas = nullptr;
};

BOOL CALLBACK EnumMonitorWorkAreaProc(HMONITOR monitor, HDC, LPRECT, LPARAM lParam) {
    auto* ctx = reinterpret_cast<MonitorWorkAreaEnumContext*>(lParam);
    if (!ctx || !ctx->areas || !monitor) {
        return TRUE;
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(monitor, &mi)) {
        const int left = mi.rcWork.left - ctx->virtLeft;
        const int top = mi.rcWork.top - ctx->virtTop;
        const int right = mi.rcWork.right - ctx->virtLeft;
        const int bottom = mi.rcWork.bottom - ctx->virtTop;
        if (right > left && bottom > top) {
            ctx->areas->push_back(mortalsc::RegionRect{left, top, right - left, bottom - top});
        }
    }
    return TRUE;
}

mortalsc::RegionRect NormalizeRawRect(POINT a, POINT b, const mortalsc::RegionRect& bounds) {
    const int left = std::clamp<int>(std::min(a.x, b.x), bounds.x, bounds.x + bounds.width);
    const int right = std::clamp<int>(std::max(a.x, b.x), bounds.x, bounds.x + bounds.width);
    const int top = std::clamp<int>(std::min(a.y, b.y), bounds.y, bounds.y + bounds.height);
    const int bottom = std::clamp<int>(std::max(a.y, b.y), bounds.y, bounds.y + bounds.height);
    return mortalsc::RegionRect{left, top, std::max(0, right - left), std::max(0, bottom - top)};
}

LPCWSTR CursorForHandle(mortalsc::SelectionHandle handle) {
    using mortalsc::SelectionHandle;
    switch (handle) {
        case SelectionHandle::Left:
        case SelectionHandle::Right:
            return IDC_SIZEWE;
        case SelectionHandle::Top:
        case SelectionHandle::Bottom:
            return IDC_SIZENS;
        case SelectionHandle::TopLeft:
        case SelectionHandle::BottomRight:
            return IDC_SIZENWSE;
        case SelectionHandle::TopRight:
        case SelectionHandle::BottomLeft:
            return IDC_SIZENESW;
        case SelectionHandle::Move:
            return IDC_SIZEALL;
        default:
            return IDC_ARROW;
    }
}

} // namespace

RegionSelectorOverlay::~RegionSelectorOverlay() {
    Cancel();
}

bool RegionSelectorOverlay::EnsureDirect2D() {
    if (!d2dFactory_) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory_.GetAddressOf()))) {
            return false;
        }
    }
    if (!dwriteFactory_) {
        if (FAILED(DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf())))) {
            return false;
        }
    }
    if (!renderTarget_) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f,
            D2D1_RENDER_TARGET_USAGE_NONE,
            D2D1_FEATURE_LEVEL_DEFAULT);
        if (FAILED(d2dFactory_->CreateDCRenderTarget(&props, &renderTarget_))) {
            return false;
        }
    }
    if (!textFormatBold_) {
        dwriteFactory_->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            13.5f * dpiScale_,
            L"zh-CN",
            &textFormatBold_);
        if (textFormatBold_) {
            textFormatBold_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            textFormatBold_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!textFormatSmall_) {
        dwriteFactory_->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            12.5f * dpiScale_,
            L"zh-CN",
            &textFormatSmall_);
        if (textFormatSmall_) {
            textFormatSmall_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            textFormatSmall_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    if (!memDc_) {
        HDC screenDc = GetDC(nullptr);
        memDc_ = CreateCompatibleDC(screenDc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = virtWidth_;
        bmi.bmiHeader.biHeight = -virtHeight_;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        dibBmp_ = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, screenDc);
        if (!memDc_ || !dibBmp_) {
            return false;
        }
        oldBmp_ = SelectObject(memDc_, dibBmp_);
    }
    return true;
}

bool RegionSelectorOverlay::Show(CompletedCallback onCompleted, const mortalsc::RegionRect* initialRegion) {
    Cancel();

    onCompleted_ = std::move(onCompleted);
    virtLeft_ = GetSystemMetrics(SM_XVIRTUALSCREEN);
    virtTop_ = GetSystemMetrics(SM_YVIRTUALSCREEN);
    virtWidth_ = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    virtHeight_ = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (virtWidth_ < 64 || virtHeight_ < 64) {
        return false;
    }

    HDC screenDc = GetDC(nullptr);
    int logDpi = screenDc ? GetDeviceCaps(screenDc, LOGPIXELSX) : 96;
    if (screenDc) ReleaseDC(nullptr, screenDc);
    dpiScale_ = std::max(1.0f, static_cast<float>(logDpi) / 96.0f);

    workAreasLocal_.clear();
    MonitorWorkAreaEnumContext enumCtx{virtLeft_, virtTop_, &workAreasLocal_};
    EnumDisplayMonitors(nullptr, nullptr, EnumMonitorWorkAreaProc, reinterpret_cast<LPARAM>(&enumCtx));

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS; // Required so WM_LBUTTONDBLCLK confirms the selection.
    wc.lpfnWndProc = &RegionSelectorOverlay::WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    wc.lpszClassName = kRegionOverlayClassName;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kRegionOverlayClassName,
        L"MortalSC Region Selector",
        WS_POPUP,
        virtLeft_, virtTop_, virtWidth_, virtHeight_,
        nullptr,
        nullptr,
        hInst,
        this);

    if (!hwnd_) {
        return false;
    }

    ExcludeWindowFromCapture(hwnd_, "RegionSelectorOverlay");

    {
        UINT dpi = GetDpiForWindow(hwnd_);
        if (dpi > 0) {
            dpiScale_ = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
        }
    }

    hasSelection_ = false;
    selection_ = mortalsc::RegionRect{};
    aspect_ = mortalsc::SelectionAspectRatio::Free;
    draggingNew_ = false;
    draggingHandle_ = false;
    activeHandle_ = mortalsc::SelectionHandle::None;
    hoveredHandle_ = mortalsc::SelectionHandle::None;
    hoveredButton_ = 0;
    hoveredRatio_ = -1;

    if (initialRegion && initialRegion->IsValid()) {
        mortalsc::RegionRect local{
            initialRegion->x - virtLeft_,
            initialRegion->y - virtTop_,
            initialRegion->width,
            initialRegion->height};
        selection_ = mortalsc::FitSelectionToAspect(
            local, mortalsc::SelectionAspectRatio::Free, VirtualBoundsLocal(), 16);
        hasSelection_ = HasValidSelection();
        UpdateActionButtonsLayout();
    }

    POINT pt{};
    GetCursorPos(&pt);
    cursorPos_.x = pt.x - virtLeft_;
    cursorPos_.y = pt.y - virtTop_;

    if (!EnsureDirect2D()) {
        Cancel();
        return false;
    }

    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    Render();
    return true;
}

void RegionSelectorOverlay::Cancel() {
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
    if (memDc_) {
        if (oldBmp_) {
            SelectObject(memDc_, oldBmp_);
            oldBmp_ = nullptr;
        }
        DeleteDC(memDc_);
        memDc_ = nullptr;
    }
    if (dibBmp_) {
        DeleteObject(dibBmp_);
        dibBmp_ = nullptr;
    }
    textFormatBold_.Reset();
    textFormatSmall_.Reset();
    renderTarget_.Reset();
    draggingNew_ = false;
    draggingHandle_ = false;
    activeHandle_ = mortalsc::SelectionHandle::None;
    hoveredHandle_ = mortalsc::SelectionHandle::None;
    hoveredButton_ = 0;
    hoveredRatio_ = -1;
    hasSelection_ = false;
    selection_ = mortalsc::RegionRect{};
}

mortalsc::RegionRect RegionSelectorOverlay::VirtualBoundsLocal() const {
    return mortalsc::RegionRect{0, 0, std::max(0, virtWidth_), std::max(0, virtHeight_)};
}

mortalsc::RegionRect RegionSelectorOverlay::AspectBoundsLocal() const {
    const mortalsc::RegionRect virt = VirtualBoundsLocal();
    if (!hasSelection_) {
        return virt;
    }
    // Use the union of all monitor work areas intersecting the selection so
    // cross-monitor selections keep their size when aspect-locking or dragging.
    // Single-monitor selections still respect that monitor's work area (taskbar excluded).
    return mortalsc::UnionIntersectingWorkAreas(selection_, workAreasLocal_, virt);
}

bool RegionSelectorOverlay::HasValidSelection() const {
    return hasSelection_ && selection_.width >= 16 && selection_.height >= 16;
}

void RegionSelectorOverlay::ApplyAspect(mortalsc::SelectionAspectRatio aspect) {
    aspect_ = aspect;
    if (HasValidSelection()) {
        const mortalsc::RegionRect work = AspectBoundsLocal();
        selection_ = mortalsc::FitSelectionToAspect(selection_, aspect_, work, 16);
        if (selection_.width < 16 || selection_.height < 16) {
            selection_ = mortalsc::FitSelectionToAspect(selection_, aspect_, VirtualBoundsLocal(), 16);
        }
        hasSelection_ = HasValidSelection();
    }
    UpdateActionButtonsLayout();
    RefreshHover(cursorPos_);
    Render();
}

void RegionSelectorOverlay::UpdateActionButtonsLayout() {
    SetRectEmpty(&btnConfirm_);
    SetRectEmpty(&btnReselect_);
    SetRectEmpty(&btnCancel_);
    SetRectEmpty(&ratioBar_);
    for (auto& r : ratioButtons_) {
        SetRectEmpty(&r);
    }
    const bool busy = draggingNew_ || draggingHandle_;
    if (!HasValidSelection() || busy) return;

    const RECT sel{
        selection_.x,
        selection_.y,
        selection_.x + selection_.width,
        selection_.y + selection_.height};

    const int btnH = static_cast<int>(std::lround(34.0f * dpiScale_));
    const int confirmW = static_cast<int>(std::lround(96.0f * dpiScale_));
    const int reselectW = static_cast<int>(std::lround(82.0f * dpiScale_));
    const int cancelW = static_cast<int>(std::lround(68.0f * dpiScale_));
    const int gap = static_cast<int>(std::lround(8.0f * dpiScale_));
    const int totalW = confirmW + reselectW + cancelW + gap * 2;
    const int margin = static_cast<int>(std::lround(12.0f * dpiScale_));

    int barX = (sel.left + sel.right - totalW) / 2;
    barX = std::clamp(barX, 16, std::max(16, virtWidth_ - totalW - 16));

    int barY = sel.bottom + margin;
    if (barY + btnH + 16 > virtHeight_) {
        barY = sel.top - margin - btnH;
    }
    if (barY < 16) {
        barY = std::clamp<int>(sel.bottom - btnH - margin, 16, std::max(16, virtHeight_ - btnH - 16));
    }

    btnConfirm_ = RECT{barX, barY, barX + confirmW, barY + btnH};
    btnReselect_ = RECT{btnConfirm_.right + gap, barY, btnConfirm_.right + gap + reselectW, barY + btnH};
    btnCancel_ = RECT{btnReselect_.right + gap, barY, btnReselect_.right + gap + cancelW, barY + btnH};

    // Aspect-ratio capsule: preferred above the selection, otherwise inside its top edge.
    int segPx[5]{};
    int capsuleContentW = 0;
    for (int i = 0; i < 5; ++i) {
        segPx[i] = static_cast<int>(std::lround(static_cast<float>(kRatioWidthsDip[i]) * dpiScale_));
        capsuleContentW += segPx[i];
    }
    const int padX = static_cast<int>(std::lround(4.0f * dpiScale_));
    const int padY = static_cast<int>(std::lround(3.0f * dpiScale_));
    const int capsuleW = capsuleContentW + padX * 2;
    const int capsuleH = static_cast<int>(std::lround(30.0f * dpiScale_));

    int capX = (sel.left + sel.right - capsuleW) / 2;
    capX = std::clamp(capX, 8, std::max(8, virtWidth_ - capsuleW - 8));
    int capY = sel.top - margin - capsuleH;
    if (capY < 8) {
        capY = sel.top + static_cast<int>(std::lround(8.0f * dpiScale_));
    }
    capY = std::clamp(capY, 8, std::max(8, virtHeight_ - capsuleH - 8));

    ratioBar_ = RECT{capX, capY, capX + capsuleW, capY + capsuleH};
    int x = capX + padX;
    for (int i = 0; i < 5; ++i) {
        ratioButtons_[static_cast<size_t>(i)] =
            RECT{x, capY + padY, x + segPx[i], capY + capsuleH - padY};
        x += segPx[i];
    }
}

void RegionSelectorOverlay::RefreshHover(POINT pt) {
    hoveredButton_ = 0;
    hoveredRatio_ = -1;
    hoveredHandle_ = mortalsc::SelectionHandle::None;
    if (HasValidSelection() && !draggingNew_ && !draggingHandle_) {
        if (PtInRectSimple(btnConfirm_, pt)) hoveredButton_ = 1;
        else if (PtInRectSimple(btnReselect_, pt)) hoveredButton_ = 2;
        else if (PtInRectSimple(btnCancel_, pt)) hoveredButton_ = 3;
        else {
            for (int i = 0; i < 5; ++i) {
                if (PtInRectSimple(ratioButtons_[static_cast<size_t>(i)], pt)) {
                    hoveredRatio_ = i;
                    break;
                }
            }
            if (hoveredRatio_ < 0) {
                const int handleR = std::max(8, static_cast<int>(std::lround(9.0f * dpiScale_)));
                const int edgeTol = std::max(4, static_cast<int>(std::lround(5.0f * dpiScale_)));
                hoveredHandle_ = mortalsc::HitTestSelectionHandle(
                    selection_, pt.x, pt.y, handleR, edgeTol);
            }
        }
    }
}

void RegionSelectorOverlay::Finish(bool accepted) {
    mortalsc::RegionRect region{};
    if (accepted && HasValidSelection()) {
        region.x = virtLeft_ + selection_.x;
        region.y = virtTop_ + selection_.y;
        region.width = std::max(2, selection_.width & ~1);
        region.height = std::max(2, selection_.height & ~1);
    } else {
        accepted = false;
    }

    auto cb = std::move(onCompleted_);
    Cancel();
    if (cb) {
        cb(accepted, region);
    }
}

void RegionSelectorOverlay::Render() {
    if (!hwnd_ || !renderTarget_ || !memDc_) return;

    RECT rcBind{0, 0, virtWidth_, virtHeight_};
    if (FAILED(renderTarget_->BindDC(memDc_, &rcBind))) {
        return;
    }

    renderTarget_->BeginDraw();
    renderTarget_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    renderTarget_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    ComPtr<ID2D1SolidColorBrush> scrimBrush;
    ComPtr<ID2D1SolidColorBrush> accentBrush;
    ComPtr<ID2D1SolidColorBrush> accentHoverBrush;
    ComPtr<ID2D1SolidColorBrush> whiteBrush;
    ComPtr<ID2D1SolidColorBrush> pillBgBrush;
    ComPtr<ID2D1SolidColorBrush> pillBorderBrush;
    ComPtr<ID2D1SolidColorBrush> btnHoverBrush;
    ComPtr<ID2D1SolidColorBrush> guideBrush;
    ComPtr<ID2D1SolidColorBrush> handleFillBrush;

    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.05f, 0.07f, 0.56f), &scrimBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.976f, 0.451f, 0.086f, 1.0f), &accentBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.984f, 0.573f, 0.235f, 1.0f), &accentHoverBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.97f, 0.99f, 1.0f), &whiteBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.09f, 0.105f, 0.14f, 0.93f), &pillBgBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &pillBorderBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.16f, 0.19f, 0.25f, 0.95f), &btnHoverBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), &guideBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 1.0f, 1.0f), &handleFillBrush);

    const float W = static_cast<float>(virtWidth_);
    const float H = static_cast<float>(virtHeight_);

    if (HasValidSelection()) {
        const RECT sel{
            selection_.x,
            selection_.y,
            selection_.x + selection_.width,
            selection_.y + selection_.height};
        const float L = static_cast<float>(sel.left);
        const float T = static_cast<float>(sel.top);
        const float R = static_cast<float>(sel.right);
        const float B = static_cast<float>(sel.bottom);

        // Draw 4 scrim rects around the clear cutout
        renderTarget_->FillRectangle(D2D1::RectF(0, 0, W, T), scrimBrush.Get());
        renderTarget_->FillRectangle(D2D1::RectF(0, B, W, H), scrimBrush.Get());
        renderTarget_->FillRectangle(D2D1::RectF(0, T, L, B), scrimBrush.Get());
        renderTarget_->FillRectangle(D2D1::RectF(R, T, W, B), scrimBrush.Get());

        if ((R - L) >= 4.0f && (B - T) >= 4.0f) {
            const float strokeW = 2.0f * dpiScale_;
            renderTarget_->DrawRectangle(D2D1::RectF(L, T, R, B), accentBrush.Get(), strokeW);

            // Corner L-brackets
            const float corner = std::min(16.0f * dpiScale_, std::min((R - L) * 0.35f, (B - T) * 0.35f));
            const float thick = 3.5f * dpiScale_;
            renderTarget_->DrawLine(D2D1::Point2F(L, T), D2D1::Point2F(L + corner, T), whiteBrush.Get(), thick);
            renderTarget_->DrawLine(D2D1::Point2F(L, T), D2D1::Point2F(L, T + corner), whiteBrush.Get(), thick);
            renderTarget_->DrawLine(D2D1::Point2F(R - corner, T), D2D1::Point2F(R, T), whiteBrush.Get(), thick);
            renderTarget_->DrawLine(D2D1::Point2F(R, T), D2D1::Point2F(R, T + corner), whiteBrush.Get(), thick);
            renderTarget_->DrawLine(D2D1::Point2F(L, B), D2D1::Point2F(L + corner, B), whiteBrush.Get(), thick);
            renderTarget_->DrawLine(D2D1::Point2F(L, B - corner), D2D1::Point2F(L, B), whiteBrush.Get(), thick);
            renderTarget_->DrawLine(D2D1::Point2F(R - corner, B), D2D1::Point2F(R, B), whiteBrush.Get(), thick);
            renderTarget_->DrawLine(D2D1::Point2F(R, B - corner), D2D1::Point2F(R, B), whiteBrush.Get(), thick);

            // 8 resize handles (4 corners + 4 edge midpoints)
            const float hs = 10.0f * dpiScale_;
            const float half = hs * 0.5f;
            const float hr = 2.5f * dpiScale_;
            auto drawHandle = [&](float cx, float cy, mortalsc::SelectionHandle which) {
                const D2D1_RECT_F rc = D2D1::RectF(cx - half, cy - half, cx + half, cy + half);
                const bool hot = (activeHandle_ == which) || (draggingHandle_ ? activeHandle_ == which : hoveredHandle_ == which);
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc, hr, hr);
                renderTarget_->FillRoundedRectangle(rr, hot ? accentHoverBrush.Get() : handleFillBrush.Get());
                renderTarget_->DrawRoundedRectangle(rr, accentBrush.Get(), 1.5f * dpiScale_);
            };
            drawHandle(L, T, mortalsc::SelectionHandle::TopLeft);
            drawHandle(R, T, mortalsc::SelectionHandle::TopRight);
            drawHandle(L, B, mortalsc::SelectionHandle::BottomLeft);
            drawHandle(R, B, mortalsc::SelectionHandle::BottomRight);
            drawHandle((L + R) * 0.5f, T, mortalsc::SelectionHandle::Top);
            drawHandle((L + R) * 0.5f, B, mortalsc::SelectionHandle::Bottom);
            drawHandle(L, (T + B) * 0.5f, mortalsc::SelectionHandle::Left);
            drawHandle(R, (T + B) * 0.5f, mortalsc::SelectionHandle::Right);

            // Dimension badge above top-left of selection
            const int32_t physW = selection_.width & ~1;
            const int32_t physH = selection_.height & ~1;
            std::wostringstream dimStream;
            dimStream << physW << L" × " << physH << L" px";
            const std::wstring dimText = dimStream.str();

            const float pillW = 136.0f * dpiScale_;
            const float pillH = 28.0f * dpiScale_;
            float pillX = std::clamp(L, 12.0f, W - pillW - 12.0f);
            float pillY = T - pillH - 10.0f * dpiScale_;
            if (pillY < 12.0f) pillY = T + 10.0f * dpiScale_ + 34.0f * dpiScale_;

            D2D1_ROUNDED_RECT dimPill = D2D1::RoundedRect(
                D2D1::RectF(pillX, pillY, pillX + pillW, pillY + pillH),
                8.0f * dpiScale_, 8.0f * dpiScale_);
            renderTarget_->FillRoundedRectangle(dimPill, pillBgBrush.Get());
            renderTarget_->DrawRoundedRectangle(dimPill, pillBorderBrush.Get(), 1.0f);
            if (textFormatBold_) {
                renderTarget_->DrawTextW(
                    dimText.c_str(),
                    static_cast<UINT32>(dimText.size()),
                    textFormatBold_.Get(),
                    dimPill.rect,
                    whiteBrush.Get());
            }
        }
    } else {
        // Full dark scrim + crosshair guides at cursor
        renderTarget_->FillRectangle(D2D1::RectF(0, 0, W, H), scrimBrush.Get());
        const float cx = static_cast<float>(cursorPos_.x);
        const float cy = static_cast<float>(cursorPos_.y);
        renderTarget_->DrawLine(D2D1::Point2F(cx, 0), D2D1::Point2F(cx, H), guideBrush.Get(), 1.0f);
        renderTarget_->DrawLine(D2D1::Point2F(0, cy), D2D1::Point2F(W, cy), guideBrush.Get(), 1.0f);
    }

    const bool busy = draggingNew_ || draggingHandle_;
    if (HasValidSelection() && !busy) {
        // Aspect-ratio capsule (5 presets)
        if (!RectEmpty(ratioBar_)) {
            D2D1_ROUNDED_RECT barRr = D2D1::RoundedRect(
                ToRectF(ratioBar_), 10.0f * dpiScale_, 10.0f * dpiScale_);
            renderTarget_->FillRoundedRectangle(barRr, pillBgBrush.Get());
            renderTarget_->DrawRoundedRectangle(barRr, pillBorderBrush.Get(), 1.0f);

            const int activeIdx = static_cast<int>(aspect_);
            for (int i = 0; i < 5; ++i) {
                const RECT& seg = ratioButtons_[static_cast<size_t>(i)];
                if (RectEmpty(seg)) continue;
                if (i == activeIdx) {
                    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToRectF(seg), 7.0f * dpiScale_, 7.0f * dpiScale_);
                    renderTarget_->FillRoundedRectangle(rr, accentBrush.Get());
                } else if (i == hoveredRatio_) {
                    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToRectF(seg), 7.0f * dpiScale_, 7.0f * dpiScale_);
                    renderTarget_->FillRoundedRectangle(rr, btnHoverBrush.Get());
                }
                if (textFormatSmall_) {
                    const std::wstring ratioLabel = RatioLabel(i);
                    renderTarget_->DrawTextW(
                        ratioLabel.c_str(),
                        static_cast<UINT32>(ratioLabel.size()),
                        textFormatSmall_.Get(),
                        ToRectF(seg),
                        whiteBrush.Get());
                }
            }
        }

        // Inline confirm/reselect/cancel buttons
        const float rad = 8.0f * dpiScale_;
        auto drawButton = [&](const RECT& rc, const std::wstring& label, bool primary, bool hovered) {
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToRectF(rc), rad, rad);
            ID2D1SolidColorBrush* bg = primary
                ? (hovered ? accentHoverBrush.Get() : accentBrush.Get())
                : (hovered ? btnHoverBrush.Get() : pillBgBrush.Get());
            renderTarget_->FillRoundedRectangle(rr, bg);
            if (!primary) {
                renderTarget_->DrawRoundedRectangle(rr, pillBorderBrush.Get(), 1.0f);
            }
            if (textFormatBold_) {
                renderTarget_->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), textFormatBold_.Get(), rr.rect, whiteBrush.Get());
            }
        };
        drawButton(btnConfirm_, TrSource(L"确认区域"), true, hoveredButton_ == 1);
        drawButton(btnReselect_, TrSource(L"重选"), false, hoveredButton_ == 2);
        drawButton(btnCancel_, TrSource(L"取消"), false, hoveredButton_ == 3);
    }

    // Top-center instruction banner on primary monitor
    HMONITOR primMon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    float bannerCenterX = W * 0.5f;
    float bannerTop = 28.0f * dpiScale_;
    if (GetMonitorInfoW(primMon, &mi)) {
        bannerCenterX = static_cast<float>((mi.rcMonitor.left + mi.rcMonitor.right) / 2 - virtLeft_);
        bannerTop = static_cast<float>(mi.rcMonitor.top - virtTop_) + 28.0f * dpiScale_;
    }
    const std::wstring hint = (HasValidSelection() && !busy)
        ? TrSource(L"拖拽八向手柄微调 · 拖动选区平移 · 方向键 1px（Shift 10px）· 顶/底比例胶囊锁定 · Enter 确认 · Esc 取消")
        : (draggingNew_
            ? TrSource(L"松开鼠标完成框选 · Esc 取消")
            : TrSource(L"按住鼠标左键拖拽框选录制区域 · 按 Esc 退出"));
    const float bannerW = (HasValidSelection() && !busy ? 760.0f : 470.0f) * dpiScale_;
    const float bannerH = 38.0f * dpiScale_;
    D2D1_ROUNDED_RECT bannerRect = D2D1::RoundedRect(
        D2D1::RectF(bannerCenterX - bannerW * 0.5f, bannerTop, bannerCenterX + bannerW * 0.5f, bannerTop + bannerH),
        bannerH * 0.5f, bannerH * 0.5f);
    renderTarget_->FillRoundedRectangle(bannerRect, pillBgBrush.Get());
    renderTarget_->DrawRoundedRectangle(bannerRect, pillBorderBrush.Get(), 1.0f);
    if (textFormatSmall_) {
        renderTarget_->DrawTextW(hint.c_str(), static_cast<UINT32>(hint.size()), textFormatSmall_.Get(), bannerRect.rect, whiteBrush.Get());
    }

    renderTarget_->EndDraw();

    POINT ptDst{virtLeft_, virtTop_};
    SIZE sz{virtWidth_, virtHeight_};
    POINT ptSrc{0, 0};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(hwnd_, nullptr, &ptDst, &sz, memDc_, &ptSrc, 0, &bf, ULW_ALPHA);
}

LRESULT CALLBACK RegionSelectorOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    RegionSelectorOverlay* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<RegionSelectorOverlay*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<RegionSelectorOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT RegionSelectorOverlay::HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_SETCURSOR: {
            if (LOWORD(lp) == HTCLIENT) {
                LPCWSTR cur = IDC_CROSS;
                if (hoveredButton_ != 0 || hoveredRatio_ >= 0) {
                    cur = IDC_HAND;
                } else if (hoveredHandle_ != mortalsc::SelectionHandle::None) {
                    cur = CursorForHandle(hoveredHandle_);
                } else if (HasValidSelection()) {
                    cur = IDC_SIZEALL;
                }
                SetCursor(LoadCursorW(nullptr, cur));
                return TRUE;
            }
            break;
        }

        case WM_KEYDOWN: {
            if (wp == VK_ESCAPE) {
                Finish(false);
                return 0;
            }
            if (wp == VK_RETURN && HasValidSelection() && !draggingNew_ && !draggingHandle_) {
                Finish(true);
                return 0;
            }
            if (HasValidSelection() && !draggingNew_ && !draggingHandle_ &&
                (wp == VK_LEFT || wp == VK_RIGHT || wp == VK_UP || wp == VK_DOWN)) {
                const int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 10 : 1;
                int dx = 0;
                int dy = 0;
                if (wp == VK_LEFT) dx = -step;
                else if (wp == VK_RIGHT) dx = step;
                else if (wp == VK_UP) dy = -step;
                else if (wp == VK_DOWN) dy = step;
                mortalsc::RegionRect bounds = AspectBoundsLocal();
                if (bounds.width < selection_.width || bounds.height < selection_.height) {
                    bounds = VirtualBoundsLocal();
                }
                selection_ = mortalsc::NudgeSelection(selection_, dx, dy, bounds);
                UpdateActionButtonsLayout();
                RefreshHover(cursorPos_);
                Render();
                return 0;
            }
            break;
        }

        case WM_RBUTTONUP:
            Finish(false);
            return 0;

        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            cursorPos_ = pt;
            if (HasValidSelection() && !draggingNew_ && !draggingHandle_) {
                if (PtInRectSimple(btnConfirm_, pt)) {
                    Finish(true);
                    return 0;
                }
                if (PtInRectSimple(btnReselect_, pt)) {
                    hasSelection_ = false;
                    aspect_ = mortalsc::SelectionAspectRatio::Free;
                    hoveredButton_ = 0;
                    hoveredRatio_ = -1;
                    hoveredHandle_ = mortalsc::SelectionHandle::None;
                    UpdateActionButtonsLayout();
                    Render();
                    return 0;
                }
                if (PtInRectSimple(btnCancel_, pt)) {
                    Finish(false);
                    return 0;
                }
                for (int i = 0; i < 5; ++i) {
                    if (PtInRectSimple(ratioButtons_[static_cast<size_t>(i)], pt)) {
                        ApplyAspect(static_cast<mortalsc::SelectionAspectRatio>(i));
                        return 0;
                    }
                }

                const int handleR = std::max(8, static_cast<int>(std::lround(9.0f * dpiScale_)));
                const int edgeTol = std::max(4, static_cast<int>(std::lround(5.0f * dpiScale_)));
                const mortalsc::SelectionHandle hit =
                    mortalsc::HitTestSelectionHandle(selection_, pt.x, pt.y, handleR, edgeTol);
                if (hit != mortalsc::SelectionHandle::None) {
                    SetCapture(hwnd);
                    draggingHandle_ = true;
                    activeHandle_ = hit;
                    dragOrigin_ = pt;
                    dragStartSelection_ = selection_;
                    hoveredButton_ = 0;
                    hoveredRatio_ = -1;
                    Render();
                    return 0;
                }
            }

            // Start a fresh freehand selection.
            SetCapture(hwnd);
            draggingNew_ = true;
            draggingHandle_ = false;
            activeHandle_ = mortalsc::SelectionHandle::None;
            hasSelection_ = false;
            dragStart_ = pt;
            dragCurrent_ = pt;
            hoveredButton_ = 0;
            hoveredRatio_ = -1;
            hoveredHandle_ = mortalsc::SelectionHandle::None;
            UpdateActionButtonsLayout();
            Render();
            return 0;
        }

        case WM_MOUSEMOVE: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            cursorPos_ = pt;
            if (draggingNew_) {
                dragCurrent_ = pt;
                const mortalsc::RegionRect raw = NormalizeRawRect(dragStart_, pt, VirtualBoundsLocal());
                if (raw.width >= 16 && raw.height >= 16) {
                    selection_ = mortalsc::FitSelectionToAspect(
                        raw, aspect_, VirtualBoundsLocal(), 16);
                    hasSelection_ = HasValidSelection();
                } else {
                    hasSelection_ = false;
                }
                Render();
                return 0;
            }
            if (draggingHandle_) {
                const int dx = pt.x - dragOrigin_.x;
                const int dy = pt.y - dragOrigin_.y;
                mortalsc::RegionRect bounds = AspectBoundsLocal();
                if (bounds.width < selection_.width || bounds.height < selection_.height) {
                    bounds = VirtualBoundsLocal();
                }
                if (activeHandle_ == mortalsc::SelectionHandle::Move) {
                    selection_ = mortalsc::MoveSelection(dragStartSelection_, dx, dy, bounds);
                } else {
                    selection_ = mortalsc::DragSelectionHandle(
                        dragStartSelection_, activeHandle_, dx, dy, aspect_, bounds, 16);
                }
                hasSelection_ = HasValidSelection();
                Render();
                return 0;
            }

            const int oldButton = hoveredButton_;
            const int oldRatio = hoveredRatio_;
            const auto oldHandle = hoveredHandle_;
            RefreshHover(pt);
            const bool changed = (oldButton != hoveredButton_) ||
                                 (oldRatio != hoveredRatio_) ||
                                 (oldHandle != hoveredHandle_);
            if (changed || !hasSelection_) {
                Render();
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            cursorPos_ = pt;
            if (draggingNew_) {
                draggingNew_ = false;
                ReleaseCapture();
                dragCurrent_ = pt;
                const mortalsc::RegionRect raw = NormalizeRawRect(dragStart_, pt, VirtualBoundsLocal());
                if (raw.width >= 16 && raw.height >= 16) {
                    selection_ = mortalsc::FitSelectionToAspect(raw, aspect_, VirtualBoundsLocal(), 16);
                    hasSelection_ = HasValidSelection();
                } else {
                    hasSelection_ = false;
                }
                UpdateActionButtonsLayout();
                RefreshHover(pt);
                Render();
                return 0;
            }
            if (draggingHandle_) {
                draggingHandle_ = false;
                activeHandle_ = mortalsc::SelectionHandle::None;
                ReleaseCapture();
                UpdateActionButtonsLayout();
                RefreshHover(pt);
                Render();
                return 0;
            }
            return 0;
        }

        case WM_CAPTURECHANGED: {
            if (draggingNew_ || draggingHandle_) {
                draggingNew_ = false;
                draggingHandle_ = false;
                activeHandle_ = mortalsc::SelectionHandle::None;
                if (!HasValidSelection()) {
                    hasSelection_ = false;
                }
                UpdateActionButtonsLayout();
                Render();
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK:
            if (HasValidSelection() && !draggingNew_ && !draggingHandle_) {
                Finish(true);
                return 0;
            }
            break;

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace mortalsc::ui
