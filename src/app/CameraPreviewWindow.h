#pragma once

#include "mortalsc/camera_capture.h"
#include "mortalsc/types.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <vector>

namespace mortalsc::ui {

struct CameraPreviewCallbacks {
    std::function<void(int32_t x, int32_t y)> onPositionChanged;
    std::function<void()> onHideRequested;
};

// Always-on-top, borderless, draggable Direct2D live camera preview float window.
// Supports circle / rounded-square / native-aspect shapes and is excluded from
// screen capture via WDA_EXCLUDEFROMCAPTURE so it never records itself.
class CameraPreviewWindow {
public:
    CameraPreviewWindow() = default;
    ~CameraPreviewWindow();

    CameraPreviewWindow(const CameraPreviewWindow&) = delete;
    CameraPreviewWindow& operator=(const CameraPreviewWindow&) = delete;

    bool Show(int32_t savedX, int32_t savedY, CameraPreviewCallbacks callbacks);
    void Hide();
    bool IsVisible() const noexcept { return hwnd_ != nullptr; }

    void SetShape(mortalsc::CameraPreviewShape shape);
    void SetMirror(bool mirror);
    void SetFrame(const mortalsc::CameraFrameSnapshot& frame);
    void ClearFrame();
    void SetStatusText(const std::wstring& status);
    void RefreshLocalization();

    mortalsc::CameraPreviewShape Shape() const noexcept { return shape_; }
    int32_t X() const noexcept { return winX_; }
    int32_t Y() const noexcept { return winY_; }
    HWND Hwnd() const noexcept { return hwnd_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool EnsureDirect2D();
    void EnsureBackbuffer();
    void DestroyBackbuffer();
    void ComputeWindowSize();
    void ClampToVisibleScreen(int& x, int& y) const;
    void ApplyWindowPos(int x, int y);
    void Render();
    RECT CloseButtonRect() const;

    HWND hwnd_ = nullptr;
    int winX_ = 0;
    int winY_ = 0;
    int winW_ = 220;
    int winH_ = 220;
    float dpiScale_ = 1.0f;

    mortalsc::CameraPreviewShape shape_ = mortalsc::CameraPreviewShape::RoundedSquare;
    bool mirror_ = true;

    bool dragging_ = false;
    POINT dragCursorOffset_{};
    bool mouseTracked_ = false;
    bool hoverClose_ = false;

    mortalsc::CameraFrameSnapshot frame_{};
    bool hasFrame_ = false;
    uint32_t frameW_ = 0;
    uint32_t frameH_ = 0;
    std::wstring statusText_;

    CameraPreviewCallbacks callbacks_{};

    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> closeFormat_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> frameBitmap_;
    Microsoft::WRL::ComPtr<ID2D1BitmapBrush> frameBrush_;
    uint32_t bitmapW_ = 0;
    uint32_t bitmapH_ = 0;

    HDC memDc_ = nullptr;
    HBITMAP dibBmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    int dibW_ = 0;
    int dibH_ = 0;
};

} // namespace mortalsc::ui
