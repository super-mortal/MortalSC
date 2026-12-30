#pragma once

#include "mortalsc/prompter.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc::ui {

struct MemoOverlayOptions {
    float fontSize = 28.0f;         // 16..40
    float opacity = 0.86f;          // 0.25..1.0
    int visibleLines = 3;           // 1..3
    int scrollSpeed = 45;           // 10..180 lines/min
    bool speechFollow = false;
    int32_t x = -1;                 // -1 = auto
    int32_t y = -1;
    int32_t width = 460;            // logical DIPs
    int32_t height = 280;
    std::string memoPath;           // empty = default local memo.txt
    std::string prompterPath;       // empty = default local prompter.txt
};

struct MemoOverlayCallbacks {
    std::function<void(int32_t x, int32_t y, int32_t width, int32_t height)> onGeometryChanged;
    std::function<void(bool speechFollowRequested)> onSpeechFollowChanged;
    std::function<void(const std::wstring& status)> onStatusMessage;
};

// Floating topmost local memo / teleprompter overlay.
// - Display mode is a layered, no-activate tool window excluded from screen capture.
// - Edit mode opens a small topmost editor window with debounced local autosave.
// - Note and prompter text stay on this machine inside memo.txt / prompter.txt.
class MemoPrompterOverlay {
public:
    MemoPrompterOverlay() = default;
    ~MemoPrompterOverlay();

    MemoPrompterOverlay(const MemoPrompterOverlay&) = delete;
    MemoPrompterOverlay& operator=(const MemoPrompterOverlay&) = delete;

    bool Show(const MemoOverlayOptions& options, MemoOverlayCallbacks callbacks);
    void Hide();
    bool IsVisible() const noexcept { return hwnd_ != nullptr; }
    void UpdateOptions(const MemoOverlayOptions& options);
    void RefreshLocalization();

    // Toolbar / hotkey / automation controls.
    void SelectTab(int tab); // 0 = memo, 1 = prompter
    void NextLine();
    void PreviousLine();
    void StartFromCursor();
    void TogglePause();
    void ToggleAutoScroll();
    void ToggleSpeechFollow();

    bool BeginEditMode();
    void SetEditText(const std::wstring& text);
    void EndEditMode();

    int CurrentTab() const noexcept { return activeTab_; }
    int ActiveLine() const noexcept { return scroll_.activeLine; }
    int LineCount() const noexcept { return static_cast<int>(prompterLines_.size()); }
    bool AutoScrollEnabled() const noexcept { return autoScrollEnabled_; }
    bool IsPaused() const noexcept { return paused_; }
    bool SpeechFollowRequested() const noexcept { return speechRequested_; }
    bool SpeechFollowActive() const noexcept { return speechSessionActive_; }
    bool SpeechFollowStarting() const noexcept { return speechStarting_; }
    std::wstring SpeechHint() const;
    // Smoke/diagnostic: true when the continuous recognition session failed to
    // start, stopped unexpectedly or produced no matching utterance for the
    // timeout window and the overlay fell back to timed scroll.
    bool SpeechFollowDegraded() const noexcept {
        return speechRequested_ && !speechSessionActive_ && !speechStarting_ && speechSessionFailed_;
    }
    std::wstring MemoText() const { return memoText_; }
    std::wstring PrompterText() const { return prompterText_; }
    const std::string& LastSavedPath() const noexcept { return lastSavedPath_; }
    bool IsEditMode() const noexcept { return editHwnd_ != nullptr; }
    HWND Hwnd() const noexcept { return hwnd_; }

private:
    enum ButtonId {
        BtnNone = 0,
        BtnTabMemo = 1,
        BtnTabPrompter = 2,
        BtnEdit = 3,
        BtnSpeech = 4,
        BtnClose = 5,
        BtnPrev = 6,
        BtnNext = 7,
        BtnCursor = 8,
        BtnPause = 9,
        BtnAuto = 10
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK EditWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK EditSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR refData);

    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleEditMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool EnsureDirect2D();
    bool EnsureTextFormats();
    bool EnsureDib();
    void FreeDib();
    void ComputeLayout();
    void ClampToVisibleScreen(int& x, int& y) const;
    void ApplyWindowRect();

    void Render();
    void DrawButton(int id, const RECT& rc, const std::wstring& label, bool active, bool accent);
    void RenderMemoBody(const D2D1_RECT_F& body, float s);
    void RenderPrompterBody(const D2D1_RECT_F& body, float s);
    void RenderStatusBar(float s);

    void ReloadLocalFiles();
    void RegeneratePrompterLines();
    void SaveCurrentDocument();
    void EvaluateSpeech();
    void BeginStartSpeechSession();
    void StopSpeechSession();
    void PauseSpeechSession();
    void ResumeSpeechSession();
    void HandleSpeechResultMessage();
    void HandleSpeechCompletedMessage(int status);
    void HandleSpeechCompileDoneMessage(int result);
    void HandleSpeechStartDoneMessage(int result);
    void DegradeSpeechFollow(const std::wstring& hint);
    void ResetSpeechMatchState();
    void FireButton(int id);
    void SyncGeometryCallback();
    int HitTestButton(POINT pt) const;

    struct SpeechImpl;

    HWND hwnd_ = nullptr;
    HWND editHwnd_ = nullptr;
    HWND editControl_ = nullptr;
    HWND editDoneButton_ = nullptr;
    HFONT editFont_ = nullptr;
    HBRUSH editBgBrush_ = nullptr;

    MemoOverlayCallbacks callbacks_{};
    mortalsc::PrompterSettings settings_{};

    std::string memoPath_;
    std::string prompterPath_;
    std::string lastSavedPath_;
    std::wstring memoText_;
    std::wstring prompterText_;
    std::vector<std::wstring> prompterLines_;
    int activeTab_ = 0;

    int winX_ = 0;
    int winY_ = 0;
    int winW_ = 460;
    int winH_ = 280;
    int dibW_ = 0;
    int dibH_ = 0;
    float dpiScale_ = 1.0f;
    float formatFontSize_ = 0.0f;
    float formatDpi_ = 0.0f;

    bool dragging_ = false;
    bool resizing_ = false;
    bool geometryDirty_ = false;
    bool mouseTracked_ = false;
    POINT dragOffset_{};
    int hoveredBtn_ = BtnNone;
    int pressedBtn_ = BtnNone;

    RECT rcTabMemo_{};
    RECT rcTabPrompter_{};
    RECT rcEdit_{};
    RECT rcSpeech_{};
    RECT rcClose_{};
    RECT rcPrev_{};
    RECT rcNext_{};
    RECT rcCursor_{};
    RECT rcPause_{};
    RECT rcAuto_{};
    RECT rcResize_{};
    RECT rcBody_{};
    RECT rcStatus_{};

    float memoScroll_ = 0.0f;
    float memoMaxScroll_ = 0.0f;
    mortalsc::PrompterScrollState scroll_{};
    bool paused_ = false;
    bool autoScrollEnabled_ = true;
    std::chrono::steady_clock::time_point lastTick_{};
    std::chrono::steady_clock::time_point lastFlash_{};

    bool speechRequested_ = false;
    mortalsc::SpeechFollowDecision speechDecision_{};
    bool speechRuntimeAvailable_ = false;
    bool speechLanguagePackAvailable_ = false;
    bool speechSessionActive_ = false;
    bool speechStarting_ = false;
    bool speechSessionFailed_ = false;
    bool speechPaused_ = false;
    std::wstring speechFailureHint_;
    std::chrono::steady_clock::time_point speechStartDeadline_{};
    std::chrono::steady_clock::time_point speechLastMatchTime_{};
    mortalsc::SpeechFollowProgress speechProgress_{};
    std::string speechRecentText_;
    uint64_t nextSpeechSessionId_ = 1;
    uint64_t activeSpeechSessionId_ = 0;
    std::shared_ptr<SpeechImpl> speechImpl_;
    size_t cursorByteOffset_ = 0;

    bool editDirty_ = false;
    bool endingEdit_ = false;
    bool editReady_ = false;
    bool editHotkeyRegistered_ = false;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> prompterFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> memoFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> toolbarFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> statusFormat_;

    HDC memDc_ = nullptr;
    HBITMAP dibBmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
};

} // namespace mortalsc::ui
