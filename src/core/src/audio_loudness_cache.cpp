#include "mortalsc/audio_loudness_cache.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/audio_mix.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/json_lite.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>

namespace mortalsc {

namespace {

constexpr const char* kLoudnessCacheVersion = "1";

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
        // Canonical decimal form so -0.0 / 0.0 and equal values hash alike.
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
    if (!std::filesystem::is_regular_file(p, ec)) {
        fnv.Text("missing|");
        return;
    }
    const uintmax_t size = std::filesystem::file_size(p, ec);
    const auto mtime = std::filesystem::last_write_time(p, ec);
    const int64_t ticks = ec ? 0 : mtime.time_since_epoch().count();
    fnv.Text("file|");
    fnv.Text(PathToUtf8(p.filename()));
    fnv.U64(static_cast<uint64_t>(size));
    fnv.I64(ticks);
}

void HashBus(Fnv1a64& fnv, const AudioBusSettings& s) {
    fnv.Num(s.gainDb);
    fnv.Bool(s.muted);
    fnv.U64(static_cast<uint64_t>(static_cast<int>(s.denoise)));
}

} // namespace

std::string GetLoudnessCacheDirUtf8() {
    std::error_code ec;
    const std::filesystem::path dir = PathFromUtf8(GetMediaCacheDirUtf8()) / "loudness";
    std::filesystem::create_directories(dir, ec);
    return PathToUtf8(dir);
}

std::vector<std::string> CollectTimelineAudioFingerprintFiles(
    const EditTimeline& timeline,
    const ProjectManifest& manifest,
    const std::string& packageDirUtf8) {
    std::vector<std::string> files;
    std::set<std::string> seen;
    const std::filesystem::path packageDir = PathFromUtf8(packageDirUtf8);
    auto add = [&](const std::string& utf8) {
        if (seen.insert(utf8).second) files.push_back(utf8);
    };
    for (const ProjectTrack& t : manifest.tracks) {
        if (!t.enabled || t.path.empty()) continue;
        if (t.type == ProjectTrackType::SystemAudio || t.type == ProjectTrackType::Microphone ||
            t.type == ProjectTrackType::KeyEvents || t.type == ProjectTrackType::MouseEvents) {
            add(PathToUtf8(packageDir / PathFromUtf8(t.path)));
        }
    }
    // Legacy layouts without event tracks in the manifest.
    add(PathToUtf8(packageDir / PathFromUtf8("events/keys.jsonl")));
    add(PathToUtf8(packageDir / PathFromUtf8("events/mouse.jsonl")));
    // Package audio tracks of a legacy project (no manifest entry) are also
    // covered by hashing the whole project.json content below.
    for (const AudioFileSource& src : timeline.audio.sources) {
        auto p = ResolveAudioSourcePathUtf8(src, packageDirUtf8);
        if (p.Ok()) add(p.value);
    }
    // External media audio: the package bus source decodes it straight from
    // the referenced file, so the file's stats belong to the fingerprint.
    for (const EditMediaSource& src : timeline.sources) {
        if (!src.external) continue;
        auto p = ResolveEditSourcePathUtf8(src, packageDirUtf8);
        if (p.Ok()) add(p.value);
    }
    add(PathToUtf8(packageDir / PathFromUtf8(kProjectManifestFileName)));
    return files;
}

std::string BuildTimelineLoudnessCacheKey(
    const EditTimeline& timeline,
    const std::string& packageDirUtf8,
    const std::vector<std::string>& extraFilesUtf8) {
    Fnv1a64 fnv;
    fnv.Text("mortalsc-loudness|");
    fnv.Text(kLoudnessCacheVersion);
    fnv.Text("|");
    fnv.I64(timeline.Duration100ns());
    const AudioTrack& a = timeline.audio;
    HashBus(fnv, a.system);
    HashBus(fnv, a.microphone);
    fnv.Bool(a.ducking.enabled);
    fnv.Num(a.ducking.attackMs);
    fnv.Num(a.ducking.releaseMs);
    fnv.Num(a.ducking.depthDb);
    fnv.Num(a.ducking.thresholdDb);
    fnv.Bool(a.loudness.enabled);
    fnv.Num(a.loudness.targetLufs);
    fnv.Bool(a.limiter.enabled);
    fnv.Num(a.limiter.ceilingDb);
    const SoundSynthSettings& s = a.synth;
    fnv.Bool(s.enabled);
    fnv.Bool(s.typingEnabled);
    fnv.Bool(s.clickEnabled);
    fnv.Bool(s.whooshEnabled);
    fnv.U64(static_cast<uint64_t>(static_cast<int>(s.typingSound)));
    fnv.U64(static_cast<uint64_t>(static_cast<int>(s.clickSound)));
    fnv.U64(static_cast<uint64_t>(static_cast<int>(s.whooshSound)));
    fnv.Num(s.typingGainDb);
    fnv.Num(s.clickGainDb);
    fnv.Num(s.whooshGainDb);
    fnv.Num(s.pitch);
    fnv.Num(s.typingMinGapMs);
    // Timeline layout (output clock mapping of the package tracks).
    fnv.U64(static_cast<uint64_t>(timeline.clips.size()));
    for (const EditClip& c : timeline.clips) {
        fnv.Text(c.sourceId);
        fnv.U64(static_cast<uint64_t>(static_cast<int>(c.kind)));
        fnv.I64(c.timelineStart100ns);
        fnv.I64(c.duration100ns);
        fnv.I64(c.sourceIn100ns);
        fnv.I64(c.sourceOut100ns);
        fnv.Num(c.speed);
    }
    // Audio sources and clips.
    fnv.U64(static_cast<uint64_t>(a.sources.size()));
    for (const AudioFileSource& src : a.sources) {
        fnv.Text(src.id);
        fnv.Text(src.path);
        fnv.Bool(src.external);
        auto p = ResolveAudioSourcePathUtf8(src, packageDirUtf8);
        if (p.Ok()) HashFileStats(fnv, p.value);
    }
    fnv.U64(static_cast<uint64_t>(a.clips.size()));
    for (const AudioClip& c : a.clips) {
        fnv.Text(c.id);
        fnv.Text(c.sourceId);
        fnv.U64(static_cast<uint64_t>(static_cast<int>(c.kind)));
        fnv.I64(c.start100ns);
        fnv.I64(c.sourceIn100ns);
        fnv.I64(c.sourceOut100ns);
        fnv.Num(c.speed);
        fnv.I64(c.duration100ns);
        fnv.Num(c.gainDb);
        fnv.I64(c.fadeIn100ns);
        fnv.I64(c.fadeOut100ns);
        fnv.Bool(c.muted);
    }
    // Motion zooms: every zoom interval triggers a procedural whoosh.
    fnv.U64(static_cast<uint64_t>(timeline.motion.zooms.size()));
    for (const ZoomClip& z : timeline.motion.zooms) {
        fnv.I64(z.start100ns);
        fnv.I64(z.duration100ns);
    }
    // Media sources: external media audio is part of the mix through the
    // package bus source, so a relink or an in-place change of the file must
    // invalidate the entry (same identity + file-stats treatment as the
    // audio sources above).
    fnv.U64(static_cast<uint64_t>(timeline.sources.size()));
    for (const EditMediaSource& src : timeline.sources) {
        fnv.Text(src.id);
        fnv.Text(src.path);
        fnv.Bool(src.external);
        fnv.I64(src.duration100ns);
        auto p = ResolveEditSourcePathUtf8(src, packageDirUtf8);
        if (p.Ok()) HashFileStats(fnv, p.value);
    }
    // v0.12 B-Roll overlays feed the system bus: their per-layer timing,
    // speed, volume and fades are part of the mix (the source files are
    // covered by the media sources above).
    fnv.U64(static_cast<uint64_t>(timeline.visual.overlays.size()));
    for (const OverlayVideoClip& ov : timeline.visual.overlays) {
        fnv.Text(ov.id);
        fnv.Text(ov.sourceId);
        fnv.I64(ov.start100ns);
        fnv.I64(ov.duration100ns);
        fnv.I64(ov.sourceIn100ns);
        fnv.Num(ov.speed);
        fnv.Num(ov.volume);
        fnv.I64(ov.fadeIn100ns);
        fnv.I64(ov.fadeOut100ns);
    }
    // v0.14 HTML motion clips carry a procedural sound design (template
    // beats + per-clip gain / mute), independent of the synth switch: main-track
    // Motion clips (timing already hashed with the clip layout above) and
    // overlay cards (timing hashed here). The params are hashed whole: the
    // line-driven templates derive their beat count from them.
    {
        auto hashHtmlMotionAudio = [&fnv](const HtmlMotionClipData& d) {
            fnv.Text(d.templateId);
            fnv.Bool(d.audioMuted);
            fnv.Num(d.audioGain);
            fnv.U64(static_cast<uint64_t>(d.params.size()));
            for (const auto& kv : d.params) {
                fnv.Text(kv.first);
                fnv.Text(kv.second);
            }
        };
        size_t motionClips = 0;
        for (const EditClip& c : timeline.clips) {
            if (c.kind == EditClipKind::Motion) ++motionClips;
        }
        fnv.U64(static_cast<uint64_t>(motionClips));
        for (const EditClip& c : timeline.clips) {
            if (c.kind != EditClipKind::Motion) continue;
            fnv.Text(c.id);
            hashHtmlMotionAudio(c.htmlMotion);
        }
        fnv.U64(static_cast<uint64_t>(timeline.htmlMotion.overlays.size()));
        for (const HtmlMotionClip& o : timeline.htmlMotion.overlays) {
            fnv.Text(o.id);
            fnv.I64(o.start100ns);
            fnv.I64(o.duration100ns);
            hashHtmlMotionAudio(o.data);
        }
    }
    for (const std::string& f : extraFilesUtf8) HashFileStats(fnv, f);
    return fnv.Hex();
}

std::string LoudnessCacheFilePathFor(const std::string& keyUtf8) {
    std::string safe;
    for (char ch : keyUtf8) {
        if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) {
            safe.push_back(ch);
        }
    }
    if (safe.empty()) safe = "invalid";
    return GetLoudnessCacheDirUtf8() + "/" + safe + ".json";
}

bool TryReadLoudnessCache(const std::string& keyUtf8, double targetLufs, LoudnessCacheEntry& out) {
    out = LoudnessCacheEntry{};
    auto text = ReadLocalTextFileUtf8(LoudnessCacheFilePathFor(keyUtf8));
    if (!text.Ok()) return false;
    JsonValue root;
    std::string err;
    if (!ParseJson(text.value, root, &err) || !root.IsObject()) return false;
    if (root.GetString("schema") != kLoudnessCacheVersion) return false;
    if (!root.Find("gainDb") || !root.Find("integratedLufs") || !root.Find("targetLufs")) return false;
    const double cachedTarget = root.GetNumber("targetLufs", 1e9);
    if (std::abs(cachedTarget - targetLufs) > 1e-9) return false;
    out.integratedLufs = root.GetNumber("integratedLufs", -70.0);
    out.momentaryMaxLufs = root.GetNumber("momentaryMaxLufs", -70.0);
    out.shortTermMaxLufs = root.GetNumber("shortTermMaxLufs", -70.0);
    out.samplePeakDbfs = root.GetNumber("samplePeakDbfs", -120.0);
    out.gainDb = root.GetNumber("gainDb", 0.0);
    out.targetLufs = cachedTarget;
    out.gated = root.GetBool("gated", false);
    out.analyzedFrames = root.GetInt("analyzedFrames", 0);
    out.createdAtUnixSec = root.GetInt("createdAtUnixSec", 0);
    if (!std::isfinite(out.gainDb) || !std::isfinite(out.integratedLufs)) return false;
    out.valid = true;
    return true;
}

ErrorInfo WriteLoudnessCache(const std::string& keyUtf8, const LoudnessCacheEntry& entry) {
    JsonValue root = JsonValue::MakeObject();
    root["schema"] = JsonValue::MakeString(kLoudnessCacheVersion);
    root["integratedLufs"] = JsonValue::MakeNumber(entry.integratedLufs);
    root["momentaryMaxLufs"] = JsonValue::MakeNumber(entry.momentaryMaxLufs);
    root["shortTermMaxLufs"] = JsonValue::MakeNumber(entry.shortTermMaxLufs);
    root["samplePeakDbfs"] = JsonValue::MakeNumber(entry.samplePeakDbfs);
    root["gainDb"] = JsonValue::MakeNumber(entry.gainDb);
    root["targetLufs"] = JsonValue::MakeNumber(entry.targetLufs);
    root["gated"] = JsonValue::MakeBool(entry.gated);
    root["analyzedFrames"] = JsonValue::MakeNumber(static_cast<double>(entry.analyzedFrames));
    int64_t now = entry.createdAtUnixSec;
    if (now <= 0) {
        now = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
    root["createdAtUnixSec"] = JsonValue::MakeNumber(static_cast<double>(now));
    return WriteLocalTextFileUtf8(LoudnessCacheFilePathFor(keyUtf8), SerializeJson(root, 0));
}

} // namespace mortalsc
