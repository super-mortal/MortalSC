#pragma once

#include "mortalsc/cursor_motion.h"
#include "mortalsc/hotkeys.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <string>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.8 timeline editor layout memory
// ---------------------------------------------------------------------------

// Layout / visibility / preview mode / snap state of the 剪辑台 window. All
// values are sanitized on load; MakeDefaultEditorLayout() backs the one-click
// "恢复默认布局" action.
struct EditorLayoutConfig {
    bool mediaBinVisible = true;    // left pane (媒体区)
    bool inspectorVisible = true;   // right pane (属性区)
    bool lowResPreview = true;      // 低分辨率流畅模式 (false = 原画模式)
    bool snapEnabled = true;        // playhead / marker snapping
    bool prerenderCacheEnabled = true; // v0.14: idle pre-render + reuse of cached chunks on export
    int32_t windowX = -1;           // -1 = system default position
    int32_t windowY = -1;
    int32_t windowWidth = 0;        // 0 = default size (DIPs), else clamped [640, 16384]
    int32_t windowHeight = 0;        // 0 = default size, else clamped [480, 16384]
    int32_t mediaBinWidth = 280;    // DIPs, clamped [200, 480]
    int32_t inspectorWidth = 320;   // DIPs, clamped [240, 520]
    int32_t timelineHeight = 280;   // DIPs, clamped [160, 640]
    double zoomPxPerSec = 80.0;     // timeline zoom (DIPs per second), clamped [4, 2000]
    double playheadSec = 0.0;       // last playhead position of the last opened project
    // v0.12 visual layers: lane visibility + last used sticker defaults (remembered preference)
    bool visualLanesPinned = false; // always show the privacy / visual lanes (else: when clips exist)
    int32_t stickerEnterAnimation = 1; // StickerAnimation (1 = fade), clamped [0, 11]
    int32_t stickerExitAnimation = 1;  // StickerAnimation (1 = fade), clamped [0, 11]
    bool stickerHideBelow = false;  // new stickers hide the layers below them
};

EditorLayoutConfig MakeDefaultEditorLayout() noexcept;
EditorLayoutConfig SanitizeEditorLayout(const EditorLayoutConfig& in) noexcept;

// Bounds of AppConfig::assistantTimeoutMs (one assistant round, v0.15).
constexpr uint32_t kAssistantTimeoutMinMs = 5'000;
constexpr uint32_t kAssistantTimeoutMaxMs = 1'800'000;
constexpr uint32_t kAssistantTimeoutDefaultMs = 120'000;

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
    AudioSourceMode audioSource = AudioSourceMode::System; // "system" or "selectedApp"
    uint32_t audioAppPid = 0;                              // target PID for per-app audio
    std::string audioAppPath;                              // persisted target executable path (identity check)
    std::string audioAppImageName;                         // persisted target image file name
    std::string audioAppCreateTime;                        // persisted target creation time (hex FILETIME)
    std::string microphoneDeviceId;
    float microphoneGain = 0.85f;                          // 0.0..4.0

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

    // v0.6 save format & privacy
    // Desktop default save is a .mortalsc multi-track project package.
    bool projectMode = true;
    // "极简模式：仅直出单个 MP4" (overrides projectMode; no project package).
    bool minimalMode = false;
    // Default-off privacy toggle "记录快捷键与打字提示". Records only modifier
    // combos/timestamps, skips password fields, never stores typed text.
    bool recordKeysAndHints = false;

    int32_t floatingBarX = -1; // -1 means auto-position
    int32_t floatingBarY = -1;
    bool minimizeToTrayHintShown = false;

    // Global hotkeys (canonical strings, e.g. "Ctrl+Alt+R"). Empty/invalid falls back to defaults.
    std::string hotkeyStartStop = "Ctrl+Alt+R";
    std::string hotkeyPauseResume = "Ctrl+Alt+P";
    std::string hotkeyAddMarker = "Ctrl+Alt+M";
    std::string hotkeyToggleMainWindow = "Ctrl+Alt+H";

    // Anti-distraction desktop mode (guard restores on all exit paths)
    bool hideDesktopIcons = false;
    bool experimentalAutoHideTaskbar = false;

    // Memo overlay / teleprompter preferences
    float prompterFontSize = 28.0f;   // 16..40
    float prompterOpacity = 0.86f;    // 0.25..1.0
    int32_t prompterVisibleLines = 3; // 1..3
    int32_t prompterScrollSpeed = 45; // 10..180 lines/min
    bool prompterSpeechFollow = false;
    int32_t memoX = -1;               // -1 = auto position
    int32_t memoY = -1;
    int32_t memoWidth = 420;
    int32_t memoHeight = 260;

    // v0.7 default post-production cursor, spring smoothing, click effects & key hints
    CompositorSettings compositorDefaults{};

    // v0.8 timeline editor (剪辑台) layout memory. Every key is optional in
    // config.json (older configs load with defaults).
    EditorLayoutConfig editor{};

    // v0.13 speech recognition preferences & optional user-configured compatible
    // transcription API credentials. API key is encrypted at rest via current-user
    // Windows DPAPI ("speechApiKeyProtected") in %USERPROFILE%\.mortalsc\config.json,
    // never stored in plaintext, and never written to project packages, repositories, or logs.
    std::string speechChannel = "windows"; // "windows" | "api"
    std::string speechLanguage = "zh-CN";
    bool speechApiEnabled = false;
    std::string speechApiEndpoint;
    std::string speechApiKey;
    std::string speechApiModel = "whisper-1";

    // v0.15 editing assistant (智能助手). Disabled by default: while it is off
    // the editor starts no agent process, no bridge pipe and no network request.
    // provider "local" = built-in demo script, "cli" = a user-configured local
    // CLI agent command (it reaches the timeline through mortalsc-mcp.exe and
    // the authenticated bridge), "api" = a user-configured compatible
    // Tool-Calling endpoint (baseUrl/model/key). The key is stored only as
    // DPAPI ciphertext ("assistantApiKeyProtected"), never in plaintext.
    bool assistantEnabled = false;
    std::string assistantProvider = "local";
    std::string assistantCliCommand;
    std::string assistantApiBaseUrl;
    std::string assistantApiModel;
    std::string assistantApiKey;
    uint32_t assistantTimeoutMs = kAssistantTimeoutDefaultMs;

    // v0.16 resident / localization / update settings. Every key is optional;
    // older config files load with these defaults and unknown values fall back.
    std::string language = "system";          // "system" | "zh" | "en" (see localization.h)
    std::string closeBehavior = "tray";       // "tray" (default: minimize to tray) | "exit"
    bool onboardingCompleted = false;         // first-run onboarding shown & finished / skipped
    std::string updateChannel = "stable";     // "stable" | "dev" (see update_check.h)
    bool updateCheckEnabled = false;          // automatic check at startup; default OFF (manual only)
    std::string updateManifestUrl;            // empty = DefaultUpdateManifestUrl(channel); https only
    std::string updateLastCheckedUtc;         // ISO-8601 timestamp of the last check (informational)
};

// Validates the assistant's compatible Tool-Calling endpoint with the same
// security rules as the v0.13 speech API (ValidateSpeechApiConfig): https://
// only (plain http:// solely for the exact loopback hosts localhost /
// 127.0.0.1 / ::1 / [::1]), no userinfo, no whitespace or control characters
// in the URL or the key, a non-empty model name. Returns InvalidArgument
// with an actionable (Chinese) message on the first violation.
ErrorInfo ValidateAssistantApiConfig(const std::string& baseUrl, const std::string& model, const std::string& apiKey);

// Encrypts / decrypts a local secret using current-user Windows DPAPI (CryptProtectData).
// Encoded format: "dpapi:<base64>". Returns empty string on empty input or failure.
std::string ProtectLocalSecretDpapi(const std::string& plaintext);
bool UnprotectLocalSecretDpapi(const std::string& protectedBlob, std::string& outPlaintext);


// Resolves persisted hotkey strings into validated bindings, falling back to defaults per action.
HotkeySettings ResolveHotkeySettings(const AppConfig& config);

// Outcome of comparing a freshly queried process identity against the
// identity persisted with a selected-app PID.
enum class AudioAppIdentityMatch {
    LegacyUnverified, // config has no recorded identity; PID liveness is all we can check
    Verified,         // recorded identity matches the running process
    Mismatch          // PID was reused or the recorded executable no longer matches
};

// Extracts the file name portion of a Windows or POSIX path (UTF-8).
std::string AudioAppImageNameFromPath(const std::string& pathUtf8);

// Pure identity comparison. Any non-empty recorded field must match the
// current value (case-insensitive for paths/names); empty recorded fields are
// ignored so older config files remain usable. A non-empty recorded creation
// time requires an exact match.
AudioAppIdentityMatch CompareAudioAppIdentity(
    const std::string& expectedPath,
    const std::string& expectedImageName,
    const std::string& expectedCreateTime,
    const std::string& currentPath,
    const std::string& currentImageName,
    const std::string& currentCreateTime);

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
// When autoMigrateLegacySecrets is true, any legacy plaintext speechApiKey is re-saved
// immediately via Windows DPAPI; pass false for read-only / --dry-run paths.
Result<AppConfig> LoadAppConfig(
    const std::string& configFilePathUtf8 = {},
    bool autoMigrateLegacySecrets = true);

// Persists AppConfig atomically to configFilePathUtf8 (defaults to ~/.mortalsc/config.json if empty).
// Automatically creates parent directories if needed.
ErrorInfo SaveAppConfig(const AppConfig& config, const std::string& configFilePathUtf8 = {});

// Fields only the timeline editor writes (v0.13 speech settings, v0.15 editing
// assistant settings). The editor saves them with a load-modify-save cycle on
// the shared config.json; the main window caches AppConfig and persists it as
// a whole, so it must merge these fields from disk first or its next save
// would roll the editor's change back.
void MergeEditorOwnedAppConfigFields(AppConfig& target, const AppConfig& disk) noexcept;

} // namespace mortalsc
