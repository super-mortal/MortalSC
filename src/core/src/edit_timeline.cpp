#include "mortalsc/edit_timeline.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/json_lite.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace mortalsc {

namespace {

constexpr const char* kMediaSubdir = "media";

const char* KindName(EditClipKind kind) noexcept {
    switch (kind) {
        case EditClipKind::Media: return "media";
        case EditClipKind::Freeze: return "freeze";
        case EditClipKind::Black: return "black";
        case EditClipKind::Motion: return "motion";
    }
    return "media";
}

int64_t RoundTo100ns(double v) noexcept {
    if (!std::isfinite(v)) return 0;
    return static_cast<int64_t>(std::llround(v));
}

bool IsSpeedValid(double speed) noexcept {
    return std::isfinite(speed) && speed >= kEditMinClipSpeed && speed <= kEditMaxClipSpeed;
}

// Output duration of a Media clip: round((out - in) / speed).
int64_t MediaDuration100ns(int64_t in100ns, int64_t out100ns, double speed) noexcept {
    if (out100ns <= in100ns || !IsSpeedValid(speed)) return 0;
    return RoundTo100ns(static_cast<double>(out100ns - in100ns) / speed);
}

// Source time of an output position inside a Media clip (exact rational map
// from the clip start, never accumulated -> no drift).
int64_t MediaSourceTimeAt(const EditClip& clip, int64_t timeline100ns) noexcept {
    const int64_t local = timeline100ns - clip.timelineStart100ns;
    if (local <= 0) return clip.sourceIn100ns;
    return clip.sourceIn100ns + RoundTo100ns(static_cast<double>(local) * clip.speed);
}

bool IsPackageRelativePath(const std::string& rel) {
    if (rel.empty()) return false;
    const std::filesystem::path p = PathFromUtf8(rel);
    if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) return false;
    for (const auto& part : p) {
        if (part == L"..") return false;
    }
    return true;
}

std::string FormatDuration(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.0) seconds = 0.0;
    const int64_t totalTenths = static_cast<int64_t>(std::llround(seconds * 10.0));
    const int64_t h = totalTenths / 36000;
    const int64_t m = (totalTenths / 600) % 60;
    const int64_t s = (totalTenths / 10) % 60;
    const int64_t t = totalTenths % 10;
    char buf[32];
    if (h > 0) {
        std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld.%lld",
            static_cast<long long>(h), static_cast<long long>(m), static_cast<long long>(s), static_cast<long long>(t));
    } else {
        std::snprintf(buf, sizeof(buf), "%lld:%02lld.%lld",
            static_cast<long long>(m), static_cast<long long>(s), static_cast<long long>(t));
    }
    return std::string(buf);
}

ErrorInfo JoinProblems(const std::vector<ErrorInfo>& problems) {
    std::string joined;
    for (size_t i = 0; i < problems.size(); ++i) {
        if (i > 0) joined += "；";
        joined += problems[i].message;
    }
    return ErrorInfo::Make(ErrorCode::InvalidArgument, joined);
}

// Rebuilds the contiguous output layout after durations are final.
void Relayout(std::vector<EditClip>& clips) {
    int64_t pos = 0;
    for (auto& c : clips) {
        c.timelineStart100ns = pos;
        pos += c.duration100ns;
    }
}

void SortMarkers(std::vector<EditMarker>& markers) {
    std::stable_sort(markers.begin(), markers.end(), [](const EditMarker& a, const EditMarker& b) {
        if (a.timeline100ns != b.timeline100ns) return a.timeline100ns < b.timeline100ns;
        return a.id < b.id;
    });
}

// Applies a position map to markers: nullopt drops the marker. Results are re-sorted.
template <typename MapFn>
void RemapMarkers(std::vector<EditMarker>& markers, MapFn mapFn) {
    std::vector<EditMarker> out;
    out.reserve(markers.size());
    for (auto& m : markers) {
        std::optional<int64_t> mapped = mapFn(m.timeline100ns);
        if (!mapped) continue;
        m.timeline100ns = *mapped;
        out.push_back(std::move(m));
    }
    markers = std::move(out);
    SortMarkers(markers);
}

// v0.9 motion clips are intervals, so they are clamped to the surviving
// boundary instead of being dropped when an edit removes part of them; a
// remnant shorter than 1 ms disappears with the removed content.

// Removes [a, b): later motion clips shift left, clips inside vanish,
// straddling clips shrink to the remaining part.
void RemapMotionRemoved(MotionTrack& motion, int64_t a, int64_t b) {
    const int64_t d = b - a;
    RemapMotionTrackIntervals(
        motion,
        [a, b, d](int64_t p) -> std::optional<int64_t> {
            if (p < a) return p;
            if (p < b) return a;
            return p - d;
        },
        [a, b, d](int64_t p) -> std::optional<int64_t> {
            if (p <= a) return p;
            if (p <= b) return a;
            return p - d;
        });
}

void RemapSceneRemoved(SceneTrack& scene, int64_t a, int64_t b) {
    const int64_t d = b - a;
    RemapSceneTrackIntervals(
        scene,
        [a, b, d](int64_t p) -> std::optional<int64_t> {
            if (p < a) return p;
            if (p < b) return a;
            return p - d;
        },
        [a, b, d](int64_t p) -> std::optional<int64_t> {
            if (p <= a) return p;
            if (p <= b) return a;
            return p - d;
        });
}

void RemapSubtitlesRemoved(SubtitleTrack& subtitles, int64_t a, int64_t b) {
    const int64_t d = b - a;
    RemapSubtitleTrackIntervals(
        subtitles,
        [a, b, d](int64_t p) -> std::optional<int64_t> {
            if (p < a) return p;
            if (p < b) return a;
            return p - d;
        },
        [a, b, d](int64_t p) -> std::optional<int64_t> {
            if (p <= a) return p;
            if (p <= b) return a;
            return p - d;
        });
}

// Inserts `dur` at `pos`: motion clips starting at/after pos shift right, a
// clip ending exactly at pos is not stretched, a clip straddling pos grows.
void RemapMotionInserted(MotionTrack& motion, int64_t pos, int64_t dur) {
    RemapMotionTrackIntervals(
        motion,
        [pos, dur](int64_t p) -> std::optional<int64_t> {
            return p < pos ? p : p + dur;
        },
        [pos, dur](int64_t p) -> std::optional<int64_t> {
            return p <= pos ? p : p + dur;
        });
}

void RemapSceneInserted(SceneTrack& scene, int64_t pos, int64_t dur) {
    RemapSceneTrackIntervals(
        scene,
        [pos, dur](int64_t p) -> std::optional<int64_t> {
            return p < pos ? p : p + dur;
        },
        [pos, dur](int64_t p) -> std::optional<int64_t> {
            return p <= pos ? p : p + dur;
        });
}

void RemapSubtitlesInserted(SubtitleTrack& subtitles, int64_t pos, int64_t dur) {
    RemapSubtitleTrackIntervals(
        subtitles,
        [pos, dur](int64_t p) -> std::optional<int64_t> {
            return p < pos ? p : p + dur;
        },
        [pos, dur](int64_t p) -> std::optional<int64_t> {
            return p <= pos ? p : p + dur;
        });
}

// Re-times [a, a + oldDur) to [a, a + newDur): motion clips inside are
// rescaled with the content, later ones shift by the duration difference.
void RemapMotionRescaled(MotionTrack& motion, int64_t a, int64_t oldDur, int64_t newDur) {
    const double ratio = oldDur > 0 ? static_cast<double>(newDur) / static_cast<double>(oldDur) : 1.0;
    const int64_t delta = newDur - oldDur;
    RemapMotionTrackIntervals(
        motion,
        [a, oldDur, ratio, delta](int64_t p) -> std::optional<int64_t> {
            if (p < a) return p;
            if (p < a + oldDur) return a + RoundTo100ns(static_cast<double>(p - a) * ratio);
            return p + delta;
        },
        [a, oldDur, ratio, delta](int64_t p) -> std::optional<int64_t> {
            if (p <= a) return p;
            if (p <= a + oldDur) return a + RoundTo100ns(static_cast<double>(p - a) * ratio);
            return p + delta;
        });
}

void RemapSceneRescaled(SceneTrack& scene, int64_t a, int64_t oldDur, int64_t newDur) {
    const double ratio = oldDur > 0 ? static_cast<double>(newDur) / static_cast<double>(oldDur) : 1.0;
    const int64_t delta = newDur - oldDur;
    RemapSceneTrackIntervals(
        scene,
        [a, oldDur, ratio, delta](int64_t p) -> std::optional<int64_t> {
            if (p < a) return p;
            if (p < a + oldDur) return a + RoundTo100ns(static_cast<double>(p - a) * ratio);
            return p + delta;
        },
        [a, oldDur, ratio, delta](int64_t p) -> std::optional<int64_t> {
            if (p <= a) return p;
            if (p <= a + oldDur) return a + RoundTo100ns(static_cast<double>(p - a) * ratio);
            return p + delta;
        });
}

void RemapSubtitlesRescaled(SubtitleTrack& subtitles, int64_t a, int64_t oldDur, int64_t newDur) {
    const double ratio = oldDur > 0 ? static_cast<double>(newDur) / static_cast<double>(oldDur) : 1.0;
    const int64_t delta = newDur - oldDur;
    RemapSubtitleTrackIntervals(
        subtitles,
        [a, oldDur, ratio, delta](int64_t p) -> std::optional<int64_t> {
            if (p < a) return p;
            if (p < a + oldDur) return a + RoundTo100ns(static_cast<double>(p - a) * ratio);
            return p + delta;
        },
        [a, oldDur, ratio, delta](int64_t p) -> std::optional<int64_t> {
            if (p <= a) return p;
            if (p <= a + oldDur) return a + RoundTo100ns(static_cast<double>(p - a) * ratio);
            return p + delta;
        });
}

// v0.12 visual clips (privacy / overlays / stickers) follow exactly the same
// interval semantics as the v0.9/v0.10 tracks: they are clamped to the
// surviving boundary when an edit removes part of them, shifted by inserts and
// rescaled with the content of a re-timed clip.
void RemapVisualRemoved(VisualTrack& visual, int64_t a, int64_t b) {
    const int64_t d = b - a;
    RemapVisualTrackIntervals(
        visual,
        [a, b, d](int64_t p) -> std::optional<int64_t> {
            if (p < a) return p;
            if (p < b) return a;
            return p - d;
        },
        [a, b, d](int64_t p) -> std::optional<int64_t> {
            if (p <= a) return p;
            if (p <= b) return a;
            return p - d;
        });
}

void RemapVisualInserted(VisualTrack& visual, int64_t pos, int64_t dur) {
    RemapVisualTrackIntervals(
        visual,
        [pos, dur](int64_t p) -> std::optional<int64_t> {
            return p < pos ? p : p + dur;
        },
        [pos, dur](int64_t p) -> std::optional<int64_t> {
            return p <= pos ? p : p + dur;
        });
}

void RemapVisualRescaled(VisualTrack& visual, int64_t a, int64_t oldDur, int64_t newDur) {
    const double ratio = oldDur > 0 ? static_cast<double>(newDur) / static_cast<double>(oldDur) : 1.0;
    const int64_t delta = newDur - oldDur;
    RemapVisualTrackIntervals(
        visual,
        [a, oldDur, ratio, delta](int64_t p) -> std::optional<int64_t> {
            if (p < a) return p;
            if (p < a + oldDur) return a + RoundTo100ns(static_cast<double>(p - a) * ratio);
            return p + delta;
        },
        [a, oldDur, ratio, delta](int64_t p) -> std::optional<int64_t> {
            if (p <= a) return p;
            if (p <= a + oldDur) return a + RoundTo100ns(static_cast<double>(p - a) * ratio);
            return p + delta;
        });
}

// v0.14 HTML motion overlays follow the same interval semantics as the
// visual clips: clamped to the surviving boundary, shifted by inserts and
// rescaled (fades included) with the content of a re-timed clip.
void RemapHtmlMotionRemoved(HtmlMotionTrack& html, int64_t a, int64_t b) {
    const int64_t d = b - a;
    RemapHtmlMotionTrackIntervals(
        html,
        [a, b, d](int64_t p) -> std::optional<int64_t> {
            if (p < a) return p;
            if (p < b) return a;
            return p - d;
        },
        [a, b, d](int64_t p) -> std::optional<int64_t> {
            if (p <= a) return p;
            if (p <= b) return a;
            return p - d;
        });
}

void RemapHtmlMotionInserted(HtmlMotionTrack& html, int64_t pos, int64_t dur) {
    RemapHtmlMotionTrackIntervals(
        html,
        [pos, dur](int64_t p) -> std::optional<int64_t> {
            return p < pos ? p : p + dur;
        },
        [pos, dur](int64_t p) -> std::optional<int64_t> {
            return p <= pos ? p : p + dur;
        });
}

void RemapHtmlMotionRescaled(HtmlMotionTrack& html, int64_t a, int64_t oldDur, int64_t newDur) {
    const double ratio = oldDur > 0 ? static_cast<double>(newDur) / static_cast<double>(oldDur) : 1.0;
    const int64_t delta = newDur - oldDur;
    RemapHtmlMotionTrackIntervals(
        html,
        [a, oldDur, ratio, delta](int64_t p) -> std::optional<int64_t> {
            if (p < a) return p;
            if (p < a + oldDur) return a + RoundTo100ns(static_cast<double>(p - a) * ratio);
            return p + delta;
        },
        [a, oldDur, ratio, delta](int64_t p) -> std::optional<int64_t> {
            if (p <= a) return p;
            if (p <= a + oldDur) return a + RoundTo100ns(static_cast<double>(p - a) * ratio);
            return p + delta;
        });
}

void PruneSceneOverridesForTimeline(EditTimeline& t) {
    std::vector<std::string> ids;
    ids.reserve(t.clips.size());
    for (const auto& c : t.clips) ids.push_back(c.id);
    PruneSceneClipOverrides(t.scene, ids);
}

// Smallest free "<prefix>-<n>" id (n >= 1) not used by any clip/source/marker
// (optionally also none of `extra`).
std::string MakeUniqueId(const EditTimeline& t, const char* prefix, const std::vector<std::string>* extra = nullptr) {
    std::vector<bool> used;
    auto note = [&](const std::string& id) {
        const std::string p = std::string(prefix) + "-";
        if (id.size() <= p.size() || id.compare(0, p.size(), p) != 0) return;
        int64_t n = 0;
        bool ok = true;
        for (size_t i = p.size(); i < id.size(); ++i) {
            if (id[i] < '0' || id[i] > '9') { ok = false; break; }
            n = n * 10 + (id[i] - '0');
            if (n > 10'000'000) { ok = false; break; }
        }
        if (!ok || n < 1) return;
        if (static_cast<size_t>(n) >= used.size()) used.resize(static_cast<size_t>(n) + 1, false);
        used[static_cast<size_t>(n)] = true;
    };
    for (const auto& c : t.clips) note(c.id);
    for (const auto& s : t.sources) note(s.id);
    for (const auto& m : t.markers) note(m.id);
    for (const auto& z : t.motion.zooms) note(z.id);
    for (const auto& c : t.motion.clips3d) note(c.id);
    for (const auto& cm : t.scene.cameraMotions) note(cm.id);
    for (const auto& c : t.audio.clips) note(c.id);
    for (const auto& s : t.audio.sources) note(s.id);
    for (const auto& b : t.visual.blurRegions) note(b.id);
    for (const auto& sp : t.visual.spotlights) note(sp.id);
    for (const auto& ov : t.visual.overlays) note(ov.id);
    for (const auto& st : t.visual.stickers) note(st.id);
    for (const auto& sub : t.subtitles.cues) note(sub.id);
    // v0.14 overlay ids use their own "hclip-" prefix; noting them keeps the
    // generator reserved-id set complete for any future shared prefix.
    for (const auto& h : t.htmlMotion.overlays) note(h.id);
    if (extra) {
        for (const auto& id : *extra) note(id);
    }
    for (size_t n = 1;; ++n) {
        if (n >= used.size() || !used[n]) {
            return std::string(prefix) + "-" + std::to_string(n);
        }
    }
}

// v0.11: unlocked audio clips follow the content like the motion clips; a
// clip straddling a removed range is split, so fresh ids come from the
// timeline-wide generator (and never repeat within one edit).
void RemapAudioRemoved(EditTimeline& t, int64_t a, int64_t b) {
    std::vector<std::string> fresh;
    RemapAudioTrackRemoved(t.audio, a, b, [&] {
        std::string id = MakeUniqueId(t, "aclip", &fresh);
        fresh.push_back(id);
        return id;
    });
}

// Shift map for a removed interval [a, b): positions inside are dropped,
// positions at/after b shift left by (b - a).
std::optional<int64_t> MapRemoved(int64_t p, int64_t a, int64_t b) {
    if (p < a) return p;
    if (p < b) return std::nullopt;
    return p - (b - a);
}

int ClipIndexById(const EditTimeline& t, const std::string& clipId) {
    for (size_t i = 0; i < t.clips.size(); ++i) {
        if (t.clips[i].id == clipId) return static_cast<int>(i);
    }
    return -1;
}

int SourceIndexById(const EditTimeline& t, const std::string& sourceId) {
    for (size_t i = 0; i < t.sources.size(); ++i) {
        if (t.sources[i].id == sourceId) return static_cast<int>(i);
    }
    return -1;
}

ErrorInfo ClipNotFoundError(const EditTimeline& t, const std::string& clipId) {
    (void)t;
    return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线中不存在 ID 为 \"" + clipId + "\" 的片段。");
}

// Splits clips[idx] at an interior position. Returns the index of the right
// part, or -1 when pos is at/outside the clip bounds (no split needed/possible).
int SplitClipAtIndex(std::vector<EditClip>& clips, int idx, int64_t pos100ns) {
    EditClip& c = clips[static_cast<size_t>(idx)];
    if (pos100ns <= c.timelineStart100ns || pos100ns >= c.TimelineEnd100ns()) return -1;
    EditClip right = c;
    const int64_t leftDur = pos100ns - c.timelineStart100ns;
    switch (c.kind) {
        case EditClipKind::Media: {
            const int64_t cut = MediaSourceTimeAt(c, pos100ns);
            if (cut <= c.sourceIn100ns || cut >= c.sourceOut100ns) return -1;
            right.sourceIn100ns = cut;
            c.sourceOut100ns = cut;
            c.duration100ns = MediaDuration100ns(c.sourceIn100ns, c.sourceOut100ns, c.speed);
            right.duration100ns = MediaDuration100ns(right.sourceIn100ns, right.sourceOut100ns, right.speed);
            break;
        }
        case EditClipKind::Freeze:
        case EditClipKind::Black:
        default:
            c.duration100ns = leftDur;
            right.duration100ns = right.duration100ns - leftDur;
            break;
    }
    right.id.clear(); // caller assigns fresh ids
    if (right.duration100ns < kEditMinClipDuration100ns || c.duration100ns < kEditMinClipDuration100ns) {
        return -1;
    }
    clips.insert(clips.begin() + idx + 1, right);
    return idx + 1;
}

Result<EditTimeline> Finish(EditTimeline t) {
    if (t.schemaVersion != kCurrentEditTimelineSchemaVersion) {
        t.schemaVersion = kCurrentEditTimelineSchemaVersion;
    }
    return NormalizeEditTimeline(std::move(t));
}

// Resolves an absolute path for a media reference and makes it UTF-8.
std::string AbsolutePathUtf8(const std::string& pathUtf8) {
    std::error_code ec;
    std::filesystem::path p = PathFromUtf8(pathUtf8);
    if (!p.is_absolute()) {
        p = std::filesystem::absolute(p, ec);
    }
    if (ec) return PathToUtf8(PathFromUtf8(pathUtf8).lexically_normal());
    return PathToUtf8(std::filesystem::weakly_canonical(p, ec).lexically_normal());
}

// Canonical form of `path` for comparisons and relative paths: weakly
// canonical when possible (resolves the 8.3 short name, casing and reparse
// points of the existing prefix), else the lexically normal path.
std::filesystem::path CanonicalForCompare(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
    if (ec) return path.lexically_normal();
    return canonical;
}

// True when `path` lies inside `dir` (both absolute, lexical comparison after
// canonicalization when possible).
bool IsPathInside(const std::filesystem::path& path, const std::filesystem::path& dir) {
    const std::filesystem::path cPath = CanonicalForCompare(path);
    const std::filesystem::path cDir = CanonicalForCompare(dir);
    auto rel = cPath.lexically_relative(cDir);
    if (rel.empty() || rel.is_absolute()) return false;
    for (const auto& part : rel) {
        if (part == L"..") return false;
    }
    return true;
}

// Package-relative paths are always stored with '/' separators (stable in
// edit_timeline.json and CLI output regardless of the platform). Both paths
// are brought to the same canonical form first, like IsPathInside does: the
// package directory and a media file inside it may be handed over in
// different forms (8.3 short name vs. long name, casing), and the lexical
// relative path of mismatched forms would not resolve back to the file.
std::string PackageRelativeUtf8(const std::filesystem::path& absPath, const std::filesystem::path& packageDir) {
    std::string rel = PathToUtf8(CanonicalForCompare(absPath).lexically_relative(CanonicalForCompare(packageDir)));
    for (auto& ch : rel) {
        if (ch == '\\') ch = '/';
    }
    return rel;
}

void FillSourceFromProbe(EditMediaSource& src, const MediaProbeInfo& probe) {
    src.width = probe.videoWidth;
    src.height = probe.videoHeight;
    src.fps = probe.nominalFps;
    src.duration100ns = RoundTo100ns(probe.durationSeconds * 1e7);
    src.hasAudio = probe.hasAudio;
    src.videoCodec = probe.videoCodec;
    src.audioCodec = probe.audioCodec;
}

} // namespace

// ---------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------

const char* ToString(EditClipKind kind) noexcept { return KindName(kind); }

bool ParseEditClipKind(const std::string& text, EditClipKind& out) noexcept {
    if (text == "media") { out = EditClipKind::Media; return true; }
    if (text == "freeze") { out = EditClipKind::Freeze; return true; }
    if (text == "black") { out = EditClipKind::Black; return true; }
    if (text == "motion") { out = EditClipKind::Motion; return true; }
    return false;
}

const char* ToString(EditSourceKind kind) noexcept {
    return kind == EditSourceKind::Screen ? "screen" : "external";
}

bool ParseEditSourceKind(const std::string& text, EditSourceKind& out) noexcept {
    if (text == "screen") { out = EditSourceKind::Screen; return true; }
    if (text == "external") { out = EditSourceKind::External; return true; }
    return false;
}

const char* ToString(EditTrimSide side) noexcept {
    return side == EditTrimSide::Before ? "before" : "after";
}

bool ParseEditTrimSide(const std::string& text, EditTrimSide& out) noexcept {
    if (text == "before") { out = EditTrimSide::Before; return true; }
    if (text == "after") { out = EditTrimSide::After; return true; }
    return false;
}

const char* ToString(ImportMediaMode mode) noexcept {
    return mode == ImportMediaMode::Copy ? "copy" : "reference";
}

bool ParseImportMediaMode(const std::string& text, ImportMediaMode& out) noexcept {
    if (text == "copy") { out = ImportMediaMode::Copy; return true; }
    if (text == "reference") { out = ImportMediaMode::Reference; return true; }
    return false;
}

// ---------------------------------------------------------------------------
// EditTimeline helpers
// ---------------------------------------------------------------------------

int64_t EditTimeline::Duration100ns() const noexcept {
    if (clips.empty()) return 0;
    return clips.back().TimelineEnd100ns();
}

const EditClip* EditTimeline::FindClip(const std::string& id) const noexcept {
    for (const auto& c : clips) {
        if (c.id == id) return &c;
    }
    return nullptr;
}

const EditMediaSource* EditTimeline::FindSource(const std::string& id) const noexcept {
    for (const auto& s : sources) {
        if (s.id == id) return &s;
    }
    return nullptr;
}

int EditTimeline::FindClipIndexAt(int64_t timeline100ns) const noexcept {
    if (timeline100ns < 0 || clips.empty()) return -1;
    // binary search: first clip with end > t
    size_t lo = 0, hi = clips.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (clips[mid].TimelineEnd100ns() <= timeline100ns) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= clips.size()) return -1;
    if (clips[lo].timelineStart100ns > timeline100ns) return -1;
    return static_cast<int>(lo);
}

const EditClip* EditTimeline::ClipAt(int64_t timeline100ns) const noexcept {
    const int idx = FindClipIndexAt(timeline100ns);
    return idx < 0 ? nullptr : &clips[static_cast<size_t>(idx)];
}

const EditMediaSource* EditTimeline::PrimaryScreenSource() const noexcept {
    for (const auto& s : sources) {
        if (s.kind == EditSourceKind::Screen) return &s;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Validation / normalization
// ---------------------------------------------------------------------------

std::vector<ErrorInfo> ValidateEditTimeline(const EditTimeline& timeline) {
    std::vector<ErrorInfo> problems;
    auto add = [&](std::string msg) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, std::move(msg)));
    };

    if (timeline.schemaVersion < 1 || timeline.schemaVersion > kCurrentEditTimelineSchemaVersion) {
        add("edit_timeline.json schemaVersion 无效：" + std::to_string(timeline.schemaVersion));
    }

    for (const auto& s : timeline.sources) {
        if (s.id.empty()) add("媒体来源缺少 ID。");
        if (s.path.empty()) add("媒体来源 " + s.id + " 缺少路径。");
        if (!s.external && !s.path.empty() && !IsPackageRelativePath(s.path)) {
            add("媒体来源 " + s.id + " 的包内路径无效（必须为相对路径且不含 ..）：" + s.path);
        }
        if (s.duration100ns < 0) add("媒体来源 " + s.id + " 的时长为负数。");
    }
    for (size_t i = 0; i < timeline.sources.size(); ++i) {
        for (size_t j = i + 1; j < timeline.sources.size(); ++j) {
            if (timeline.sources[i].id == timeline.sources[j].id) {
                add("媒体来源 ID 重复：" + timeline.sources[i].id);
            }
        }
    }

    for (size_t i = 0; i < timeline.clips.size(); ++i) {
        const EditClip& c = timeline.clips[i];
        const std::string tag = "片段 " + (c.id.empty() ? std::string("#" + std::to_string(i)) : c.id);
        if (c.id.empty()) add("片段 #" + std::to_string(i) + " 缺少 ID。");
        if (c.timelineStart100ns < 0) add(tag + " 的时间线起点为负数。");
        if (c.duration100ns < kEditMinClipDuration100ns) {
            add(tag + " 的时长过短（最短 1 ms）。");
        } else if (c.duration100ns > kEditMaxClipDuration100ns) {
            add(tag + " 的时长超过 12 小时上限。");
        }
        switch (c.kind) {
            case EditClipKind::Media: {
                if (c.sourceId.empty()) { add(tag + " 缺少媒体来源。"); break; }
                const EditMediaSource* src = timeline.FindSource(c.sourceId);
                if (!src) { add(tag + " 引用了不存在的媒体来源 " + c.sourceId + "。"); break; }
                if (c.sourceIn100ns < 0) add(tag + " 的源入点为负数。");
                if (c.sourceOut100ns <= c.sourceIn100ns) add(tag + " 的源出点必须大于入点。");
                if (!IsSpeedValid(c.speed)) {
                    add(tag + " 的速度无效（允许 1x~100x）：" + std::to_string(c.speed));
                }
                if (src->duration100ns > 0 && c.sourceOut100ns > src->duration100ns + kEditTimeUnitsPerSecond / 30) {
                    add(tag + " 的源出点超出媒体时长。");
                }
                break;
            }
            case EditClipKind::Freeze: {
                if (c.sourceId.empty()) { add(tag + " 缺少媒体来源。"); break; }
                if (!timeline.FindSource(c.sourceId)) add(tag + " 引用了不存在的媒体来源 " + c.sourceId + "。");
                if (c.sourceIn100ns < 0) add(tag + " 的冻结帧时间为负数。");
                break;
            }
            case EditClipKind::Black:
                break;
            case EditClipKind::Motion:
                if (!c.sourceId.empty()) add(tag + " HTML 动效片段不应引用媒体来源。");
                for (const ErrorInfo& e : ValidateHtmlMotionClipData(c.htmlMotion, tag)) add(e.message);
                // Same ceiling as the insert / CLI / overlay paths: a hand-edited file
                // or an API data swap cannot leave a transition longer than its template.
                if (ErrorInfo e = HtmlMotionTemplateMaxDurationProblem(c.htmlMotion, c.duration100ns, tag); !e.Ok()) add(e.message);
                break;
        }
        if (i > 0) {
            const EditClip& prev = timeline.clips[i - 1];
            if (prev.TimelineEnd100ns() != c.timelineStart100ns) {
                add(tag + " 与前一片段不连续（预期起点 " + std::to_string(prev.TimelineEnd100ns()) +
                    "，实际 " + std::to_string(c.timelineStart100ns) + "）。");
            }
        } else if (c.timelineStart100ns != 0) {
            add(tag + " 必须从时间线 0 开始。");
        }
    }
    for (size_t i = 0; i < timeline.clips.size(); ++i) {
        for (size_t j = i + 1; j < timeline.clips.size(); ++j) {
            if (!timeline.clips[i].id.empty() && timeline.clips[i].id == timeline.clips[j].id) {
                add("片段 ID 重复：" + timeline.clips[i].id);
            }
        }
    }

    const int64_t total = timeline.Duration100ns();
    for (size_t i = 0; i < timeline.markers.size(); ++i) {
        const EditMarker& m = timeline.markers[i];
        if (m.id.empty()) add("标记 #" + std::to_string(i) + " 缺少 ID。");
        if (m.timeline100ns < 0 || m.timeline100ns > total) {
            add("标记 " + m.id + " 的位置超出时间线范围。");
        }
        if (i > 0 && timeline.markers[i - 1].timeline100ns > m.timeline100ns) {
            add("标记未按时间排序：" + m.id);
        }
        for (size_t j = i + 1; j < timeline.markers.size(); ++j) {
            if (!m.id.empty() && m.id == timeline.markers[j].id) add("标记 ID 重复：" + m.id);
        }
    }

    // v0.9 motion track (ids must not collide with clips / sources / markers).
    {
        std::vector<std::string> reserved;
        std::vector<std::string> clipIds;
        reserved.reserve(timeline.clips.size() + timeline.sources.size() + timeline.markers.size() +
                         timeline.motion.zooms.size() + timeline.motion.clips3d.size());
        clipIds.reserve(timeline.clips.size());
        for (const auto& c : timeline.clips) {
            reserved.push_back(c.id);
            clipIds.push_back(c.id);
        }
        for (const auto& s : timeline.sources) reserved.push_back(s.id);
        for (const auto& m : timeline.markers) reserved.push_back(m.id);
        for (const ErrorInfo& e : ValidateMotionTrack(timeline.motion, total, reserved)) {
            add(e.message);
        }
        // v0.10 scene track (camera motion ids must not collide with motion clips either).
        for (const auto& z : timeline.motion.zooms) reserved.push_back(z.id);
        for (const auto& c3 : timeline.motion.clips3d) reserved.push_back(c3.id);
        for (const ErrorInfo& e : ValidateSceneTrack(timeline.scene, total, clipIds, reserved)) {
            add(e.message);
        }
        // v0.11 audio mix (audio ids must not collide with any other element;
        // scene camera motion ids are reserved for audio ids as well).
        for (const auto& cm : timeline.scene.cameraMotions) reserved.push_back(cm.id);
        for (const ErrorInfo& e : ValidateAudioTrack(timeline.audio, total, reserved)) {
            add(e.message);
        }
        std::vector<std::string> sourceIds;
        sourceIds.reserve(timeline.sources.size());
        for (const auto& s : timeline.sources) sourceIds.push_back(s.id);
        // v0.11 audio clip / source ids are reserved for visual ids as well.
        for (const auto& c : timeline.audio.clips) reserved.push_back(c.id);
        for (const auto& s : timeline.audio.sources) reserved.push_back(s.id);
        for (const ErrorInfo& e : ValidateVisualTrack(timeline.visual, total, sourceIds, reserved)) {
            add(e.message);
        }
        // v0.13 subtitle track (cue ids must not collide with audio or visual ids);
        // v0.14 HTML motion overlays (ids must not collide with any other
        // element; visual and subtitle ids are reserved for them as well).
        for (const auto& b : timeline.visual.blurRegions) reserved.push_back(b.id);
        for (const auto& sp : timeline.visual.spotlights) reserved.push_back(sp.id);
        for (const auto& ov : timeline.visual.overlays) reserved.push_back(ov.id);
        for (const auto& st : timeline.visual.stickers) reserved.push_back(st.id);
        for (const ErrorInfo& e : ValidateSubtitleTrack(timeline.subtitles, total, reserved)) {
            add(e.message);
        }
        for (const auto& sub : timeline.subtitles.cues) reserved.push_back(sub.id);
        for (const ErrorInfo& e : ValidateHtmlMotionTrack(timeline.htmlMotion, total, reserved)) {
            add(e.message);
        }
    }
    return problems;
}

Result<EditTimeline> NormalizeEditTimeline(EditTimeline timeline) {
    timeline.schemaVersion = kCurrentEditTimelineSchemaVersion;
    for (auto& c : timeline.clips) {
        if (c.kind == EditClipKind::Media) {
            c.duration100ns = MediaDuration100ns(c.sourceIn100ns, c.sourceOut100ns, c.speed);
        } else {
            // Freeze / Black / Motion clips are always 1x with an explicit duration.
            c.speed = 1.0;
        }
    }
    std::stable_sort(timeline.clips.begin(), timeline.clips.end(),
        [](const EditClip& a, const EditClip& b) { return a.timelineStart100ns < b.timelineStart100ns; });
    Relayout(timeline.clips);
    SortMarkers(timeline.markers);
    timeline.motion.Sort();
    timeline.scene.Sort();
    // Audio clips never reach past the timeline end.
    ClampAudioTrackToDuration(timeline.audio, timeline.Duration100ns());
    timeline.visual.Sort();
    timeline.subtitles.Sort();
    timeline.htmlMotion.Sort();

    const std::vector<ErrorInfo> problems = ValidateEditTimeline(timeline);
    if (!problems.empty()) {
        return Result<EditTimeline>::Failure(JoinProblems(problems));
    }
    return Result<EditTimeline>::Success(std::move(timeline));
}

Result<std::string> ResolveEditSourcePathUtf8(
    const EditMediaSource& source,
    const std::string& packageDirUtf8)
{
    if (source.path.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "媒体来源 " + source.id + " 缺少路径。");
    }
    const std::filesystem::path p = PathFromUtf8(source.path);
    if (p.is_absolute()) {
        return Result<std::string>::Success(PathToUtf8(p.lexically_normal()));
    }
    if (!IsPackageRelativePath(source.path)) {
        return Result<std::string>::Failure(
            ErrorCode::InvalidArgument,
            "媒体来源 " + source.id + " 的包内路径无效：" + source.path);
    }
    if (packageDirUtf8.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "工程目录为空，无法解析媒体来源 " + source.id + "。");
    }
    return Result<std::string>::Success(PathToUtf8((PathFromUtf8(packageDirUtf8) / p).lexically_normal()));
}

std::vector<ErrorInfo> ValidateEditSourceFiles(
    const EditTimeline& timeline,
    const std::string& packageDirUtf8,
    EditSourceFileScope scope)
{
    std::vector<ErrorInfo> problems;
    std::vector<std::string> reported;
    auto checkMediaSource = [&](const std::string& id, const std::string& sourceId, const char* kindTag) {
        if (sourceId.empty()) return;
        if (std::find(reported.begin(), reported.end(), sourceId) != reported.end()) return;
        const EditMediaSource* src = timeline.FindSource(sourceId);
        if (!src) {
            reported.push_back(sourceId);
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument,
                std::string(kindTag) + " " + id + " 引用了不存在的媒体来源 " + sourceId + "。"));
            return;
        }
        reported.push_back(sourceId);
        auto resolved = ResolveEditSourcePathUtf8(*src, packageDirUtf8);
        if (!resolved.Ok()) {
            problems.push_back(resolved.error);
            return;
        }
        std::error_code ec;
        const std::filesystem::path p = PathFromUtf8(resolved.value);
        if (!std::filesystem::exists(p, ec) || !std::filesystem::is_regular_file(p, ec)) {
            problems.push_back(ErrorInfo::Make(
                ErrorCode::IoError,
                "媒体文件不存在：" + resolved.value + "（来源 " + src->id + (src->displayName.empty() ? std::string() : " " + src->displayName) +
                    "）。请用 --timeline-relink 重新链接。"));
        }
    };
    for (const auto& c : timeline.clips) {
        if (c.kind == EditClipKind::Black || c.sourceId.empty()) continue;
        checkMediaSource(c.id, c.sourceId, "片段");
    }
    // v0.12 B-Roll layers often reference a source that never sits on the main
    // track: check them here too so a missing file fails up front (before an
    // encoder is created and half the film is rendered), not mid-export. Their
    // own audio tracks are part of the mix, so the audio-only export checks
    // them as well.
    for (const auto& ov : timeline.visual.overlays) {
        checkMediaSource(ov.id, ov.sourceId, "画中画");
    }
    // Stickers are package-relative image files (<pkg>/stickers/...). Only the
    // video path decodes them; the audio mix never does.
    if (scope == EditSourceFileScope::AudioMix) return problems;
    for (const auto& st : timeline.visual.stickers) {
        if (st.imagePath.empty()) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "贴纸 " + st.id + " 缺少图片路径。"));
            continue;
        }
        EditMediaSource stickerSource{};
        stickerSource.id = st.id;
        stickerSource.path = st.imagePath;
        const auto resolved = ResolveEditSourcePathUtf8(stickerSource, packageDirUtf8);
        if (!resolved.Ok()) {
            problems.push_back(resolved.error);
            continue;
        }
        std::error_code ec;
        const std::filesystem::path p = PathFromUtf8(resolved.value);
        if (!std::filesystem::exists(p, ec) || !std::filesystem::is_regular_file(p, ec)) {
            problems.push_back(ErrorInfo::Make(ErrorCode::IoError, "贴纸图片不存在：" + resolved.value + "（贴纸 " + st.id + "）。"));
        }
    }
    // v0.14 HTML motion image slots (avatar / screenshot) are package-relative
    // image files like the stickers: on the main-track transitions and on the
    // overlay lanes.
    auto checkHtmlMotionImages = [&](const std::string& id, const HtmlMotionClipData& data) {
        for (const auto& e : data.edits) {
            if (e.imagePath.empty()) continue;
            EditMediaSource imageSource{};
            imageSource.id = id;
            imageSource.path = e.imagePath;
            const auto resolved = ResolveEditSourcePathUtf8(imageSource, packageDirUtf8);
            if (!resolved.Ok()) {
                problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "HTML 动效片段 " + id + " 的图片位 " + e.elementId + " 路径无效。"));
                continue;
            }
            std::error_code ec;
            const std::filesystem::path p = PathFromUtf8(resolved.value);
            if (!std::filesystem::exists(p, ec) || !std::filesystem::is_regular_file(p, ec)) {
                problems.push_back(ErrorInfo::Make(
                    ErrorCode::IoError, "HTML 动效图片不存在：" + resolved.value + "（片段 " + id + " 图片位 " + e.elementId + "）。"));
            }
        }
    };
    for (const auto& c : timeline.clips) {
        if (c.kind == EditClipKind::Motion) checkHtmlMotionImages(c.id, c.htmlMotion);
    }
    for (const auto& h : timeline.htmlMotion.overlays) checkHtmlMotionImages(h.id, h.data);
    return problems;
}

// ---------------------------------------------------------------------------
// Time mapping
// ---------------------------------------------------------------------------

EditSourceTimeRef MapOutputTimeToSource(const EditTimeline& timeline, int64_t timeline100ns) noexcept {
    EditSourceTimeRef ref{};
    ref.clipIndex = timeline.FindClipIndexAt(timeline100ns);
    if (ref.clipIndex < 0) return ref;
    const EditClip& c = timeline.clips[static_cast<size_t>(ref.clipIndex)];
    ref.clip = &c;
    // Black / Motion clips have no source media behind them.
    if (c.kind == EditClipKind::Black || c.kind == EditClipKind::Motion) return ref;
    ref.source = timeline.FindSource(c.sourceId);
    if (c.kind == EditClipKind::Freeze) {
        ref.source100ns = c.sourceIn100ns;
        ref.frozen = true;
    } else {
        ref.source100ns = MapOutputTimeToClipSource(c, timeline100ns);
    }
    return ref;
}

int64_t MapOutputTimeToClipSource(const EditClip& clip, int64_t timeline100ns) noexcept {
    if (clip.kind == EditClipKind::Freeze) return clip.sourceIn100ns;
    if (clip.kind != EditClipKind::Media) return 0;
    return MediaSourceTimeAt(clip, timeline100ns);
}

int64_t MapClipSourceToOutputTime(const EditClip& clip, int64_t source100ns) noexcept {
    if (clip.kind == EditClipKind::Freeze) return clip.timelineStart100ns;
    if (clip.kind != EditClipKind::Media) return clip.timelineStart100ns;
    const int64_t rel = source100ns - clip.sourceIn100ns;
    if (rel <= 0) return clip.timelineStart100ns;
    if (!IsSpeedValid(clip.speed)) return clip.timelineStart100ns;
    const int64_t local = RoundTo100ns(static_cast<double>(rel) / clip.speed);
    return clip.timelineStart100ns + local;
}

std::vector<MouseEventRecord> RemapMouseEventsToOutputClock(
    const EditTimeline& timeline,
    const std::vector<MouseEventRecord>& sourceEvents)
{
    std::vector<MouseEventRecord> out;
    out.reserve(sourceEvents.size());
    const EditMediaSource* primary = timeline.PrimaryScreenSource();
    if (!primary) return out;
    for (const auto& c : timeline.clips) {
        if (c.kind != EditClipKind::Media || c.sourceId != primary->id) continue;
        const int64_t srcInMs = c.sourceIn100ns / 10'000LL;
        const int64_t srcOutMs = (c.sourceOut100ns + 9'999LL) / 10'000LL;
        auto lo = std::lower_bound(sourceEvents.begin(), sourceEvents.end(), srcInMs,
            [](const MouseEventRecord& e, int64_t t) { return e.tMs < t; });
        for (; lo != sourceEvents.end() && lo->tMs < srcOutMs; ++lo) {
            const int64_t src100ns = lo->tMs * 10'000LL;
            if (src100ns < c.sourceIn100ns || src100ns >= c.sourceOut100ns) continue;
            MouseEventRecord e = *lo;
            e.tMs = MapClipSourceToOutputTime(c, src100ns) / 10'000LL;
            out.push_back(std::move(e));
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const MouseEventRecord& a, const MouseEventRecord& b) { return a.tMs < b.tMs; });
    return out;
}

std::vector<KeyEventRecord> RemapKeyEventsToOutputClock(
    const EditTimeline& timeline,
    const std::vector<KeyEventRecord>& sourceEvents)
{
    std::vector<KeyEventRecord> out;
    out.reserve(sourceEvents.size());
    const EditMediaSource* primary = timeline.PrimaryScreenSource();
    if (!primary) return out;
    for (const auto& c : timeline.clips) {
        if (c.kind != EditClipKind::Media || c.sourceId != primary->id) continue;
        const int64_t srcInMs = c.sourceIn100ns / 10'000LL;
        const int64_t srcOutMs = (c.sourceOut100ns + 9'999LL) / 10'000LL;
        auto lo = std::lower_bound(sourceEvents.begin(), sourceEvents.end(), srcInMs,
            [](const KeyEventRecord& e, int64_t t) { return e.tMs < t; });
        for (; lo != sourceEvents.end() && lo->tMs < srcOutMs; ++lo) {
            const int64_t src100ns = lo->tMs * 10'000LL;
            if (src100ns < c.sourceIn100ns || src100ns >= c.sourceOut100ns) continue;
            KeyEventRecord e = *lo;
            e.tMs = MapClipSourceToOutputTime(c, src100ns) / 10'000LL;
            out.push_back(std::move(e));
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const KeyEventRecord& a, const KeyEventRecord& b) { return a.tMs < b.tMs; });
    return out;
}

// ---------------------------------------------------------------------------
// Edit operations
// ---------------------------------------------------------------------------

Result<EditTimeline> SplitClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    int64_t timeline100ns)
{
    const int idx = ClipIndexById(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(ClipNotFoundError(timeline, clipId));
    const EditClip& c = timeline.clips[static_cast<size_t>(idx)];
    if (timeline100ns <= c.timelineStart100ns || timeline100ns >= c.TimelineEnd100ns()) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "分割位置必须严格位于片段内部（" + FormatDuration(static_cast<double>(c.timelineStart100ns) / 1e7) + " ~ " +
                FormatDuration(static_cast<double>(c.TimelineEnd100ns()) / 1e7) + "）。");
    }
    EditTimeline next = timeline;
    std::vector<EditClip> clips = next.clips;
    const int rightIdx = SplitClipAtIndex(clips, idx, timeline100ns);
    if (rightIdx < 0) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "分割位置过靠近片段边界，无法分割出 ≥ 1 ms 的两段。");
    }
    const std::string rightId = MakeUniqueId(next, "clip");
    clips[static_cast<size_t>(rightIdx)].id = rightId;
    // Keep the right part's label only when it is empty; label duplicates are allowed (not an id).
    next.clips = std::move(clips);
    PropagateSceneClipOverridesOnSplit(next.scene, clipId, rightId);
    Relayout(next.clips);
    return Finish(std::move(next));
}

Result<EditTimeline> RippleTrimClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    EditTrimSide side,
    int64_t timeline100ns)
{
    const int idx = ClipIndexById(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(ClipNotFoundError(timeline, clipId));
    const EditClip c = timeline.clips[static_cast<size_t>(idx)];
    const int64_t a = c.timelineStart100ns;
    const int64_t b = c.TimelineEnd100ns();
    if (timeline100ns <= a || timeline100ns >= b) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "修剪位置必须严格位于片段内部（" + FormatDuration(static_cast<double>(a) / 1e7) + " ~ " +
                FormatDuration(static_cast<double>(b) / 1e7) + "）。");
    }
    EditTimeline next = timeline;
    EditClip& clip = next.clips[static_cast<size_t>(idx)];
    if (side == EditTrimSide::Before) {
        if (clip.kind == EditClipKind::Media) {
            const int64_t cut = MediaSourceTimeAt(clip, timeline100ns);
            if (cut >= clip.sourceOut100ns) {
                return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "修剪后片段源范围为空。");
            }
            clip.sourceIn100ns = cut;
            clip.duration100ns = MediaDuration100ns(clip.sourceIn100ns, clip.sourceOut100ns, clip.speed);
        } else {
            clip.duration100ns = b - timeline100ns;
        }
        RemapMarkers(next.markers, [&](int64_t p) -> std::optional<int64_t> { return MapRemoved(p, a, timeline100ns); });
        RemapMotionRemoved(next.motion, a, timeline100ns);
        RemapSceneRemoved(next.scene, a, timeline100ns);
        RemapAudioRemoved(next, a, timeline100ns);
        RemapVisualRemoved(next.visual, a, timeline100ns);
        RemapSubtitlesRemoved(next.subtitles, a, timeline100ns);
        RemapHtmlMotionRemoved(next.htmlMotion, a, timeline100ns);
    } else {
        if (clip.kind == EditClipKind::Media) {
            const int64_t cut = MediaSourceTimeAt(clip, timeline100ns);
            if (cut <= clip.sourceIn100ns) {
                return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "修剪后片段源范围为空。");
            }
            clip.sourceOut100ns = cut;
            clip.duration100ns = MediaDuration100ns(clip.sourceIn100ns, clip.sourceOut100ns, clip.speed);
        } else {
            clip.duration100ns = timeline100ns - a;
        }
        RemapMarkers(next.markers, [&](int64_t p) -> std::optional<int64_t> { return MapRemoved(p, timeline100ns, b); });
        RemapMotionRemoved(next.motion, timeline100ns, b);
        RemapSceneRemoved(next.scene, timeline100ns, b);
        RemapAudioRemoved(next, timeline100ns, b);
        RemapVisualRemoved(next.visual, timeline100ns, b);
        RemapSubtitlesRemoved(next.subtitles, timeline100ns, b);
        RemapHtmlMotionRemoved(next.htmlMotion, timeline100ns, b);
    }
    if (clip.duration100ns < kEditMinClipDuration100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "修剪后片段时长不足 1 ms。");
    }
    Relayout(next.clips);
    return Finish(std::move(next));
}

Result<EditTimeline> RippleDeleteClip(const EditTimeline& timeline, const std::string& clipId) {
    const int idx = ClipIndexById(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(ClipNotFoundError(timeline, clipId));
    const EditClip c = timeline.clips[static_cast<size_t>(idx)];
    const int64_t a = c.timelineStart100ns;
    const int64_t b = c.TimelineEnd100ns();
    EditTimeline next = timeline;
    next.clips.erase(next.clips.begin() + idx);
    RemapMarkers(next.markers, [&](int64_t p) -> std::optional<int64_t> { return MapRemoved(p, a, b); });
    RemapMotionRemoved(next.motion, a, b);
    RemapSceneRemoved(next.scene, a, b);
    RemapAudioRemoved(next, a, b);
    RemapVisualRemoved(next.visual, a, b);
    RemapSubtitlesRemoved(next.subtitles, a, b);
    RemapHtmlMotionRemoved(next.htmlMotion, a, b);
    PruneSceneOverridesForTimeline(next);
    Relayout(next.clips);
    return Finish(std::move(next));
}

Result<EditTimeline> RippleDeleteRange(
    const EditTimeline& timeline,
    int64_t start100ns,
    int64_t end100ns)
{
    const int64_t total = timeline.Duration100ns();
    if (start100ns < 0 || end100ns <= start100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "删除范围无效：终点必须大于起点且起点 ≥ 0。");
    }
    if (start100ns >= total) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "删除起点超出时间线末尾。");
    }
    if (end100ns > total) end100ns = total;

    // Split the clips straddling the range boundaries, then drop everything inside.
    EditTimeline prepared = timeline;
    if (prepared.ClipAt(start100ns) && prepared.ClipAt(start100ns)->timelineStart100ns < start100ns) {
        Result<EditTimeline> split = SplitClip(prepared, prepared.ClipAt(start100ns)->id, start100ns);
        if (!split.Ok()) return split;
        prepared = std::move(split.value);
    }
    if (prepared.ClipAt(end100ns - 1) && prepared.ClipAt(end100ns - 1)->TimelineEnd100ns() > end100ns) {
        Result<EditTimeline> split = SplitClip(prepared, prepared.ClipAt(end100ns - 1)->id, end100ns);
        if (!split.Ok()) return split;
        prepared = std::move(split.value);
    }
    EditTimeline next = std::move(prepared);
    std::vector<EditClip> kept;
    kept.reserve(next.clips.size());
    for (auto& c : next.clips) {
        const int64_t a = c.timelineStart100ns;
        const int64_t b = c.TimelineEnd100ns();
        if (a >= start100ns && b <= end100ns) continue;
        kept.push_back(std::move(c));
    }
    next.clips = std::move(kept);
    RemapMarkers(next.markers, [&](int64_t p) -> std::optional<int64_t> { return MapRemoved(p, start100ns, end100ns); });
    RemapMotionRemoved(next.motion, start100ns, end100ns);
    RemapSceneRemoved(next.scene, start100ns, end100ns);
    RemapAudioRemoved(next, start100ns, end100ns);
    RemapVisualRemoved(next.visual, start100ns, end100ns);
    RemapSubtitlesRemoved(next.subtitles, start100ns, end100ns);
    RemapHtmlMotionRemoved(next.htmlMotion, start100ns, end100ns);
    PruneSceneOverridesForTimeline(next);
    Relayout(next.clips);
    return Finish(std::move(next));
}

Result<EditTimeline> MergeClips(
    const EditTimeline& timeline,
    const std::string& firstClipId,
    const std::string& secondClipId)
{
    const int first = ClipIndexById(timeline, firstClipId);
    if (first < 0) return Result<EditTimeline>::Failure(ClipNotFoundError(timeline, firstClipId));
    const int second = ClipIndexById(timeline, secondClipId);
    if (second < 0) return Result<EditTimeline>::Failure(ClipNotFoundError(timeline, secondClipId));
    if (second != first + 1) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "只能合并时间线上相邻的两个片段。");
    }
    const EditClip& a = timeline.clips[static_cast<size_t>(first)];
    const EditClip& b = timeline.clips[static_cast<size_t>(second)];
    if (a.kind != EditClipKind::Media || b.kind != EditClipKind::Media) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "只能合并两个媒体片段（冻结帧/黑场不可合并）。");
    }
    if (a.sourceId != b.sourceId) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "只能合并来自同一媒体来源的片段。");
    }
    if (a.speed != b.speed) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "只能合并速度相同的片段。");
    }
    if (b.sourceIn100ns != a.sourceOut100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "只能合并源范围连续的片段（中间有删除/修剪时不连续）。");
    }
    EditTimeline next = timeline;
    EditClip& merged = next.clips[static_cast<size_t>(first)];
    merged.sourceOut100ns = b.sourceOut100ns;
    merged.duration100ns = MediaDuration100ns(merged.sourceIn100ns, merged.sourceOut100ns, merged.speed);
    if (merged.label.empty()) merged.label = b.label;
    next.clips.erase(next.clips.begin() + second);
    PruneSceneOverridesForTimeline(next);
    Relayout(next.clips);
    return Finish(std::move(next));
}

Result<EditTimeline> MergeAllAdjacentClips(const EditTimeline& timeline, size_t* mergedCount) {
    EditTimeline next = timeline;
    size_t merges = 0;
    for (size_t i = 0; i + 1 < next.clips.size();) {
        const EditClip& a = next.clips[i];
        const EditClip& b = next.clips[i + 1];
        const bool mergeable =
            a.kind == EditClipKind::Media && b.kind == EditClipKind::Media &&
            a.sourceId == b.sourceId && a.speed == b.speed &&
            b.sourceIn100ns == a.sourceOut100ns;
        if (!mergeable) {
            ++i;
            continue;
        }
        EditClip& merged = next.clips[i];
        merged.sourceOut100ns = b.sourceOut100ns;
        merged.duration100ns = MediaDuration100ns(merged.sourceIn100ns, merged.sourceOut100ns, merged.speed);
        if (merged.label.empty()) merged.label = b.label;
        next.clips.erase(next.clips.begin() + static_cast<std::ptrdiff_t>(i) + 1);
        ++merges;
    }
    if (mergedCount) *mergedCount = merges;
    if (merges == 0) {
        return Result<EditTimeline>::Success(std::move(next));
    }
    PruneSceneOverridesForTimeline(next);
    Relayout(next.clips);
    return Finish(std::move(next));
}

// Splits the clip at `pos` (if interior) and inserts `newClip` there; markers
// at/after pos shift right by the new clip's duration.
Result<EditTimeline> InsertClipAt(EditTimeline next, int64_t pos100ns, EditClip newClip) {
    const int64_t total = next.Duration100ns();
    if (pos100ns < 0 || pos100ns > total) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "插入位置超出时间线范围（0 ~ " + FormatDuration(static_cast<double>(total) / 1e7) + "）。");
    }
    int insertIdx = -1;
    if (next.clips.empty()) {
        insertIdx = 0;
    } else if (pos100ns >= total) {
        insertIdx = static_cast<int>(next.clips.size());
    } else {
        const EditClip* covered = next.ClipAt(pos100ns);
        if (!covered) return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "插入位置未落在任何片段内。");
        const int idx = ClipIndexById(next, covered->id);
        if (covered->timelineStart100ns == pos100ns) {
            insertIdx = idx;
        } else {
            std::vector<EditClip> clips = next.clips;
            const int rightIdx = SplitClipAtIndex(clips, idx, pos100ns);
            if (rightIdx < 0) {
                // Too close to the clip end: insert before the next clip instead.
                insertIdx = idx + 1;
            } else {
                const std::string origClipId = covered->id;
                std::string rightId = MakeUniqueId(next, "clip");
                if (rightId == newClip.id) {
                    // The inserted clip already took that id: pick the next free one.
                    EditTimeline reserved = next;
                    EditClip placeholder{};
                    placeholder.id = newClip.id;
                    reserved.clips.push_back(placeholder);
                    rightId = MakeUniqueId(reserved, "clip");
                }
                clips[static_cast<size_t>(rightIdx)].id = rightId;
                next.clips = std::move(clips);
                PropagateSceneClipOverridesOnSplit(next.scene, origClipId, rightId);
                insertIdx = rightIdx;
            }
        }
    }
    const int64_t dur = newClip.duration100ns;
    newClip.timelineStart100ns = pos100ns;
    next.clips.insert(next.clips.begin() + insertIdx, newClip);
    RemapMarkers(next.markers, [&](int64_t p) -> std::optional<int64_t> {
        return p < pos100ns ? std::optional<int64_t>(p) : std::optional<int64_t>(p + dur);
    });
    RemapMotionInserted(next.motion, pos100ns, dur);
    RemapSceneInserted(next.scene, pos100ns, dur);
    RemapAudioTrackInserted(next.audio, pos100ns, dur);
    RemapVisualInserted(next.visual, pos100ns, dur);
    RemapSubtitlesInserted(next.subtitles, pos100ns, dur);
    RemapHtmlMotionInserted(next.htmlMotion, pos100ns, dur);
    Relayout(next.clips);
    return Finish(std::move(next));
}

Result<EditTimeline> InsertFreezeFrame(
    const EditTimeline& timeline,
    const std::string& clipId,
    int64_t timeline100ns,
    int64_t duration100ns)
{
    const int idx = ClipIndexById(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(ClipNotFoundError(timeline, clipId));
    const EditClip& c = timeline.clips[static_cast<size_t>(idx)];
    if (c.kind == EditClipKind::Black) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "黑场片段没有可冻结的画面。");
    }
    if (c.kind == EditClipKind::Motion) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "HTML 动效片段由模板实时生成，没有可冻结的画面。");
    }
    if (timeline100ns < c.timelineStart100ns || timeline100ns > c.TimelineEnd100ns()) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "冻结帧位置必须位于片段内（" + FormatDuration(static_cast<double>(c.timelineStart100ns) / 1e7) + " ~ " +
                FormatDuration(static_cast<double>(c.TimelineEnd100ns()) / 1e7) + "）。");
    }
    if (duration100ns < kEditMinClipDuration100ns || duration100ns > kEditMaxClipDuration100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "冻结帧时长无效（1 ms ~ 12 小时）。");
    }
    EditTimeline next = timeline;
    EditClip freeze{};
    freeze.id = MakeUniqueId(next, "clip");
    freeze.kind = EditClipKind::Freeze;
    freeze.sourceId = c.sourceId;
    freeze.sourceIn100ns = (c.kind == EditClipKind::Freeze) ? c.sourceIn100ns : MediaSourceTimeAt(c, timeline100ns);
    freeze.sourceOut100ns = freeze.sourceIn100ns;
    freeze.speed = 1.0;
    freeze.duration100ns = duration100ns;
    freeze.label = "冻结帧";
    return InsertClipAt(std::move(next), timeline100ns, freeze);
}

Result<EditTimeline> InsertBlack(
    const EditTimeline& timeline,
    int64_t timeline100ns,
    int64_t duration100ns)
{
    if (duration100ns < kEditMinClipDuration100ns || duration100ns > kEditMaxClipDuration100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "黑场时长无效（1 ms ~ 12 小时）。");
    }
    EditTimeline next = timeline;
    EditClip black{};
    black.id = MakeUniqueId(next, "clip");
    black.kind = EditClipKind::Black;
    black.duration100ns = duration100ns;
    black.label = "黑场";
    return InsertClipAt(std::move(next), timeline100ns, black);
}

// v0.14: full-screen HTML motion chapter transition as a main-track Motion
// clip (declared in html_motion_timeline.h; defined here because it shares
// the private InsertClipAt / MakeUniqueId helpers with InsertBlack).
Result<EditTimeline> InsertHtmlMotionTransition(
    const EditTimeline& timeline,
    HtmlMotionTemplateId tpl,
    int64_t at100ns,
    int64_t duration100ns,
    const HtmlMotionClipData& data)
{
    if (duration100ns < kHtmlMotionClipMinDuration100ns || duration100ns > kEditMaxClipDuration100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "HTML 动效转场时长无效（1 ms ~ 12 小时）。");
    }
    EditTimeline next = timeline;
    HtmlMotionClipData clipData = data;
    // The explicit `tpl` argument is authoritative; `data` carries the
    // parameter overrides / element edits / camera slot settings.
    clipData.templateId = ToString(tpl);
    clipData.edits.erase(
        std::remove_if(clipData.edits.begin(), clipData.edits.end(), [](const MotionElementEdit& e) { return e.IsIdentity(); }),
        clipData.edits.end());
    {
        const HtmlMotionTemplateInfo* info = FindHtmlMotionTemplate(clipData.templateId);
        if (info) {
            const int64_t maxDur = static_cast<int64_t>(std::llround(info->maxDurationSec * 1e7));
            if (duration100ns > maxDur) {
                return Result<EditTimeline>::Failure(
                    ErrorCode::InvalidArgument,
                    "模板「" + info->name + "」的转场时长不能超过 " + std::to_string(static_cast<long long>(info->maxDurationSec)) + " s。");
            }
        }
        const std::vector<ErrorInfo> problems = ValidateHtmlMotionClipData(clipData, "HTML 动效转场");
        if (!problems.empty()) return Result<EditTimeline>::Failure(JoinProblems(problems));
    }
    EditClip clip{};
    clip.id = MakeUniqueId(next, "clip");
    clip.kind = EditClipKind::Motion;
    clip.duration100ns = duration100ns;
    clip.htmlMotion = std::move(clipData);
    clip.label = "HTML 转场 · " + HtmlMotionTemplateDisplayName(clip.htmlMotion.templateId);
    const int64_t total = next.Duration100ns();
    int64_t at = at100ns;
    if (at100ns < 0) {
        // -1 appends at the end; every other negative position is a caller bug.
        if (at100ns != -1) {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "HTML 动效转场位置无效（-1 表示追加到末尾）。");
        }
        at = total;
    }
    return InsertClipAt(std::move(next), at, clip);
}

Result<EditTimeline> InsertClipFromSource(
    const EditTimeline& timeline,
    const std::string& sourceId,
    int64_t atTimeline100ns,
    int64_t sourceIn100ns,
    int64_t sourceOut100ns,
    double speed,
    const std::string& label)
{
    const EditMediaSource* source = timeline.FindSource(sourceId);
    if (!source) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "媒体源不存在：" + sourceId);
    }
    if (!IsSpeedValid(speed)) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "速度无效（允许 1x~100x）：" + std::to_string(speed));
    }
    int64_t out = sourceOut100ns;
    if (out < 0) {
        if (source->duration100ns <= 0) {
            return Result<EditTimeline>::Failure(
                ErrorCode::InvalidArgument, "媒体源时长未知，无法插入到结尾：" + source->displayName);
        }
        out = source->duration100ns;
    }
    if (sourceIn100ns < 0 || out <= sourceIn100ns) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument, "插入的源范围无效（入点必须小于出点且不小于 0）。");
    }
    if (source->duration100ns > 0 && out > source->duration100ns) {
        out = source->duration100ns;
    }
    EditTimeline next = timeline;
    EditClip clip{};
    clip.id = MakeUniqueId(next, "clip");
    clip.kind = EditClipKind::Media;
    clip.sourceId = sourceId;
    clip.sourceIn100ns = sourceIn100ns;
    clip.sourceOut100ns = out;
    clip.speed = speed;
    clip.duration100ns = MediaDuration100ns(sourceIn100ns, out, speed);
    clip.label = label.empty() ? source->displayName : label;
    const int64_t total = next.Duration100ns();
    int64_t at = atTimeline100ns;
    if (at < 0 || at > total) at = total;
    return InsertClipAt(std::move(next), at, clip);
}

Result<EditTimeline> SetClipSpeed(
    const EditTimeline& timeline,
    const std::string& clipId,
    double speed)
{
    const int idx = ClipIndexById(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(ClipNotFoundError(timeline, clipId));
    const EditClip& c = timeline.clips[static_cast<size_t>(idx)];
    if (c.kind != EditClipKind::Media) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "只有媒体片段可以调整速度。");
    }
    if (!IsSpeedValid(speed)) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "速度无效（允许 1x~100x）：" + std::to_string(speed));
    }
    EditTimeline next = timeline;
    EditClip& clip = next.clips[static_cast<size_t>(idx)];
    // Boundary clamp: never read past the probed source duration.
    const EditMediaSource* src = next.FindSource(clip.sourceId);
    if (src && src->duration100ns > 0 && clip.sourceOut100ns > src->duration100ns) {
        clip.sourceOut100ns = src->duration100ns;
    }
    const int64_t oldDur = clip.duration100ns;
    clip.speed = speed;
    const int64_t newDur = MediaDuration100ns(clip.sourceIn100ns, clip.sourceOut100ns, clip.speed);
    if (newDur < kEditMinClipDuration100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "该速度下片段时长不足 1 ms。");
    }
    clip.duration100ns = newDur;
    const int64_t a = clip.timelineStart100ns;
    const int64_t b = a + oldDur;
    // Markers inside the clip follow its content (rescaled); later markers shift.
    RemapMarkers(next.markers, [&](int64_t p) -> std::optional<int64_t> {
        if (p < a) return p;
        if (p < b) return a + RoundTo100ns(static_cast<double>(p - a) * static_cast<double>(newDur) / static_cast<double>(oldDur));
        return p + (newDur - oldDur);
    });
    RemapMotionRescaled(next.motion, a, oldDur, newDur);
    RemapSceneRescaled(next.scene, a, oldDur, newDur);
    RemapAudioTrackRescaled(next.audio, a, oldDur, newDur);
    RemapVisualRescaled(next.visual, a, oldDur, newDur);
    RemapSubtitlesRescaled(next.subtitles, a, oldDur, newDur);
    RemapHtmlMotionRescaled(next.htmlMotion, a, oldDur, newDur);
    Relayout(next.clips);
    return Finish(std::move(next));
}

Result<EditTimeline> SetClipLabel(
    const EditTimeline& timeline,
    const std::string& clipId,
    const std::string& label)
{
    const int idx = ClipIndexById(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(ClipNotFoundError(timeline, clipId));
    EditTimeline next = timeline;
    next.clips[static_cast<size_t>(idx)].label = label;
    return Finish(std::move(next));
}

Result<EditTimeline> AddMarker(
    const EditTimeline& timeline,
    int64_t timeline100ns,
    const std::string& label,
    const std::string& color)
{
    const int64_t total = timeline.Duration100ns();
    if (timeline100ns < 0 || timeline100ns > total) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "标记位置超出时间线范围（0 ~ " + FormatDuration(static_cast<double>(total) / 1e7) + "）。");
    }
    EditTimeline next = timeline;
    EditMarker m{};
    m.id = MakeUniqueId(next, "marker");
    m.timeline100ns = timeline100ns;
    m.label = label;
    m.color = color;
    next.markers.push_back(std::move(m));
    SortMarkers(next.markers);
    return Finish(std::move(next));
}

Result<EditTimeline> RemoveMarker(const EditTimeline& timeline, const std::string& markerId) {
    EditTimeline next = timeline;
    for (auto it = next.markers.begin(); it != next.markers.end(); ++it) {
        if (it->id == markerId) {
            next.markers.erase(it);
            return Finish(std::move(next));
        }
    }
    return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在 ID 为 \"" + markerId + "\" 的标记。");
}

Result<EditTimeline> RemoveUnusedSources(const EditTimeline& timeline) {
    EditTimeline next = timeline;
    std::vector<EditMediaSource> kept;
    kept.reserve(next.sources.size());
    for (auto& s : next.sources) {
        bool used = s.kind == EditSourceKind::Screen;
        for (const auto& c : next.clips) {
            if (c.sourceId == s.id) { used = true; break; }
        }
        if (used) kept.push_back(std::move(s));
    }
    next.sources = std::move(kept);
    return Finish(std::move(next));
}

// ---------------------------------------------------------------------------
// Import / relink
// ---------------------------------------------------------------------------

Result<std::string> CopyMediaIntoPackage(
    const std::string& packageDirUtf8,
    const std::string& mediaPathUtf8,
    const std::atomic<bool>* cancelFlag,
    bool* outCreatedNew,
    bool dryRun)
{
    if (outCreatedNew) *outCreatedNew = false;
    if (packageDirUtf8.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "工程目录为空，无法复制媒体文件。");
    }
    if (mediaPathUtf8.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "媒体文件路径为空。");
    }
    const std::filesystem::path src = PathFromUtf8(mediaPathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(src, ec) || !std::filesystem::is_regular_file(src, ec)) {
        return Result<std::string>::Failure(ErrorCode::IoError, "媒体文件不存在：" + mediaPathUtf8);
    }
    const std::filesystem::path pkg = PathFromUtf8(packageDirUtf8);
    const std::filesystem::path mediaDir = pkg / PathFromUtf8(kMediaSubdir);
    if (IsPathInside(src, pkg)) {
        // Already stored inside the package: reference it as-is (no duplicate copy).
        return Result<std::string>::Success(PackageRelativeUtf8(src, pkg));
    }
    if (dryRun) {
        // Nothing is written: report the collision-free destination a copy would use.
        return Result<std::string>::Success(PackageRelativeUtf8(
            PathFromUtf8(BuildUniqueExportFilePath(mediaPathUtf8, PathToUtf8(mediaDir))), pkg));
    }
    ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(mediaDir));
    if (!dirErr.Ok()) return Result<std::string>::Failure(dirErr);

    const std::string uniquePath = BuildUniqueExportFilePath(mediaPathUtf8, PathToUtf8(mediaDir));
    const std::filesystem::path dst = PathFromUtf8(uniquePath);
    if (AreSameFilePath(mediaPathUtf8, PathToUtf8(dst))) {
        return Result<std::string>::Success(PackageRelativeUtf8(dst, pkg));
    }
    // Collision-free naming guarantees `dst` is free; if something appeared
    // there in the meantime it is never overwritten (nor removed on failure).
    if (std::filesystem::exists(dst, ec)) {
        return Result<std::string>::Failure(ErrorCode::IoError, "目标文件已存在，拒绝覆盖：" + PathToUtf8(dst));
    }

    std::ifstream in(src, std::ios::binary);
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!in.is_open() || !out.is_open()) {
        out.close();
        in.close();
        std::filesystem::remove(dst, ec); // `dst` did not exist before this call
        return Result<std::string>::Failure(ErrorCode::IoError, "无法打开文件进行复制：" + PathToUtf8(dst));
    }
    constexpr size_t kChunk = 4u * 1024u * 1024u;
    std::vector<char> buf(kChunk);
    while (in) {
        if (cancelFlag && cancelFlag->load()) {
            out.close();
            in.close();
            std::filesystem::remove(dst, ec);
            return Result<std::string>::Failure(ErrorCode::Cancelled, "复制媒体文件已取消。");
        }
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got <= 0) break;
        out.write(buf.data(), got);
        if (!out.good()) break;
    }
    out.flush();
    const bool ok = out.good() && in.eof();
    out.close();
    in.close();
    if (!ok) {
        std::filesystem::remove(dst, ec);
        return Result<std::string>::Failure(ErrorCode::IoError, "复制媒体文件失败：" + PathToUtf8(dst));
    }
    if (outCreatedNew) *outCreatedNew = true;
    return Result<std::string>::Success(PackageRelativeUtf8(dst, pkg));
}

namespace {

Result<EditMediaSource> BuildImportedSource(
    const std::string& mediaFileUtf8,
    const std::string& displayName,
    const std::string& packageDirUtf8,
    ImportMediaMode mode,
    const std::atomic<bool>* cancelFlag,
    bool* outCopiedNew)
{
    if (outCopiedNew) *outCopiedNew = false;
    EditMediaSource src{};
    src.kind = EditSourceKind::External;
    src.displayName = displayName.empty() ? PathToUtf8(PathFromUtf8(mediaFileUtf8).stem()) : displayName;
    src.originalPath = AbsolutePathUtf8(mediaFileUtf8);
    if (mode == ImportMediaMode::Copy) {
        bool createdNew = false;
        auto copied = CopyMediaIntoPackage(packageDirUtf8, mediaFileUtf8, cancelFlag, &createdNew);
        if (!copied.Ok()) return Result<EditMediaSource>::Failure(copied.error);
        src.path = copied.value;
        src.external = false;
        if (outCopiedNew) *outCopiedNew = createdNew;
    } else {
        src.path = AbsolutePathUtf8(mediaFileUtf8);
        src.external = true;
    }
    return Result<EditMediaSource>::Success(std::move(src));
}

// Removes a package copy that the caller created in this operation (never a
// media file that already lived inside the package).
void RemoveOwnedPackageCopy(const std::string& pathUtf8) {
    std::error_code rmEc;
    std::filesystem::remove(PathFromUtf8(pathUtf8), rmEc);
}

ErrorInfo ProbeIntoSource(EditMediaSource& src, const std::string& resolvedPathUtf8, const std::atomic<bool>* cancelFlag) {
    MediaProbeInfo probe = ProbeMp4MediaInfo(resolvedPathUtf8, cancelFlag);
    if (!probe.valid) {
        return ErrorInfo::Make(
            probe.error.code == ErrorCode::Cancelled ? ErrorCode::Cancelled : ErrorCode::InvalidArgument,
            "无法解析媒体文件（" + resolvedPathUtf8 + "）：" +
                (probe.error.message.empty() ? std::string("未检测到可解码的视频流") : probe.error.message),
            probe.error.hresult);
    }
    FillSourceFromProbe(src, probe);
    if (src.duration100ns <= 0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "媒体文件时长无效（" + resolvedPathUtf8 + "）。");
    }
    return ErrorInfo::Success();
}

} // namespace

Result<ImportMediaOutcome> ImportMedia(
    const EditTimeline& timeline,
    const ImportMediaRequest& request,
    const std::atomic<bool>* cancelFlag)
{
    if (request.packageDirUtf8.empty()) {
        return Result<ImportMediaOutcome>::Failure(ErrorCode::InvalidArgument, "工程目录为空，无法导入媒体。");
    }
    if (request.mediaPathUtf8.empty()) {
        return Result<ImportMediaOutcome>::Failure(ErrorCode::InvalidArgument, "导入的媒体路径为空。");
    }
    const std::filesystem::path media = PathFromUtf8(request.mediaPathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(media, ec)) {
        return Result<ImportMediaOutcome>::Failure(ErrorCode::IoError, "导入的媒体不存在：" + request.mediaPathUtf8);
    }
    std::string mediaFileUtf8;
    std::string stem;
    std::string ext = PathToUtf8(media.extension());
    for (auto& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    const bool isPackage = std::filesystem::is_directory(media, ec) || ext == ".mortalsc";
    if (isPackage) {
        auto manifestRes = ReadProjectManifest(request.mediaPathUtf8);
        if (!manifestRes.Ok()) {
            return Result<ImportMediaOutcome>::Failure(
                ErrorCode::InvalidArgument,
                "无法读取导入工程的 project.json：" + manifestRes.error.message);
        }
        const ProjectManifest& m = manifestRes.value;
        const ProjectTrack* screen = FindProjectTrack(m, ProjectTrackType::Screen);
        if (!screen || screen->path.empty()) {
            return Result<ImportMediaOutcome>::Failure(ErrorCode::InvalidArgument, "导入的工程没有屏幕视频轨，无法导入。");
        }
        mediaFileUtf8 = PathToUtf8((media / PathFromUtf8(screen->path)).lexically_normal());
        if (!std::filesystem::is_regular_file(PathFromUtf8(mediaFileUtf8), ec)) {
            return Result<ImportMediaOutcome>::Failure(ErrorCode::IoError, "导入的工程缺少屏幕视频轨文件：" + mediaFileUtf8);
        }
        stem = m.name.empty() ? PathToUtf8(media.stem()) : m.name;
    } else {
        if (!std::filesystem::is_regular_file(media, ec)) {
            return Result<ImportMediaOutcome>::Failure(ErrorCode::IoError, "导入的媒体不是文件：" + request.mediaPathUtf8);
        }
        mediaFileUtf8 = AbsolutePathUtf8(request.mediaPathUtf8);
        stem = PathToUtf8(media.stem());
    }

    bool createdNewCopy = false;
    auto srcRes = BuildImportedSource(mediaFileUtf8, request.displayName.empty() ? stem : request.displayName, request.packageDirUtf8, request.mode, cancelFlag, &createdNewCopy);
    if (!srcRes.Ok()) return Result<ImportMediaOutcome>::Failure(srcRes.error);
    EditMediaSource src = std::move(srcRes.value);
    auto resolved = ResolveEditSourcePathUtf8(src, request.packageDirUtf8);
    if (!resolved.Ok()) return Result<ImportMediaOutcome>::Failure(resolved.error);
    ErrorInfo probeErr = ProbeIntoSource(src, resolved.value, cancelFlag);
    if (!probeErr.Ok()) {
        // Only the copy this call made is removed; a file that already lived
        // inside the package (referenced as-is by Copy mode) is never deleted.
        if (createdNewCopy) RemoveOwnedPackageCopy(resolved.value);
        return Result<ImportMediaOutcome>::Failure(probeErr);
    }

    EditTimeline next = timeline;
    src.id = MakeUniqueId(next, "src");
    EditClip clip{};
    clip.id = MakeUniqueId(next, "clip");
    clip.kind = EditClipKind::Media;
    clip.sourceId = src.id;
    clip.sourceIn100ns = 0;
    clip.sourceOut100ns = src.duration100ns;
    clip.speed = 1.0;
    clip.duration100ns = src.duration100ns;
    clip.label = src.displayName;
    next.sources.push_back(src);

    const int64_t total = next.Duration100ns();
    int64_t at = request.atTimeline100ns;
    if (at < 0 || at > total) at = total;
    auto inserted = InsertClipAt(std::move(next), at, clip);
    if (!inserted.Ok()) {
        // Same rule as above: undo only the copy this call made.
        if (createdNewCopy) RemoveOwnedPackageCopy(resolved.value);
        return Result<ImportMediaOutcome>::Failure(inserted.error);
    }
    ImportMediaOutcome outcome{};
    outcome.timeline = std::move(inserted.value);
    // Package-relative ("media/<name>") for copies, absolute for references.
    outcome.storedPathUtf8 = src.path;
    outcome.copied = !src.external;
    outcome.createdNew = createdNewCopy;
    outcome.sourceId = src.id;
    outcome.clipId = clip.id;
    return Result<ImportMediaOutcome>::Success(std::move(outcome));
}

Result<EditTimeline> RelinkSource(
    const EditTimeline& timeline,
    const std::string& sourceId,
    const std::string& newMediaPathUtf8,
    const std::string& packageDirUtf8,
    const std::atomic<bool>* cancelFlag)
{
    const int idx = SourceIndexById(timeline, sourceId);
    if (idx < 0) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在 ID 为 \"" + sourceId + "\" 的媒体来源。");
    }
    if (newMediaPathUtf8.empty()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "重新链接的媒体路径为空。");
    }
    std::error_code ec;
    const std::filesystem::path media = PathFromUtf8(newMediaPathUtf8);
    if (!std::filesystem::exists(media, ec) || !std::filesystem::is_regular_file(media, ec)) {
        return Result<EditTimeline>::Failure(ErrorCode::IoError, "重新链接的媒体文件不存在：" + newMediaPathUtf8);
    }
    EditTimeline next = timeline;
    EditMediaSource& src = next.sources[static_cast<size_t>(idx)];
    const std::string absPath = AbsolutePathUtf8(newMediaPathUtf8);
    bool inside = false;
    if (!packageDirUtf8.empty()) {
        inside = IsPathInside(PathFromUtf8(absPath), PathFromUtf8(packageDirUtf8));
    }
    // `kind` is the source's identity (primary screen vs. imported media) and
    // never changes on relink: only the storage location does. The package
    // WAV audio, overlays and camera PiP follow the primary screen identity,
    // so a screen source that temporarily lives outside the package keeps
    // them and relinking it back restores the in-package state completely.
    if (inside) {
        src.path = PackageRelativeUtf8(PathFromUtf8(absPath), PathFromUtf8(AbsolutePathUtf8(packageDirUtf8)));
        src.external = false;
    } else {
        src.path = absPath;
        src.external = true;
    }
    src.originalPath = absPath;
    auto resolved = ResolveEditSourcePathUtf8(src, packageDirUtf8);
    if (!resolved.Ok()) return Result<EditTimeline>::Failure(resolved.error);
    ErrorInfo probeErr = ProbeIntoSource(src, resolved.value, cancelFlag);
    if (!probeErr.Ok()) return Result<EditTimeline>::Failure(probeErr);
    // Clips that pointed past the new media end are clamped to it. Freeze
    // clips keep their frozen frame time unless it lies beyond the new media
    // (the last frame is frozen instead); sourceOut always mirrors sourceIn.
    for (auto& c : next.clips) {
        if (c.sourceId != src.id) continue;
        if (c.kind == EditClipKind::Media) {
            if (c.sourceIn100ns > src.duration100ns) c.sourceIn100ns = 0;
            if (c.sourceOut100ns > src.duration100ns) c.sourceOut100ns = src.duration100ns;
        } else if (c.kind == EditClipKind::Freeze) {
            if (c.sourceIn100ns > src.duration100ns) c.sourceIn100ns = src.duration100ns;
            c.sourceOut100ns = c.sourceIn100ns;
        }
    }
    return Finish(std::move(next));
}

Result<EditTimeline> ProbeEditSource(
    const EditTimeline& timeline,
    const std::string& sourceId,
    const std::string& packageDirUtf8,
    const std::atomic<bool>* cancelFlag)
{
    const int idx = SourceIndexById(timeline, sourceId);
    if (idx < 0) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在 ID 为 \"" + sourceId + "\" 的媒体来源。");
    }
    EditTimeline next = timeline;
    EditMediaSource& src = next.sources[static_cast<size_t>(idx)];
    auto resolved = ResolveEditSourcePathUtf8(src, packageDirUtf8);
    if (!resolved.Ok()) return Result<EditTimeline>::Failure(resolved.error);
    ErrorInfo probeErr = ProbeIntoSource(src, resolved.value, cancelFlag);
    if (!probeErr.Ok()) return Result<EditTimeline>::Failure(probeErr);
    return Finish(std::move(next));
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------

Result<EditTimeline> ParseEditTimelineJson(const std::string& jsonText) {
    if (jsonText.empty()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "edit_timeline.json is empty or unreadable.");
    }
    JsonValue root;
    std::string parseError;
    if (!ParseJson(jsonText, root, &parseError) || !root.IsObject()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "edit_timeline.json 解析失败：" + parseError);
    }
    int64_t schema = 0;
    if (!root.TryGetInt("schemaVersion", schema)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "edit_timeline.json 缺少或含有无效的 schemaVersion。");
    }
    if (schema > kCurrentEditTimelineSchemaVersion) {
        return Result<EditTimeline>::Failure(
            ErrorCode::SchemaUnsupported,
            "edit_timeline.json schemaVersion " + std::to_string(schema) + " 高于本客户端支持的版本 " +
                std::to_string(kCurrentEditTimelineSchemaVersion) + "，请升级 MortalSC。");
    }
    if (schema < 1) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "edit_timeline.json schemaVersion 无效。");
    }

    EditTimeline t;
    t.schemaVersion = static_cast<int>(schema);

    auto fail = [](std::string msg) { return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, std::move(msg)); };

    if (const JsonValue* sources = root.Find("sources")) {
        if (!sources->IsArray()) return fail("edit_timeline.json 的 sources 必须是数组。");
        for (const auto& sv : sources->arrayVal) {
            if (!sv.IsObject()) return fail("edit_timeline.json 的 sources 元素必须是对象。");
            EditMediaSource s;
            s.id = sv.GetString("id");
            if (!ParseEditSourceKind(sv.GetString("kind", "external"), s.kind)) {
                return fail("edit_timeline.json 的来源类型无效：" + sv.GetString("kind"));
            }
            s.path = sv.GetString("path");
            s.external = sv.GetBool("external", s.kind == EditSourceKind::External);
            s.displayName = sv.GetString("name");
            s.originalPath = sv.GetString("originalPath");
            s.width = static_cast<uint32_t>(std::clamp<int64_t>(sv.GetInt("width"), 0, 65535));
            s.height = static_cast<uint32_t>(std::clamp<int64_t>(sv.GetInt("height"), 0, 65535));
            const double fps = sv.GetNumber("fps", 0.0);
            s.fps = (std::isfinite(fps) && fps > 0.0 && fps <= 1000.0) ? fps : 0.0;
            s.duration100ns = std::max<int64_t>(0, sv.GetInt("duration100ns"));
            s.hasAudio = sv.GetBool("hasAudio", false);
            s.videoCodec = sv.GetString("videoCodec");
            s.audioCodec = sv.GetString("audioCodec");
            t.sources.push_back(std::move(s));
        }
    }

    if (const JsonValue* clips = root.Find("clips")) {
        if (!clips->IsArray()) return fail("edit_timeline.json 的 clips 必须是数组。");
        int64_t cursor = 0;
        for (const auto& cv : clips->arrayVal) {
            if (!cv.IsObject()) return fail("edit_timeline.json 的 clips 元素必须是对象。");
            EditClip c;
            c.id = cv.GetString("id");
            if (!ParseEditClipKind(cv.GetString("kind", "media"), c.kind)) {
                return fail("edit_timeline.json 的片段类型无效：" + cv.GetString("kind"));
            }
            c.sourceId = cv.GetString("source");
            c.sourceIn100ns = std::max<int64_t>(0, cv.GetInt("sourceIn100ns"));
            c.sourceOut100ns = std::max<int64_t>(0, cv.GetInt("sourceOut100ns"));
            const double speed = cv.GetNumber("speed", 1.0);
            c.speed = IsSpeedValid(speed) ? speed : 1.0;
            c.label = cv.GetString("label");
            if (c.kind == EditClipKind::Media) {
                c.duration100ns = MediaDuration100ns(c.sourceIn100ns, c.sourceOut100ns, c.speed);
            } else {
                const int64_t dur = cv.GetInt("duration100ns", 0);
                if (dur < kEditMinClipDuration100ns) {
                    return fail("edit_timeline.json 的片段 " + c.id + " 时长无效。");
                }
                c.duration100ns = dur;
                if (c.kind == EditClipKind::Freeze) c.sourceOut100ns = c.sourceIn100ns;
                c.speed = 1.0;
            }
            c.timelineStart100ns = cursor;
            cursor += c.duration100ns;
            // v0.14 (schema 7): Motion clips carry their template data inline.
            if (c.kind == EditClipKind::Motion) {
                const JsonValue* data = cv.Find("htmlMotion");
                if (!data) {
                    return fail("edit_timeline.json 的片段 " + c.id + "（motion）缺少 htmlMotion 数据。");
                }
                Result<HtmlMotionClipData> parsedData = ParseHtmlMotionClipDataJson(*data, "片段");
                if (!parsedData.Ok()) {
                    return fail("edit_timeline.json 内容无效：" + parsedData.error.message);
                }
                c.htmlMotion = std::move(parsedData.value);
            }
            t.clips.push_back(std::move(c));
        }
    }

    if (const JsonValue* markers = root.Find("markers")) {
        if (!markers->IsArray()) return fail("edit_timeline.json 的 markers 必须是数组。");
        for (const auto& mv : markers->arrayVal) {
            if (!mv.IsObject()) return fail("edit_timeline.json 的 markers 元素必须是对象。");
            EditMarker m;
            m.id = mv.GetString("id");
            m.timeline100ns = std::max<int64_t>(0, mv.GetInt("time100ns"));
            m.label = mv.GetString("label");
            m.color = mv.GetString("color");
            t.markers.push_back(std::move(m));
        }
    }

    // v0.9 (schema 2): optional camera motion track; absent = empty track.
    if (const JsonValue* motion = root.Find("motion")) {
        Result<MotionTrack> parsed = ParseMotionTrackJson(*motion);
        if (!parsed.Ok()) {
            return fail("edit_timeline.json 内容无效：" + parsed.error.message);
        }
        t.motion = std::move(parsed.value);
    }

    // v0.10 (schema 3): optional visual scene track; absent = identity scene.
    if (const JsonValue* scene = root.Find("scene")) {
        Result<SceneTrack> parsed = ParseSceneTrackJson(*scene);
        if (!parsed.Ok()) {
            return fail("edit_timeline.json 内容无效：" + parsed.error.message);
        }
        t.scene = std::move(parsed.value);
    }

    // v0.11 (schema 4): optional audio mix; absent = identity mix.
    if (const JsonValue* audio = root.Find("audio")) {
        Result<AudioTrack> parsed = ParseAudioTrackJson(*audio);
        if (!parsed.Ok()) {
            return fail("edit_timeline.json 内容无效：" + parsed.error.message);
        }
        t.audio = std::move(parsed.value);
    }

    // v0.12 (schema 5): optional visual overlay track; absent = empty track.
    if (const JsonValue* visual = root.Find("visual")) {
        Result<VisualTrack> parsed = ParseVisualTrackJson(*visual);
        if (!parsed.Ok()) {
            return fail("edit_timeline.json 内容无效：" + parsed.error.message);
        }
        t.visual = std::move(parsed.value);
    }

    // v0.13 (schema 6): optional bilingual subtitle track; absent = empty default track.
    if (const JsonValue* subs = root.Find("subtitles")) {
        Result<SubtitleTrack> parsed = ParseSubtitleTrackJson(*subs);
        if (!parsed.Ok()) {
            return fail("edit_timeline.json 内容无效：" + parsed.error.message);
        }
        t.subtitles = std::move(parsed.value);
    }

    // v0.14 (schema 7): optional HTML motion overlay track; absent = empty track.
    if (const JsonValue* htmlMotion = root.Find("htmlMotion")) {
        Result<HtmlMotionTrack> parsed = ParseHtmlMotionTrackJson(*htmlMotion);
        if (!parsed.Ok()) {
            return fail("edit_timeline.json 内容无效：" + parsed.error.message);
        }
        t.htmlMotion = std::move(parsed.value);
    }

    auto normalized = NormalizeEditTimeline(std::move(t));
    if (!normalized.Ok()) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "edit_timeline.json 内容无效：" + normalized.error.message);
    }
    return normalized;
}

std::string SerializeEditTimelineJson(const EditTimeline& timeline, int indent) {
    JsonValue root = JsonValue::MakeObject();
    root["schemaVersion"] = JsonValue::MakeNumber(static_cast<double>(kCurrentEditTimelineSchemaVersion));
    JsonValue sources = JsonValue::MakeArray();
    for (const auto& s : timeline.sources) {
        JsonValue sv = JsonValue::MakeObject();
        sv["id"] = JsonValue::MakeString(s.id);
        sv["kind"] = JsonValue::MakeString(ToString(s.kind));
        sv["path"] = JsonValue::MakeString(s.path);
        sv["external"] = JsonValue::MakeBool(s.external);
        sv["name"] = JsonValue::MakeString(s.displayName);
        if (!s.originalPath.empty()) sv["originalPath"] = JsonValue::MakeString(s.originalPath);
        sv["width"] = JsonValue::MakeNumber(static_cast<double>(s.width));
        sv["height"] = JsonValue::MakeNumber(static_cast<double>(s.height));
        sv["fps"] = JsonValue::MakeNumber(s.fps);
        sv["duration100ns"] = JsonValue::MakeNumber(static_cast<double>(s.duration100ns));
        sv["hasAudio"] = JsonValue::MakeBool(s.hasAudio);
        sv["videoCodec"] = JsonValue::MakeString(s.videoCodec);
        sv["audioCodec"] = JsonValue::MakeString(s.audioCodec);
        sources.Push(std::move(sv));
    }
    root["sources"] = std::move(sources);

    JsonValue clips = JsonValue::MakeArray();
    for (const auto& c : timeline.clips) {
        JsonValue cv = JsonValue::MakeObject();
        cv["id"] = JsonValue::MakeString(c.id);
        cv["kind"] = JsonValue::MakeString(ToString(c.kind));
        if (c.kind == EditClipKind::Media || c.kind == EditClipKind::Freeze) {
            cv["source"] = JsonValue::MakeString(c.sourceId);
        }
        if (c.kind == EditClipKind::Media) {
            cv["sourceIn100ns"] = JsonValue::MakeNumber(static_cast<double>(c.sourceIn100ns));
            cv["sourceOut100ns"] = JsonValue::MakeNumber(static_cast<double>(c.sourceOut100ns));
            cv["speed"] = JsonValue::MakeNumber(c.speed);
        } else if (c.kind == EditClipKind::Freeze) {
            // Held frame position + hold length (sourceOut == sourceIn is implied)
            cv["sourceIn100ns"] = JsonValue::MakeNumber(static_cast<double>(c.sourceIn100ns));
            cv["duration100ns"] = JsonValue::MakeNumber(static_cast<double>(c.duration100ns));
        } else {
            cv["duration100ns"] = JsonValue::MakeNumber(static_cast<double>(c.duration100ns));
        }
        if (c.kind == EditClipKind::Motion) {
            cv["htmlMotion"] = HtmlMotionClipDataToJson(c.htmlMotion);
        }
        if (!c.label.empty()) cv["label"] = JsonValue::MakeString(c.label);
        clips.Push(std::move(cv));
    }
    root["clips"] = std::move(clips);

    JsonValue markers = JsonValue::MakeArray();
    for (const auto& m : timeline.markers) {
        JsonValue mv = JsonValue::MakeObject();
        mv["id"] = JsonValue::MakeString(m.id);
        mv["time100ns"] = JsonValue::MakeNumber(static_cast<double>(m.timeline100ns));
        if (!m.label.empty()) mv["label"] = JsonValue::MakeString(m.label);
        if (!m.color.empty()) mv["color"] = JsonValue::MakeString(m.color);
        markers.Push(std::move(mv));
    }
    root["markers"] = std::move(markers);
    // Omitted for an empty / identity track so motion-free projects keep the
    // compact v0.8 layout.
    if (!IsMotionIdentity(timeline.motion)) {
        root["motion"] = MotionTrackToJson(timeline.motion);
    }
    if (!IsSceneIdentity(timeline.scene)) {
        root["scene"] = SceneTrackToJson(timeline.scene);
    }
    if (!IsAudioIdentity(timeline.audio)) {
        root["audio"] = AudioTrackToJson(timeline.audio);
    }
    // v0.12: omitted while the visual track is empty (camera-on-top default).
    if (!IsVisualIdentity(timeline.visual)) {
        root["visual"] = VisualTrackToJson(timeline.visual);
    }
    // v0.13: omitted while the subtitle track is empty/default.
    if (!IsSubtitleTrackIdentity(timeline.subtitles)) {
        root["subtitles"] = SubtitleTrackToJson(timeline.subtitles);
    }

    // v0.14: omitted while there are no HTML motion overlays (main-track
    // transitions live inside their clips).
    if (!IsHtmlMotionTrackEmpty(timeline.htmlMotion)) {
        root["htmlMotion"] = HtmlMotionTrackToJson(timeline.htmlMotion);
    }
    return SerializeJson(root, indent);
}

std::string EditTimelinePathUtf8(const std::string& packageDirUtf8) {
    return PathToUtf8(PathFromUtf8(packageDirUtf8) / PathFromUtf8(kEditTimelineFileName));
}

bool HasEditTimelineFile(const std::string& packageDirUtf8) {
    std::error_code ec;
    return std::filesystem::is_regular_file(PathFromUtf8(EditTimelinePathUtf8(packageDirUtf8)), ec);
}

Result<EditTimeline> LoadEditTimeline(const std::string& packageDirUtf8) {
    if (packageDirUtf8.empty()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "工程目录为空。");
    }
    std::error_code ec;
    const std::filesystem::path dir = PathFromUtf8(packageDirUtf8);
    if (!std::filesystem::is_directory(dir, ec)) {
        return Result<EditTimeline>::Failure(ErrorCode::IoError, "工程目录不存在：" + packageDirUtf8);
    }
    if (HasEditTimelineFile(packageDirUtf8)) {
        auto text = ReadLocalTextFileUtf8(EditTimelinePathUtf8(packageDirUtf8));
        if (!text.Ok()) {
            return Result<EditTimeline>::Failure(
                ErrorCode::IoError,
                "读取 edit_timeline.json 失败：" + text.error.message);
        }
        return ParseEditTimelineJson(text.value);
    }
    auto manifest = ReadProjectManifest(packageDirUtf8);
    if (!manifest.Ok()) {
        return Result<EditTimeline>::Failure(manifest.error);
    }
    EditTimeline legacy = BuildLegacyTimelineFromManifest(manifest.value, packageDirUtf8);
    auto normalized = NormalizeEditTimeline(std::move(legacy));
    if (!normalized.Ok()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "工程缺少可用的屏幕视频轨：" + normalized.error.message);
    }
    normalized.value.derivedFromLegacyProject = true;
    return normalized;
}

namespace {

// Strict read of an existing edit_timeline.json. Unlike ReadLocalTextFileUtf8
// (which yields an empty string for a file it cannot open), a file that exists
// but cannot be read back is an IoError, so SaveEditTimeline never overwrites
// data it was unable to inspect.
Result<std::string> ReadExistingTimelineText(const std::string& pathUtf8) {
    std::ifstream ifs(PathFromUtf8(pathUtf8), std::ios::binary);
    if (!ifs.is_open()) {
        return Result<std::string>::Failure(ErrorCode::IoError, "无法打开现有文件：" + pathUtf8);
    }
    std::ostringstream buffer;
    buffer << ifs.rdbuf();
    if (ifs.bad()) {
        return Result<std::string>::Failure(ErrorCode::IoError, "读取现有文件失败：" + pathUtf8);
    }
    return Result<std::string>::Success(buffer.str());
}

} // namespace

ErrorInfo SaveEditTimeline(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    bool allowOverwrite)
{
    if (packageDirUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "工程目录为空。");
    }
    if (timeline.schemaVersion > kCurrentEditTimelineSchemaVersion) {
        return ErrorInfo::Make(ErrorCode::SchemaUnsupported, "拒绝写入高于本客户端支持版本的 edit_timeline.json。");
    }
    if (timeline.schemaVersion != kCurrentEditTimelineSchemaVersion) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            "edit_timeline.json schemaVersion 必须为 " + std::to_string(kCurrentEditTimelineSchemaVersion) + "。");
    }
    const std::vector<ErrorInfo> problems = ValidateEditTimeline(timeline);
    if (!problems.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线无效，拒绝保存：" + JoinProblems(problems).message);
    }
    const std::filesystem::path dir = PathFromUtf8(packageDirUtf8);
    const std::string target = EditTimelinePathUtf8(packageDirUtf8);
    std::error_code ec;
    if (std::filesystem::exists(PathFromUtf8(target), ec)) {
        if (!allowOverwrite) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "edit_timeline.json 已存在。");
        }
        // The existing file is inspected before it is replaced: an unreadable
        // (locked / I/O error) or invalid edit_timeline.json is never overwritten,
        // so the previous edit history cannot be lost to a blind write.
        auto existing = ReadExistingTimelineText(target);
        if (!existing.Ok()) {
            return ErrorInfo::Make(ErrorCode::IoError, "无法读取现有 edit_timeline.json，拒绝覆盖：" + existing.error.message);
        }
        auto parsed = ParseEditTimelineJson(existing.value);
        if (!parsed.Ok()) {
            if (parsed.error.code == ErrorCode::SchemaUnsupported) {
                return parsed.error;
            }
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "现有 edit_timeline.json 无效，拒绝覆盖：" + parsed.error.message);
        }
    }
    ErrorInfo dirErr = EnsureDirectoryExists(packageDirUtf8);
    if (!dirErr.Ok()) return dirErr;
    const std::filesystem::path tmpPath = dir / PathFromUtf8(std::string(kEditTimelineFileName) + ".tmp");
    ErrorInfo writeErr = WriteLocalTextFileUtf8(PathToUtf8(tmpPath), SerializeEditTimelineJson(timeline));
    if (!writeErr.Ok()) {
        std::filesystem::remove(tmpPath, ec);
        return writeErr;
    }
    ErrorInfo repErr = ReplaceFileAtomically(PathToUtf8(tmpPath), target);
    if (!repErr.Ok()) {
        std::filesystem::remove(tmpPath, ec);
        return repErr;
    }
    return ErrorInfo::Success();
}

EditTimeline BuildLegacyTimelineFromManifest(
    const ProjectManifest& manifest,
    const std::string& packageDirUtf8)
{
    EditTimeline t;
    t.derivedFromLegacyProject = true;
    const ProjectTrack* screen = FindProjectTrack(manifest, ProjectTrackType::Screen);
    EditMediaSource src{};
    src.id = "src-1";
    src.kind = EditSourceKind::Screen;
    src.path = (screen && !screen->path.empty()) ? screen->path : std::string("tracks/screen.mp4");
    src.external = false;
    src.displayName = "屏幕录制";
    src.width = (screen && screen->width > 0) ? screen->width : manifest.width;
    src.height = (screen && screen->height > 0) ? screen->height : manifest.height;
    src.fps = (screen && screen->fps > 0.0) ? screen->fps : static_cast<double>(manifest.fps);
    src.videoCodec = (screen && !screen->codec.empty()) ? screen->codec : manifest.videoCodec;
    src.duration100ns = RoundTo100ns(manifest.durationSec * 1e7);
    if (src.duration100ns <= 0 && !packageDirUtf8.empty()) {
        auto resolved = ResolveEditSourcePathUtf8(src, packageDirUtf8);
        if (resolved.Ok()) {
            MediaProbeInfo probe = ProbeMp4MediaInfo(resolved.value, nullptr);
            if (probe.valid) FillSourceFromProbe(src, probe);
        }
    }
    if (src.duration100ns <= 0) src.duration100ns = kEditTimeUnitsPerSecond; // placeholder; Normalize/Validate will surface it
    t.sources.push_back(src);

    EditClip clip{};
    clip.id = "clip-1";
    clip.kind = EditClipKind::Media;
    clip.sourceId = src.id;
    clip.sourceIn100ns = 0;
    clip.sourceOut100ns = src.duration100ns;
    clip.speed = 1.0;
    clip.duration100ns = src.duration100ns;
    clip.timelineStart100ns = 0;
    clip.label = "屏幕录制";
    t.clips.push_back(clip);

    int64_t n = 1;
    for (const auto& m : manifest.markers) {
        EditMarker em{};
        em.id = "marker-" + std::to_string(n++);
        em.timeline100ns = std::max<int64_t>(0, m.timeMs) * 10'000LL;
        em.label = m.label;
        t.markers.push_back(std::move(em));
    }
    SortMarkers(t.markers);
    return t;
}

std::string FormatEditTimelineSummary(const EditTimeline& timeline) {
    std::ostringstream oss;
    oss << "片段 " << timeline.clips.size() << " 个，来源 " << timeline.sources.size()
        << " 个，标记 " << timeline.markers.size() << " 个，总时长 "
        << FormatDuration(static_cast<double>(timeline.Duration100ns()) / 1e7)
        << (timeline.derivedFromLegacyProject ? "（由 v0.6/v0.7 工程推导的单片段时间线）" : "");
    if (!IsMotionIdentity(timeline.motion)) {
        oss << "，" << FormatMotionSummary(timeline.motion);
    }
    if (!IsSubtitleTrackIdentity(timeline.subtitles)) {
        oss << "，" << FormatSubtitleSummary(timeline.subtitles);
    }

    if (!IsHtmlMotionIdentity(timeline)) {
        oss << "，" << FormatHtmlMotionSummary(timeline);
    }
    return oss.str();
}

std::string FormatEditClipLine(const EditTimeline& timeline, const EditClip& clip, int index) {
    std::ostringstream oss;
    oss << "  #" << index << " [" << ToString(clip.kind) << "] " << clip.id;
    if (!clip.label.empty()) oss << " '" << clip.label << "'";
    oss << " " << FormatDuration(static_cast<double>(clip.timelineStart100ns) / 1e7)
        << " ~ " << FormatDuration(static_cast<double>(clip.TimelineEnd100ns()) / 1e7)
        << " (" << FormatDuration(static_cast<double>(clip.duration100ns) / 1e7) << ")";
    if (clip.kind == EditClipKind::Motion) {
        oss << " 模板 " << HtmlMotionTemplateDisplayName(clip.htmlMotion.templateId)
            << "（" << clip.htmlMotion.templateId << "）"
            << " 参数覆盖 " << clip.htmlMotion.params.size()
            << " 元素编辑 " << clip.htmlMotion.edits.size()
            << (clip.htmlMotion.showCameraSlot ? " 摄像头画面位 开" : "")
            << (clip.htmlMotion.audioMuted ? " 静音" : "");
    } else if (clip.kind != EditClipKind::Black) {
        oss << " 来源 " << clip.sourceId;
        const EditMediaSource* src = timeline.FindSource(clip.sourceId);
        if (src) oss << " (" << (src->displayName.empty() ? src->path : src->displayName) << ")";
        oss << " 源 " << FormatDuration(static_cast<double>(clip.sourceIn100ns) / 1e7);
        if (clip.kind == EditClipKind::Media) {
            oss << " ~ " << FormatDuration(static_cast<double>(clip.sourceOut100ns) / 1e7)
                << " 速度 " << clip.speed << "x";
        } else {
            oss << "（定格）";
        }
    }
    return oss.str();
}

} // namespace mortalsc
