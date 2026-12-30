#pragma once

#include <string_view>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.16 close behaviour policy (pure, unit-tested)
//
// Main window close button (×):
//   * "tray" (default): hide to the system tray; a running recording keeps
//     running in the tray (the floating bar and tray menu stay available).
//   * "exit": the window really closes, but a running recording or export is
//     never interrupted silently -- the caller must confirm first.
// Explicit exit requests (tray menu "退出", update installer relaunch) always
// confirm while a recording or export is running, regardless of the policy.
// ---------------------------------------------------------------------------

enum class CloseAction {
    HideToTray,            // cancel the close, hide the window, keep running
    AllowExit,             // nothing running: perform the real shutdown
    ConfirmStopRecording,  // ask "stop recording and exit?"
    ConfirmCancelExport    // ask "cancel export and exit?"
};

inline CloseAction DecideCloseAction(bool recordingActive, bool exportBusy, std::string_view closeBehavior) noexcept
{
    if (closeBehavior != "exit")
    {
        return CloseAction::HideToTray;
    }
    if (recordingActive) return CloseAction::ConfirmStopRecording;
    if (exportBusy) return CloseAction::ConfirmCancelExport;
    return CloseAction::AllowExit;
}

inline CloseAction DecideExitRequestAction(bool recordingActive, bool exportBusy) noexcept
{
    if (recordingActive) return CloseAction::ConfirmStopRecording;
    if (exportBusy) return CloseAction::ConfirmCancelExport;
    return CloseAction::AllowExit;
}

inline const char* ToString(CloseAction action) noexcept
{
    switch (action)
    {
        case CloseAction::HideToTray: return "hide-to-tray";
        case CloseAction::AllowExit: return "allow-exit";
        case CloseAction::ConfirmStopRecording: return "confirm-stop-recording";
        case CloseAction::ConfirmCancelExport: return "confirm-cancel-export";
    }
    return "unknown";
}

} // namespace mortalsc
