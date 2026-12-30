#include "mortalsc/timeline_export.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/audio_file_reader.h"
#include "mortalsc/audio_loudness_cache.h"
#include "mortalsc/audio_mix_engine.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/html_motion_engine.h"
#include "mortalsc/mp4_duration.h"
#include "mortalsc/prerender_cache.h"
#include "mortalsc/project.h"
#include "mortalsc/wav_writer.h"
#include "export_shared.h"
#include "mf_scope.h"
#include "motion_pipeline.h"
#include "nv12_normalize.h"
#include "scene_pipeline.h"
#include "source_video_reader.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

using export_detail::kHnsPerSecond;
using export_detail::kOutAudioSampleRate;
using export_detail::kOutAudioChannels;
using export_detail::kOutAudioBitsPerSample;
using export_detail::kOutAudioBlockAlign;
using export_detail::BuildNv12SampleFromBuffer;
using export_detail::BuildPcmSample;
using export_detail::CameraFrameReader;
using export_detail::ExportSink;
using export_detail::ExportVideoCodec;
using export_detail::FillNv12Black;
using export_detail::ResolveExportOutputPath;
using export_detail::ScaleNv12Letterbox;
using export_detail::SourceVideoReader;
using export_detail::TryCreateAudioOnlySink;
using export_detail::TryCreateExportSink;
using export_detail::VideoStreamSpec;

constexpr uint32_t kTimelineExportAudioKbps = 192;
constexpr uint32_t kMaxExportBitrateMbps = 200;
constexpr uint32_t kAudioChunkFrames = 960;

std::string LowerAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

CameraPosition ParsePipPosition(const std::string& s) {
    if (s == "bottom_left") return CameraPosition::BottomLeft;
    if (s == "top_right") return CameraPosition::TopRight;
    if (s == "top_left") return CameraPosition::TopLeft;
    return CameraPosition::BottomRight;
}

CameraSizePreset ParsePipSize(const std::string& s) {
    if (s == "small") return CameraSizePreset::Small;
    if (s == "large") return CameraSizePreset::Large;
    return CameraSizePreset::Medium;
}

// Exact output-clock timestamps: round(frame * 1e7 / fps) computed per frame
// (never accumulated), so markers / events / audio stay drift-free.
int64_t OutputFrameTimeStamp100ns(uint64_t frameIndex, uint32_t fps) {
    return static_cast<int64_t>(
        (frameIndex * static_cast<uint64_t>(kHnsPerSecond) + fps / 2u) / std::max(1u, fps));
}

int64_t OutputAudioChunkTimeStamp100ns(uint64_t framesFed) {
    return static_cast<int64_t>((framesFed * static_cast<uint64_t>(kHnsPerSecond)) / kOutAudioSampleRate);
}

int64_t OutputSampleTime100ns(uint32_t sampleIndex, int64_t chunkStart100ns) {
    return chunkStart100ns + static_cast<int64_t>(
        (static_cast<uint64_t>(sampleIndex) * static_cast<uint64_t>(kHnsPerSecond) + kOutAudioSampleRate / 2u) /
        kOutAudioSampleRate);
}

// v0.14 pre-render chunk lookup by frame index. A chunk is written by this
// exporter on the output frame grid, so its frame `frameIndex` carries the
// timestamp firstFrameTs100ns + OutputFrameTimeStamp100ns(frameIndex). The
// anchor is the chunk's first presentation timestamp rather than 0: encoders
// that emit B-frames (the software H.264 MFT on machines without a hardware
// encoder) start the stream one frame after zero and the MP4 sink stores no
// edit list for that, so the floor rule applied from 0 would hand out frame
// frameIndex - 1 (the first frame twice). Apart from the anchor the FrameAt
// floor / seek / hold rules apply unchanged.
const std::vector<uint8_t>* PrerenderChunkFrameAt(
    SourceVideoReader& rd, int64_t firstFrameTs100ns, uint64_t frameIndex, uint32_t fps) {
    const int64_t gridTs = OutputFrameTimeStamp100ns(frameIndex, fps);
    const int64_t halfFrame = std::max<int64_t>(
        1, (OutputFrameTimeStamp100ns(frameIndex + 1u, fps) - gridTs) / 2);
    // Half a frame of slack on both sides: the frame nearest to the grid time
    // is the one wanted, however the container rounded its timestamps.
    const int64_t target = firstFrameTs100ns + gridTs + halfFrame;
    if (rd.readerNeedsSeek || (rd.haveCurrent && target < rd.currentTs) ||
        (rd.haveNext && rd.haveCurrent && target - rd.nextTs > export_detail::kVideoSeekGapThreshold100ns)) {
        // FrameAt() would seek straight to `target` and reach the first sample
        // at or after it (frameIndex + 1); seek half a frame early so the floor
        // rule lands on frameIndex itself after decoding forward.
        rd.Seek(std::max<int64_t>(0, firstFrameTs100ns + gridTs - halfFrame));
    }
    return rd.FrameAt(target);
}

std::string JoinErrors(const std::vector<ErrorInfo>& errors, size_t maxItems = 5) {
    std::string joined;
    for (size_t i = 0; i < errors.size() && i < maxItems; ++i) {
        if (i) joined += "；";
        joined += errors[i].message;
    }
    if (errors.size() > maxItems) joined += "…";
    return joined;
}

// Per-source video decoder (SourceVideoReader) lives in source_video_reader.h so
// the editor preview (timeline_preview.cpp) applies the identical floor rule.

// ---------------------------------------------------------------------------
// Export plan & audio mixer
// ---------------------------------------------------------------------------

struct ExportSegment {
    int clipIndex = -1;
    int sourceIndex = -1; // index into plan.sources (-1 for Black / Motion)
    EditClipKind kind = EditClipKind::Black;
    int64_t outStart100ns = 0;
    int64_t outEnd100ns = 0;
    int64_t srcStart100ns = 0;
    const EditClip* clip = nullptr;
    // v0.14 pre-render cache: frames of this sub-segment come ready-made
    // from a cached chunk (index into the prerender readers, chunk start on
    // the output clock); nothing is composed for them. sourceIndex stays
    // the live source so a chunk that fails to open falls back to a live
    // render of the same clip.
    bool prerendered = false;
    int prerenderIndex = -1;
    int64_t prerenderChunkStart100ns = 0;
    // Presentation timestamp of the chunk's frame 0 (0 for most encoders, one
    // frame later for B-frame encoders; see PrerenderChunkFrameAt).
    int64_t prerenderChunkFirstFrameTs100ns = 0;
    std::string prerenderPathUtf8;
};

// ---------------------------------------------------------------------------
// v0.11 audio pipeline: one AudioMixEngine per export over the package buses
// (system + microphone mapped exactly like the picture) and the imported clip
// sources, opened on the whole timeline clock. Frames are addressed
// absolutely (48 kHz), so a range export renders the same samples the
// whole-timeline export produces for the same moments, and the pre-analysis
// (ducking envelope, loudness gain served from the cache when possible) runs
// once per pipeline. Media Foundation must be running on the calling thread.
// ---------------------------------------------------------------------------

struct TimelineAudioPipeline {
    AudioMixEngine engine;
    PackageAudioBusSource buses;
    std::shared_ptr<AudioSourceSet> sources;
    bool cancelled = false;
    bool loudnessFromCache = false;
    bool loudnessMeasured = false;
    std::string loudnessCacheKey;

    // Sound-synth onsets on the output clock (shared with the editor
    // session: events on removed content are silent, like the overlays).
    static std::vector<SynthEvent> CollectSynthEvents(
        const EditTimeline& timeline,
        const std::vector<KeyEventRecord>& keyEvents,
        const std::vector<MouseEventRecord>& mouseEvents) {
        return BuildTimelineSynthEvents(timeline, keyEvents, mouseEvents);
    }

    // Opens every source and runs the pre-analysis when ducking or loudness
    // needs it. Sets `cancelled` (and returns ErrorCode::Cancelled) instead
    // of an error when the cancel flag fired.
    ErrorInfo Open(
        const EditTimeline& timeline,
        const ProjectManifest& manifest,
        const std::string& packageDirUtf8,
        const std::vector<KeyEventRecord>& keyEvents,
        const std::vector<MouseEventRecord>& mouseEvents,
        std::vector<std::string>* warnings,
        const std::atomic<bool>* cancelFlag,
        bool measureAlways = false) {
        sources = OpenTimelineAudioSources(timeline.audio, packageDirUtf8, cancelFlag);
        if (warnings) {
            for (auto& w : sources->warnings) warnings->push_back(w);
        }
        if (sources->cancelled) {
            cancelled = true;
            return ErrorInfo::Make(ErrorCode::Cancelled, "音频分析已取消。");
        }
        ErrorInfo err = engine.Open(
            timeline.audio, timeline.Duration100ns(), sources->resolver,
            CollectSynthEvents(timeline, keyEvents, mouseEvents));
        if (!err.Ok()) return err;
        if (warnings) {
            for (auto& w : engine.warnings()) warnings->push_back(w);
        }
        buses.Open(timeline, manifest, packageDirUtf8, warnings);
        const bool needDuck = timeline.audio.ducking.enabled;
        // measureAlways: measure for display even when normalization is off
        // (the gain is only applied while track.loudness.enabled).
        bool measure = timeline.audio.loudness.enabled || measureAlways;
        if (!needDuck && !measure) return ErrorInfo::Success();
        if (measure) {
            std::vector<std::string> files = CollectTimelineAudioFingerprintFiles(timeline, manifest, packageDirUtf8);
            loudnessCacheKey = BuildTimelineLoudnessCacheKey(timeline, packageDirUtf8, files);
            LoudnessCacheEntry entry;
            if (TryReadLoudnessCache(loudnessCacheKey, timeline.audio.loudness.targetLufs, entry)) {
                engine.SetLoudnessGainDb(
                    entry.gainDb,
                    entry.integratedLufs,
                    entry.momentaryMaxLufs,
                    entry.shortTermMaxLufs,
                    entry.samplePeakDbfs,
                    entry.gated);
                loudnessFromCache = true;
                measure = false;
            }
        }
        const AudioMixLoudness l = engine.AnalyzeLoudness(buses, measure, cancelFlag);
        if (l.cancelled) {
            cancelled = true;
            return ErrorInfo::Make(ErrorCode::Cancelled, "音频分析已取消。");
        }
        if (measure && l.analyzed) {
            loudnessMeasured = true;
            LoudnessCacheEntry entry;
            entry.integratedLufs = l.integratedLufs;
            entry.momentaryMaxLufs = l.momentaryMaxLufs;
            entry.shortTermMaxLufs = l.shortTermMaxLufs;
            entry.samplePeakDbfs = l.samplePeakDbfs;
            entry.gainDb = l.gainDb;
            entry.targetLufs = timeline.audio.loudness.targetLufs;
            entry.gated = l.gated;
            entry.analyzedFrames = l.analyzedFrames;
            (void)WriteLoudnessCache(loudnessCacheKey, entry); // best effort
        }
        return ErrorInfo::Success();
    }

    bool Render(int64_t startFrame, uint32_t frames, int16_t* outStereo, const std::atomic<bool>* cancelFlag) {
        return engine.Render(startFrame, frames, outStereo, buses, cancelFlag);
    }
};

// Output path rules shared by the MP4 and the audio-only export (directory ->
// <stem><ext>, wrong extension fixed).
Result<std::string> ResolveAudioExportOutputPath(
    const std::string& packageDirUtf8,
    const std::string& manifestName,
    const std::string& requestedPathUtf8) {
    return ResolveExportOutputPath(packageDirUtf8, manifestName, requestedPathUtf8, L".m4a");
}

// Loads the output-clock event tracks for the sound synth (missing files are
// simply no events; a disabled event track yields none, like the overlays).
void LoadSynthEventTracks(
    const ProjectManifest& manifest,
    const std::filesystem::path& projectDir,
    const std::atomic<bool>* cancelFlag,
    std::vector<KeyEventRecord>& keyEvents,
    std::vector<MouseEventRecord>& mouseEvents,
    bool* cancelled) {
    std::error_code ec;
    const ProjectTrack* mouseTrack = FindProjectTrack(manifest, ProjectTrackType::MouseEvents);
    if (!mouseTrack || mouseTrack->enabled) {
        const std::filesystem::path mousePath = projectDir / PathFromUtf8(
            (mouseTrack && !mouseTrack->path.empty()) ? mouseTrack->path : std::string("events/mouse.jsonl"));
        if (std::filesystem::is_regular_file(mousePath, ec)) {
            auto mEvRes = LoadMouseEventsJsonl(PathToUtf8(mousePath), cancelFlag);
            if (mEvRes.Ok()) mouseEvents = std::move(mEvRes.value);
            else if (mEvRes.error.code == ErrorCode::Cancelled && cancelled) *cancelled = true;
        }
    }
    const ProjectTrack* keyTrack = FindProjectTrack(manifest, ProjectTrackType::KeyEvents);
    if (!keyTrack || keyTrack->enabled) {
        const std::filesystem::path keyPath = projectDir / PathFromUtf8(
            (keyTrack && !keyTrack->path.empty()) ? keyTrack->path : std::string("events/keys.jsonl"));
        if (std::filesystem::is_regular_file(keyPath, ec)) {
            auto kEvRes = LoadKeyEventsJsonl(PathToUtf8(keyPath), cancelFlag);
            if (kEvRes.Ok()) keyEvents = std::move(kEvRes.value);
            else if (kEvRes.error.code == ErrorCode::Cancelled && cancelled) *cancelled = true;
        }
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Public helpers (pure)
// ---------------------------------------------------------------------------

void LoadTimelineSynthEventTracks(
    const ProjectManifest& manifest,
    const std::string& packageDirUtf8,
    const std::atomic<bool>* cancelFlag,
    std::vector<KeyEventRecord>& keyEvents,
    std::vector<MouseEventRecord>& mouseEvents,
    bool* cancelled) {
    // Missing files are simply no events; a disabled event track yields none,
    // like the overlays.
    LoadSynthEventTracks(manifest, PathFromUtf8(packageDirUtf8), cancelFlag, keyEvents, mouseEvents, cancelled);
}

const char* ToString(TimelineExportResolution value) noexcept {
    switch (value) {
        case TimelineExportResolution::P1080: return "1080p";
        case TimelineExportResolution::P1440: return "1440p";
        case TimelineExportResolution::P2160: return "4k";
        case TimelineExportResolution::Original: break;
    }
    return "original";
}

bool ParseTimelineExportResolution(const std::string& text, TimelineExportResolution& out) noexcept {
    const std::string s = LowerAscii(text);
    if (s == "original" || s == "source" || s == "orig") { out = TimelineExportResolution::Original; return true; }
    if (s == "1080p" || s == "1080" || s == "fhd") { out = TimelineExportResolution::P1080; return true; }
    if (s == "1440p" || s == "1440" || s == "qhd") { out = TimelineExportResolution::P1440; return true; }
    if (s == "4k" || s == "2160p" || s == "2160" || s == "uhd") { out = TimelineExportResolution::P2160; return true; }
    return false;
}

const char* ToString(TimelineExportQuality value) noexcept {
    switch (value) {
        case TimelineExportQuality::Compact: return "compact";
        case TimelineExportQuality::Master: return "master";
        case TimelineExportQuality::High: break;
    }
    return "high";
}

bool ParseTimelineExportQuality(const std::string& text, TimelineExportQuality& out) noexcept {
    const std::string s = LowerAscii(text);
    if (s == "compact" || s == "small" || s == "space" || s == "体积优先" || s == "体积") {
        out = TimelineExportQuality::Compact;
        return true;
    }
    if (s == "high" || s == "quality" || s == "高质量") {
        out = TimelineExportQuality::High;
        return true;
    }
    if (s == "master" || s == "ultimate" || s == "max" || s == "极致") {
        out = TimelineExportQuality::Master;
        return true;
    }
    return false;
}

QualityPreset ToQualityPreset(TimelineExportQuality value) noexcept {
    switch (value) {
        case TimelineExportQuality::Compact: return QualityPreset::Low;
        case TimelineExportQuality::Master: return QualityPreset::Master;
        case TimelineExportQuality::High: break;
    }
    return QualityPreset::High;
}

const char* TimelineExportQualityLabel(TimelineExportQuality value) noexcept {
    switch (value) {
        case TimelineExportQuality::Compact: return "体积优先";
        case TimelineExportQuality::Master: return "极致";
        case TimelineExportQuality::High: break;
    }
    return "高质量";
}

bool ParseVideoCodec(const std::string& text, VideoCodec& out) noexcept {
    const std::string s = LowerAscii(text);
    if (s == "h264" || s == "h.264" || s == "avc" || s == "avc1" || s == "x264") {
        out = VideoCodec::H264;
        return true;
    }
    if (s == "hevc" || s == "h265" || s == "h.265" || s == "hev1" || s == "hvc1" || s == "x265") {
        out = VideoCodec::Hevc;
        return true;
    }
    return false;
}

Dimensions TimelineExportResolutionBox(TimelineExportResolution resolution) noexcept {
    switch (resolution) {
        case TimelineExportResolution::P1080: return Dimensions{1920u, 1080u};
        case TimelineExportResolution::P1440: return Dimensions{2560u, 1440u};
        case TimelineExportResolution::P2160: return Dimensions{3840u, 2160u};
        case TimelineExportResolution::Original: break;
    }
    return Dimensions{0u, 0u};
}

Dimensions ResolveTimelineExportDimensions(
    uint32_t primaryWidth,
    uint32_t primaryHeight,
    TimelineExportResolution resolution) noexcept {
    // A preset is the output frame size (same convention as the v0.7
    // ResolveOutputDimensions + ComputeVideoDestRect pair): the primary source
    // is fitted inside the box (letterbox / pillarbox) by the renderer, so a
    // "1080p" export is always 1920x1080 regardless of the recording's aspect.
    if (resolution != TimelineExportResolution::Original) {
        const Dimensions box = TimelineExportResolutionBox(resolution);
        return AlignEvenDimensions(box.width, box.height);
    }
    uint32_t w = (primaryWidth >= 2) ? primaryWidth : 1920u;
    uint32_t h = (primaryHeight >= 2) ? primaryHeight : 1080u;
    return AlignEvenDimensions(w, h);
}

ResolvedCanvasDimensions ResolveTimelineExportCanvasDimensions(
    const EditTimeline& timeline,
    uint32_t primaryWidth,
    uint32_t primaryHeight,
    TimelineExportResolution resolution,
    VideoCodec codec) noexcept {
    return scene_pipeline::ResolveTimelineCanvasDimensions(
        timeline, primaryWidth, primaryHeight, resolution, codec);
}

FittedRect TimelineExportLetterboxRect(
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    uint32_t outputWidth,
    uint32_t outputHeight) noexcept {
    return export_detail::LetterboxDstRect(sourceWidth, sourceHeight, outputWidth, outputHeight);
}

TimelineExportRange ResolveTimelineExportRange(const EditTimeline& timeline, const TimelineExportOptions& options) noexcept {
    TimelineExportRange range{};
    const int64_t total = timeline.Duration100ns();
    if (options.rangeStart100ns < 0 || options.rangeStart100ns >= total) return range;
    int64_t end = (options.rangeEnd100ns < 0) ? total : std::min(options.rangeEnd100ns, total);
    if (end <= options.rangeStart100ns) return range;
    range.start100ns = options.rangeStart100ns;
    range.end100ns = end;
    return range;
}

ErrorInfo ValidateTimelineExportOptions(const TimelineExportOptions& options, const EditTimeline& timeline) {
    if (options.fps != 30u && options.fps != 60u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出帧率仅支持 30 或 60 fps。");
    }
    if (options.bitrateMbpsOverride > kMaxExportBitrateMbps) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出码率超出允许范围（1–200 Mbps）。");
    }
    const std::vector<ErrorInfo> structural = ValidateEditTimeline(timeline);
    if (!structural.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线结构无效：" + JoinErrors(structural));
    }
    if (timeline.clips.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线为空，没有可导出的片段。");
    }
    const int64_t total = timeline.Duration100ns();
    if (options.rangeStart100ns < 0 || options.rangeStart100ns >= total) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围起点超出时间线（0–" + std::to_string(total) + "）。");
    }
    if (options.rangeEnd100ns >= 0) {
        if (options.rangeEnd100ns <= options.rangeStart100ns) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围终点必须大于起点。");
        }
        if (options.rangeEnd100ns > total) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围终点超出时间线末尾。");
        }
    }
    return ErrorInfo::Success();
}

Result<TimelineExportEstimate> EstimateTimelineExport(
    const EditTimeline& timeline,
    const TimelineExportOptions& options,
    uint32_t primaryWidth,
    uint32_t primaryHeight) {
    const ErrorInfo valid = ValidateTimelineExportOptions(options, timeline);
    if (!valid.Ok()) return Result<TimelineExportEstimate>::Failure(valid);
    const TimelineExportRange range = ResolveTimelineExportRange(timeline, options);
    if (range.Duration100ns() <= 0) {
        return Result<TimelineExportEstimate>::Failure(ErrorCode::InvalidArgument, "导出范围为空。");
    }
    if ((primaryWidth < 2 || primaryHeight < 2) && !timeline.sources.empty()) {
        for (const auto& source : timeline.sources) {
            if (source.kind == EditSourceKind::Screen && source.width >= 2 && source.height >= 2) {
                primaryWidth = source.width;
                primaryHeight = source.height;
                break;
            }
        }
        if (primaryWidth < 2 || primaryHeight < 2) {
            for (const auto& source : timeline.sources) {
                if (source.width >= 2 && source.height >= 2) {
                    primaryWidth = source.width;
                    primaryHeight = source.height;
                    break;
                }
            }
        }
    }
    const ResolvedCanvasDimensions resolvedDims = ResolveTimelineExportCanvasDimensions(
        timeline, primaryWidth, primaryHeight, options.resolution, options.codec);
    const Dimensions dims{resolvedDims.width, resolvedDims.height};
    const bool hevcCompact = (options.quality == TimelineExportQuality::Compact && options.codec == VideoCodec::Hevc);
    const uint32_t bitrate = ComputeTargetBitrateMbps(
        dims.width, dims.height, options.fps, ToQualityPreset(options.quality), options.codec,
        options.bitrateMbpsOverride, hevcCompact);
    const double durationSec = static_cast<double>(range.Duration100ns()) / 1e7;
    const double audioKbps = options.includeAudio ? static_cast<double>(kTimelineExportAudioKbps) : 0.0;
    // +3% container/muxer overhead, matching typical MP4 muxing overhead.
    const double bytes = durationSec * (static_cast<double>(bitrate) * 1'000'000.0 / 8.0 + audioKbps * 1000.0 / 8.0) * 1.03;
    TimelineExportEstimate est{};
    est.duration100ns = range.Duration100ns();
    est.width = dims.width;
    est.height = dims.height;
    est.fps = options.fps;
    est.codec = options.codec;
    est.quality = options.quality;
    est.videoBitrateMbps = bitrate;
    est.audioKbps = options.includeAudio ? kTimelineExportAudioKbps : 0u;
    est.hevcSpaceSaving = hevcCompact;
    est.clampedForCodec = resolvedDims.clampedForCodec;
    est.rawCanvasWidth = resolvedDims.rawWidth;
    est.rawCanvasHeight = resolvedDims.rawHeight;
    est.estimatedSizeBytes = static_cast<uint64_t>(std::clamp<double>(bytes, 0.0, 1e18));
    return Result<TimelineExportEstimate>::Success(est);
}

bool IsTimelineExportFastPathEligible(
    const EditTimeline& timeline,
    const TimelineExportOptions& options,
    uint32_t primaryFpsNum,
    uint32_t primaryFpsDen) noexcept {
    if (options.estimateOnly) return false;
    if (!options.includeAudio || !options.includeCamera) return false;
    if (options.resolution != TimelineExportResolution::Original) return false;
    if (options.codec != VideoCodec::H264) return false;
    if (options.quality != TimelineExportQuality::High) return false;
    if (options.bitrateMbpsOverride != 0) return false;
    if (options.rangeStart100ns != 0 || (options.rangeEnd100ns >= 0 && options.rangeEnd100ns != timeline.Duration100ns())) {
        return false;
    }
    if (timeline.clips.size() != 1) return false;
    const EditClip& clip = timeline.clips.front();
    if (clip.kind != EditClipKind::Media || clip.speed != 1.0 || clip.sourceIn100ns != 0) return false;
    const EditMediaSource* source = timeline.FindSource(clip.sourceId);
    if (!source || source->kind != EditSourceKind::Screen || source->external) return false;
    if (source->duration100ns > 0 && clip.sourceOut100ns != source->duration100ns) return false;
    if (primaryFpsNum == 0) return false;
    // A camera-motion, v0.10 scene, or v0.13 subtitle track needs the GPU compositor; the v0.7 exporter cannot render it.
    if (!options.disableMotion && !IsMotionIdentity(timeline.motion)) return false;
    if (!IsSceneIdentity(timeline.scene)) return false;
    // v0.11: any audio setting (bus gain, denoise, clips, synth, ducking,
    // loudness, limiter) needs the mix engine; the v0.7 exporter has none.
    if (!IsAudioIdentity(timeline.audio)) return false;
    // v0.12 visual overlays are rendered by the scene pipeline only.
    if (!IsVisualIdentity(timeline.visual)) return false;
    // v0.13 subtitles need the GPU compositor; the v0.7 exporter cannot render them.
    if (timeline.subtitles.enabled && !timeline.subtitles.cues.empty()) return false;
    // v0.14 HTML motion layers need the WebView2 engine + scene pipeline, and
    // the v0.7 exporter cannot render them.
    if (!IsHtmlMotionIdentity(timeline)) return false;
    // v0.14 cache reuse: the lossless stream-copy fast path always wins over
    // decoding + re-encoding a cached chunk; the cache is only consulted on
    // the composing path (ExportEditTimelineToMp4 checks this first).
    const uint32_t sourceFps = static_cast<uint32_t>(std::lround(
        static_cast<double>(primaryFpsNum) / static_cast<double>(std::max(1u, primaryFpsDen))));
    return sourceFps == options.fps;
}

// ---------------------------------------------------------------------------
// Export
// ---------------------------------------------------------------------------

TimelineExportResult ExportEditTimelineToMp4(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const std::string& outputPathUtf8,
    const TimelineExportOptions* options)
{
    TimelineExportResult res{};
    const TimelineExportOptions opts = options ? *options : TimelineExportOptions{};
    auto isCancelled = [&]() -> bool {
        return opts.cancelFlag && opts.cancelFlag->load();
    };
    double lastProgress = -1.0;
    auto reportProgress = [&](double p) {
        if (!opts.progressCallback) return;
        p = std::clamp(p, 0.0, 1.0);
        if (p < lastProgress) p = lastProgress;
        if (lastProgress < 0.0 || p >= 1.0 || p - lastProgress >= 0.005) {
            lastProgress = p;
            opts.progressCallback(p);
        }
    };
    if (isCancelled()) {
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
        return res;
    }
    reportProgress(0.0);

    ErrorInfo valid = ValidateTimelineExportOptions(opts, timeline);
    if (!valid.Ok()) {
        res.error = valid;
        return res;
    }
    const std::vector<ErrorInfo> missing = ValidateEditSourceFiles(timeline, packageDirUtf8);
    if (!missing.empty()) {
        res.error = ErrorInfo::Make(ErrorCode::IoError, "时间线引用的媒体文件缺失或无效：" + JoinErrors(missing) +
            "。请使用 --timeline-relink 重新链接后再导出。");
        return res;
    }

    const std::filesystem::path projectDir = PathFromUtf8(packageDirUtf8);
    std::error_code ec;

    // Probe the primary source (dimensions / fps) once; the estimate needs it
    // and the fast-path check needs the exact source frame rate.
    uint32_t primaryW = 0;
    uint32_t primaryH = 0;
    uint32_t primaryFpsNum = 0;
    uint32_t primaryFpsDen = 1;
    {
        const EditMediaSource* primary = timeline.PrimaryScreenSource();
        const EditMediaSource* probeTarget = primary;
        if (!probeTarget && !timeline.sources.empty()) probeTarget = &timeline.sources.front();
        if (probeTarget) {
            primaryW = probeTarget->width;
            primaryH = probeTarget->height;
            primaryFpsNum = static_cast<uint32_t>(std::lround(probeTarget->fps));
            primaryFpsDen = 1;
            auto probeRes = ResolveEditSourcePathUtf8(*probeTarget, packageDirUtf8);
            if (probeRes.Ok() && std::filesystem::is_regular_file(PathFromUtf8(probeRes.value), ec)) {
                MediaProbeInfo probe = ProbeMp4MediaInfo(probeRes.value, opts.cancelFlag);
                if (probe.valid && probe.hasVideo) {
                    if (probe.videoWidth >= 2 && probe.videoHeight >= 2) {
                        primaryW = probe.videoWidth;
                        primaryH = probe.videoHeight;
                    }
                    if (probe.fpsNum > 0 && probe.fpsDen > 0) {
                        primaryFpsNum = probe.fpsNum;
                        primaryFpsDen = probe.fpsDen;
                    }
                }
            }
        }
    }
    if (isCancelled()) {
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
        return res;
    }

    auto estRes = EstimateTimelineExport(timeline, opts, primaryW, primaryH);
    if (!estRes.Ok()) {
        res.error = estRes.error;
        return res;
    }
    res.estimate = estRes.value;
    if (opts.estimateOnly) {
        res.success = true;
        return res;
    }

    const TimelineExportRange range = ResolveTimelineExportRange(timeline, opts);

    // Output path (same rules as v0.7: directory -> <stem>.mp4, wrong extension fixed).
    std::string manifestName;
    {
        auto manifestRes = ReadProjectManifest(packageDirUtf8);
        if (manifestRes.Ok()) manifestName = manifestRes.value.name;
    }
    auto outRes = ResolveExportOutputPath(packageDirUtf8, manifestName, outputPathUtf8);
    if (!outRes.Ok()) {
        res.error = outRes.error;
        return res;
    }
    const std::filesystem::path outputPath = PathFromUtf8(outRes.value);
    for (const auto& source : timeline.sources) {
        auto sp = ResolveEditSourcePathUtf8(source, packageDirUtf8);
        if (sp.Ok() && AreSameFilePath(sp.value, outRes.value)) {
            res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "导出 MP4 路径不能与时间线引用的媒体文件相同：" + sp.value);
            return res;
        }
    }
    if (outputPath.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(outputPath.parent_path()));
        if (!dirErr.Ok()) {
            res.error = dirErr;
            return res;
        }
    }

    // Fast path: identical to the v0.7 single-segment export -> delegate so the
    // output stays byte-compatible with ExportProjectToMp4.
    if (IsTimelineExportFastPathEligible(timeline, opts, primaryFpsNum, primaryFpsDen)) {
        ProjectExportOptions projOpts{};
        projOpts.cancelFlag = opts.cancelFlag;
        projOpts.progressCallback = opts.progressCallback;
        projOpts.tempFileTag = opts.tempFileTag;
        projOpts.useCompositorOverride = opts.useCompositorOverride;
        projOpts.compositorOverride = opts.compositorOverride;
        ProjectExportResult legacy = ExportProjectToMp4(packageDirUtf8, outRes.value, &projOpts);
        res.success = legacy.success;
        res.cancelled = legacy.cancelled;
        res.error = legacy.error;
        res.outputPath = legacy.outputPath;
        res.fileSizeBytes = legacy.fileSizeBytes;
        res.usedFastPath = true;
        res.compositorApplied = legacy.compositorApplied;
        res.warnings = std::move(legacy.warnings);
        return res;
    }

    // ------------------------------------------------------------------
    // Full multi-segment pipeline
    // ------------------------------------------------------------------
    ScopedMfInit mfGuard;
    if (!mfGuard.MfStarted()) {
        res.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "Media Foundation 初始化失败：" + FormatHResult(mfGuard.MfHresult()));
        return res;
    }

    auto manifestRes = ReadProjectManifest(packageDirUtf8);
    if (!manifestRes.Ok()) {
        res.error = manifestRes.error;
        return res;
    }
    const ProjectManifest& manifest = manifestRes.value;
    const ProjectTrack* screenTrack = FindProjectTrack(manifest, ProjectTrackType::Screen);
    const EditMediaSource* primarySource = timeline.PrimaryScreenSource();

    const ResolvedCanvasDimensions outDims = ResolveTimelineExportCanvasDimensions(
        timeline, primaryW, primaryH, opts.resolution, opts.codec);
    const uint32_t outW = outDims.width;
    const uint32_t outH = outDims.height;
    if (outDims.clampedForCodec) {
        res.warnings.push_back(
            "H.264 编码器边长上限为 4096px，画布已从 " +
            std::to_string(outDims.rawWidth) + "x" + std::to_string(outDims.rawHeight) +
            " 自动等比收敛至 " + std::to_string(outW) + "x" + std::to_string(outH) +
            "（选择 HEVC 可保留原生超高像素）。");
    }
    const bool sceneActive = !IsSceneIdentity(timeline.scene);
    // v0.12: privacy / overlay / sticker tracks are rendered by the scene
    // pipeline, so a visual track forces it even when the scene is identity.
    const bool visualActive = !IsVisualIdentity(timeline.visual);
    // v0.14: HTML motion layers (transition clips + overlay lanes) inside the
    // export range are drawn by the scene pipeline's final D2D pass.
    bool htmlActive = false;
    for (const EditClip& c : timeline.clips) {
        if (c.kind == EditClipKind::Motion && c.TimelineEnd100ns() > range.start100ns &&
            c.timelineStart100ns < range.end100ns) {
            htmlActive = true;
        }
    }
    for (const HtmlMotionClip& o : timeline.htmlMotion.overlays) {
        if (o.End100ns() > range.start100ns && o.start100ns < range.end100ns) htmlActive = true;
    }
    const bool scenePath = sceneActive || visualActive || htmlActive;
    const int64_t totalDur100ns = range.Duration100ns();
    const uint64_t totalVideoFrames = static_cast<uint64_t>(
        (static_cast<uint64_t>(totalDur100ns) * opts.fps + static_cast<uint64_t>(kHnsPerSecond) - 1) /
        static_cast<uint64_t>(kHnsPerSecond));
    const uint64_t totalAudioFrames = static_cast<uint64_t>(std::llround(
        static_cast<double>(totalDur100ns) * static_cast<double>(kOutAudioSampleRate) / 1e7));

    // v0.9 camera motion: every non-black frame goes through the GPU warp, so
    // the compositor is mandatory (no silent degradation) and the camera PiP
    // moves to the GPU path for the whole export to keep one look.
    const bool motionActive = !opts.disableMotion && !IsMotionIdentity(timeline.motion);
    const bool posterWanted = motionActive
        && timeline.motion.opening.preset != OpeningPreset::None
        && timeline.motion.opening.duration100ns > 0
        && timeline.motion.opening.showPoster;
    // The opening poster is the timeline's first non-black picture (what the
    // preview captures at t = 0). A range that starts inside the opening
    // shows it too, so that clip's source needs a reader even when the range
    // itself does not touch the clip.
    const EditClip* posterClip = nullptr;
    if (posterWanted && range.start100ns > 0 && range.start100ns < timeline.motion.opening.duration100ns) {
        for (const EditClip& c : timeline.clips) {
            if (c.kind != EditClipKind::Black && timeline.FindSource(c.sourceId)) {
                posterClip = &c;
                break;
            }
        }
    }
    int posterSourceIndex = -1;

    // Segment plan (clips intersecting the export range, output-clock relative).
    std::vector<ExportSegment> segments;
    std::vector<const EditMediaSource*> planSources;
    std::vector<SourceVideoReader*> readersByPlanIndex;
    std::vector<std::unique_ptr<SourceVideoReader>> readers;
    auto planIndexFor = [&](const EditMediaSource* source) -> int {
        for (size_t i = 0; i < planSources.size(); ++i) {
            if (planSources[i] == source) return static_cast<int>(i);
        }
        planSources.push_back(source);
        readersByPlanIndex.push_back(nullptr);
        return static_cast<int>(planSources.size() - 1);
    };
    for (size_t i = 0; i < timeline.clips.size(); ++i) {
        const EditClip& clip = timeline.clips[i];
        const int64_t cs = clip.timelineStart100ns;
        const int64_t ce = clip.TimelineEnd100ns();
        if (ce <= range.start100ns || cs >= range.end100ns) continue;
        ExportSegment seg{};
        seg.clipIndex = static_cast<int>(i);
        seg.clip = &clip;
        seg.kind = clip.kind;
        seg.outStart100ns = std::max(cs, range.start100ns) - range.start100ns;
        seg.outEnd100ns = std::min(ce, range.end100ns) - range.start100ns;
        seg.srcStart100ns = (clip.kind == EditClipKind::Media)
            ? MapOutputTimeToClipSource(clip, std::max(cs, range.start100ns))
            : clip.sourceIn100ns;
        if (clip.kind != EditClipKind::Black && clip.kind != EditClipKind::Motion) {
            const EditMediaSource* source = timeline.FindSource(clip.sourceId);
            if (!source) {
                res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "片段 " + clip.id + " 引用了不存在的媒体源。");
                return res;
            }
            seg.sourceIndex = planIndexFor(source);
        }
        segments.push_back(seg);
    }
    if (segments.empty()) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围内没有任何片段。");
        return res;
    }
    // v0.14: HTML motion inside the range needs the WebView2 engine. A missing
    // runtime is an actionable error with the official guidance (never a
    // crash, never a download); nothing has been written at this point.
    HtmlMotionEngine& htmlEngine = HtmlMotionEngine::Shared();
    if (htmlActive && htmlEngine.Probe() != HtmlMotionEngine::Availability::Available) {
        res.error = ErrorInfo::Make(
            ErrorCode::RuntimeError,
            "导出范围包含 HTML 动效，但 " + HtmlMotionEngine::MissingRuntimeGuidance());
        return res;
    }
    if (posterClip) {
        posterSourceIndex = planIndexFor(timeline.FindSource(posterClip->sourceId));
    }

    // Open every referenced source up-front so failures happen before any output is written.
    for (size_t i = 0; i < planSources.size(); ++i) {
        auto sp = ResolveEditSourcePathUtf8(*planSources[i], packageDirUtf8);
        if (!sp.Ok()) {
            res.error = sp.error;
            return res;
        }
        auto reader = std::make_unique<SourceVideoReader>();
        reader->sourceId = planSources[i]->id;
        reader->path = PathFromUtf8(sp.value);
        reader->cancelFlag = opts.cancelFlag;
        ErrorInfo openErr = reader->Open();
        if (!openErr.Ok()) {
            res.error = openErr;
            return res;
        }
        readersByPlanIndex[i] = reader.get();
        readers.push_back(std::move(reader));
    }
    reportProgress(0.03);

    // v0.7 compositor setup (cursor + spring + click + key capsules), evaluated at
    // the mapped source time of the primary screen clip.
    const ResolvedProjectCompositor resolvedCompositor = ResolveEffectiveProjectCompositor(
        manifest, opts.useCompositorOverride ? &opts.compositorOverride : nullptr);
    CompositorSettings compositorSettings = resolvedCompositor.settings;
    const bool screenHasBakedCursor = (screenTrack && screenTrack->cursorMode == "baked");
    const bool hasCaptureMetadata = !resolvedCompositor.legacyCaptureMetadataMissing;
    std::vector<MouseEventRecord> mouseEvents;
    std::vector<KeyEventRecord> keyEvents;
    KeyHintTrack keyHintTrack;
    const bool wantsOverlays = (primarySource != nullptr);
    if (wantsOverlays) {
        const ProjectTrack* mouseTrack = FindProjectTrack(manifest, ProjectTrackType::MouseEvents);
        if (!mouseTrack || mouseTrack->enabled) {
            const std::filesystem::path mousePath = projectDir / PathFromUtf8(
                (mouseTrack && !mouseTrack->path.empty()) ? mouseTrack->path : std::string("events/mouse.jsonl"));
            if (std::filesystem::is_regular_file(mousePath, ec)) {
                auto mEvRes = LoadMouseEventsJsonl(PathToUtf8(mousePath), opts.cancelFlag);
                if (mEvRes.Ok()) {
                    mouseEvents = std::move(mEvRes.value);
                } else if (mEvRes.error.code == ErrorCode::Cancelled) {
                    res.cancelled = true;
                    res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
                    return res;
                }
            }
        }
        const ProjectTrack* keyTrack = FindProjectTrack(manifest, ProjectTrackType::KeyEvents);
        if (!keyTrack || keyTrack->enabled) {
            const std::filesystem::path keyPath = projectDir / PathFromUtf8(
                (keyTrack && !keyTrack->path.empty()) ? keyTrack->path : std::string("events/keys.jsonl"));
            if (std::filesystem::is_regular_file(keyPath, ec)) {
                auto kEvRes = LoadKeyEventsJsonl(PathToUtf8(keyPath), opts.cancelFlag);
                if (kEvRes.Ok()) {
                    keyEvents = std::move(kEvRes.value);
                    keyHintTrack.Build(keyEvents);
                } else if (kEvRes.error.code == ErrorCode::Cancelled) {
                    res.cancelled = true;
                    res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
                    return res;
                }
            }
        }
        if (!resolvedCompositor.notice.empty() && !mouseEvents.empty()) {
            res.warnings.push_back(resolvedCompositor.notice);
        }
        if (screenHasBakedCursor && !compositorSettings.forceCursorOnBakedTrack &&
            compositorSettings.cursorEnabled && !mouseEvents.empty()) {
            res.warnings.push_back("源屏幕轨已包含原始硬件光标（cursorMode=baked），已默认跳过后期矢量光标绘制以避免重影。");
            compositorSettings.cursorEnabled = false;
        }
    }

    // v0.14 idle pre-render cache: long clips whose cached chunks match every
    // video-affecting input are decoded from the cache and re-encoded. The
    // segment list is split into live / cached sub-segments; audio is still
    // mixed live (the chunks are video only).
    std::vector<std::unique_ptr<SourceVideoReader>> prerenderReaders;
    std::vector<int64_t> prerenderFirstFrameTs100ns;   // per reader: first frame's timestamp
    uint32_t prerenderSegmentsUsed = 0;
    if (opts.usePrerenderCache) {
        // Same key inputs the idle scheduler / the CLI build (prerender_cache.h).
        // The resolved settings are hashed (before the baked-cursor guard):
        // the guard's outcome is already implied by the screen cursor-mode
        // token and the mouse events file stamp inside the key.
        PrerenderKeyInputs keyInputs = BuildPrerenderKeyInputs(
            manifest, packageDirUtf8, opts, res.estimate, resolvedCompositor.settings, !hasCaptureMetadata);

        std::vector<PrerenderSegment> plan = PlanPrerenderSegments(timeline, opts.fps);
        std::vector<ExportSegment> rebuilt;
        rebuilt.reserve(segments.size());
        for (const ExportSegment& seg : segments) {
            if (seg.kind != EditClipKind::Media || !seg.clip) {
                rebuilt.push_back(seg);
                continue;
            }
            const int64_t absStart = range.start100ns + seg.outStart100ns;
            const int64_t absEnd = range.start100ns + seg.outEnd100ns;
            std::vector<const PrerenderSegment*> hits;
            for (PrerenderSegment& ps : plan) {
                if (ps.clipIndex >= timeline.clips.size() ||
                    timeline.clips[ps.clipIndex].id != seg.clip->id) continue;
                if (ps.End100ns() <= absStart || ps.start100ns >= absEnd) continue;
                ps.key = ComputePrerenderSegmentKey(timeline, keyInputs, ps.start100ns, ps.duration100ns);
                if (LookupPrerenderSegment(ps)) hits.push_back(&ps);
            }
            if (hits.empty()) {
                rebuilt.push_back(seg);
                continue;
            }
            int64_t cursor = absStart;
            auto pushLive = [&](int64_t a, int64_t b) {
                if (b <= a) return;
                ExportSegment live = seg;
                live.outStart100ns = a - range.start100ns;
                live.outEnd100ns = b - range.start100ns;
                live.srcStart100ns = MapOutputTimeToClipSource(*seg.clip, a);
                rebuilt.push_back(live);
            };
            for (const PrerenderSegment* ps : hits) {
                const int64_t a = std::max(ps->start100ns, absStart);
                const int64_t b = std::min(ps->End100ns(), absEnd);
                pushLive(cursor, a);
                ExportSegment cached = seg;    // sourceIndex kept: see ExportSegment
                cached.outStart100ns = a - range.start100ns;
                cached.outEnd100ns = b - range.start100ns;
                cached.prerendered = true;
                cached.prerenderChunkStart100ns = ps->start100ns;
                cached.prerenderPathUtf8 = ps->mp4PathUtf8;
                rebuilt.push_back(cached);
                cursor = b;
            }
            pushLive(cursor, absEnd);
        }
        segments = std::move(rebuilt);
        // One decoder per cached chunk; a chunk that fails to open falls back
        // to a live sub-segment (never a failed export).
        std::map<std::string, int> chunkIndex;
        for (ExportSegment& seg : segments) {
            if (!seg.prerendered) continue;
            auto it = chunkIndex.find(seg.prerenderPathUtf8);
            if (it == chunkIndex.end()) {
                auto reader = std::make_unique<SourceVideoReader>();
                reader->sourceId = "prerender:" + seg.prerenderPathUtf8;
                reader->path = PathFromUtf8(seg.prerenderPathUtf8);
                reader->cancelFlag = opts.cancelFlag;
                bool opened = reader->Open().Ok();
                int64_t firstFrameTs = 0;
                if (opened) {
                    // Anchor of the chunk's frame grid (PrerenderChunkFrameAt):
                    // decoded once here; the first lookup seeks back into place.
                    opened = (reader->FrameAt(0) != nullptr);
                    firstFrameTs = reader->currentTs;
                    reader->readerNeedsSeek = true;
                }
                if (!opened) {
                    it = chunkIndex.emplace(seg.prerenderPathUtf8, -1).first;
                } else {
                    it = chunkIndex.emplace(seg.prerenderPathUtf8, static_cast<int>(prerenderReaders.size())).first;
                    prerenderFirstFrameTs100ns.push_back(firstFrameTs);
                    prerenderReaders.push_back(std::move(reader));
                }
            }
            seg.prerenderIndex = it->second;
            if (seg.prerenderIndex >= 0) {
                seg.prerenderChunkFirstFrameTs100ns =
                    prerenderFirstFrameTs100ns[static_cast<size_t>(seg.prerenderIndex)];
            }
            if (seg.prerenderIndex < 0) {
                seg.prerendered = false;
                seg.srcStart100ns = MapOutputTimeToClipSource(*seg.clip, range.start100ns + seg.outStart100ns);
            } else {
                ++prerenderSegmentsUsed;
            }
        }
        if (prerenderSegmentsUsed == 0) prerenderReaders.clear();
    }
    const bool cursorOverlayWanted =
        !mouseEvents.empty() && compositorSettings.cursorEnabled &&
        compositorSettings.cursorShape != CursorShapeOverride::Hidden;
    const bool clickOverlayWanted =
        !mouseEvents.empty() && compositorSettings.clickEffect != ClickEffectStyle::None &&
        compositorSettings.clickOpacity > 1e-3f;
    const bool keyHintOverlayWanted =
        !keyHintTrack.IsEmpty() && compositorSettings.keyHintsVisible &&
        compositorSettings.keyHintOpacity > 1e-3f;
    const bool subtitlesActive = timeline.subtitles.enabled && !timeline.subtitles.cues.empty();
    const bool needsCompositing = cursorOverlayWanted || clickOverlayWanted || keyHintOverlayWanted || subtitlesActive;
    bool posterCaptured = false;

    ZeroPhaseSpringTrack cursorTrack;
    SharedFrameCompositor frameCompositor;
    bool compositorActive = false;
    if (needsCompositing || motionActive || scenePath) {
        if (cursorOverlayWanted || clickOverlayWanted) {
            CursorCoordinateMapper mapper{};
            mapper.captureOriginX = (screenTrack && hasCaptureMetadata) ? screenTrack->captureOriginX : 0;
            mapper.captureOriginY = (screenTrack && hasCaptureMetadata) ? screenTrack->captureOriginY : 0;
            if (screenTrack && screenTrack->captureWidth > 0 && screenTrack->captureHeight > 0) {
                mapper.captureWidth = screenTrack->captureWidth;
                mapper.captureHeight = screenTrack->captureHeight;
            } else if (screenTrack && screenTrack->width > 0 && screenTrack->height > 0) {
                mapper.captureWidth = screenTrack->width;
                mapper.captureHeight = screenTrack->height;
            } else {
                mapper.captureWidth = scenePath && primaryW >= 2u ? primaryW : outW;
                mapper.captureHeight = scenePath && primaryH >= 2u ? primaryH : outH;
            }
            mapper.outputWidth = scenePath && primaryW >= 2u ? primaryW : outW;
            mapper.outputHeight = scenePath && primaryH >= 2u ? primaryH : outH;
            double sourceDurationSec = manifest.durationSec;
            if (primarySource && primarySource->duration100ns > 0) {
                sourceDurationSec = std::max(sourceDurationSec, static_cast<double>(primarySource->duration100ns) / 1e7);
            }
            ErrorInfo buildErr = cursorTrack.Build(
                mouseEvents, mapper, compositorSettings.smoothPreset, sourceDurationSec, opts.cancelFlag);
            if (!buildErr.Ok()) {
                res.cancelled = (buildErr.code == ErrorCode::Cancelled);
                res.error = res.cancelled ? ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。") : buildErr;
                return res;
            }
        }
        ErrorInfo initErr = frameCompositor.Initialize(outW, outH);
        if (!initErr.Ok()) {
            if (motionActive || scenePath || subtitlesActive) {
                res.error = ErrorInfo::Make(
                    initErr.code, "运镜/场景/视觉图层/字幕导出需要 GPU 合成器，初始化失败：" + initErr.message);
                return res;
            }
            res.warnings.push_back("GPU 共享帧合成器初始化失败，已降级为跳过光标与特效合成：" + initErr.message);
        } else {
            compositorActive = true;
        }
    }
    const MotionQuality motionQuality = ResolveMotionQuality(
        compositorActive && frameCompositor.IsHardwareAccelerated(), timeline.motion);

    // Camera PiP follows the primary screen source clock (frozen with Freeze clips).
    const ProjectTrack* cameraTrack = FindProjectTrack(manifest, ProjectTrackType::Camera);
    TrackClockModel screenClock{};
    if (screenTrack) {
        screenClock.sourceTimeScale =
            (std::isfinite(screenTrack->sourceTimeScale) && screenTrack->sourceTimeScale > 0.0)
                ? screenTrack->sourceTimeScale : 1.0;
        screenClock.offset100ns = screenTrack->offset100ns;
    }
    CameraFrameReader cameraReader;
    cameraReader.clock.sourceTimeScale =
        (cameraTrack && std::isfinite(cameraTrack->sourceTimeScale) && cameraTrack->sourceTimeScale > 0.0)
            ? cameraTrack->sourceTimeScale : 1.0;
    cameraReader.clock.offset100ns = cameraTrack ? cameraTrack->offset100ns : 0;
    bool hasCamera = false;
    if (opts.includeCamera && primarySource && cameraTrack && cameraTrack->enabled) {
        const std::filesystem::path cameraPath = projectDir / PathFromUtf8(cameraTrack->path);
        if (std::filesystem::is_regular_file(cameraPath, ec)) {
            std::string camOpenErr;
            if (cameraReader.Open(cameraPath, camOpenErr)) {
                hasCamera = true;
            } else {
                res.warnings.push_back("摄像头轨无法解码，导出为无摄像头画面：" + camOpenErr);
            }
        } else {
            res.warnings.push_back("摄像头轨文件缺失，导出为无摄像头画面：" + cameraTrack->path);
        }
    }
    const CameraPosition parsedCamPos = ParsePipPosition(cameraTrack ? cameraTrack->pipPosition : std::string());
    const CameraSizePreset parsedCamSize = ParsePipSize(cameraTrack ? cameraTrack->pipSize : std::string());
    const PipLayout camPip = ComputePipLayout(outW, outH, parsedCamPos, parsedCamSize);
    const bool camMirror = cameraTrack ? cameraTrack->pipMirror : false;
    const CameraPostLayout legacyCamFallback = scene_pipeline::BuildLegacyCameraPostLayout(
        parsedCamPos, parsedCamSize, camMirror);
    scene_pipeline::WallpaperAssetCache wallpaperCache;
    VisualAssetCache visualAssets;   // v0.12 sticker images + B-Roll overlay decoders
    uint64_t cameraPipFrames = 0;
    uint64_t motionFrames = 0;
    uint64_t subtitleFrames = 0;
    uint64_t htmlFrames = 0;          // v0.14 frames carrying an HTML motion layer
    uint64_t prerenderFrames = 0;     // v0.14 frames served from the idle cache
    std::vector<uint8_t> cameraBgra; // GPU PiP upload buffer (motion/scene path)

    // v0.11 audio: the shared mix engine (bus gains / denoise / music + sfx +
    // synth with voice ducking / loudness gain / soft limiter) over the
    // package buses. Opened on the whole timeline clock; the export range is
    // addressed by its first 48 kHz frame so every sample equals the one the
    // whole-timeline export (and the .m4a export, and the editor preview)
    // produces for the same moment.
    const bool includeAudio = opts.includeAudio;
    TimelineAudioPipeline audio;
    int64_t rangeStartFrame = 0;
    if (includeAudio) {
        rangeStartFrame = AudioTimeToFrame(range.start100ns);
        reportProgress(0.03);
        ErrorInfo audioErr = audio.Open(
            timeline, manifest, packageDirUtf8, keyEvents, mouseEvents, &res.warnings, opts.cancelFlag);
        if (audio.cancelled || audioErr.code == ErrorCode::Cancelled) {
            res.cancelled = true;
            res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
            return res;
        }
        if (!audioErr.Ok()) {
            res.error = audioErr;
            return res;
        }
        res.audioDuckingApplied = timeline.audio.ducking.enabled;
        res.audioLoudnessApplied = timeline.audio.loudness.enabled;
        res.audioLoudnessGainDb = audio.engine.Loudness().gainDb;
        res.audioIntegratedLufs = audio.engine.Loudness().integratedLufs;
        res.audioLoudnessFromCache = audio.loudnessFromCache;
    }

    // Sink writer (HEVC: hardware first, software fallback, else EncoderUnavailable).
    std::string sanitizedTempTag;
    for (unsigned char ch : opts.tempFileTag) {
        if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= 'a' && ch <= 'z') || ch == '_' || ch == '-') {
            sanitizedTempTag.push_back(static_cast<char>(ch));
        }
    }
    const std::string tempSuffix = sanitizedTempTag.empty()
        ? std::string(".partial.mp4")
        : ("." + sanitizedTempTag + ".partial.mp4");
    const std::filesystem::path tempPath = PathFromUtf8(outRes.value + tempSuffix);
    std::filesystem::remove(tempPath, ec);

    VideoStreamSpec vspec{};
    vspec.width = outW;
    vspec.height = outH;
    vspec.fpsNum = opts.fps;
    vspec.fpsDen = 1;
    vspec.bitrateMbps = res.estimate.videoBitrateMbps;
    const ExportVideoCodec codec = (opts.codec == VideoCodec::Hevc) ? ExportVideoCodec::HEVC : ExportVideoCodec::H264;

    ExportSink sink{};
    ErrorInfo sinkErr = TryCreateExportSink(tempPath.wstring(), vspec, includeAudio, true, sink, codec);
    if (!sinkErr.Ok()) {
        sink.writer.Reset();
        std::filesystem::remove(tempPath, ec);
        sinkErr = TryCreateExportSink(tempPath.wstring(), vspec, includeAudio, false, sink, codec);
    }
    if (!sinkErr.Ok()) {
        std::filesystem::remove(tempPath, ec);
        if (codec == ExportVideoCodec::HEVC) {
            res.error = ErrorInfo::Make(
                sinkErr.code,
                "HEVC 编码器不可用（硬件与软件均失败：" + sinkErr.message + "）。请改用 --export-codec h264。",
                sinkErr.hresult);
        } else {
            res.error = sinkErr;
        }
        return res;
    }

    auto failExport = [&](ErrorInfo err) -> TimelineExportResult {
        sink.writer.Reset();
        for (auto& r : readers) r->reader.Reset();
        for (auto& r : prerenderReaders) r->reader.Reset();
        cameraReader.reader.Reset();
        wallpaperCache.Clear();
        visualAssets.Clear();
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        res.success = false;
        res.cancelled = false;
        res.error = std::move(err);
        return res;
    };
    auto cancelExport = [&]() -> TimelineExportResult {
        TimelineExportResult out = failExport(ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。"));
        out.cancelled = true;
        res.cancelled = true;
        return out;
    };

    // Audio feeding: 20 ms PCM chunks interleaved with video, exactly
    // totalAudioFrames long (last chunk truncated) so A/V durations match.
    std::vector<int16_t> audioChunk(kAudioChunkFrames * kOutAudioChannels);
    uint64_t audioFramesFed = 0;
    auto feedAudioFor = [&](int64_t upToTs100ns, bool tailPhase) -> HRESULT {
        if (!includeAudio) return S_OK;
        while (audioFramesFed < totalAudioFrames) {
            if (isCancelled()) return E_ABORT;
            const int64_t chunkTs = OutputAudioChunkTimeStamp100ns(audioFramesFed);
            if (upToTs100ns >= 0 && chunkTs >= upToTs100ns) break;
            const uint32_t framesThisChunk = static_cast<uint32_t>(
                std::min<uint64_t>(kAudioChunkFrames, totalAudioFrames - audioFramesFed));
            if (tailPhase) {
                const double frac = std::clamp(
                    static_cast<double>(audioFramesFed) / static_cast<double>(std::max<uint64_t>(1, totalAudioFrames)),
                    0.0, 1.0);
                reportProgress(0.88 + 0.04 * frac);
            }
            if (!audio.Render(rangeStartFrame + static_cast<int64_t>(audioFramesFed), framesThisChunk,
                              audioChunk.data(), opts.cancelFlag)) {
                return E_ABORT;
            }
            const int64_t dur = OutputAudioChunkTimeStamp100ns(audioFramesFed + framesThisChunk) - chunkTs;
            ComPtr<IMFSample> aSample;
            HRESULT ahr = BuildPcmSample(audioChunk.data(), framesThisChunk, chunkTs, dur, aSample);
            if (FAILED(ahr)) return ahr;
            ahr = sink.writer->WriteSample(sink.audioStreamIdx, aSample.Get());
            if (FAILED(ahr)) return ahr;
            audioFramesFed += framesThisChunk;
        }
        return S_OK;
    };

    const size_t frameBytes = static_cast<size_t>(outW) * outH * 3u / 2u;
    std::vector<uint8_t> frame(frameBytes);
    std::vector<uint8_t> freezeFrame; // cached frozen frame for the current Freeze segment
    int freezePlanIndex = -2;         // plan index of the cached freeze (-2 = none)
    int64_t freezeSrcTime = -1;
    uint64_t videoFramesWritten = 0;
    int64_t videoDurationTs = 0;
    size_t segCursor = 0;

    // v0.9: a range starting inside the opening keeps the poster the preview
    // shows -- the timeline's first non-black picture with the source-aligned
    // overlays of that moment under an identity view -- instead of a poster
    // of the range start. Same request shape as the frame loop below.
    if (posterClip && posterWanted && compositorActive && posterSourceIndex >= 0) {
        SourceVideoReader* rd = readersByPlanIndex[static_cast<size_t>(posterSourceIndex)];
        const EditMediaSource* posterSource = planSources[static_cast<size_t>(posterSourceIndex)];
        const int64_t posterTimelineT = std::max<int64_t>(0, posterClip->timelineStart100ns);
        const int64_t posterSrcTime = (posterClip->kind == EditClipKind::Media)
            ? MapOutputTimeToClipSource(*posterClip, posterTimelineT)
            : posterClip->sourceIn100ns;
        const std::vector<uint8_t>* posterSrcFrame = rd->FrameAt(posterSrcTime);
        if (!posterSrcFrame) {
            if (rd->lastError == "cancelled") return cancelExport();
            return failExport(ErrorInfo::Make(
                ErrorCode::MediaFoundationError, "开场海报帧解码失败（" + rd->sourceId + "）：" + rd->lastError));
        }
        std::vector<uint8_t> posterFrame(frameBytes);
        if (posterSrcFrame->size() == frameBytes) {
            std::memcpy(posterFrame.data(), posterSrcFrame->data(), frameBytes);
        } else if (!ScaleNv12Letterbox(
                       posterSrcFrame->data(), rd->frameW, rd->frameH, posterFrame.data(), frameBytes, outW, outH)) {
            return failExport(ErrorInfo::Make(ErrorCode::RuntimeError, "开场海报帧缩放失败。"));
        }
        CompositorFrameState posterState{};
        if (posterSource == primarySource && !cursorTrack.IsEmpty()) {
            posterState.cursor = cursorTrack.Evaluate(static_cast<double>(posterSrcTime) / 1e7, compositorSettings);
        }
        MotionCompositeRequest preq{};
        preq.nv12Data = posterFrame.data();
        preq.nv12Bytes = frameBytes;
        preq.width = outW;
        preq.height = outH;
        preq.frame = posterState;
        preq.settings = compositorSettings;
        preq.motion.subframes.push_back(MotionViewState{});
        preq.letterbox = export_detail::LetterboxDstRect(rd->frameW, rd->frameH, outW, outH);
        preq.supersample = 1;
        preq.capturePoster = true;
        preq.writeNv12InPlace = true;   // the composite output itself is discarded
        ErrorInfo posterErr = frameCompositor.CompositeMotionFrame(preq);
        if (!posterErr.Ok()) return failExport(posterErr);
        posterCaptured = true;
    }

    for (uint64_t n = 0; n < totalVideoFrames; ++n) {
        if (isCancelled()) return cancelExport();
        const int64_t outTs = OutputFrameTimeStamp100ns(n, opts.fps);
        const int64_t outDur = OutputFrameTimeStamp100ns(n + 1, opts.fps) - outTs;
        while (segCursor + 1 < segments.size() && segments[segCursor].outEnd100ns <= outTs) ++segCursor;
        const ExportSegment& seg = segments[segCursor];
        int64_t srcTime = seg.srcStart100ns;
        bool primarySegment = false;
        const EditMediaSource* segSource = (seg.sourceIndex >= 0) ? planSources[static_cast<size_t>(seg.sourceIndex)] : nullptr;
        const bool isBlack = (seg.kind == EditClipKind::Black) || !segSource;
        const bool preComposited = seg.prerendered;   // v0.14 cache chunk: picture complete, never composed again
        bool havePicture = false;
        const std::vector<uint8_t>* rawSceneSrcFrame = nullptr;
        uint32_t rawSceneSrcW = outW;
        uint32_t rawSceneSrcH = outH;

        if (preComposited) {
            // v0.14 pre-render cache: the composed frame comes ready-made from
            // the cached chunk (same frame grid as this export; indexed from
            // the chunk's first frame, see PrerenderChunkFrameAt).
            SourceVideoReader* rd = prerenderReaders[static_cast<size_t>(seg.prerenderIndex)].get();
            rd->cancelFlag = opts.cancelFlag;
            const double relFrames = static_cast<double>(range.start100ns + outTs - seg.prerenderChunkStart100ns) *
                static_cast<double>(opts.fps) / 1e7;
            const int64_t idx = std::max<int64_t>(0, static_cast<int64_t>(std::floor(relFrames + 1e-6)));
            const std::vector<uint8_t>* srcFrame = PrerenderChunkFrameAt(
                *rd, seg.prerenderChunkFirstFrameTs100ns, static_cast<uint64_t>(idx), opts.fps);
            if (!srcFrame) {
                if (rd->lastError == "cancelled") return cancelExport();
                return failExport(ErrorInfo::Make(
                    ErrorCode::MediaFoundationError, "预渲染缓存片段解码失败：" + rd->lastError));
            }
            if (srcFrame->size() == frameBytes) {
                std::memcpy(frame.data(), srcFrame->data(), frameBytes);
            } else if (!ScaleNv12Letterbox(
                           srcFrame->data(), rd->frameW, rd->frameH, frame.data(), frameBytes, outW, outH)) {
                return failExport(ErrorInfo::Make(ErrorCode::RuntimeError, "预渲染缓存帧缩放失败。"));
            }
            havePicture = true;
            ++prerenderFrames;
        } else if (!isBlack) {
            if (seg.kind == EditClipKind::Media) {
                srcTime = MapOutputTimeToClipSource(*seg.clip, range.start100ns + outTs);
                SourceVideoReader* rd = readersByPlanIndex[static_cast<size_t>(seg.sourceIndex)];
                const std::vector<uint8_t>* srcFrame = rd->FrameAt(srcTime);
                if (!srcFrame) {
                    if (rd->lastError == "cancelled") return cancelExport();
                    return failExport(ErrorInfo::Make(
                        ErrorCode::MediaFoundationError,
                        "源视频 " + segSource->id + " 解码失败：" + rd->lastError));
                }
                if (scenePath) {
                    rawSceneSrcFrame = srcFrame;
                    rawSceneSrcW = rd->frameW;
                    rawSceneSrcH = rd->frameH;
                } else if (srcFrame->size() == frameBytes) {
                    std::memcpy(frame.data(), srcFrame->data(), frameBytes);
                } else if (!ScaleNv12Letterbox(
                               srcFrame->data(), rd->frameW, rd->frameH, frame.data(), frameBytes, outW, outH)) {
                    return failExport(ErrorInfo::Make(ErrorCode::RuntimeError, "源视频帧缩放失败。"));
                }
                havePicture = true;
            } else { // Freeze: hold the frame at clip.sourceIn for the whole segment
                if (freezePlanIndex != seg.sourceIndex || freezeSrcTime != seg.clip->sourceIn100ns) {
                    SourceVideoReader* rd = readersByPlanIndex[static_cast<size_t>(seg.sourceIndex)];
                    const std::vector<uint8_t>* srcFrame = rd->FrameAt(seg.clip->sourceIn100ns);
                    if (!srcFrame) {
                        if (rd->lastError == "cancelled") return cancelExport();
                        return failExport(ErrorInfo::Make(
                            ErrorCode::MediaFoundationError,
                            "定格帧解码失败（" + segSource->id + "）：" + rd->lastError));
                    }
                    if (scenePath) {
                        freezeFrame = *srcFrame;
                    } else {
                        freezeFrame.resize(frameBytes);
                        if (srcFrame->size() == frameBytes) {
                            std::memcpy(freezeFrame.data(), srcFrame->data(), frameBytes);
                        } else if (!ScaleNv12Letterbox(
                                       srcFrame->data(), rd->frameW, rd->frameH, freezeFrame.data(), frameBytes, outW, outH)) {
                            return failExport(ErrorInfo::Make(ErrorCode::RuntimeError, "定格帧缩放失败。"));
                        }
                    }
                    freezePlanIndex = seg.sourceIndex;
                    freezeSrcTime = seg.clip->sourceIn100ns;
                }
                if (scenePath) {
                    SourceVideoReader* rd = readersByPlanIndex[static_cast<size_t>(seg.sourceIndex)];
                    rawSceneSrcFrame = &freezeFrame;
                    rawSceneSrcW = rd->frameW;
                    rawSceneSrcH = rd->frameH;
                } else {
                    std::memcpy(frame.data(), freezeFrame.data(), frameBytes);
                }
                havePicture = true;
            }
            primarySegment = (segSource == primarySource);
            if (!havePicture && !scenePath) FillNv12Black(frame.data(), frameBytes, outW, outH);
        } else if (!scenePath) {
            FillNv12Black(frame.data(), frameBytes, outW, outH);
        }

        // Overlays at the mapped source time (same evaluation for both paths).
        const int64_t absTimelineT = range.start100ns + outTs;
        CompositorFrameState frameState{};
        if (compositorActive && !isBlack && primarySegment) {
            const double frameTimeSec = static_cast<double>(srcTime) / 1e7;
            if (!cursorTrack.IsEmpty()) {
                frameState.cursor = cursorTrack.Evaluate(frameTimeSec, compositorSettings);
            }
            if (!keyHintTrack.IsEmpty()) {
                frameState.keyHints = keyHintTrack.Evaluate(frameTimeSec, compositorSettings);
            }
        }
        if (subtitlesActive) {
            frameState.subtitle = EvaluateSubtitleFrame(timeline.subtitles, absTimelineT);
        }
        const bool hasSubtitleToDraw = frameState.subtitle.visible;
        if (hasSubtitleToDraw) ++subtitleFrames;
        const bool hasOverlayToDraw =
            frameState.cursor.visible ||
            !frameState.cursor.activeClicks.empty() ||
            !frameState.keyHints.empty();

        // Camera PiP: apply ±10s multi-anchor sync offset when v0.10 scene is active.
        EvaluatedSceneFrameState prelimScene{};
        if (scenePath && !preComposited) {
            prelimScene = EvaluateSceneFrame(
                timeline, absTimelineT, outW, outH,
                cameraReader.width > 0 ? cameraReader.width : 1920u,
                cameraReader.height > 0 ? cameraReader.height : 1080u,
                nullptr, &legacyCamFallback);
        }
        bool cameraFrameReady = false;
        if (hasCamera && !isBlack && primarySegment) {
            const int64_t camTargetTs = scenePath
                ? scene_pipeline::ResolveCameraTargetTimeWithSync100ns(
                      screenClock, cameraReader.clock, srcTime, absTimelineT, prelimScene.cameraSyncCurve)
                : cameraReader.clock.InverseMapTrackTime100ns(
                      screenClock.MapTrackTime100ns(srcTime));
            cameraReader.AdvanceCameraTo(static_cast<LONGLONG>(camTargetTs));
            cameraFrameReady = cameraReader.latest.valid;
        }

        uint64_t htmlLayerCount = 0;
        if (scenePath && !preComposited) {
            motion_pipeline::MotionFramePlan plan{};
            if (motionActive && !isBlack && havePicture) {
                const FittedRect letterbox = export_detail::LetterboxDstRect(rawSceneSrcW, rawSceneSrcH, outW, outH);
                const bool drawPip = hasCamera && primarySegment && cameraFrameReady;
                const EvaluatedCursorState* cursorPtr =
                    (primarySegment && frameState.cursor.visible) ? &frameState.cursor : nullptr;
                const PipLayout* pipPtr = drawPip ? &camPip : nullptr;
                const MotionEvalContext motionCtx = motion_pipeline::BuildMotionEvalContext(
                    outW, outH, letterbox, cursorPtr, pipPtr);
                plan = motion_pipeline::PlanMotionFrame(
                    timeline, frameCompositor, absTimelineT, outDur, motionCtx, true);
            }
            const ScreenFocusRegion focusRegion = scene_pipeline::BuildScreenFocusFromMotion(plan.frame);
            const uint32_t camSrcW = cameraFrameReady ? cameraReader.latest.width : 1920u;
            const uint32_t camSrcH = cameraFrameReady ? cameraReader.latest.height : 1080u;
            const EvaluatedSceneFrameState evalScene = EvaluateSceneFrame(
                timeline, absTimelineT, outW, outH, camSrcW, camSrcH,
                plan.motionActive ? &focusRegion : nullptr, &legacyCamFallback);

            const double timelineSec = static_cast<double>(absTimelineT) / 1e7;
            const uint8_t* wp1 = nullptr;
            uint32_t wp1W = 0, wp1H = 0;
            const uint8_t* wp2 = nullptr;
            uint32_t wp2W = 0, wp2H = 0;
            if (evalScene.backgroundEnabled) {
                wallpaperCache.Fetch(evalScene.background, timelineSec, wp1, wp1W, wp1H, opts.cancelFlag, &res.warnings);
            }
            if (evalScene.hasSecondaryBackground) {
                wallpaperCache.Fetch(evalScene.secondaryBackground, timelineSec, wp2, wp2W, wp2H, opts.cancelFlag, &res.warnings);
            }

            // v0.12 visual overlays: one evaluation for preview and export; overlay
            // frames are decoded with the same floor rule as the main track.
            EvaluatedVisualFrame evalVisual = EvaluateVisualFrame(timeline, absTimelineT);
            std::vector<VisualBitmapRef> overlayFrames;
            std::vector<VisualBitmapRef> stickerImages;
            overlayFrames.reserve(evalVisual.layers.size());
            stickerImages.reserve(evalVisual.layers.size());
            if (evalVisual.active) {
                for (const EvaluatedVisualLayer& layer : evalVisual.layers) {
                    if (layer.overlay) {
                        const EditMediaSource* src = timeline.FindSource(layer.overlay->sourceId);
                        if (!src) continue;
                        auto sp = ResolveEditSourcePathUtf8(*src, packageDirUtf8);
                        if (!sp.Ok()) continue;
                        VisualAssetCache::OverlayFrame frame;
                        ErrorInfo fErr = visualAssets.FetchOverlayFrame(
                            sp.value, layer.overlay->SourceTimeAt(absTimelineT), frame, opts.cancelFlag);
                        if (!fErr.Ok()) {
                            if (fErr.code == ErrorCode::Cancelled) return cancelExport();
                            return failExport(ErrorInfo::Make(fErr.code,
                                "画中画视频 " + src->id + " 解码失败：" + fErr.message));
                        }
                        VisualBitmapRef ref{};
                        ref.id = layer.id;
                        ref.bgra = frame.bgra->data();
                        ref.width = frame.width;
                        ref.height = frame.height;
                        // Co-own the buffer: two layers on the same source decode two
                        // different frames, and both must survive until the composite.
                        ref.keepAlive = frame.bgra;
                        overlayFrames.push_back(std::move(ref));
                    } else if (layer.sticker) {
                        std::shared_ptr<const VisualImage> img;
                        ErrorInfo sErr = visualAssets.FetchSticker(packageDirUtf8, layer.sticker->imagePath, img);
                        if (!sErr.Ok()) {
                            return failExport(ErrorInfo::Make(sErr.code, "贴纸图像加载失败：" + sErr.message, sErr.hresult));
                        }
                        VisualBitmapRef ref{};
                        ref.id = layer.id;
                        ref.bgra = img->bgra.data();
                        ref.width = img->width;
                        ref.height = img->height;
                        ref.premultiplied = true;
                        ref.serial = img->serial;
                        ref.keepAlive = std::move(img);
                        stickerImages.push_back(std::move(ref));
                    }
                }
            }

            SceneCompositeRequest sreq{};
            sreq.sourceNv12 = (!isBlack && rawSceneSrcFrame) ? rawSceneSrcFrame->data() : nullptr;
            sreq.sourceNv12Bytes = (!isBlack && rawSceneSrcFrame) ? rawSceneSrcFrame->size() : 0u;
            sreq.sourceWidth = rawSceneSrcW;
            sreq.sourceHeight = rawSceneSrcH;
            sreq.blackFrame = isBlack || !havePicture;
            sreq.canvasWidth = outW;
            sreq.canvasHeight = outH;
            sreq.timelineSec = timelineSec;
            sreq.scene = evalScene;
            sreq.wallpaperBgra = wp1;
            sreq.wallpaperWidth = wp1W;
            sreq.wallpaperHeight = wp1H;
            sreq.secondaryWallpaperBgra = wp2;
            sreq.secondaryWallpaperWidth = wp2W;
            sreq.secondaryWallpaperHeight = wp2H;
            sreq.frame = frameState;
            sreq.settings = compositorSettings;
            sreq.cursorInSourcePixels = true;
            sreq.motion = plan.frame;
            sreq.supersample = plan.supersample;
            sreq.capturePoster = posterWanted && !posterCaptured;
            sreq.drawCamera = hasCamera && primarySegment && cameraFrameReady;
            if (sreq.drawCamera) {
                const export_detail::CameraFrameStore& cam = cameraReader.latest;
                ConvertPlanarNv12ToBgraBt709(cam.y.data(), cam.uv.data(), cam.width, cam.height, cameraBgra);
                sreq.cameraBgra = cameraBgra.data();
                sreq.cameraWidth = cam.width;
                sreq.cameraHeight = cam.height;
            }
            sreq.visual = std::move(evalVisual);
            sreq.overlayFrames = std::move(overlayFrames);
            sreq.stickerImages = std::move(stickerImages);

            // v0.14 HTML motion: every active layer (transition first, then
            // the overlay lanes) is rendered offline at exactly this output
            // time and drawn full-canvas above the camera picture.
            if (htmlActive) {
                const EvaluatedHtmlMotionFrame evalHtml = EvaluateHtmlMotionFrame(timeline, absTimelineT);
                const bool cameraVisible = hasCamera && primarySegment && cameraFrameReady &&
                    evalScene.cameraGeometry.visible;
                bool slotAssigned = false;
                std::vector<std::shared_ptr<HtmlMotionBitmap>> htmlBitmaps;
                htmlBitmaps.reserve(evalHtml.layers.size());
                for (const EvaluatedHtmlMotionLayer& layer : evalHtml.layers) {
                    if (!layer.data || layer.alpha <= 1e-4) continue;
                    const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(layer.data->templateId);
                    if (!tpl) continue;
                    const bool slotHere = cameraVisible && !slotAssigned && layer.data->showCameraSlot && tpl->hasCameraSlot;
                    auto bitmap = std::make_shared<HtmlMotionBitmap>();
                    const HtmlMotionRenderRequest hreq = MakeHtmlMotionRenderRequest(
                        *layer.data, layer.localSec, outW, outH, slotHere, false, packageDirUtf8);
                    ErrorInfo hErr = htmlEngine.RenderFrame(hreq, *bitmap);
                    if (!hErr.Ok()) return failExport(hErr);
                    if (slotHere) {
                        slotAssigned = true;
                        sreq.htmlCameraSlotActive = true;
                        sreq.htmlCameraSlotRect = layer.data->cameraSlotRect;
                        sreq.htmlCameraSlotRadius = layer.data->slotCornerRadius;
                    }
                    HtmlLayerBitmapRef ref{};
                    ref.id = layer.id;
                    ref.bgra = bitmap->bgra.data();
                    ref.width = bitmap->width;
                    ref.height = bitmap->height;
                    ref.alpha = layer.alpha;
                    ref.keepAlive = bitmap;
                    htmlBitmaps.push_back(std::move(bitmap));
                    sreq.htmlLayers.push_back(std::move(ref));
                }
                htmlLayerCount = sreq.htmlLayers.size();
            }
            sreq.outNv12 = frame.data();
            sreq.outNv12Bytes = frameBytes;
            ErrorInfo sceneErr = frameCompositor.CompositeSceneFrame(sreq);
            if (!sceneErr.Ok()) return failExport(sceneErr);
            if (sreq.capturePoster) posterCaptured = true;
            if (sreq.drawCamera && evalScene.cameraGeometry.visible) ++cameraPipFrames;
            if (plan.motionActive) ++motionFrames;
            if (htmlLayerCount > 0) ++htmlFrames;
        } else if (motionActive && !isBlack && havePicture && !preComposited) {
            // v0.9: letterboxed 1x picture + source-aligned overlays -> GPU
            // warp (zoom / 3D / opening, vignette, motion blur, DoF) -> poster
            // -> GPU camera PiP + canvas-aligned key hints. One evaluation for
            // preview and export (motion_pipeline.h); black frames stay black.
            const SourceVideoReader* segRd = (seg.sourceIndex >= 0)
                ? readersByPlanIndex[static_cast<size_t>(seg.sourceIndex)]
                : nullptr;
            const uint32_t picW = segRd ? segRd->frameW : outW;
            const uint32_t picH = segRd ? segRd->frameH : outH;
            const FittedRect letterbox = export_detail::LetterboxDstRect(picW, picH, outW, outH);
            const bool drawPip = hasCamera && primarySegment && cameraFrameReady;
            const EvaluatedCursorState* cursorPtr =
                (primarySegment && frameState.cursor.visible) ? &frameState.cursor : nullptr;
            const PipLayout* pipPtr = drawPip ? &camPip : nullptr;
            const MotionEvalContext motionCtx = motion_pipeline::BuildMotionEvalContext(
                outW, outH, letterbox, cursorPtr, pipPtr);
            const motion_pipeline::MotionFramePlan plan = motion_pipeline::PlanMotionFrame(
                timeline, frameCompositor, range.start100ns + outTs, outDur, motionCtx, true);

            MotionCompositeRequest req{};
            req.nv12Data = frame.data();
            req.nv12Bytes = frameBytes;
            req.width = outW;
            req.height = outH;
            req.frame = frameState;
            req.settings = compositorSettings;
            req.motion = plan.frame;
            req.letterbox = letterbox;
            req.supersample = plan.supersample;
            req.capturePoster = posterWanted && !posterCaptured;
            req.drawCameraPip = drawPip;
            if (drawPip) {
                const export_detail::CameraFrameStore& cam = cameraReader.latest;
                ConvertPlanarNv12ToBgraBt709(cam.y.data(), cam.uv.data(), cam.width, cam.height, cameraBgra);
                req.cameraBgra = cameraBgra.data();
                req.cameraWidth = cam.width;
                req.cameraHeight = cam.height;
                req.pip = camPip;
                req.cameraMirror = camMirror;
            }
            req.writeNv12InPlace = true;
            ErrorInfo motionErr = frameCompositor.CompositeMotionFrame(req);
            if (!motionErr.Ok()) return failExport(motionErr);
            if (req.capturePoster) posterCaptured = true;
            if (drawPip) ++cameraPipFrames;
            ++motionFrames;
        } else if (!preComposited) {
            // A pre-rendered frame arrives complete (cursor, camera, motion,
            // scene, HTML layers and v0.13 subtitles are baked into the chunk):
            // composing here again would draw the subtitles twice.
            if (cameraFrameReady) {
                const bool composed = export_detail::CompositeCameraPipNv12Checked(
                    frame.data(), frameBytes, outW, outH, cameraReader.latest, camPip, camMirror);
                if (composed) ++cameraPipFrames;
            }

            if (compositorActive && ((!isBlack && primarySegment && hasOverlayToDraw) || hasSubtitleToDraw)) {
                ErrorInfo compErr = frameCompositor.CompositeNv12FrameInPlace(
                    frame.data(), frameBytes, outW, outH, frameState, compositorSettings);
                if (!compErr.Ok()) return failExport(compErr);
            }
        }

        if (isCancelled()) return cancelExport();
        if (includeAudio) {
            const HRESULT ahr = feedAudioFor(outTs + outDur, false);
            if (isCancelled()) return cancelExport();
            if (FAILED(ahr)) {
                return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "写入音频采样失败：" + FormatHResult(ahr), ahr));
            }
        }
        ComPtr<IMFSample> sample;
        const HRESULT vhr = BuildNv12SampleFromBuffer(frame.data(), outW, outH, outTs, outDur, sample);
        if (FAILED(vhr)) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "准备导出视频帧失败：" + FormatHResult(vhr), vhr));
        }
        const HRESULT whr = sink.writer->WriteSample(sink.videoStreamIdx, sample.Get());
        if (FAILED(whr)) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "写入导出视频帧失败：" + FormatHResult(whr), whr));
        }
        videoDurationTs = outTs + outDur;
        ++videoFramesWritten;
        {
            const double frac = std::clamp(static_cast<double>(videoDurationTs) / static_cast<double>(totalDur100ns), 0.0, 1.0);
            reportProgress(0.05 + 0.83 * frac);
        }
    }

    if (includeAudio) {
        const HRESULT ahr = feedAudioFor(-1, true);
        if (isCancelled()) return cancelExport();
        if (FAILED(ahr)) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "写入尾部音频采样失败：" + FormatHResult(ahr), ahr));
        }
    }
    if (videoFramesWritten == 0) {
        return failExport(ErrorInfo::Make(ErrorCode::RuntimeError, "时间线未产生任何视频帧。"));
    }
    if (isCancelled()) return cancelExport();

    HRESULT hr = sink.writer->Finalize();
    sink.writer.Reset();
    for (auto& r : readers) r->reader.Reset();
    for (auto& r : prerenderReaders) r->reader.Reset();
    cameraReader.reader.Reset();
    wallpaperCache.Clear();
    visualAssets.Clear();
    if (FAILED(hr)) {
        std::filesystem::remove(tempPath, ec);
        res.error = ErrorInfo::Make(ErrorCode::MediaFoundationError, "导出 MP4 收尾失败：" + FormatHResult(hr), hr);
        return res;
    }
    if (hasCamera && cameraPipFrames == 0) {
        res.warnings.push_back("摄像头轨未解码出任何可对齐的视频帧，已仅导出屏幕画面。");
    }

    // Per-track durations on the temp file before the atomic replace.
    {
        const double videoDurationSec = static_cast<double>(videoDurationTs) / 1e7;
        const double audioDurationSec = (includeAudio && audioFramesFed > 0)
            ? static_cast<double>(audioFramesFed) / static_cast<double>(kOutAudioSampleRate)
            : 0.0;
        Mp4DurationFinalizeResult fin = FinalizeMp4TrackDurations(
            PathToUtf8(tempPath), videoDurationSec, audioDurationSec, false);
        if (!fin.success) {
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
            res.error = ErrorInfo::Make(
                ErrorCode::IoError,
                "导出 MP4 时长规范化失败：" + (fin.error.empty() ? std::string("未知错误") : fin.error));
            return res;
        }
    }
    reportProgress(0.95);
    if (isCancelled()) return cancelExport();
    {
        ErrorInfo repErr = ReplaceFileAtomically(PathToUtf8(tempPath), PathToUtf8(outputPath));
        if (!repErr.Ok()) {
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
            res.error = ErrorInfo::Make(ErrorCode::IoError, "写入导出 MP4 失败：" + repErr.message);
            return res;
        }
    }
    res.success = true;
    res.outputPath = PathToUtf8(outputPath);
    res.fileSizeBytes = std::filesystem::file_size(outputPath, ec);
    res.compositorApplied = compositorActive;
    res.motionApplied = motionActive;
    res.motionFrames = motionFrames;
    res.motionSupersample = motionActive ? motionQuality.supersample : 1;
    res.motionMaxSubframes = motionActive ? motionQuality.maxSubframes : 1;
    res.posterCaptured = posterCaptured;
    res.sceneApplied = sceneActive;
    res.visualApplied = visualActive;
    res.clampedForCodec = outDims.clampedForCodec;
    res.subtitlesApplied = subtitlesActive && subtitleFrames > 0;
    res.subtitleFrames = subtitleFrames;
    res.videoFramesWritten = videoFramesWritten;
    res.audioFramesWritten = audioFramesFed;
    res.htmlApplied = htmlActive;
    res.htmlFrames = htmlFrames;
    res.prerenderSegmentsUsed = prerenderSegmentsUsed;
    res.prerenderFrames = prerenderFrames;
    reportProgress(1.0);
    return res;
}

// ---------------------------------------------------------------------------
// v0.11 audio-only export (.m4a) & whole-timeline analysis
// ---------------------------------------------------------------------------

namespace {

// Structure + range checks shared by the audio-only export and the analysis.
ErrorInfo ValidateAudioExportRequest(const TimelineExportOptions& opts, const EditTimeline& timeline) {
    const std::vector<ErrorInfo> structural = ValidateEditTimeline(timeline);
    if (!structural.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线结构无效：" + JoinErrors(structural));
    }
    if (timeline.clips.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线为空，没有可导出的片段。");
    }
    const int64_t total = timeline.Duration100ns();
    if (opts.rangeStart100ns < 0 || opts.rangeStart100ns >= total) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围起点超出时间线（0–" + std::to_string(total) + "）。");
    }
    if (opts.rangeEnd100ns >= 0) {
        if (opts.rangeEnd100ns <= opts.rangeStart100ns) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围终点必须大于起点。");
        }
        if (opts.rangeEnd100ns > total) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围终点超出时间线末尾。");
        }
    }
    return ErrorInfo::Success();
}

std::string SanitizedTempTag(const std::string& tag) {
    std::string sanitized;
    for (unsigned char ch : tag) {
        if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= 'a' && ch <= 'z') || ch == '_' || ch == '-') {
            sanitized.push_back(static_cast<char>(ch));
        }
    }
    return sanitized;
}

} // namespace

TimelineAudioAnalysis AnalyzeTimelineAudioMix(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const std::atomic<bool>* cancelFlag,
    bool measureLoudness) {
    TimelineAudioAnalysis out{};
    ScopedMfInit mfGuard;
    if (!mfGuard.MfStarted()) {
        out.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "Media Foundation 初始化失败：" + FormatHResult(mfGuard.MfHresult()));
        return out;
    }
    auto manifestRes = ReadProjectManifest(packageDirUtf8);
    if (!manifestRes.Ok()) {
        out.error = manifestRes.error;
        return out;
    }
    std::vector<KeyEventRecord> keyEvents;
    std::vector<MouseEventRecord> mouseEvents;
    bool eventsCancelled = false;
    LoadSynthEventTracks(
        manifestRes.value, PathFromUtf8(packageDirUtf8), cancelFlag, keyEvents, mouseEvents, &eventsCancelled);
    if (eventsCancelled) {
        out.cancelled = true;
        out.error = ErrorInfo::Make(ErrorCode::Cancelled, "音频分析已取消。");
        return out;
    }
    TimelineAudioPipeline pipe;
    ErrorInfo err = pipe.Open(
        timeline, manifestRes.value, packageDirUtf8, keyEvents, mouseEvents, &out.warnings, cancelFlag, measureLoudness);
    if (pipe.cancelled || err.code == ErrorCode::Cancelled) {
        out.cancelled = true;
        out.error = ErrorInfo::Make(ErrorCode::Cancelled, "音频分析已取消。");
        return out;
    }
    if (!err.Ok()) {
        out.error = err;
        return out;
    }
    out.totalFrames = pipe.engine.TotalFrames();
    out.duckingApplied = timeline.audio.ducking.enabled;
    out.duckEnvelope = pipe.engine.DuckEnvelope();
    const AudioMixLoudness& l = pipe.engine.Loudness();
    out.loudnessApplied = timeline.audio.loudness.enabled;
    out.loudnessFromCache = pipe.loudnessFromCache;
    out.loudnessGainDb = l.gainDb;
    out.integratedLufs = l.integratedLufs;
    out.momentaryMaxLufs = l.momentaryMaxLufs;
    out.shortTermMaxLufs = l.shortTermMaxLufs;
    out.samplePeakDbfs = l.samplePeakDbfs;
    out.gated = l.gated;
    out.success = true;
    return out;
}

TimelineAudioExportResult ExportEditTimelineToM4a(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const std::string& outputPathUtf8,
    const TimelineExportOptions* options)
{
    TimelineAudioExportResult res{};
    res.audioKbps = kTimelineExportAudioKbps;
    const TimelineExportOptions opts = options ? *options : TimelineExportOptions{};
    auto isCancelled = [&]() -> bool {
        return opts.cancelFlag && opts.cancelFlag->load();
    };
    double lastProgress = -1.0;
    auto reportProgress = [&](double p) {
        if (!opts.progressCallback) return;
        p = std::clamp(p, 0.0, 1.0);
        if (p < lastProgress) p = lastProgress;
        if (lastProgress < 0.0 || p >= 1.0 || p - lastProgress >= 0.005) {
            lastProgress = p;
            opts.progressCallback(p);
        }
    };
    if (isCancelled()) {
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
        return res;
    }
    reportProgress(0.0);

    ErrorInfo valid = ValidateAudioExportRequest(opts, timeline);
    if (!valid.Ok()) {
        res.error = valid;
        return res;
    }
    // The mix only reads video sources (main track + B-Roll audio); a missing
    // sticker image is a video-only problem and must not block the .m4a.
    const std::vector<ErrorInfo> missing = ValidateEditSourceFiles(timeline, packageDirUtf8, EditSourceFileScope::AudioMix);
    if (!missing.empty()) {
        res.error = ErrorInfo::Make(ErrorCode::IoError, "时间线引用的媒体文件缺失或无效：" + JoinErrors(missing) +
            "。请使用 --timeline-relink 重新链接后再导出。");
        return res;
    }
    const TimelineExportRange range = ResolveTimelineExportRange(timeline, opts);
    if (range.Duration100ns() <= 0) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "导出范围为空。");
        return res;
    }
    res.duration100ns = range.Duration100ns();

    // Output path (same rules as the MP4 export with the .m4a extension).
    std::string manifestName;
    {
        auto manifestRes = ReadProjectManifest(packageDirUtf8);
        if (manifestRes.Ok()) manifestName = manifestRes.value.name;
    }
    auto outRes = ResolveAudioExportOutputPath(packageDirUtf8, manifestName, outputPathUtf8);
    if (!outRes.Ok()) {
        res.error = outRes.error;
        return res;
    }
    const std::filesystem::path outputPath = PathFromUtf8(outRes.value);
    auto sameAsOutput = [&](const std::string& pathUtf8) -> bool {
        return AreSameFilePath(pathUtf8, outRes.value);
    };
    for (const auto& source : timeline.sources) {
        auto sp = ResolveEditSourcePathUtf8(source, packageDirUtf8);
        if (sp.Ok() && sameAsOutput(sp.value)) {
            res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "导出 M4A 路径不能与时间线引用的媒体文件相同：" + sp.value);
            return res;
        }
    }
    for (const auto& source : timeline.audio.sources) {
        auto sp = ResolveAudioSourcePathUtf8(source, packageDirUtf8);
        if (sp.Ok() && sameAsOutput(sp.value)) {
            res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "导出 M4A 路径不能与时间线引用的音频文件相同：" + sp.value);
            return res;
        }
    }
    if (outputPath.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(outputPath.parent_path()));
        if (!dirErr.Ok()) {
            res.error = dirErr;
            return res;
        }
    }

    // ------------------------------------------------------------------
    // Mix -> AAC
    // ------------------------------------------------------------------
    ScopedMfInit mfGuard;
    if (!mfGuard.MfStarted()) {
        res.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "Media Foundation 初始化失败：" + FormatHResult(mfGuard.MfHresult()));
        return res;
    }
    auto manifestRes = ReadProjectManifest(packageDirUtf8);
    if (!manifestRes.Ok()) {
        res.error = manifestRes.error;
        return res;
    }
    std::vector<KeyEventRecord> keyEvents;
    std::vector<MouseEventRecord> mouseEvents;
    bool eventsCancelled = false;
    LoadSynthEventTracks(
        manifestRes.value, PathFromUtf8(packageDirUtf8), opts.cancelFlag, keyEvents, mouseEvents, &eventsCancelled);
    if (eventsCancelled) {
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
        return res;
    }
    TimelineAudioPipeline audio;
    ErrorInfo audioErr = audio.Open(
        timeline, manifestRes.value, packageDirUtf8, keyEvents, mouseEvents, &res.warnings, opts.cancelFlag);
    if (audio.cancelled || audioErr.code == ErrorCode::Cancelled) {
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
        return res;
    }
    if (!audioErr.Ok()) {
        res.error = audioErr;
        return res;
    }
    res.audioDuckingApplied = timeline.audio.ducking.enabled;
    res.audioLoudnessApplied = timeline.audio.loudness.enabled;
    res.audioLoudnessGainDb = audio.engine.Loudness().gainDb;
    res.audioIntegratedLufs = audio.engine.Loudness().integratedLufs;
    res.audioLoudnessFromCache = audio.loudnessFromCache;
    reportProgress(0.08);
    if (isCancelled()) {
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。");
        return res;
    }

    const std::string sanitizedTempTag = SanitizedTempTag(opts.tempFileTag);
    const std::string tempSuffix = sanitizedTempTag.empty()
        ? std::string(".partial.m4a")
        : ("." + sanitizedTempTag + ".partial.m4a");
    const std::filesystem::path tempPath = PathFromUtf8(outRes.value + tempSuffix);
    std::error_code ec;
    std::filesystem::remove(tempPath, ec);

    ExportSink sink{};
    ErrorInfo sinkErr = TryCreateAudioOnlySink(tempPath.wstring(), true, sink);
    if (!sinkErr.Ok()) {
        sink.writer.Reset();
        std::filesystem::remove(tempPath, ec);
        sinkErr = TryCreateAudioOnlySink(tempPath.wstring(), false, sink);
    }
    if (!sinkErr.Ok()) {
        std::filesystem::remove(tempPath, ec);
        res.error = sinkErr;
        return res;
    }
    auto failExport = [&](ErrorInfo err) -> TimelineAudioExportResult {
        sink.writer.Reset();
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        res.success = false;
        res.cancelled = false;
        res.error = std::move(err);
        return res;
    };
    auto cancelExport = [&]() -> TimelineAudioExportResult {
        TimelineAudioExportResult out = failExport(ErrorInfo::Make(ErrorCode::Cancelled, "导出已取消。"));
        out.cancelled = true;
        res.cancelled = true;
        return out;
    };

    // 100 ms PCM chunks; the last one is truncated so the file is exactly as
    // long as the range (same sample count as the MP4 export's audio track).
    constexpr uint32_t kAudioOnlyChunkFrames = 4800;
    const int64_t rangeStartFrame = AudioTimeToFrame(range.start100ns);
    const int64_t totalAudioFrames = static_cast<int64_t>(std::llround(
        static_cast<double>(range.Duration100ns()) * static_cast<double>(kOutAudioSampleRate) / 1e7));
    std::vector<int16_t> chunk(static_cast<size_t>(kAudioOnlyChunkFrames) * kOutAudioChannels, 0);
    int64_t framesFed = 0;
    while (framesFed < totalAudioFrames) {
        if (isCancelled()) return cancelExport();
        const uint32_t n = static_cast<uint32_t>(
            std::min<int64_t>(kAudioOnlyChunkFrames, totalAudioFrames - framesFed));
        if (!audio.Render(rangeStartFrame + framesFed, n, chunk.data(), opts.cancelFlag)) {
            return cancelExport();
        }
        const int64_t ts = OutputAudioChunkTimeStamp100ns(static_cast<uint64_t>(framesFed));
        const int64_t dur = OutputAudioChunkTimeStamp100ns(static_cast<uint64_t>(framesFed + n)) - ts;
        ComPtr<IMFSample> aSample;
        HRESULT ahr = BuildPcmSample(chunk.data(), n, ts, dur, aSample);
        if (FAILED(ahr)) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "准备导出音频采样失败：" + FormatHResult(ahr), ahr));
        }
        ahr = sink.writer->WriteSample(sink.audioStreamIdx, aSample.Get());
        if (FAILED(ahr)) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "写入导出音频采样失败：" + FormatHResult(ahr), ahr));
        }
        framesFed += n;
        reportProgress(0.08 + 0.87 * static_cast<double>(framesFed) / static_cast<double>(std::max<int64_t>(1, totalAudioFrames)));
    }
    if (framesFed == 0) {
        return failExport(ErrorInfo::Make(ErrorCode::RuntimeError, "时间线未产生任何音频采样。"));
    }
    if (isCancelled()) return cancelExport();

    HRESULT hr = sink.writer->Finalize();
    sink.writer.Reset();
    if (FAILED(hr)) {
        std::filesystem::remove(tempPath, ec);
        res.error = ErrorInfo::Make(ErrorCode::MediaFoundationError, "导出 M4A 收尾失败：" + FormatHResult(hr), hr);
        return res;
    }
    // Container duration = exact mix length (no encoder priming tail), like
    // the MP4 export.
    {
        const double audioDurationSec = static_cast<double>(framesFed) / static_cast<double>(kOutAudioSampleRate);
        Mp4DurationFinalizeResult fin = FinalizeMp4TrackDurations(PathToUtf8(tempPath), 0.0, audioDurationSec, false);
        if (!fin.success) {
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
            res.error = ErrorInfo::Make(
                ErrorCode::IoError,
                "导出 M4A 时长规范化失败：" + (fin.error.empty() ? std::string("未知错误") : fin.error));
            return res;
        }
    }
    reportProgress(0.96);
    if (isCancelled()) return cancelExport();
    {
        ErrorInfo repErr = ReplaceFileAtomically(PathToUtf8(tempPath), PathToUtf8(outputPath));
        if (!repErr.Ok()) {
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
            res.error = ErrorInfo::Make(ErrorCode::IoError, "写入导出 M4A 失败：" + repErr.message);
            return res;
        }
    }
    res.success = true;
    res.outputPath = PathToUtf8(outputPath);
    res.fileSizeBytes = std::filesystem::file_size(outputPath, ec);
    res.audioFramesWritten = static_cast<uint64_t>(framesFed);
    reportProgress(1.0);
    return res;
}

} // namespace mortalsc
