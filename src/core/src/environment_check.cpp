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

// Reads the "Value" REG_SZ of HKCU\Software\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore\<capability>.
bool ReadConsentStoreValue(HKEY root, const wchar_t* capability, std::string& out) {
    std::wstring path = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\";
    path += capability;
    wchar_t buffer[32] = {};
    DWORD bytes = sizeof(buffer);
    LSTATUS st = RegGetValueW(root, path.c_str(), L"Value", RRF_RT_REG_SZ, nullptr, buffer, &bytes);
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

PrivacyCapabilityState ReadCapabilityState(const wchar_t* capability) {
    std::string policyValue;
    if (ReadConsentStoreValue(HKEY_LOCAL_MACHINE, capability, policyValue)
        && ConsentValueToState(policyValue) == PrivacyCapabilityState::Denied) {
        return PrivacyCapabilityState::Denied; // organization / policy turned the device off
    }
    std::string userValue;
    if (ReadConsentStoreValue(HKEY_CURRENT_USER, capability, userValue)) {
        const PrivacyCapabilityState state = ConsentValueToState(userValue);
        if (state != PrivacyCapabilityState::Unknown) return state;
    }
    return PrivacyCapabilityState::Unknown;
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

PrivacyConsentReport ReadPrivacyConsentStates() {
    PrivacyConsentReport report;
    report.camera = ReadCapabilityState(L"webcam");
    report.microphone = ReadCapabilityState(L"microphone");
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

EnvironmentReport CollectEnvironmentReport(const std::string& recordingDirUtf8) {
    EnvironmentReport report;
    const EncoderCapabilities encoders = QueryEncoderCapabilities(-1);
    report.h264HardwareReady = encoders.h264HardwareAvailable;
    report.hevcHardwareReady = encoders.hevcHardwareAvailable;
    report.hevcD3d11AwareOnAdapter = encoders.hevcD3d11AwareOnAdapter;
    report.gpuName = encoders.adapterName;

    const PrivacyConsentReport privacy = ReadPrivacyConsentStates();
    report.camera = privacy.camera;
    report.microphone = privacy.microphone;
    report.perAppAudioCaptureSupported = IsProcessLoopbackSupported();
    report.windowsVersion = WindowsVersionString();
    report.windowsBuild = WindowsBuildNumber();
    report.recordingDirFreeBytes = DirectoryFreeSpaceBytesUtf8(recordingDirUtf8);
    return report;
}

} // namespace mortalsc
