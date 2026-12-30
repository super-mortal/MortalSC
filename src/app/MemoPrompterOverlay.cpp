#include "pch.h"
#include "MemoPrompterOverlay.h"

#include "AppIcon.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/logger.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Media.SpeechRecognition.h>

#include <commctrl.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace mortalsc::ui {

namespace {

constexpr wchar_t kOverlayClassName[] = L"MortalSC_MemoPrompterOverlay_v1";
constexpr wchar_t kEditClassName[] = L"MortalSC_MemoPrompterEdit_v1";
constexpr UINT_PTR kOverlayTimerId = 1;
constexpr UINT_PTR kEditDebounceTimerId = 2;
constexpr UINT kMsgFinishEdit = WM_APP + 0x41;
constexpr UINT kMsgSpeechResult = WM_APP + 0x42;
constexpr UINT kMsgSpeechCompleted = WM_APP + 0x43;
constexpr UINT kMsgSpeechCompileDone = WM_APP + 0x44;
constexpr UINT kMsgSpeechStartDone = WM_APP + 0x45;
constexpr int kEditControlId = 1001;
constexpr int kEditDoneButtonId = 1002;

constexpr int kHotkeyPrevId = 0x4D11;
constexpr int kHotkeyNextId = 0x4D12;
constexpr int kHotkeyCursorId = 0x4D13;
constexpr int kHotkeyPauseId = 0x4D14;
constexpr int kHotkeyAutoId = 0x4D15;

inline bool PtInRectSimple(const RECT& r, POINT pt) {
    return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom;
}

inline float ClampF(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

struct SpeechAvailability {
    bool runtimeAvailable = false;
    bool languagePackAvailable = false;
};

SpeechAvailability ProbeSpeechAvailability() {
    SpeechAvailability out{};
    try {
        winrt::Windows::Media::SpeechRecognition::SpeechRecognizer recognizer;
        out.runtimeAvailable = true;
        try {
            auto language = recognizer.CurrentLanguage();
            if (language) {
                auto tag = language.LanguageTag();
                out.languagePackAvailable = !tag.empty();
            }
        } catch (...) {
            out.languagePackAvailable = false;
        }
    } catch (winrt::hresult_error const& e) {
        const HRESULT hr = e.code();
        if (hr == REGDB_E_CLASSNOTREG || hr == E_NOTIMPL || hr == E_NOINTERFACE) {
            out.runtimeAvailable = false;
            out.languagePackAvailable = false;
        } else {
            // The speech runtime class exists but activation failed (usually missing language pack).
            out.runtimeAvailable = true;
            out.languagePackAvailable = false;
        }
    } catch (...) {
        out.runtimeAvailable = false;
        out.languagePackAvailable = false;
    }
    return out;
}

std::wstring ButtonLabelForTab(int tab) {
    return tab == 0 ? TrSource(L"备忘") : TrSource(L"提词");
}

// Thread-safe bridge between WinRT recognition event threads and the overlay
// UI thread. Recognized text is kept in memory only and never logged or saved.
struct SpeechEventQueue {
    std::mutex mutex;
    std::deque<std::wstring> results;
    int completedStatus = -1;
    HWND hwnd = nullptr;
    WPARAM sessionToken = 0;
};

} // namespace

struct MemoPrompterOverlay::SpeechImpl {
    winrt::Windows::Media::SpeechRecognition::SpeechRecognizer recognizer{nullptr};
    winrt::Windows::Media::SpeechRecognition::SpeechContinuousRecognitionSession session{nullptr};
    winrt::event_token resultToken{};
    winrt::event_token completedToken{};
    bool tokensRegistered = false;
    std::shared_ptr<SpeechEventQueue> queue;
    winrt::Windows::Foundation::IAsyncOperation<
        winrt::Windows::Media::SpeechRecognition::SpeechRecognitionCompilationResult> compileOp{nullptr};
    winrt::Windows::Foundation::IAsyncAction startOp{nullptr};
    winrt::Windows::Foundation::IAsyncAction stopOp{nullptr};
    winrt::Windows::Foundation::IAsyncAction pauseOp{nullptr};
};

MemoPrompterOverlay::~MemoPrompterOverlay() {
    Hide();
}

bool MemoPrompterOverlay::EnsureDirect2D() {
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
    return EnsureTextFormats();
}

bool MemoPrompterOverlay::EnsureTextFormats() {
    if (!dwriteFactory_) {
        return false;
    }
    if (prompterFormat_ && formatFontSize_ == settings_.fontSize && formatDpi_ == dpiScale_) {
        return true;
    }

    prompterFormat_.Reset();
    memoFormat_.Reset();
    toolbarFormat_.Reset();
    statusFormat_.Reset();

    const float s = dpiScale_;
    const float prompterPx = std::clamp(settings_.fontSize, 16.0f, 40.0f) * s;
    const float memoPx = std::clamp(settings_.fontSize * 0.68f, 14.0f, 22.0f) * s;

    if (FAILED(dwriteFactory_->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, prompterPx, L"zh-CN", &prompterFormat_))) {
        return false;
    }
    prompterFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    prompterFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    prompterFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

    if (FAILED(dwriteFactory_->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, memoPx, L"zh-CN", &memoFormat_))) {
        return false;
    }
    memoFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    memoFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    memoFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

    if (FAILED(dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, 11.5f * s, L"zh-CN", &toolbarFormat_))) {
        return false;
    }
    toolbarFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    toolbarFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    toolbarFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    if (FAILED(dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, 10.5f * s, L"zh-CN", &statusFormat_))) {
        return false;
    }
    statusFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    statusFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    statusFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    formatFontSize_ = settings_.fontSize;
    formatDpi_ = dpiScale_;
    return true;
}

void MemoPrompterOverlay::FreeDib() {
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

bool MemoPrompterOverlay::EnsureDib() {
    if (memDc_ && dibW_ == winW_ && dibH_ == winH_) {
        return true;
    }
    FreeDib();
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
        FreeDib();
        return false;
    }
    oldBmp_ = SelectObject(memDc_, dibBmp_);
    dibW_ = winW_;
    dibH_ = winH_;
    return true;
}

void MemoPrompterOverlay::ComputeLayout() {
    const auto sc = [&](float dip) { return static_cast<int>(std::lround(dip * dpiScale_)); };
    const int pad = sc(8.0f);
    const int gap = sc(4.0f);

    const int row1Top = sc(7.0f);
    const int row1H = sc(26.0f);
    const int row2Top = sc(37.0f);
    const int row2H = sc(21.0f);

    rcClose_ = RECT{winW_ - pad - sc(28.0f), row1Top, winW_ - pad, row1Top + row1H};
    rcSpeech_ = RECT{rcClose_.left - gap - sc(62.0f), row1Top, rcClose_.left - gap, row1Top + row1H};
    rcTabMemo_ = RECT{pad, row1Top, pad + sc(52.0f), row1Top + row1H};
    rcTabPrompter_ = RECT{rcTabMemo_.right + gap, row1Top, rcTabMemo_.right + gap + sc(52.0f), row1Top + row1H};
    rcEdit_ = RECT{rcTabPrompter_.right + gap, row1Top, rcTabPrompter_.right + gap + sc(50.0f), row1Top + row1H};

    int x = pad;
    rcPrev_ = RECT{x, row2Top, x + sc(28.0f), row2Top + row2H};
    x = rcPrev_.right + gap;
    rcNext_ = RECT{x, row2Top, x + sc(28.0f), row2Top + row2H};
    x = rcNext_.right + gap;
    rcCursor_ = RECT{x, row2Top, x + sc(62.0f), row2Top + row2H};
    x = rcCursor_.right + gap;
    rcPause_ = RECT{x, row2Top, x + sc(50.0f), row2Top + row2H};
    x = rcPause_.right + gap;
    rcAuto_ = RECT{x, row2Top, x + sc(48.0f), row2Top + row2H};

    const int headerH = sc(62.0f);
    const int statusH = sc(22.0f);
    rcBody_ = RECT{0, headerH, winW_, winH_ - statusH};
    rcStatus_ = RECT{pad, winH_ - statusH, winW_ - pad, winH_};
    rcResize_ = RECT{winW_ - sc(18.0f), winH_ - sc(18.0f), winW_, winH_};
}

void MemoPrompterOverlay::ClampToVisibleScreen(int& x, int& y) const {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    x = std::clamp(x, vx + 8, std::max(vx + 8, vx + vw - winW_ - 8));
    y = std::clamp(y, vy + 8, std::max(vy + 8, vy + vh - winH_ - 8));
}

void MemoPrompterOverlay::ApplyWindowRect() {
    if (hwnd_) {
        SetWindowPos(hwnd_, HWND_TOPMOST, winX_, winY_, winW_, winH_, SWP_NOACTIVATE);
    }
    if (editHwnd_) {
        SetWindowPos(editHwnd_, HWND_TOPMOST, winX_, winY_, winW_, winH_, SWP_NOACTIVATE);
    }
}

void MemoPrompterOverlay::ReloadLocalFiles() {
    if (memoPath_.empty()) {
        memoPath_ = mortalsc::GetMemoFilePathUtf8();
    }
    if (prompterPath_.empty()) {
        prompterPath_ = mortalsc::GetPrompterFilePathUtf8();
    }
    memoText_ = mortalsc::Utf8ToWide(mortalsc::ReadLocalTextFileUtf8(memoPath_).value);
    prompterText_ = mortalsc::Utf8ToWide(mortalsc::ReadLocalTextFileUtf8(prompterPath_).value);
    RegeneratePrompterLines();
}

void MemoPrompterOverlay::RegeneratePrompterLines() {
    const auto utf8Lines = mortalsc::SplitPrompterLines(mortalsc::WideToUtf8(prompterText_));
    prompterLines_.clear();
    prompterLines_.reserve(utf8Lines.size());
    for (const auto& line : utf8Lines) {
        prompterLines_.push_back(mortalsc::Utf8ToWide(line));
    }
    const int count = static_cast<int>(prompterLines_.size());
    if (count <= 0) {
        scroll_.offsetLines = 0.0;
        scroll_.activeLine = 0;
    } else {
        scroll_.offsetLines = std::clamp(scroll_.offsetLines, 0.0, static_cast<double>(count - 1));
        scroll_.activeLine = std::clamp(static_cast<int>(std::floor(scroll_.offsetLines)), 0, count - 1);
    }
    speechProgress_.currentLine = std::clamp(
        scroll_.activeLine, 0, std::max(0, count - 1));
}

bool MemoPrompterOverlay::Show(const MemoOverlayOptions& options, MemoOverlayCallbacks callbacks) {
    Hide();
    callbacks_ = std::move(callbacks);

    settings_ = mortalsc::SanitizePrompterSettings(mortalsc::PrompterSettings{
        options.fontSize, options.opacity, options.visibleLines, options.scrollSpeed, options.speechFollow});
    speechRequested_ = settings_.speechFollow;
    speechDecision_ = {};
    speechRuntimeAvailable_ = false;
    speechLanguagePackAvailable_ = false;
    speechSessionActive_ = false;
    speechStarting_ = false;
    speechSessionFailed_ = false;
    speechPaused_ = false;
    speechFailureHint_.clear();
    speechRecentText_.clear();
    activeSpeechSessionId_ = 0;
    cursorByteOffset_ = 0;

    memoPath_ = options.memoPath;
    prompterPath_ = options.prompterPath;
    ReloadLocalFiles();

    HDC screenDc = GetDC(nullptr);
    int logDpi = screenDc ? GetDeviceCaps(screenDc, LOGPIXELSX) : 96;
    if (screenDc) ReleaseDC(nullptr, screenDc);
    dpiScale_ = std::max(1.0f, static_cast<float>(logDpi) / 96.0f);
    formatFontSize_ = 0.0f;
    formatDpi_ = 0.0f;

    const int logicalW = std::clamp(options.width > 0 ? options.width : 460, 430, 1600);
    const int logicalH = std::clamp(options.height > 0 ? options.height : 280, 200, 1200);
    winW_ = static_cast<int>(std::lround(logicalW * dpiScale_));
    winH_ = static_cast<int>(std::lround(logicalH * dpiScale_));
    ComputeLayout();

    if (options.x >= 0 && options.y >= 0) {
        winX_ = options.x;
        winY_ = options.y;
        ClampToVisibleScreen(winX_, winY_);
    } else {
        HMONITOR prim = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(prim, &mi);
        winX_ = mi.rcWork.right - winW_ - static_cast<int>(std::lround(36.0f * dpiScale_));
        winY_ = mi.rcWork.top + static_cast<int>(std::lround(70.0f * dpiScale_));
    }

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = &MemoPrompterOverlay::WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kOverlayClassName;
    RegisterClassExW(&wc);

    WNDCLASSEXW editWc{};
    editWc.cbSize = sizeof(editWc);
    editWc.lpfnWndProc = &MemoPrompterOverlay::EditWndProc;
    editWc.hInstance = hInst;
    editWc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    editWc.lpszClassName = kEditClassName;
    RegisterClassExW(&editWc);

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kOverlayClassName,
        L"MortalSC Memo Prompter",
        WS_POPUP,
        winX_, winY_, winW_, winH_,
        nullptr, nullptr, hInst, this);
    if (!hwnd_) {
        mortalsc::LogError("Failed to create MemoPrompterOverlay window.");
        return false;
    }
    ExcludeWindowFromCapture(hwnd_, "MemoPrompterOverlay");

    editHotkeyRegistered_ = false;
    const UINT mods = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
    if (RegisterHotKey(hwnd_, kHotkeyPrevId, mods, VK_UP)) editHotkeyRegistered_ = true;
    if (RegisterHotKey(hwnd_, kHotkeyNextId, mods, VK_DOWN)) editHotkeyRegistered_ = true;
    if (RegisterHotKey(hwnd_, kHotkeyCursorId, mods, VK_RETURN)) editHotkeyRegistered_ = true;
    if (RegisterHotKey(hwnd_, kHotkeyPauseId, mods, 'P')) editHotkeyRegistered_ = true;
    if (RegisterHotKey(hwnd_, kHotkeyAutoId, mods, 'R')) editHotkeyRegistered_ = true;

    if (!EnsureDirect2D() || !EnsureDib()) {
        Hide();
        return false;
    }

    activeTab_ = 0;
    paused_ = false;
    autoScrollEnabled_ = true;
    memoScroll_ = 0.0f;
    memoMaxScroll_ = 0.0f;
    scroll_ = mortalsc::PrompterScrollState{};
    lastTick_ = std::chrono::steady_clock::now();
    lastFlash_ = lastTick_ - std::chrono::seconds(5);
    EvaluateSpeech();

    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    SetTimer(hwnd_, kOverlayTimerId, 50, nullptr);
    Render();
    return true;
}

void MemoPrompterOverlay::Hide() {
    StopSpeechSession();
    speechStarting_ = false;
    speechSessionActive_ = false;
    speechSessionFailed_ = false;
    speechPaused_ = false;
    speechFailureHint_.clear();
    speechRecentText_.clear();
    speechDecision_ = {};
    activeSpeechSessionId_ = 0;
    if (editHwnd_) {
        EndEditMode();
    }
    if (hwnd_) {
        KillTimer(hwnd_, kOverlayTimerId);
        if (editHotkeyRegistered_) {
            UnregisterHotKey(hwnd_, kHotkeyPrevId);
            UnregisterHotKey(hwnd_, kHotkeyNextId);
            UnregisterHotKey(hwnd_, kHotkeyCursorId);
            UnregisterHotKey(hwnd_, kHotkeyPauseId);
            UnregisterHotKey(hwnd_, kHotkeyAutoId);
            editHotkeyRegistered_ = false;
        }
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
    FreeDib();
    renderTarget_.Reset();
    prompterFormat_.Reset();
    memoFormat_.Reset();
    toolbarFormat_.Reset();
    statusFormat_.Reset();
    formatFontSize_ = 0.0f;
    formatDpi_ = 0.0f;
    dragging_ = false;
    resizing_ = false;
    hoveredBtn_ = BtnNone;
    pressedBtn_ = BtnNone;
    mouseTracked_ = false;
}

void MemoPrompterOverlay::UpdateOptions(const MemoOverlayOptions& options) {
    const auto sanitized = mortalsc::SanitizePrompterSettings(mortalsc::PrompterSettings{
        options.fontSize, options.opacity, options.visibleLines, options.scrollSpeed, options.speechFollow});
    const bool speechChanged = (sanitized.speechFollow != speechRequested_);
    settings_ = sanitized;
    if (speechChanged) {
        speechRequested_ = sanitized.speechFollow;
        EvaluateSpeech();
    }
    const int newW = static_cast<int>(std::lround(std::clamp(options.width > 0 ? options.width : 460, 430, 1600) * dpiScale_));
    const int newH = static_cast<int>(std::lround(std::clamp(options.height > 0 ? options.height : 280, 200, 1200) * dpiScale_));
    if (newW != winW_ || newH != winH_) {
        winW_ = newW;
        winH_ = newH;
        ComputeLayout();
        ApplyWindowRect();
        EnsureDib();
    }
    if (hwnd_) {
        EnsureTextFormats();
        Render();
    }
}

void MemoPrompterOverlay::RefreshLocalization() {
    if (editHwnd_) {
        SetWindowTextW(editHwnd_,
            (activeTab_ == 0 ? TrSource(L"MortalSC 备忘记事编辑") : TrSource(L"MortalSC 提词稿编辑")).c_str());
        if (editDoneButton_) {
            SetWindowTextW(editDoneButton_, TrSource(L"完成 (Esc)").c_str());
        }
    }
    if (hwnd_) {
        Render();
    }
}

void MemoPrompterOverlay::SelectTab(int tab) {
    activeTab_ = std::clamp(tab, 0, 1);
    if (activeTab_ == 1) {
        RegeneratePrompterLines();
    }
    ResetSpeechMatchState();
    if (activeTab_ != 1) {
        StopSpeechSession();
    }
    EvaluateSpeech();
    lastTick_ = std::chrono::steady_clock::now();
    if (hwnd_) Render();
}

void MemoPrompterOverlay::NextLine() {
    if (activeTab_ == 0) {
        activeTab_ = 1;
    }
    RegeneratePrompterLines();
    const int count = static_cast<int>(prompterLines_.size());
    if (count <= 0) {
        return;
    }
    const int next = std::min(scroll_.activeLine + 1, count - 1);
    scroll_.offsetLines = static_cast<double>(next);
    scroll_.activeLine = next;
    ResetSpeechMatchState();
    lastTick_ = std::chrono::steady_clock::now();
    if (hwnd_) Render();
}

void MemoPrompterOverlay::PreviousLine() {
    if (activeTab_ == 0) {
        activeTab_ = 1;
    }
    RegeneratePrompterLines();
    const int count = static_cast<int>(prompterLines_.size());
    if (count <= 0) {
        return;
    }
    const int prev = std::max(scroll_.activeLine - 1, 0);
    scroll_.offsetLines = static_cast<double>(prev);
    scroll_.activeLine = prev;
    ResetSpeechMatchState();
    lastTick_ = std::chrono::steady_clock::now();
    if (hwnd_) Render();
}

void MemoPrompterOverlay::StartFromCursor() {
    activeTab_ = 1;
    RegeneratePrompterLines();
    const int line = mortalsc::FindPrompterLineForCursor(mortalsc::WideToUtf8(prompterText_), cursorByteOffset_);
    const int count = static_cast<int>(prompterLines_.size());
    const int clamped = count > 0 ? std::clamp(line, 0, count - 1) : 0;
    scroll_.offsetLines = static_cast<double>(clamped);
    scroll_.activeLine = clamped;
    ResetSpeechMatchState();
    lastTick_ = std::chrono::steady_clock::now();
    if (hwnd_) Render();
}

void MemoPrompterOverlay::TogglePause() {
    paused_ = !paused_;
    if (paused_) {
        PauseSpeechSession();
    } else {
        ResumeSpeechSession();
    }
    lastTick_ = std::chrono::steady_clock::now();
    lastFlash_ = lastTick_;
    if (hwnd_) Render();
}

void MemoPrompterOverlay::ToggleAutoScroll() {
    autoScrollEnabled_ = !autoScrollEnabled_;
    lastTick_ = std::chrono::steady_clock::now();
    lastFlash_ = lastTick_;
    if (hwnd_) Render();
}

void MemoPrompterOverlay::ResetSpeechMatchState() {
    speechProgress_ = mortalsc::SpeechFollowProgress{};
    speechProgress_.currentLine = scroll_.activeLine;
    speechRecentText_.clear();
    speechLastMatchTime_ = std::chrono::steady_clock::now();
}

void MemoPrompterOverlay::EvaluateSpeech() {
    const SpeechAvailability avail = ProbeSpeechAvailability();
    speechRuntimeAvailable_ = avail.runtimeAvailable;
    speechLanguagePackAvailable_ = avail.languagePackAvailable;
    speechDecision_ = mortalsc::ResolveSpeechFollow(
        speechRequested_, avail.runtimeAvailable, avail.languagePackAvailable);

    if (!speechRequested_) {
        StopSpeechSession();
        speechSessionFailed_ = false;
        speechFailureHint_.clear();
        speechDecision_.active = false;
        ResetSpeechMatchState();
        return;
    }

    if (!speechDecision_.active) {
        StopSpeechSession();
        speechSessionFailed_ = true;
        speechFailureHint_ = mortalsc::Utf8ToWide(speechDecision_.hint);
        return;
    }

    // Recognition is only kept alive while the teleprompter tab is visible on
    // an active (non-editing) overlay; releasing the microphone otherwise.
    const bool canRunHere = hwnd_ != nullptr && activeTab_ == 1 && editHwnd_ == nullptr;
    if (!canRunHere) {
        StopSpeechSession();
        speechDecision_.active = false;
        return;
    }

    if (speechSessionActive_ || speechStarting_) {
        return;
    }

    BeginStartSpeechSession();
}

void MemoPrompterOverlay::DegradeSpeechFollow(const std::wstring& hint) {
    StopSpeechSession();
    speechSessionFailed_ = true;
    speechFailureHint_ = hint;
    speechDecision_.active = false;
    speechRecentText_.clear();
    if (!hint.empty() && callbacks_.onStatusMessage) {
        callbacks_.onStatusMessage(hint);
    }
    lastFlash_ = std::chrono::steady_clock::now();
    if (hwnd_) Render();
}

void MemoPrompterOverlay::BeginStartSpeechSession() {
    using namespace winrt::Windows::Foundation;
    using namespace winrt::Windows::Media::SpeechRecognition;

    // Release any previous session/operations before arming a new async start.
    StopSpeechSession();
    speechSessionFailed_ = false;
    speechFailureHint_.clear();
    speechPaused_ = false;
    speechRecentText_.clear();

    const uint64_t sessionId = nextSpeechSessionId_++;
    try {
        auto impl = std::make_shared<SpeechImpl>();
        SpeechRecognizer recognizer;
        SpeechRecognitionTopicConstraint constraint(SpeechRecognitionScenario::Dictation, L"dictation");
        recognizer.Constraints().Append(constraint);
        impl->recognizer = recognizer;

        auto queue = std::make_shared<SpeechEventQueue>();
        queue->hwnd = hwnd_;
        queue->sessionToken = static_cast<WPARAM>(sessionId);
        impl->queue = queue;

        speechImpl_ = impl;
        activeSpeechSessionId_ = sessionId;
        speechStarting_ = true;
        speechSessionActive_ = false;
        speechDecision_.active = true;
        speechStartDeadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(6);

        std::weak_ptr<SpeechImpl> weakImpl = impl;
        impl->compileOp = recognizer.CompileConstraintsAsync();
        impl->compileOp.Completed(
            [weakImpl, sessionId](
                IAsyncOperation<SpeechRecognitionCompilationResult> const& sender,
                AsyncStatus const&) {
                int result = 0;
                try {
                    if (sender.Status() == AsyncStatus::Completed) {
                        const auto compilation = sender.GetResults();
                        if (compilation &&
                            compilation.Status() == SpeechRecognitionResultStatus::Success) {
                            result = 1;
                        }
                    }
                } catch (...) {
                    result = 0;
                }
                auto impl = weakImpl.lock();
                if (!impl || !impl->queue) {
                    return;
                }
                HWND hwnd = nullptr;
                {
                    std::lock_guard<std::mutex> lk(impl->queue->mutex);
                    hwnd = impl->queue->hwnd;
                }
                if (hwnd) {
                    PostMessageW(hwnd, kMsgSpeechCompileDone,
                                 static_cast<WPARAM>(sessionId), static_cast<LPARAM>(result));
                }
            });
    } catch (winrt::hresult_error const& e) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "hr=0x%08X", static_cast<unsigned>(e.code().value));
        mortalsc::LogWarn(std::string("Speech follow failed to initialize (") + buf + ").");
        DegradeSpeechFollow(TrSource(L"离线语音识别初始化失败，已自动降级为快捷键/匀速滚动提词。"));
    } catch (...) {
        mortalsc::LogWarn("Speech follow failed to initialize (unknown_error).");
        DegradeSpeechFollow(TrSource(L"离线语音识别初始化失败，已自动降级为快捷键/匀速滚动提词。"));
    }
}

void MemoPrompterOverlay::HandleSpeechCompileDoneMessage(int result) {
    if (activeSpeechSessionId_ == 0 || !speechImpl_ || !speechStarting_) {
        return;
    }
    using namespace winrt::Windows::Foundation;
    using namespace winrt::Windows::Media::SpeechRecognition;

    if (result != 1) {
        mortalsc::LogWarn("Speech follow constraint compilation failed.");
        DegradeSpeechFollow(TrSource(L"离线语音识别初始化失败，已自动降级为快捷键/匀速滚动提词。"));
        return;
    }

    auto impl = speechImpl_;
    const uint64_t sessionId = activeSpeechSessionId_;
    try {
        SpeechContinuousRecognitionSession session = impl->recognizer.ContinuousRecognitionSession();
        impl->session = session;
        std::weak_ptr<SpeechEventQueue> weakQueue = impl->queue;
        impl->resultToken = session.ResultGenerated(
            [weakQueue](SpeechContinuousRecognitionSession const&,
                        SpeechContinuousRecognitionResultGeneratedEventArgs const& args) {
                auto q = weakQueue.lock();
                if (!q) {
                    return;
                }
                try {
                    const winrt::hstring text = args.Result().Text();
                    if (text.empty()) {
                        return;
                    }
                    std::lock_guard<std::mutex> lk(q->mutex);
                    q->results.emplace_back(text.c_str());
                    if (q->hwnd) {
                        PostMessageW(q->hwnd, kMsgSpeechResult, q->sessionToken, 0);
                    }
                } catch (...) {
                }
            });
        impl->completedToken = session.Completed(
            [weakQueue](SpeechContinuousRecognitionSession const&,
                        SpeechContinuousRecognitionCompletedEventArgs const& args) {
                auto q = weakQueue.lock();
                if (!q) {
                    return;
                }
                const int status = static_cast<int>(args.Status());
                std::lock_guard<std::mutex> lk(q->mutex);
                q->completedStatus = status;
                if (q->hwnd) {
                    PostMessageW(q->hwnd, kMsgSpeechCompleted, q->sessionToken,
                                 static_cast<LPARAM>(status));
                }
            });
        impl->tokensRegistered = true;

        impl->startOp = session.StartAsync();
        std::weak_ptr<SpeechImpl> weakImpl = impl;
        impl->startOp.Completed(
            [weakImpl, sessionId](IAsyncAction const& sender, AsyncStatus const&) {
                int startResult = 0;
                try {
                    if (sender.Status() == AsyncStatus::Completed) {
                        startResult = 1;
                    }
                } catch (...) {
                    startResult = 0;
                }
                auto impl = weakImpl.lock();
                if (!impl || !impl->queue) {
                    return;
                }
                HWND hwnd = nullptr;
                {
                    std::lock_guard<std::mutex> lk(impl->queue->mutex);
                    hwnd = impl->queue->hwnd;
                }
                if (hwnd) {
                    PostMessageW(hwnd, kMsgSpeechStartDone,
                                 static_cast<WPARAM>(sessionId), static_cast<LPARAM>(startResult));
                }
            });
    } catch (winrt::hresult_error const& e) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "hr=0x%08X", static_cast<unsigned>(e.code().value));
        mortalsc::LogWarn(std::string("Speech follow session failed to start (") + buf + ").");
        DegradeSpeechFollow(TrSource(L"离线语音识别会话启动失败，已自动降级为快捷键/匀速滚动提词。"));
    } catch (...) {
        mortalsc::LogWarn("Speech follow session failed to start (unknown_error).");
        DegradeSpeechFollow(TrSource(L"离线语音识别会话启动失败，已自动降级为快捷键/匀速滚动提词。"));
    }
}

void MemoPrompterOverlay::HandleSpeechStartDoneMessage(int result) {
    if (activeSpeechSessionId_ == 0 || !speechImpl_ || !speechStarting_) {
        return;
    }
    if (result != 1) {
        mortalsc::LogWarn("Speech follow session could not start on this device.");
        DegradeSpeechFollow(TrSource(L"离线语音识别会话启动失败，已自动降级为快捷键/匀速滚动提词。"));
        return;
    }
    speechStarting_ = false;
    speechSessionActive_ = true;
    speechSessionFailed_ = false;
    speechFailureHint_.clear();
    speechDecision_.active = true;
    ResetSpeechMatchState();
    speechPaused_ = paused_;
    if (paused_) {
        PauseSpeechSession();
    }
    if (callbacks_.onStatusMessage) {
        callbacks_.onStatusMessage(TrSource(L"语音跟随已启用（本机离线识别）"));
    }
    lastFlash_ = std::chrono::steady_clock::now();
    if (hwnd_) Render();
}

void MemoPrompterOverlay::StopSpeechSession() {
    speechStarting_ = false;
    speechSessionActive_ = false;
    speechPaused_ = false;
    activeSpeechSessionId_ = 0;
    std::shared_ptr<SpeechImpl> impl = std::move(speechImpl_);
    if (!impl) {
        return;
    }
    if (impl->queue) {
        std::lock_guard<std::mutex> lk(impl->queue->mutex);
        impl->queue->hwnd = nullptr;
        impl->queue->results.clear();
        impl->queue->completedStatus = -1;
    }
    try { if (impl->compileOp) impl->compileOp.Cancel(); } catch (...) {}
    try { if (impl->startOp) impl->startOp.Cancel(); } catch (...) {}
    try { if (impl->pauseOp) impl->pauseOp.Cancel(); } catch (...) {}
    using namespace winrt::Windows::Media::SpeechRecognition;
    try {
        SpeechContinuousRecognitionSession session = impl->session;
        if (session) {
            if (impl->tokensRegistered) {
                try { session.ResultGenerated(impl->resultToken); } catch (...) {}
                try { session.Completed(impl->completedToken); } catch (...) {}
                impl->tokensRegistered = false;
            }
            // Fire-and-forget: never block the UI/STA thread waiting for WASAPI
            // or speech teardown. The operation stays alive until impl is released.
            impl->stopOp = session.StopAsync();
        }
    } catch (...) {
    }
    impl->session = nullptr;
    impl->recognizer = nullptr;
    impl->compileOp = nullptr;
    impl->startOp = nullptr;
    impl->pauseOp = nullptr;
    impl->queue.reset();
}

void MemoPrompterOverlay::PauseSpeechSession() {
    speechPaused_ = true;
    speechRecentText_.clear();
    if (!speechSessionActive_ || !speechImpl_ || !speechImpl_->session) {
        return;
    }
    try {
        speechImpl_->pauseOp = speechImpl_->session.PauseAsync();
    } catch (...) {
    }
}

void MemoPrompterOverlay::ResumeSpeechSession() {
    speechPaused_ = false;
    speechRecentText_.clear();
    speechLastMatchTime_ = std::chrono::steady_clock::now();
    if (!speechSessionActive_ || !speechImpl_ || !speechImpl_->session) {
        return;
    }
    try {
        speechImpl_->session.Resume();
    } catch (...) {
    }
}

void MemoPrompterOverlay::HandleSpeechResultMessage() {
    std::deque<std::wstring> results;
    if (speechImpl_ && speechImpl_->queue) {
        std::lock_guard<std::mutex> lk(speechImpl_->queue->mutex);
        results.swap(speechImpl_->queue->results);
    }
    if (results.empty() || paused_ || activeTab_ != 1 || prompterLines_.empty()) {
        return;
    }

    std::vector<std::string> linesUtf8;
    linesUtf8.reserve(prompterLines_.size());
    for (const auto& line : prompterLines_) {
        linesUtf8.push_back(mortalsc::WideToUtf8(line));
    }

    for (const auto& text : results) {
        speechRecentText_ += mortalsc::WideToUtf8(text);
        if (speechRecentText_.size() > 240) {
            size_t cut = speechRecentText_.size() - 240;
            while (cut < speechRecentText_.size() &&
                   (static_cast<unsigned char>(speechRecentText_[cut]) & 0xC0) == 0x80) {
                ++cut;
            }
            speechRecentText_.erase(0, cut);
        }
        const int previousLine = speechProgress_.currentLine;
        const mortalsc::SpeechFollowProgress next = mortalsc::AdvanceSpeechFollow(
            speechProgress_, speechRecentText_, linesUtf8, 3);
        speechProgress_ = next;
        if (speechProgress_.matched) {
            speechLastMatchTime_ = std::chrono::steady_clock::now();
            const int targetLine = std::clamp(
                speechProgress_.currentLine, 0, static_cast<int>(prompterLines_.size()) - 1);
            if (targetLine != previousLine || targetLine != scroll_.activeLine) {
                scroll_.offsetLines = static_cast<double>(targetLine);
                scroll_.activeLine = targetLine;
                speechProgress_.currentLine = targetLine;
                speechRecentText_.clear();
                lastTick_ = std::chrono::steady_clock::now();
                lastFlash_ = lastTick_;
                if (hwnd_) Render();
            }
        }
    }
}

void MemoPrompterOverlay::HandleSpeechCompletedMessage(int status) {
    if (!speechSessionActive_ && !speechStarting_ && !speechImpl_) {
        return;
    }
    if (status == static_cast<int>(
            winrt::Windows::Media::SpeechRecognition::SpeechRecognitionResultStatus::MicrophoneUnavailable)) {
        DegradeSpeechFollow(TrSource(L"未检测到可用麦克风，语音跟随已降级为快捷键/匀速滚动提词。"));
    } else {
        DegradeSpeechFollow(TrSource(L"离线语音识别会话已结束，已自动切换为快捷键/匀速滚动提词。"));
    }
}

void MemoPrompterOverlay::ToggleSpeechFollow() {
    speechRequested_ = !speechRequested_;
    if (!speechRequested_) {
        speechSessionFailed_ = false;
        speechPaused_ = false;
        speechFailureHint_.clear();
    }
    EvaluateSpeech();
    if (callbacks_.onSpeechFollowChanged) {
        callbacks_.onSpeechFollowChanged(speechRequested_);
    }
    if (speechRequested_) {
        std::wstring message = SpeechHint();
        if (!message.empty() && callbacks_.onStatusMessage) {
            callbacks_.onStatusMessage(message);
        }
    }
    lastFlash_ = std::chrono::steady_clock::now();
    if (hwnd_) Render();
}

std::wstring MemoPrompterOverlay::SpeechHint() const {
    if (!speechRequested_) {
        return {};
    }
    if (speechSessionActive_) {
        return TrSource(L"语音跟随已启用（本机离线识别）");
    }
    if (speechStarting_) {
        return TrSource(L"正在启动本机离线语音识别…");
    }
    if (speechDecision_.availability != mortalsc::SpeechFollowAvailability::Available) {
        return mortalsc::Utf8ToWide(speechDecision_.hint);
    }
    if (speechSessionFailed_ && !speechFailureHint_.empty()) {
        return speechFailureHint_;
    }
    if (hwnd_ && activeTab_ != 1) {
        return TrSource(L"语音跟随已开启（切换至提词页后生效）");
    }
    return TrSource(L"语音跟随未启用");
}

bool MemoPrompterOverlay::BeginEditMode() {
    if (!hwnd_ || editHwnd_) {
        return false;
    }
    StopSpeechSession();
    speechDecision_.active = false;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    // Hotkeys stay registered on the hidden display window while editing.
    editBgBrush_ = CreateSolidBrush(RGB(15, 17, 21));
    const int fontPx = static_cast<int>(std::lround(16.0f * dpiScale_));
    editFont_ = CreateFontW(
        -fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
        L"Microsoft YaHei UI");

    editHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kEditClassName,
        (activeTab_ == 0 ? TrSource(L"MortalSC 备忘记事编辑") : TrSource(L"MortalSC 提词稿编辑")).c_str(),
        WS_POPUP,
        winX_, winY_, winW_, winH_,
        nullptr, nullptr, hInst, this);
    if (!editHwnd_) {
        if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; }
        if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
        return false;
    }
    ExcludeWindowFromCapture(editHwnd_, "MemoPrompterEditor");

    editReady_ = false;
    endingEdit_ = false;
    editDirty_ = false;

    const std::wstring labelText = activeTab_ == 0
        ? TrSource(L"备忘记事 · 本地自动保存 · 点击窗口外 / Esc 返回")
        : TrSource(L"提词稿（每行一句）· 本地自动保存 · 点击窗口外 / Esc 返回");
    HWND label = CreateWindowExW(
        0, L"STATIC", labelText.c_str(),
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
        12, 8, std::max(100, winW_ - 120), 24,
        editHwnd_, nullptr, hInst, nullptr);
    if (label && editFont_) {
        SendMessageW(label, WM_SETFONT, reinterpret_cast<WPARAM>(editFont_), FALSE);
    }

    editDoneButton_ = CreateWindowExW(
        0, L"BUTTON", TrSource(L"完成 (Esc)").c_str(),
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
        winW_ - 96, 5, 84, 28,
        editHwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditDoneButtonId)), hInst, nullptr);
    if (editDoneButton_ && editFont_) {
        SendMessageW(editDoneButton_, WM_SETFONT, reinterpret_cast<WPARAM>(editFont_), FALSE);
    }

    editControl_ = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | ES_NOHIDESEL | ES_LEFT,
        10, 40, std::max(100, winW_ - 20), std::max(60, winH_ - 50),
        editHwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditControlId)), hInst, nullptr);
    if (!editControl_) {
        DestroyWindow(editHwnd_);
        editHwnd_ = nullptr;
        editDoneButton_ = nullptr;
        if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; }
        if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
        return false;
    }
    if (editFont_) {
        SendMessageW(editControl_, WM_SETFONT, reinterpret_cast<WPARAM>(editFont_), FALSE);
    }
    SendMessageW(editControl_, EM_SETLIMITTEXT, static_cast<WPARAM>(1 << 20), 0);
    SetWindowTextW(editControl_, (activeTab_ == 0 ? memoText_ : prompterText_).c_str());
    SetWindowSubclass(editControl_, &MemoPrompterOverlay::EditSubclassProc, 1, reinterpret_cast<DWORD_PTR>(this));

    ShowWindow(hwnd_, SW_HIDE);
    ShowWindow(editHwnd_, SW_SHOW);
    SetWindowPos(editHwnd_, HWND_TOPMOST, winX_, winY_, winW_, winH_, SWP_SHOWWINDOW);
    SetForegroundWindow(editHwnd_);
    SetFocus(editControl_);
    editReady_ = true;
    SetTimer(editHwnd_, kEditDebounceTimerId, 500, nullptr);
    return true;
}

void MemoPrompterOverlay::SetEditText(const std::wstring& text) {
    if (editControl_) {
        SetWindowTextW(editControl_, text.c_str());
        editDirty_ = true;
    }
}

void MemoPrompterOverlay::SaveCurrentDocument() {
    if (!editControl_) {
        return;
    }
    const int len = std::max(0, GetWindowTextLengthW(editControl_));
    std::wstring text(static_cast<size_t>(len) + 1, L'\0');
    if (len > 0) {
        GetWindowTextW(editControl_, text.data(), len + 1);
    }
    text.resize(static_cast<size_t>(len));

    // Capture caret position as UTF-8 byte offset for "start from cursor".
    DWORD selStart = 0, selEnd = 0;
    SendMessageW(editControl_, EM_GETSEL, reinterpret_cast<WPARAM>(&selStart), reinterpret_cast<LPARAM>(&selEnd));
    const std::wstring prefix = text.substr(0, std::min<size_t>(selStart, text.size()));
    cursorByteOffset_ = mortalsc::WideToUtf8(prefix).size();

    const std::string utf8 = mortalsc::WideToUtf8(text);
    const std::string& path = (activeTab_ == 0) ? memoPath_ : prompterPath_;
    auto err = mortalsc::WriteLocalTextFileUtf8(path, utf8);
    if (err.Ok()) {
        lastSavedPath_ = path;
    } else {
        mortalsc::LogWarn("Failed to save local memo/prompter file: " + err.message);
    }

    if (activeTab_ == 0) {
        memoText_ = text;
    } else {
        prompterText_ = text;
        RegeneratePrompterLines();
        if (!prompterLines_.empty()) {
            const int fromCursor = mortalsc::FindPrompterLineForCursor(utf8, cursorByteOffset_);
            const int line = std::clamp(fromCursor, 0, static_cast<int>(prompterLines_.size()) - 1);
            scroll_.offsetLines = static_cast<double>(line);
            scroll_.activeLine = line;
        }
        ResetSpeechMatchState();
    }
    editDirty_ = false;
}

void MemoPrompterOverlay::EndEditMode() {
    if (!editHwnd_ || endingEdit_) {
        return;
    }
    endingEdit_ = true;
    if (editControl_ && editDirty_) {
        SaveCurrentDocument();
    } else if (editControl_) {
        // Still capture caret position for start-from-cursor.
        const int len = std::max(0, GetWindowTextLengthW(editControl_));
        DWORD selStart = 0, selEnd = 0;
        SendMessageW(editControl_, EM_GETSEL, reinterpret_cast<WPARAM>(&selStart), reinterpret_cast<LPARAM>(&selEnd));
        std::wstring text(static_cast<size_t>(len) + 1, L'\0');
        if (len > 0) GetWindowTextW(editControl_, text.data(), len + 1);
        text.resize(static_cast<size_t>(len));
        cursorByteOffset_ = mortalsc::WideToUtf8(text.substr(0, std::min<size_t>(selStart, text.size()))).size();
    }

    HWND h = editHwnd_;
    editHwnd_ = nullptr;
    KillTimer(h, kEditDebounceTimerId);
    if (editControl_) {
        RemoveWindowSubclass(editControl_, &MemoPrompterOverlay::EditSubclassProc, 1);
        editControl_ = nullptr;
    }
    editDoneButton_ = nullptr;
    DestroyWindow(h);
    if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; }
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
    endingEdit_ = false;
    editReady_ = false;

    if (hwnd_) {
        EnsureDib();
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        SetWindowPos(hwnd_, HWND_TOPMOST, winX_, winY_, winW_, winH_, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        EvaluateSpeech();
        lastTick_ = std::chrono::steady_clock::now();
        Render();
    }
}

void MemoPrompterOverlay::SyncGeometryCallback() {
    if (geometryDirty_ && callbacks_.onGeometryChanged) {
        const int logicalW = static_cast<int>(std::lround(winW_ / dpiScale_));
        const int logicalH = static_cast<int>(std::lround(winH_ / dpiScale_));
        callbacks_.onGeometryChanged(winX_, winY_, logicalW, logicalH);
        geometryDirty_ = false;
    }
}

int MemoPrompterOverlay::HitTestButton(POINT pt) const {
    if (PtInRectSimple(rcTabMemo_, pt)) return BtnTabMemo;
    if (PtInRectSimple(rcTabPrompter_, pt)) return BtnTabPrompter;
    if (PtInRectSimple(rcEdit_, pt)) return BtnEdit;
    if (PtInRectSimple(rcSpeech_, pt)) return BtnSpeech;
    if (PtInRectSimple(rcClose_, pt)) return BtnClose;
    if (PtInRectSimple(rcPrev_, pt)) return BtnPrev;
    if (PtInRectSimple(rcNext_, pt)) return BtnNext;
    if (PtInRectSimple(rcCursor_, pt)) return BtnCursor;
    if (PtInRectSimple(rcPause_, pt)) return BtnPause;
    if (PtInRectSimple(rcAuto_, pt)) return BtnAuto;
    return BtnNone;
}

void MemoPrompterOverlay::FireButton(int id) {
    switch (id) {
        case BtnTabMemo: SelectTab(0); break;
        case BtnTabPrompter: SelectTab(1); break;
        case BtnEdit: BeginEditMode(); break;
        case BtnSpeech: ToggleSpeechFollow(); break;
        case BtnClose: Hide(); break;
        case BtnPrev: PreviousLine(); break;
        case BtnNext: NextLine(); break;
        case BtnCursor: StartFromCursor(); break;
        case BtnPause: TogglePause(); break;
        case BtnAuto: ToggleAutoScroll(); break;
        default: break;
    }
}

void MemoPrompterOverlay::DrawButton(int id, const RECT& rc, const std::wstring& label, bool active, bool accent) {
    if (!renderTarget_) return;
    (void)id;
    const float s = dpiScale_;
    const bool hovered = (hoveredBtn_ == id);
    const bool pressed = (pressedBtn_ == id);
    const float alpha = pressed ? 0.24f : (hovered ? 0.17f : 0.08f);

    ComPtr<ID2D1SolidColorBrush> bg;
    ComPtr<ID2D1SolidColorBrush> border;
    ComPtr<ID2D1SolidColorBrush> text;
    if (accent || active) {
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.976f, 0.451f, 0.086f, active ? 0.28f : alpha), &bg);
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.976f, 0.451f, 0.086f, active ? 0.9f : 0.45f), &border);
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.96f, 0.90f, 1.0f), &text);
    } else {
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, alpha), &bg);
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), &border);
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.93f, 0.95f, 0.98f, 1.0f), &text);
    }

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
        D2D1::RectF(static_cast<float>(rc.left), static_cast<float>(rc.top),
                    static_cast<float>(rc.right), static_cast<float>(rc.bottom)),
        6.0f * s, 6.0f * s);
    if (bg) renderTarget_->FillRoundedRectangle(rr, bg.Get());
    if (border) renderTarget_->DrawRoundedRectangle(rr, border.Get(), 1.0f * s);
    if (toolbarFormat_ && text) {
        renderTarget_->DrawTextW(
            label.c_str(), static_cast<UINT32>(label.size()), toolbarFormat_.Get(),
            D2D1::RectF(static_cast<float>(rc.left) + 2.0f * s, static_cast<float>(rc.top),
                        static_cast<float>(rc.right) - 2.0f * s, static_cast<float>(rc.bottom)),
            text.Get());
    }
}

void MemoPrompterOverlay::RenderMemoBody(const D2D1_RECT_F& body, float s) {
    if (!renderTarget_ || !memoFormat_) return;
    const float padX = 14.0f * s;
    const float padY = 10.0f * s;
    const float maxW = std::max(40.0f, body.right - body.left - padX * 2.0f);
    const float viewH = body.bottom - body.top;

    ComPtr<ID2D1SolidColorBrush> textBrush;
    ComPtr<ID2D1SolidColorBrush> hintBrush;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f), &textBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.62f, 0.66f, 0.74f, 1.0f), &hintBrush);

    renderTarget_->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (memoText_.empty()) {
        const std::wstring hint = TrSource(L"点击「编辑」记录备忘内容\n内容仅保存在本机，不会写入日志或上传。");
        ComPtr<IDWriteTextLayout> hintLayout;
        if (SUCCEEDED(dwriteFactory_->CreateTextLayout(hint.c_str(), static_cast<UINT32>(hint.size()), memoFormat_.Get(), maxW, viewH, &hintLayout))) {
            D2D1_POINT_2F origin = D2D1::Point2F(body.left + padX, body.top + padY);
            renderTarget_->DrawTextLayout(origin, hintLayout.Get(), hintBrush.Get());
        }
        renderTarget_->PopAxisAlignedClip();
        memoMaxScroll_ = 0.0f;
        return;
    }

    ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(dwriteFactory_->CreateTextLayout(
            memoText_.c_str(), static_cast<UINT32>(memoText_.size()), memoFormat_.Get(), maxW, 100000.0f, &layout))) {
        DWRITE_TEXT_METRICS tm{};
        layout->GetMetrics(&tm);
        memoMaxScroll_ = std::max(0.0f, tm.height - viewH + padY * 2.0f);
        memoScroll_ = std::clamp(memoScroll_, 0.0f, memoMaxScroll_);
        const D2D1_POINT_2F origin = D2D1::Point2F(body.left + padX, body.top + padY - memoScroll_);
        renderTarget_->DrawTextLayout(origin, layout.Get(), textBrush.Get());
    }

    renderTarget_->PopAxisAlignedClip();

    if (memoMaxScroll_ > 1.0f) {
        const float trackX = body.right - 7.0f * s;
        const float trackTop = body.top + 8.0f * s;
        const float trackH = std::max(20.0f, viewH - 16.0f * s);
        ComPtr<ID2D1SolidColorBrush> trackBrush, thumbBrush;
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), &trackBrush);
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.976f, 0.451f, 0.086f, 0.85f), &thumbBrush);
        renderTarget_->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(trackX, trackTop, trackX + 3.0f * s, trackTop + trackH), 1.5f * s, 1.5f * s),
            trackBrush.Get());
        const float thumbH = std::max(24.0f * s, trackH * (viewH / (viewH + memoMaxScroll_)));
        const float thumbY = trackTop + (trackH - thumbH) * (memoScroll_ / std::max(1.0f, memoMaxScroll_));
        renderTarget_->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(trackX, thumbY, trackX + 3.0f * s, thumbY + thumbH), 1.5f * s, 1.5f * s),
            thumbBrush.Get());
    }
}

void MemoPrompterOverlay::RenderPrompterBody(const D2D1_RECT_F& body, float s) {
    if (!renderTarget_ || !prompterFormat_) return;
    const float padX = 16.0f * s;
    const float maxW = std::max(60.0f, body.right - body.left - padX * 2.0f);

    ComPtr<ID2D1SolidColorBrush> textBrush;
    ComPtr<ID2D1SolidColorBrush> hintBrush;
    ComPtr<ID2D1SolidColorBrush> activeFill;
    ComPtr<ID2D1SolidColorBrush> activeBar;
    ComPtr<ID2D1SolidColorBrush> dimBrush;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.96f, 0.98f, 1.0f), &textBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.62f, 0.32f, 0.16f), &activeFill);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.976f, 0.451f, 0.086f, 0.95f), &activeBar);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.62f, 0.66f, 0.74f, 1.0f), &hintBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.80f, 0.83f, 0.89f, 0.86f), &dimBrush);

    renderTarget_->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (prompterLines_.empty()) {
        const std::wstring hint = TrSource(L"点击「编辑」输入提词稿（每行一句）\n可使用上下行 / 光标起点 / 自动滚动 / 语音跟随辅助录制。");
        ComPtr<IDWriteTextLayout> hintLayout;
        if (SUCCEEDED(dwriteFactory_->CreateTextLayout(hint.c_str(), static_cast<UINT32>(hint.size()), memoFormat_.Get(), maxW, body.bottom - body.top, &hintLayout))) {
            renderTarget_->DrawTextLayout(D2D1::Point2F(body.left + padX, body.top + 12.0f * s), hintLayout.Get(), hintBrush.Get());
        }
        renderTarget_->PopAxisAlignedClip();
        return;
    }

    std::wstring joined;
    std::vector<UINT32> logicalStarts;
    logicalStarts.reserve(prompterLines_.size());
    for (size_t i = 0; i < prompterLines_.size(); ++i) {
        logicalStarts.push_back(static_cast<UINT32>(joined.size()));
        joined += prompterLines_[i];
        if (i + 1 < prompterLines_.size()) {
            joined += L"\r\n";
        }
    }

    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwriteFactory_->CreateTextLayout(
            joined.c_str(), static_cast<UINT32>(joined.size()), prompterFormat_.Get(), maxW, 200000.0f, &layout))) {
        renderTarget_->PopAxisAlignedClip();
        return;
    }

    UINT32 lineMetricCount = 0;
    layout->GetLineMetrics(nullptr, 0, &lineMetricCount);
    std::vector<DWRITE_LINE_METRICS> metrics(lineMetricCount);
    if (lineMetricCount > 0) {
        layout->GetLineMetrics(metrics.data(), lineMetricCount, &lineMetricCount);
    }

    const int logicalCount = static_cast<int>(prompterLines_.size());
    std::vector<float> logicalTop(static_cast<size_t>(logicalCount), -1.0f);
    std::vector<float> logicalBottom(static_cast<size_t>(logicalCount), -1.0f);

    float yCursor = 0.0f;
    UINT32 textPos = 0;
    for (UINT32 i = 0; i < lineMetricCount; ++i) {
        const UINT32 lineStart = textPos;
        textPos += metrics[i].length;
        // Locate the logical line that owns this visual line.
        int owner = static_cast<int>(
            std::upper_bound(logicalStarts.begin(), logicalStarts.end(), lineStart) - logicalStarts.begin()) - 1;
        owner = std::clamp(owner, 0, logicalCount - 1);
        if (logicalTop[static_cast<size_t>(owner)] < 0.0f) {
            logicalTop[static_cast<size_t>(owner)] = yCursor;
        }
        logicalBottom[static_cast<size_t>(owner)] = yCursor + metrics[i].height;
        yCursor += metrics[i].height;
    }
    for (int i = 0; i < logicalCount; ++i) {
        if (logicalTop[static_cast<size_t>(i)] < 0.0f) {
            logicalTop[static_cast<size_t>(i)] = yCursor;
            logicalBottom[static_cast<size_t>(i)] = yCursor;
        }
    }
    const float avgH = logicalCount > 0
        ? (logicalTop[static_cast<size_t>(logicalCount - 1)] + 1.0f) / std::max(1, logicalCount)
        : 0.0f;
    const float fallbackH = std::max(20.0f * s, 28.0f * s);

    const int activeLine = std::clamp(scroll_.activeLine, 0, logicalCount - 1);
    const mortalsc::PrompterViewport vp = mortalsc::ComputePrompterViewport(activeLine, prompterLines_.size(), settings_.visibleLines);
    const double floorLine = std::floor(scroll_.offsetLines);
    const float frac = static_cast<float>(std::clamp(scroll_.offsetLines - floorLine, 0.0, 1.0));

    const float activeTop = logicalTop[static_cast<size_t>(activeLine)];
    const float activeBottom = logicalBottom[static_cast<size_t>(activeLine)];
    const float step = avgH > 1.0f ? avgH : fallbackH;
    const float scrollY = activeTop - static_cast<float>(vp.activeRow) * avgH + frac * step;

    const float highlightTop = body.top + 6.0f * s + (activeTop - scrollY);
    const float highlightBottom = body.top + 6.0f * s + (activeBottom - scrollY);

    // Soft edge fade bands (top/bottom) to hint overflowing script.
    D2D1_ROUNDED_RECT hl = D2D1::RoundedRect(
        D2D1::RectF(body.left + 8.0f * s, highlightTop, body.right - 8.0f * s, highlightBottom),
        8.0f * s, 8.0f * s);
    renderTarget_->FillRoundedRectangle(hl, activeFill.Get());
    renderTarget_->FillRoundedRectangle(
        D2D1::RoundedRect(
            D2D1::RectF(body.left + 10.0f * s, highlightTop + 4.0f * s, body.left + 13.5f * s, highlightBottom - 4.0f * s),
            1.75f * s, 1.75f * s),
        activeBar.Get());

    renderTarget_->SetTransform(D2D1::Matrix3x2F::Translation(padX, body.top + 6.0f * s - scrollY));
    renderTarget_->DrawTextLayout(D2D1::Point2F(0.0f, 0.0f), layout.Get(), dimBrush.Get());
    renderTarget_->SetTransform(D2D1::Matrix3x2F::Identity());

    // Re-draw the active logical line on top with brighter text for readability.
    std::wstring activeText = prompterLines_[static_cast<size_t>(activeLine)];
    ComPtr<IDWriteTextLayout> activeLayout;
    if (SUCCEEDED(dwriteFactory_->CreateTextLayout(
            activeText.c_str(), static_cast<UINT32>(activeText.size()), prompterFormat_.Get(), maxW, 20000.0f, &activeLayout))) {
        const float ax = body.left + padX;
        const float ay = body.top + 6.0f * s + (activeTop - scrollY);
        renderTarget_->DrawTextLayout(D2D1::Point2F(ax, ay), activeLayout.Get(), textBrush.Get());
    }

    renderTarget_->PopAxisAlignedClip();
}

void MemoPrompterOverlay::RenderStatusBar(float s) {
    if (!renderTarget_ || !statusFormat_) return;
    const float top = static_cast<float>(rcStatus_.top);
    const float bottom = static_cast<float>(rcStatus_.bottom);
    ComPtr<ID2D1SolidColorBrush> divider, textBrush, warnBrush, okBrush;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), &divider);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.64f, 0.68f, 0.76f, 1.0f), &textBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.961f, 0.620f, 0.043f, 1.0f), &warnBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.063f, 0.725f, 0.506f, 1.0f), &okBrush);
    renderTarget_->DrawLine(D2D1::Point2F(0.0f, top), D2D1::Point2F(static_cast<float>(winW_), top), divider.Get(), 1.0f * s);

    std::wstring leftText;
    ID2D1SolidColorBrush* brush = textBrush.Get();
    if (speechRequested_) {
        if (speechSessionActive_) {
            leftText = TrSource(L"语音跟随：已启用（本机离线识别，文本仅内存匹配）");
            brush = okBrush.Get();
        } else {
            leftText = SpeechHint();
            brush = warnBrush.Get();
        }
    } else if (activeTab_ == 1) {
        wchar_t buf[160];
        swprintf_s(
            buf, TrSource(L"第 %d/%d 行 · %s · 速度 %d 行/分 · 快捷键 Ctrl+Alt+Shift+↑↓ / Enter / P / R").c_str(),
            scroll_.activeLine + 1, std::max(1, static_cast<int>(prompterLines_.size())),
            autoScrollEnabled_ ? (paused_ ? TrSource(L"已暂停") : TrSource(L"自动滚动")) : TrSource(L"手动滚动"),
            settings_.scrollSpeed);
        leftText = buf;
    } else {
        const std::wstring hint = speechSessionActive_
            ? TrSource(L"备忘记事 · 仅本机保存 · 滚轮浏览 · 快捷键 Ctrl+Alt+Shift+↑↓ 切换提词行")
            : TrSource(L"备忘记事 · 仅本机保存 · 滚轮浏览 · Ctrl+Alt+Shift+↑↓/Enter/P/R 控制提词");
        leftText = hint;
    }

    renderTarget_->PushAxisAlignedClip(
        D2D1::RectF(static_cast<float>(rcStatus_.left), top + 1.0f * s, static_cast<float>(rcStatus_.right), bottom),
        D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    renderTarget_->DrawTextW(
        leftText.c_str(), static_cast<UINT32>(leftText.size()), statusFormat_.Get(),
        D2D1::RectF(static_cast<float>(rcStatus_.left), top, static_cast<float>(rcStatus_.right), bottom),
        brush);
    renderTarget_->PopAxisAlignedClip();
}

void MemoPrompterOverlay::Render() {
    if (!hwnd_ || !renderTarget_ || !memDc_) return;
    if (!EnsureDib() || !EnsureTextFormats()) return;

    RECT rcBind{0, 0, winW_, winH_};
    if (FAILED(renderTarget_->BindDC(memDc_, &rcBind))) return;

    renderTarget_->BeginDraw();
    renderTarget_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    renderTarget_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const float s = dpiScale_;
    const float W = static_cast<float>(winW_);
    const float H = static_cast<float>(winH_);
    const float alpha = ClampF(settings_.backgroundOpacity, 0.25f, 1.0f);

    ComPtr<ID2D1SolidColorBrush> bgBrush;
    ComPtr<ID2D1SolidColorBrush> borderBrush;
    ComPtr<ID2D1SolidColorBrush> headerTint;
    ComPtr<ID2D1SolidColorBrush> divider;
    ComPtr<ID2D1SolidColorBrush> gripBrush;
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.063f, 0.075f, 0.102f, alpha), &bgBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &borderBrush);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.045f), &headerTint);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f), &divider);
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.30f), &gripBrush);

    D2D1_ROUNDED_RECT frame = D2D1::RoundedRect(D2D1::RectF(1.5f * s, 1.5f * s, W - 1.5f * s, H - 1.5f * s), 13.0f * s, 13.0f * s);
    renderTarget_->FillRoundedRectangle(frame, bgBrush.Get());
    renderTarget_->DrawRoundedRectangle(frame, borderBrush.Get(), 1.2f * s);

    // Header tint clipped to body width (keeps rounded top corners visually clean enough).
    renderTarget_->FillRectangle(D2D1::RectF(2.0f * s, 2.0f * s, W - 2.0f * s, 61.0f * s), headerTint.Get());
    renderTarget_->DrawLine(D2D1::Point2F(2.0f * s, 61.0f * s), D2D1::Point2F(W - 2.0f * s, 61.0f * s), divider.Get(), 1.0f * s);

    // Toolbar row 1
    DrawButton(BtnTabMemo, rcTabMemo_, TrSource(L"备忘"), activeTab_ == 0, false);
    DrawButton(BtnTabPrompter, rcTabPrompter_, TrSource(L"提词"), activeTab_ == 1, false);
    DrawButton(BtnEdit, rcEdit_, TrSource(L"编辑"), false, false);
    const bool speechOn = speechRequested_ && speechSessionActive_;
    const std::wstring speechLabel = speechOn
        ? TrSource(L"语音:开")
        : (speechRequested_
            ? (speechSessionFailed_ || speechDecision_.availability != mortalsc::SpeechFollowAvailability::Available
                ? TrSource(L"语音:降级") : TrSource(L"语音:待命"))
            : TrSource(L"语音:关"));
    DrawButton(BtnSpeech, rcSpeech_, speechLabel, speechOn, false);
    DrawButton(BtnClose, rcClose_, L"×", false, false);

    // Toolbar row 2
    DrawButton(BtnPrev, rcPrev_, L"▲", false, false);
    DrawButton(BtnNext, rcNext_, L"▼", false, false);
    DrawButton(BtnCursor, rcCursor_, TrSource(L"光标起点"), false, false);
    DrawButton(BtnPause, rcPause_, paused_ ? TrSource(L"继续") : TrSource(L"暂停"), paused_, false);
    DrawButton(BtnAuto, rcAuto_, autoScrollEnabled_ ? TrSource(L"自动") : TrSource(L"手动"), autoScrollEnabled_, false);

    const D2D1_RECT_F bodyRect = D2D1::RectF(
        static_cast<float>(rcBody_.left), static_cast<float>(rcBody_.top),
        static_cast<float>(rcBody_.right), static_cast<float>(rcBody_.bottom));
    if (activeTab_ == 0) {
        RenderMemoBody(bodyRect, s);
    } else {
        RenderPrompterBody(bodyRect, s);
    }

    RenderStatusBar(s);

    // Resize grip (three diagonal strokes)
    for (int i = 0; i < 3; ++i) {
        const float off = static_cast<float>(i) * 3.5f * s;
        renderTarget_->DrawLine(
            D2D1::Point2F(W - 5.0f * s - off, H - 4.0f * s),
            D2D1::Point2F(W - 4.0f * s, H - 5.0f * s - off),
            gripBrush.Get(), 1.3f * s);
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

LRESULT CALLBACK MemoPrompterOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    MemoPrompterOverlay* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<MemoPrompterOverlay*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<MemoPrompterOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK MemoPrompterOverlay::EditWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    MemoPrompterOverlay* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<MemoPrompterOverlay*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<MemoPrompterOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleEditMessage(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK MemoPrompterOverlay::EditSubclassProc(
    HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR refData)
{
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        auto* self = reinterpret_cast<MemoPrompterOverlay*>(refData);
        if (self && self->editHwnd_) {
            PostMessageW(self->editHwnd_, kMsgFinishEdit, 0, 0);
        }
        return 0;
    }
    if (msg == WM_CHAR && (wp == VK_ESCAPE || wp == 27)) {
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

LRESULT MemoPrompterOverlay::HandleEditMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND: {
            HDC dc = reinterpret_cast<HDC>(wp);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            HBRUSH bg = editBgBrush_ ? editBgBrush_ : reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
            FillRect(dc, &rc, bg);
            return 1;
        }
        case WM_SIZE: {
            const int w = LOWORD(lp);
            const int h = HIWORD(lp);
            int labelW = std::max(60, w - 120);
            if (HWND label = GetDlgItem(hwnd, 0)) {
                // The static label is the first child; reposition by enumeration.
                (void)label;
            }
            if (editControl_) {
                MoveWindow(editControl_, 10, 40, std::max(80, w - 20), std::max(40, h - 50), TRUE);
            }
            if (editDoneButton_) {
                MoveWindow(editDoneButton_, std::max(10, w - 96), 5, 84, 28, TRUE);
            }
            if (HWND firstChild = GetWindow(hwnd, GW_CHILD)) {
                if (firstChild != editControl_ && firstChild != editDoneButton_) {
                    MoveWindow(firstChild, 12, 8, labelW, 24, TRUE);
                }
            }
            return 0;
        }
        case WM_CTLCOLOREDIT: {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetTextColor(dc, RGB(243, 245, 248));
            SetBkColor(dc, RGB(15, 17, 21));
            return reinterpret_cast<LRESULT>(editBgBrush_ ? editBgBrush_ : GetStockObject(BLACK_BRUSH));
        }
        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetTextColor(dc, RGB(180, 188, 204));
            SetBkColor(dc, RGB(15, 17, 21));
            return reinterpret_cast<LRESULT>(editBgBrush_ ? editBgBrush_ : GetStockObject(BLACK_BRUSH));
        }
        case WM_TIMER:
            if (wp == kEditDebounceTimerId) {
                if (editDirty_) SaveCurrentDocument();
                return 0;
            }
            break;
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            const int code = HIWORD(wp);
            if (id == kEditDoneButtonId && code == BN_CLICKED) {
                PostMessageW(hwnd, kMsgFinishEdit, 0, 0);
                return 0;
            }
            if (id == kEditControlId && code == EN_CHANGE) {
                editDirty_ = true;
                return 0;
            }
            break;
        }
        case kMsgFinishEdit:
            EndEditMode();
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                PostMessageW(hwnd, kMsgFinishEdit, 0, 0);
                return 0;
            }
            break;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && editReady_ && !endingEdit_) {
                PostMessageW(hwnd, kMsgFinishEdit, 0, 0);
            }
            return 0;
        case WM_CLOSE:
            PostMessageW(hwnd, kMsgFinishEdit, 0, 0);
            return 0;
        case WM_DESTROY:
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT MemoPrompterOverlay::HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case kMsgSpeechResult:
            if (static_cast<uint64_t>(wp) == activeSpeechSessionId_) {
                HandleSpeechResultMessage();
            }
            return 0;

        case kMsgSpeechCompleted:
            if (static_cast<uint64_t>(wp) == activeSpeechSessionId_) {
                HandleSpeechCompletedMessage(static_cast<int>(lp));
            }
            return 0;

        case kMsgSpeechCompileDone:
            if (static_cast<uint64_t>(wp) == activeSpeechSessionId_ && speechStarting_) {
                HandleSpeechCompileDoneMessage(static_cast<int>(lp));
            }
            return 0;

        case kMsgSpeechStartDone:
            if (static_cast<uint64_t>(wp) == activeSpeechSessionId_ && speechStarting_) {
                HandleSpeechStartDoneMessage(static_cast<int>(lp));
            }
            return 0;

        case WM_TIMER:
            if (wp == kOverlayTimerId) {
                const auto now = std::chrono::steady_clock::now();
                const double dt = std::chrono::duration<double>(now - lastTick_).count();
                lastTick_ = now;

                if (speechStarting_ && now >= speechStartDeadline_) {
                    mortalsc::LogWarn("Speech follow start timed out; degrading to timed scrolling.");
                    DegradeSpeechFollow(TrSource(L"离线语音识别启动超时，已自动降级为快捷键/匀速滚动提词。"));
                } else if (speechSessionActive_ && !paused_ && !speechPaused_) {
                    const double sinceMatch = std::chrono::duration<double>(now - speechLastMatchTime_).count();
                    if (mortalsc::ShouldDegradeSpeechFollowByNoMatch(true, false, sinceMatch, 8.0)) {
                        mortalsc::LogWarn("Speech follow produced no matching utterance; degrading to timed scrolling.");
                        DegradeSpeechFollow(TrSource(L"未识别到与提词稿匹配的语音内容，已自动降级为按速度匀速滚动提词。"));
                    }
                }

                if (activeTab_ == 1 && autoScrollEnabled_ && !paused_ && !prompterLines_.empty() &&
                    !speechSessionActive_) {
                    // Speech-follow session drives line advancement on recognition
                    // results; constant-speed scrolling only runs when degraded/off.
                    scroll_ = mortalsc::AdvancePrompterScroll(scroll_, dt, settings_.scrollSpeed, prompterLines_.size());
                    speechProgress_.currentLine = scroll_.activeLine;
                    Render();
                } else {
                    const double sinceFlash = std::chrono::duration<double>(now - lastFlash_).count();
                    if (sinceFlash < 1.2) {
                        Render();
                    }
                }
                return 0;
            }
            break;

        case WM_HOTKEY: {
            const int id = static_cast<int>(wp);
            if (id == kHotkeyPrevId) { PreviousLine(); return 0; }
            if (id == kHotkeyNextId) { NextLine(); return 0; }
            if (id == kHotkeyCursorId) { StartFromCursor(); return 0; }
            if (id == kHotkeyPauseId) { TogglePause(); return 0; }
            if (id == kHotkeyAutoId) { ToggleAutoScroll(); return 0; }
            break;
        }

        case WM_MOUSEMOVE: {
            if (!mouseTracked_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                mouseTracked_ = true;
            }
            if (dragging_) {
                POINT cur{};
                GetCursorPos(&cur);
                int nx = cur.x - dragOffset_.x;
                int ny = cur.y - dragOffset_.y;
                ClampToVisibleScreen(nx, ny);
                if (nx != winX_ || ny != winY_) {
                    winX_ = nx;
                    winY_ = ny;
                    geometryDirty_ = true;
                    SetWindowPos(hwnd, HWND_TOPMOST, winX_, winY_, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                    Render();
                }
                return 0;
            }
            if (resizing_) {
                POINT cur{};
                GetCursorPos(&cur);
                const int minW = static_cast<int>(std::lround(430.0f * dpiScale_));
                const int minH = static_cast<int>(std::lround(200.0f * dpiScale_));
                const int nw = std::max(minW, static_cast<int>(cur.x) - winX_);
                const int nh = std::max(minH, static_cast<int>(cur.y) - winY_);
                if (nw != winW_ || nh != winH_) {
                    winW_ = nw;
                    winH_ = nh;
                    geometryDirty_ = true;
                    ComputeLayout();
                    SetWindowPos(hwnd, HWND_TOPMOST, winX_, winY_, winW_, winH_, SWP_NOACTIVATE);
                    EnsureDib();
                    Render();
                }
                return 0;
            }
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            const int newHover = HitTestButton(pt);
            if (newHover != hoveredBtn_) {
                hoveredBtn_ = newHover;
                Render();
            }
            SetCursor(LoadCursorW(
                nullptr,
                newHover != BtnNone ? IDC_HAND : (PtInRectSimple(rcResize_, pt) ? IDC_SIZENWSE : IDC_SIZEALL)));
            return 0;
        }

        case WM_MOUSELEAVE:
            mouseTracked_ = false;
            if (hoveredBtn_ != BtnNone) {
                hoveredBtn_ = BtnNone;
                Render();
            }
            return 0;

        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (PtInRectSimple(rcResize_, pt)) {
                resizing_ = true;
                SetCapture(hwnd);
                return 0;
            }
            const int hit = HitTestButton(pt);
            if (hit != BtnNone) {
                pressedBtn_ = hit;
                SetCapture(hwnd);
                Render();
                return 0;
            }
            POINT cur{};
            GetCursorPos(&cur);
            dragOffset_.x = cur.x - winX_;
            dragOffset_.y = cur.y - winY_;
            dragging_ = true;
            SetCapture(hwnd);
            return 0;
        }

        case WM_LBUTTONUP: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (dragging_) {
                dragging_ = false;
                ReleaseCapture();
                SyncGeometryCallback();
                return 0;
            }
            if (resizing_) {
                resizing_ = false;
                ReleaseCapture();
                SyncGeometryCallback();
                return 0;
            }
            if (pressedBtn_ != BtnNone) {
                const int fired = pressedBtn_;
                pressedBtn_ = BtnNone;
                ReleaseCapture();
                if (HitTestButton(pt) == fired) {
                    FireButton(fired);
                } else {
                    Render();
                }
                return 0;
            }
            break;
        }

        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (activeTab_ == 0) {
                memoScroll_ = std::clamp(memoScroll_ - static_cast<float>(delta) / 120.0f * 46.0f * dpiScale_, 0.0f, memoMaxScroll_);
            } else if (!prompterLines_.empty()) {
                const int count = static_cast<int>(prompterLines_.size());
                const double stepLines = -static_cast<double>(delta) / 120.0;
                scroll_.offsetLines = std::clamp(scroll_.offsetLines + stepLines, 0.0, static_cast<double>(count - 1));
                scroll_.activeLine = std::clamp(static_cast<int>(std::floor(scroll_.offsetLines)), 0, count - 1);
                ResetSpeechMatchState();
                lastTick_ = std::chrono::steady_clock::now();
            }
            Render();
            return 0;
        }

        case WM_LBUTTONDBLCLK:
            BeginEditMode();
            return 0;

        case WM_DESTROY:
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace mortalsc::ui
