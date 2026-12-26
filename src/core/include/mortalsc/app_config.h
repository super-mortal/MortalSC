#pragma once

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

    int32_t countdownSeconds = 3; // 0 or 3
    bool captureCursor = true;

    int32_t floatingBarX = -1; // -1 means auto-position
    int32_t floatingBarY = -1;
    bool minimizeToTrayHintShown = false;
};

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
