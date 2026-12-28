#pragma once

#include "mortalsc/recording_events.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.7 Post-production Cursor, Spring Smoothing, Click Effects & Key Hints
// ---------------------------------------------------------------------------

enum class CursorSmoothPreset {
    Raw = 0,      // Original trajectory without smoothing
    Fast = 1,     // Light high-frequency de-jitter, fast response
    Moderate = 2, // Balanced smooth & responsive (default)
    Smooth = 3    // Cinematic silky glide
};

enum class CursorShapeOverride {
    Auto = 0,      // Restore recorded Windows cursor shape automatically
    Hidden = 1,    // Hide cursor completely
    Arrow = 2,     // Standard pointer arrow
    Hand = 3,      // Pointing hand
    IBeam = 4,     // Text I-Beam
    Cross = 5,     // Precision crosshair
    Grab = 6,      // Open/closed grab hand
    Forbidden = 7, // Not-allowed / forbidden circle-slash
    TouchDot = 8   // Translucent touch dot
};

enum class ResolvedCursorShape {
    None = 0,
    Arrow = 1,
    Hand = 2,
    IBeam = 3,
    Cross = 4,
    Grab = 5,
    Forbidden = 6,
    TouchDot = 7,
    Wait = 8,
    ResizeNS = 9,
    ResizeWE = 10,
    ResizeNWSE = 11,
    ResizeNESW = 12,
    Help = 13
};

enum class ClickEffectStyle {
    None = 0,
    Ripple = 1,     // Expanding anti-aliased ring
    SoftGlow = 2,   // Feathered radial glow bloom
    DoubleRing = 3, // Elastic dual concentric rings
    FocusFlash = 4  // Punchy focus halo + radial ticks
};

enum class KeyHintPosition {
    BottomCenter = 0,
    BottomLeft = 1,
    BottomRight = 2,
    TopCenter = 3
};

const char* ToString(CursorSmoothPreset preset) noexcept;
bool ParseCursorSmoothPreset(const std::string& text, CursorSmoothPreset& out) noexcept;

const char* ToString(CursorShapeOverride shape) noexcept;
bool ParseCursorShapeOverride(const std::string& text, CursorShapeOverride& out) noexcept;

const char* ToString(ResolvedCursorShape shape) noexcept;

const char* ToString(ClickEffectStyle style) noexcept;
bool ParseClickEffectStyle(const std::string& text, ClickEffectStyle& out) noexcept;

const char* ToString(KeyHintPosition pos) noexcept;
bool ParseKeyHintPosition(const std::string& text, KeyHintPosition& out) noexcept;

// Maps a recorded Win32 cursor shape ID (from recording_events.cpp) and a
// user override into a concrete vector cursor shape.
ResolvedCursorShape ResolveCursorShape(int32_t recordedShapeId, CursorShapeOverride overrideShape) noexcept;

// Color helpers for 0xRRGGBBAA packed colors. FormatRgbHex emits the compact
// "#RRGGBB" form for opaque colors and "#RRGGBBAA" when alpha != 0xFF so
// semi-transparent click colors survive manifest / AppConfig persistence.
std::string FormatRgbHex(uint32_t rgba);
bool ParseRgbHex(const std::string& text, uint32_t& outRgba) noexcept;

struct CompositorSettings {
    // Cursor settings
    bool cursorEnabled = true;
    CursorShapeOverride cursorShape = CursorShapeOverride::Auto;
    float cursorScale = 1.0f;             // 0.25 .. 6.0
    CursorSmoothPreset smoothPreset = CursorSmoothPreset::Moderate;
    bool idleHideEnabled = true;
    float idleHideTimeoutSec = 3.0f;      // 0.2 .. 8.0
    float idleFadeDurationSec = 0.35f;    // 0.05 .. 2.0
    bool motionTiltEnabled = true;        // velocity-driven natural inertia tilt
    bool clickBounceEnabled = true;       // press-down compression & release rebound

    // Click visual effects
    ClickEffectStyle clickEffect = ClickEffectStyle::Ripple;
    uint32_t clickColorRgba = 0xFF6B35FFu; // warm orange #FF6B35
    float clickOpacity = 0.85f;            // 0.0 .. 1.0
    float clickRadiusPx = 36.0f;           // 12.0 .. 160.0

    // Screen key-hint capsule overlay (only rendered when key events exist)
    bool keyHintsVisible = true;
    float keyHintFontSize = 18.0f;         // 12.0 .. 40.0
    float keyHintOpacity = 0.88f;          // 0.1 .. 1.0
    KeyHintPosition keyHintPosition = KeyHintPosition::BottomCenter;

    // Safety policy for legacy tracks whose screen video already has a baked
    // hardware cursor ("cursorMode":"baked"). Default false skips drawing a
    // second vector cursor to avoid double-cursor ghosting.
    bool forceCursorOnBakedTrack = false;
};

CompositorSettings SanitizeCompositorSettings(const CompositorSettings& in) noexcept;

// Maps virtual desktop physical coordinates from events/mouse.jsonl into
// output canvas pixel coordinates, honoring capture origin and aspect-fit.
struct CursorCoordinateMapper {
    int32_t captureOriginX = 0;
    int32_t captureOriginY = 0;
    uint32_t captureWidth = 0;
    uint32_t captureHeight = 0;
    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    bool preserveAspectRatio = true;

    void MapToCanvas(double screenX, double screenY, float& outX, float& outY) const noexcept;
};

// Strict JSONL parsers for v0.6/v0.7 event tracks.
// Key event parser strictly enforces privacy: never reads/returns typed text.
bool ParseMouseEventJsonLine(const std::string& line, MouseEventRecord& out);
bool ParseKeyEventJsonLine(const std::string& line, KeyEventRecord& out);

Result<std::vector<MouseEventRecord>> LoadMouseEventsJsonl(
    const std::string& pathUtf8,
    const std::atomic<bool>* cancelFlag = nullptr);

Result<std::vector<KeyEventRecord>> LoadKeyEventsJsonl(
    const std::string& pathUtf8,
    const std::atomic<bool>* cancelFlag = nullptr);

struct ClickEventAnchor {
    double timeSec = 0.0;
    float x = 0.0f;
    float y = 0.0f;
    std::string button; // "left", "right", "middle", "x1", "x2"
};

struct ActiveClickEffect {
    float x = 0.0f;
    float y = 0.0f;
    float progress = 0.0f; // 0.0 .. 1.0
    float radiusPx = 36.0f;
    float opacity = 0.85f;
    uint32_t colorRgba = 0xFF6B35FFu;
    ClickEffectStyle style = ClickEffectStyle::Ripple;
    bool isSecondaryButton = false; // true for right-click
};

struct EvaluatedCursorState {
    bool hasData = false;
    bool visible = false;
    float x = 0.0f;
    float y = 0.0f;
    float opacity = 0.0f;       // 0.0 .. 1.0 (includes idle fade)
    float scale = 1.0f;         // cursorScale * pressBounceScale
    float bounceScale = 1.0f;   // press/release bounce factor only
    float tiltDegrees = 0.0f;   // [-18, +18] velocity-driven inertia tilt
    float velocityXPxPerSec = 0.0f;
    float velocityYPxPerSec = 0.0f;
    bool buttonDown = false;
    ResolvedCursorShape shape = ResolvedCursorShape::None;
    std::vector<ActiveClickEffect> activeClicks;
};

// Precomputed 240 Hz trajectory with exact second-order critically-damped
// forward-backward zero-phase spring filtering and exact click-moment anchor
// pinning (0 px error at every click timestamp).
class ZeroPhaseSpringTrack {
public:
    static constexpr double kDefaultSampleRateHz = 240.0;
    static constexpr size_t kMaxSamples = 240u * 3600u * 2u; // cap at 2 hours @ 240 Hz (~13.8 MB)

    ErrorInfo Build(
        const std::vector<MouseEventRecord>& rawEvents,
        const CursorCoordinateMapper& mapper,
        CursorSmoothPreset preset,
        double durationSecHint = 0.0,
        const std::atomic<bool>* cancelFlag = nullptr);

    bool IsEmpty() const noexcept { return posX_.empty(); }
    size_t SampleCount() const noexcept { return posX_.size(); }
    double SampleRateHz() const noexcept { return sampleRateHz_; }
    double StartTimeSec() const noexcept { return startTimeSec_; }
    double EndTimeSec() const noexcept { return endTimeSec_; }
    CursorSmoothPreset Preset() const noexcept { return preset_; }
    const std::vector<ClickEventAnchor>& Clicks() const noexcept { return clicks_; }

    // Evaluates the filtered position (x, y) at an arbitrary timestamp.
    bool SamplePosition(double timeSec, float& outX, float& outY) const noexcept;

    // Evaluates full cursor visual state (position, tilt, bounce, idle fade,
    // shape, and active click effects) at timeSec.
    EvaluatedCursorState Evaluate(double timeSec, const CompositorSettings& settings) const;

    size_t EstimatedMemoryBytes() const noexcept;

private:
    struct StateKey {
        double timeSec = 0.0;
        int32_t shapeId = 1;
        bool visible = true;
        bool buttonDown = false;
        double lastActivitySec = 0.0;
        double lastPressSec = -10.0;
        double lastReleaseSec = -10.0;
    };

    double sampleRateHz_ = kDefaultSampleRateHz;
    double startTimeSec_ = 0.0;
    double endTimeSec_ = 0.0;
    CursorSmoothPreset preset_ = CursorSmoothPreset::Moderate;

    std::vector<float> posX_;
    std::vector<float> posY_;
    std::vector<ClickEventAnchor> clicks_;
    std::vector<StateKey> states_;
};

// Bounded-memory LRU cache for precomputed ZeroPhaseSpringTrack instances.
// Prevents UI stalls when scrubbing long recordings or toggling settings.
class CursorTrackCache {
public:
    explicit CursorTrackCache(size_t maxBytes = 32u * 1024u * 1024u);

    std::shared_ptr<const ZeroPhaseSpringTrack> GetOrBuild(
        const std::string& cacheKey,
        const std::vector<MouseEventRecord>& rawEvents,
        const CursorCoordinateMapper& mapper,
        CursorSmoothPreset preset,
        double durationSecHint,
        const std::atomic<bool>* cancelFlag,
        ErrorInfo* outError = nullptr);

    void Clear();
    size_t CurrentBytes() const noexcept;
    size_t EntryCount() const noexcept;
    size_t MaxBytes() const noexcept { return maxBytes_; }

private:
    struct Entry {
        std::string key;
        std::shared_ptr<const ZeroPhaseSpringTrack> track;
        size_t bytes = 0;
    };

    void EvictIfNeededLocked();

    size_t maxBytes_;
    mutable std::mutex mutex_;
    std::list<Entry> lru_;
    std::unordered_map<std::string, std::list<Entry>::iterator> map_;
    size_t totalBytes_ = 0;
};

// ---------------------------------------------------------------------------
// Screen Key-Hint Capsule Evaluator (privacy-safe: shortcuts + typing indicator)
// ---------------------------------------------------------------------------

struct ActiveKeyHint {
    bool isTypingIndicator = false;
    std::vector<std::string> keycaps; // e.g. {"Ctrl", "Shift", "S"}
    std::string displayLabel;         // e.g. "Ctrl + Shift + S" or "正在输入..."
    float opacity = 1.0f;             // 0.0 .. 1.0 (includes fade in/out & settings opacity)
    float scale = 1.0f;               // subtle pop-in scale
};

struct KeyHintRect {
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

KeyHintRect ComputeKeyHintPillRect(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    float pillWidth,
    float pillHeight,
    KeyHintPosition position,
    float marginPx = 28.0f) noexcept;

class KeyHintTrack {
public:
    void Build(const std::vector<KeyEventRecord>& events);
    bool IsEmpty() const noexcept { return items_.empty(); }
    size_t ItemCount() const noexcept { return items_.size(); }

    std::vector<ActiveKeyHint> Evaluate(double timeSec, const CompositorSettings& settings) const;

private:
    struct HintSpan {
        double startSec = 0.0;
        double endSec = 0.0;
        bool isTyping = false;
        std::vector<std::string> keycaps;
        std::string displayLabel;
    };

    std::vector<HintSpan> items_;
};

// Convenience helper for click effect duration by style.
double ClickEffectDurationSec(ClickEffectStyle style) noexcept;

} // namespace mortalsc
