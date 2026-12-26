#pragma once

#include "mortalsc/types.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <functional>

namespace mortalsc::ui {

// Full-virtual-desktop borderless Direct2D region selection overlay.
// Returns selected region in physical virtual-screen coordinates.
class RegionSelectorOverlay {
public:
    using CompletedCallback = std::function<void(bool accepted, mortalsc::RegionRect physicalRegion)>;

    RegionSelectorOverlay() = default;
    ~RegionSelectorOverlay();

    RegionSelectorOverlay(const RegionSelectorOverlay&) = delete;
    RegionSelectorOverlay& operator=(const RegionSelectorOverlay&) = delete;

    bool Show(CompletedCallback onCompleted, const mortalsc::RegionRect* initialRegion = nullptr);
    void Cancel();
    bool IsVisible() const noexcept { return hwnd_ != nullptr; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool EnsureDirect2D();
    void Render();
    void UpdateActionButtonsLayout();
    RECT GetNormalizedSelectionLocal() const;
    bool HasValidSelection() const;
    void Finish(bool accepted);

    HWND hwnd_ = nullptr;
    int virtLeft_ = 0;
    int virtTop_ = 0;
    int virtWidth_ = 0;
    int virtHeight_ = 0;
    float dpiScale_ = 1.0f;

    bool dragging_ = false;
    bool hasSelection_ = false;
    POINT dragStart_{};
    POINT dragCurrent_{};
    POINT cursorPos_{};

    RECT btnConfirm_{};
    RECT btnReselect_{};
    RECT btnCancel_{};
    int hoveredButton_ = 0; // 0=none, 1=confirm, 2=reselect, 3=cancel

    CompletedCallback onCompleted_;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textFormatBold_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textFormatSmall_;

    HDC memDc_ = nullptr;
    HBITMAP dibBmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
};

} // namespace mortalsc::ui
