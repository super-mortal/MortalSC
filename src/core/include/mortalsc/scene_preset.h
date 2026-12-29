#pragma once

#include "mortalsc/camera_post.h"
#include "mortalsc/canvas_background.h"
#include "mortalsc/canvas_layout.h"
#include "mortalsc/cursor_motion.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/mockup_frame.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.10 Personal Scene Presets, Isolated Storage & Cross-Cut Interpolation
// ---------------------------------------------------------------------------

constexpr int32_t kScenePresetSchemaVersion = 1;

enum class PresetTransitionEasing {
    Linear = 0,
    SmoothStep = 1,
    CubicInOut = 2,
    QuinticInOut = 3
};

struct PresetTransitionConfig {
    double durationSec = 0.40; // 0.0 .. 5.0
    PresetTransitionEasing easing = PresetTransitionEasing::CubicInOut;
};

struct ScenePreset {
    int32_t schemaVersion = kScenePresetSchemaVersion;
    std::string id = "default";
    std::string name = "Default Scene";
    bool isDefaultForNewRecordings = false;
    std::string createdAtUtc;
    std::string updatedAtUtc;

    CanvasLayoutConfig canvas{};
    CanvasBackgroundConfig background{};
    CardLayoutSettings card{};
    MockupSettings mockup{};
    CameraPostLayout camera{};
    CameraBeautySettings beauty{};

    // Optional v0.7 cursor/click/key-hint compositor style.
    bool hasCursorStyle = false;
    CompositorSettings cursorStyle{};

    // Optional forward-compatible JSON object for tracks/extensions managed by other
    // modules (e.g., audio mix, opening sequence, motion defaults) without hard coupling.
    JsonValue extensions = JsonValue::MakeObject();
};

struct InterpolatedSceneStyle {
    double weight = 0.0;              // Eased [0.0, 1.0]
    double fromDiscreteWeight = 1.0;  // 1.0 - weight (for discrete cross-fades)
    double toDiscreteWeight = 0.0;    // weight
    std::string fromPresetId;
    std::string toPresetId;

    NormalizedRect2D cropRect{0.0, 0.0, 1.0, 1.0};
    CardLayoutSettings card{};
    CanvasBackgroundConfig background{};
    MockupSettings mockup{};
    EvaluatedCameraGeometry cameraGeometry{};
    CameraBeautySettings beauty{};
};

// Enum string conversions & strict parsers.
const char* ToString(PresetTransitionEasing easing) noexcept;
bool ParsePresetTransitionEasing(const std::string& text, PresetTransitionEasing& out) noexcept;

// Validation helpers.
ErrorInfo ValidateScenePresetId(const std::string& id);
ErrorInfo ValidateScenePreset(const ScenePreset& preset);

// Strict JSON serialization & backward-compatible parsing.
JsonValue ScenePresetToJson(const ScenePreset& preset);
Result<std::string> SerializeScenePreset(const ScenePreset& preset, int indent = 2);
Result<ScenePreset> ParseScenePreset(const std::string& jsonText);

// Isolated storage path resolution (honors explicit override, otherwise MORTALSC_PROFILE_ROOT / user profile).
std::string GetScenePresetsDirUtf8(const std::string& profileRootOverrideUtf8 = {});
Result<std::string> BuildScenePresetFilePathUtf8(
    const std::string& presetId,
    const std::string& presetsDirUtf8);

// Atomic file-based preset persistence inside an explicit presets directory.
ErrorInfo SaveScenePresetToDirectory(
    const ScenePreset& preset,
    const std::string& presetsDirUtf8);

Result<ScenePreset> LoadScenePresetFromFile(const std::string& filePathUtf8);

Result<std::vector<ScenePreset>> ListScenePresetsInDirectory(
    const std::string& presetsDirUtf8,
    std::vector<std::string>* outSkippedInvalidFiles = nullptr);

ErrorInfo DeleteScenePresetInDirectory(
    const std::string& presetId,
    const std::string& presetsDirUtf8);

// Pure cross-cut style transition weight & smooth preset interpolation.
double ApplyTransitionEasing(double t, PresetTransitionEasing easing) noexcept;

double EvaluateCutTransitionWeight(
    double timeSec,
    double cutTimeSec,
    const PresetTransitionConfig& transition) noexcept;

InterpolatedSceneStyle InterpolateScenePresets(
    const ScenePreset& fromPreset,
    const ScenePreset& toPreset,
    double rawWeight,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    PresetTransitionEasing easing = PresetTransitionEasing::CubicInOut) noexcept;

} // namespace mortalsc
