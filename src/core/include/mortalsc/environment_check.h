#pragma once

#include "mortalsc/types.h"

#include <cstdint>
#include <string>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.16 environment & privacy self-check (read-only, local only)
//
// Reads Windows capability-consent registry values, encoder readiness and
// system facts for the "环境与隐私状态" settings page and the first-run
// onboarding. Nothing here writes settings or touches the network; every
// deep link opens the user's own Windows Settings app via ms-settings: URIs.
// ---------------------------------------------------------------------------

enum class PrivacyCapabilityState {
    Allowed,
    Denied,
    Unknown // value missing / unreadable (older Windows, managed device)
};
const char* ToString(PrivacyCapabilityState state) noexcept;

struct PrivacyConsentReport {
    PrivacyCapabilityState camera = PrivacyCapabilityState::Unknown;
    PrivacyCapabilityState microphone = PrivacyCapabilityState::Unknown;
};

// Reads HKLM (policy) then HKCU CapabilityAccessManager\ConsentStore values
// for webcam / microphone. HKLM "Deny" wins; otherwise HKCU decides.
PrivacyConsentReport ReadPrivacyConsentStates();

// Open the Windows Settings app at the relevant page. Return true when the
// shell accepted the URI.
bool OpenWindowsSettingsUri(const std::wstring& uri);
bool OpenWindowsPrivacyCameraSettings();
bool OpenWindowsPrivacyMicrophoneSettings();
bool OpenWindowsSpeechLanguageSettings();

// Reduce-motion: false when the user disabled window animations
// (SPI_GETCLIENTAREAANIMATION). Onboarding skips its entrance animation then.
bool SystemAnimationsEnabled();

struct EnvironmentReport {
    bool h264HardwareReady = false;
    bool hevcHardwareReady = false;
    bool hevcD3d11AwareOnAdapter = false;
    std::string gpuName;
    PrivacyCapabilityState camera = PrivacyCapabilityState::Unknown;
    PrivacyCapabilityState microphone = PrivacyCapabilityState::Unknown;
    bool perAppAudioCaptureSupported = false;
    std::string windowsVersion; // e.g. "Windows 11 (10.0.22631)"
    uint32_t windowsBuild = 0;
    uint64_t recordingDirFreeBytes = 0; // 0 = unavailable
};

// Gathers everything for the environment page. Encoder probing initializes
// Media Foundation / DXGI (~tens of ms); call once per page open.
EnvironmentReport CollectEnvironmentReport(const std::string& recordingDirUtf8);

std::string WindowsVersionString();
uint32_t WindowsBuildNumber();
// Free bytes available to the current user on the volume holding dirUtf8; 0 on failure.
uint64_t DirectoryFreeSpaceBytesUtf8(const std::string& dirUtf8);

} // namespace mortalsc
