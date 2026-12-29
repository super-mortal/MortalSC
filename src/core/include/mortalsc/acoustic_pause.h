#pragma once

#include "mortalsc/edit_timeline.h"
#include "mortalsc/transcript_audio_source.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.13 Local Acoustic Silence & Breath-Pause Analysis + One-Click Tightening
//
// Pure C++20 deterministic analysis:
//   - 10 ms frame energy in dBFS (floor -120 dBFS).
//   - Adaptive noise-floor threshold (percentile noise floor + margin dB),
//     or explicit fixed dBFS threshold.
//   - Bridges short transient noise spikes <= maxTransientNoiseMs (default 20 ms)
//     inside silent pauses.
//   - Identifies silent pause groups >= minPauseDurationMs (default 350 ms).
//   - Summarizes detected pauses per media source and for the whole timeline.
//   - Plans & applies symmetric breath-margin tightening (2..4 frames kept on
//     both sides) via immutable RippleDeleteRange edits (undoable in 1 step).
// ---------------------------------------------------------------------------

constexpr uint32_t kAcousticDefaultFrameMs = 10;
constexpr uint32_t kAcousticDefaultMinPauseMs = 350;
constexpr uint32_t kAcousticDefaultMaxTransientNoiseMs = 20;
constexpr uint32_t kAcousticMinKeepFramesPerSide = 2;
constexpr uint32_t kAcousticMaxKeepFramesPerSide = 4;
constexpr uint32_t kAcousticDefaultKeepFramesPerSide = 3;

struct AcousticPauseConfig {
    uint32_t frameMs = kAcousticDefaultFrameMs;                         // [5..50], default 10 ms
    bool adaptiveThreshold = true;                                      // true: noiseFloor + noiseFloorMarginDb
    double noiseFloorMarginDb = 8.0;                                    // [0..30] dB above estimated floor
    double fixedThresholdDbfs = -40.0;                                  // [-90..-5] dBFS when !adaptiveThreshold
    double minAdaptiveThresholdDbfs = -58.0;                            // lower clamp of adaptive threshold
    double maxAdaptiveThresholdDbfs = -26.0;                            // upper clamp of adaptive threshold
    uint32_t minPauseDurationMs = kAcousticDefaultMinPauseMs;           // [150..10000], default 350 ms (0.35 s)
    uint32_t maxTransientNoiseMs = kAcousticDefaultMaxTransientNoiseMs; // [0..100], default 20 ms
    uint32_t keepFramesPerSide = kAcousticDefaultKeepFramesPerSide;     // [2..4] symmetric breath margin per side
    double referenceFps = 30.0;                                         // [1..240] frame rate for breath padding
    uint32_t minCutDurationMs = 20;                                     // minimum inner removable duration
};

struct AcousticFrameEnergy {
    int64_t start100ns = 0;
    int64_t end100ns = 0;
    double rms = 0.0;
    double dbfs = -120.0;
    bool silent = false;
};

struct DetectedPause {
    std::string id;
    int64_t start100ns = 0;
    int64_t end100ns = 0;
    int64_t duration100ns = 0;
    std::string sourceId;
    std::string clipId;
    double avgDbfs = -120.0;
    double minDbfs = -120.0;
    // Inner removable range [trimStart100ns, trimEnd100ns) after preserving
    // symmetric keepFramesPerSide padding on both sides.
    int64_t trimStart100ns = 0;
    int64_t trimEnd100ns = 0;
    int64_t reducibleDuration100ns = 0;
    bool selected = true;
};

struct SourcePauseSummary {
    std::string sourceId;
    std::string sourceName;
    size_t pauseCount = 0;
    int64_t totalPauseDuration100ns = 0;
    int64_t reducibleDuration100ns = 0;
};

struct AcousticPauseReport {
    uint32_t sampleRate = 16000;
    uint32_t frameMs = kAcousticDefaultFrameMs;
    double noiseFloorDbfs = -90.0;
    double effectiveThresholdDbfs = -40.0;
    int64_t totalDuration100ns = 0;
    int64_t padEachSide100ns = 0;
    uint64_t timelineFingerprint = 0; // Audio topology fingerprint of the analyzed EditTimeline (0 = standalone audio)
    std::vector<AcousticFrameEnergy> frames;
    std::vector<DetectedPause> pauses;
    std::vector<SourcePauseSummary> perSource;
    int64_t totalPauseDuration100ns = 0;
    int64_t totalReducibleDuration100ns = 0;
};

struct PauseTightenCut {
    std::string pauseId;
    int64_t start100ns = 0;
    int64_t end100ns = 0;
    int64_t removedDuration100ns = 0;
    int64_t padEachSide100ns = 0;
};

struct PauseTightenPlan {
    std::vector<PauseTightenCut> cuts; // sorted ascending by start100ns, non-overlapping
    int64_t totalRemoved100ns = 0;
    int64_t padEachSide100ns = 0;
    size_t affectedPauseCount = 0;
    size_t skippedFullSpanCount = 0;
    uint64_t timelineFingerprint = 0; // Must match ComputeTimelineAudioTopologyFingerprint(timeline) when applied
};

// Computes a deterministic fingerprint over the main timeline's audio-bearing topology
// (sources, clip order, source in/out ranges, speeds, durations). Editing subtitles alone
// does NOT change this fingerprint; any main-track edit (split/trim/delete/speed/undo/redo)
// changes it immediately so stale pause tighten plans are refused instead of mis-cutting.
uint64_t ComputeTimelineAudioTopologyFingerprint(const EditTimeline& timeline) noexcept;

struct PauseTightenApplyResult {
    EditTimeline timeline;
    size_t appliedCuts = 0;
    size_t skippedCuts = 0;
    int64_t actualRemoved100ns = 0;
};

ErrorInfo ValidateAcousticPauseConfig(const AcousticPauseConfig& config);

// Computes per-frame RMS and dBFS over mono float32 PCM samples (default 10 ms frames).
std::vector<AcousticFrameEnergy> Compute10msFrameEnergies(
    const std::vector<float>& samples,
    uint32_t sampleRate,
    uint32_t frameMs = kAcousticDefaultFrameMs);

// Symmetric breath padding duration in 100 ns units: round(keepFrames / fps * 1e7).
int64_t ComputeBreathPadding100ns(uint32_t keepFramesPerSide, double referenceFps) noexcept;

// Runs full local acoustic pause analysis on mono audio.
// When `timeline` is provided, annotates each pause with its sourceId/clipId
// and aggregates per-source statistics.
Result<AcousticPauseReport> AnalyzeAcousticPauses(
    const ExtractedMonoAudio& audio,
    const AcousticPauseConfig& config = {},
    const EditTimeline* timeline = nullptr);

// Builds a non-overlapping tightening cut plan with symmetric breath padding.
// If `selectedPauseIds` is non-null, only pauses whose id is in the list are tightened.
// Automatically avoids planning cuts that would shrink the timeline below kEditMinClipDuration100ns.
Result<PauseTightenPlan> PlanPauseTightenCuts(
    const AcousticPauseReport& report,
    const AcousticPauseConfig& config = {},
    const std::vector<std::string>* selectedPauseIds = nullptr);

// Applies a planned pause tightening atomically to an EditTimeline via
// RippleDeleteRange (from back to front so earlier timestamps stay valid),
// returning the new immutable timeline plus exact applied/skipped counts and actual removed duration.
Result<PauseTightenApplyResult> ApplyPauseTightenToTimelineDetailed(
    const EditTimeline& timeline,
    const PauseTightenPlan& plan);

// Convenience wrapper returning only the resulting EditTimeline.
Result<EditTimeline> ApplyPauseTightenToTimeline(
    const EditTimeline& timeline,
    const PauseTightenPlan& plan);

// End-to-end helper: extracts timeline audio via ITranscriptAudioSource (Phase 1
// default or v0.11 hook) and analyzes pauses.
Result<AcousticPauseReport> AnalyzeTimelineAcousticPauses(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    AudioExtractTrackScope scope = AudioExtractTrackScope::AutoPreferMic,
    const AcousticPauseConfig& config = {},
    ITranscriptAudioSource* customAudioSource = nullptr,
    const std::atomic<bool>* cancelFlag = nullptr);

} // namespace mortalsc
