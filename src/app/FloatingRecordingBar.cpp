#include "pch.h"
#include "FloatingRecordingBar.h"
#include "AppIcon.h"
#include "mortalsc/logger.h"

#include <commctrl.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

#pragma comment(lib, "comctl32.lib")

using Microsoft::WRL::ComPtr;

namespace mortalsc::ui {

namespace {

constexpr wchar_t kFloatingBarClassName[] = L"MortalSC_FloatingRecordingBar_v1";
constexpr int kHotkeyMarkerId = 0x4D4B; // Ctrl+Alt+M
constexpr UINT_PTR kTimerPulseId = 10;

inline bool PtInRectSimple(const RECT& r, POINT pt) {
    return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom;
}

inline D2D1_RECT_F ToRectF(const RECT& r) {
    return D2D1::RectF(
        static_cast<float>(r.left),
        static_cast<float>(r.top),
        static_cast<float>(r.right),
        static_cast<float>(r.bottom));
}

std::wstring FormatElapsedMmSs(double sec) {
    int total = std::max(0, static_cast<int>(std::floor(sec)));
    int hrs = total / 3600;
    int mins = (total % 3600) / 60;
    int secs = total % 60;
    wchar_t buf[32];
    if (hrs > 0) {
        swprintf_s(buf, L"%02d:%02d:%02d", hrs, mins, secs);
    } else {
        swprintf_s(buf, L"%02d:%02d", mins, secs);
    }
    return buf;
}

} // namespace

FloatingRecordingBar::~FloatingRecordingBar() {
    Hide();
}

bool FloatingRecordingBar::EnsureDirect2D() {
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
    if (!timerFormat_) {
        dwriteFactory_->CreateTextFormat(
            L"Consolas",
            nullptr,
            DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            15.5f * dpiScale_,
            L"en-US",
            &timerFormat_);
        if (timerFormat_) {
            timerFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            timerFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!labelFormat_) {
        dwriteFactory_->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            12.5f * dpiScale_,
            L"zh-CN",
            &labelFormat_);
        if (labelFormat_) {
            labelFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            labelFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (!miniFormat_) {
        dwriteFactory_->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            9.5f * dpiScale_,
            L"en-US",
            &miniFormat_);
        if (miniFormat_) {
            miniFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            miniFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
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

void FloatingRecordingBar::ComputeLayout() {
    auto sc = [&](float dip) { return static_cast<int>(std::lround(dip * dpiScale_)); };
    const int padY = sc(10.0f);
    const int btnH = winH_ - padY * 2;
    const int rightPad = sc(12.0f);
    const int gap = sc(8.0f);

    const int stopW = sc(78.0f);
    const int markerW = sc(56.0f);
    const int pauseW = sc(38.0f);

    rcStopBtn_ = RECT{winW_ - rightPad - stopW, padY, winW_ - rightPad, winH_ - padY};
    rcMarkerBtn_ = RECT{rcStopBtn_.left - gap - markerW, padY, rcStopBtn_.left - gap, winH_ - padY};
    rcPauseBtn_ = RECT{rcMarkerBtn_.left - gap - pauseW, padY, rcMarkerBtn_.left - gap, winH_ - padY};
    (void)btnH;
}

void FloatingRecordingBar::ClampToVisibleScreen(int& x, int& y) const {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    x = std::clamp(x, vx + 8, std::max(vx + 8, vx + vw - winW_ - 8));
    y = std::clamp(y, vy + 8, std::max(vy + 8, vy + vh - winH_ - 8));
}

bool FloatingRecordingBar::Show(int32_t savedX, int32_t savedY, FloatingBarCallbacks callbacks) {
    Hide();
    callbacks_ = std::move(callbacks);

    HDC screenDc = GetDC(nullptr);
    int logDpi = screenDc ? GetDeviceCaps(screenDc, LOGPIXELSX) : 96;
    if (screenDc) ReleaseDC(nullptr, screenDc);
    dpiScale_ = std::max(1.0f, static_cast<float>(logDpi) / 96.0f);

    winW_ = static_cast<int>(std::lround(456.0f * dpiScale_));
    winH_ = static_cast<int>(std::lround(56.0f * dpiScale_));
    ComputeLayout();

    if (savedX >= 0 && savedY >= 0) {
        winX_ = savedX;
        winY_ = savedY;
        ClampToVisibleScreen(winX_, winY_);
    } else {
        HMONITOR prim = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(prim, &mi);
        winX_ = (mi.rcWork.left + mi.rcWork.right - winW_) / 2;
        winY_ = mi.rcWork.bottom - winH_ - static_cast<int>(std::lround(28.0f * dpiScale_));
    }

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &FloatingRecordingBar::WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kFloatingBarClassName;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kFloatingBarClassName,
        L"MortalSC Recording Bar",
        WS_POPUP,
        winX_, winY_, winW_, winH_,
        nullptr,
        nullptr,
        hInst,
        this);

    if (!hwnd_) {
        mortalsc::LogError("Failed to create FloatingRecordingBar window.");
        return false;
    }

    ExcludeWindowFromCapture(hwnd_, "FloatingRecordingBar");

    // Native tooltip control (also excluded from capture)
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_WIN95_CLASSES};
    InitCommonControlsEx(&icc);
    tooltipHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST,
        TOOLTIPS_CLASSW,
        nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        hwnd_,
        nullptr,
        hInst,
        nullptr);
    if (tooltipHwnd_) {
        ExcludeWindowFromCapture(tooltipHwnd_, "FloatingBarTooltip");
        TTTOOLINFOW ti{};
        ti.cbSize = sizeof(ti);
        ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
        ti.hwnd = hwnd_;
        ti.uId = reinterpret_cast<UINT_PTR>(hwnd_);
        ti.lpszText = const_cast<LPWSTR>(L"拖动可移动录制条位置");
        SendMessageW(tooltipHwnd_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
        SendMessageW(tooltipHwnd_, TTM_SETMAXTIPWIDTH, 0, 320);
    }

    // Register global marker hotkey Ctrl+Alt+M
    hotkeyRegistered_ = (RegisterHotKey(hwnd_, kHotkeyMarkerId, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'M') != FALSE);
    if (hotkeyRegistered_) {
        mortalsc::LogInfo("Global marker hotkey Ctrl+Alt+M registered.");
    } else {
        mortalsc::LogWarn("Failed to register global hotkey Ctrl+Alt+M (may conflict with another application).");
    }

    if (!EnsureDirect2D()) {
        Hide();
        return false;
    }

    showTime_ = std::chrono::steady_clock::now();
    lastMarkerFlash_ = showTime_ - std::chrono::seconds(10);
    state_ = mortalsc::RecorderState::Recording;
    activeDurationSec_ = 0.0;
    markerCount_ = 0;
    smoothSysLevel_ = 0.0f;
    smoothMicLevel_ = 0.0f;

    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    SetTimer(hwnd_, kTimerPulseId, 50, nullptr);
    Render();
    return true;
}

void FloatingRecordingBar::Hide() {
    if (hwnd_) {
        KillTimer(hwnd_, kTimerPulseId);
        if (hotkeyRegistered_) {
            UnregisterHotKey(hwnd_, kHotkeyMarkerId);
            hotkeyRegistered_ = false;
        }
        if (tooltipHwnd_) {
            DestroyWindow(tooltipHwnd_);
            tooltipHwnd_ = nullptr;
        }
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
    timerFormat_.Reset();
    labelFormat_.Reset();
    miniFormat_.Reset();
    renderTarget_.Reset();
    dragging_ = false;
    hoveredBtn_ = 0;
    pressedBtn_ = 0;
}

void FloatingRecordingBar::UpdateTelemetry(
    mortalsc::RecorderState state,
    double activeDurationSec,
    const mortalsc::AudioLevels& levels,
    size_t markerCount)
{
    state_ = state;
    activeDurationSec_ = activeDurationSec;
    sysActive_ = levels.systemActive;
    micActive_ = levels.micActive;
    markerCount_ = markerCount;

    // Smooth visual response for audio bars (fast attack, smooth release)
    const float sysTarget = std::clamp(levels.systemPeak * 1.4f, 0.0f, 1.0f);
    const float micTarget = std::clamp(levels.micPeak * 1.6f, 0.0f, 1.0f);
    smoothSysLevel_ = (sysTarget > smoothSysLevel_) ? sysTarget : (smoothSysLevel_ * 0.72f + sysTarget * 0.28f);
    smoothMicLevel_ = (micTarget > smoothMicLevel_) ? micTarget : (smoothMicLevel_ * 0.72f + micTarget * 0.28f);

    if (hwnd_) {
        Render();
    }
}

void FloatingRecordingBar::TriggerMarkerFeedback() {
    lastMarkerFlash_ = std::chrono::steady_clock::now();
    if (hwnd_) {
        Render();
    }
}

void FloatingRecordingBar::UpdateTooltipText(int hoveredButton) {
    if (!tooltipHwnd_ || !hwnd_) return;
    std::wstring text;
    switch (hoveredButton) {
        case 1:
            text = (state_ == mortalsc::RecorderState::Paused) ? L"继续录制" : L"暂停录制";
            break;
        case 2:
            text = hotkeyRegistered_ ? L"添加时间轴标记 (Ctrl+Alt+M)" : L"添加时间轴标记 (热键 Ctrl+Alt+M 被占用)";
            break;
        case 3:
            text = L"结束录制并保存视频";
            break;
        default:
            text = L"拖动可调整悬浮录制条位置";
            break;
    }
    TTTOOLINFOW ti{};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND;
    ti.hwnd = hwnd_;
    ti.uId = reinterpret_cast<UINT_PTR>(hwnd_);
    ti.lpszText = const_cast<LPWSTR>(text.c_str());
    SendMessageW(tooltipHwnd_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
}

void FloatingRecordingBar::Render() {
    if (!hwnd_ || !renderTarget_ || !memDc_) return;

    RECT rcBind{0, 0, winW_, winH_};
    if (FAILED(renderTarget_->BindDC(memDc_, &rcBind))) return;

    const auto now = std::chrono::steady_clock::now();
    const double tPulse = std::chrono::duration<double>(now - showTime_).count();
    const double tMarker = std::chrono::duration<double>(now - lastMarkerFlash_).count();
    const float markerFlash = static_cast<float>(std::clamp(1.0 - tMarker / 0.85, 0.0, 1.0));

    renderTarget_->BeginDraw();
    renderTarget_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    renderTarget_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    ComPtr<ID2D1SolidColorBrush> capsuleBg;
    ComPtr<ID2D1SolidColorBrush> capsuleBorder;
    ComPtr<ID2D1SolidColorBrush> gripBrush;
    ComPtr<ID2D1SolidColorBrush> dotBrush;
    ComPtr<ID2D1SolidColorBrush> dotGlowBrush;
    ComPtr<ID2D1SolidColorBrush> textPrimary;
    ComPtr<ID2D1SolidColorBrush> textMuted;
    ComPtr<ID2D1SolidColorBrush> meterTrack;
    ComPtr<ID2D1SolidColorBrush> sysBarBrush;
    ComPtr<ID2D1SolidColorBrush> micBarBrush;
    ComPtr<ID2D1SolidColorBrush> btnFill;
    ComPtr<ID2D1SolidColorBrush> btnHover;
    ComPtr<ID2D1SolidColorBrush> dividerBrush;
    ComPtr<ID2D1SolidColorBrush> stopBg;
    ComPtr<ID2D1SolidColorBrush> stopHover;
    ComPtr<ID2D1SolidColorBrush> markerCyan;

    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.075f, 0.090f, 0.122f, 0.93f), &capsuleBg);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &capsuleBorder);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f), &gripBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f), &textPrimary);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.60f, 0.64f, 0.72f, 1.0f), &textMuted);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), &meterTrack);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.063f, 0.725f, 0.506f, 1.0f), &sysBarBrush); // Emerald
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.976f, 0.451f, 0.086f, 1.0f), &micBarBrush); // Warm Orange
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f), &btnFill);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &btnHover);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), &dividerBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.937f, 0.267f, 0.267f, 1.0f), &stopBg);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.973f, 0.443f, 0.443f, 1.0f), &stopHover);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.220f, 0.741f, 0.973f, 0.28f + 0.55f * markerFlash), &markerCyan);

    const bool isPaused = (state_ == mortalsc::RecorderState::Paused);
    if (isPaused) {
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.961f, 0.620f, 0.043f, 1.0f), &dotBrush);
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.961f, 0.620f, 0.043f, 0.25f), &dotGlowBrush);
    } else {
        const float pulse = 0.55f + 0.45f * static_cast<float>(std::sin(tPulse * 4.0));
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.937f, 0.267f, 0.267f, 1.0f), &dotBrush);
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.937f, 0.267f, 0.267f, 0.18f + 0.25f * pulse), &dotGlowBrush);
    }

    const float s = dpiScale_;
    const float W = static_cast<float>(winW_);
    const float H = static_cast<float>(winH_);
    const float inset = 2.0f * s;
    const float radius = (H - inset * 2.0f) * 0.5f;

    // Outer frosted capsule
    D2D1_ROUNDED_RECT capsule = D2D1::RoundedRect(D2D1::RectF(inset, inset, W - inset, H - inset), radius, radius);
    renderTarget_->FillRoundedRectangle(capsule, capsuleBg.Get());
    renderTarget_->DrawRoundedRectangle(capsule, capsuleBorder.Get(), 1.2f * s);

    // 6-dot drag grip on left
    const float gripX = 16.0f * s;
    const float cy = H * 0.5f;
    for (int col = 0; col < 2; ++col) {
        for (int row = -1; row <= 1; ++row) {
            renderTarget_->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(gripX + col * 5.0f * s, cy + row * 5.5f * s), 1.35f * s, 1.35f * s),
                gripBrush.Get());
        }
    }

    // Status indicator dot (pulsing red or steady amber)
    const float dotCx = 39.0f * s;
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotCx, cy), 9.0f * s, 9.0f * s), dotGlowBrush.Get());
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotCx, cy), 4.6f * s, 4.6f * s), dotBrush.Get());

    // Monospace timer
    const std::wstring timeText = FormatElapsedMmSs(activeDurationSec_);
    if (timerFormat_) {
        renderTarget_->DrawTextW(
            timeText.c_str(),
            static_cast<UINT32>(timeText.size()),
            timerFormat_.Get(),
            D2D1::RectF(54.0f * s, 0.0f, 132.0f * s, H),
            textPrimary.Get());
    }

    // Subtle divider
    renderTarget_->DrawLine(
        D2D1::Point2F(132.0f * s, 14.0f * s),
        D2D1::Point2F(132.0f * s, H - 14.0f * s),
        dividerBrush.Get(), 1.0f * s);

    // Compact dual audio meters (SYS + MIC)
    const float meterLabelX = 142.0f * s;
    const float meterBarX = 168.0f * s;
    const float meterBarW = 64.0f * s;
    const float meterBarH = 5.5f * s;

    auto drawMeterRow = [&](float rowCy, const wchar_t* tag, bool active, float level, ID2D1SolidColorBrush* fillBrush) {
        if (miniFormat_) {
            renderTarget_->DrawTextW(
                tag, static_cast<UINT32>(wcslen(tag)), miniFormat_.Get(),
                D2D1::RectF(meterLabelX, rowCy - 7.0f * s, meterBarX - 2.0f * s, rowCy + 7.0f * s),
                active ? textPrimary.Get() : textMuted.Get());
        }
        D2D1_ROUNDED_RECT track = D2D1::RoundedRect(
            D2D1::RectF(meterBarX, rowCy - meterBarH * 0.5f, meterBarX + meterBarW, rowCy + meterBarH * 0.5f),
            meterBarH * 0.5f, meterBarH * 0.5f);
        renderTarget_->FillRoundedRectangle(track, meterTrack.Get());
        if (active && level > 0.01f) {
            const float fw = std::max(meterBarH, meterBarW * std::clamp(level, 0.0f, 1.0f));
            D2D1_ROUNDED_RECT fill = D2D1::RoundedRect(
                D2D1::RectF(meterBarX, rowCy - meterBarH * 0.5f, meterBarX + fw, rowCy + meterBarH * 0.5f),
                meterBarH * 0.5f, meterBarH * 0.5f);
            renderTarget_->FillRoundedRectangle(fill, fillBrush);
        }
    };
    drawMeterRow(cy - 8.0f * s, L"SYS", sysActive_, smoothSysLevel_, sysBarBrush.Get());
    drawMeterRow(cy + 8.0f * s, L"MIC", micActive_, smoothMicLevel_, micBarBrush.Get());

    // Pause / Resume button
    {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToRectF(rcPauseBtn_), 10.0f * s, 10.0f * s);
        renderTarget_->FillRoundedRectangle(rr, hoveredBtn_ == 1 ? btnHover.Get() : btnFill.Get());
        const float bx = (rcPauseBtn_.left + rcPauseBtn_.right) * 0.5f;
        const float by = (rcPauseBtn_.top + rcPauseBtn_.bottom) * 0.5f;
        if (isPaused) {
            // Play triangle
            ComPtr<ID2D1PathGeometry> tri;
            if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&tri))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(tri->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(bx - 4.0f * s, by - 6.5f * s), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(bx + 6.5f * s, by));
                    sink->AddLine(D2D1::Point2F(bx - 4.0f * s, by + 6.5f * s));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                    renderTarget_->FillGeometry(tri.Get(), dotBrush.Get());
                }
            }
        } else {
            // Pause double bars
            const float bw = 3.2f * s;
            const float bh = 12.0f * s;
            renderTarget_->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(bx - 4.8f * s, by - bh * 0.5f, bx - 4.8f * s + bw, by + bh * 0.5f), 1.5f * s, 1.5f * s),
                textPrimary.Get());
            renderTarget_->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(bx + 1.6f * s, by - bh * 0.5f, bx + 1.6f * s + bw, by + bh * 0.5f), 1.5f * s, 1.5f * s),
                textPrimary.Get());
        }
    }

    // Marker button (flag icon + count / +1 cyan flash)
    {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToRectF(rcMarkerBtn_), 10.0f * s, 10.0f * s);
        if (markerFlash > 0.02f) {
            renderTarget_->FillRoundedRectangle(rr, markerCyan.Get());
        } else {
            renderTarget_->FillRoundedRectangle(rr, hoveredBtn_ == 2 ? btnHover.Get() : btnFill.Get());
        }

        // Small bookmark/flag icon on left side of button
        const float fx = static_cast<float>(rcMarkerBtn_.left) + 12.0f * s;
        const float fy = cy - 6.0f * s;
        ComPtr<ID2D1PathGeometry> flagGeo;
        if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&flagGeo))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(flagGeo->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(fx, fy), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(fx + 9.0f * s, fy));
                sink->AddLine(D2D1::Point2F(fx + 9.0f * s, fy + 12.5f * s));
                sink->AddLine(D2D1::Point2F(fx + 4.5f * s, fy + 9.0f * s));
                sink->AddLine(D2D1::Point2F(fx, fy + 12.5f * s));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                renderTarget_->FillGeometry(flagGeo.Get(), textPrimary.Get());
            }
        }
        const std::wstring mLabel = (markerFlash > 0.15f)
            ? L"+1"
            : (markerCount_ > 0 ? std::to_wstring(markerCount_) : L"标");
        if (labelFormat_) {
            renderTarget_->DrawTextW(
                mLabel.c_str(),
                static_cast<UINT32>(mLabel.size()),
                labelFormat_.Get(),
                D2D1::RectF(static_cast<float>(rcMarkerBtn_.left) + 21.0f * s, static_cast<float>(rcMarkerBtn_.top),
                            static_cast<float>(rcMarkerBtn_.right) - 4.0f * s, static_cast<float>(rcMarkerBtn_.bottom)),
                textPrimary.Get());
        }
    }

    // Stop pill button
    {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToRectF(rcStopBtn_), 11.0f * s, 11.0f * s);
        renderTarget_->FillRoundedRectangle(rr, hoveredBtn_ == 3 ? stopHover.Get() : stopBg.Get());

        // White rounded square stop icon
        const float sx = static_cast<float>(rcStopBtn_.left) + 14.0f * s;
        renderTarget_->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(sx, cy - 5.0f * s, sx + 10.0f * s, cy + 5.0f * s), 2.2f * s, 2.2f * s),
            textPrimary.Get());

        const wchar_t* stopLabel = L"结束";
        if (labelFormat_) {
            renderTarget_->DrawTextW(
                stopLabel, 2, labelFormat_.Get(),
                D2D1::RectF(static_cast<float>(rcStopBtn_.left) + 24.0f * s, static_cast<float>(rcStopBtn_.top),
                            static_cast<float>(rcStopBtn_.right) - 6.0f * s, static_cast<float>(rcStopBtn_.bottom)),
                textPrimary.Get());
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

LRESULT CALLBACK FloatingRecordingBar::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    FloatingRecordingBar* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<FloatingRecordingBar*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<FloatingRecordingBar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT FloatingRecordingBar::HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TIMER:
            if (wp == kTimerPulseId) {
                Render();
                return 0;
            }
            break;

        case WM_HOTKEY:
            if (static_cast<int>(wp) == kHotkeyMarkerId) {
                TriggerMarkerFeedback();
                if (callbacks_.onAddMarker) callbacks_.onAddMarker();
                return 0;
            }
            break;

        case WM_MOUSEMOVE: {
            if (!mouseTracked_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                mouseTracked_ = true;
            }
            if (dragging_) {
                POINT cur{};
                GetCursorPos(&cur);
                int nx = cur.x - dragCursorOffset_.x;
                int ny = cur.y - dragCursorOffset_.y;
                ClampToVisibleScreen(nx, ny);
                winX_ = nx;
                winY_ = ny;
                SetWindowPos(hwnd, HWND_TOPMOST, winX_, winY_, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                return 0;
            }
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            int newHover = 0;
            if (PtInRectSimple(rcPauseBtn_, pt)) newHover = 1;
            else if (PtInRectSimple(rcMarkerBtn_, pt)) newHover = 2;
            else if (PtInRectSimple(rcStopBtn_, pt)) newHover = 3;

            if (newHover != hoveredBtn_) {
                hoveredBtn_ = newHover;
                UpdateTooltipText(hoveredBtn_);
                Render();
            }
            SetCursor(LoadCursorW(nullptr, newHover != 0 ? IDC_HAND : IDC_SIZEALL));
            return 0;
        }

        case WM_MOUSELEAVE:
            mouseTracked_ = false;
            if (hoveredBtn_ != 0) {
                hoveredBtn_ = 0;
                Render();
            }
            return 0;

        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (PtInRectSimple(rcPauseBtn_, pt)) {
                pressedBtn_ = 1;
                SetCapture(hwnd);
                return 0;
            }
            if (PtInRectSimple(rcMarkerBtn_, pt)) {
                pressedBtn_ = 2;
                SetCapture(hwnd);
                return 0;
            }
            if (PtInRectSimple(rcStopBtn_, pt)) {
                pressedBtn_ = 3;
                SetCapture(hwnd);
                return 0;
            }
            // Start dragging the capsule
            POINT cur{};
            GetCursorPos(&cur);
            dragCursorOffset_.x = cur.x - winX_;
            dragCursorOffset_.y = cur.y - winY_;
            dragging_ = true;
            SetCapture(hwnd);
            return 0;
        }

        case WM_LBUTTONUP: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (dragging_) {
                dragging_ = false;
                ReleaseCapture();
                if (callbacks_.onPositionChanged) {
                    callbacks_.onPositionChanged(winX_, winY_);
                }
                return 0;
            }
            if (pressedBtn_ != 0) {
                int fired = pressedBtn_;
                pressedBtn_ = 0;
                ReleaseCapture();
                if (fired == 1 && PtInRectSimple(rcPauseBtn_, pt)) {
                    if (callbacks_.onTogglePause) callbacks_.onTogglePause();
                } else if (fired == 2 && PtInRectSimple(rcMarkerBtn_, pt)) {
                    TriggerMarkerFeedback();
                    if (callbacks_.onAddMarker) callbacks_.onAddMarker();
                } else if (fired == 3 && PtInRectSimple(rcStopBtn_, pt)) {
                    if (callbacks_.onStop) callbacks_.onStop();
                }
                return 0;
            }
            break;
        }

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace mortalsc::ui
