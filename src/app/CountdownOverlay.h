#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <chrono>
#include <functional>

namespace mortalsc::ui {

// Borderless topmost Direct2D animated 3-2-1 countdown overlay centered on the target monitor.
// Press Esc or click anywhere on the overlay to cancel. Excluded from capture via WDA_EXCLUDEFROMCAPTURE.
class CountdownOverlay {
public:
    using FinishedCallback = std::function<void(bool completed)>;

    CountdownOverlay() = default;
    ~CountdownOverlay();

    CountdownOverlay(const CountdownOverlay&) = delete;
    CountdownOverlay& operator=(const CountdownOverlay&) = delete;

    bool Start(int seconds, FinishedCallback onFinished, HMONITOR targetMonitor = nullptr);
    void Cancel();
    bool IsActive() const noexcept { return hwnd_ != nullptr; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool EnsureDirect2D();
    void Render();
    void Finish(bool completed);

    HWND hwnd_ = nullptr;
    int winX_ = 0;
    int winY_ = 0;
    int winW_ = 260;
    int winH_ = 260;
    float dpiScale_ = 1.0f;

    int totalSeconds_ = 3;
    std::chrono::steady_clock::time_point startTime_{};
    FinishedCallback onFinished_;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> numberFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> captionFormat_;

    HDC memDc_ = nullptr;
    HBITMAP dibBmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
};

} // namespace mortalsc::ui
