#pragma once

#include "mortalsc/selection_geometry.h"
#include "mortalsc/types.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <array>
#include <functional>
#include <vector>

namespace mortalsc::ui {

// Full-virtual-desktop borderless Direct2D region selection overlay.
// Returns selected region in physical virtual-screen coordinates.
// Supports initial freehand drag, 8 resize handles, whole-selection move,
// arrow-key nudging (1px / Shift+arrow 10px) and aspect-ratio capsule locking.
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
    mortalsc::RegionRect VirtualBoundsLocal() const;
    mortalsc::RegionRect AspectBoundsLocal() const;
    mortalsc::RegionRect GetSelectionLocal() const { return selection_; }
    bool HasValidSelection() const;
    void ApplyAspect(mortalsc::SelectionAspectRatio aspect);
    void RefreshHover(POINT pt);
    void Finish(bool accepted);

    HWND hwnd_ = nullptr;
    int virtLeft_ = 0;
    int virtTop_ = 0;
    int virtWidth_ = 0;
    int virtHeight_ = 0;
    float dpiScale_ = 1.0f;
    std::vector<mortalsc::RegionRect> workAreasLocal_; // Monitor work areas in overlay-local coords

    bool hasSelection_ = false;
    mortalsc::RegionRect selection_{}; // Overlay-local physical pixels
    mortalsc::SelectionAspectRatio aspect_ = mortalsc::SelectionAspectRatio::Free;

    // Initial freehand drag state
    bool draggingNew_ = false;
    POINT dragStart_{};
    POINT dragCurrent_{};

    // Resize / move drag state
    bool draggingHandle_ = false;
    mortalsc::SelectionHandle activeHandle_ = mortalsc::SelectionHandle::None;
    mortalsc::SelectionHandle hoveredHandle_ = mortalsc::SelectionHandle::None;
    POINT dragOrigin_{};
    mortalsc::RegionRect dragStartSelection_{};

    POINT cursorPos_{};

    RECT btnConfirm_{};
    RECT btnReselect_{};
    RECT btnCancel_{};
    int hoveredButton_ = 0; // 0=none, 1=confirm, 2=reselect, 3=cancel

    RECT ratioBar_{};
    std::array<RECT, 5> ratioButtons_{};
    int hoveredRatio_ = -1; // -1=none, 0..4 aspect presets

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
