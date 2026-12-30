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

// ---------------------------------------------------------------------------
// v0.16 update installer gate (pure, unit-tested)
//
// The installer process must never exist before the exit confirmation has
// completed: a running recording has to be stopped (and saved) and a running
// export cancelled or finished first. Otherwise "keep recording" would leave
// an installer running that may prompt to close -- or kill -- the recorder.
// The staged installer is discarded whenever the user declines or nothing
// verified is staged.
// ---------------------------------------------------------------------------

enum class InstallGateDecision {
    LaunchAndExit,          // nothing running and a verified installer is staged
    ConfirmRecordingFirst,  // ask "stop recording and install?"
    ConfirmExportFirst,     // ask "cancel export and install?"
    AbortNoInstaller,       // no verified staged installer: nothing to launch
};

inline InstallGateDecision DecideInstallGate(bool recordingActive, bool exportBusy,
                                             bool verifiedInstallerStaged) noexcept
{
    if (!verifiedInstallerStaged) return InstallGateDecision::AbortNoInstaller;
    if (recordingActive) return InstallGateDecision::ConfirmRecordingFirst;
    if (exportBusy) return InstallGateDecision::ConfirmExportFirst;
    return InstallGateDecision::LaunchAndExit;
}

enum class InstallGateAnswer { Confirmed, Cancelled };
enum class InstallGateOutcome { LaunchInstaller, Abort };

// A confirmed answer on a launch decision launches; every other combination
// aborts, and the caller must then discard the staged installer.
inline InstallGateOutcome ApplyInstallGateAnswer(InstallGateDecision decision, InstallGateAnswer answer) noexcept
{
    if (answer != InstallGateAnswer::Confirmed) return InstallGateOutcome::Abort;
    switch (decision)
    {
        case InstallGateDecision::LaunchAndExit:
        case InstallGateDecision::ConfirmRecordingFirst:
        case InstallGateDecision::ConfirmExportFirst:
            return InstallGateOutcome::LaunchInstaller;
        case InstallGateDecision::AbortNoInstaller:
            break;
    }
    return InstallGateOutcome::Abort;
}

// Sequencing invariant, evaluated immediately before ShellExecute: the states
// passed here are those observed AFTER the confirmation workflow completed, so
// the installer only ever launches from an Idle, export-free process.
inline bool ShouldLaunchInstaller(bool recordingActiveAfterConfirm, bool exportBusyAfterConfirm,
                                  bool verifiedInstallerStaged) noexcept
{
    return verifiedInstallerStaged && !recordingActiveAfterConfirm && !exportBusyAfterConfirm;
}

inline const char* ToString(InstallGateDecision decision) noexcept
{
    switch (decision)
    {
        case InstallGateDecision::LaunchAndExit: return "launch-and-exit";
        case InstallGateDecision::ConfirmRecordingFirst: return "confirm-recording-first";
        case InstallGateDecision::ConfirmExportFirst: return "confirm-export-first";
        case InstallGateDecision::AbortNoInstaller: return "abort-no-installer";
    }
    return "unknown";
}

inline const char* ToString(InstallGateOutcome outcome) noexcept
{
    switch (outcome)
    {
        case InstallGateOutcome::LaunchInstaller: return "launch-installer";
        case InstallGateOutcome::Abort: return "abort";
    }
    return "unknown";
}

} // namespace mortalsc
