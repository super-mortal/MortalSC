#include "mortalsc/environment_check.h"
#include "mortalsc/device_enumerator.h"
#include "mortalsc/feature_support.h"

#include <algorithm>
#include <cctype>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

namespace mortalsc {

namespace {

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

// Reads the "Value" REG_SZ under <root>\<subKey>.
bool ReadConsentStoreValue(HKEY root, const std::wstring& subKey, std::string& out) {
    wchar_t buffer[64] = {};
    DWORD bytes = sizeof(buffer);
    LSTATUS st = RegGetValueW(root, subKey.c_str(), L"Value", RRF_RT_REG_SZ, nullptr, buffer, &bytes);
    if (st != ERROR_SUCCESS) return false;
    std::wstring value(buffer);
    while (!value.empty() && value.back() == L'\0') value.pop_back();
    out = WideToUtf8(value);
    return !out.empty();
}

PrivacyCapabilityState ConsentValueToState(const std::string& value) {
    const std::string lower = ToLowerAscii(value);
    if (lower == "allow") return PrivacyCapabilityState::Allowed;
    if (lower == "deny") return PrivacyCapabilityState::Denied;
    return PrivacyCapabilityState::Unknown;
}

HKEY ResolveRoot(const void* root, HKEY fallback) {
    return root ? static_cast<HKEY>(const_cast<void*>(root)) : fallback;
}

// Everything the ConsentStore says about one capability for this executable.
struct ConsentStoreReadings {
    std::string policyValue; // HKLM <cap>\Value (organization policy)
    std::string userValue;   // HKCU <cap>\Value (global toggle)
    std::string perAppValue; // HKCU <cap>\NonPackaged\<app>\Value (this executable)
    bool policyPresent = false;
    bool userPresent = false;
    bool perAppPresent = false;
};

ConsentStoreReadings ReadCapabilityReadings(const ConsentStoreRoots& roots, const wchar_t* capability,
                                            const std::wstring& appKey) {
    ConsentStoreReadings readings;
    const HKEY policyRoot = ResolveRoot(roots.policyRoot, HKEY_LOCAL_MACHINE);
    const HKEY userRoot = ResolveRoot(roots.userRoot, HKEY_CURRENT_USER);
    readings.policyPresent = ReadConsentStoreValue(policyRoot, roots.policySubKey + L"\\" + capability, readings.policyValue);
    readings.userPresent = ReadConsentStoreValue(userRoot, roots.userSubKey + L"\\" + capability, readings.userValue);
    if (!appKey.empty()) {
        // Windows 10/11 store Win32 (NonPackaged) overrides under the executable
        // path with '\' replaced by '#'; tolerate a raw-path entry too.
        const std::wstring nonPackaged = roots.userSubKey + L"\\" + capability + L"\\NonPackaged\\";
        readings.perAppPresent = ReadConsentStoreValue(userRoot, nonPackaged + appKey, readings.perAppValue);
        if (!readings.perAppPresent) {
            std::wstring raw = appKey;
            for (wchar_t& c : raw) {
                if (c == L'#') c = L'\\';
            }
            readings.perAppPresent = ReadConsentStoreValue(userRoot, nonPackaged + raw, readings.perAppValue);
        }
    }
    return readings;
}

struct EffectiveConsent {
    PrivacyCapabilityState state = PrivacyCapabilityState::Unknown;
    bool perAppOverride = false;
};

EffectiveConsent ResolveCapability(const ConsentStoreReadings& readings) {
    if (readings.policyPresent && ConsentValueToState(readings.policyValue) == PrivacyCapabilityState::Denied) {
        return {PrivacyCapabilityState::Denied, false}; // organization / policy turned the device off
    }
    const PrivacyCapabilityState state = ResolveConsentState(readings.userValue, readings.perAppValue, readings.perAppPresent);
    return {state, readings.perAppPresent && state != PrivacyCapabilityState::Unknown};
}

} // namespace

const char* ToString(PrivacyCapabilityState state) noexcept {
    switch (state) {
        case PrivacyCapabilityState::Allowed: return "allowed";
        case PrivacyCapabilityState::Denied: return "denied";
        case PrivacyCapabilityState::Unknown: return "unknown";
        default: return "unknown";
    }
}

std::wstring NonPackagedAppKeyValue(const std::string& exePathUtf8) {
    if (exePathUtf8.empty()) return {};
    std::wstring key = Utf8ToWide(exePathUtf8);
    if (key.empty()) return {};
    for (wchar_t& c : key) {
        if (c == L'\\') c = L'#';
    }
    return key;
}

PrivacyCapabilityState ResolveConsentState(const std::string& globalValue, const std::string& perAppValue,
                                           bool perAppPresent) {
    // A per-application Allow/Deny entry is what Windows actually enforces for
    // this executable, so it wins over the global toggle.
    if (perAppPresent) {
        const PrivacyCapabilityState override = ConsentValueToState(perAppValue);
        if (override != PrivacyCapabilityState::Unknown) return override;
    }
    return ConsentValueToState(globalValue);
}

PrivacyConsentReport ReadPrivacyConsentStates(const std::string& exePathUtf8, const ConsentStoreRoots& roots) {
    PrivacyConsentReport report;
    const std::wstring appKey = NonPackagedAppKeyValue(exePathUtf8);
    const EffectiveConsent camera = ResolveCapability(ReadCapabilityReadings(roots, L"webcam", appKey));
    const EffectiveConsent microphone = ResolveCapability(ReadCapabilityReadings(roots, L"microphone", appKey));
    report.camera = camera.state;
    report.cameraPerAppOverride = camera.perAppOverride;
    report.microphone = microphone.state;
    report.microphonePerAppOverride = microphone.perAppOverride;
    return report;
}

bool OpenWindowsSettingsUri(const std::wstring& uri) {
    const HINSTANCE result = ShellExecuteW(nullptr, L"open", uri.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > 32;
}

bool OpenWindowsPrivacyCameraSettings() { return OpenWindowsSettingsUri(L"ms-settings:privacy-webcam"); }
bool OpenWindowsPrivacyMicrophoneSettings() { return OpenWindowsSettingsUri(L"ms-settings:privacy-microphone"); }
// OpenWindowsSpeechLanguageSettings() lives in speech_transcriber.cpp.

bool SystemAnimationsEnabled() {
    BOOL enabled = TRUE;
    if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0)) return true;
    return enabled != FALSE;
}

uint32_t WindowsBuildNumber() {
    uint32_t major = 0;
    uint32_t build = 0;
    GetRuntimeOsVersion(major, build);
    return build;
}

std::string WindowsVersionString() {
    uint32_t major = 0;
    uint32_t build = 0;
    GetRuntimeOsVersion(major, build);
    std::string name;
    if (major >= 10 && build >= 22000) name = "Windows 11";
    else if (major == 10) name = "Windows 10";
    else name = "Windows " + std::to_string(major);
    return name + " (" + std::to_string(major) + ".0." + std::to_string(build) + ")";
}

uint64_t DirectoryFreeSpaceBytesUtf8(const std::string& dirUtf8) {
    const std::wstring dir = Utf8ToWide(dirUtf8);
    if (dir.empty()) return 0;
    ULARGE_INTEGER freeForCaller{};
    if (!GetDiskFreeSpaceExW(dir.c_str(), &freeForCaller, nullptr, nullptr)) {
        // Fall back to the deepest existing ancestor (directory may not exist yet).
        std::wstring parent = dir;
        for (int attempt = 0; attempt < 8; ++attempt) {
            const size_t slash = parent.find_last_of(L"\\/");
            if (slash == std::wstring::npos || slash <= 2) break;
            parent = parent.substr(0, slash);
            if (GetDiskFreeSpaceExW(parent.c_str(), &freeForCaller, nullptr, nullptr)) {
                return freeForCaller.QuadPart;
            }
        }
        return 0;
    }
    return freeForCaller.QuadPart;
}

EnvironmentReport CollectEnvironmentReport(const std::string& recordingDirUtf8, const std::string& exePathUtf8) {
    EnvironmentReport report;
    const EncoderCapabilities encoders = QueryEncoderCapabilities(-1);
    report.h264HardwareReady = encoders.h264HardwareAvailable;
    report.hevcHardwareReady = encoders.hevcHardwareAvailable;
    report.hevcD3d11AwareOnAdapter = encoders.hevcD3d11AwareOnAdapter;
    report.gpuName = encoders.adapterName;

    const PrivacyConsentReport privacy = ReadPrivacyConsentStates(exePathUtf8);
    report.camera = privacy.camera;
    report.microphone = privacy.microphone;
    report.cameraPerAppOverride = privacy.cameraPerAppOverride;
    report.microphonePerAppOverride = privacy.microphonePerAppOverride;
    report.perAppAudioCaptureSupported = IsProcessLoopbackSupported();
    report.windowsVersion = WindowsVersionString();
    report.windowsBuild = WindowsBuildNumber();
    report.recordingDirFreeBytes = DirectoryFreeSpaceBytesUtf8(recordingDirUtf8);
    return report;
}

} // namespace mortalsc
