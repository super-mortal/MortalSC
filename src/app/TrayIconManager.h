#pragma once

#include "AppIcon.h"
#include "mortalsc/types.h"

#include <windows.h>
#include <functional>
#include <string>

namespace mortalsc::ui {

struct TrayCallbacks {
    std::function<void()> onShowMainWindow;
    std::function<void()> onStartRecording;
    std::function<void()> onTogglePause;
    std::function<void()> onStopRecording;
    std::function<void()> onOpenRecordingsFolder;
    std::function<void()> onOpenSettings;
    std::function<void()> onExitRequested;
    std::function<void()> onEndSession;
};

// Manages single-instance coordination + Win32 notification area tray icon & dynamic context menu.
class TrayIconManager {
public:
    TrayIconManager() = default;
    ~TrayIconManager();

    TrayIconManager(const TrayIconManager&) = delete;
    TrayIconManager& operator=(const TrayIconManager&) = delete;

    // Single-instance check: returns true if this process is the primary instance.
    // If another instance is already running, wakes it and returns false.
    static bool AcquireSingleInstanceOrWakeExisting();
    static void ReleaseSingleInstance();

    bool Initialize(TrayCallbacks callbacks);
    void RemoveTrayIcon();
    void Shutdown();

    void UpdateRecorderState(mortalsc::RecorderState state, const std::wstring& elapsedText = L"");
    void ShowBalloonHint(const std::wstring& title, const std::wstring& message);

    HWND HostHwnd() const noexcept { return hostHwnd_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void ShowContextMenu();
    void ApplyIconAndTooltip();

    HWND hostHwnd_ = nullptr;
    UINT trayMsgId_ = WM_APP + 101;
    UINT taskbarCreatedMsg_ = 0;
    UINT wakeMsg_ = 0;
    bool iconAdded_ = false;

    HICON iconIdle_ = nullptr;
    HICON iconRecording_ = nullptr;
    HICON iconPaused_ = nullptr;

    mortalsc::RecorderState state_ = mortalsc::RecorderState::Idle;
    std::wstring elapsedText_;
    TrayCallbacks callbacks_{};
};

} // namespace mortalsc::ui
