#pragma once

#include "mortalsc/cursor_motion.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/timeline_export.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.14 idle background pre-render cache.
//
// While the editor is idle on AC power the long main-track clips (>= 10 s) are
// pre-rendered in <= 30 s chunks through the exact export pipeline (video
// only, compositor / motion / scene / visual / HTML motion included) into
// <UserProfile>\.mortalsc\cache\prerender\entries\<key>\{meta.json, segment.mp4}.
// An export whose video-affecting inputs match a chunk decodes the cached MP4
// and re-encodes it instead of composing every frame again; audio-only changes
// (gains, music, voice-over, synth, ducking, loudness) keep every entry valid
// because the key covers video inputs only.
//
// Every cache mutation is serialized by one process-wide mutex; renders run
// on a caller-owned low-priority thread, are cancellable through the usual
// cancel flag and are moved into place (segment.mp4) only after the export
// succeeded, so an interrupted run leaves nothing but render.mp4 /
// *.partial.mp4 residue that the next maintenance pass removes.
// ---------------------------------------------------------------------------

// Cache layout + key composition version (bump invalidates every entry).
constexpr const char* kPrerenderCacheFormatVersion = "1";
constexpr uint64_t kPrerenderCacheDefaultQuotaBytes = 2ull * 1024ull * 1024ull * 1024ull; // 2 GB
constexpr int64_t kPrerenderMinClipDuration100ns = 10LL * 10'000'000LL;    // 10 s
constexpr int64_t kPrerenderMaxSegmentDuration100ns = 30LL * 10'000'000LL; // 30 s chunks
constexpr uint32_t kPrerenderMinIdleMs = 8000;                              // editor idle

// Video-affecting render settings (what the export resolves for a request).
struct PrerenderRenderSettings {
    TimelineExportResolution resolution = TimelineExportResolution::Original;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 30;
    VideoCodec codec = VideoCodec::H264;
    TimelineExportQuality quality = TimelineExportQuality::High;
    uint32_t bitrateMbps = 0;         // resolved target bitrate (0 = default of the tier)
    bool includeCamera = true;
    bool disableMotion = false;
    CompositorSettings compositor{};  // effective (resolved + baked-cursor adjusted)
};

// Everything the key needs besides the timeline itself.
struct PrerenderKeyInputs {
    PrerenderRenderSettings settings;
    std::string packageDirUtf8;
    // Video-affecting files that are not media sources (events/mouse.jsonl,
    // events/keys.jsonl, HTML motion edit images ...): hashed by size + mtime.
    std::vector<std::string> extraFilesUtf8;
    // Free-form tokens for picture-affecting package state that is not part
    // of the timeline (baked cursor flag, capture metadata, camera track
    // path / PiP placement / mirror / sync ...).
    std::vector<std::string> extraTokens;
};

// Key inputs exactly as ExportEditTimelineToMp4 resolves them: the settings
// from the export estimate plus the effective compositor settings, the event
// files and the camera / screen track tokens of the manifest. The idle
// scheduler and the CLI build their keys with it so they equal the keys the
// export looks up.
PrerenderKeyInputs BuildPrerenderKeyInputs(
    const ProjectManifest& manifest,
    const std::string& packageDirUtf8,
    const TimelineExportOptions& opts,
    const TimelineExportEstimate& estimate,
    const CompositorSettings& effectiveCompositor,
    bool legacyCaptureMetadataMissing);

// One planned chunk of a long main-track clip.
struct PrerenderSegment {
    int64_t start100ns = 0;       // output clock, frame aligned
    int64_t duration100ns = 0;
    size_t clipIndex = 0;         // main-track clip the chunk belongs to
    std::string key;              // hex cache key (ComputePrerenderSegmentKey)
    std::string mp4PathUtf8;      // cached file when `cached`
    bool cached = false;
    uint64_t cachedBytes = 0;
    int64_t End100ns() const noexcept { return start100ns + duration100ns; }
};

// Cache root (<media cache dir>\prerender; honors MORTALSC_PROFILE_ROOT).
std::string GetPrerenderCacheDirUtf8();

// Chunks of the pre-renderable main-track Media clips (duration >= 10 s),
// cut at <= 30 s, starts aligned to the output frame grid of `fps`.
std::vector<PrerenderSegment> PlanPrerenderSegments(const EditTimeline& timeline, uint32_t fps);

// Hex key of the chunk [start100ns, start100ns + duration100ns). Covers the
// video-affecting inputs only: settings, clips + tracks intersecting the
// chunk, media file stamps of the involved sources, extra files / tokens.
std::string ComputePrerenderSegmentKey(
    const EditTimeline& timeline,
    const PrerenderKeyInputs& inputs,
    int64_t start100ns,
    int64_t duration100ns);

struct PrerenderCacheStats {
    uint64_t totalBytes = 0;      // segment.mp4 files
    uint64_t tempBytes = 0;       // render residue (interrupted renders) inside entry folders
    size_t entryCount = 0;        // entries with meta.json + segment.mp4
    size_t staleEntryCount = 0;   // entries whose segment.mp4 is missing
    uint64_t quotaBytes = kPrerenderCacheDefaultQuotaBytes;
    // Human-readable "x.x MB" style string for the settings page.
    std::string FormattedTotal() const;
};
std::string FormatPrerenderBytes(uint64_t bytes);

PrerenderCacheStats QueryPrerenderCacheStats();
// Removes every entry (and residue). `outRemovedBytes` receives the bytes freed.
ErrorInfo ClearPrerenderCache(uint64_t* outRemovedBytes = nullptr);
// Removes render residue (interrupted renders) and stale entries and evicts
// least-recently-used entries above the quota. Safe to call at any time.
ErrorInfo RunPrerenderCacheMaintenance(uint64_t* outRemovedBytes = nullptr);

// True when a cached chunk exists for the key: fills path / bytes and
// refreshes the entry's last-used stamp.
bool LookupPrerenderSegment(PrerenderSegment& segment);
// Moves a finished render (`renderPathUtf8`) into the entry folder of the
// key as segment.mp4 and writes meta.json.
ErrorInfo StorePrerenderSegment(
    const PrerenderSegment& segment,
    const std::string& renderPathUtf8,
    const PrerenderRenderSettings& settings);

// --- scheduler state -------------------------------------------------------
bool IsSystemOnAcPower();          // false on battery / unknown
uint32_t UserIdleMilliseconds();   // since the last keyboard / mouse input
struct PrerenderScheduleState {
    bool onAc = false;
    uint32_t idleMs = 0;
    bool busy = false;             // playing / exporting / recording (caller)
    bool CanStart() const noexcept { return onAc && !busy && idleMs >= kPrerenderMinIdleMs; }
};
PrerenderScheduleState QueryPrerenderScheduleState(bool busy);

// Renders one chunk through ExportEditTimelineToMp4 (range = chunk, video
// only, cache reuse off) into the entry folder and stores it. Media
// Foundation must be usable on the calling thread (the export starts it
// itself like every export).
struct PrerenderJobResult {
    bool success = false;
    bool cancelled = false;
    ErrorInfo error{};
    uint64_t bytes = 0;
    std::string pathUtf8;
};
PrerenderJobResult RenderPrerenderSegment(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const PrerenderKeyInputs& inputs,
    const PrerenderSegment& segment,
    const std::atomic<bool>* cancelFlag = nullptr,
    const std::function<void(double)>& progress = nullptr);

} // namespace mortalsc
