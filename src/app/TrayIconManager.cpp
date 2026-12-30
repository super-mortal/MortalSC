#include "pch.h"
#include "TrayIconManager.h"
#include "mortalsc/logger.h"

#include <shellapi.h>

namespace mortalsc::ui {

namespace {

constexpr wchar_t kSingleInstanceMutexName[] = L"Local\\MortalSC_SingleInstance_Mutex_v1";
constexpr wchar_t kTrayHostClassName[] = L"MortalSC_TrayHost_Window_v1";
constexpr wchar_t kWakeMessageName[] = L"MortalSC_WakeExistingInstance_v1";

constexpr UINT kTrayIconUid = 0x4D53;

enum TrayMenuCmd : UINT {
    kCmdShowMain = 1001,
    kCmdStartRecording = 1002,
    kCmdTogglePause = 1003,
    kCmdStopRecording = 1004,
    kCmdOpenFolder = 1005,
    kCmdSettings = 1006,
    kCmdExit = 1007
};

HANDLE g_singleInstanceMutex = nullptr;

} // namespace

bool TrayIconManager::AcquireSingleInstanceOrWakeExisting() {
    if (g_singleInstanceMutex) {
        return true;
    }
    g_singleInstanceMutex = CreateMutexW(nullptr, TRUE, kSingleInstanceMutexName);
    if (g_singleInstanceMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(g_singleInstanceMutex);
        g_singleInstanceMutex = nullptr;

        HWND existingHost = FindWindowW(kTrayHostClassName, nullptr);
        UINT wakeMsg = RegisterWindowMessageW(kWakeMessageName);
        if (existingHost) {
            PostMessageW(existingHost, wakeMsg, 0, 0);
        } else {
            PostMessageW(HWND_BROADCAST, wakeMsg, 0, 0);
        }
        return false;
    }
    return true;
}

void TrayIconManager::ReleaseSingleInstance() {
    if (g_singleInstanceMutex) {
        ReleaseMutex(g_singleInstanceMutex);
        CloseHandle(g_singleInstanceMutex);
        g_singleInstanceMutex = nullptr;
    }
}

TrayIconManager::~TrayIconManager() {
    Shutdown();
}

bool TrayIconManager::Initialize(TrayCallbacks callbacks) {
    if (hostHwnd_) {
        return true;
    }
    callbacks_ = std::move(callbacks);
    taskbarCreatedMsg_ = RegisterWindowMessageW(L"TaskbarCreated");
    wakeMsg_ = RegisterWindowMessageW(kWakeMessageName);

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &TrayIconManager::WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kTrayHostClassName;
    RegisterClassExW(&wc);

    hostHwnd_ = CreateWindowExW(
        0,
        kTrayHostClassName,
        L"MortalSC Tray Host",
        WS_OVERLAPPED,
        0, 0, 0, 0,
        nullptr,
        nullptr,
        hInst,
        this);
    if (!hostHwnd_) {
        mortalsc::LogError("Failed to create tray host window.");
        return false;
    }

    const int iconSize = GetSystemMetrics(SM_CXSMICON) > 0 ? GetSystemMetrics(SM_CXSMICON) : 16;
    iconIdle_ = CreateMortalSCIcon(iconSize * 2, IconVisualState::Idle);
    iconRecording_ = CreateMortalSCIcon(iconSize * 2, IconVisualState::Recording);
    iconPaused_ = CreateMortalSCIcon(iconSize * 2, IconVisualState::Paused);

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hostHwnd_;
    nid.uID = kTrayIconUid;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = trayMsgId_;
    nid.hIcon = iconIdle_;
    wcscpy_s(nid.szTip, TrSource(L"MortalSC · 就绪").c_str());

    iconAdded_ = (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);
    if (iconAdded_) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
    }
    return iconAdded_;
}

void TrayIconManager::RemoveTrayIcon() {
    if (iconAdded_ && hostHwnd_) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hostHwnd_;
        nid.uID = kTrayIconUid;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        iconAdded_ = false;
    }
}

void TrayIconManager::Shutdown() {
    RemoveTrayIcon();
    if (hostHwnd_) {
        DestroyWindow(hostHwnd_);
        hostHwnd_ = nullptr;
    }
    if (iconIdle_) { DestroyIcon(iconIdle_); iconIdle_ = nullptr; }
    if (iconRecording_) { DestroyIcon(iconRecording_); iconRecording_ = nullptr; }
    if (iconPaused_) { DestroyIcon(iconPaused_); iconPaused_ = nullptr; }
}

void TrayIconManager::UpdateRecorderState(mortalsc::RecorderState state, const std::wstring& elapsedText) {
    state_ = state;
    elapsedText_ = elapsedText;
    ApplyIconAndTooltip();
}

void TrayIconManager::ApplyIconAndTooltip() {
    if (!iconAdded_ || !hostHwnd_) return;

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hostHwnd_;
    nid.uID = kTrayIconUid;
    nid.uFlags = NIF_ICON | NIF_TIP;

    std::wstring tip;
    switch (state_) {
        case mortalsc::RecorderState::Recording:
            nid.hIcon = iconRecording_ ? iconRecording_ : iconIdle_;
            tip = TrSource(L"MortalSC · 正在录制");
            if (!elapsedText_.empty()) tip += L" (" + elapsedText_ + L")";
            break;
        case mortalsc::RecorderState::Paused:
            nid.hIcon = iconPaused_ ? iconPaused_ : iconIdle_;
            tip = TrSource(L"MortalSC · 已暂停");
            if (!elapsedText_.empty()) tip += L" (" + elapsedText_ + L")";
            break;
        case mortalsc::RecorderState::Starting:
            nid.hIcon = iconIdle_;
            tip = TrSource(L"MortalSC · 正在准备录制...");
            break;
        case mortalsc::RecorderState::Stopping:
            nid.hIcon = iconIdle_;
            tip = TrSource(L"MortalSC · 正在保存视频...");
            break;
        default:
            nid.hIcon = iconIdle_;
            tip = TrSource(L"MortalSC · 就绪");
            break;
    }
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayIconManager::ShowBalloonHint(const std::wstring& title, const std::wstring& message) {
    if (!iconAdded_ || !hostHwnd_) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hostHwnd_;
    nid.uID = kTrayIconUid;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid.szInfo, message.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayIconManager::ShowContextMenu() {
    if (!hostHwnd_) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING, kCmdShowMain, TrSource(L"显示主窗口").c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    if (state_ == mortalsc::RecorderState::Recording) {
        AppendMenuW(menu, MF_STRING, kCmdTogglePause, TrSource(L"暂停录制").c_str());
        AppendMenuW(menu, MF_STRING, kCmdStopRecording, TrSource(L"停止录制").c_str());
    } else if (state_ == mortalsc::RecorderState::Paused) {
        AppendMenuW(menu, MF_STRING, kCmdTogglePause, TrSource(L"继续录制").c_str());
        AppendMenuW(menu, MF_STRING, kCmdStopRecording, TrSource(L"停止录制").c_str());
    } else {
        const UINT flags = (state_ == mortalsc::RecorderState::Idle) ? MF_STRING : (MF_STRING | MF_GRAYED);
        AppendMenuW(menu, flags, kCmdStartRecording, TrSource(L"开始录制").c_str());
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdOpenFolder, TrSource(L"打开录制文件夹").c_str());
    AppendMenuW(menu, MF_STRING, kCmdSettings, TrSource(L"设置").c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExit, TrSource(L"退出 MortalSC").c_str());

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hostHwnd_);
    const UINT cmd = static_cast<UINT>(TrackPopupMenu(
        menu,
        TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        pt.x, pt.y,
        0,
        hostHwnd_,
        nullptr));
    PostMessageW(hostHwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
        case kCmdShowMain:
            if (callbacks_.onShowMainWindow) callbacks_.onShowMainWindow();
            break;
        case kCmdStartRecording:
            if (callbacks_.onStartRecording) callbacks_.onStartRecording();
            break;
        case kCmdTogglePause:
            if (callbacks_.onTogglePause) callbacks_.onTogglePause();
            break;
        case kCmdStopRecording:
            if (callbacks_.onStopRecording) callbacks_.onStopRecording();
            break;
        case kCmdOpenFolder:
            if (callbacks_.onOpenRecordingsFolder) callbacks_.onOpenRecordingsFolder();
            break;
        case kCmdSettings:
            if (callbacks_.onOpenSettings) callbacks_.onOpenSettings();
            break;
        case kCmdExit:
            if (callbacks_.onExitRequested) callbacks_.onExitRequested();
            break;
        default:
            break;
    }
}

LRESULT CALLBACK TrayIconManager::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    TrayIconManager* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<TrayIconManager*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<TrayIconManager*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(hwnd, msg, wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT TrayIconManager::HandleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == trayMsgId_) {
        const UINT ev = LOWORD(lp);
        if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
            ShowContextMenu();
            return 0;
        }
        if (ev == WM_LBUTTONDBLCLK || ev == WM_LBUTTONUP || ev == NIN_SELECT) {
            if (callbacks_.onShowMainWindow) {
                callbacks_.onShowMainWindow();
            }
            return 0;
        }
    } else if (taskbarCreatedMsg_ != 0 && msg == taskbarCreatedMsg_) {
        // Explorer restarted: re-add tray icon
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hostHwnd_;
        nid.uID = kTrayIconUid;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = trayMsgId_;
        nid.hIcon = iconIdle_;
        wcscpy_s(nid.szTip, L"MortalSC");
        iconAdded_ = (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);
        ApplyIconAndTooltip();
        return 0;
    } else if (wakeMsg_ != 0 && msg == wakeMsg_) {
        if (callbacks_.onShowMainWindow) {
            callbacks_.onShowMainWindow();
        }
        return 0;
    } else if (msg == WM_QUERYENDSESSION) {
        // Allow Windows Restart Manager, logoff, and shutdown to close MortalSC cleanly.
        return TRUE;
    } else if (msg == WM_ENDSESSION) {
        if (wp != 0 && callbacks_.onEndSession) {
            callbacks_.onEndSession();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace mortalsc::ui
