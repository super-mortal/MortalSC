#pragma once

#include "mortalsc/types.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <chrono>
#include <functional>
#include <string>

namespace mortalsc::ui {

struct FloatingBarCallbacks {
    std::function<void()> onTogglePause;
    std::function<void()> onAddMarker;
    std::function<void()> onStop;
    std::function<void(int32_t x, int32_t y)> onPositionChanged;
};

// Topmost borderless draggable Direct2D dark-glass recording control capsule.
// Excluded from screen capture via WDA_EXCLUDEFROMCAPTURE.
// Registers global hotkey Ctrl+Alt+M for timeline marker creation.
class FloatingRecordingBar {
public:
    FloatingRecordingBar() = default;
    ~FloatingRecordingBar();

    FloatingRecordingBar(const FloatingRecordingBar&) = delete;
    FloatingRecordingBar& operator=(const FloatingRecordingBar&) = delete;

    bool Show(int32_t savedX, int32_t savedY, FloatingBarCallbacks callbacks);
    void Hide();
    bool IsVisible() const noexcept { return hwnd_ != nullptr; }

    void UpdateTelemetry(
        mortalsc::RecorderState state,
        double activeDurationSec,
        const mortalsc::AudioLevels& levels,
        size_t markerCount);

    void TriggerMarkerFeedback();
    bool IsHotkeyRegistered() const noexcept { return hotkeyRegistered_; }
    HWND Hwnd() const noexcept { return hwnd_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool EnsureDirect2D();
    void ComputeLayout();
    void UpdateTooltipText(int hoveredButton);
    void ClampToVisibleScreen(int& x, int& y) const;
    void Render();

    HWND hwnd_ = nullptr;
    HWND tooltipHwnd_ = nullptr;
    bool hotkeyRegistered_ = false;
    bool mouseTracked_ = false;

    int winX_ = 0;
    int winY_ = 0;
    int winW_ = 456;
    int winH_ = 56;
    float dpiScale_ = 1.0f;

    bool dragging_ = false;
    POINT dragCursorOffset_{};

    RECT rcPauseBtn_{};
    RECT rcMarkerBtn_{};
    RECT rcStopBtn_{};
    int hoveredBtn_ = 0; // 0=none, 1=pause, 2=marker, 3=stop
    int pressedBtn_ = 0;

    mortalsc::RecorderState state_ = mortalsc::RecorderState::Recording;
    double activeDurationSec_ = 0.0;
    float smoothSysLevel_ = 0.0f;
    float smoothMicLevel_ = 0.0f;
    bool sysActive_ = false;
    bool micActive_ = false;
    size_t markerCount_ = 0;
    std::chrono::steady_clock::time_point lastMarkerFlash_{};
    std::chrono::steady_clock::time_point showTime_{};

    FloatingBarCallbacks callbacks_{};

    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> timerFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> labelFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> miniFormat_;

    HDC memDc_ = nullptr;
    HBITMAP dibBmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
};

} // namespace mortalsc::ui
