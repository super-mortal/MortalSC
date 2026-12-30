#include "mortalsc/prerender_cache.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/html_motion_timeline.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/motion_track.h"
#include "mortalsc/project.h"
#include "mortalsc/scene_timeline.h"
#include "mortalsc/visual_timeline.h"
#include "mortalsc/audio_mix.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>

namespace mortalsc {

namespace {

constexpr int64_t kHnsPerSecond = 10'000'000LL;
constexpr const char* kMetaFileName = "meta.json";
constexpr const char* kSegmentFileName = "segment.mp4";
constexpr const char* kRenderFileName = "render.mp4";   // finished render before it is stored
// Residue of an interrupted render: the export's own ".<tag>.partial.mp4"
// temp file plus a finished render that was never moved into place.
bool IsResidueFileName(const std::string& fileName) {
    return fileName != kSegmentFileName && fileName != kMetaFileName;
}

std::mutex& CacheMutex() {
    static std::mutex mutex;
    return mutex;
}

int64_t OutputFrameTimeStamp100ns(uint64_t frameIndex, uint32_t fps) {
    return static_cast<int64_t>(
        (frameIndex * static_cast<uint64_t>(kHnsPerSecond) + fps / 2u) / std::max(1u, fps));
}

int64_t NowUnixSeconds() {
    return static_cast<int64_t>(std::time(nullptr));
}

// Same deterministic 64-bit FNV-1a hasher the loudness cache uses.
struct Fnv1a64 {
    uint64_t h = 14695981039346656037ULL;
    void Bytes(const void* data, size_t size) noexcept {
        const auto* p = static_cast<const unsigned char*>(data);
        for (size_t i = 0; i < size; ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
    }
    void Text(const std::string& s) noexcept { Bytes(s.data(), s.size()); }
    void U64(uint64_t v) noexcept { Bytes(&v, sizeof(v)); }
    void I64(int64_t v) noexcept { U64(static_cast<uint64_t>(v)); }
    void Num(double v) noexcept {
        char buf[40];
        if (!std::isfinite(v)) v = 0.0;
        if (v == 0.0) v = 0.0;
        std::snprintf(buf, sizeof(buf), "%.17g", v);
        Text(buf);
    }
    void Bool(bool v) noexcept { U64(v ? 1 : 0); }
    std::string Hex() const {
        char buf[17];
        std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
        return std::string(buf);
    }
};

void HashFileStats(Fnv1a64& fnv, const std::string& pathUtf8) {
    std::error_code ec;
    const std::filesystem::path p = PathFromUtf8(pathUtf8);
    const auto stamp = std::filesystem::last_write_time(p, ec);
    if (ec) {
        fnv.Text("missing|");
        return;
    }
    const auto size = std::filesystem::file_size(p, ec);
    if (ec) {
        fnv.Text("missing|");
        return;
    }
    fnv.Text("file|");
    fnv.U64(static_cast<uint64_t>(size));
    fnv.I64(stamp.time_since_epoch().count());
}

void HashCompositor(Fnv1a64& fnv, const CompositorSettings& s) {
    fnv.Bool(s.cursorEnabled);
    fnv.U64(static_cast<uint64_t>(static_cast<int>(s.cursorShape)));
    fnv.Num(s.cursorScale);
    fnv.U64(static_cast<uint64_t>(static_cast<int>(s.smoothPreset)));
    fnv.Bool(s.idleHideEnabled);
    fnv.Num(s.idleHideTimeoutSec);
    fnv.Num(s.idleFadeDurationSec);
    fnv.Bool(s.motionTiltEnabled);
    fnv.Bool(s.clickBounceEnabled);
    fnv.U64(static_cast<uint64_t>(static_cast<int>(s.clickEffect)));
    fnv.U64(s.clickColorRgba);
    fnv.Num(s.clickOpacity);
    fnv.Num(s.clickRadiusPx);
    fnv.Bool(s.keyHintsVisible);
    fnv.Num(s.keyHintFontSize);
    fnv.Num(s.keyHintOpacity);
    fnv.U64(static_cast<uint64_t>(static_cast<int>(s.keyHintPosition)));
    fnv.Bool(s.forceCursorOnBakedTrack);
}

bool Intersects(int64_t aStart, int64_t aEnd, int64_t bStart, int64_t bEnd) noexcept {
    return aStart < bEnd && bStart < aEnd;
}

std::string EntryDirUtf8(const std::string& key) {
    return GetPrerenderCacheDirUtf8() + "\\entries\\" + key;
}

std::string MetaPathUtf8(const std::string& key) {
    return EntryDirUtf8(key) + "\\" + kMetaFileName;
}

struct EntryMeta {
    int64_t lastUsed = 0;
    int64_t created = 0;
    uint64_t bytes = 0;
    // Render settings of the stored segment (kept across lastUsed refreshes).
    bool hasSettings = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    std::string codec;
    std::string quality;
};

bool ReadEntryMeta(const std::string& key, EntryMeta& out) {
    const Result<std::string> textRes = ReadLocalTextFileUtf8(MetaPathUtf8(key));
    if (!textRes.Ok() || textRes.value.empty()) return false;
    const std::string& text = textRes.value;
    JsonValue root;
    std::string error;
    if (!ParseJson(text, root, &error) || !root.IsObject()) return false;
    out.lastUsed = root.GetInt("lastUsed", 0);
    out.created = root.GetInt("created", 0);
    out.bytes = static_cast<uint64_t>(std::max<int64_t>(0, root.GetInt("bytes", 0)));
    out.width = static_cast<uint32_t>(std::max<int64_t>(0, root.GetInt("width", 0)));
    out.height = static_cast<uint32_t>(std::max<int64_t>(0, root.GetInt("height", 0)));
    out.fps = static_cast<uint32_t>(std::max<int64_t>(0, root.GetInt("fps", 0)));
    out.codec = root.GetString("codec");
    out.quality = root.GetString("quality");
    out.hasSettings = root.Find("width") != nullptr && out.width > 0 && out.height > 0 && out.fps > 0;
    return true;
}

uint64_t FileSizeOrZero(const std::string& pathUtf8) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(PathFromUtf8(pathUtf8), ec);
    return ec ? 0ull : static_cast<uint64_t>(size);
}

// Logical size of a file or of every file below a directory.
uint64_t PathSizeRecursive(const std::string& pathUtf8) {
    std::error_code ec;
    const std::filesystem::path p = PathFromUtf8(pathUtf8);
    if (!std::filesystem::is_directory(p, ec)) return FileSizeOrZero(pathUtf8);
    uint64_t total = 0;
    std::filesystem::recursive_directory_iterator it(
        p, std::filesystem::directory_options::skip_permission_denied, ec);
    for (; !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_regular_file(ec)) total += FileSizeOrZero(PathToUtf8(it->path()));
    }
    return total;
}

void RemovePathNoThrow(const std::string& pathUtf8, uint64_t* removedBytes) {
    std::error_code ec;
    const std::filesystem::path p = PathFromUtf8(pathUtf8);
    if (removedBytes) *removedBytes += PathSizeRecursive(pathUtf8);
    std::filesystem::remove_all(p, ec);
}

struct EntryScan {
    std::vector<std::pair<std::string, EntryMeta>> entries;   // key, meta (valid entries)
    std::vector<std::string> staleDirs;                       // no readable meta / no segment file
    std::vector<std::string> tempFiles;                       // *.part residue
    uint64_t totalBytes = 0;
    uint64_t tempBytes = 0;
};

EntryScan ScanEntries() {
    EntryScan scan;
    std::error_code ec;
    const std::filesystem::path entriesDir = PathFromUtf8(GetPrerenderCacheDirUtf8() + "\\entries");
    if (!std::filesystem::is_directory(entriesDir, ec)) return scan;
    for (const auto& dir : std::filesystem::directory_iterator(entriesDir, ec)) {
        if (ec) break;
        if (!dir.is_directory(ec)) continue;
        const std::string key = PathToUtf8(dir.path().filename());
        const std::string segmentPath = PathToUtf8(dir.path() / kSegmentFileName);
        EntryMeta meta;
        const bool hasSegment = std::filesystem::is_regular_file(PathFromUtf8(segmentPath), ec);
        if (!ReadEntryMeta(key, meta) || !hasSegment) {
            scan.staleDirs.push_back(PathToUtf8(dir.path()));
            for (const auto& f : std::filesystem::directory_iterator(dir.path(), ec)) {
                if (IsResidueFileName(PathToUtf8(f.path().filename()))) scan.tempBytes += FileSizeOrZero(PathToUtf8(f.path()));
            }
            continue;
        }
        meta.bytes = FileSizeOrZero(segmentPath);
        scan.totalBytes += meta.bytes;
        scan.entries.emplace_back(key, meta);
        for (const auto& f : std::filesystem::directory_iterator(dir.path(), ec)) {
            if (IsResidueFileName(PathToUtf8(f.path().filename()))) {
                scan.tempFiles.push_back(PathToUtf8(f.path()));
                scan.tempBytes += FileSizeOrZero(PathToUtf8(f.path()));
            }
        }
    }
    return scan;
}

ErrorInfo WriteEntryMeta(const std::string& key, const EntryMeta& meta) {
    JsonValue root = JsonValue::MakeObject();
    root.objectVal["format"] = JsonValue::MakeNumber(1);
    root.objectVal["key"] = JsonValue::MakeString(key);
    root.objectVal["created"] = JsonValue::MakeNumber(static_cast<double>(meta.created));
    root.objectVal["lastUsed"] = JsonValue::MakeNumber(static_cast<double>(meta.lastUsed));
    root.objectVal["bytes"] = JsonValue::MakeNumber(static_cast<double>(meta.bytes));
    root.objectVal["file"] = JsonValue::MakeString(kSegmentFileName);
    if (meta.hasSettings) {
        root.objectVal["width"] = JsonValue::MakeNumber(static_cast<double>(meta.width));
        root.objectVal["height"] = JsonValue::MakeNumber(static_cast<double>(meta.height));
        root.objectVal["fps"] = JsonValue::MakeNumber(static_cast<double>(meta.fps));
        root.objectVal["codec"] = JsonValue::MakeString(meta.codec);
        root.objectVal["quality"] = JsonValue::MakeString(meta.quality);
    }
    const std::string dir = EntryDirUtf8(key);
    const ErrorInfo dirErr = EnsureDirectoryExists(dir);
    if (!dirErr.Ok()) return dirErr;
    return WriteLocalTextFileUtf8(MetaPathUtf8(key), SerializeJson(root, 2));
}

} // namespace

// ---------------------------------------------------------------------------
// Keys & planning
// ---------------------------------------------------------------------------

std::string GetPrerenderCacheDirUtf8() {
    return GetMediaCacheDirUtf8() + "\\prerender";
}

std::vector<PrerenderSegment> PlanPrerenderSegments(const EditTimeline& timeline, uint32_t fps) {
    std::vector<PrerenderSegment> out;
    const uint32_t safeFps = std::max(1u, fps);
    for (size_t i = 0; i < timeline.clips.size(); ++i) {
        const EditClip& clip = timeline.clips[i];
        if (clip.kind != EditClipKind::Media) continue;
        if (clip.duration100ns < kPrerenderMinClipDuration100ns) continue;
        // Frame-aligned chunk starts so a whole-timeline export reuses the
        // exact frame grid (partial head / tail frames render live). The frame
        // index is derived with the exact grid formula of the export clock
        // (100 ns / fps, rounded), not an integer-divided frame duration.
        int64_t start = clip.timelineStart100ns;
        const int64_t frame0 = (start * static_cast<int64_t>(safeFps) + kHnsPerSecond - 1) / kHnsPerSecond;
        start = OutputFrameTimeStamp100ns(static_cast<uint64_t>(std::max<int64_t>(0, frame0)), safeFps);
        while (start + kPrerenderMinClipDuration100ns <= clip.TimelineEnd100ns() &&
               start < clip.TimelineEnd100ns()) {
            int64_t end = std::min(start + kPrerenderMaxSegmentDuration100ns, clip.TimelineEnd100ns());
            // Keep the chunk on the frame grid (its last frame must end inside the clip).
            const int64_t frames = std::max<int64_t>(1, (end - start) * static_cast<int64_t>(safeFps) / kHnsPerSecond);
            const int64_t alignedEnd = start + OutputFrameTimeStamp100ns(static_cast<uint64_t>(frames), safeFps);
            if (alignedEnd <= start) break;
            PrerenderSegment seg{};
            seg.start100ns = start;
            seg.duration100ns = alignedEnd - start;
            seg.clipIndex = i;
            out.push_back(seg);
            start = alignedEnd;
            if (alignedEnd >= clip.TimelineEnd100ns()) break;
        }
    }
    return out;
}

std::string ComputePrerenderSegmentKey(
    const EditTimeline& timeline,
    const PrerenderKeyInputs& inputs,
    int64_t start100ns,
    int64_t duration100ns) {
    const int64_t end100ns = start100ns + std::max<int64_t>(0, duration100ns);
    Fnv1a64 fnv;
    fnv.Text("mortalsc-prerender|");
    fnv.Text(kPrerenderCacheFormatVersion);
    fnv.Text("|");
    const PrerenderRenderSettings& s = inputs.settings;
    fnv.U64(static_cast<uint64_t>(static_cast<int>(s.resolution)));
    fnv.U64(s.width);
    fnv.U64(s.height);
    fnv.U64(s.fps);
    fnv.U64(static_cast<uint64_t>(static_cast<int>(s.codec)));
    fnv.U64(static_cast<uint64_t>(static_cast<int>(s.quality)));
    fnv.U64(s.bitrateMbps);
    fnv.Bool(s.includeCamera);
    fnv.Bool(s.disableMotion);
    HashCompositor(fnv, s.compositor);
    fnv.I64(start100ns);
    fnv.I64(duration100ns);

    // Main-track clips intersecting the chunk (whole clip identity: a split
    // or trim outside the chunk never changes its frames, but the clip that
    // covers the chunk must be bit-identical including its neighbours, which
    // only matter through the contiguity that normalization guarantees).
    const EditMediaSource* primary = timeline.PrimaryScreenSource();
    for (const EditClip& c : timeline.clips) {
        if (!Intersects(c.timelineStart100ns, c.TimelineEnd100ns(), start100ns, end100ns)) continue;
        fnv.Text(c.id);
        fnv.U64(static_cast<uint64_t>(static_cast<int>(c.kind)));
        fnv.I64(c.timelineStart100ns);
        fnv.I64(c.duration100ns);
        fnv.I64(c.sourceIn100ns);
        fnv.I64(c.sourceOut100ns);
        fnv.Num(c.speed);
        fnv.Text(c.sourceId);
        fnv.Bool(c.sourceId == (primary ? primary->id : std::string()));
        if (c.kind == EditClipKind::Media || c.kind == EditClipKind::Freeze) {
            const EditMediaSource* src = timeline.FindSource(c.sourceId);
            if (!src) {
                fnv.Text("missing-source|");
                continue;
            }
            fnv.Text(src->path);
            fnv.Bool(src->external);
            const auto sp = ResolveEditSourcePathUtf8(*src, inputs.packageDirUtf8);
            if (sp.Ok()) HashFileStats(fnv, sp.value);
        }
    }
    // Overlays reference media sources by id: their file stamps enter the key
    // through the source path (the track JSON only carries the id).
    auto hashSourceFile = [&](const std::string& sourceId) {
        const EditMediaSource* src = timeline.FindSource(sourceId);
        if (!src) {
            fnv.Text("missing-source|");
            return;
        }
        fnv.Text(src->path);
        fnv.Bool(src->external);
        const auto sp = ResolveEditSourcePathUtf8(*src, inputs.packageDirUtf8);
        if (sp.Ok()) HashFileStats(fnv, sp.value);
    };
    // Package-relative (or absolute) media file of a track setting.
    auto ResolvePackageFile = [&](const std::string& pathUtf8) -> std::string {
        const std::filesystem::path p = PathFromUtf8(pathUtf8);
        if (p.is_absolute()) return pathUtf8;
        return PathToUtf8(PathFromUtf8(inputs.packageDirUtf8) / p);
    };

    // Camera motion / scene / visual / HTML motion tracks are hashed whole
    // (deterministic JSON) whenever they carry data: a change anywhere in a
    // track invalidates the chunk conservatively, while audio-only edits
    // never touch these blocks. Audio is excluded on purpose.
    if (!s.disableMotion && !IsMotionIdentity(timeline.motion)) {
        fnv.Text(SerializeJson(MotionTrackToJson(timeline.motion), 0));
    }
    if (!IsSceneIdentity(timeline.scene)) {
        fnv.Text(SerializeJson(SceneTrackToJson(timeline.scene), 0));
        // Background media / system wallpaper content is referenced by path only.
        const CanvasBackgroundConfig& bg = timeline.scene.background;
        if (!bg.media.filePathUtf8.empty()) HashFileStats(fnv, ResolvePackageFile(bg.media.filePathUtf8));
        if (!bg.windowsWallpaperPathUtf8.empty()) HashFileStats(fnv, bg.windowsWallpaperPathUtf8);
    }
    if (!IsVisualIdentity(timeline.visual)) {
        fnv.Text(SerializeJson(VisualTrackToJson(timeline.visual), 0));
        for (const OverlayVideoClip& ov : timeline.visual.overlays) hashSourceFile(ov.sourceId);
        for (const StickerClip& st : timeline.visual.stickers) {
            HashFileStats(fnv, PathToUtf8(PathFromUtf8(inputs.packageDirUtf8) / PathFromUtf8(st.imagePath)));
        }
    }
    // v0.13 subtitles are burned into the picture: cue text, timing and
    // style all change the cached frames. An identity track (no cues,
    // default style) draws nothing and keeps the key.
    if (!IsSubtitleTrackIdentity(timeline.subtitles)) {
        fnv.Text(SerializeJson(SubtitleTrackToJson(timeline.subtitles), 0));
    }
    if (!IsHtmlMotionIdentity(timeline)) {
        fnv.Text(SerializeJson(HtmlMotionTrackToJson(timeline.htmlMotion), 0));
        for (const HtmlMotionClip& o : timeline.htmlMotion.overlays) {
            for (const MotionElementEdit& e : o.data.edits) {
                if (!e.imagePath.empty()) {
                    HashFileStats(fnv, PathToUtf8(PathFromUtf8(inputs.packageDirUtf8) / PathFromUtf8(e.imagePath)));
                }
            }
        }
        for (const EditClip& c : timeline.clips) {
            if (c.kind != EditClipKind::Motion) continue;
            for (const MotionElementEdit& e : c.htmlMotion.edits) {
                if (!e.imagePath.empty()) {
                    HashFileStats(fnv, PathToUtf8(PathFromUtf8(inputs.packageDirUtf8) / PathFromUtf8(e.imagePath)));
                }
            }
        }
    }
    for (const std::string& f : inputs.extraFilesUtf8) HashFileStats(fnv, f);
    for (const std::string& t : inputs.extraTokens) {
        fnv.Text(t);
        fnv.Text("|");
    }
    return fnv.Hex();
}

PrerenderKeyInputs BuildPrerenderKeyInputs(
    const ProjectManifest& manifest,
    const std::string& packageDirUtf8,
    const TimelineExportOptions& opts,
    const TimelineExportEstimate& estimate,
    const CompositorSettings& effectiveCompositor,
    bool legacyCaptureMetadataMissing) {
    PrerenderKeyInputs inputs{};
    inputs.settings.resolution = opts.resolution;
    inputs.settings.width = estimate.width;
    inputs.settings.height = estimate.height;
    inputs.settings.fps = opts.fps;
    inputs.settings.codec = opts.codec;
    inputs.settings.quality = opts.quality;
    inputs.settings.bitrateMbps = estimate.videoBitrateMbps;
    inputs.settings.includeCamera = opts.includeCamera;
    inputs.settings.disableMotion = opts.disableMotion;
    inputs.settings.compositor = effectiveCompositor;
    inputs.packageDirUtf8 = packageDirUtf8;
    const std::filesystem::path projectDir = PathFromUtf8(packageDirUtf8);
    // Stamps / file lists always use native separators (the manifest stores
    // track paths with forward slashes).
    auto projectFilePath = [&](const std::string& relUtf8) {
        return PathToUtf8((projectDir / PathFromUtf8(relUtf8)).lexically_normal());
    };
    // Event files (cursor / key hints) are hashed by content stamp; a missing
    // file hashes as "missing" so a later recording of events invalidates.
    auto addEventFile = [&](ProjectTrackType type, const char* defaultRel) {
        const ProjectTrack* track = FindProjectTrack(manifest, type);
        if (track && !track->enabled) return;
        const std::string rel = (track && !track->path.empty()) ? track->path : std::string(defaultRel);
        inputs.extraFilesUtf8.push_back(projectFilePath(rel));
    };
    addEventFile(ProjectTrackType::MouseEvents, "events/mouse.jsonl");
    addEventFile(ProjectTrackType::KeyEvents, "events/keys.jsonl");
    if (const ProjectTrack* cameraTrack = FindProjectTrack(manifest, ProjectTrackType::Camera)) {
        inputs.extraTokens.push_back("camera|" + cameraTrack->path + "|" + cameraTrack->pipPosition + "|" +
            cameraTrack->pipSize + "|" + (cameraTrack->pipMirror ? "1" : "0") + "|" +
            (cameraTrack->enabled ? "1" : "0") + "|" + std::to_string(cameraTrack->sourceTimeScale) + "|" +
            std::to_string(cameraTrack->offset100ns));
        inputs.extraFilesUtf8.push_back(projectFilePath(cameraTrack->path));
    }
    if (const ProjectTrack* screenTrack = FindProjectTrack(manifest, ProjectTrackType::Screen)) {
        inputs.extraTokens.push_back(std::string("screen|") + (screenTrack->cursorMode == "baked" ? "baked" : "vector") +
            "|" + (legacyCaptureMetadataMissing ? "nometa" : "meta") + "|" + std::to_string(screenTrack->captureOriginX) + "|" +
            std::to_string(screenTrack->captureOriginY) + "|" + std::to_string(screenTrack->captureWidth) + "|" +
            std::to_string(screenTrack->captureHeight) + "|" + std::to_string(screenTrack->sourceTimeScale) + "|" +
            std::to_string(screenTrack->offset100ns));
    }
    inputs.extraTokens.push_back("duration|" + std::to_string(manifest.durationSec));
    return inputs;
}

// ---------------------------------------------------------------------------
// Stats / maintenance
// ---------------------------------------------------------------------------

std::string FormatPrerenderBytes(uint64_t bytes) {
    char buf[64];
    const double b = static_cast<double>(bytes);
    if (bytes >= 1024ull * 1024ull * 1024ull) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", b / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ull * 1024ull) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", b / (1024.0 * 1024.0));
    } else if (bytes >= 1024ull) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", b / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return std::string(buf);
}

std::string PrerenderCacheStats::FormattedTotal() const {
    return FormatPrerenderBytes(totalBytes);
}

PrerenderCacheStats QueryPrerenderCacheStats() {
    std::lock_guard<std::mutex> lock(CacheMutex());
    PrerenderCacheStats stats;
    EntryScan scan = ScanEntries();
    stats.totalBytes = scan.totalBytes;
    stats.tempBytes = scan.tempBytes;
    stats.entryCount = scan.entries.size();
    stats.staleEntryCount = scan.staleDirs.size();
    stats.quotaBytes = kPrerenderCacheDefaultQuotaBytes;
    return stats;
}

ErrorInfo ClearPrerenderCache(uint64_t* outRemovedBytes) {
    std::lock_guard<std::mutex> lock(CacheMutex());
    uint64_t removed = 0;
    std::error_code ec;
    const std::filesystem::path root = PathFromUtf8(GetPrerenderCacheDirUtf8());
    if (!std::filesystem::is_directory(root, ec)) {
        if (outRemovedBytes) *outRemovedBytes = 0;
        return ErrorInfo::Success();
    }
    // The whole cache tree goes (entries, residue and the root itself), so a
    // later "clear" on an empty cache is a no-op and nothing is left behind.
    for (const auto& dir : std::filesystem::directory_iterator(root, ec)) {
        RemovePathNoThrow(PathToUtf8(dir.path()), &removed);
    }
    std::filesystem::remove_all(root, ec);
    if (outRemovedBytes) *outRemovedBytes = removed;
    return ErrorInfo::Success();
}

ErrorInfo RunPrerenderCacheMaintenance(uint64_t* outRemovedBytes) {
    std::lock_guard<std::mutex> lock(CacheMutex());
    uint64_t removed = 0;
    EntryScan scan = ScanEntries();
    for (const std::string& dir : scan.staleDirs) RemovePathNoThrow(dir, &removed);
    for (const std::string& f : scan.tempFiles) {
        removed += FileSizeOrZero(f);
        std::error_code ec;
        std::filesystem::remove(PathFromUtf8(f), ec);
    }
    // LRU eviction above the quota.
    if (scan.totalBytes > kPrerenderCacheDefaultQuotaBytes && scan.entries.size() > 1) {
        std::sort(scan.entries.begin(), scan.entries.end(),
            [](const auto& a, const auto& b) { return a.second.lastUsed < b.second.lastUsed; });
        uint64_t total = scan.totalBytes;
        for (const auto& [key, meta] : scan.entries) {
            if (total <= kPrerenderCacheDefaultQuotaBytes) break;
            RemovePathNoThrow(EntryDirUtf8(key), &removed);
            total -= std::min(total, meta.bytes);
        }
    }
    if (outRemovedBytes) *outRemovedBytes = removed;
    return ErrorInfo::Success();
}

// ---------------------------------------------------------------------------
// Lookup / store
// ---------------------------------------------------------------------------

bool LookupPrerenderSegment(PrerenderSegment& segment) {
    segment.cached = false;
    segment.mp4PathUtf8.clear();
    segment.cachedBytes = 0;
    if (segment.key.size() != 16) return false;
    std::lock_guard<std::mutex> lock(CacheMutex());
    const std::string segmentPath = EntryDirUtf8(segment.key) + "\\" + kSegmentFileName;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(PathFromUtf8(segmentPath), ec)) return false;
    EntryMeta meta;
    if (!ReadEntryMeta(segment.key, meta)) return false;
    meta.lastUsed = NowUnixSeconds();
    meta.bytes = FileSizeOrZero(segmentPath);
    (void)WriteEntryMeta(segment.key, meta);
    segment.cached = true;
    segment.mp4PathUtf8 = segmentPath;
    segment.cachedBytes = meta.bytes;
    return true;
}

ErrorInfo StorePrerenderSegment(
    const PrerenderSegment& segment,
    const std::string& renderPathUtf8,
    const PrerenderRenderSettings& settings) {
    if (segment.key.size() != 16) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "预渲染缓存键无效。");
    }
    std::lock_guard<std::mutex> lock(CacheMutex());
    const std::string dir = EntryDirUtf8(segment.key);
    const ErrorInfo dirErr = EnsureDirectoryExists(dir);
    if (!dirErr.Ok()) return dirErr;
    const std::string finalPath = dir + "\\" + kSegmentFileName;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(PathFromUtf8(renderPathUtf8), ec)) {
        return ErrorInfo::Make(ErrorCode::IoError, "预渲染结果文件不存在：" + renderPathUtf8);
    }
    ErrorInfo repErr = ReplaceFileAtomically(renderPathUtf8, finalPath);
    if (!repErr.Ok()) return repErr;
    EntryMeta meta;
    meta.created = NowUnixSeconds();
    meta.lastUsed = meta.created;
    meta.bytes = FileSizeOrZero(finalPath);
    meta.hasSettings = true;
    meta.width = settings.width;
    meta.height = settings.height;
    meta.fps = settings.fps;
    meta.codec = ToString(settings.codec);
    meta.quality = ToString(settings.quality);
    return WriteEntryMeta(segment.key, meta);
}

// ---------------------------------------------------------------------------
// Scheduler state
// ---------------------------------------------------------------------------

bool IsSystemOnAcPower() {
    SYSTEM_POWER_STATUS status{};
    if (!GetSystemPowerStatus(&status)) return false;
    if (status.ACLineStatus == 0) return false;       // offline / battery
    if (status.ACLineStatus == 255) return false;     // unknown
    return true;
}

uint32_t UserIdleMilliseconds() {
    LASTINPUTINFO lii{};
    lii.cbSize = sizeof(lii);
    if (!GetLastInputInfo(&lii)) return 0;
    const DWORD tick = GetTickCount();
    const DWORD idle = tick - lii.dwTime;
    return static_cast<uint32_t>(idle);
}

PrerenderScheduleState QueryPrerenderScheduleState(bool busy) {
    PrerenderScheduleState state;
    state.onAc = IsSystemOnAcPower();
    state.idleMs = UserIdleMilliseconds();
    state.busy = busy;
    return state;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

PrerenderJobResult RenderPrerenderSegment(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const PrerenderKeyInputs& inputs,
    const PrerenderSegment& segment,
    const std::atomic<bool>* cancelFlag,
    const std::function<void(double)>& progress) {
    PrerenderJobResult out;
    if (segment.key.size() != 16 || segment.duration100ns <= 0) {
        out.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "预渲染分段无效。");
        return out;
    }
    if (cancelFlag && cancelFlag->load()) {
        out.cancelled = true;
        out.error = ErrorInfo::Make(ErrorCode::Cancelled, "预渲染已取消。");
        return out;
    }
    const std::string dir = EntryDirUtf8(segment.key);
    const ErrorInfo dirErr = EnsureDirectoryExists(dir);
    if (!dirErr.Ok()) {
        out.error = dirErr;
        return out;
    }
    // The export writes "<render.mp4>.prerender.partial.mp4" first and moves
    // it to render.mp4; a cancelled / failed render leaves nothing behind.
    const std::string partPath = dir + "\\" + kRenderFileName;
    {
        std::error_code ec;
        std::filesystem::remove(PathFromUtf8(partPath), ec);
    }
    TimelineExportOptions opts{};
    opts.rangeStart100ns = segment.start100ns;
    opts.rangeEnd100ns = segment.End100ns();
    opts.resolution = inputs.settings.resolution;
    opts.fps = inputs.settings.fps;
    opts.codec = inputs.settings.codec;
    opts.quality = inputs.settings.quality;
    opts.bitrateMbpsOverride = inputs.settings.bitrateMbps;
    opts.includeAudio = false;              // audio-only changes never invalidate a chunk
    opts.includeCamera = inputs.settings.includeCamera;
    opts.disableMotion = inputs.settings.disableMotion;
    opts.useCompositorOverride = true;
    opts.compositorOverride = inputs.settings.compositor;
    opts.cancelFlag = cancelFlag;
    opts.progressCallback = progress;
    opts.tempFileTag = "prerender";
    opts.usePrerenderCache = false;         // a chunk is always rendered live
    TimelineExportResult res = ExportEditTimelineToMp4(packageDirUtf8, timeline, partPath, &opts);
    if (res.cancelled) {
        std::error_code ec;
        std::filesystem::remove(PathFromUtf8(partPath), ec);
        out.cancelled = true;
        out.error = res.error;
        return out;
    }
    if (!res.success) {
        std::error_code ec;
        std::filesystem::remove(PathFromUtf8(partPath), ec);
        out.error = res.error;
        return out;
    }
    ErrorInfo storeErr = StorePrerenderSegment(segment, res.outputPath.empty() ? partPath : res.outputPath, inputs.settings);
    if (!storeErr.Ok()) {
        std::error_code ec;
        std::filesystem::remove(PathFromUtf8(partPath), ec);
        out.error = storeErr;
        return out;
    }
    out.success = true;
    out.bytes = res.fileSizeBytes;
    out.pathUtf8 = EntryDirUtf8(segment.key) + "\\" + kSegmentFileName;
    (void)RunPrerenderCacheMaintenance(nullptr);
    return out;
}

} // namespace mortalsc
