#pragma once

#include "mortalsc/hotkeys.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <string>

namespace mortalsc {

struct AppConfig {
    std::string recordingDir;
    std::string exportDir;
    std::string theme = "dark"; // "dark", "light", "system"

    uint32_t fps = 60;
    QualityPreset quality = QualityPreset::High;
    VideoCodec codec = VideoCodec::H264;
    ResolutionPreset resolutionPreset = ResolutionPreset::Original;

    bool enableSystemAudio = true;
    bool enableMicrophone = false;
    std::string microphoneDeviceId;

    bool enableCamera = false;
    std::string cameraDeviceId;
    CameraPosition cameraPosition = CameraPosition::BottomRight;
    CameraSizePreset cameraSize = CameraSizePreset::Medium;
    bool cameraMirror = true;
    CameraResolutionTier cameraTier = CameraResolutionTier::P1080;
    bool compactHevc = false; // HEVC-only space-saving bitrate

    // Camera live preview floating window
    CameraPreviewShape cameraPreviewShape = CameraPreviewShape::RoundedSquare;
    bool cameraPreviewVisible = true;
    bool cameraPreviewShowWhileRecording = true;
    int32_t cameraPreviewX = -1; // -1 means auto-position
    int32_t cameraPreviewY = -1;

    int32_t countdownSeconds = 3; // 0 or 3
    bool captureCursor = true;

    int32_t floatingBarX = -1; // -1 means auto-position
    int32_t floatingBarY = -1;
    bool minimizeToTrayHintShown = false;

    // Global hotkeys (canonical strings, e.g. "Ctrl+Alt+R"). Empty/invalid falls back to defaults.
    std::string hotkeyStartStop = "Ctrl+Alt+R";
    std::string hotkeyPauseResume = "Ctrl+Alt+P";
    std::string hotkeyAddMarker = "Ctrl+Alt+M";
    std::string hotkeyToggleMainWindow = "Ctrl+Alt+H";
};

// Resolves persisted hotkey strings into validated bindings, falling back to defaults per action.
HotkeySettings ResolveHotkeySettings(const AppConfig& config);

// Writes canonical hotkey strings back into AppConfig.
void ApplyHotkeySettingsToAppConfig(AppConfig& config, const HotkeySettings& settings);

// Returns an AppConfig populated with standard defaults (including Known Folder Videos\MortalSC).
AppConfig MakeDefaultAppConfig();

// Serializes AppConfig into formatted UTF-8 JSON.
std::string SerializeAppConfigToJson(const AppConfig& config);

// Parses UTF-8 JSON into AppConfig, filling missing or invalid fields with defaults.
AppConfig ParseAppConfigFromJson(const std::string& jsonText, const AppConfig& defaults = MakeDefaultAppConfig());

// Loads AppConfig from configFilePathUtf8 (defaults to ~/.mortalsc/config.json if empty).
// Never fails catastrophically: if file does not exist or is corrupted, returns defaults.
Result<AppConfig> LoadAppConfig(const std::string& configFilePathUtf8 = {});

// Persists AppConfig atomically to configFilePathUtf8 (defaults to ~/.mortalsc/config.json if empty).
// Automatically creates parent directories if needed.
ErrorInfo SaveAppConfig(const AppConfig& config, const std::string& configFilePathUtf8 = {});

} // namespace mortalsc
