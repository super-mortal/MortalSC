#pragma once

#include "mortalsc/config.h"
#include "mortalsc/cursor_motion.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace mortalsc {

struct EditTimeline;

// ---------------------------------------------------------------------------
// v0.9 camera motion model: click-follow Auto-Zoom, 3D perspective motion
// track and the global opening sequence.
//
// Everything here is a value object and every evaluation is a pure function of
// (timeline, output time, context), so the editor preview and the MP4 export
// share one mathematical evaluator. All positions live on the *output* clock
// (100 ns units), so ripple edits shift motion clips exactly like markers.
//
// Composition order inside one frame (deterministic, see MotionViewState):
//   1. letterboxed screen picture (1x) with source-aligned overlays drawn in
//      canvas space (cursor, click effects)
//   2. opening pose of the screen quad (gather / slide / light 3D)
//   3. 3D motion clip (pitch / yaw / roll / perspective / zoom / offset)
//      with overscan so the canvas is always covered
//   4. Auto-Zoom viewport (edge-safe focus, never shows a black border)
//   5. mouse-follow micro-parallax added to pitch / yaw
//   6. vignette, multi-subframe motion blur and shallow depth of field
//   7. camera picture-in-picture (canvas aligned, GPU path) and first-frame
//      poster decal of the opening
//   8. key-hint capsules (canvas aligned)
// ---------------------------------------------------------------------------

constexpr double kMotionMinZoom = 1.0;
constexpr double kMotionMaxZoom = 6.0;
constexpr double kMotionMin3dZoom = 0.5;
constexpr double kMotionMax3dZoom = 4.0;
constexpr double kMotionMaxAngleDeg = 45.0;
constexpr double kMotionMaxOffset = 1.0;
constexpr int kMotionMaxKeyframes = 16;
constexpr int kMotionMaxMotionBlurSubframes = 8;
constexpr int kMotionMinMotionBlurSubframes = 2;
constexpr double kMotionMaxParallaxDeg = 15.0;
constexpr double kMotionMaxEdgeSafeInset = 0.25;
constexpr int64_t kMotionMinClipDuration100ns = 10'000LL;                 // 1 ms
constexpr int64_t kMotionMaxClipDuration100ns = 12LL * 3600LL * 10'000'000LL;
constexpr int64_t kMotionMaxOpeningDuration100ns = 10LL * 10'000'000LL;   // 10 s
// Gap between two zoom / 3D clips up to which the camera reframes directly
// from the previous clip to the next one instead of returning to 1x.
constexpr int64_t kMotionSeamlessRefocusGap100ns = 1LL * 10'000'000LL + 500LL * 10'000LL; // 1.5 s
constexpr int64_t kMotionDefaultTransitionIn100ns = 600LL * 10'000LL;    // 600 ms
constexpr int64_t kMotionDefaultTransitionOut100ns = 500LL * 10'000LL;   // 500 ms

enum class MotionEasing {
    Linear = 0,
    Quad = 1,     // smooth in / out
    Cubic = 2,    // smooth in / out
    Quint = 3,    // smooth in / out
    Spring = 4,   // closed-form damped oscillator step response (stable convergence)
    Bezier = 5    // custom cubic Bezier (CSS cubic-bezier semantics)
};
const char* ToString(MotionEasing easing) noexcept;
// Text parsers accept the ToString() spelling case-insensitively, ignore
// surrounding whitespace and tolerate the usual aliases (e.g. "push" for
// slowpush, "auto-zoom" for zoom, "3d" for light3d).
bool ParseMotionEasing(const std::string& text, MotionEasing& out) noexcept;

enum class ZoomHoldMode { Hold = 0, SlowPush = 1 };
const char* ToString(ZoomHoldMode mode) noexcept;
bool ParseZoomHoldMode(const std::string& text, ZoomHoldMode& out) noexcept;

enum class OpeningPreset { None = 0, Gather = 1, Slide = 2, Light3d = 3 };
const char* ToString(OpeningPreset preset) noexcept;
bool ParseOpeningPreset(const std::string& text, OpeningPreset& out) noexcept;

// Per-clip easing parameters. Only the fields of the selected easing matter;
// every field is still validated so a later easing change can never produce
// an out-of-range state.
struct MotionEasingParams {
    double springDampingRatio = 0.75;                                   // [0.5, 2.0]
    double bezierX1 = 0.25, bezierY1 = 0.10, bezierX2 = 0.25, bezierY2 = 1.0; // x in [0,1], y in [-1,2]
};

// Normalized transition progress t in [0, 1] -> eased progress. Clamps outside
// [0, 1] (t <= 0 -> 0, t >= 1 -> exactly 1). Spring: 1 - e^(-z w t)(cos(w_d t)
// + z/s sin(w_d t)) with w chosen so the response is within 1 % of 1 at t = 1
// and normalised so the end value is exactly 1 (no residual snap). Bezier:
// solves x(u) = t for u and returns y(u).
double EvaluateMotionEasing(MotionEasing easing, double t, const MotionEasingParams& params) noexcept;

// ---------------------------------------------------------------------------
// Clips
// ---------------------------------------------------------------------------

struct ZoomClip {
    std::string id;                      // unique, non-empty
    int64_t start100ns = 0;              // output clock
    int64_t duration100ns = 0;
    double zoom = 2.0;                   // [kMotionMinZoom, kMotionMaxZoom]
    // Focus anchor in source-normalized coordinates of the primary screen
    // picture: (0, 0) top-left, (1, 1) bottom-right of the letterboxed source.
    double focusX = 0.5;
    double focusY = 0.5;
    MotionEasing easing = MotionEasing::Spring;
    MotionEasingParams easingParams{};
    ZoomHoldMode holdMode = ZoomHoldMode::Hold;
    double pushZoom = 1.12;              // SlowPush: zoom multiplier reached at the core end [1, 1.5]
    int64_t transitionIn100ns = kMotionDefaultTransitionIn100ns;   // 0 = cut in
    int64_t transitionOut100ns = kMotionDefaultTransitionOut100ns; // 0 = cut out
    bool automatic = false;              // generated by GenerateAutoZoomClips
    std::string label;

    int64_t End100ns() const noexcept { return start100ns + duration100ns; }
};

struct Motion3dValues {
    double pitchDeg = 0.0;      // positive: top edge tilts away
    double yawDeg = 0.0;        // positive: right edge tilts away
    double rollDeg = 0.0;       // positive: clockwise
    double perspective = 0.0;   // [0, 1] perspective strength (0 = orthographic)
    double zoom = 1.0;          // [kMotionMin3dZoom, kMotionMax3dZoom], multiplies the Auto-Zoom
    double offsetX = 0.0;       // [-1, 1] fraction of the viewport size
    double offsetY = 0.0;
};

struct Motion3dKeyframe {
    int64_t time100ns = 0;      // relative to the clip start; strictly increasing; first == 0
    Motion3dValues values{};
    MotionEasing easing = MotionEasing::Cubic;  // towards the next keyframe
    MotionEasingParams easingParams{};
};

struct Motion3dClip {
    std::string id;
    int64_t start100ns = 0;
    int64_t duration100ns = 0;
    std::vector<Motion3dKeyframe> keyframes;  // 1 .. kMotionMaxKeyframes
    int64_t transitionIn100ns = 0;   // blend from the incoming state (0 = start at the first keyframe)
    int64_t transitionOut100ns = 0;  // blend towards the outgoing state
    std::string label;

    int64_t End100ns() const noexcept { return start100ns + duration100ns; }
};

struct MotionParallaxSettings {
    bool enabled = false;
    double strengthDeg = 6.0;          // [0, kMotionMaxParallaxDeg], maximum tilt at the picture corners
};

struct MotionVignetteSettings {
    bool enabled = false;
    double strength = 0.35;            // [0, 1]
};

struct MotionBlurSettings {
    bool enabled = false;
    int subframes = 4;                 // [kMotionMinMotionBlurSubframes, kMotionMaxMotionBlurSubframes]
    double shutter = 0.5;              // (0, 1]: fraction of the frame interval covered
};

struct MotionDofSettings {
    bool enabled = false;
    double strength = 0.5;             // (0, 1]: tilt-shift style shallow depth of field around the viewport centre
};

struct OpeningSettings {
    OpeningPreset preset = OpeningPreset::None;
    int64_t duration100ns = 0;         // 0 = no opening
    int64_t stagger100ns = 0;          // camera delay after the screen
    bool animateScreen = true;
    bool animateCamera = true;
    bool showPoster = false;           // first-frame poster decal
};

struct MotionTrack {
    std::vector<ZoomClip> zooms;           // sorted by start, non-overlapping
    std::vector<Motion3dClip> clips3d;     // sorted by start, non-overlapping
    MotionParallaxSettings parallax;
    MotionVignetteSettings vignette;
    MotionBlurSettings motionBlur;
    MotionDofSettings dof;
    // Edge-safe focus inset as a fraction of min(source width, source height)
    // in [0, kMotionMaxEdgeSafeInset]; 0 disables it.
    double edgeSafeInset = 0.02;
    OpeningSettings opening;

    const ZoomClip* FindZoom(const std::string& id) const noexcept;
    const Motion3dClip* FindClip3d(const std::string& id) const noexcept;
    void Sort() noexcept;
};

// True when the track cannot change a single pixel (no clips, no opening, no
// effects). The v0.8 pipeline stays byte-identical in that case.
bool IsMotionIdentity(const MotionTrack& track) noexcept;

// ---------------------------------------------------------------------------
// Evaluation (pure, shared by preview and export)
// ---------------------------------------------------------------------------

// One warped sample of the screen quad.
struct MotionViewState {
    double zoom = 1.0;                  // total zoom >= 1
    double centerX = 0.5;               // viewport centre, source-normalized
    double centerY = 0.5;
    double pitchDeg = 0.0;
    double yawDeg = 0.0;
    double rollDeg = 0.0;
    double perspective = 0.0;
    double vignette = 0.0;              // 0 = off
    double dof = 0.0;                   // 0 = off
    // Opening pose of the screen quad (identity: alpha 1, scale 1, rest 0).
    double screenAlpha = 1.0;
    double screenScale = 1.0;
    double screenOffsetX = 0.0;         // fraction of the canvas width
    double screenOffsetY = 0.0;         // fraction of the canvas height
    double screenYawDeg = 0.0;
    double screenPitchDeg = 0.0;
    double screenRollDeg = 0.0;
    double screenPerspective = 0.0;

    bool IsIdentity() const noexcept;
    bool NearlyEquals(const MotionViewState& other) const noexcept;
};

// Opening state of a canvas-aligned element (camera PiP / poster decal).
struct OpeningElementState {
    bool enabled = false;     // false: element is static (identity)
    double scale = 1.0;
    double offsetX = 0.0;     // fraction of the canvas width
    double offsetY = 0.0;     // fraction of the canvas height
    double alpha = 1.0;
};

struct PosterElementState : OpeningElementState {
    double yawDeg = 0.0;
    double pitchDeg = 0.0;
    double perspective = 0.0;
};

// Opening sequence state at one output position (identity when inactive).
struct OpeningState {
    bool active = false;
    double screenAlpha = 1.0;
    double screenScale = 1.0;
    double screenOffsetX = 0.0;    // fraction of the canvas width
    double screenOffsetY = 0.0;    // fraction of the canvas height
    double screenYawDeg = 0.0;
    double screenPitchDeg = 0.0;
    double screenRollDeg = 0.0;
    double screenPerspective = 0.0;
    OpeningElementState camera{};
    PosterElementState poster{};
};

struct MotionEvalContext {
    FittedRect letterbox{};             // destination rect of the letterboxed source inside the canvas
    uint32_t canvasWidth = 0;
    uint32_t canvasHeight = 0;
    // Cursor position in canvas pixels for the mouse-follow parallax.
    bool hasCursor = false;
    double cursorX = 0.0;
    double cursorY = 0.0;
    // Camera PiP centre (canvas-normalized) for the "gather" opening.
    bool hasCameraPip = false;
    double pipCenterX = 0.5;
    double pipCenterY = 0.5;
};

// Opening sequence at `timeline100ns` (absolute output clock). Preset None or
// duration 0 -> inactive (identity). Screen / camera / poster progress is
// duration-based; the camera starts `stagger` later; disabled elements stay
// static.
OpeningState EvaluateOpeningState(
    const OpeningSettings& opening,
    int64_t timeline100ns,
    const MotionEvalContext& ctx) noexcept;

// Screen quad state at one output position (zoom, 3D, parallax, effects and
// the opening pose). The opening is evaluated at `timeline100ns` as well, so
// sub-frame samples blur it too.
MotionViewState EvaluateMotionState(
    const EditTimeline& timeline,
    int64_t timeline100ns,
    const MotionEvalContext& ctx) noexcept;

struct MotionFrameState {
    // >= 1 warped samples; exactly one when the view is static inside the frame.
    std::vector<MotionViewState> subframes;
    OpeningElementState camera{};
    PosterElementState poster{};
    bool motionActive = false;
};

// Per-frame state: evaluates the motion-blur sub-frames inside
// [frameStart100ns, frameStart100ns + frameDuration100ns * shutter) when the
// track enables motion blur, capped by maxSubframes (quality tier). The
// camera / poster elements are evaluated at frameStart100ns.
MotionFrameState EvaluateMotionFrame(
    const EditTimeline& timeline,
    int64_t frameStart100ns,
    int64_t frameDuration100ns,
    const MotionEvalContext& ctx,
    int maxSubframes) noexcept;

// Viewport (canvas pixels) of a view state: the canvas scaled by 1 / zoom
// around the focus (so the warp, which maps the viewport uniformly onto the
// whole canvas, neither stretches the picture nor leaves part of a
// pillarbox / letterbox canvas uncovered), clamped inside the letterbox so no
// black border is exposed while the viewport fits inside it. A viewport wider
// or taller than the letterbox (zoom below the bar ratio) is clamped inside
// the canvas instead and shows the bars on both sides like the 1x picture.
struct MotionRectD {
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;
};
MotionRectD ComputeMotionViewport(const MotionViewState& state, const MotionEvalContext& ctx) noexcept;

// Edge-safe focus clamp in source-normalized coordinates. `insetPx` is a
// source-pixel inset that the viewport must keep from the picture border when
// the zoom leaves room for it. The viewport is assumed to cover 1 / zoom of
// the source unless `viewport` (canvas pixels, from ComputeMotionViewport) is
// given; its real per-axis reach is used then (canvas-aspect viewport inside
// a pillarbox / letterbox canvas).
void ClampFocusToSafeArea(
    double zoom,
    double& focusX,
    double& focusY,
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    double insetPx,
    const MotionRectD* viewport = nullptr) noexcept;

// Canvas pixel -> source-normalized (letterbox relative). False when the
// letterbox rect is empty. Results are clamped into [0, 1].
bool CanvasToSourceNormalized(
    double canvasX,
    double canvasY,
    const FittedRect& letterbox,
    double& outNx,
    double& outNy) noexcept;

// ---------------------------------------------------------------------------
// Auto-Zoom generation
// ---------------------------------------------------------------------------

struct AutoZoomOptions {
    double zoom = 2.5;                              // [1, 6]
    int64_t clusterGap100ns = 800LL * 10'000LL;     // 800 ms: a later click starts a new cluster
    double deadzonePx = 48.0;                       // canvas px: a closer click is absorbed (debounce)
    int64_t hold100ns = 1'200LL * 10'000LL;         // 1.2 s: how long the zoom holds after the last click
    std::string button = "left";                    // primary button
    MotionEasing easing = MotionEasing::Spring;
    MotionEasingParams easingParams{};
    ZoomHoldMode holdMode = ZoomHoldMode::Hold;
    double pushZoom = 1.12;
    int64_t transitionIn100ns = kMotionDefaultTransitionIn100ns;
    int64_t transitionOut100ns = kMotionDefaultTransitionOut100ns;
};

struct AutoZoomStats {
    int clicks = 0;         // primary clicks inside the timeline
    int clusters = 0;       // clusters produced
    int clipsAdded = 0;
    int clipsDropped = 0;   // clusters too short / outside the timeline
};

// Replaces every automatic zoom clip of the timeline with clips generated
// from the primary-screen clicks (`outputClockEvents` are already remapped to
// the output clock, e.g. by RemapMouseEventsToOutputClock). Manual clips are
// kept; overlapping automatic ones are dropped. Focus anchors are mapped with
// `mapper` into canvas space and converted to source-normalized coordinates
// through `letterbox`. outStats is optional.
Result<EditTimeline> GenerateAutoZoomClips(
    const EditTimeline& timeline,
    const std::vector<MouseEventRecord>& outputClockEvents,
    const AutoZoomOptions& options,
    const CursorCoordinateMapper& mapper,
    const FittedRect& letterbox,
    AutoZoomStats* outStats = nullptr);

// ---------------------------------------------------------------------------
// Copy / paste (motion clip property API; "paste attributes only" keeps the
// target's id / position / duration and applies the look)
// ---------------------------------------------------------------------------

enum class MotionClipKind { Zoom = 0, ThreeD = 1 };
const char* ToString(MotionClipKind kind) noexcept;
bool ParseMotionClipKind(const std::string& text, MotionClipKind& out) noexcept;

struct MotionClipboard {
    MotionClipKind kind = MotionClipKind::Zoom;
    ZoomClip zoom{};        // valid when kind == Zoom
    Motion3dClip clip3d{};  // valid when kind == ThreeD
};

Result<MotionClipboard> CopyMotionClip(
    const EditTimeline& timeline,
    MotionClipKind kind,
    const std::string& id);

// Full copy at a new position with a fresh id (fails when it would overlap an
// existing clip of the same kind or leave the timeline).
Result<EditTimeline> PasteMotionClip(
    const EditTimeline& timeline,
    const MotionClipboard& clipboard,
    int64_t at100ns);

// Applies easing / zoom / hold / push (zoom) or keyframe values + easing (3D)
// onto the target clip without touching its timing.
Result<EditTimeline> PasteMotionAttributesOnly(
    const EditTimeline& timeline,
    const MotionClipboard& clipboard,
    MotionClipKind targetKind,
    const std::string& targetId);

// Removes a motion clip (any kind); fails when the id is unknown.
Result<EditTimeline> RemoveMotionClip(
    const EditTimeline& timeline,
    const std::string& id);

// ---------------------------------------------------------------------------
// Ripple remap helper used by the edit operations
// ---------------------------------------------------------------------------

// Maps every motion clip interval [start, end) through mapPoint / mapEnd
// (nullopt drops the clip, like markers; mapEnd defaults to mapPoint). Insert
// operations pass a mapEnd that treats "end == insertion point" as before the
// cut so a clip ending exactly there is not stretched. Intervals that shrink
// keep their content aligned to their new start; 3D keyframe times are
// rescaled with the clip and keyframes beyond the new duration are dropped.
// Results are sorted.
void RemapMotionTrackIntervals(
    MotionTrack& track,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd = nullptr);

// ---------------------------------------------------------------------------
// Validation / persistence / formatting (used by edit_timeline)
// ---------------------------------------------------------------------------

// Structural validation of the motion track against the timeline duration and
// the ids already used by clips / sources / markers. Returns every problem.
std::vector<ErrorInfo> ValidateMotionTrack(
    const MotionTrack& track,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& reservedIds);

Result<MotionTrack> ParseMotionTrackJson(const JsonValue& value);
JsonValue MotionTrackToJson(const MotionTrack& track);

// One-line human summary (CLI / UI), e.g.
// "运镜 缩放 2 个（自动 1）· 3D 1 个 · 开场 聚拢 1.2 s · 暗角 运动模糊".
std::string FormatMotionSummary(const MotionTrack& track);

} // namespace mortalsc
