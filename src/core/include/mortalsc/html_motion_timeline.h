#pragma once

#include "mortalsc/canvas_layout.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mortalsc {

struct EditTimeline;
struct EditClip;

// ---------------------------------------------------------------------------
// v0.14 HTML Motion: offline deterministic HTML/CSS/JS motion clips rendered
// by the system WebView2 (transparent background, offscreen, clock-free), used
// as overlay-lane layers or as full-screen chapter transitions on the main
// track (EditClipKind::Motion).
//
//   * Templates are 100% original documents embedded in the executable
//     (html_motion_templates). The C++ HtmlMotionTemplateInfo table is the
//     authority for the declared parameters / elements; the HTML documents
//     embed the same manifest and an integrity test keeps both in sync.
//   * Every template computes all motion from a single time value t (seconds
//     since the clip start) inside render(t); no CSS animations / transitions
//     / requestAnimationFrame / Date.now, so the same t always yields the same
//     pixels and the preview matches the export.
//   * User edits are stored as MotionElementEdit increments on the clip; the
//     template itself is never modified.
//
// Persistence: an optional `htmlMotion` object in edit_timeline.json (schema
// 7, after the v0.12 `visual` and v0.13 `subtitles` objects) for overlay
// clips, plus "kind": "motion" clips with an inline `htmlMotion` object on
// the main track. Schema 1..6 files load with an empty html motion track;
// both keys are omitted when unused so older projects stay byte-identical
// apart from the version number.
// ---------------------------------------------------------------------------

constexpr int kHtmlMotionMaxOverlayTracks = 2;                           // overlay lanes
constexpr int64_t kHtmlMotionClipMinDuration100ns = 10'000LL;             // 1 ms
constexpr int64_t kHtmlMotionClipMaxDuration100ns = 12LL * 3600LL * 10'000'000LL;   // overlay cards / transitions
constexpr double kHtmlMotionDefaultDurationSec = 5.0;
constexpr int64_t kHtmlMotionDefaultFade100ns = 300LL * 10'000LL;         // 300 ms
constexpr int64_t kHtmlMotionMaxFade100ns = 5LL * 10'000'000LL;           // 5 s
constexpr double kHtmlMotionEditMaxOffset = 2.0;                          // canvas fractions
constexpr double kHtmlMotionEditMinScale = 0.1;
constexpr double kHtmlMotionEditMaxScale = 8.0;
constexpr double kHtmlMotionEditMaxRotation = 360.0;                      // degrees
constexpr int kHtmlMotionEditMinFontWeight = 100;
constexpr int kHtmlMotionEditMaxFontWeight = 900;
constexpr double kHtmlMotionMaxAudioGain = 2.0;
constexpr size_t kHtmlMotionMaxParamTextLength = 400;                     // chars per text / code param
constexpr size_t kHtmlMotionMaxLines = 8;

enum class HtmlMotionTemplateId { ChapterOpener = 0, BulletList = 1, CodeExplainer = 2, EndingFollow = 3 };
size_t HtmlMotionTemplateCount() noexcept;
const char* ToString(HtmlMotionTemplateId id) noexcept;
bool ParseHtmlMotionTemplateId(const std::string& text, HtmlMotionTemplateId& out) noexcept;
bool IsValidHtmlMotionTemplateId(const std::string& text) noexcept;

enum class MotionParamType { Text = 0, Color = 1, Lines = 2, Code = 3 };
const char* ToString(MotionParamType type) noexcept;
bool ParseMotionParamType(const std::string& text, MotionParamType& out) noexcept;

enum class MotionElementType { Text = 0, Shape = 1, Image = 2, CameraSlot = 3 };
const char* ToString(MotionElementType type) noexcept;
bool ParseMotionElementType(const std::string& text, MotionElementType& out) noexcept;

// Declared template parameter (right-pane form field).
struct MotionParamDecl {
    std::string name;              // stable key ("title", "accent", "items", "code")
    MotionParamType type = MotionParamType::Text;
    std::string defaultValue;      // Lines: one entry per line ("\n" separated)
    std::string label;             // Chinese form label
    size_t maxLines = 0;           // Lines / Code: rows the template can show (0 = global cap)
};

// Declared selectable element of a template.
struct MotionElementDecl {
    std::string id;                // stable element id inside the document
    MotionElementType type = MotionElementType::Text;
    std::string label;
};

struct HtmlMotionTemplateInfo {
    HtmlMotionTemplateId id = HtmlMotionTemplateId::ChapterOpener;
    std::string name;              // display name
    std::string description;
    double defaultDurationSec = kHtmlMotionDefaultDurationSec;
    // Upper bound for every clip built from this template: a main-track
    // transition (InsertHtmlMotionTransition) and overlay cards alike (Add /
    // Update / Validate apply it; the editor clamps to it). The CLI checks
    // --duration against it before touching the package.
    double maxDurationSec = 60.0;
    bool opaqueBackground = false; // paints the full canvas (transition hides the main track)
    bool hasAudio = true;          // embedded procedural beat / SFX events
    bool hasImageSlot = false;
    bool hasCameraSlot = true;     // embedded camera picture-in-picture slot
    size_t maxLines = 0;           // Lines / Code param entry cap (0 = n/a)
    std::vector<MotionParamDecl> params;
    std::vector<MotionElementDecl> elements;
};

const std::vector<HtmlMotionTemplateInfo>& HtmlMotionTemplates() noexcept;
// Template info by enum (out-of-range -> ChapterOpener).
const HtmlMotionTemplateInfo& GetHtmlMotionTemplateInfo(HtmlMotionTemplateId id) noexcept;
// Template info by string id ("chapter-opener" ...), nullptr when unknown.
const HtmlMotionTemplateInfo* FindHtmlMotionTemplate(const std::string& id) noexcept;
const MotionParamDecl* FindMotionParamDecl(const HtmlMotionTemplateInfo& tpl, const std::string& name) noexcept;
const MotionElementDecl* FindMotionElementDecl(const HtmlMotionTemplateInfo& tpl, const std::string& elementId) noexcept;

// ---------------------------------------------------------------------------
// Clip data (value object shared by overlays and main-track transitions)
// ---------------------------------------------------------------------------

// One edited element. Only non-identity edits are stored (IsIdentity()).
struct MotionElementEdit {
    std::string elementId;
    bool hidden = false;
    double offsetX = 0.0;          // canvas width fractions [-2, 2]
    double offsetY = 0.0;          // canvas height fractions [-2, 2]
    double scale = 1.0;            // [0.1, 8]
    double rotationDeg = 0.0;      // [-360, 360]
    std::string color;             // "" = template default, else "#RRGGBB"
    int fontWeight = 0;            // 0 = default, else 100..900
    std::string imagePath;         // Image slot replacement (package-relative), "" = none

    bool IsIdentity() const noexcept;
    bool operator==(const MotionElementEdit& o) const noexcept;
};

struct HtmlMotionClipData {
    std::string templateId;        // HtmlMotionTemplateId string
    std::map<std::string, std::string> params;   // overrides only (defaults omitted)
    std::vector<MotionElementEdit> edits;        // sorted by elementId, non-identity only
    bool showCameraSlot = false;
    NormalizedRect2D cameraSlotRect{0.70, 0.66, 0.24, 0.28};   // canvas-normalized
    double slotCornerRadius = 0.08;             // [0, 1]
    bool audioMuted = false;
    double audioGain = 1.0;                     // [0, 2]

    const MotionElementEdit* FindEdit(const std::string& elementId) const noexcept;
    // True when everything is at its default (template id alone is kept).
    bool IsDefault() const noexcept;
};

struct HtmlMotionClip {
    std::string id;                // unique ("hclip-n")
    int64_t start100ns = 0;
    int64_t duration100ns = 0;
    int track = 0;                 // [0, kHtmlMotionMaxOverlayTracks)
    HtmlMotionClipData data;
    double opacity = 1.0;          // [0, 1]
    int64_t fadeIn100ns = kHtmlMotionDefaultFade100ns;
    int64_t fadeOut100ns = kHtmlMotionDefaultFade100ns;
    std::string label;

    int64_t End100ns() const noexcept { return start100ns + duration100ns; }
};

struct HtmlMotionTrack {
    std::vector<HtmlMotionClip> overlays;   // sorted (track, start, duration desc, id)

    const HtmlMotionClip* Find(const std::string& id) const noexcept;
    int MaxTrackInUse() const noexcept;     // -1 when empty
    void Sort() noexcept;
};

bool IsHtmlMotionTrackEmpty(const HtmlMotionTrack& track) noexcept;
// True when the timeline carries no HTML motion at all (no overlays, no Motion clips).
bool IsHtmlMotionIdentity(const EditTimeline& timeline) noexcept;
// Number of main-track Motion clips.
size_t HtmlMotionTransitionCount(const EditTimeline& timeline) noexcept;
bool IsHtmlMotionTransitionClip(const EditClip& clip) noexcept;

// Parameter helpers: overrides merged over the template defaults.
std::map<std::string, std::string> ResolveHtmlMotionParams(
    const HtmlMotionClipData& data,
    const HtmlMotionTemplateInfo& tpl);
// Validates one parameter value for a declaration ("why" receives the reason).
bool IsValidMotionParamValue(
    const MotionParamDecl& decl,
    const std::string& value,
    std::string* why = nullptr);
// Strict `#RRGGBB` (no alpha channel, unlike the v0.13 subtitle colours accepted by
// subtitle_track.h's IsValidHexColor).
bool IsValidHtmlMotionColor(const std::string& color) noexcept;
// Splits a Lines value into its non-empty trimmed entries.
std::vector<std::string> SplitMotionLines(const std::string& value);

// ---------------------------------------------------------------------------
// Per-frame evaluation shared by preview and export (pure)
// ---------------------------------------------------------------------------

struct EvaluatedHtmlMotionLayer {
    const HtmlMotionClip* overlay = nullptr;     // exactly one of overlay / transition
    const EditClip* transition = nullptr;
    std::string id;
    std::string templateId;
    int track = 0;
    double alpha = 1.0;          // opacity x smoothstep fade
    double localSec = 0.0;       // clip-local time for mortalsc.seek(t)
    double durationSec = 0.0;
    const HtmlMotionClipData* data = nullptr;
};

struct EvaluatedHtmlMotionFrame {
    bool active = false;
    bool transitionActive = false;   // a Motion clip covers t (may be transparent)
    bool opaqueTransition = false;   // ... and paints the full canvas
    std::vector<EvaluatedHtmlMotionLayer> layers;   // transition first, then overlays (track asc)
};

EvaluatedHtmlMotionFrame EvaluateHtmlMotionFrame(const EditTimeline& timeline, int64_t timeline100ns) noexcept;

// ---------------------------------------------------------------------------
// Immutable timeline edit operations (undo/redo friendly via EditHistory)
// ---------------------------------------------------------------------------

std::string MakeUniqueHtmlMotionClipId(const EditTimeline& timeline);

Result<EditTimeline> AddHtmlMotionOverlay(const EditTimeline& timeline, HtmlMotionClip clip);
Result<EditTimeline> UpdateHtmlMotionOverlay(const EditTimeline& timeline, const HtmlMotionClip& clip);
Result<EditTimeline> RemoveHtmlMotionOverlay(const EditTimeline& timeline, const std::string& id);
// Splits an overlay at an interior position into two clips on the same track.
Result<EditTimeline> SplitHtmlMotionOverlay(const EditTimeline& timeline, const std::string& id, int64_t timeline100ns);

// Inserts a full-screen chapter transition (Motion clip) on the main track at
// `at100ns` (splits the covered clip, appends at the end); later clips shift.
Result<EditTimeline> InsertHtmlMotionTransition(
    const EditTimeline& timeline,
    HtmlMotionTemplateId tpl,
    int64_t at100ns,
    int64_t duration100ns,
    const HtmlMotionClipData& data = {});

// Replaces the data of the clip with `id` (overlay or main-track transition).
Result<EditTimeline> SetHtmlMotionClipData(const EditTimeline& timeline, const std::string& id, HtmlMotionClipData data);
// Convenience wrappers over SetHtmlMotionClipData. An empty `value` removes a
// parameter override; an identity edit removes the element edit.
Result<EditTimeline> SetHtmlMotionParam(const EditTimeline& timeline, const std::string& id, const std::string& name, const std::string& value);
Result<EditTimeline> SetHtmlMotionElementEdit(const EditTimeline& timeline, const std::string& id, const MotionElementEdit& edit);
Result<EditTimeline> SetHtmlMotionCameraSlot(const EditTimeline& timeline, const std::string& id, bool show, const NormalizedRect2D& rect);
Result<EditTimeline> SetHtmlMotionAudio(const EditTimeline& timeline, const std::string& id, bool muted, double gain);

// Copies an image-slot replacement into <package>/html-motion/ with a
// collision-free name and returns the package-relative path
// ("html-motion/<name>"). A file already inside the package is referenced
// as-is without copying (outCreatedNew = false). A dry run never calls this.
// Only still images the engine serves (PNG / JPEG / WebP / GIF, verified by
// file header) of at most kHtmlMotionImageMaxBytes are accepted; the copy
// polls `cancelFlag` between 1 MiB chunks and removes the partial file when
// cancelled (ErrorCode::Cancelled).
Result<std::string> CopyHtmlMotionImageIntoPackage(
    const std::string& packageDirUtf8,
    const std::string& imagePathUtf8,
    bool* outCreatedNew = nullptr,
    const std::atomic<bool>* cancelFlag = nullptr);
// Package-relative path a --html-image value would get ("" when the file does
// not exist); resolves without copying (dry runs). Applies the same type /
// size check so a dry run reports what the real copy would reject.
Result<std::string> ResolveHtmlMotionPackageImagePath(
    const std::string& packageDirUtf8,
    const std::string& imagePathUtf8);

// Upper bound for one image-slot replacement (copied into the package).
constexpr uint64_t kHtmlMotionImageMaxBytes = 32ull * 1024ull * 1024ull;

// Locates the clip data of `id` (overlay or transition). `isTransition`
// receives true for a main-track Motion clip.
const HtmlMotionClipData* FindHtmlMotionClipData(const EditTimeline& timeline, const std::string& id, bool* isTransition = nullptr) noexcept;
// New clip data for a template (defaults filled in).
HtmlMotionClipData MakeHtmlMotionClipData(HtmlMotionTemplateId tpl);
// Human-readable template name for a clip ("章节开场" ...), or the raw id.
std::string HtmlMotionTemplateDisplayName(const std::string& templateId);

// ---------------------------------------------------------------------------
// Ripple remapping, validation & JSON persistence (used by edit_timeline.cpp)
// ---------------------------------------------------------------------------

void RemapHtmlMotionTrackIntervals(
    HtmlMotionTrack& track,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd = nullptr);

// Validates clip data against the template catalogue. `tag` prefixes messages.
std::vector<ErrorInfo> ValidateHtmlMotionClipData(const HtmlMotionClipData& data, const std::string& tag);
std::vector<ErrorInfo> ValidateHtmlMotionTrack(
    const HtmlMotionTrack& track,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& reservedIds);
// The template's duration ceiling (maxDurationSec) as a single problem: an
// error when `duration100ns` exceeds the ceiling of `data.templateId` (unknown
// templates and templates without a ceiling pass). Overlay cards and
// main-track transitions share it, so the edit operations, the timeline
// validation (JSON load / save) and the MCP tool apply the same rule.
ErrorInfo HtmlMotionTemplateMaxDurationProblem(const HtmlMotionClipData& data, int64_t duration100ns, const std::string& tag);

Result<HtmlMotionClipData> ParseHtmlMotionClipDataJson(const JsonValue& value, const char* what);
JsonValue HtmlMotionClipDataToJson(const HtmlMotionClipData& data);
Result<HtmlMotionTrack> ParseHtmlMotionTrackJson(const JsonValue& value);
JsonValue HtmlMotionTrackToJson(const HtmlMotionTrack& track);

std::string FormatHtmlMotionSummary(const EditTimeline& timeline);

} // namespace mortalsc
