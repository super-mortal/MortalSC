#pragma once

#include <cstdint>
#include <string>

namespace mortalsc {

// Minimum Windows build that exposes WASAPI process loopback activation
// (Windows 10 build 20348 / Windows Server 2022 and all Windows 11 builds).
inline constexpr uint32_t kProcessLoopbackMinWindowsBuild = 20348;

// Pure capability matrix check for per-process WASAPI loopback support.
bool IsProcessLoopbackBuildSupported(uint32_t majorVersion, uint32_t buildNumber) noexcept;

// Queries the real running OS version without relying on manifest shims.
void GetRuntimeOsVersion(uint32_t& majorVersion, uint32_t& buildNumber) noexcept;

// Runtime check against the current machine.
bool IsProcessLoopbackSupported() noexcept;

// Human-readable status text for UI/CLI reporting.
std::string DescribeProcessLoopbackSupport();

} // namespace mortalsc
