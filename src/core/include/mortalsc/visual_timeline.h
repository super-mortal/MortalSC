#pragma once

#include "mortalsc/canvas_layout.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mortalsc {

struct EditTimeline;

// ---------------------------------------------------------------------------
// v0.12 Visual Track: privacy blur / spotlight clips, multi-layer B-Roll
// overlay video, multi-layer image stickers with enter/exit animations, canvas
// alignment snapping and one-click layer organization.
//
// Everything is a value object and every evaluation is a pure function of
// (timeline, output time), so the interactive preview and the MP4 export
// compose identical frames. Privacy clips live in SOURCE-normalized
// coordinates (0..1 of the uncropped screen frame) so they follow v0.9
// Auto-Zoom / 3D motion and v0.10 cropping exactly; overlays and stickers are
// CANVAS-normalized by default (drawn after the warp, stable like the camera
// PiP) or source-normalized when `followMotion` is set (drawn inside the card
// clip and warped together with the screen).
//
// Persistence: an optional `visual` object in edit_timeline.json (schema 5,
// on top of the v0.11 schema-4 `audio` object). Schema 1/2/3/4 files load with an
// empty visual track (schema 4 keeps its audio data); the key is omitted when
// the track is empty so older projects stay byte-identical apart from the
// version number.
// ---------------------------------------------------------------------------

constexpr int kVisualMaxTracks = 4;                                   // layers per family
constexpr double kVisualMinOverlaySpeed = 0.25;
constexpr double kVisualMaxOverlaySpeed = 4.0;
constexpr int64_t kVisualClipMinDuration100ns = 10'000LL;             // 1 ms
constexpr int64_t kVisualClipMaxDuration100ns = 12LL * 3600LL * 10'000'000LL;
constexpr int64_t kVisualDefaultFade100ns = 300LL * 10'000LL;         // 300 ms
constexpr int64_t kVisualMaxFade100ns = 5LL * 10'000'000LL;           // 5 s
constexpr int64_t kVisualDefaultAnimDuration100ns = 400LL * 10'000LL; // 400 ms
constexpr int64_t kVisualMaxAnimDuration100ns = 5LL * 10'000'000LL;   // 5 s
constexpr double kVisualMaxStickerStrokePx = 64.0;
// Blur radius in source pixels = blurStrength * kVisualBlurMaxRadiusRatio * sourceHeight.
constexpr double kVisualBlurMaxRadiusRatio = 0.08;

enum class OverlayMaskShape { Rect = 0, Rounded = 1, Circle = 2 };
const char* ToString(OverlayMaskShape shape) noexcept;
bool ParseOverlayMaskShape(const std::string& text, OverlayMaskShape& out) noexcept;

// 11 enter/exit animations (None = appear/disappear instantly).
enum class StickerAnimation {
    None = 0,
    Fade = 1,
    Pop = 2,
    SlideUp = 3,
    SlideDown = 4,
    SlideLeft = 5,
    SlideRight = 6,
    ZoomIn = 7,
    ZoomOut = 8,
    Bounce = 9,
    Spin = 10,
    Flip = 11
};
const char* ToString(StickerAnimation anim) noexcept;
bool ParseStickerAnimation(const std::string& text, StickerAnimation& out) noexcept;
size_t StickerAnimationCount() noexcept; // 11 animated kinds (excludes None)

enum class VisualClipFamily { Blur = 0, Spotlight = 1, Overlay = 2, Sticker = 3 };
const char* ToString(VisualClipFamily family) noexcept;
bool ParseVisualClipFamily(const std::string& text, VisualClipFamily& out) noexcept;

// Privacy blur over a time range. `rect` is source-normalized; cornerRadius
// is a fraction of half the shorter rect side (>= 0.5 -> ellipse).
struct BlurRegionClip {
    std::string id;
    int64_t start100ns = 0;
    int64_t duration100ns = 0;
    int track = 0;
    NormalizedRect2D rect{0.40, 0.40, 0.20, 0.20};
    double cornerRadius = 0.0;      // [0, 1]
    double blurStrength = 0.5;      // [0, 1]
    int64_t fadeIn100ns = kVisualDefaultFade100ns;
    int64_t fadeOut100ns = kVisualDefaultFade100ns;
    std::string label;

    int64_t End100ns() const noexcept { return start100ns + duration100ns; }
};

// Spotlight: everything outside the shape is dimmed by `dimming`, with a soft
// gradient whose inner stop is controlled by `concentration` (1 = crisp edge).
struct SpotlightClip {
    std::string id;
    int64_t start100ns = 0;
    int64_t duration100ns = 0;
    int track = 0;
    NormalizedRect2D rect{0.30, 0.30, 0.40, 0.40};
    double cornerRadius = 0.5;      // [0, 1] (0.5 = ellipse)
    double dimming = 0.6;           // [0, 1]
    double concentration = 0.5;     // [0, 1]
    int64_t fadeIn100ns = kVisualDefaultFade100ns;
    int64_t fadeOut100ns = kVisualDefaultFade100ns;
    std::string label;

    int64_t End100ns() const noexcept { return start100ns + duration100ns; }
};

// Multi-layer B-Roll / picture-in-picture video. Plays [sourceIn, ...) of an
// existing EditMediaSource at `speed`; `volume` scales its own audio only.
struct OverlayVideoClip {
    std::string id;
    int64_t start100ns = 0;
    int64_t duration100ns = 0;
    int track = 0;
    std::string sourceId;
    int64_t sourceIn100ns = 0;
    double speed = 1.0;                 // [kVisualMinOverlaySpeed, kVisualMaxOverlaySpeed]
    bool followMotion = false;          // source-normalized + warped with the screen
    NormalizedRect2D rect{0.62, 0.62, 0.32, 0.32};
    double opacity = 1.0;               // [0, 1]
    double volume = 1.0;                // [0, 1] independent B-Roll volume
    OverlayMaskShape mask = OverlayMaskShape::Rect;
    double maskCornerRadius = 0.0;      // [0, 1] (Rounded only)
    int64_t fadeIn100ns = kVisualDefaultFade100ns;
    int64_t fadeOut100ns = kVisualDefaultFade100ns;
    std::string label;

    int64_t End100ns() const noexcept { return start100ns + duration100ns; }
    // Source media time for an output position (exact, never accumulated).
    int64_t SourceTimeAt(int64_t timeline100ns) const noexcept;
};

// Image sticker (PNG / JPG / WebP / GIF first frame). `imagePath` is
// package-relative ("stickers/<name>"). `hideLayersBelow` hides the screen
// card, camera (when below) and lower visual layers while the sticker is
// visible (crossfaded by the sticker's effective alpha).
struct StickerClip {
    std::string id;
    int64_t start100ns = 0;
    int64_t duration100ns = 0;
    int track = 0;
    std::string imagePath;
    bool followMotion = false;
    NormalizedRect2D rect{0.05, 0.05, 0.20, 0.20};
    double opacity = 1.0;               // [0, 1]
    double rotationDeg = 0.0;           // [-360, 360]
    double cornerRadius = 0.0;          // [0, 1]
    double strokeWidth = 0.0;           // canvas px [0, kVisualMaxStickerStrokePx]
    uint32_t strokeColorRgba = 0xFFFFFFFFu;
    double shadow = 0.0;                // [0, 1]
    double backdropBlur = 0.0;          // [0, 1] frosted-glass blur behind the sticker
    bool hideLayersBelow = false;       // canvas-aligned stickers only
    StickerAnimation enterAnimation = StickerAnimation::Fade;
    StickerAnimation exitAnimation = StickerAnimation::Fade;
    int64_t enterDuration100ns = kVisualDefaultAnimDuration100ns;
    int64_t exitDuration100ns = kVisualDefaultAnimDuration100ns;
    int64_t fadeIn100ns = kVisualDefaultFade100ns;
    int64_t fadeOut100ns = kVisualDefaultFade100ns;
    std::string label;

    int64_t End100ns() const noexcept { return start100ns + duration100ns; }
};

struct VisualTrack {
    // true: overlays/stickers are drawn above the post-production camera;
    // false (default): the camera PiP stays on top of them.
    bool overlaysAboveCamera = false;
    std::vector<BlurRegionClip> blurRegions;     // sorted (track, start, duration desc, id)
    std::vector<SpotlightClip> spotlights;
    std::vector<OverlayVideoClip> overlays;
    std::vector<StickerClip> stickers;

    const BlurRegionClip* FindBlurRegion(const std::string& id) const noexcept;
    const SpotlightClip* FindSpotlight(const std::string& id) const noexcept;
    const OverlayVideoClip* FindOverlay(const std::string& id) const noexcept;
    const StickerClip* FindSticker(const std::string& id) const noexcept;
    int MaxTrackInUse(VisualClipFamily family) const noexcept; // -1 when empty
    void Sort() noexcept;
    size_t ClipCount() const noexcept {
        return blurRegions.size() + spotlights.size() + overlays.size() + stickers.size();
    }
};

// True when the visual track is completely empty (no clips, camera on top).
bool IsVisualIdentity(const VisualTrack& visual) noexcept;

// ---------------------------------------------------------------------------
// Per-frame evaluation shared by preview and export
// ---------------------------------------------------------------------------

struct EvaluatedBlurRegion {
    const BlurRegionClip* clip = nullptr;
    double fade = 1.0;                 // smoothstep fade in/out
    NormalizedRect2D rect{};           // clamped source-normalized
    double cornerRadius = 0.0;
    double blurStrength = 0.0;
};

struct EvaluatedSpotlight {
    const SpotlightClip* clip = nullptr;
    double fade = 1.0;
    NormalizedRect2D rect{};
    double cornerRadius = 0.5;
    double dimming = 0.0;
    double concentration = 0.5;
};

// One composited overlay/sticker layer in z-order (track asc, then order).
struct EvaluatedVisualLayer {
    const OverlayVideoClip* overlay = nullptr;   // exactly one of overlay / sticker
    const StickerClip* sticker = nullptr;
    int track = 0;
    double alpha = 1.0;                // opacity x fade x animation alpha
    double visibility = 1.0;           // multiplied by (1 - hideBelow) of upper layers
    bool followMotion = false;
    NormalizedRect2D rect{};           // source-normalized when followMotion, else canvas
    double animOffsetX = 0.0;          // canvas fractions
    double animOffsetY = 0.0;
    double animScale = 1.0;
    double rotationDeg = 0.0;          // sticker rotation + animation
    double flipScaleX = 1.0;           // Flip animation (horizontal squash)
    std::string id;
};

struct EvaluatedVisualFrame {
    bool active = false;
    std::vector<EvaluatedBlurRegion> blurs;        // blur regions always precede spotlights
    std::vector<EvaluatedSpotlight> spotlights;
    std::vector<EvaluatedVisualLayer> layers;      // overlays + stickers in z-order
    bool overlaysAboveCamera = false;
    double cardVisibility = 1.0;       // 1 - combined hideBelow of canvas-aligned stickers
    double cameraVisibility = 1.0;     // 1 - combined hideBelow of stickers drawn above the camera
};

// Evaluates the v0.12 visual state at `timeline100ns` (output clock). Pure.
EvaluatedVisualFrame EvaluateVisualFrame(const EditTimeline& timeline, int64_t timeline100ns) noexcept;

// Sticker animation transform at `progress` (0..1). Enter: identity at 1.
// Exit: evaluated with the reversed progress and inverted travel direction.
struct StickerAnimTransform {
    double offsetX = 0.0;   // canvas width fractions
    double offsetY = 0.0;   // canvas height fractions
    double scale = 1.0;
    double rotationDeg = 0.0;
    double flipScaleX = 1.0;
    double alpha = 1.0;
};
StickerAnimTransform EvaluateStickerAnimation(StickerAnimation anim, double progress01, bool exit) noexcept;

// Smoothstep fade factor of a visual clip at timeline100ns (1 inside the clip
// beyond the fade ranges). Shared by the compositor and the B-Roll audio mixer.
double VisualClipFadeAt(int64_t timeline100ns, int64_t start100ns, int64_t end100ns, int64_t fadeIn100ns, int64_t fadeOut100ns) noexcept;

// ---------------------------------------------------------------------------
// Privacy masks (CPU, source pixel space; deterministic, used by the GPU
// compositor and by tests). All outputs are premultiplied BGRA.
// ---------------------------------------------------------------------------

struct PrivacyPatch {
    int32_t x = 0;            // source pixels
    int32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bgra;   // premultiplied, alpha = mask * fade
};

// Alpha mask (0..1) of a rounded-rect / ellipse region at source pixel centre
// (px, py). `rectPx` is in source pixels; cornerRadius >= 0.5 selects an
// ellipse. 1 px antialiased edge.
double PrivacyShapeMask(const NormalizedRect2D& rectPx, double cornerRadius, double px, double py) noexcept;

// Corner radius (px) of a privacy shape for a box of w x h: cornerRadius in
// [0, 0.5) is a fraction of half the shorter side (0.5 -> full capsule, which
// is where the ellipse variant takes over), >= 0.5 selects the ellipse.
double PrivacyCornerRadiusPx(double cornerRadius, double w, double h) noexcept;
// Corner radius (px) of a sticker / rounded PiP: cornerRadius in [0, 1] is a
// fraction of half the shorter side (1 = full capsule). One definition for the
// compositor mask and the editor's selection box.
double LayerCornerRadiusPx(double cornerRadius, double w, double h) noexcept;

// Builds the blur patches for every active blur region in `vis` from the
// opaque source frame `srcBgra` (w x h, B8G8R8A8). Patches are appended in
// z-order. Patches with a fade below 1e-4 or an empty box are skipped.
void BuildBlurPatches(
    const EvaluatedVisualFrame& vis,
    const uint8_t* srcBgra,
    uint32_t w,
    uint32_t h,
    std::vector<PrivacyPatch>& out);

// Separable 3-pass box blur of a BGRA image in place (clamped edges). All four
// channels are blurred, so a premultiplied input stays premultiplied (linear).
// radiusPx <= 0 (or an image smaller than 2 x 2) is a no-op.
void BoxBlurBgra3Pass(std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, int radiusPx);

// Frosted-glass sticker backdrop. Blurs `roiBgra` (roiW x roiH, premultiplied
// B8G8R8A8 — a read-back region of the already composited canvas) and writes
// the sub-rect [outX0,outY0,outX1,outY1) of the blurred image (coordinates
// relative to the ROI) into `out`. The caller expands the ROI by ~3x the blur
// radius around the output rect so clamped edges stay accurate inside it.
// Radius in canvas pixels = backdropBlur * kVisualBackdropMaxRadiusRatio * canvasHeight
// (preview and export at the same aspect look the same). Returns false for an
// empty/clipped-away rect or a radius too small to change a pixel.
struct BackdropBlurPatch {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bgra;   // premultiplied B8G8R8A8
};
constexpr double kVisualBackdropMaxRadiusRatio = 0.05;
bool BlurBackdropRegion(
    const uint8_t* roiBgra,
    uint32_t roiW,
    uint32_t roiH,
    int outX0,
    int outY0,
    int outX1,
    int outY1,
    double blurRadiusPx,
    BackdropBlurPatch& out);

// Downsampled A8 opacity mask of one spotlight over the whole source frame:
// 255 * (1 - m) where m is the light mask (1 inside the spot). Darkening the
// screen rect through this mask with alpha = dimming * fade yields exactly
// dimming * fade * (1 - m) per pixel, so the gradient is layering-correct.
struct SpotlightMask {
    uint32_t width = 0;
    uint32_t height = 0;
    double sourcePxPerMaskPx = 1.0;
    std::vector<uint8_t> a8;
};
bool BuildSpotlightMask(const EvaluatedSpotlight& spot, uint32_t srcW, uint32_t srcH, SpotlightMask& out);

// ---------------------------------------------------------------------------
// Canvas alignment snapping (normalized coordinates). Guides: canvas centre
// x/y, canvas edges, plus edges/centres of the other clips passed in.
// ---------------------------------------------------------------------------

struct CanvasSnapGuides {
    std::vector<double> vertical;    // x positions (edges / centres of other clips)
    std::vector<double> horizontal;  // y positions
};

struct CanvasSnapResult {
    NormalizedRect2D rect;
    bool snappedX = false;
    bool snappedY = false;
    std::vector<double> hitVertical;    // guide positions that were hit
    std::vector<double> hitHorizontal;
};

// Snaps the rect's left/centre/right to the canvas (0, 0.5, 1) and to the
// guides within `thresholdNorm`. Pass an empty guide set (or skip the call)
// when Alt is held.
CanvasSnapResult ComputeCanvasSnap(
    const NormalizedRect2D& rect,
    const CanvasSnapGuides& guides,
    double thresholdNorm = 0.01) noexcept;

// Edge / corner resize snapping: only the edges the user is dragging
// (`moveLeft` / `moveRight` / `moveTop` / `moveBottom`) snap to the canvas
// edges and the guides; the opposite edges stay exactly where they are (the
// width / height absorb the adjustment). The rect centre is not a candidate.
CanvasSnapResult ComputeCanvasEdgeSnap(
    const NormalizedRect2D& rect,
    const CanvasSnapGuides& guides,
    bool moveLeft,
    bool moveRight,
    bool moveTop,
    bool moveBottom,
    double thresholdNorm = 0.01) noexcept;

// Collects edge / centre guides from every clip of `family` that lives in the
// same coordinate space as the clip being dragged (`excludeId`).
CanvasSnapGuides CollectCanvasSnapGuides(
    const EditTimeline& timeline,
    VisualClipFamily family,
    const std::string& excludeId,
    bool sourceSpace) noexcept;

// ---------------------------------------------------------------------------
// Immutable timeline edit operations (undo/redo friendly via EditHistory)
// ---------------------------------------------------------------------------

std::string MakeUniqueVisualClipId(const EditTimeline& timeline, VisualClipFamily family);

Result<EditTimeline> AddBlurRegionClip(const EditTimeline& timeline, BlurRegionClip clip);
Result<EditTimeline> UpdateBlurRegionClip(const EditTimeline& timeline, const BlurRegionClip& clip);
Result<EditTimeline> RemoveBlurRegionClip(const EditTimeline& timeline, const std::string& id);

Result<EditTimeline> AddSpotlightClip(const EditTimeline& timeline, SpotlightClip clip);
Result<EditTimeline> UpdateSpotlightClip(const EditTimeline& timeline, const SpotlightClip& clip);
Result<EditTimeline> RemoveSpotlightClip(const EditTimeline& timeline, const std::string& id);

Result<EditTimeline> AddOverlayVideoClip(const EditTimeline& timeline, OverlayVideoClip clip);
Result<EditTimeline> UpdateOverlayVideoClip(const EditTimeline& timeline, const OverlayVideoClip& clip);
Result<EditTimeline> RemoveOverlayVideoClip(const EditTimeline& timeline, const std::string& id);

Result<EditTimeline> AddStickerClip(const EditTimeline& timeline, StickerClip clip);
Result<EditTimeline> UpdateStickerClip(const EditTimeline& timeline, const StickerClip& clip);
Result<EditTimeline> RemoveStickerClip(const EditTimeline& timeline, const std::string& id);

Result<EditTimeline> SetVisualOverlaysAboveCamera(const EditTimeline& timeline, bool above);

// One-click layer organization: every family is re-laid out onto the lowest
// free track that does not overlap an already placed clip (clips sorted by
// start, longer first, id); at most kVisualMaxTracks layers are used, extra
// overlaps stack on the last layer. `changedCount` receives the number of
// clips whose track changed.
Result<EditTimeline> OrganizeVisualLayers(const EditTimeline& timeline, size_t* changedCount = nullptr);

// Copies an image into <package>/stickers/ with a collision-free name and
// returns the package-relative path ("stickers/<name>"). A file already inside
// the package is referenced as-is without copying (outCreatedNew = false).
Result<std::string> CopyStickerIntoPackage(
    const std::string& packageDirUtf8,
    const std::string& imagePathUtf8,
    bool* outCreatedNew = nullptr);

// ---------------------------------------------------------------------------
// Ripple remapping, validation & JSON persistence (used by edit_timeline.cpp)
// ---------------------------------------------------------------------------

void RemapVisualTrackIntervals(
    VisualTrack& visual,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd = nullptr);

// Overlap-aware track assignment used by OrganizeVisualLayers (exposed for
// tests): lowest index in [0, kVisualMaxTracks) whose placed intervals
// (`placedByTrack`, indexed by track) do not overlap [start, end);
// kVisualMaxTracks - 1 when every layer is busy.
int AssignLowestFreeTrack(
    int64_t start100ns,
    int64_t end100ns,
    const std::vector<std::vector<std::pair<int64_t, int64_t>>>& placedByTrack) noexcept;

std::vector<ErrorInfo> ValidateVisualTrack(
    const VisualTrack& visual,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& validSourceIds,
    const std::vector<std::string>& reservedIds);

Result<VisualTrack> ParseVisualTrackJson(const JsonValue& value);
JsonValue VisualTrackToJson(const VisualTrack& visual);

std::string FormatVisualSummary(const VisualTrack& visual);

// ---------------------------------------------------------------------------
// v0.12 asset cache: sticker images (WIC, premultiplied BGRA, LRU + byte cap)
// and B-Roll overlay decoders (one SourceVideoReader per source, LRU by
// count). Shared by preview and export so both decode the same "floor" frame.
// ---------------------------------------------------------------------------

struct VisualImage {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bgra;   // premultiplied B8G8R8A8
    // Identity cookie assigned by VisualAssetCache on every (re)load. GPU-side
    // bitmap caches key on it so a reloaded image that happens to land at the
    // address of a freed one (same size) is never mistaken for the old image.
    uint64_t serial = 0;
};

class VisualAssetCache {
public:
    VisualAssetCache();
    ~VisualAssetCache();
    VisualAssetCache(const VisualAssetCache&) = delete;
    VisualAssetCache& operator=(const VisualAssetCache&) = delete;

    struct Stats {
        size_t stickerCount = 0;
        size_t stickerBytes = 0;
        size_t stickerByteCap = 0;
        size_t overlayCount = 0;
        size_t maxOverlayDecoders = 0;
        uint64_t stickerEvictions = 0;
        uint64_t overlayEvictions = 0;
    };

    static constexpr size_t kDefaultStickerByteCap = 256ull * 1024ull * 1024ull;
    static constexpr size_t kDefaultMaxOverlayDecoders = 6;

    void SetStickerByteCap(size_t bytes) noexcept;
    void SetMaxOverlayDecoders(size_t count) noexcept;
    void Clear();
    Stats GetStats() const noexcept;

    // Loads (or returns the cached) sticker image. `imagePathUtf8` must be a
    // package-relative path (no drive, no leading slash, no ".."); it is
    // resolved below the (non-empty) `packageDirUtf8` and must resolve to a
    // location inside that package. The returned shared pointer co-owns the
    // image: it stays valid for as long as the caller holds it, regardless of
    // later FetchSticker / FetchOverlayFrame calls, LRU evictions or Clear.
    ErrorInfo FetchSticker(
        const std::string& packageDirUtf8,
        const std::string& imagePathUtf8,
        std::shared_ptr<const VisualImage>& out);

    // Decodes the overlay video frame at `sourceTime100ns` (floor rule) into
    // opaque BGRA. The returned frame co-owns its pixel buffer, so it stays
    // valid for as long as the caller holds it, regardless of later decodes
    // of the same source (other layers at other times), decoder evictions or
    // Clear. Two frames compare equal in `serial` iff they carry the same
    // pixels, so a compositor may key a GPU copy on it.
    struct OverlayFrame {
        std::shared_ptr<const std::vector<uint8_t>> bgra;   // opaque B8G8R8A8
        uint32_t width = 0;
        uint32_t height = 0;
        uint64_t serial = 0;
    };
    ErrorInfo FetchOverlayFrame(
        const std::string& sourcePathUtf8,
        int64_t sourceTime100ns,
        OverlayFrame& out,
        const std::atomic<bool>* cancelFlag = nullptr);

    // True when the source at `sourcePathUtf8` is currently cached.
    bool HasOverlay(const std::string& sourcePathUtf8) const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mortalsc
