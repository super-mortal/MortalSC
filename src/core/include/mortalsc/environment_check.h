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
    // True when a per-application (NonPackaged) entry exists for this executable:
    // the effective state then comes from that entry, not the global toggle.
    bool cameraPerAppOverride = false;
    bool microphonePerAppOverride = false;
};

// Registry roots for the ConsentStore lookup. Production leaves the defaults
// (HKLM policy + HKCU user ConsentStore); tests point them at a throw-away
// subkey under HKCU\Software\MortalSC\Tests so no real setting is read or
// written.
struct ConsentStoreRoots {
    // Global / policy toggle: <policyRoot>\<policySubKey>\<capability>\Value
    // (HKEY_LOCAL_MACHINE by default; void* so windows.h stays out of this header)
    void* policyRoot = nullptr; // nullptr -> HKEY_LOCAL_MACHINE
    std::wstring policySubKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore";
    // Per-user toggle and per-application overrides:
    //   <userRoot>\<userSubKey>\<capability>\Value
    //   <userRoot>\<userSubKey>\<capability>\NonPackaged\<app key>\Value
    void* userRoot = nullptr; // nullptr -> HKEY_CURRENT_USER
    std::wstring userSubKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore";
};

// Key Windows uses under ConsentStore\<capability>\NonPackaged for a Win32
// executable: the full path with '\' replaced by '#' (e.g.
// "C:#Program Files#MortalSC#MortalSC.exe"). "" when exePathUtf8 is empty.
std::wstring NonPackagedAppKeyValue(const std::string& exePathUtf8);

// Pure: combines the global toggle with the per-application override. A
// present Allow/Deny override always wins; otherwise the global value decides;
// anything else is Unknown.
PrivacyCapabilityState ResolveConsentState(const std::string& globalValue, const std::string& perAppValue, bool perAppPresent);

// Reads HKLM (policy) then HKCU CapabilityAccessManager\ConsentStore values
// for webcam / microphone, then the NonPackaged override for exePathUtf8.
// HKLM "Deny" wins; otherwise the per-app entry decides, then the HKCU global.
PrivacyConsentReport ReadPrivacyConsentStates(const std::string& exePathUtf8 = std::string(),
                                              const ConsentStoreRoots& roots = ConsentStoreRoots{});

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
    // True when the state above comes from a NonPackaged per-application entry
    // for this executable rather than from the global toggle.
    bool cameraPerAppOverride = false;
    bool microphonePerAppOverride = false;
    bool perAppAudioCaptureSupported = false;
    std::string windowsVersion; // e.g. "Windows 11 (10.0.22631)"
    uint32_t windowsBuild = 0;
    uint64_t recordingDirFreeBytes = 0; // 0 = unavailable
};

// Gathers everything for the environment page. Encoder probing initializes
// Media Foundation / DXGI (~tens of ms); call once per page open. Pass the
// executable path (UTF-8) so the NonPackaged per-app privacy override applies.
EnvironmentReport CollectEnvironmentReport(const std::string& recordingDirUtf8,
                                           const std::string& exePathUtf8 = std::string());

std::string WindowsVersionString();
uint32_t WindowsBuildNumber();
// Free bytes available to the current user on the volume holding dirUtf8; 0 on failure.
uint64_t DirectoryFreeSpaceBytesUtf8(const std::string& dirUtf8);

} // namespace mortalsc
