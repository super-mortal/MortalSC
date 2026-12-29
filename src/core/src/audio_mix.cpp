#include "mortalsc/audio_mix.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/edit_timeline.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mortalsc {

namespace {

constexpr const char* kDenoiseNames[] = {"off", "light", "standard", "strong"};
constexpr const char* kBusRoleNames[] = {"system", "microphone"};
constexpr const char* kClipKindNames[] = {"music", "sfx", "voiceover"};

int64_t RoundTo100ns(double v) noexcept {
    if (!std::isfinite(v)) return 0;
    return static_cast<int64_t>(std::llround(v));
}

bool InRange(double v, double lo, double hi) noexcept {
    return std::isfinite(v) && v >= lo && v <= hi;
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

std::string AbsolutePathUtf8(const std::string& pathUtf8) {
    std::error_code ec;
    std::filesystem::path p = PathFromUtf8(pathUtf8);
    if (!p.is_absolute()) {
        p = std::filesystem::absolute(p, ec);
    }
    if (ec) return PathToUtf8(PathFromUtf8(pathUtf8).lexically_normal());
    return PathToUtf8(std::filesystem::weakly_canonical(p, ec).lexically_normal());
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

// ---------------------------------------------------------------------------
// Clip geometry
// ---------------------------------------------------------------------------

// Keeps fadeIn/fadeOut inside the (possibly shrunk) clip duration.
void ClampAudioFades(AudioClip& c) {
    c.fadeIn100ns = std::clamp<int64_t>(c.fadeIn100ns, 0, std::max<int64_t>(0, c.duration100ns));
    c.fadeOut100ns = std::clamp<int64_t>(c.fadeOut100ns, 0, std::max<int64_t>(0, c.duration100ns));
    if (c.duration100ns <= 0) {
        c.fadeIn100ns = 0;
        c.fadeOut100ns = 0;
        return;
    }
    const int64_t sum = c.fadeIn100ns + c.fadeOut100ns;
    if (sum > c.duration100ns) {
        c.fadeIn100ns = RoundTo100ns(static_cast<double>(c.fadeIn100ns) * static_cast<double>(c.duration100ns) /
                                     static_cast<double>(sum));
        c.fadeOut100ns = std::max<int64_t>(0, c.duration100ns - c.fadeIn100ns);
    }
}

// Sets sourceOut to the largest value whose derived duration does not exceed
// `want100ns` (so the clip ends at most where it should).
void FitAudioClipTail(AudioClip& c, int64_t want100ns) {
    if (!IsAudioClipSpeedValid(c.speed)) c.speed = 1.0;
    if (want100ns <= 0) {
        c.sourceOut100ns = c.sourceIn100ns;
        c.duration100ns = 0;
        return;
    }
    c.sourceOut100ns = c.sourceIn100ns + std::max<int64_t>(1, RoundTo100ns(static_cast<double>(want100ns) * c.speed));
    int guard = 0;
    while (c.sourceOut100ns > c.sourceIn100ns + 1 && AudioClipDuration100ns(c) > want100ns && guard++ < 32) {
        --c.sourceOut100ns;
    }
    guard = 0;
    while (AudioClipDuration100ns(c) < want100ns && guard++ < 32) {
        ++c.sourceOut100ns;
    }
    if (c.sourceOut100ns > c.sourceIn100ns + 1 && AudioClipDuration100ns(c) > want100ns) {
        --c.sourceOut100ns;
    }
    c.duration100ns = AudioClipDuration100ns(c);
}

// Moves the in-point to the content played at cutTime (output clock) and
// starts the clip there; the fade-in region is gone with the removed head.
void AdvanceAudioClipHead(AudioClip& c, int64_t cutTime100ns) {
    const int64_t delta = cutTime100ns - c.start100ns;
    if (delta > 0) {
        c.sourceIn100ns += RoundTo100ns(static_cast<double>(delta) * c.speed);
    }
    c.start100ns = cutTime100ns;
    c.fadeIn100ns = 0;
    c.duration100ns = AudioClipDuration100ns(c);
}

int64_t SourceDurationOf(const AudioTrack& a, const AudioClip& c) {
    const AudioFileSource* s = a.FindSource(c.sourceId);
    return s ? s->duration100ns : 0;
}

// Resizes the clip to end at newEnd100ns keeping its speed (content is added
// to / removed from the tail), limited by the probed source duration.
void ResizeAudioClipTailTo(AudioClip& c, int64_t newEnd100ns, int64_t srcDur100ns) {
    const int64_t want = newEnd100ns - c.start100ns;
    FitAudioClipTail(c, want);
    if (srcDur100ns > 0 && c.sourceOut100ns > srcDur100ns) {
        c.sourceOut100ns = std::max(c.sourceIn100ns + 1, srcDur100ns);
        c.duration100ns = AudioClipDuration100ns(c);
    }
}

// Drops clips whose duration fell below the minimum and clamps fades.
void PruneAudioRemnants(std::vector<AudioClip>& clips) {
    std::vector<AudioClip> kept;
    kept.reserve(clips.size());
    for (auto& c : clips) {
        if (c.duration100ns < kAudioMinClipDuration100ns) continue;
        ClampAudioFades(c);
        kept.push_back(std::move(c));
    }
    clips = std::move(kept);
}

bool LaneOccupied(const AudioTrack& a, int lane, int64_t start, int64_t end, const AudioClip* ignore) {
    for (const auto& c : a.clips) {
        if (&c == ignore || c.lane != lane) continue;
        if (c.start100ns < end && c.End100ns() > start) return true;
    }
    return false;
}

// Smallest free "<prefix>-<n>" id (n >= 1) not used by any clip / source /
// marker / motion clip / scene clip / audio clip or source of the timeline.
std::string MakeUniqueTimelineId(const EditTimeline& t, const char* prefix) {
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
    for (const auto& c3 : t.motion.clips3d) note(c3.id);
    for (const auto& cm : t.scene.cameraMotions) note(cm.id);
    for (const auto& c : t.audio.clips) note(c.id);
    for (const auto& s : t.audio.sources) note(s.id);
    for (size_t n = 1;; ++n) {
        if (n >= used.size() || !used[n]) {
            return std::string(prefix) + "-" + std::to_string(n);
        }
    }
}

// Strict JSON readers: a present key must have the expected type.
ErrorInfo ReadBool(const JsonValue& obj, const char* key, bool& dst) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsBool()) return ErrorInfo::Make(ErrorCode::InvalidArgument, std::string("audio 字段 '") + key + "' 必须为布尔值。");
    dst = v->boolVal;
    return ErrorInfo::Success();
}

ErrorInfo ReadNumber(const JsonValue& obj, const char* key, double& dst) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsNumber() || !std::isfinite(v->numberVal)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, std::string("audio 字段 '") + key + "' 必须为有限数值。");
    }
    dst = v->numberVal;
    return ErrorInfo::Success();
}

template <typename T>
ErrorInfo ReadEnum(const JsonValue& obj, const char* key, bool (*parse)(const std::string&, T&) noexcept, T& dst) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsString()) return ErrorInfo::Make(ErrorCode::InvalidArgument, std::string("audio 字段 '") + key + "' 必须为字符串。");
    T parsed{};
    if (!parse(v->stringVal, parsed)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, std::string("audio 字段 '") + key + "' 枚举值无效：" + v->stringVal);
    }
    dst = parsed;
    return ErrorInfo::Success();
}

ErrorInfo ParseBusJson(const JsonValue& obj, bool withDenoise, AudioBusSettings& out) {
    if (!obj.IsObject()) return ErrorInfo::Make(ErrorCode::InvalidArgument, "audio 总线设置必须为对象。");
    AudioBusSettings b{};
    ErrorInfo err;
    if (!(err = ReadNumber(obj, "gainDb", b.gainDb)).Ok()) return err;
    if (!(err = ReadBool(obj, "muted", b.muted)).Ok()) return err;
    if (withDenoise) {
        if (!(err = ReadEnum(obj, "denoise", ParseAudioDenoiseMode, b.denoise)).Ok()) return err;
    }
    out = b;
    return ErrorInfo::Success();
}

JsonValue BusToJson(const AudioBusSettings& b, bool withDenoise) {
    JsonValue o = JsonValue::MakeObject();
    if (b.gainDb != 0.0) o["gainDb"] = JsonValue::MakeNumber(b.gainDb);
    if (b.muted) o["muted"] = JsonValue::MakeBool(true);
    if (withDenoise && b.denoise != AudioDenoiseMode::Off) o["denoise"] = JsonValue::MakeString(ToString(b.denoise));
    return o;
}

bool SameFileSource(const AudioFileSource& a, const AudioFileSource& b) noexcept {
    return a.id == b.id && a.path == b.path && a.external == b.external && a.displayName == b.displayName &&
           a.originalPath == b.originalPath && a.duration100ns == b.duration100ns && a.sampleRate == b.sampleRate &&
           a.channels == b.channels && a.codec == b.codec;
}

bool SameClip(const AudioClip& a, const AudioClip& b) noexcept {
    return a.id == b.id && a.sourceId == b.sourceId && a.kind == b.kind && a.start100ns == b.start100ns &&
           a.sourceIn100ns == b.sourceIn100ns && a.sourceOut100ns == b.sourceOut100ns && a.speed == b.speed &&
           a.duration100ns == b.duration100ns && a.gainDb == b.gainDb && a.fadeIn100ns == b.fadeIn100ns &&
           a.fadeOut100ns == b.fadeOut100ns && a.muted == b.muted && a.locked == b.locked && a.lane == b.lane &&
           a.label == b.label;
}

} // namespace

// ---------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------

const char* ToString(AudioDenoiseMode v) noexcept {
    const int i = static_cast<int>(v);
    return (i >= 0 && i < 4) ? kDenoiseNames[i] : "off";
}

const char* ToString(AudioBusRole v) noexcept {
    return v == AudioBusRole::Microphone ? "microphone" : "system";
}

const char* ToString(AudioClipKind v) noexcept {
    switch (v) {
        case AudioClipKind::Music: return "music";
        case AudioClipKind::Sfx: return "sfx";
        case AudioClipKind::Voiceover: return "voiceover";
    }
    return "music";
}

bool ParseAudioDenoiseMode(const std::string& text, AudioDenoiseMode& out) noexcept {
    if (text == "off") { out = AudioDenoiseMode::Off; return true; }
    if (text == "light") { out = AudioDenoiseMode::Light; return true; }
    if (text == "standard") { out = AudioDenoiseMode::Standard; return true; }
    if (text == "strong") { out = AudioDenoiseMode::Strong; return true; }
    return false;
}

bool ParseAudioBusRole(const std::string& text, AudioBusRole& out) noexcept {
    if (text == "system") { out = AudioBusRole::System; return true; }
    if (text == "microphone" || text == "mic") { out = AudioBusRole::Microphone; return true; }
    return false;
}

bool ParseAudioClipKind(const std::string& text, AudioClipKind& out) noexcept {
    if (text == "music" || text == "bgm") { out = AudioClipKind::Music; return true; }
    if (text == "sfx" || text == "effect") { out = AudioClipKind::Sfx; return true; }
    if (text == "voiceover" || text == "narration") { out = AudioClipKind::Voiceover; return true; }
    return false;
}

// ---------------------------------------------------------------------------
// Settings validation
// ---------------------------------------------------------------------------

ErrorInfo ValidateAudioBusSettings(const AudioBusSettings& s, AudioBusRole role) {
    if (!InRange(s.gainDb, kAudioBusGainMinDb, kAudioBusGainMaxDb)) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            std::string(ToString(role)) + " 总线音量必须在 [-60, 12] dB 范围内。");
    }
    if (static_cast<int>(s.denoise) < 0 || static_cast<int>(s.denoise) > 3) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "降噪模式无效。");
    }
    if (role == AudioBusRole::System && s.denoise != AudioDenoiseMode::Off) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "只有麦克风总线支持降噪。");
    }
    return ErrorInfo::Success();
}

ErrorInfo ValidateAudioDuckingSettings(const AudioDuckingSettings& s) {
    if (!InRange(s.attackMs, kAudioDuckingAttackMinMs, kAudioDuckingAttackMaxMs)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "闪避攻击时间必须在 [1, 500] ms 范围内。");
    }
    if (!InRange(s.releaseMs, kAudioDuckingReleaseMinMs, kAudioDuckingReleaseMaxMs)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "闪避释放时间必须在 [10, 5000] ms 范围内。");
    }
    if (!InRange(s.depthDb, kAudioDuckingDepthMinDb, kAudioDuckingDepthMaxDb)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "闪避压低量必须在 [0, 24] dB 范围内。");
    }
    if (!InRange(s.thresholdDb, kAudioDuckingThresholdMinDb, kAudioDuckingThresholdMaxDb)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "闪避阈值必须在 [-80, 0] dB 范围内。");
    }
    return ErrorInfo::Success();
}

ErrorInfo ValidateAudioLoudnessSettings(const AudioLoudnessSettings& s) {
    if (!InRange(s.targetLufs, kAudioLoudnessTargetMinLufs, kAudioLoudnessTargetMaxLufs)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "响度目标必须在 [-30, -6] LUFS 范围内。");
    }
    return ErrorInfo::Success();
}

ErrorInfo ValidateAudioLimiterSettings(const AudioLimiterSettings& s) {
    if (!InRange(s.ceilingDb, kAudioLimiterCeilingMinDb, kAudioLimiterCeilingMaxDb)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "限幅上限必须在 [-24, 0] dB 范围内。");
    }
    return ErrorInfo::Success();
}

// ---------------------------------------------------------------------------
// Clips
// ---------------------------------------------------------------------------

int64_t AudioClipDuration100ns(const AudioClip& clip) noexcept {
    if (clip.sourceOut100ns <= clip.sourceIn100ns || !IsAudioClipSpeedValid(clip.speed)) return 0;
    return RoundTo100ns(static_cast<double>(clip.sourceOut100ns - clip.sourceIn100ns) / clip.speed);
}

bool IsAudioClipSpeedValid(double speed) noexcept {
    return std::isfinite(speed) && speed >= kAudioClipSpeedMin && speed <= kAudioClipSpeedMax;
}

bool IsAudioLaneValid(int lane) noexcept {
    return lane >= 0 && lane < kAudioMaxLanes;
}

bool AudioTrack::operator==(const AudioTrack& o) const {
    if (system != o.system || microphone != o.microphone || ducking != o.ducking || loudness != o.loudness ||
        limiter != o.limiter || synth != o.synth || sources.size() != o.sources.size() || clips.size() != o.clips.size()) {
        return false;
    }
    for (size_t i = 0; i < sources.size(); ++i) {
        if (!SameFileSource(sources[i], o.sources[i])) return false;
    }
    for (size_t i = 0; i < clips.size(); ++i) {
        if (!SameClip(clips[i], o.clips[i])) return false;
    }
    return true;
}

bool AudioTrack::operator!=(const AudioTrack& o) const {
    return !(*this == o);
}

const AudioClip* AudioTrack::FindClip(const std::string& id) const noexcept {
    for (const auto& c : clips) {
        if (c.id == id) return &c;
    }
    return nullptr;
}

const AudioFileSource* AudioTrack::FindSource(const std::string& id) const noexcept {
    for (const auto& s : sources) {
        if (s.id == id) return &s;
    }
    return nullptr;
}

void AudioTrack::Sort() {
    for (auto& c : clips) {
        if (!IsAudioClipSpeedValid(c.speed)) c.speed = 1.0;
        c.duration100ns = AudioClipDuration100ns(c);
        ClampAudioFades(c);
    }
    std::stable_sort(clips.begin(), clips.end(), [](const AudioClip& a, const AudioClip& b) {
        if (a.start100ns != b.start100ns) return a.start100ns < b.start100ns;
        return a.id < b.id;
    });
}

int AudioTrack::FirstFreeLane(int64_t start100ns, int64_t end100ns, const AudioClip* ignore) const noexcept {
    for (int lane = 0; lane < kAudioMaxLanes; ++lane) {
        if (!LaneOccupied(*this, lane, start100ns, end100ns, ignore)) return lane;
    }
    return -1;
}

int AudioTrack::UsedLaneCount() const noexcept {
    bool used[kAudioMaxLanes] = {};
    int count = 0;
    for (const auto& c : clips) {
        if (!IsAudioLaneValid(c.lane) || used[c.lane]) continue;
        used[c.lane] = true;
        ++count;
    }
    return count;
}

bool IsAudioIdentity(const AudioTrack& a) noexcept {
    return a == AudioTrack{};
}

Result<std::string> ResolveAudioSourcePathUtf8(
    const AudioFileSource& source,
    const std::string& packageDirUtf8)
{
    if (source.path.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "音频来源 " + source.id + " 缺少路径。");
    }
    const std::filesystem::path p = PathFromUtf8(source.path);
    if (p.is_absolute()) {
        return Result<std::string>::Success(PathToUtf8(p.lexically_normal()));
    }
    if (!IsPackageRelativePath(source.path)) {
        return Result<std::string>::Failure(
            ErrorCode::InvalidArgument,
            "音频来源 " + source.id + " 的包内路径无效：" + source.path);
    }
    if (packageDirUtf8.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "工程目录为空，无法解析音频来源 " + source.id + "。");
    }
    return Result<std::string>::Success(PathToUtf8((PathFromUtf8(packageDirUtf8) / p).lexically_normal()));
}

bool SetAudioClipRange(AudioClip& clip, int64_t start100ns, int64_t end100ns) {
    if (end100ns <= start100ns || start100ns < 0) return false;
    clip.start100ns = start100ns;
    FitAudioClipTail(clip, end100ns - start100ns);
    ClampAudioFades(clip);
    return clip.duration100ns > 0;
}

// After a ripple remap an unlocked clip can land on a locked clip that stayed
// put (same lane, overlapping range). Park it on the first lane whose range is
// free; when every lane is taken in that range it stays and validation reports
// the overlap, so the edit still fails loudly instead of silently.
void RelocateOverlappingUnlockedClips(AudioTrack& audio) {
    std::sort(audio.clips.begin(), audio.clips.end(), [](const AudioClip& a, const AudioClip& b) {
        if (a.start100ns != b.start100ns) return a.start100ns < b.start100ns;
        return a.id < b.id;
    });
    for (size_t i = 0; i < audio.clips.size(); ++i) {
        AudioClip& c = audio.clips[i];
        if (c.locked) continue;
        bool clash = false;
        for (size_t j = 0; j < audio.clips.size() && !clash; ++j) {
            if (j == i) continue;
            const AudioClip& o = audio.clips[j];
            if (o.lane == c.lane && o.start100ns < c.End100ns() && c.start100ns < o.End100ns()) clash = true;
        }
        if (!clash) continue;
        const int lane = audio.FirstFreeLane(c.start100ns, c.End100ns(), &c);
        if (lane >= 0) c.lane = lane;
    }
}

// ---------------------------------------------------------------------------
// Ripple remapping
// ---------------------------------------------------------------------------

void RemapAudioTrackRemoved(
    AudioTrack& audio,
    int64_t a100ns,
    int64_t b100ns,
    const std::function<std::string()>& newClipId)
{
    if (b100ns <= a100ns || audio.clips.empty()) return;
    const int64_t d = b100ns - a100ns;
    std::vector<AudioClip> out;
    std::vector<AudioClip> tails;
    out.reserve(audio.clips.size() + 1);
    size_t nextInternal = audio.clips.size() + audio.sources.size();
    auto freshId = [&]() -> std::string {
        if (newClipId) return newClipId();
        // Fallback: "aclip-<n>" with n past every existing clip index.
        for (;;) {
            std::string candidate = "aclip-" + std::to_string(++nextInternal + 1000);
            if (!audio.FindClip(candidate)) return candidate;
        }
    };
    for (const AudioClip& c : audio.clips) {
        if (c.locked) {
            out.push_back(c);
            continue;
        }
        const int64_t s = c.start100ns;
        const int64_t e = c.End100ns();
        if (e <= a100ns) {
            out.push_back(c);
            continue;
        }
        if (s >= b100ns) {
            AudioClip m = c;
            m.start100ns = s - d;
            out.push_back(std::move(m));
            continue;
        }
        if (s >= a100ns && e <= b100ns) continue; // removed with the content
        if (s < a100ns && e > b100ns) {
            // Straddles the removed range: keep head and tail as two clips.
            AudioClip head = c;
            FitAudioClipTail(head, a100ns - s);
            out.push_back(std::move(head));
            AudioClip tail = c;
            const int64_t advance = RoundTo100ns(static_cast<double>(b100ns - s) * c.speed);
            tail.sourceIn100ns += advance;
            tail.start100ns = a100ns;
            tail.fadeIn100ns = 0;
            tail.duration100ns = AudioClipDuration100ns(tail);
            tail.id = freshId();
            tails.push_back(std::move(tail));
            continue;
        }
        if (s < a100ns) {
            AudioClip head = c;
            FitAudioClipTail(head, a100ns - s);
            out.push_back(std::move(head));
            continue;
        }
        AudioClip tail = c;
        const int64_t advance = RoundTo100ns(static_cast<double>(b100ns - s) * c.speed);
        tail.sourceIn100ns += advance;
        tail.start100ns = a100ns;
        tail.fadeIn100ns = 0;
        tail.duration100ns = AudioClipDuration100ns(tail);
        out.push_back(std::move(tail));
    }
    for (auto& t : tails) out.push_back(std::move(t));
    PruneAudioRemnants(out);
    audio.clips = std::move(out);
    RelocateOverlappingUnlockedClips(audio);
    audio.Sort();
}

void RemapAudioTrackInserted(AudioTrack& audio, int64_t pos100ns, int64_t dur100ns) {
    if (dur100ns <= 0 || audio.clips.empty()) return;
    for (auto& c : audio.clips) {
        if (c.locked) continue;
        if (c.End100ns() <= pos100ns) continue;
        if (c.start100ns >= pos100ns) {
            c.start100ns += dur100ns;
            continue;
        }
        // Straddles the insert position: keep playing through the new gap.
        ResizeAudioClipTailTo(c, c.End100ns() + dur100ns, SourceDurationOf(audio, c));
    }
    PruneAudioRemnants(audio.clips);
    RelocateOverlappingUnlockedClips(audio);
    audio.Sort();
}

void RemapAudioTrackRescaled(AudioTrack& audio, int64_t a100ns, int64_t oldDur100ns, int64_t newDur100ns) {
    if (oldDur100ns <= 0 || audio.clips.empty()) return;
    const double ratio = static_cast<double>(newDur100ns) / static_cast<double>(oldDur100ns);
    const int64_t delta = newDur100ns - oldDur100ns;
    const int64_t oldEnd = a100ns + oldDur100ns;
    for (auto& c : audio.clips) {
        if (c.locked) continue;
        const int64_t s = c.start100ns;
        const int64_t e = c.End100ns();
        if (e <= a100ns) continue;
        if (s >= oldEnd) {
            c.start100ns = s + delta;
            continue;
        }
        if (s >= a100ns && e <= oldEnd) {
            // Entirely inside: re-time with the content (speed follows ratio).
            const int64_t ns = a100ns + RoundTo100ns(static_cast<double>(s - a100ns) * ratio);
            const int64_t ne = a100ns + RoundTo100ns(static_cast<double>(e - a100ns) * ratio);
            if (ne - ns < kAudioMinClipDuration100ns) {
                c.sourceOut100ns = c.sourceIn100ns;
                c.duration100ns = 0;
                continue;
            }
            const int64_t srcSpan = c.sourceOut100ns - c.sourceIn100ns;
            double speed = static_cast<double>(srcSpan) / static_cast<double>(ne - ns);
            if (!IsAudioClipSpeedValid(speed)) {
                speed = std::clamp(speed, kAudioClipSpeedMin, kAudioClipSpeedMax);
            }
            c.speed = speed;
            c.start100ns = ns;
            c.fadeIn100ns = RoundTo100ns(static_cast<double>(c.fadeIn100ns) * ratio);
            c.fadeOut100ns = RoundTo100ns(static_cast<double>(c.fadeOut100ns) * ratio);
            FitAudioClipTail(c, ne - ns);
            continue;
        }
        // Straddles: keep the speed, resize at the tail.
        int64_t ns = s;
        int64_t ne = e + delta;
        if (s > a100ns) ns = a100ns + RoundTo100ns(static_cast<double>(s - a100ns) * ratio);
        if (e <= oldEnd) ne = a100ns + RoundTo100ns(static_cast<double>(e - a100ns) * ratio);
        c.start100ns = ns;
        ResizeAudioClipTailTo(c, ne, SourceDurationOf(audio, c));
    }
    PruneAudioRemnants(audio.clips);
    RelocateOverlappingUnlockedClips(audio);
    audio.Sort();
}

void ClampAudioTrackToDuration(AudioTrack& audio, int64_t timelineDuration100ns) {
    if (timelineDuration100ns < 0) timelineDuration100ns = 0;
    std::vector<AudioClip> kept;
    kept.reserve(audio.clips.size());
    for (auto c : audio.clips) {
        if (c.End100ns() <= timelineDuration100ns) {
            kept.push_back(std::move(c));
            continue;
        }
        if (c.start100ns >= timelineDuration100ns) continue;
        FitAudioClipTail(c, timelineDuration100ns - c.start100ns);
        if (c.duration100ns < kAudioMinClipDuration100ns) continue;
        ClampAudioFades(c);
        kept.push_back(std::move(c));
    }
    audio.clips = std::move(kept);
    audio.Sort();
}

int CompactAudioLanes(AudioTrack& audio) {
    audio.Sort();
    int64_t laneEnd[kAudioMaxLanes] = {};
    for (auto& c : audio.clips) {
        int lane = 0;
        while (lane < kAudioMaxLanes && laneEnd[lane] > c.start100ns) ++lane;
        if (lane >= kAudioMaxLanes) lane = std::clamp(c.lane, 0, kAudioMaxLanes - 1);
        c.lane = lane;
        laneEnd[lane] = std::max(laneEnd[lane], c.End100ns());
    }
    return audio.UsedLaneCount();
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

std::vector<ErrorInfo> ValidateAudioTrack(
    const AudioTrack& audio,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& reservedIds)
{
    std::vector<ErrorInfo> problems;
    auto add = [&](std::string msg) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, std::move(msg)));
    };
    auto isReserved = [&](const std::string& id) {
        return std::find(reservedIds.begin(), reservedIds.end(), id) != reservedIds.end();
    };

    if (ErrorInfo e = ValidateAudioBusSettings(audio.system, AudioBusRole::System); !e.Ok()) add(e.message);
    if (ErrorInfo e = ValidateAudioBusSettings(audio.microphone, AudioBusRole::Microphone); !e.Ok()) add(e.message);
    if (ErrorInfo e = ValidateAudioDuckingSettings(audio.ducking); !e.Ok()) add(e.message);
    if (ErrorInfo e = ValidateAudioLoudnessSettings(audio.loudness); !e.Ok()) add(e.message);
    if (ErrorInfo e = ValidateAudioLimiterSettings(audio.limiter); !e.Ok()) add(e.message);
    if (ErrorInfo e = ValidateSoundSynthSettings(audio.synth); !e.Ok()) add(e.message);

    for (size_t i = 0; i < audio.sources.size(); ++i) {
        const AudioFileSource& s = audio.sources[i];
        const std::string tag = "音频来源 " + (s.id.empty() ? std::string("#" + std::to_string(i)) : s.id);
        if (s.id.empty()) add("音频来源 #" + std::to_string(i) + " 缺少 ID。");
        if (s.path.empty()) add(tag + " 缺少路径。");
        if (!s.external && !s.path.empty() && !IsPackageRelativePath(s.path)) {
            add(tag + " 的包内路径无效（必须为相对路径且不含 ..）：" + s.path);
        }
        if (s.duration100ns < 0) add(tag + " 的时长为负数。");
        for (size_t j = i + 1; j < audio.sources.size(); ++j) {
            if (!s.id.empty() && s.id == audio.sources[j].id) add("音频来源 ID 重复：" + s.id);
        }
        if (!s.id.empty() && isReserved(s.id)) add("音频来源 ID 与其他元素重复：" + s.id);
    }

    for (size_t i = 0; i < audio.clips.size(); ++i) {
        const AudioClip& c = audio.clips[i];
        const std::string tag = "音频片段 " + (c.id.empty() ? std::string("#" + std::to_string(i)) : c.id);
        if (c.id.empty()) add("音频片段 #" + std::to_string(i) + " 缺少 ID。");
        if (c.start100ns < 0) add(tag + " 的时间线起点为负数。");
        if (static_cast<int>(c.kind) < 0 || static_cast<int>(c.kind) > 2) add(tag + " 的类型无效。");
        if (c.sourceId.empty()) {
            add(tag + " 缺少音频来源。");
        } else {
            const AudioFileSource* src = audio.FindSource(c.sourceId);
            if (!src) {
                add(tag + " 引用了不存在的音频来源 " + c.sourceId + "。");
            } else if (src->duration100ns > 0 && c.sourceOut100ns > src->duration100ns + kAudioSourceDurationTolerance100ns) {
                add(tag + " 的源出点超出音频文件时长。");
            }
        }
        if (c.sourceIn100ns < 0) add(tag + " 的源入点为负数。");
        if (c.sourceOut100ns <= c.sourceIn100ns) add(tag + " 的源出点必须大于入点。");
        if (!IsAudioClipSpeedValid(c.speed)) {
            add(tag + " 的速度无效（允许 0.5x~2x）：" + std::to_string(c.speed));
        }
        const int64_t derived = AudioClipDuration100ns(c);
        if (derived != c.duration100ns) {
            add(tag + " 的时长与源范围不一致（预期 " + std::to_string(derived) + "，实际 " + std::to_string(c.duration100ns) + "）。");
        }
        if (c.duration100ns < kAudioMinClipDuration100ns) {
            add(tag + " 的时长过短（最短 1 ms）。");
        } else if (c.duration100ns > kAudioMaxClipDuration100ns) {
            add(tag + " 的时长超过 12 小时上限。");
        }
        if (!InRange(c.gainDb, kAudioClipGainMinDb, kAudioClipGainMaxDb)) {
            add(tag + " 的音量必须在 [-60, 12] dB 范围内。");
        }
        if (c.fadeIn100ns < 0 || c.fadeOut100ns < 0) add(tag + " 的淡入淡出时长不能为负数。");
        if (c.fadeIn100ns + c.fadeOut100ns > c.duration100ns) add(tag + " 的淡入淡出时长之和超过片段时长。");
        if (!IsAudioLaneValid(c.lane)) add(tag + " 的音频轨编号无效（0 ~ " + std::to_string(kAudioMaxLanes - 1) + "）。");
        if (c.End100ns() > timelineDuration100ns) add(tag + " 超出时间线末尾。");
        if (i > 0) {
            const AudioClip& prev = audio.clips[i - 1];
            if (prev.start100ns > c.start100ns || (prev.start100ns == c.start100ns && prev.id > c.id)) {
                add("音频片段未按时间排序：" + c.id);
            }
        }
        for (size_t j = i + 1; j < audio.clips.size(); ++j) {
            const AudioClip& o = audio.clips[j];
            if (!c.id.empty() && c.id == o.id) add("音频片段 ID 重复：" + c.id);
            if (c.lane == o.lane && c.start100ns < o.End100ns() && o.start100ns < c.End100ns()) {
                add("音频片段 " + c.id + " 与 " + o.id + " 在同一音频轨 " + std::to_string(c.lane) + " 上重叠。");
            }
        }
        if (!c.id.empty() && isReserved(c.id)) add("音频片段 ID 与其他元素重复：" + c.id);
        if (!c.id.empty() && audio.FindSource(c.id)) add("音频片段 ID 与音频来源重复：" + c.id);
    }
    return problems;
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------

namespace {

JsonValue SourceToJson(const AudioFileSource& s) {
    JsonValue o = JsonValue::MakeObject();
    o["id"] = JsonValue::MakeString(s.id);
    o["path"] = JsonValue::MakeString(s.path);
    o["external"] = JsonValue::MakeBool(s.external);
    if (!s.displayName.empty()) o["name"] = JsonValue::MakeString(s.displayName);
    if (!s.originalPath.empty()) o["originalPath"] = JsonValue::MakeString(s.originalPath);
    if (s.duration100ns != 0) o["duration100ns"] = JsonValue::MakeNumber(static_cast<double>(s.duration100ns));
    if (s.sampleRate != 0) o["sampleRate"] = JsonValue::MakeNumber(static_cast<double>(s.sampleRate));
    if (s.channels != 0) o["channels"] = JsonValue::MakeNumber(static_cast<double>(s.channels));
    if (!s.codec.empty()) o["codec"] = JsonValue::MakeString(s.codec);
    return o;
}

JsonValue ClipToJson(const AudioClip& c) {
    JsonValue o = JsonValue::MakeObject();
    o["id"] = JsonValue::MakeString(c.id);
    o["source"] = JsonValue::MakeString(c.sourceId);
    o["kind"] = JsonValue::MakeString(ToString(c.kind));
    o["start100ns"] = JsonValue::MakeNumber(static_cast<double>(c.start100ns));
    o["sourceIn100ns"] = JsonValue::MakeNumber(static_cast<double>(c.sourceIn100ns));
    o["sourceOut100ns"] = JsonValue::MakeNumber(static_cast<double>(c.sourceOut100ns));
    if (c.speed != 1.0) o["speed"] = JsonValue::MakeNumber(c.speed);
    if (c.gainDb != 0.0) o["gainDb"] = JsonValue::MakeNumber(c.gainDb);
    if (c.fadeIn100ns != 0) o["fadeIn100ns"] = JsonValue::MakeNumber(static_cast<double>(c.fadeIn100ns));
    if (c.fadeOut100ns != 0) o["fadeOut100ns"] = JsonValue::MakeNumber(static_cast<double>(c.fadeOut100ns));
    if (c.muted) o["muted"] = JsonValue::MakeBool(true);
    if (c.locked) o["locked"] = JsonValue::MakeBool(true);
    if (c.lane != 0) o["lane"] = JsonValue::MakeNumber(static_cast<double>(c.lane));
    if (!c.label.empty()) o["label"] = JsonValue::MakeString(c.label);
    return o;
}

} // namespace

JsonValue AudioTrackToJson(const AudioTrack& audio) {
    JsonValue o = JsonValue::MakeObject();
    if (audio.system != AudioBusSettings{}) o["system"] = BusToJson(audio.system, false);
    if (audio.microphone != AudioBusSettings{}) o["microphone"] = BusToJson(audio.microphone, true);
    if (audio.ducking != AudioDuckingSettings{}) {
        JsonValue d = JsonValue::MakeObject();
        if (audio.ducking.enabled) d["enabled"] = JsonValue::MakeBool(true);
        if (audio.ducking.attackMs != AudioDuckingSettings{}.attackMs) d["attackMs"] = JsonValue::MakeNumber(audio.ducking.attackMs);
        if (audio.ducking.releaseMs != AudioDuckingSettings{}.releaseMs) d["releaseMs"] = JsonValue::MakeNumber(audio.ducking.releaseMs);
        if (audio.ducking.depthDb != AudioDuckingSettings{}.depthDb) d["depthDb"] = JsonValue::MakeNumber(audio.ducking.depthDb);
        if (audio.ducking.thresholdDb != AudioDuckingSettings{}.thresholdDb) d["thresholdDb"] = JsonValue::MakeNumber(audio.ducking.thresholdDb);
        o["ducking"] = std::move(d);
    }
    if (audio.loudness != AudioLoudnessSettings{}) {
        JsonValue l = JsonValue::MakeObject();
        if (audio.loudness.enabled) l["enabled"] = JsonValue::MakeBool(true);
        if (audio.loudness.targetLufs != AudioLoudnessSettings{}.targetLufs) l["targetLufs"] = JsonValue::MakeNumber(audio.loudness.targetLufs);
        o["loudness"] = std::move(l);
    }
    if (audio.limiter != AudioLimiterSettings{}) {
        JsonValue l = JsonValue::MakeObject();
        if (audio.limiter.enabled) l["enabled"] = JsonValue::MakeBool(true);
        if (audio.limiter.ceilingDb != AudioLimiterSettings{}.ceilingDb) l["ceilingDb"] = JsonValue::MakeNumber(audio.limiter.ceilingDb);
        o["limiter"] = std::move(l);
    }
    if (!audio.sources.empty()) {
        JsonValue arr = JsonValue::MakeArray();
        for (const auto& s : audio.sources) arr.Push(SourceToJson(s));
        o["sources"] = std::move(arr);
    }
    if (!audio.clips.empty()) {
        JsonValue arr = JsonValue::MakeArray();
        for (const auto& c : audio.clips) arr.Push(ClipToJson(c));
        o["clips"] = std::move(arr);
    }
    if (!IsSoundSynthIdentity(audio.synth)) o["soundSynth"] = SoundSynthSettingsToJson(audio.synth);
    return o;
}

Result<AudioTrack> ParseAudioTrackJson(const JsonValue& obj) {
    if (!obj.IsObject()) {
        return Result<AudioTrack>::Failure(ErrorCode::InvalidArgument, "edit_timeline.json 的 audio 必须为对象。");
    }
    AudioTrack a{};
    auto fail = [](std::string msg) { return Result<AudioTrack>::Failure(ErrorCode::InvalidArgument, std::move(msg)); };
    ErrorInfo err;
    if (const JsonValue* v = obj.Find("system")) {
        if (!(err = ParseBusJson(*v, false, a.system)).Ok()) return fail("edit_timeline.json 内容无效：" + err.message);
    }
    if (const JsonValue* v = obj.Find("microphone")) {
        if (!(err = ParseBusJson(*v, true, a.microphone)).Ok()) return fail("edit_timeline.json 内容无效：" + err.message);
    }
    if (const JsonValue* v = obj.Find("ducking")) {
        if (!v->IsObject()) return fail("edit_timeline.json 的 audio.ducking 必须为对象。");
        AudioDuckingSettings d{};
        if (!(err = ReadBool(*v, "enabled", d.enabled)).Ok()) return fail("edit_timeline.json 内容无效：" + err.message);
        if (!(err = ReadNumber(*v, "attackMs", d.attackMs)).Ok()) return fail("edit_timeline.json 内容无效：" + err.message);
        if (!(err = ReadNumber(*v, "releaseMs", d.releaseMs)).Ok()) return fail("edit_timeline.json 内容无效：" + err.message);
        if (!(err = ReadNumber(*v, "depthDb", d.depthDb)).Ok()) return fail("edit_timeline.json 内容无效：" + err.message);
        if (!(err = ReadNumber(*v, "thresholdDb", d.thresholdDb)).Ok()) return fail("edit_timeline.json 内容无效：" + err.message);
        a.ducking = d;
    }
    if (const JsonValue* v = obj.Find("loudness")) {
        if (!v->IsObject()) return fail("edit_timeline.json 的 audio.loudness 必须为对象。");
        AudioLoudnessSettings l{};
        if (!(err = ReadBool(*v, "enabled", l.enabled)).Ok()) return fail("edit_timeline.json 内容无效：" + err.message);
        if (!(err = ReadNumber(*v, "targetLufs", l.targetLufs)).Ok()) return fail("edit_timeline.json 内容无效：" + err.message);
        a.loudness = l;
    }
    if (const JsonValue* v = obj.Find("limiter")) {
        if (!v->IsObject()) return fail("edit_timeline.json 的 audio.limiter 必须为对象。");
        AudioLimiterSettings l{};
        if (!(err = ReadBool(*v, "enabled", l.enabled)).Ok()) return fail("edit_timeline.json 内容无效：" + err.message);
        if (!(err = ReadNumber(*v, "ceilingDb", l.ceilingDb)).Ok()) return fail("edit_timeline.json 内容无效：" + err.message);
        a.limiter = l;
    }
    if (const JsonValue* v = obj.Find("sources")) {
        if (!v->IsArray()) return fail("edit_timeline.json 的 audio.sources 必须是数组。");
        for (const auto& sv : v->arrayVal) {
            if (!sv.IsObject()) return fail("edit_timeline.json 的 audio.sources 元素必须是对象。");
            AudioFileSource s;
            s.id = sv.GetString("id");
            s.path = sv.GetString("path");
            s.external = sv.GetBool("external", false);
            s.displayName = sv.GetString("name");
            s.originalPath = sv.GetString("originalPath");
            s.duration100ns = std::max<int64_t>(0, sv.GetInt("duration100ns"));
            s.sampleRate = static_cast<uint32_t>(std::clamp<int64_t>(sv.GetInt("sampleRate"), 0, 1000000));
            s.channels = static_cast<uint32_t>(std::clamp<int64_t>(sv.GetInt("channels"), 0, 64));
            s.codec = sv.GetString("codec");
            a.sources.push_back(std::move(s));
        }
    }
    if (const JsonValue* v = obj.Find("clips")) {
        if (!v->IsArray()) return fail("edit_timeline.json 的 audio.clips 必须是数组。");
        for (const auto& cv : v->arrayVal) {
            if (!cv.IsObject()) return fail("edit_timeline.json 的 audio.clips 元素必须是对象。");
            AudioClip c;
            c.id = cv.GetString("id");
            c.sourceId = cv.GetString("source");
            if (!ParseAudioClipKind(cv.GetString("kind", "music"), c.kind)) {
                return fail("edit_timeline.json 的音频片段类型无效：" + cv.GetString("kind"));
            }
            c.start100ns = std::max<int64_t>(0, cv.GetInt("start100ns"));
            c.sourceIn100ns = std::max<int64_t>(0, cv.GetInt("sourceIn100ns"));
            c.sourceOut100ns = std::max<int64_t>(0, cv.GetInt("sourceOut100ns"));
            const double speed = cv.GetNumber("speed", 1.0);
            c.speed = IsAudioClipSpeedValid(speed) ? speed : 1.0;
            c.gainDb = cv.GetNumber("gainDb", 0.0);
            c.fadeIn100ns = std::max<int64_t>(0, cv.GetInt("fadeIn100ns"));
            c.fadeOut100ns = std::max<int64_t>(0, cv.GetInt("fadeOut100ns"));
            c.muted = cv.GetBool("muted", false);
            c.locked = cv.GetBool("locked", false);
            c.lane = static_cast<int>(std::clamp<int64_t>(cv.GetInt("lane"), 0, kAudioMaxLanes - 1));
            c.label = cv.GetString("label");
            c.duration100ns = AudioClipDuration100ns(c);
            a.clips.push_back(std::move(c));
        }
    }
    if (const JsonValue* v = obj.Find("soundSynth")) {
        if (!(err = ParseSoundSynthSettingsJson(*v, a.synth)).Ok()) {
            return fail("edit_timeline.json 内容无效：" + err.message);
        }
    }
    a.Sort();
    return Result<AudioTrack>::Success(std::move(a));
}

// ---------------------------------------------------------------------------
// Summaries
// ---------------------------------------------------------------------------

std::string FormatAudioSummary(const AudioTrack& audio) {
    auto bus = [](const char* name, const AudioBusSettings& b) {
        std::string s = std::string(name) + " ";
        if (b.muted) {
            s += "静音";
        } else {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%+.1f dB", b.gainDb);
            s += buf;
        }
        return s;
    };
    std::string out = "音频混音：" + bus("系统", audio.system) + " / " + bus("麦克风", audio.microphone);
    out += audio.microphone.denoise == AudioDenoiseMode::Off ? std::string("（降噪 关）") : std::string("（降噪 ") + ToString(audio.microphone.denoise) + "）";
    out += audio.ducking.enabled ? " | 闪避 开" : " | 闪避 关";
    out += audio.loudness.enabled ? " | 响度 开" : " | 响度 关";
    out += audio.limiter.enabled ? " | 限幅 开" : " | 限幅 关";
    out += " | 音频来源 " + std::to_string(audio.sources.size()) + " / 片段 " + std::to_string(audio.clips.size()) +
           "（轨 " + std::to_string(audio.UsedLaneCount()) + "）";
    out += audio.synth.enabled ? " | 音效 开" : " | 音效 关";
    return out;
}

std::string FormatAudioClipLine(const AudioTrack& audio, const AudioClip& clip, int index) {
    char buf[512];
    std::snprintf(buf, sizeof(buf), "#%d %s [%s] %s ~ %s (%s, %.2fx, lane %d, %+.1f dB)",
        index,
        clip.id.c_str(),
        ToString(clip.kind),
        FormatDuration(static_cast<double>(clip.start100ns) / 1e7).c_str(),
        FormatDuration(static_cast<double>(clip.End100ns()) / 1e7).c_str(),
        FormatDuration(static_cast<double>(clip.duration100ns) / 1e7).c_str(),
        clip.speed,
        clip.lane,
        clip.gainDb);
    std::string out = buf;
    const AudioFileSource* src = audio.FindSource(clip.sourceId);
    out += " 来源 " + (src ? (src->displayName.empty() ? src->path : src->displayName) : clip.sourceId);
    if (clip.fadeIn100ns > 0 || clip.fadeOut100ns > 0) {
        std::snprintf(buf, sizeof(buf), " 淡入 %.2fs 淡出 %.2fs",
            static_cast<double>(clip.fadeIn100ns) / 1e7, static_cast<double>(clip.fadeOut100ns) / 1e7);
        out += buf;
    }
    if (clip.muted) out += " [静音]";
    if (clip.locked) out += " [锁定]";
    if (!clip.label.empty()) out += " \"" + clip.label + "\"";
    return out;
}

// ---------------------------------------------------------------------------
// Probing
// ---------------------------------------------------------------------------

ErrorInfo ProbeAudioFileSource(AudioFileSource& source, const std::string& resolvedPathUtf8) {
    AudioFileInfo info = ProbeAudioFileInfo(resolvedPathUtf8);
    if (!info.valid) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            "无法解析音频文件（" + resolvedPathUtf8 + "）：" + (info.error.empty() ? std::string("未检测到可解码的音频流") : info.error));
    }
    source.duration100ns = info.duration100ns;
    source.sampleRate = info.sampleRate;
    source.channels = info.channels;
    source.codec = info.codec;
    return ErrorInfo::Success();
}

// ---------------------------------------------------------------------------
// EditTimeline operations
// ---------------------------------------------------------------------------

namespace {

const AudioClip* FindAudioClip(const EditTimeline& t, const std::string& id) {
    return t.audio.FindClip(id);
}

ErrorInfo AudioClipNotFoundError(const std::string& clipId) {
    return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线中不存在 ID 为 \"" + clipId + "\" 的音频片段。");
}

ErrorInfo AudioClipLockedError(const std::string& clipId) {
    return ErrorInfo::Make(ErrorCode::InvalidArgument, "音频片段 \"" + clipId + "\" 已锁定，请先解锁。");
}

int ClipIndexOf(const EditTimeline& t, const std::string& id) {
    for (size_t i = 0; i < t.audio.clips.size(); ++i) {
        if (t.audio.clips[i].id == id) return static_cast<int>(i);
    }
    return -1;
}

Result<EditTimeline> FinishAudio(EditTimeline next) {
    return NormalizeEditTimeline(std::move(next));
}

} // namespace

Result<EditTimeline> SetTimelineAudioBus(
    const EditTimeline& timeline,
    AudioBusRole role,
    const AudioBusSettings& settings)
{
    if (ErrorInfo e = ValidateAudioBusSettings(settings, role); !e.Ok()) {
        return Result<EditTimeline>::Failure(e);
    }
    EditTimeline next = timeline;
    if (role == AudioBusRole::Microphone) {
        next.audio.microphone = settings;
    } else {
        next.audio.system = settings;
    }
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetTimelineAudioDucking(const EditTimeline& timeline, const AudioDuckingSettings& settings) {
    if (ErrorInfo e = ValidateAudioDuckingSettings(settings); !e.Ok()) {
        return Result<EditTimeline>::Failure(e);
    }
    EditTimeline next = timeline;
    next.audio.ducking = settings;
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetTimelineAudioLoudness(const EditTimeline& timeline, const AudioLoudnessSettings& settings) {
    if (ErrorInfo e = ValidateAudioLoudnessSettings(settings); !e.Ok()) {
        return Result<EditTimeline>::Failure(e);
    }
    EditTimeline next = timeline;
    next.audio.loudness = settings;
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetTimelineAudioLimiter(const EditTimeline& timeline, const AudioLimiterSettings& settings) {
    if (ErrorInfo e = ValidateAudioLimiterSettings(settings); !e.Ok()) {
        return Result<EditTimeline>::Failure(e);
    }
    EditTimeline next = timeline;
    next.audio.limiter = settings;
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetTimelineSoundSynth(const EditTimeline& timeline, const SoundSynthSettings& settings) {
    if (ErrorInfo e = ValidateSoundSynthSettings(settings); !e.Ok()) {
        return Result<EditTimeline>::Failure(e);
    }
    EditTimeline next = timeline;
    next.audio.synth = settings;
    return FinishAudio(std::move(next));
}

Result<EditTimeline> AddAudioSource(const EditTimeline& timeline, AudioFileSource source) {
    if (source.path.empty()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "音频来源缺少路径。");
    }
    EditTimeline next = timeline;
    if (source.id.empty()) source.id = MakeUniqueTimelineId(next, "asrc");
    if (next.FindClip(source.id) || next.FindSource(source.id) || next.audio.FindSource(source.id) ||
        next.audio.FindClip(source.id)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "音频来源 ID 已存在：" + source.id);
    }
    next.audio.sources.push_back(std::move(source));
    return FinishAudio(std::move(next));
}

Result<EditTimeline> RemoveUnusedAudioSources(const EditTimeline& timeline) {
    EditTimeline next = timeline;
    std::vector<AudioFileSource> kept;
    kept.reserve(next.audio.sources.size());
    for (auto& s : next.audio.sources) {
        bool used = false;
        for (const auto& c : next.audio.clips) {
            if (c.sourceId == s.id) { used = true; break; }
        }
        if (used) kept.push_back(std::move(s));
    }
    next.audio.sources = std::move(kept);
    return FinishAudio(std::move(next));
}

Result<EditTimeline> AddAudioClip(const EditTimeline& timeline, AudioClip clip) {
    const int64_t total = timeline.Duration100ns();
    if (total <= 0) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线为空，无法添加音频片段。");
    }
    if (!timeline.audio.FindSource(clip.sourceId)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "音频源不存在：" + clip.sourceId);
    }
    if (static_cast<int>(clip.kind) < 0 || static_cast<int>(clip.kind) > 2) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "音频片段类型无效。");
    }
    if (!IsAudioClipSpeedValid(clip.speed)) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument, "速度无效（允许 0.5x~2x）：" + std::to_string(clip.speed));
    }
    if (clip.start100ns < 0 || clip.start100ns >= total) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "音频片段起点超出时间线范围（0 ~ " + FormatDuration(static_cast<double>(total) / 1e7) + "）。");
    }
    clip.duration100ns = AudioClipDuration100ns(clip);
    if (clip.duration100ns < kAudioMinClipDuration100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "音频片段时长不足 1 ms。");
    }
    EditTimeline next = timeline;
    const int64_t end = clip.start100ns + clip.duration100ns;
    int lane = clip.lane;
    if (lane < 0) {
        lane = next.audio.FirstFreeLane(clip.start100ns, end, nullptr);
        if (lane < 0) {
            return Result<EditTimeline>::Failure(
                ErrorCode::InvalidArgument, "该位置没有空闲音频轨（最多 " + std::to_string(kAudioMaxLanes) + " 轨）。");
        }
    } else if (!IsAudioLaneValid(lane)) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument, "音频轨编号无效（0 ~ " + std::to_string(kAudioMaxLanes - 1) + "）。");
    } else if (LaneOccupied(next.audio, lane, clip.start100ns, end, nullptr)) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument, "音频轨 " + std::to_string(lane) + " 在该位置已被占用。");
    }
    clip.lane = lane;
    if (clip.id.empty()) clip.id = MakeUniqueTimelineId(next, "aclip");
    next.audio.clips.push_back(std::move(clip));
    next.audio.Sort();
    return FinishAudio(std::move(next));
}

Result<EditTimeline> RemoveAudioClip(const EditTimeline& timeline, const std::string& clipId) {
    EditTimeline next = timeline;
    for (auto it = next.audio.clips.begin(); it != next.audio.clips.end(); ++it) {
        if (it->id == clipId) {
            // Same protection as split / trim / move / gain / fades / speed /
            // lane / kind: a locked clip is never edited in place.
            if (it->locked) return Result<EditTimeline>::Failure(AudioClipLockedError(clipId));
            next.audio.clips.erase(it);
            return FinishAudio(std::move(next));
        }
    }
    return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
}

Result<EditTimeline> SplitAudioClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    int64_t timeline100ns)
{
    const int idx = ClipIndexOf(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
    const AudioClip& c = timeline.audio.clips[static_cast<size_t>(idx)];
    if (c.locked) return Result<EditTimeline>::Failure(AudioClipLockedError(clipId));
    if (timeline100ns <= c.start100ns || timeline100ns >= c.End100ns()) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "分割位置必须严格位于音频片段内部（" + FormatDuration(static_cast<double>(c.start100ns) / 1e7) + " ~ " +
                FormatDuration(static_cast<double>(c.End100ns()) / 1e7) + "）。");
    }
    EditTimeline next = timeline;
    AudioClip left = c;
    FitAudioClipTail(left, timeline100ns - c.start100ns);
    AudioClip right = c;
    AdvanceAudioClipHead(right, timeline100ns);
    right.fadeOut100ns = c.fadeOut100ns;
    right.id = MakeUniqueTimelineId(next, "aclip");
    if (left.duration100ns < kAudioMinClipDuration100ns || right.duration100ns < kAudioMinClipDuration100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "分割位置过靠近片段边界，无法分割出 ≥ 1 ms 的两段。");
    }
    left.fadeOut100ns = 0;
    ClampAudioFades(left);
    ClampAudioFades(right);
    next.audio.clips[static_cast<size_t>(idx)] = std::move(left);
    next.audio.clips.push_back(std::move(right));
    next.audio.Sort();
    return FinishAudio(std::move(next));
}

Result<EditTimeline> TrimAudioClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    EditTrimSide side,
    int64_t timeline100ns)
{
    const int idx = ClipIndexOf(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
    const AudioClip& c = timeline.audio.clips[static_cast<size_t>(idx)];
    if (c.locked) return Result<EditTimeline>::Failure(AudioClipLockedError(clipId));
    if (timeline100ns <= c.start100ns || timeline100ns >= c.End100ns()) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "修剪位置必须严格位于音频片段内部（" + FormatDuration(static_cast<double>(c.start100ns) / 1e7) + " ~ " +
                FormatDuration(static_cast<double>(c.End100ns()) / 1e7) + "）。");
    }
    EditTimeline next = timeline;
    AudioClip& clip = next.audio.clips[static_cast<size_t>(idx)];
    if (side == EditTrimSide::Before) {
        AdvanceAudioClipHead(clip, timeline100ns);
    } else {
        FitAudioClipTail(clip, timeline100ns - clip.start100ns);
    }
    if (clip.duration100ns < kAudioMinClipDuration100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "修剪后音频片段时长不足 1 ms。");
    }
    ClampAudioFades(clip);
    next.audio.Sort();
    return FinishAudio(std::move(next));
}

Result<EditTimeline> MoveAudioClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    int64_t newStart100ns,
    int newLane)
{
    const int idx = ClipIndexOf(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
    const AudioClip& c = timeline.audio.clips[static_cast<size_t>(idx)];
    if (c.locked) return Result<EditTimeline>::Failure(AudioClipLockedError(clipId));
    const int64_t total = timeline.Duration100ns();
    if (newStart100ns < 0 || newStart100ns + c.duration100ns > total) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "移动后音频片段超出时间线范围（0 ~ " + FormatDuration(static_cast<double>(total) / 1e7) + "）。");
    }
    EditTimeline next = timeline;
    AudioClip& clip = next.audio.clips[static_cast<size_t>(idx)];
    if (newLane >= 0) {
        if (!IsAudioLaneValid(newLane)) {
            return Result<EditTimeline>::Failure(
                ErrorCode::InvalidArgument, "音频轨编号无效（0 ~ " + std::to_string(kAudioMaxLanes - 1) + "）。");
        }
        clip.lane = newLane;
    }
    if (LaneOccupied(next.audio, clip.lane, newStart100ns, newStart100ns + clip.duration100ns, &clip)) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument, "音频轨 " + std::to_string(clip.lane) + " 在目标位置已被占用。");
    }
    clip.start100ns = newStart100ns;
    next.audio.Sort();
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetAudioClipGain(const EditTimeline& timeline, const std::string& clipId, double gainDb) {
    const int idx = ClipIndexOf(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
    if (timeline.audio.clips[static_cast<size_t>(idx)].locked) return Result<EditTimeline>::Failure(AudioClipLockedError(clipId));
    if (!InRange(gainDb, kAudioClipGainMinDb, kAudioClipGainMaxDb)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "音频片段音量必须在 [-60, 12] dB 范围内。");
    }
    EditTimeline next = timeline;
    next.audio.clips[static_cast<size_t>(idx)].gainDb = gainDb;
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetAudioClipFades(
    const EditTimeline& timeline,
    const std::string& clipId,
    int64_t fadeIn100ns,
    int64_t fadeOut100ns)
{
    const int idx = ClipIndexOf(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
    if (timeline.audio.clips[static_cast<size_t>(idx)].locked) return Result<EditTimeline>::Failure(AudioClipLockedError(clipId));
    const int64_t dur = timeline.audio.clips[static_cast<size_t>(idx)].duration100ns;
    if (fadeIn100ns < 0 || fadeOut100ns < 0 || fadeIn100ns + fadeOut100ns > dur) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "淡入淡出时长无效（非负且之和不超过片段时长）。");
    }
    EditTimeline next = timeline;
    next.audio.clips[static_cast<size_t>(idx)].fadeIn100ns = fadeIn100ns;
    next.audio.clips[static_cast<size_t>(idx)].fadeOut100ns = fadeOut100ns;
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetAudioClipSpeed(const EditTimeline& timeline, const std::string& clipId, double speed) {
    const int idx = ClipIndexOf(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
    if (timeline.audio.clips[static_cast<size_t>(idx)].locked) return Result<EditTimeline>::Failure(AudioClipLockedError(clipId));
    if (!IsAudioClipSpeedValid(speed)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "速度无效（允许 0.5x~2x）：" + std::to_string(speed));
    }
    EditTimeline next = timeline;
    AudioClip& clip = next.audio.clips[static_cast<size_t>(idx)];
    clip.speed = speed;
    clip.duration100ns = AudioClipDuration100ns(clip);
    if (clip.duration100ns < kAudioMinClipDuration100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "该速度下音频片段时长不足 1 ms。");
    }
    ClampAudioFades(clip);
    next.audio.Sort();
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetAudioClipMuted(const EditTimeline& timeline, const std::string& clipId, bool muted) {
    const int idx = ClipIndexOf(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
    EditTimeline next = timeline;
    next.audio.clips[static_cast<size_t>(idx)].muted = muted;
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetAudioClipLocked(const EditTimeline& timeline, const std::string& clipId, bool locked) {
    const int idx = ClipIndexOf(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
    EditTimeline next = timeline;
    next.audio.clips[static_cast<size_t>(idx)].locked = locked;
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetAudioClipLane(const EditTimeline& timeline, const std::string& clipId, int lane) {
    const int idx = ClipIndexOf(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
    if (timeline.audio.clips[static_cast<size_t>(idx)].locked) return Result<EditTimeline>::Failure(AudioClipLockedError(clipId));
    if (!IsAudioLaneValid(lane)) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument, "音频轨编号无效（0 ~ " + std::to_string(kAudioMaxLanes - 1) + "）。");
    }
    EditTimeline next = timeline;
    AudioClip& clip = next.audio.clips[static_cast<size_t>(idx)];
    if (LaneOccupied(next.audio, lane, clip.start100ns, clip.End100ns(), &clip)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "音频轨 " + std::to_string(lane) + " 在该位置已被占用。");
    }
    clip.lane = lane;
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetAudioClipKind(const EditTimeline& timeline, const std::string& clipId, AudioClipKind kind) {
    const int idx = ClipIndexOf(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
    if (timeline.audio.clips[static_cast<size_t>(idx)].locked) return Result<EditTimeline>::Failure(AudioClipLockedError(clipId));
    if (static_cast<int>(kind) < 0 || static_cast<int>(kind) > 2) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "音频片段类型无效。");
    }
    EditTimeline next = timeline;
    next.audio.clips[static_cast<size_t>(idx)].kind = kind;
    return FinishAudio(std::move(next));
}

Result<EditTimeline> SetAudioClipLabel(const EditTimeline& timeline, const std::string& clipId, const std::string& label) {
    const int idx = ClipIndexOf(timeline, clipId);
    if (idx < 0) return Result<EditTimeline>::Failure(AudioClipNotFoundError(clipId));
    EditTimeline next = timeline;
    next.audio.clips[static_cast<size_t>(idx)].label = label;
    return FinishAudio(std::move(next));
}

Result<EditTimeline> CompactTimelineAudioLanes(const EditTimeline& timeline) {
    EditTimeline next = timeline;
    CompactAudioLanes(next.audio);
    return FinishAudio(std::move(next));
}

Result<AudioImportOutcome> ImportAudioFile(
    const EditTimeline& timeline,
    const AudioImportRequest& request,
    const std::atomic<bool>* cancelFlag)
{
    if (request.packageDirUtf8.empty()) {
        return Result<AudioImportOutcome>::Failure(ErrorCode::InvalidArgument, "工程目录为空，无法导入音频。");
    }
    if (request.mediaPathUtf8.empty()) {
        return Result<AudioImportOutcome>::Failure(ErrorCode::InvalidArgument, "导入的音频路径为空。");
    }
    std::error_code ec;
    const std::filesystem::path media = PathFromUtf8(request.mediaPathUtf8);
    if (!std::filesystem::exists(media, ec)) {
        return Result<AudioImportOutcome>::Failure(ErrorCode::IoError, "导入的音频不存在：" + request.mediaPathUtf8);
    }
    if (!std::filesystem::is_regular_file(media, ec)) {
        return Result<AudioImportOutcome>::Failure(ErrorCode::IoError, "导入的音频不是文件：" + request.mediaPathUtf8);
    }
    const int64_t total = timeline.Duration100ns();
    if (total <= 0) {
        return Result<AudioImportOutcome>::Failure(ErrorCode::InvalidArgument, "时间线为空，无法放置音频片段。");
    }
    if (request.atTimeline100ns < 0 || request.atTimeline100ns >= total) {
        // Rejected before anything is copied: a clip at/after the timeline end
        // would be trimmed below 1 ms by normalization and vanish silently.
        return Result<AudioImportOutcome>::Failure(
            ErrorCode::InvalidArgument,
            "音频片段起点超出时间线范围（0 ~ " + FormatDuration(static_cast<double>(total) / 1e7) + "）。");
    }

    AudioFileInfo probe = ProbeAudioFileInfo(request.mediaPathUtf8, cancelFlag);
    if (cancelFlag && cancelFlag->load()) {
        return Result<AudioImportOutcome>::Failure(ErrorCode::Cancelled, "导入音频已取消。");
    }
    if (!probe.valid) {
        return Result<AudioImportOutcome>::Failure(
            ErrorCode::InvalidArgument,
            "无法解析音频文件（" + request.mediaPathUtf8 + "）：" +
                (probe.error.empty() ? std::string("未检测到可解码的音频流") : probe.error));
    }
    if (probe.duration100ns <= 0) {
        return Result<AudioImportOutcome>::Failure(ErrorCode::InvalidArgument, "音频文件时长无效（" + request.mediaPathUtf8 + "）。");
    }

    EditTimeline next = timeline;
    AudioFileSource src{};
    src.displayName = request.displayName.empty() ? PathToUtf8(media.stem()) : request.displayName;
    src.originalPath = AbsolutePathUtf8(request.mediaPathUtf8);
    bool copiedNew = false;
    if (request.mode == ImportMediaMode::Copy) {
        auto copied = CopyMediaIntoPackage(request.packageDirUtf8, request.mediaPathUtf8, cancelFlag, &copiedNew,
                                           request.dryRun);
        if (!copied.Ok()) return Result<AudioImportOutcome>::Failure(copied.error);
        src.path = copied.value;
        src.external = false;
    } else {
        src.path = AbsolutePathUtf8(request.mediaPathUtf8);
        src.external = true;
    }
    src.duration100ns = probe.duration100ns;
    src.sampleRate = probe.sampleRate;
    src.channels = probe.channels;
    src.codec = probe.codec;
    src.id = MakeUniqueTimelineId(next, "asrc");

    AudioClip clip{};
    clip.sourceId = src.id;
    clip.kind = request.kind;
    clip.speed = 1.0;
    int64_t in = std::clamp<int64_t>(request.sourceIn100ns, 0, std::max<int64_t>(0, probe.duration100ns - 1));
    int64_t out = request.duration100ns > 0 ? in + request.duration100ns : probe.duration100ns;
    out = std::min(out, probe.duration100ns);
    clip.sourceIn100ns = in;
    clip.sourceOut100ns = std::max(out, in + 1);
    clip.duration100ns = AudioClipDuration100ns(clip);
    clip.start100ns = std::min<int64_t>(std::max<int64_t>(0, request.atTimeline100ns), total - 1);
    clip.lane = request.lane;
    clip.label = request.label.empty() ? src.displayName : request.label;
    clip.id = MakeUniqueTimelineId(next, "aclip");
    const std::string sourceId = src.id;
    const std::string clipId = clip.id;
    const std::string storedPathUtf8 = src.path;
    next.audio.sources.push_back(std::move(src));

    auto added = AddAudioClip(std::move(next), std::move(clip));
    if (!added.Ok()) {
        if (copiedNew) {
            std::error_code rmEc;
            std::filesystem::remove(PathFromUtf8(request.packageDirUtf8) / PathFromUtf8(storedPathUtf8), rmEc);
        }
        return Result<AudioImportOutcome>::Failure(added.error);
    }

    AudioImportOutcome outcome{};
    outcome.timeline = std::move(added.value);
    outcome.storedPathUtf8 = storedPathUtf8;
    outcome.copied = copiedNew;
    outcome.sourceId = sourceId;
    outcome.clipId = clipId;
    outcome.probe = probe;
    return Result<AudioImportOutcome>::Success(std::move(outcome));
}

int64_t VoiceoverLeadTrim100ns(
    const std::vector<float>& peaks,
    int64_t chunk100ns,
    int64_t keepLead100ns,
    float voicedPeak) {
    if (chunk100ns <= 0) return 0;
    size_t first = 0;
    // NaN peaks never count as voiced (the comparison is false for NaN).
    while (first < peaks.size() && !(peaks[first] >= voicedPeak)) ++first;
    if (first >= peaks.size()) return 0;
    const int64_t voiced100ns = static_cast<int64_t>(first) * chunk100ns;
    return std::max<int64_t>(0, voiced100ns - std::max<int64_t>(0, keepLead100ns));
}

Result<AudioImportOutcome> PlaceVoiceoverClip(
    const EditTimeline& timeline,
    const std::string& packageDirUtf8,
    const std::string& wavPathUtf8,
    int64_t start100ns,
    const std::string& label,
    const std::atomic<bool>* cancelFlag)
{
    AudioImportRequest request{};
    request.packageDirUtf8 = packageDirUtf8;
    request.mediaPathUtf8 = wavPathUtf8;
    request.mode = ImportMediaMode::Copy; // files already inside the package are referenced as-is
    request.atTimeline100ns = start100ns;
    request.kind = AudioClipKind::Voiceover;
    request.lane = -1;
    request.label = label;
    return ImportAudioFile(timeline, request, cancelFlag);
}

} // namespace mortalsc
