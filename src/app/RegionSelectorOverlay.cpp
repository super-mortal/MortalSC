#include "pch.h"
#include "RegionSelectorOverlay.h"
#include "AppIcon.h"

#include <windowsx.h>
#include <algorithm>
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

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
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

    dragging_ = false;
    hasSelection_ = false;
    hoveredButton_ = 0;

    if (initialRegion && initialRegion->IsValid()) {
        dragStart_.x = initialRegion->x - virtLeft_;
        dragStart_.y = initialRegion->y - virtTop_;
        dragCurrent_.x = dragStart_.x + initialRegion->width;
        dragCurrent_.y = dragStart_.y + initialRegion->height;
        hasSelection_ = true;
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
    dragging_ = false;
    hasSelection_ = false;
}

RECT RegionSelectorOverlay::GetNormalizedSelectionLocal() const {
    RECT r{};
    r.left = std::clamp<long>(std::min(dragStart_.x, dragCurrent_.x), 0, virtWidth_);
    r.right = std::clamp<long>(std::max(dragStart_.x, dragCurrent_.x), 0, virtWidth_);
    r.top = std::clamp<long>(std::min(dragStart_.y, dragCurrent_.y), 0, virtHeight_);
    r.bottom = std::clamp<long>(std::max(dragStart_.y, dragCurrent_.y), 0, virtHeight_);
    return r;
}

bool RegionSelectorOverlay::HasValidSelection() const {
    if (!hasSelection_) return false;
    RECT r = GetNormalizedSelectionLocal();
    return (r.right - r.left) >= 16 && (r.bottom - r.top) >= 16;
}

void RegionSelectorOverlay::UpdateActionButtonsLayout() {
    SetRectEmpty(&btnConfirm_);
    SetRectEmpty(&btnReselect_);
    SetRectEmpty(&btnCancel_);
    if (!HasValidSelection() || dragging_) return;

    const RECT sel = GetNormalizedSelectionLocal();
    const int s = static_cast<int>(std::lround(dpiScale_));
    const int btnH = static_cast<int>(std::lround(34.0f * dpiScale_));
    const int confirmW = static_cast<int>(std::lround(96.0f * dpiScale_));
    const int reselectW = static_cast<int>(std::lround(82.0f * dpiScale_));
    const int cancelW = static_cast<int>(std::lround(68.0f * dpiScale_));
    const int gap = static_cast<int>(std::lround(8.0f * dpiScale_));
    const int totalW = confirmW + reselectW + cancelW + gap * 2;
    const int margin = static_cast<int>(std::lround(12.0f * dpiScale_));
    (void)s;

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
}

void RegionSelectorOverlay::Finish(bool accepted) {
    mortalsc::RegionRect region{};
    if (accepted && HasValidSelection()) {
        RECT sel = GetNormalizedSelectionLocal();
        int32_t w = (sel.right - sel.left) & ~1;
        int32_t h = (sel.bottom - sel.top) & ~1;
        region.x = virtLeft_ + sel.left;
        region.y = virtTop_ + sel.top;
        region.width = std::max(2, w);
        region.height = std::max(2, h);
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

    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.05f, 0.07f, 0.56f), &scrimBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.976f, 0.451f, 0.086f, 1.0f), &accentBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.984f, 0.573f, 0.235f, 1.0f), &accentHoverBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.97f, 0.99f, 1.0f), &whiteBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.09f, 0.105f, 0.14f, 0.93f), &pillBgBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &pillBorderBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.16f, 0.19f, 0.25f, 0.95f), &btnHoverBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), &guideBrush);

    const float W = static_cast<float>(virtWidth_);
    const float H = static_cast<float>(virtHeight_);

    if (hasSelection_ || dragging_) {
        RECT sel = GetNormalizedSelectionLocal();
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
            // Subtle crisp border + corner L-brackets
            const float strokeW = 2.0f * dpiScale_;
            renderTarget_->DrawRectangle(D2D1::RectF(L, T, R, B), accentBrush.Get(), strokeW);

            const float corner = std::min(16.0f * dpiScale_, std::min((R - L) * 0.35f, (B - T) * 0.35f));
            const float thick = 3.5f * dpiScale_;
            // Top-left
            renderTarget_->DrawLine(D2D1::Point2F(L, T), D2D1::Point2F(L + corner, T), whiteBrush.Get(), thick);
            renderTarget_->DrawLine(D2D1::Point2F(L, T), D2D1::Point2F(L, T + corner), whiteBrush.Get(), thick);
            // Top-right
            renderTarget_->DrawLine(D2D1::Point2F(R - corner, T), D2D1::Point2F(R, T), whiteBrush.Get(), thick);
            renderTarget_->DrawLine(D2D1::Point2F(R, T), D2D1::Point2F(R, T + corner), whiteBrush.Get(), thick);
            // Bottom-left
            renderTarget_->DrawLine(D2D1::Point2F(L, B), D2D1::Point2F(L + corner, B), whiteBrush.Get(), thick);
            renderTarget_->DrawLine(D2D1::Point2F(L, B - corner), D2D1::Point2F(L, B), whiteBrush.Get(), thick);
            // Bottom-right
            renderTarget_->DrawLine(D2D1::Point2F(R - corner, B), D2D1::Point2F(R, B), whiteBrush.Get(), thick);
            renderTarget_->DrawLine(D2D1::Point2F(R, B - corner), D2D1::Point2F(R, B), whiteBrush.Get(), thick);

            // Dimension badge above top-left of selection
            const int32_t physW = (sel.right - sel.left) & ~1;
            const int32_t physH = (sel.bottom - sel.top) & ~1;
            std::wostringstream dimStream;
            dimStream << physW << L" × " << physH << L" px";
            const std::wstring dimText = dimStream.str();

            const float pillW = 128.0f * dpiScale_;
            const float pillH = 28.0f * dpiScale_;
            float pillX = std::clamp(L, 12.0f, W - pillW - 12.0f);
            float pillY = T - pillH - 10.0f * dpiScale_;
            if (pillY < 12.0f) pillY = T + 10.0f * dpiScale_;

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

    // Inline confirm/reselect/cancel buttons when selection finished
    if (HasValidSelection() && !dragging_) {
        const float rad = 8.0f * dpiScale_;
        auto drawButton = [&](const RECT& rc, const wchar_t* label, bool primary, bool hovered) {
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToRectF(rc), rad, rad);
            ID2D1SolidColorBrush* bg = primary
                ? (hovered ? accentHoverBrush.Get() : accentBrush.Get())
                : (hovered ? btnHoverBrush.Get() : pillBgBrush.Get());
            renderTarget_->FillRoundedRectangle(rr, bg);
            if (!primary) {
                renderTarget_->DrawRoundedRectangle(rr, pillBorderBrush.Get(), 1.0f);
            }
            if (textFormatBold_) {
                renderTarget_->DrawTextW(label, static_cast<UINT32>(wcslen(label)), textFormatBold_.Get(), rr.rect, whiteBrush.Get());
            }
        };
        drawButton(btnConfirm_, L"确认区域", true, hoveredButton_ == 1);
        drawButton(btnReselect_, L"重选", false, hoveredButton_ == 2);
        drawButton(btnCancel_, L"取消", false, hoveredButton_ == 3);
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
    const std::wstring hint = HasValidSelection() && !dragging_
        ? L"已选定区域 · 点击「确认区域」或按 Enter 确认 · 拖拽可重新框选 · Esc 取消"
        : L"按住鼠标左键拖拽框选录制区域 · 按 Esc 退出";
    const float bannerW = 470.0f * dpiScale_;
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
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                Finish(false);
                return 0;
            }
            if (wp == VK_RETURN && HasValidSelection()) {
                Finish(true);
                return 0;
            }
            break;

        case WM_RBUTTONUP:
            Finish(false);
            return 0;

        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (HasValidSelection() && !dragging_) {
                if (PtInRectSimple(btnConfirm_, pt)) {
                    Finish(true);
                    return 0;
                }
                if (PtInRectSimple(btnReselect_, pt)) {
                    hasSelection_ = false;
                    hoveredButton_ = 0;
                    Render();
                    return 0;
                }
                if (PtInRectSimple(btnCancel_, pt)) {
                    Finish(false);
                    return 0;
                }
            }
            SetCapture(hwnd);
            dragging_ = true;
            hasSelection_ = true;
            dragStart_ = pt;
            dragCurrent_ = pt;
            hoveredButton_ = 0;
            Render();
            return 0;
        }

        case WM_MOUSEMOVE: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            cursorPos_ = pt;
            if (dragging_) {
                dragCurrent_ = pt;
                Render();
                return 0;
            }
            int newHover = 0;
            if (HasValidSelection()) {
                if (PtInRectSimple(btnConfirm_, pt)) newHover = 1;
                else if (PtInRectSimple(btnReselect_, pt)) newHover = 2;
                else if (PtInRectSimple(btnCancel_, pt)) newHover = 3;
            }
            if (newHover != hoveredButton_ || !hasSelection_) {
                hoveredButton_ = newHover;
                SetCursor(LoadCursorW(nullptr, newHover != 0 ? IDC_HAND : IDC_CROSS));
                Render();
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (dragging_) {
                ReleaseCapture();
                dragging_ = false;
                dragCurrent_ = POINT{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                if (!HasValidSelection()) {
                    hasSelection_ = false;
                } else {
                    UpdateActionButtonsLayout();
                }
                Render();
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK:
            if (HasValidSelection()) {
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
