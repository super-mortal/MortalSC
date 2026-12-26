#pragma once

#include "mortalsc/types.h"

#include <string>
#include <vector>

namespace mortalsc {

// Enumerates physical displays with physical pixel bounds, DPI, and owning DXGI adapter index.
std::vector<DisplayInfo> EnumerateDisplays();

// Enumerates visible capturable top-level windows.
std::vector<WindowInfo> EnumerateWindows();

// Enumerates active WASAPI audio endpoints for the specified role (render loopback or capture mic).
std::vector<AudioDeviceInfo> EnumerateAudioDevices(AudioDeviceRole role);

// Enumerates available video capture camera devices via Windows Media Foundation.
std::vector<CameraDeviceInfo> EnumerateCameras();

// Queries Media Foundation hardware video encoder availability.
// If adapterIndex < 0, inspects adapter 0 (or primary display's owning adapter).
EncoderCapabilities QueryEncoderCapabilities(int32_t adapterIndex = -1);

// Finds the DXGI adapter index owning the given HMONITOR handle (cast to uint64_t).
// Returns 0 if no specific adapter claims the output.
int32_t FindDxgiAdapterForMonitor(uint64_t monitorHandle, std::string* outAdapterName = nullptr);

// Finds a display by index (<0 = primary) or optional device name override.
Result<DisplayInfo> ResolveTargetDisplay(int32_t displayIndex, const std::string& displayName = {});

// Finds the display containing the center of a virtual desktop region rectangle.
Result<DisplayInfo> ResolveDisplayForRegion(const RegionRect& virtualRegion);

// Resolves a target window by HWND or case-insensitive UTF-8 title substring.
Result<WindowInfo> ResolveTargetWindow(uint64_t hwnd, const std::string& titleQuery);

} // namespace mortalsc
