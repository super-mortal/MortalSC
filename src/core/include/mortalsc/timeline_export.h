#pragma once

#include "mortalsc/config.h"
#include "mortalsc/cursor_motion.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.8 timeline export: renders the multi-clip edit timeline (whole timeline
// or a selected contiguous range) to a standard H.264/HEVC + AAC MP4.
//
// Decoding rule: the frame displayed at output time t is the decoded source
// frame with the greatest timestamp <= MapOutputTimeToClipSource(clip, t)
// ("floor"), so a 30 fps clip inside a 60 fps output repeats frames and a
// 60 fps clip inside a 30 fps output drops frames without ever drifting.
// Overlays (cursor / spring / click / key capsules) and the camera PiP are
// evaluated at the mapped *source* time of the primary screen clip, so they
// stay glued to the picture under split / speed / freeze.
// ---------------------------------------------------------------------------

enum class TimelineExportResolution { Original = 0, P1080 = 1, P1440 = 2, P2160 = 3 };
const char* ToString(TimelineExportResolution value) noexcept;
bool ParseTimelineExportResolution(const std::string& text, TimelineExportResolution& out) noexcept;

enum class TimelineExportQuality { Compact = 0, High = 1, Master = 2 };
const char* ToString(TimelineExportQuality value) noexcept;
bool ParseTimelineExportQuality(const std::string& text, TimelineExportQuality& out) noexcept;
// Compact -> QualityPreset::Low (+HEVC space-saving bitrate), High -> High, Master -> Master.
QualityPreset ToQualityPreset(TimelineExportQuality value) noexcept;
// Human-readable tier label used by CLI output ("体积优先" / "高质量" / "极致").
const char* TimelineExportQualityLabel(TimelineExportQuality value) noexcept;

// Accepts "h264" / "h.264" / "avc" and "hevc" / "h265" / "h.265" (case-insensitive).
bool ParseVideoCodec(const std::string& text, VideoCodec& out) noexcept;

struct TimelineExportOptions {
    // Output range on the edit timeline clock (100 ns). rangeEnd100ns < 0
    // means "to the end of the timeline"; rangeStart100ns == 0 together with
    // that exports the whole timeline.
    int64_t rangeStart100ns = 0;
    int64_t rangeEnd100ns = -1;
    TimelineExportResolution resolution = TimelineExportResolution::Original;
    uint32_t fps = 30; // 30 or 60
    VideoCodec codec = VideoCodec::H264;
    TimelineExportQuality quality = TimelineExportQuality::High;
    uint32_t bitrateMbpsOverride = 0; // 0 = automatic from quality / size / fps
    bool includeAudio = true;
    bool includeCamera = true;
    // v0.9: render the camera-motion track (Auto-Zoom, 3D, opening). true
    // forces the v0.8 look (motion clips are ignored) for A/B comparison.
    bool disableMotion = false;
    // Optional v0.7 compositor override (same semantics as ProjectExportOptions).
    bool useCompositorOverride = false;
    CompositorSettings compositorOverride{};
    const std::atomic<bool>* cancelFlag = nullptr;
    std::function<void(double)> progressCallback;
    std::string tempFileTag;
    // Only compute sizes / bitrate / estimated file size; no media is opened
    // and no file is written.
    bool estimateOnly = false;
    // v0.14: reuse the idle pre-render cache (prerender_cache.h) for long
    // main-track clips whose video-affecting inputs match a cached chunk; the
    // chunk is decoded and re-encoded instead of composed again. Off by
    // default; the lossless v0.7 fast path still takes precedence when the
    // project is eligible for it (byte-compatible outputs stay intact).
    bool usePrerenderCache = false;
};

struct TimelineExportEstimate {
    int64_t duration100ns = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 30;
    VideoCodec codec = VideoCodec::H264;
    TimelineExportQuality quality = TimelineExportQuality::High;
    uint32_t videoBitrateMbps = 0;
    uint32_t audioKbps = 0;
    uint64_t estimatedSizeBytes = 0;
    bool hevcSpaceSaving = false;
    // v0.10 codec dimension policy diagnostics (H.264 auto-clamps > 4096px; HEVC preserves native).
    bool clampedForCodec = false;
    uint32_t rawCanvasWidth = 0;
    uint32_t rawCanvasHeight = 0;
};

struct TimelineExportResult {
    bool success = false;
    bool cancelled = false;
    ErrorInfo error{};
    std::string outputPath;
    uint64_t fileSizeBytes = 0;
    // True when the request matched the v0.7 single-segment export exactly
    // (one whole 1x primary clip, Original, source fps, H.264, High) and was
    // delegated to ExportProjectToMp4 (byte-identical to v0.7 output).
    bool usedFastPath = false;
    bool compositorApplied = false;
    // v0.9 camera motion: frames that went through the GPU warp, the quality
    // tier used (supersampling / max sub-frames) and whether the opening
    // poster decal was captured.
    bool motionApplied = false;
    uint64_t motionFrames = 0;
    int motionSupersample = 1;
    int motionMaxSubframes = 1;
    bool posterCaptured = false;
    // v0.10 scene composition diagnostics
    bool sceneApplied = false;
    // v0.12: privacy / overlay / sticker track rendered (implies sceneApplied pipeline).
    bool visualApplied = false;
    bool clampedForCodec = false;
    // v0.13 subtitle composition diagnostics
    bool subtitlesApplied = false;
    uint64_t subtitleFrames = 0;
    TimelineExportEstimate estimate{};
    uint64_t videoFramesWritten = 0;
    uint64_t audioFramesWritten = 0;
    // v0.11 audio pipeline diagnostics (same engine as the .m4a export and
    // the editor preview): voice ducking / loudness normalization applied,
    // the static loudness gain and the measured (pre-gain) integrated
    // loudness, and whether the gain came from the loudness cache.
    bool audioDuckingApplied = false;
    bool audioLoudnessApplied = false;
    double audioLoudnessGainDb = 0.0;
    double audioIntegratedLufs = -70.0;
    bool audioLoudnessFromCache = false;
    // v0.14 HTML motion: template layers were rendered through the WebView2
    // engine (implies the scene pipeline), and how many frames carried one.
    bool htmlApplied = false;
    uint64_t htmlFrames = 0;
    // v0.14 pre-render cache: chunks decoded from the idle cache and
    // re-encoded instead of being composed again.
    uint32_t prerenderSegmentsUsed = 0;
    uint64_t prerenderFrames = 0;
    std::vector<std::string> warnings;
};

// v0.11 audio-only export (.m4a: AAC-LC 48 kHz stereo in an MP4 container).
struct TimelineAudioExportResult {
    bool success = false;
    bool cancelled = false;
    ErrorInfo error{};
    std::string outputPath;
    uint64_t fileSizeBytes = 0;
    uint32_t audioKbps = 0;
    int64_t duration100ns = 0;
    uint64_t audioFramesWritten = 0;
    bool audioDuckingApplied = false;
    bool audioLoudnessApplied = false;
    double audioLoudnessGainDb = 0.0;
    double audioIntegratedLufs = -70.0;
    bool audioLoudnessFromCache = false;
    std::vector<std::string> warnings;
};

struct TimelineExportRange {
    int64_t start100ns = 0;
    int64_t end100ns = 0;
    int64_t Duration100ns() const noexcept { return end100ns - start100ns; }
};

// Validates option fields (fps, range, bitrate) against the timeline. Returns
// the first problem found (Ok() when valid).
ErrorInfo ValidateTimelineExportOptions(const TimelineExportOptions& options, const EditTimeline& timeline);

// Effective [start, end) range on the output clock (clamped to the timeline).
// Returns an empty range for invalid options.
TimelineExportRange ResolveTimelineExportRange(const EditTimeline& timeline, const TimelineExportOptions& options) noexcept;

// Output frame size for the given primary source size and resolution preset.
// Original -> the primary source size (even-aligned; 1920x1080 when unknown).
// A preset -> the preset box itself (1920x1080 / 2560x1440 / 3840x2160), the
// same convention as the v0.7 ResolveOutputDimensions: every clip is fitted
// inside the box (letterbox / pillarbox) by the renderer.
Dimensions ResolveTimelineExportDimensions(
    uint32_t primaryWidth,
    uint32_t primaryHeight,
    TimelineExportResolution resolution) noexcept;

// v0.10: resolves timeline canvas dimensions incorporating aspect preset,
// padding expansion, export resolution tier, and codec 4096px policy.
ResolvedCanvasDimensions ResolveTimelineExportCanvasDimensions(
    const EditTimeline& timeline,
    uint32_t primaryWidth,
    uint32_t primaryHeight,
    TimelineExportResolution resolution,
    VideoCodec codec) noexcept;

// Pure size estimate (no I/O). When primaryWidth/Height are 0 the first
// source's probed dimensions (or 1920x1080 as a last resort) are used.
Result<TimelineExportEstimate> EstimateTimelineExport(
    const EditTimeline& timeline,
    const TimelineExportOptions& options,
    uint32_t primaryWidth = 0,
    uint32_t primaryHeight = 0);

// Resolution preset box (1920x1080, 2560x1440, 3840x2160); Original returns {0, 0}.
Dimensions TimelineExportResolutionBox(TimelineExportResolution resolution) noexcept;

// Destination rect (canvas pixels) of the letterboxed picture of a source of
// the given size inside an output frame: aspect-fit, even-aligned, centred,
// never below 2x2. This is the exact rule the exporter and the preview apply
// per frame; exposed so the Auto-Zoom focus anchors (source-normalized) are
// derived from the same geometry the rendered frames use.
FittedRect TimelineExportLetterboxRect(
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    uint32_t outputWidth,
    uint32_t outputHeight) noexcept;

// Exports the timeline of the .mortalsc package at packageDirUtf8.
TimelineExportResult ExportEditTimelineToMp4(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const std::string& outputPathUtf8,
    const TimelineExportOptions* options = nullptr);

// True when the request reduces to the v0.7 single-segment export (used by
// ExportEditTimelineToMp4 to delegate; exposed for tests / CLI hints).
bool IsTimelineExportFastPathEligible(
    const EditTimeline& timeline,
    const TimelineExportOptions& options,
    uint32_t primaryFpsNum,
    uint32_t primaryFpsDen) noexcept;

// ---------------------------------------------------------------------------
// v0.11 audio: whole-timeline analysis (editor background) and the
// audio-only export. Both run the exact mix chain of ExportEditTimelineToMp4,
// so preview, MP4 and .m4a are sample-identical for the same timeline.
// ---------------------------------------------------------------------------

// Result of one analysis pass over the whole timeline: the voice-ducking
// envelope (per 512-frame block, blocks + 1 entries) and the static EBU R128
// loudness gain (served from the loudness cache under
// %USERPROFILE%\.mortalsc\cache\loudness when the fingerprint matches).
struct TimelineAudioAnalysis {
    bool success = false;
    bool cancelled = false;
    ErrorInfo error{};
    int64_t totalFrames = 0;
    bool duckingApplied = false;
    std::vector<float> duckEnvelope;
    bool loudnessApplied = false;
    bool loudnessFromCache = false;
    double loudnessGainDb = 0.0;
    double integratedLufs = -70.0;
    double momentaryMaxLufs = -70.0;
    double shortTermMaxLufs = -70.0;
    double samplePeakDbfs = -120.0;
    bool gated = false;
    std::vector<std::string> warnings;
};

// Analyzes the timeline's audio (package at packageDirUtf8). Starts Media
// Foundation on the calling thread, so it can run on a background thread.
// `measureLoudness` also measures the EBU R128 loudness when normalization
// is disabled (for display); the gain is only applied while it is enabled.
TimelineAudioAnalysis AnalyzeTimelineAudioMix(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const std::atomic<bool>* cancelFlag = nullptr,
    bool measureLoudness = false);

// Loads the output-clock keyboard / mouse event tracks of a package for the
// sound synth: the tracks named by the manifest (events/keys.jsonl,
// events/mouse.jsonl by default), missing files yield no events, a disabled
// track yields none. Shared by the exports and the editor session.
// `cancelled` (optional) is set when the cancel flag interrupted a load.
void LoadTimelineSynthEventTracks(
    const ProjectManifest& manifest,
    const std::string& packageDirUtf8,
    const std::atomic<bool>* cancelFlag,
    std::vector<KeyEventRecord>& keyEvents,
    std::vector<MouseEventRecord>& mouseEvents,
    bool* cancelled = nullptr);

// Exports the timeline's mix (whole timeline or `options` range) to an
// AAC-LC .m4a file. Video-related option fields are ignored; `includeAudio`
// false is treated as true (there is nothing else to export).
TimelineAudioExportResult ExportEditTimelineToM4a(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const std::string& outputPathUtf8,
    const TimelineExportOptions* options = nullptr);

} // namespace mortalsc
