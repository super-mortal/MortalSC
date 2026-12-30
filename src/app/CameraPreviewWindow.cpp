#include "pch.h"
#include "CameraPreviewWindow.h"
#include "AppIcon.h"
#include "mortalsc/logger.h"

#include <windowsx.h>

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace mortalsc::ui {

namespace {

constexpr wchar_t kCameraPreviewClassName[] = L"MortalSC_CameraPreviewWindow_v1";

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

struct FloatCrop {
    float x = 0.0f;
    float y = 0.0f;
    float width = 1.0f;
    float height = 1.0f;
};

FloatCrop CoverCrop(uint32_t srcW, uint32_t srcH, float dstW, float dstH) {
    FloatCrop c{0.0f, 0.0f, static_cast<float>(std::max(1u, srcW)), static_cast<float>(std::max(1u, srcH))};
    if (srcW == 0 || srcH == 0 || dstW <= 0.0f || dstH <= 0.0f) {
        return c;
    }
    const float srcAspect = static_cast<float>(srcW) / static_cast<float>(srcH);
    const float dstAspect = dstW / dstH;
    if (srcAspect > dstAspect) {
        c.width = static_cast<float>(srcH) * dstAspect;
        c.x = (static_cast<float>(srcW) - c.width) * 0.5f;
    } else if (srcAspect < dstAspect) {
        c.height = static_cast<float>(srcW) / dstAspect;
        c.y = (static_cast<float>(srcH) - c.height) * 0.5f;
    }
    return c;
}

} // namespace

CameraPreviewWindow::~CameraPreviewWindow() {
    Hide();
}

bool CameraPreviewWindow::EnsureDirect2D() {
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
    if (!textFormat_) {
        dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            13.0f * dpiScale_, L"zh-CN", &textFormat_);
        if (textFormat_) {
            textFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            textFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!closeFormat_) {
        dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr,
            DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            14.0f * dpiScale_, L"zh-CN", &closeFormat_);
        if (closeFormat_) {
            closeFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            closeFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    return true;
}

void CameraPreviewWindow::DestroyBackbuffer() {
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
    dibW_ = 0;
    dibH_ = 0;
}

void CameraPreviewWindow::EnsureBackbuffer() {
    if (winW_ <= 0 || winH_ <= 0) return;
    if (memDc_ && dibBmp_ && dibW_ == winW_ && dibH_ == winH_) {
        return;
    }
    DestroyBackbuffer();
    HDC screenDc = GetDC(nullptr);
    memDc_ = CreateCompatibleDC(screenDc);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = winW_;
    bmi.bmiHeader.biHeight = -winH_;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    dibBmp_ = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screenDc);
    if (!memDc_ || !dibBmp_) {
        DestroyBackbuffer();
        return;
    }
    oldBmp_ = SelectObject(memDc_, dibBmp_);
    dibW_ = winW_;
    dibH_ = winH_;
}

void CameraPreviewWindow::ComputeWindowSize() {
    int newW = 0;
    int newH = 0;
    switch (shape_) {
        case mortalsc::CameraPreviewShape::Circle:
        case mortalsc::CameraPreviewShape::RoundedSquare: {
            const int side = static_cast<int>(std::lround(220.0f * dpiScale_));
            newW = side;
            newH = side;
            break;
        }
        case mortalsc::CameraPreviewShape::Native:
        default: {
            newW = static_cast<int>(std::lround(300.0f * dpiScale_));
            double aspect = 16.0 / 9.0;
            if (hasFrame_ && frame_.width > 0 && frame_.height > 0) {
                aspect = static_cast<double>(frame_.width) / static_cast<double>(frame_.height);
            }
            aspect = std::clamp(aspect, 9.0 / 16.0, 16.0 / 9.0);
            newH = static_cast<int>(std::lround(static_cast<double>(newW) / aspect));
            const int minH = static_cast<int>(std::lround(140.0f * dpiScale_));
            const int maxH = static_cast<int>(std::lround(430.0f * dpiScale_));
            newH = std::clamp(newH, minH, maxH);
            break;
        }
    }
    newW = std::max(64, newW);
    newH = std::max(64, newH);
    winW_ = newW;
    winH_ = newH;
}

void CameraPreviewWindow::ClampToVisibleScreen(int& x, int& y) const {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return;
    const int maxX = vx + std::max(0, vw - winW_);
    const int maxY = vy + std::max(0, vh - winH_);
    x = std::clamp(x, vx, std::max(vx, maxX));
    y = std::clamp(y, vy, std::max(vy, maxY));
}

void CameraPreviewWindow::ApplyWindowPos(int x, int y) {
    ClampToVisibleScreen(x, y);
    winX_ = x;
    winY_ = y;
    if (hwnd_) {
        SetWindowPos(hwnd_, HWND_TOPMOST, winX_, winY_, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
}

bool CameraPreviewWindow::Show(int32_t savedX, int32_t savedY, CameraPreviewCallbacks callbacks) {
    Hide();
    callbacks_ = std::move(callbacks);

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &CameraPreviewWindow::WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_SIZEALL);
    wc.lpszClassName = kCameraPreviewClassName;
    RegisterClassExW(&wc);

    // Calculate an initial size before creating the window so the first frame is correct.
    dpiScale_ = 1.0f;
    ComputeWindowSize();

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kCameraPreviewClassName,
        L"MortalSC Camera Preview",
        WS_POPUP,
        0, 0, winW_, winH_,
        nullptr, nullptr, hInst, this);
    if (!hwnd_) {
        mortalsc::LogError("Failed to create CameraPreviewWindow.");
        return false;
    }

    ExcludeWindowFromCapture(hwnd_, "CameraPreviewWindow");

    {
        UINT dpi = GetDpiForWindow(hwnd_);
        if (dpi > 0) {
            dpiScale_ = std::max(1.0f, static_cast<float>(dpi) / 96.0f);
        }
    }
    ComputeWindowSize();
    SetWindowPos(hwnd_, nullptr, 0, 0, winW_, winH_, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    int x = savedX;
    int y = savedY;
    if (x < 0 || y < 0) {
        HMONITOR prim = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        RECT work{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        if (prim && GetMonitorInfoW(prim, &mi)) {
            work = mi.rcWork;
        }
        const int pad = static_cast<int>(std::lround(24.0f * dpiScale_));
        x = work.right - winW_ - pad;
        y = work.bottom - winH_ - static_cast<int>(std::lround(120.0f * dpiScale_));
    }
    ClampToVisibleScreen(x, y);
    winX_ = x;
    winY_ = y;

    if (!EnsureDirect2D()) {
        Hide();
        return false;
    }

    dragging_ = false;
    hoverClose_ = false;
    mouseTracked_ = false;
    hasFrame_ = false;
    frame_ = mortalsc::CameraFrameSnapshot{};
    statusText_.clear();

    SetWindowPos(hwnd_, HWND_TOPMOST, winX_, winY_, winW_, winH_, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    Render();
    return true;
}

void CameraPreviewWindow::Hide() {
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
    DestroyBackbuffer();
    frameBitmap_.Reset();
    frameBrush_.Reset();
    bitmapW_ = 0;
    bitmapH_ = 0;
    renderTarget_.Reset();
    textFormat_.Reset();
    closeFormat_.Reset();
    dragging_ = false;
    hoverClose_ = false;
    mouseTracked_ = false;
    hasFrame_ = false;
    frame_ = mortalsc::CameraFrameSnapshot{};
    frameW_ = 0;
    frameH_ = 0;
    statusText_.clear();
}

void CameraPreviewWindow::SetShape(mortalsc::CameraPreviewShape shape) {
    if (shape_ == shape) return;
    shape_ = shape;
    const int oldCx = winX_ + winW_ / 2;
    const int oldCy = winY_ + winH_ / 2;
    ComputeWindowSize();
    int nx = oldCx - winW_ / 2;
    int ny = oldCy - winH_ / 2;
    ApplyWindowPos(nx, ny);
    if (hwnd_) {
        SetWindowPos(hwnd_, nullptr, 0, 0, winW_, winH_, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        Render();
    }
}

void CameraPreviewWindow::SetMirror(bool mirror) {
    if (mirror_ == mirror) return;
    mirror_ = mirror;
    if (hwnd_) Render();
}

void CameraPreviewWindow::SetFrame(const mortalsc::CameraFrameSnapshot& frame) {
    frame_ = frame;
    hasFrame_ = (frame_.width > 0 && frame_.height > 0 && !frame_.bgra.empty());
    if (hasFrame_) {
        frameW_ = frame_.width;
        frameH_ = frame_.height;
        if (shape_ == mortalsc::CameraPreviewShape::Native) {
            const double newAspect = static_cast<double>(frameW_) / static_cast<double>(std::max(1u, frameH_));
            const double curAspect = static_cast<double>(winW_) / static_cast<double>(std::max(1, winH_));
            if (std::fabs(newAspect - curAspect) > 0.03) {
                ComputeWindowSize();
                const int cx = winX_ + winW_ / 2;
                const int cy = winY_ + winH_ / 2;
                (void)cx;
                (void)cy;
                if (hwnd_) {
                    ClampToVisibleScreen(winX_, winY_);
                    SetWindowPos(hwnd_, nullptr, 0, 0, winW_, winH_, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                }
            }
        }
    }
    if (hwnd_) {
        Render();
    }
}

void CameraPreviewWindow::ClearFrame() {
    hasFrame_ = false;
    frame_ = mortalsc::CameraFrameSnapshot{};
    frameW_ = 0;
    frameH_ = 0;
    if (hwnd_) Render();
}

void CameraPreviewWindow::SetStatusText(const std::wstring& status) {
    if (statusText_ == status) return;
    statusText_ = status;
    if (hwnd_) Render();
}

void CameraPreviewWindow::RefreshLocalization() {
    if (hwnd_) Render();
}

RECT CameraPreviewWindow::CloseButtonRect() const {
    const int size = static_cast<int>(std::lround(24.0f * dpiScale_));
    const int pad = static_cast<int>(std::lround(8.0f * dpiScale_));
    return RECT{winW_ - size - pad, pad, winW_ - pad, pad + size};
}

void CameraPreviewWindow::Render() {
    if (!hwnd_ || !renderTarget_) return;
    EnsureBackbuffer();
    if (!memDc_ || !dibBmp_) return;

    RECT rcBind{0, 0, winW_, winH_};
    if (FAILED(renderTarget_->BindDC(memDc_, &rcBind))) {
        return;
    }

    renderTarget_->BeginDraw();
    renderTarget_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    renderTarget_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const float dpi = dpiScale_;
    const float W = static_cast<float>(winW_);
    const float H = static_cast<float>(winH_);
    const float inset = std::max(1.0f, static_cast<float>(std::lround(2.0f * dpi)));

    D2D1_RECT_F shapeRect = D2D1::RectF(inset, inset, W - inset, H - inset);
    float cornerRadius = 0.0f;
    switch (shape_) {
        case mortalsc::CameraPreviewShape::Circle:
            cornerRadius = -1.0f; // sentinel for ellipse
            break;
        case mortalsc::CameraPreviewShape::RoundedSquare:
            cornerRadius = std::min(W - 2 * inset, H - 2 * inset) * 0.22f;
            break;
        case mortalsc::CameraPreviewShape::Native:
        default:
            cornerRadius = std::min(14.0f * dpi, std::min(W, H) * 0.14f);
            break;
    }

    ComPtr<ID2D1SolidColorBrush> backdropBrush;
    ComPtr<ID2D1SolidColorBrush> borderBrush;
    ComPtr<ID2D1SolidColorBrush> textBrush;
    ComPtr<ID2D1SolidColorBrush> closeBgBrush;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.07f, 0.085f, 0.115f, 0.94f), &backdropBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.85f), &borderBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.94f, 0.95f, 0.98f, 0.92f), &textBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.05f, 0.07f, 0.72f), &closeBgBrush);

    auto fillShapeBackdrop = [&]() {
        if (cornerRadius < 0.0f) {
            D2D1_ELLIPSE e = D2D1::Ellipse(
                D2D1::Point2F(W * 0.5f, H * 0.5f), (W - 2 * inset) * 0.5f, (H - 2 * inset) * 0.5f);
            renderTarget_->FillEllipse(e, backdropBrush.Get());
        } else {
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(shapeRect, cornerRadius, cornerRadius);
            renderTarget_->FillRoundedRectangle(rr, backdropBrush.Get());
        }
    };

    if (hasFrame_) {
        if (!frameBitmap_ || bitmapW_ != frameW_ || bitmapH_ != frameH_) {
            frameBitmap_.Reset();
            frameBrush_.Reset();
            D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
            if (SUCCEEDED(renderTarget_->CreateBitmap(
                    D2D1::SizeU(frameW_, frameH_),
                    frame_.bgra.data(),
                    frameW_ * 4,
                    &bp,
                    &frameBitmap_))) {
                bitmapW_ = frameW_;
                bitmapH_ = frameH_;
                D2D1_BITMAP_BRUSH_PROPERTIES bbp{};
                bbp.extendModeX = D2D1_EXTEND_MODE_CLAMP;
                bbp.extendModeY = D2D1_EXTEND_MODE_CLAMP;
                bbp.interpolationMode = D2D1_BITMAP_INTERPOLATION_MODE_LINEAR;
                renderTarget_->CreateBitmapBrush(frameBitmap_.Get(), &bbp, nullptr, &frameBrush_);
            }
        } else {
            D2D1_RECT_U dst = D2D1::RectU(0, 0, frameW_, frameH_);
            frameBitmap_->CopyFromMemory(&dst, frame_.bgra.data(), frameW_ * 4);
        }
    }

    if (frameBrush_ && hasFrame_) {
        const float drawW = W - 2 * inset;
        const float drawH = H - 2 * inset;
        const FloatCrop cover = CoverCrop(frameW_, frameH_, drawW, drawH);
        const float sx = drawW / std::max(1.0f, cover.width);
        const float sy = drawH / std::max(1.0f, cover.height);

        D2D1::Matrix3x2F xform = mirror_
            ? (D2D1::Matrix3x2F::Translation(-cover.x, -cover.y) *
               D2D1::Matrix3x2F::Scale(-sx, sy) *
               D2D1::Matrix3x2F::Translation(W - inset, inset))
            : (D2D1::Matrix3x2F::Translation(-cover.x, -cover.y) *
               D2D1::Matrix3x2F::Scale(sx, sy) *
               D2D1::Matrix3x2F::Translation(inset, inset));
        frameBrush_->SetTransform(xform);

        if (cornerRadius < 0.0f) {
            D2D1_ELLIPSE e = D2D1::Ellipse(
                D2D1::Point2F(W * 0.5f, H * 0.5f), drawW * 0.5f, drawH * 0.5f);
            renderTarget_->FillEllipse(e, frameBrush_.Get());
        } else {
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(shapeRect, cornerRadius, cornerRadius);
            renderTarget_->FillRoundedRectangle(rr, frameBrush_.Get());
        }
    } else {
        fillShapeBackdrop();
        const std::wstring placeholder = statusText_.empty() ? TrSource(L"等待摄像头画面...") : statusText_;
        if (textFormat_) {
            renderTarget_->DrawTextW(
                placeholder.c_str(),
                static_cast<UINT32>(placeholder.size()),
                textFormat_.Get(),
                shapeRect,
                textBrush.Get());
        }
    }

    // Shape outline
    const float borderW = std::max(1.5f, 1.5f * dpi);
    if (cornerRadius < 0.0f) {
        D2D1_ELLIPSE e = D2D1::Ellipse(
            D2D1::Point2F(W * 0.5f, H * 0.5f),
            (W - 2 * inset) * 0.5f, (H - 2 * inset) * 0.5f);
        renderTarget_->DrawEllipse(e, borderBrush.Get(), borderW);
    } else {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(shapeRect, cornerRadius, cornerRadius);
        renderTarget_->DrawRoundedRectangle(rr, borderBrush.Get(), borderW);
    }

    // Hover close button (hides preview without touching recording)
    if (mouseTracked_ || dragging_ || hoverClose_) {
        const RECT rc = CloseButtonRect();
        const float cx = (static_cast<float>(rc.left) + static_cast<float>(rc.right)) * 0.5f;
        const float cy = (static_cast<float>(rc.top) + static_cast<float>(rc.bottom)) * 0.5f;
        const float r = std::min(static_cast<float>(rc.right - rc.left), static_cast<float>(rc.bottom - rc.top)) * 0.5f;
        renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), closeBgBrush.Get());
        if (hoverClose_) {
            renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), borderBrush.Get(), 1.0f);
        }
        if (closeFormat_) {
            renderTarget_->DrawTextW(L"×", 1, closeFormat_.Get(), ToRectF(rc), textBrush.Get());
        }
    }

    renderTarget_->EndDraw();

    POINT ptDst{winX_, winY_};
    SIZE sz{winW_, winH_};
    POINT ptSrc{0, 0};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(hwnd_, nullptr, &ptDst, &sz, memDc_, &ptSrc, 0, &bf, ULW_ALPHA);
}

LRESULT CALLBACK CameraPreviewWindow::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    CameraPreviewWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<CameraPreviewWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<CameraPreviewWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CameraPreviewWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_MOUSEMOVE: {
            if (!mouseTracked_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                mouseTracked_ = true;
                Render();
            }
            if (dragging_) {
                POINT cur{};
                GetCursorPos(&cur);
                int nx = cur.x - dragCursorOffset_.x;
                int ny = cur.y - dragCursorOffset_.y;
                ApplyWindowPos(nx, ny);
                return 0;
            }
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            const bool overClose = PtInRectSimple(CloseButtonRect(), pt);
            if (overClose != hoverClose_) {
                hoverClose_ = overClose;
                SetCursor(LoadCursorW(nullptr, hoverClose_ ? IDC_HAND : IDC_SIZEALL));
                Render();
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            mouseTracked_ = false;
            if (!dragging_) {
                hoverClose_ = false;
                Render();
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (PtInRectSimple(CloseButtonRect(), pt)) {
                if (callbacks_.onHideRequested) callbacks_.onHideRequested();
                return 0;
            }
            POINT cur{};
            GetCursorPos(&cur);
            RECT wr{};
            GetWindowRect(hwnd, &wr);
            dragCursorOffset_.x = cur.x - wr.left;
            dragCursorOffset_.y = cur.y - wr.top;
            dragging_ = true;
            SetCapture(hwnd);
            return 0;
        }

        case WM_LBUTTONUP: {
            if (dragging_) {
                dragging_ = false;
                ReleaseCapture();
                if (callbacks_.onPositionChanged) {
                    callbacks_.onPositionChanged(winX_, winY_);
                }
            }
            return 0;
        }

        case WM_CAPTURECHANGED: {
            if (dragging_) {
                dragging_ = false;
                if (callbacks_.onPositionChanged) {
                    callbacks_.onPositionChanged(winX_, winY_);
                }
            }
            return 0;
        }

        case WM_RBUTTONUP: {
            if (callbacks_.onHideRequested) callbacks_.onHideRequested();
            return 0;
        }

        case WM_SIZE: {
            if (wp != SIZE_MINIMIZED) {
                Render();
            }
            return 0;
        }

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace mortalsc::ui
