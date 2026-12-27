#include "mortalsc/feature_support.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace mortalsc {

bool IsProcessLoopbackBuildSupported(uint32_t majorVersion, uint32_t buildNumber) noexcept {
    return majorVersion >= 10 && buildNumber >= kProcessLoopbackMinWindowsBuild;
}

namespace {

using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);

void QueryOsVersionRaw(uint32_t& majorVersion, uint32_t& buildNumber) noexcept {
    majorVersion = 0;
    buildNumber = 0;

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll) {
        auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
        if (fn) {
            RTL_OSVERSIONINFOW info{};
            info.dwOSVersionInfoSize = sizeof(info);
            if (fn(&info) == 0) {
                majorVersion = info.dwMajorVersion;
                buildNumber = info.dwBuildNumber;
                return;
            }
        }
    }

    OSVERSIONINFOW fallback{};
    fallback.dwOSVersionInfoSize = sizeof(fallback);
    if (GetVersionExW(&fallback)) {
        majorVersion = fallback.dwMajorVersion;
        buildNumber = fallback.dwBuildNumber;
    }
}

} // namespace

void GetRuntimeOsVersion(uint32_t& majorVersion, uint32_t& buildNumber) noexcept {
    QueryOsVersionRaw(majorVersion, buildNumber);
}

bool IsProcessLoopbackSupported() noexcept {
    uint32_t major = 0;
    uint32_t build = 0;
    GetRuntimeOsVersion(major, build);
    return IsProcessLoopbackBuildSupported(major, build);
}

std::string DescribeProcessLoopbackSupport() {
    uint32_t major = 0;
    uint32_t build = 0;
    GetRuntimeOsVersion(major, build);
    std::string text = "Windows " + std::to_string(major) + " build " + std::to_string(build);
    if (IsProcessLoopbackBuildSupported(major, build)) {
        text += " (per-app audio supported)";
    } else {
        text += " (per-app audio requires Windows 10 build 20348 or Windows 11)";
    }
    return text;
}

} // namespace mortalsc
