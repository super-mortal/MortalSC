#pragma once

#include "mortalsc/camera_post.h"
#include "mortalsc/canvas_background.h"
#include "mortalsc/canvas_layout.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/mockup_frame.h"
#include "mortalsc/scene_preset.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mortalsc {

struct EditTimeline;

// ---------------------------------------------------------------------------
// v0.10 Scene Track: canvas aspect & lossless crop, dynamic backgrounds,
// card layout, neutral vector mockup frames, post-production camera layout,
// camera motion clips, lightweight beauty, and scene presets with cross-cut
// interpolation.
//
// Everything is a value object and every evaluation is a pure function of
// (timeline, output time, canvas size, camera size, optional zoom focus),
// so interactive preview and MP4 export produce identical frames.
// ---------------------------------------------------------------------------

constexpr int64_t kCameraMotionMinDuration100ns = 10'000LL; // 1 ms
constexpr int64_t kCameraMotionMaxDuration100ns = 12LL * 3600LL * 10'000'000LL;
constexpr int64_t kCameraMotionDefaultTransition100ns = 400LL * 10'000LL; // 400 ms

// Identity card layout (zero padding, zero radius, zero border/shadow/blur)
// used as the default for v0.8/v0.9 timelines so existing visuals stay exact.
CardLayoutSettings MakeIdentityCardLayoutSettings() noexcept;
bool IsCardLayoutIdentity(const CardLayoutSettings& card) noexcept;

// Time-ranged camera pose / shape / fullscreen <-> PiP transition clip on the
// output clock (100 ns units). Ripple edits shift/shrink/rescale it alongside
// markers and v0.9 motion clips without frame jumps.
struct CameraMotionClip {
    std::string id;
    int64_t start100ns = 0;
    int64_t duration100ns = 0;
    CameraPostLayout targetLayout{};
    int64_t transitionIn100ns = kCameraMotionDefaultTransition100ns;
    int64_t transitionOut100ns = kCameraMotionDefaultTransition100ns;
    PresetTransitionEasing easing = PresetTransitionEasing::CubicInOut;
    std::string label;

    int64_t End100ns() const noexcept { return start100ns + duration100ns; }
};

struct SceneTrack {
    CanvasLayoutConfig canvas{};
    // Per-clip independent lossless crop overrides keyed by EditClip::id.
    std::map<std::string, NormalizedRect2D> clipCropOverrides;

    bool backgroundEnabled = false;
    CanvasBackgroundConfig background{};
    CardLayoutSettings card = MakeIdentityCardLayoutSettings();

    MockupSettings mockup{};
    bool mockupFollow3dMotion = true;

    bool cameraPostCustomized = false;
    CameraPostLayout cameraPost{};
    CameraBeautySettings beauty{};
    std::vector<CameraMotionClip> cameraMotions; // sorted by start100ns, non-overlapping

    std::string activePresetId;
    // Per-clip scene preset overrides keyed by EditClip::id. Adjacent clips
    // with differing styles smoothly interpolate across their shared cut.
    std::map<std::string, ScenePreset> clipPresets;
    PresetTransitionConfig cutTransition{0.40, PresetTransitionEasing::CubicInOut};

    const CameraMotionClip* FindCameraMotion(const std::string& id) const noexcept;
    void Sort() noexcept;
    NormalizedRect2D EffectiveCropForClip(const std::string& clipId) const noexcept;
};

// True when the scene track is completely neutral (identity canvas, no crop,
// no background/card/mockup, no post-production camera overrides/beauty/motion,
// no per-clip presets). Existing v0.8/v0.9 projects stay byte-identical.
bool IsSceneIdentity(const SceneTrack& scene) noexcept;

// Evaluated per-frame visual state shared by preview and export.
struct EvaluatedSceneFrameState {
    bool active = false;
    NormalizedRect2D cropRect{0.0, 0.0, 1.0, 1.0};

    bool backgroundEnabled = false;
    CanvasBackgroundConfig background{};
    bool hasSecondaryBackground = false;
    CanvasBackgroundConfig secondaryBackground{};
    double secondaryBackgroundWeight = 0.0;

    CardLayoutSettings card = MakeIdentityCardLayoutSettings();
    MockupSettings mockup{};
    bool mockupFollow3dMotion = true;

    bool cameraPostActive = false;
    EvaluatedCameraGeometry cameraGeometry{};
    CameraBeautySettings beauty{};
    CameraSyncOffsetCurve cameraSyncCurve{};
    bool cameraAvoidanceApplied = false;
    double cameraShrinkFactor = 1.0;

    bool inCutTransition = false;
    double cutTransitionWeight = 0.0;
};

// Evaluates the effective v0.10 scene state at `timeline100ns` (output clock).
// Handles per-clip presets + cross-cut interpolation, per-clip crop overrides,
// camera motion clips (fullscreen <-> PiP smooth morphing), and screen-zoom
// camera auto-shrink avoidance when `screenFocus` is provided.
EvaluatedSceneFrameState EvaluateSceneFrame(
    const EditTimeline& timeline,
    int64_t timeline100ns,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    const ScreenFocusRegion* screenFocus = nullptr,
    const CameraPostLayout* legacyCameraFallback = nullptr) noexcept;

// v0.12: where the cropped source picture lands on the canvas before any
// camera-motion warp: crop -> card -> mockup -> shrink-to-fit. One
// definition for the compositor (which draws with it) and the editor (which
// maps visual-layer boxes between source space and monitor space with it).
struct SceneScreenLayout {
    NormalizedRect2D crop{0.0, 0.0, 1.0, 1.0};   // clamped lossless crop
    EvaluatedCardGeometry card{};
    EvaluatedMockupLayout mockup{};
    PixelRect2D contentRectPx{};                 // card content rect after the mockup shrink
    PixelRect2D screenRectPx{};                  // picture rect: the cropped source is drawn here
    PixelRect2D outerRectPx{};                   // card (or mockup outer frame) rect
    double outerRadiusPx = 0.0;
    double screenRadiusPx = 0.0;
};

// Pure layout evaluation for a canvas of (canvasWidth x canvasHeight) with a
// source of (sourceWidth x sourceHeight). With `hasSource == false` (or a
// source smaller than 2 x 2) the picture rect is the full canvas and the
// card / mockup are skipped, exactly like the compositor's black-frame path.
SceneScreenLayout EvaluateSceneScreenLayout(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    bool hasSource,
    const NormalizedRect2D& cropRect,
    const CardLayoutSettings& card,
    const MockupSettings& mockup) noexcept;

// Maps a source-pixel rectangle through a layout's crop into canvas pixels
// (the compositor's MapSourceRectToScreen as a shared pure function).
PixelRect2D MapSourceRectToCanvasPx(
    const SceneScreenLayout& layout,
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    double sx0, double sy0, double sx1, double sy1) noexcept;

// Builds a ScenePreset snapshot representing the current timeline scene state.
ScenePreset BuildScenePresetFromTimeline(
    const EditTimeline& timeline,
    const std::string& presetId,
    const std::string& presetName);

// ---------------------------------------------------------------------------
// Immutable timeline edit operations (undo/redo friendly via EditHistory)
// ---------------------------------------------------------------------------

Result<EditTimeline> SetTimelineCanvasLayout(
    const EditTimeline& timeline,
    const CanvasLayoutConfig& canvas);

Result<EditTimeline> SetTimelineSourceCrop(
    const EditTimeline& timeline,
    const NormalizedRect2D& cropRect);

Result<EditTimeline> SetTimelineClipCrop(
    const EditTimeline& timeline,
    const std::string& clipId,
    const NormalizedRect2D& cropRect);

Result<EditTimeline> ClearTimelineClipCrop(
    const EditTimeline& timeline,
    const std::string& clipId);

Result<EditTimeline> SetTimelineBackground(
    const EditTimeline& timeline,
    const CanvasBackgroundConfig& background,
    bool enabled = true);

Result<EditTimeline> SetTimelineCardLayout(
    const EditTimeline& timeline,
    const CardLayoutSettings& card);

Result<EditTimeline> SetTimelineMockup(
    const EditTimeline& timeline,
    const MockupSettings& mockup,
    bool follow3dMotion = true);

Result<EditTimeline> SetTimelineCameraPost(
    const EditTimeline& timeline,
    const CameraPostLayout& cameraPost,
    bool customized = true);

Result<EditTimeline> SetTimelineCameraBeauty(
    const EditTimeline& timeline,
    const CameraBeautySettings& beauty);

Result<EditTimeline> AddCameraMotionClip(
    const EditTimeline& timeline,
    CameraMotionClip clip);

Result<EditTimeline> RemoveCameraMotionClip(
    const EditTimeline& timeline,
    const std::string& id);

Result<EditTimeline> ApplyScenePresetToTimeline(
    const EditTimeline& timeline,
    const ScenePreset& preset);

Result<EditTimeline> ApplyScenePresetToClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    const ScenePreset& preset);

Result<EditTimeline> ClearClipScenePreset(
    const EditTimeline& timeline,
    const std::string& clipId);

Result<EditTimeline> SetTimelineCutTransition(
    const EditTimeline& timeline,
    const PresetTransitionConfig& transition);

// ---------------------------------------------------------------------------
// Ripple remapping, validation & JSON persistence (used by edit_timeline.cpp)
// ---------------------------------------------------------------------------

void RemapSceneTrackIntervals(
    SceneTrack& scene,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd = nullptr);

void PropagateSceneClipOverridesOnSplit(
    SceneTrack& scene,
    const std::string& originalClipId,
    const std::string& newRightClipId);

void PruneSceneClipOverrides(
    SceneTrack& scene,
    const std::vector<std::string>& validClipIds);

std::vector<ErrorInfo> ValidateSceneTrack(
    const SceneTrack& scene,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& validClipIds,
    const std::vector<std::string>& reservedIds);

Result<SceneTrack> ParseSceneTrackJson(const JsonValue& value);
JsonValue SceneTrackToJson(const SceneTrack& scene);

std::string FormatSceneSummary(const SceneTrack& scene);

} // namespace mortalsc
