#include "pch.h"
#include "CountdownOverlay.h"
#include "AppIcon.h"

#include <algorithm>
#include <cmath>
#include <string>

using Microsoft::WRL::ComPtr;

namespace mortalsc::ui {

namespace {

constexpr wchar_t kCountdownClassName[] = L"MortalSC_CountdownOverlay_v1";
constexpr UINT_PTR kTimerAnimId = 1;
constexpr float kPi = 3.14159265358979323846f;

} // namespace

CountdownOverlay::~CountdownOverlay() {
    Cancel();
}

bool CountdownOverlay::EnsureDirect2D() {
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
    if (!numberFormat_) {
        dwriteFactory_->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            76.0f * dpiScale_,
            L"en-US",
            &numberFormat_);
        if (numberFormat_) {
            numberFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            numberFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!captionFormat_) {
        dwriteFactory_->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            12.5f * dpiScale_,
            L"zh-CN",
            &captionFormat_);
        if (captionFormat_) {
            captionFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            captionFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!memDc_) {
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
        if (!memDc_ || !dibBmp_) return false;
        oldBmp_ = SelectObject(memDc_, dibBmp_);
    }
    return true;
}

bool CountdownOverlay::Start(int seconds, FinishedCallback onFinished, HMONITOR targetMonitor) {
    Cancel();
    if (seconds <= 0) {
        if (onFinished) onFinished(true);
        return true;
    }

    totalSeconds_ = seconds;
    onFinished_ = std::move(onFinished);

    if (!targetMonitor) {
        targetMonitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(targetMonitor, &mi);

    HDC screenDc = GetDC(nullptr);
    int logDpi = screenDc ? GetDeviceCaps(screenDc, LOGPIXELSX) : 96;
    if (screenDc) ReleaseDC(nullptr, screenDc);
    dpiScale_ = std::max(1.0f, static_cast<float>(logDpi) / 96.0f);

    winW_ = static_cast<int>(std::lround(260.0f * dpiScale_));
    winH_ = static_cast<int>(std::lround(260.0f * dpiScale_));
    winX_ = (mi.rcWork.left + mi.rcWork.right - winW_) / 2;
    winY_ = (mi.rcWork.top + mi.rcWork.bottom - winH_) / 2;

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &CountdownOverlay::WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    wc.lpszClassName = kCountdownClassName;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kCountdownClassName,
        L"MortalSC Countdown",
        WS_POPUP,
        winX_, winY_, winW_, winH_,
        nullptr,
        nullptr,
        hInst,
        this);

    if (!hwnd_) return false;

    ExcludeWindowFromCapture(hwnd_, "CountdownOverlay");

    if (!EnsureDirect2D()) {
        Cancel();
        return false;
    }

    startTime_ = std::chrono::steady_clock::now();
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    SetTimer(hwnd_, kTimerAnimId, 16, nullptr);
    Render();
    return true;
}

void CountdownOverlay::Cancel() {
    if (hwnd_) {
        KillTimer(hwnd_, kTimerAnimId);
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
    numberFormat_.Reset();
    captionFormat_.Reset();
    renderTarget_.Reset();
    onFinished_ = nullptr;
}

void CountdownOverlay::Finish(bool completed) {
    auto cb = std::move(onFinished_);
    Cancel();
    if (cb) {
        cb(completed);
    }
}

void CountdownOverlay::Render() {
    if (!hwnd_ || !renderTarget_ || !memDc_) return;

    const auto now = std::chrono::steady_clock::now();
    const double elapsedSec = std::chrono::duration<double>(now - startTime_).count();
    if (elapsedSec >= static_cast<double>(totalSeconds_)) {
        Finish(true);
        return;
    }

    const int currentNum = totalSeconds_ - static_cast<int>(std::floor(elapsedSec));
    const double fracInSec = elapsedSec - std::floor(elapsedSec); // 0.0 -> 1.0

    RECT rcBind{0, 0, winW_, winH_};
    if (FAILED(renderTarget_->BindDC(memDc_, &rcBind))) return;

    renderTarget_->BeginDraw();
    renderTarget_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    renderTarget_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    ComPtr<ID2D1SolidColorBrush> bgBrush;
    ComPtr<ID2D1SolidColorBrush> borderBrush;
    ComPtr<ID2D1SolidColorBrush> trackBrush;
    ComPtr<ID2D1SolidColorBrush> accentBrush;
    ComPtr<ID2D1SolidColorBrush> textBrush;
    ComPtr<ID2D1SolidColorBrush> mutedBrush;

    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.082f, 0.098f, 0.133f, 0.92f), &bgBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &borderBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), &trackBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.976f, 0.451f, 0.086f, 1.0f), &accentBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.98f, 1.0f, 1.0f), &textBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.65f, 0.69f, 0.76f, 0.95f), &mutedBrush);

    const float pad = 10.0f * dpiScale_;
    const float W = static_cast<float>(winW_);
    const float H = static_cast<float>(winH_);
    const float radius = 28.0f * dpiScale_;

    D2D1_ROUNDED_RECT card = D2D1::RoundedRect(D2D1::RectF(pad, pad, W - pad, H - pad), radius, radius);
    renderTarget_->FillRoundedRectangle(card, bgBrush.Get());
    renderTarget_->DrawRoundedRectangle(card, borderBrush.Get(), 1.25f * dpiScale_);

    // Circular progress ring
    const float cx = W * 0.5f;
    const float cy = H * 0.45f;
    const float ringR = 68.0f * dpiScale_;
    const float ringStroke = 6.0f * dpiScale_;
    renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), ringR, ringR), trackBrush.Get(), ringStroke);

    const float remainAngle = static_cast<float>((1.0 - fracInSec) * 2.0 * kPi);
    if (remainAngle > 0.02f) {
        ComPtr<ID2D1PathGeometry> arcGeo;
        if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&arcGeo))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(arcGeo->Open(&sink))) {
                const float startA = -kPi * 0.5f;
                const float endA = startA + remainAngle;
                D2D1_POINT_2F p0{cx + ringR * std::cos(startA), cy + ringR * std::sin(startA)};
                D2D1_POINT_2F p1{cx + ringR * std::cos(endA), cy + ringR * std::sin(endA)};
                sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
                D2D1_ARC_SEGMENT seg{};
                seg.point = p1;
                seg.size = D2D1::SizeF(ringR, ringR);
                seg.sweepDirection = D2D1_SWEEP_DIRECTION_CLOCKWISE;
                seg.arcSize = (remainAngle > kPi) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL;
                sink->AddArc(seg);
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();

                ComPtr<ID2D1StrokeStyle> roundCap;
                D2D1_STROKE_STYLE_PROPERTIES ssp = D2D1::StrokeStyleProperties(
                    D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND);
                d2dFactory_->CreateStrokeStyle(ssp, nullptr, 0, &roundCap);
                renderTarget_->DrawGeometry(arcGeo.Get(), accentBrush.Get(), ringStroke, roundCap.Get());
            }
        }
    }

    // Subtle pop scale animation on first 220ms of each second
    const float popT = static_cast<float>(std::min(1.0, fracInSec / 0.22));
    const float scale = 0.86f + 0.14f * (1.0f - (1.0f - popT) * (1.0f - popT));
    renderTarget_->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale, D2D1::Point2F(cx, cy)));
    const std::wstring numStr = std::to_wstring(std::max(1, currentNum));
    if (numberFormat_) {
        renderTarget_->DrawTextW(
            numStr.c_str(),
            static_cast<UINT32>(numStr.size()),
            numberFormat_.Get(),
            D2D1::RectF(cx - ringR, cy - ringR, cx + ringR, cy + ringR),
            textBrush.Get());
    }
    renderTarget_->SetTransform(D2D1::Matrix3x2F::Identity());

    // Bottom cancel hint
    const std::wstring hint = TrSource(L"点击或按 Esc 取消");
    if (captionFormat_) {
        renderTarget_->DrawTextW(
            hint.c_str(),
            static_cast<UINT32>(hint.size()),
            captionFormat_.Get(),
            D2D1::RectF(pad, H - pad - 38.0f * dpiScale_, W - pad, H - pad - 10.0f * dpiScale_),
            mutedBrush.Get());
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

LRESULT CALLBACK CountdownOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    CountdownOverlay* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<CountdownOverlay*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<CountdownOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CountdownOverlay::HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TIMER:
            if (wp == kTimerAnimId) {
                Render();
                return 0;
            }
            break;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                Finish(false);
                return 0;
            }
            break;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
            Finish(false);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace mortalsc::ui
