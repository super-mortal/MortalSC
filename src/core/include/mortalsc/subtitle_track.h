#pragma once

#include "mortalsc/json_lite.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace mortalsc {

struct DetectedPause;
struct EditTimeline;

// ---------------------------------------------------------------------------
// v0.13 Bilingual Subtitle Track, Style Inspector Model, Semantic Split Hints,
// Standard .srt Import/Export, Entrance Animations + holdToNext, and Timeline
// Ripple Remapping.
//
// Everything is a plain value object; all edits return a new immutable
// EditTimeline for single-step EditHistory undo/redo. Preview and export
// evaluate the exact same EvaluateSubtitleFrame() state and render via
// SharedFrameCompositor (Direct2D + DirectWrite, system/local fonts only).
// ---------------------------------------------------------------------------

constexpr int64_t kSubtitleMinCueDuration100ns = 50LL * 10'000LL;        // 50 ms
constexpr int64_t kSubtitleMaxCueDuration100ns = 3600LL * 10'000'000LL;  // 1 hour
constexpr int64_t kSubtitleDefaultAnimIn100ns = 180LL * 10'000LL;        // 180 ms
constexpr int64_t kSubtitleMaxAnimIn100ns = 1500LL * 10'000LL;           // 1500 ms
constexpr int64_t kSubtitleDefaultMaxHoldGap100ns = 3LL * 10'000'000LL;  // 3.0 s

enum class SubtitleAnimationStyle {
    None = 0,
    FadeIn = 1,
    SlideUp = 2,
    Pop = 3,
    Typewriter = 4
};

const char* ToString(SubtitleAnimationStyle style) noexcept;
bool ParseSubtitleAnimationStyle(const std::string& text, SubtitleAnimationStyle& out) noexcept;

enum class SubtitleBilingualMode {
    PrimaryOnly = 0,
    SecondaryOnly = 1,
    BilingualStack = 2 // Primary line above secondary line
};

const char* ToString(SubtitleBilingualMode mode) noexcept;
bool ParseSubtitleBilingualMode(const std::string& text, SubtitleBilingualMode& out) noexcept;

enum class SrtLanguageSlot {
    Primary = 0,
    Secondary = 1,
    Bilingual = 2
};

const char* ToString(SrtLanguageSlot slot) noexcept;
bool ParseSrtLanguageSlot(const std::string& text, SrtLanguageSlot& out) noexcept;

struct SubtitleStyle {
    double fontSizeScale = 1.0;                                 // [0.5, 2.5], proportional to canvas height
    double bottomMarginRatio = 0.06;                            // [0.01, 0.45], fraction of canvas height
    std::string primaryColorHex = "#FFFFFF";                    // #RRGGBB or #RRGGBBAA
    std::string secondaryColorHex = "#E2E8F0";                  // #RRGGBB or #RRGGBBAA
    std::string backdropColorHex = "#0B0E14";                   // #RRGGBB or #RRGGBBAA
    double backdropOpacity = 0.68;                              // [0.0, 1.0]
    std::string fontFamily = "Microsoft YaHei UI";              // Any local Windows font family
    bool bold = false;
    SubtitleBilingualMode bilingualMode = SubtitleBilingualMode::BilingualStack;
    bool showPrimary = true;
    bool showSecondary = true;
    SubtitleAnimationStyle animation = SubtitleAnimationStyle::FadeIn;
    int64_t animationIn100ns = kSubtitleDefaultAnimIn100ns;     // [0, 1500 ms]
    bool holdToNext = false;                                    // Keep cue visible until next cue starts
    int64_t maxHoldGap100ns = kSubtitleDefaultMaxHoldGap100ns;  // 0 = hold unconditionally until next cue
};

struct SubtitleWordTiming {
    std::string text;
    int64_t start100ns = 0;
    int64_t end100ns = 0;
    float confidence = 1.0f;
};

struct SubtitleCue {
    std::string id;
    int64_t start100ns = 0;
    int64_t end100ns = 0;
    std::string primaryText;
    std::string secondaryText;
    std::vector<SubtitleWordTiming> words; // Optional word-level timestamps
    bool locked = false;
    int srtIndex = 0; // Optional original positive SRT sequence number (0 = auto-assign on export)

    int64_t Duration100ns() const noexcept { return end100ns > start100ns ? (end100ns - start100ns) : 0; }
};

struct SubtitleTrack {
    bool enabled = true;
    SubtitleStyle style{};
    std::string primaryLanguage = "zh-CN";
    std::string secondaryLanguage = "en-US";
    std::vector<SubtitleCue> cues; // Sorted by start100ns, non-overlapping

    const SubtitleCue* FindCue(const std::string& id) const noexcept;
    void Sort() noexcept;
};

bool IsSubtitleStyleDefault(const SubtitleStyle& style) noexcept;
bool IsSubtitleTrackIdentity(const SubtitleTrack& track) noexcept;
ErrorInfo ValidateSubtitleStyle(const SubtitleStyle& style);
bool IsValidHexColor(const std::string& hex) noexcept;

// ---------------------------------------------------------------------------
// Per-frame subtitle evaluation (shared identically by preview & export)
// ---------------------------------------------------------------------------

struct EvaluatedSubtitleFrame {
    bool visible = false;
    std::string cueId;
    std::string primaryText;
    std::string secondaryText;
    double opacity = 1.0;        // [0, 1]
    double offsetYPxAt1080 = 0.0; // Positive shifts downward (e.g. SlideUp entrance)
    double scale = 1.0;          // Pop entrance scale multiplier
    bool heldUntilNext = false;
    SubtitleStyle style{};
};

EvaluatedSubtitleFrame EvaluateSubtitleFrame(
    const SubtitleTrack& track,
    int64_t timeline100ns);

// UTF-8 safe prefix slicing (counts Unicode codepoints, never splits a multi-byte char).
size_t CountUtf8Codepoints(const std::string& utf8) noexcept;
std::string SliceUtf8Codepoints(const std::string& utf8, size_t maxCodepoints);

// ---------------------------------------------------------------------------
// Proofreading diagnostics & semantic split hints
// ---------------------------------------------------------------------------

struct SubtitleCueDiagnostic {
    std::string cueId;
    bool overlongPrimary = false;
    bool overlongSecondary = false;
    bool abnormalPunctuation = false;
    size_t primaryVisualUnits = 0;   // CJK = 2 units, ASCII = 1 unit
    size_t secondaryVisualUnits = 0;
    bool canSemanticSplit = false;
    std::string message;
};

SubtitleCueDiagnostic AnalyzeSubtitleCueDiagnostic(const SubtitleCue& cue);
std::vector<SubtitleCueDiagnostic> AnalyzeSubtitleTrackDiagnostics(const SubtitleTrack& track);

struct SemanticSplitSuggestion {
    bool valid = false;
    int64_t splitTime100ns = 0;
    std::string leftPrimary;
    std::string rightPrimary;
    std::string leftSecondary;
    std::string rightSecondary;
    std::string reason;
};

SemanticSplitSuggestion SuggestSemanticSplit(const SubtitleCue& cue);

// ---------------------------------------------------------------------------
// Standard .srt import / export (BOM / CRLF / bilingual / precision)
// ---------------------------------------------------------------------------

struct SrtParseOptions {
    SrtLanguageSlot slot = SrtLanguageSlot::Bilingual;
};

struct SrtSerializeOptions {
    SrtLanguageSlot slot = SrtLanguageSlot::Bilingual;
    bool includeUtf8Bom = true;
    bool useCrlf = true;
};

Result<std::vector<SubtitleCue>> ParseSrtText(
    const std::string& srtText,
    const SrtParseOptions& options = {});

Result<std::vector<SubtitleCue>> LoadSrtFile(
    const std::string& pathUtf8,
    const SrtParseOptions& options = {});

std::string SerializeSrtText(
    const std::vector<SubtitleCue>& cues,
    const SrtSerializeOptions& options = {});

ErrorInfo ExportSrtFile(
    const std::vector<SubtitleCue>& cues,
    const std::string& pathUtf8,
    const SrtSerializeOptions& options = {});

// ---------------------------------------------------------------------------
// Local Windows system font enumeration (DirectWrite, zero bundled fonts)
// ---------------------------------------------------------------------------

std::vector<std::string> EnumerateSystemFontFamilies();

// ---------------------------------------------------------------------------
// Immutable EditTimeline subtitle operations (undo/redo friendly)
// ---------------------------------------------------------------------------

Result<EditTimeline> SetTimelineSubtitleEnabled(const EditTimeline& timeline, bool enabled);
Result<EditTimeline> SetTimelineSubtitleStyle(const EditTimeline& timeline, const SubtitleStyle& style);
Result<EditTimeline> AddTimelineSubtitleCue(const EditTimeline& timeline, SubtitleCue cue);
Result<EditTimeline> SetTimelineSubtitleCueLocked(
    const EditTimeline& timeline,
    const std::string& cueId,
    bool locked);
Result<EditTimeline> UpdateTimelineSubtitleCue(const EditTimeline& timeline, const SubtitleCue& cue);
Result<EditTimeline> MoveOrTrimTimelineSubtitleCue(
    const EditTimeline& timeline,
    const std::string& cueId,
    int64_t newStart100ns,
    int64_t newEnd100ns);
Result<EditTimeline> RemoveTimelineSubtitleCue(const EditTimeline& timeline, const std::string& cueId);
Result<EditTimeline> SplitTimelineSubtitleCue(
    const EditTimeline& timeline,
    const std::string& cueId,
    int64_t explicitSplit100ns = -1);
Result<EditTimeline> ReplaceTimelineSubtitleCues(
    const EditTimeline& timeline,
    std::vector<SubtitleCue> cues);
Result<EditTimeline> ImportSrtIntoTimeline(
    const EditTimeline& timeline,
    const std::string& srtPathUtf8,
    SrtLanguageSlot slot = SrtLanguageSlot::Bilingual);
Result<EditTimeline> SnapTimelineSubtitleCueToSilence(
    const EditTimeline& timeline,
    const std::string& cueId,
    const std::vector<DetectedPause>& pauses,
    int64_t breathPad100ns = 100LL * 10'000LL);

// ---------------------------------------------------------------------------
// Ripple remapping, validation & JSON persistence (used by edit_timeline.cpp)
// ---------------------------------------------------------------------------

void RemapSubtitleTrackIntervals(
    SubtitleTrack& track,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd = nullptr);

std::vector<ErrorInfo> ValidateSubtitleTrack(
    const SubtitleTrack& track,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& reservedIds);

Result<SubtitleTrack> ParseSubtitleTrackJson(const JsonValue& value);
JsonValue SubtitleTrackToJson(const SubtitleTrack& track);

std::string FormatSubtitleSummary(const SubtitleTrack& track);

} // namespace mortalsc
