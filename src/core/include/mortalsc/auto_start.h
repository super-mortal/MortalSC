#pragma once

#include "mortalsc/types.h"

#include <string>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.16 per-user autostart (HKCU ...\CurrentVersion\Run, no admin required)
//
// The registry path and value name are injectable so unit tests run against a
// throw-away subkey under HKCU\Software\MortalSC\Tests and never touch the
// real Run key or any user setting.
// ---------------------------------------------------------------------------

struct AutoStartSettings {
    // HKCU-relative path. Production uses the default; tests override.
    std::string runKeyPathUtf8 = "Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    std::string valueName = "MortalSC";
};

enum class AutoStartState {
    NotRegistered,       // value absent
    RegisteredMatching,  // value launches the expected executable with --minimized
    RegisteredStale      // value exists but points elsewhere / lacks --minimized
};

// Canonical command line stored in the Run key: "\"<exe>\" --minimized".
std::string MakeAutoStartCommand(const std::string& exePathUtf8);

// Raw command line stored in the Run key (UTF-8); empty when absent.
// Error code IoError with hresult = LSTATUS on registry failure other than
// "value does not exist" (which is reported as an empty string + Ok).
Result<std::string> ReadAutoStartCommand(const AutoStartSettings& settings);

AutoStartState QueryAutoStartState(const AutoStartSettings& settings, const std::string& exePathUtf8);

// Writes the canonical command (REG_SZ). Idempotent.
ErrorInfo EnableAutoStart(const AutoStartSettings& settings, const std::string& exePathUtf8);

// Deletes the value; succeeds when the value is already absent. Called from
// the app when the user turns the toggle off, and mirrored by the installer's
// uninstall step (installer/MortalSC.iss [Code]) for the production path.
ErrorInfo DisableAutoStart(const AutoStartSettings& settings);

} // namespace mortalsc
