#include "mortalsc/sound_synth.h"

#include "mortalsc/scene_preset.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mortalsc {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kPeakNormalize = 0.7; // -3.1 dBFS before the category gain

// ---------------------------------------------------------------------------
// Deterministic DSP primitives
// ---------------------------------------------------------------------------

struct XorShift64 {
    uint64_t s = 0x9E3779B97F4A7C15ULL;
    explicit XorShift64(uint64_t seed) : s(seed ? seed : 0x9E3779B97F4A7C15ULL) {}
    uint64_t Next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    // Uniform in [-1, 1)
    double Uniform() { return static_cast<double>(Next() >> 11) * (2.0 / 9007199254740992.0) - 1.0; }
};

struct Lp1 {
    double y = 0.0;
    double Process(double x, double a) {
        y += a * (x - y);
        return y;
    }
};

struct Hp1 {
    double y = 0.0;
    double x1 = 0.0;
    double Process(double x, double a) {
        y = a * (y + x - x1);
        x1 = x;
        return y;
    }
};

// Chamberlin state-variable filter; returns the band-pass output.
struct Svf {
    double low = 0.0;
    double band = 0.0;
    double Process(double x, double fc, double fs, double q) {
        const double f = 2.0 * std::sin(kPi * std::min(fc, fs * 0.24) / fs);
        const double damp = (q > 1e-6) ? (1.0 / q) : 1e6;
        const double high = x - low - damp * band;
        band += f * high;
        low += f * band;
        return band;
    }
};

double CoefFromTau(double tauSec, double sampleRate) {
    if (tauSec <= 0.0) return 1.0;
    return 1.0 - std::exp(-1.0 / (tauSec * sampleRate));
}

// ---------------------------------------------------------------------------
// Sound recipes
// ---------------------------------------------------------------------------

struct NoisePart {
    bool enabled = false;
    double gain = 0.0;
    double fc = 1000.0;      // Hz (times pitch)
    double q = 1.0;          // > 0: band-pass, < 0: high-pass with |fc|
    double tauMs = 20.0;     // exponential decay
    double attackMs = 0.3;   // linear attack
    double delayMs = 0.0;    // onset delay
};

struct TonePart {
    bool enabled = false;
    double gain = 0.0;
    double hz = 200.0;       // start frequency (times pitch)
    double glide = 0.75;     // end / start frequency ratio over the decay
    double tauMs = 30.0;
    double attackMs = 0.3;
    double delayMs = 0.0;
};

struct Recipe {
    double durationMs = 100.0;
    NoisePart noise{};
    TonePart tone{};
    TonePart ding{};
};

Recipe TypingRecipe(int variant) {
    Recipe r{};
    switch (variant) {
        case 1: // Membrane
            r.durationMs = 130.0;
            r.noise = {true, 0.50, 1100.0, 1.2, 6.0, 0.5, 0.0};
            r.tone = {true, 0.90, 160.0, 0.72, 38.0, 0.3, 0.0};
            break;
        case 2: // Soft
            r.durationMs = 170.0;
            r.noise = {true, 0.60, 600.0, 0.9, 65.0, 3.0, 0.0};
            r.tone = {true, 0.80, 140.0, 0.80, 50.0, 3.0, 0.0};
            break;
        case 3: // Typewriter
            r.durationMs = 200.0;
            r.noise = {true, 0.60, 3200.0, 1.5, 14.0, 0.3, 0.0};
            r.noise.enabled = true;
            r.tone = {true, 0.80, 190.0, 0.75, 18.0, 0.3, 0.0};
            r.ding = {true, 0.35, 2450.0, 1.0, 70.0, 1.0, 12.0};
            break;
        default: // Mechanical
            r.durationMs = 90.0;
            r.noise = {true, 0.90, -2500.0, 0.0, 2.5, 0.2, 0.0}; // high-passed click
            r.tone = {true, 0.90, 210.0, 0.75, 22.0, 0.2, 0.0};
            // body noise band
            r.ding = {false, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0};
            break;
    }
    return r;
}

Recipe ClickRecipe(int variant) {
    Recipe r{};
    switch (variant) {
        case 1: // Soft
            r.durationMs = 70.0;
            r.noise = {true, 0.90, 1800.0, 1.5, 18.0, 0.4, 0.0};
            r.tone = {true, 0.50, 300.0, 0.85, 14.0, 0.3, 0.0};
            break;
        case 2: // Deep
            r.durationMs = 100.0;
            r.noise = {true, 0.50, -2200.0, 0.0, 2.0, 0.2, 0.0};
            r.tone = {true, 1.00, 180.0, 0.67, 48.0, 0.3, 0.0};
            break;
        default: // Crisp
            r.durationMs = 45.0;
            r.noise = {true, 1.00, 3800.0, 8.0, 14.0, 0.2, 0.0};
            r.tone = {false, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0};
            break;
    }
    return r;
}

double Envelope(double t, double attackSec, double tauSec) {
    if (t < 0.0) return 0.0;
    double env = std::exp(-t / std::max(1e-6, tauSec));
    if (attackSec > 0.0 && t < attackSec) env *= t / attackSec;
    return env;
}

// Renders the recipe into a mono double buffer (un-normalized).
std::vector<double> RenderRecipeMono(const Recipe& r, double pitch, double fs, uint64_t seed) {
    const uint32_t frames = static_cast<uint32_t>(std::llround(r.durationMs * 1e-3 * fs));
    std::vector<double> out(frames, 0.0);
    XorShift64 rng(seed);
    Hp1 hpL, hpR;
    Svf bpL, bpR;
    Lp1 lpL, lpR;
    double tonePhase = 0.0;
    double dingPhase = 0.0;
    // A negative cut-off (or a negative Q) selects the high-pass branch; the
    // magnitude is the cut-off frequency.
    const bool noiseHighPass = r.noise.q < 0.0 || r.noise.fc < 0.0;
    const double noiseFc = std::fabs(r.noise.fc) * pitch;
    const double nA = CoefFromTau(1.0 / (2.0 * kPi * std::max(50.0, noiseFc)), fs);
    const double dA = CoefFromTau(1.0 / (2.0 * kPi * std::max(50.0, std::fabs(r.ding.hz) * pitch)), fs);
    for (uint32_t n = 0; n < frames; ++n) {
        const double t = static_cast<double>(n) / fs;
        double v = 0.0;
        if (r.noise.enabled) {
            const double tn = t - r.noise.delayMs * 1e-3;
            const double env = Envelope(tn, r.noise.attackMs * 1e-3, r.noise.tauMs * 1e-3);
            if (env > 0.0) {
                const double white = rng.Uniform();
                double filtered;
                if (noiseHighPass) {
                    filtered = hpL.Process(white, nA);
                } else {
                    filtered = bpL.Process(white, noiseFc, fs, r.noise.q);
                }
                v += r.noise.gain * env * filtered;
            } else {
                rng.Next();
            }
        }
        if (r.tone.enabled) {
            const double tt = t - r.tone.delayMs * 1e-3;
            const double env = Envelope(tt, r.tone.attackMs * 1e-3, r.tone.tauMs * 1e-3);
            if (env > 0.0) {
                const double f = r.tone.hz * pitch * (r.tone.glide + (1.0 - r.tone.glide) * env);
                tonePhase += 2.0 * kPi * f / fs;
                if (tonePhase > 2.0 * kPi) tonePhase -= 2.0 * kPi;
                v += r.tone.gain * env * std::sin(tonePhase);
            }
        }
        if (r.ding.enabled) {
            const double td = t - r.ding.delayMs * 1e-3;
            const double env = Envelope(td, r.ding.attackMs * 1e-3, r.ding.tauMs * 1e-3);
            if (env > 0.0) {
                const double f = r.ding.hz * pitch;
                dingPhase += 2.0 * kPi * f / fs;
                if (dingPhase > 2.0 * kPi) dingPhase -= 2.0 * kPi;
                v += r.ding.gain * env * std::sin(dingPhase);
            }
        }
        out[n] = v;
    }
    (void)hpR; (void)bpR; (void)lpR; (void)dA;
    return out;
}

// Whoosh: band-passed noise with a swept center and a bell envelope.
struct WhooshParams {
    double durationMs = 750.0;
    double fcLow = 350.0;
    double fcPeak = 2800.0;
    double q = 1.4;
    double envPow = 2.0;     // sin(pi u)^envPow
    double rumbleGain = 0.0; // low rumble layer
    double rumbleFc = 140.0;
    double hitGain = 0.0;    // low thock at the sweep peak
    double hitHz = 90.0;
    double hitTauMs = 60.0;
    double panDepth = 0.45;  // L -> R sweep amount
};

WhooshParams WhooshRecipe(int variant) {
    WhooshParams p{};
    if (variant == 1) { // Cinematic
        p.durationMs = 950.0;
        p.fcLow = 120.0;
        p.fcPeak = 1300.0;
        p.q = 2.2;
        p.envPow = 1.5;
        p.rumbleGain = 0.6;
        p.hitGain = 0.7;
        p.panDepth = 0.0;
    }
    return p;
}

void RenderWhoosh(const WhooshParams& p, double pitch, double fs, uint64_t seed,
                  std::vector<double>& outL, std::vector<double>& outR) {
    const uint32_t frames = static_cast<uint32_t>(std::llround(p.durationMs * 1e-3 * fs));
    outL.assign(frames, 0.0);
    outR.assign(frames, 0.0);
    XorShift64 rngL(seed);
    XorShift64 rngR(seed ^ 0xD1B54A32D192ED03ULL);
    Svf bpL, bpR;
    Lp1 lpL, lpR;
    double hitPhase = 0.0;
    const double rA = CoefFromTau(1.0 / (2.0 * kPi * p.rumbleFc), fs);
    for (uint32_t n = 0; n < frames; ++n) {
        const double u = frames > 1 ? static_cast<double>(n) / static_cast<double>(frames - 1) : 0.0;
        const double bell = std::sin(kPi * u);
        const double env = std::pow(std::max(0.0, bell), p.envPow);
        const double sweep = std::sin(kPi * u);
        const double fc = (p.fcLow + (p.fcPeak - p.fcLow) * sweep * sweep) * pitch;
        const double fl = bpL.Process(rngL.Uniform(), fc, fs, p.q);
        const double fr = bpR.Process(rngR.Uniform(), fc, fs, p.q);
        const double common = 0.35 * (fl + fr);
        double l = env * ((1.0 - p.panDepth * 0.5) * fl + p.panDepth * 0.5 * fr + common);
        double r = env * ((1.0 - p.panDepth * 0.5) * fr + p.panDepth * 0.5 * fl + common);
        if (p.rumbleGain > 0.0) {
            const double rumbleEnv = bell * bell;
            l += p.rumbleGain * rumbleEnv * lpL.Process(rngL.Uniform(), rA);
            r += p.rumbleGain * rumbleEnv * lpR.Process(rngR.Uniform(), rA);
        }
        if (p.hitGain > 0.0) {
            const double th = (u - 0.5) * p.durationMs * 1e-3;
            const double envH = Envelope(th, 0.5e-3, p.hitTauMs * 1e-3);
            if (envH > 0.0) {
                const double f = p.hitHz * pitch;
                hitPhase += 2.0 * kPi * f / fs;
                if (hitPhase > 2.0 * kPi) hitPhase -= 2.0 * kPi;
                const double hit = p.hitGain * envH * std::sin(hitPhase);
                l += hit;
                r += hit;
            }
        }
        outL[n] = l;
        outR[n] = r;
    }
}

void FinishToPcm(std::vector<double>& l, std::vector<double>& r, uint32_t sampleRate, SynthSound& out) {
    const size_t frames = std::min(l.size(), r.size());
    double peak = 0.0;
    for (size_t n = 0; n < frames; ++n) {
        peak = std::max(peak, std::fabs(l[n]));
        peak = std::max(peak, std::fabs(r[n]));
    }
    const double scale = peak > 1e-9 ? (kPeakNormalize / peak) : 0.0;
    const uint32_t fadeFrames = static_cast<uint32_t>(std::min<size_t>(frames, static_cast<size_t>(std::llround(0.005 * sampleRate))));
    out.pcm.assign(frames * 2, 0);
    out.frames = static_cast<uint32_t>(frames);
    for (size_t n = 0; n < frames; ++n) {
        double fade = 1.0;
        if (n + fadeFrames >= frames && fadeFrames > 0) {
            fade = static_cast<double>(frames - 1 - n) / static_cast<double>(fadeFrames);
        }
        const double lv = l[n] * scale * fade;
        const double rv = r[n] * scale * fade;
        out.pcm[n * 2] = static_cast<int16_t>(std::clamp<long>(std::lround(lv * 32767.0), -32768, 32767));
        out.pcm[n * 2 + 1] = static_cast<int16_t>(std::clamp<long>(std::lround(rv * 32767.0), -32768, 32767));
    }
}

double DurationMsOf(SynthSoundKind kind, int variant) {
    switch (kind) {
        case SynthSoundKind::Typing: return TypingRecipe(variant).durationMs;
        case SynthSoundKind::Click: return ClickRecipe(variant).durationMs;
        case SynthSoundKind::Whoosh: break;
    }
    return WhooshRecipe(variant).durationMs;
}

} // namespace

// ---------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------

const char* ToString(SynthTypingSound v) noexcept {
    switch (v) {
        case SynthTypingSound::Mechanical: return "mechanical";
        case SynthTypingSound::Membrane: return "membrane";
        case SynthTypingSound::Soft: return "soft";
        case SynthTypingSound::Typewriter: return "typewriter";
    }
    return "mechanical";
}

const char* ToString(SynthClickSound v) noexcept {
    switch (v) {
        case SynthClickSound::Crisp: return "crisp";
        case SynthClickSound::Soft: return "soft";
        case SynthClickSound::Deep: return "deep";
    }
    return "crisp";
}

const char* ToString(SynthWhooshSound v) noexcept {
    return v == SynthWhooshSound::Cinematic ? "cinematic" : "airy";
}

bool ParseSynthTypingSound(const std::string& text, SynthTypingSound& out) noexcept {
    if (text == "mechanical") { out = SynthTypingSound::Mechanical; return true; }
    if (text == "membrane") { out = SynthTypingSound::Membrane; return true; }
    if (text == "soft") { out = SynthTypingSound::Soft; return true; }
    if (text == "typewriter") { out = SynthTypingSound::Typewriter; return true; }
    return false;
}

bool ParseSynthClickSound(const std::string& text, SynthClickSound& out) noexcept {
    if (text == "crisp") { out = SynthClickSound::Crisp; return true; }
    if (text == "soft") { out = SynthClickSound::Soft; return true; }
    if (text == "deep") { out = SynthClickSound::Deep; return true; }
    return false;
}

bool ParseSynthWhooshSound(const std::string& text, SynthWhooshSound& out) noexcept {
    if (text == "airy") { out = SynthWhooshSound::Airy; return true; }
    if (text == "cinematic") { out = SynthWhooshSound::Cinematic; return true; }
    return false;
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

bool operator==(const SoundSynthSettings& a, const SoundSynthSettings& b) noexcept {
    return a.enabled == b.enabled && a.typingEnabled == b.typingEnabled && a.clickEnabled == b.clickEnabled &&
           a.whooshEnabled == b.whooshEnabled && a.typingSound == b.typingSound && a.clickSound == b.clickSound &&
           a.whooshSound == b.whooshSound && a.typingGainDb == b.typingGainDb && a.clickGainDb == b.clickGainDb &&
           a.whooshGainDb == b.whooshGainDb && a.pitch == b.pitch && a.typingMinGapMs == b.typingMinGapMs;
}

bool operator!=(const SoundSynthSettings& a, const SoundSynthSettings& b) noexcept { return !(a == b); }

bool IsSoundSynthIdentity(const SoundSynthSettings& s) noexcept {
    return s == SoundSynthSettings{};
}

ErrorInfo ValidateSoundSynthSettings(const SoundSynthSettings& s) {
    auto inRange = [](double v, double lo, double hi) { return std::isfinite(v) && v >= lo && v <= hi; };
    if (!inRange(s.typingGainDb, kSynthGainMinDb, kSynthGainMaxDb)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "打字音效音量必须在 [-60, 6] dB 范围内。");
    }
    if (!inRange(s.clickGainDb, kSynthGainMinDb, kSynthGainMaxDb)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "鼠标点击音效音量必须在 [-60, 6] dB 范围内。");
    }
    if (!inRange(s.whooshGainDb, kSynthGainMinDb, kSynthGainMaxDb)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "缩放呼啸音效音量必须在 [-60, 6] dB 范围内。");
    }
    if (!inRange(s.pitch, kSynthPitchMin, kSynthPitchMax)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "音效音调必须在 [0.5, 2.0] 范围内。");
    }
    if (!inRange(s.typingMinGapMs, kSynthTypingGapMinMs, kSynthTypingGapMaxMs)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "打字音效最小间隔必须在 [0, 1000] ms 范围内。");
    }
    if (static_cast<int>(s.typingSound) < 0 || static_cast<int>(s.typingSound) >= kSynthTypingSoundCount ||
        static_cast<int>(s.clickSound) < 0 || static_cast<int>(s.clickSound) >= kSynthClickSoundCount ||
        static_cast<int>(s.whooshSound) < 0 || static_cast<int>(s.whooshSound) >= kSynthWhooshSoundCount) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "音效变体无效。");
    }
    return ErrorInfo::Success();
}

JsonValue SoundSynthSettingsToJson(const SoundSynthSettings& s) {
    JsonValue o = JsonValue::MakeObject();
    o["enabled"] = JsonValue::MakeBool(s.enabled);
    o["typingEnabled"] = JsonValue::MakeBool(s.typingEnabled);
    o["clickEnabled"] = JsonValue::MakeBool(s.clickEnabled);
    o["whooshEnabled"] = JsonValue::MakeBool(s.whooshEnabled);
    o["typingSound"] = JsonValue::MakeString(ToString(s.typingSound));
    o["clickSound"] = JsonValue::MakeString(ToString(s.clickSound));
    o["whooshSound"] = JsonValue::MakeString(ToString(s.whooshSound));
    o["typingGainDb"] = JsonValue::MakeNumber(s.typingGainDb);
    o["clickGainDb"] = JsonValue::MakeNumber(s.clickGainDb);
    o["whooshGainDb"] = JsonValue::MakeNumber(s.whooshGainDb);
    o["pitch"] = JsonValue::MakeNumber(s.pitch);
    o["typingMinGapMs"] = JsonValue::MakeNumber(s.typingMinGapMs);
    return o;
}

ErrorInfo ParseSoundSynthSettingsJson(const JsonValue& obj, SoundSynthSettings& out) {
    if (!obj.IsObject()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "soundSynth 必须为对象。");
    }
    SoundSynthSettings s{};
    auto readBool = [&](const char* key, bool& dst) -> ErrorInfo {
        const JsonValue* v = obj.Find(key);
        if (!v) return ErrorInfo::Success();
        if (!v->IsBool()) return ErrorInfo::Make(ErrorCode::InvalidArgument, std::string("字段 '") + key + "' 必须为布尔值。");
        dst = v->boolVal;
        return ErrorInfo::Success();
    };
    auto readNum = [&](const char* key, double& dst) -> ErrorInfo {
        const JsonValue* v = obj.Find(key);
        if (!v) return ErrorInfo::Success();
        if (!v->IsNumber() || !std::isfinite(v->numberVal)) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, std::string("字段 '") + key + "' 必须为有限数值。");
        }
        dst = v->numberVal;
        return ErrorInfo::Success();
    };
    auto readEnumStr = [&](const char* key, const char** names, int count, int& dst) -> ErrorInfo {
        const JsonValue* v = obj.Find(key);
        if (!v) return ErrorInfo::Success();
        if (!v->IsString()) return ErrorInfo::Make(ErrorCode::InvalidArgument, std::string("字段 '") + key + "' 必须为字符串。");
        for (int i = 0; i < count; ++i) {
            if (v->stringVal == names[i]) { dst = i; return ErrorInfo::Success(); }
        }
        return ErrorInfo::Make(ErrorCode::InvalidArgument, std::string("字段 '") + key + "' 枚举值无效：" + v->stringVal);
    };
    ErrorInfo err;
    if (!(err = readBool("enabled", s.enabled)).Ok()) return err;
    if (!(err = readBool("typingEnabled", s.typingEnabled)).Ok()) return err;
    if (!(err = readBool("clickEnabled", s.clickEnabled)).Ok()) return err;
    if (!(err = readBool("whooshEnabled", s.whooshEnabled)).Ok()) return err;
    {
        const char* names[] = {"mechanical", "membrane", "soft", "typewriter"};
        int v = 0;
        if (!(err = readEnumStr("typingSound", names, 4, v)).Ok()) return err;
        s.typingSound = static_cast<SynthTypingSound>(v);
    }
    {
        const char* names[] = {"crisp", "soft", "deep"};
        int v = 0;
        if (!(err = readEnumStr("clickSound", names, 3, v)).Ok()) return err;
        s.clickSound = static_cast<SynthClickSound>(v);
    }
    {
        const char* names[] = {"airy", "cinematic"};
        int v = 0;
        if (!(err = readEnumStr("whooshSound", names, 2, v)).Ok()) return err;
        s.whooshSound = static_cast<SynthWhooshSound>(v);
    }
    if (!(err = readNum("typingGainDb", s.typingGainDb)).Ok()) return err;
    if (!(err = readNum("clickGainDb", s.clickGainDb)).Ok()) return err;
    if (!(err = readNum("whooshGainDb", s.whooshGainDb)).Ok()) return err;
    if (!(err = readNum("pitch", s.pitch)).Ok()) return err;
    if (!(err = readNum("typingMinGapMs", s.typingMinGapMs)).Ok()) return err;
    err = ValidateSoundSynthSettings(s);
    if (!err.Ok()) return err;
    out = s;
    return ErrorInfo::Success();
}

void ApplySoundSynthToPreset(ScenePreset& preset, const SoundSynthSettings& s) {
    if (preset.extensions.type != JsonValue::Type::Object) preset.extensions = JsonValue::MakeObject();
    preset.extensions.objectVal["soundSynth"] = SoundSynthSettingsToJson(s);
}

bool SoundSynthFromPreset(const ScenePreset& preset, SoundSynthSettings& out) {
    const JsonValue* v = preset.extensions.Find("soundSynth");
    if (!v) return false;
    SoundSynthSettings s{};
    if (!ParseSoundSynthSettingsJson(*v, s).Ok()) return false;
    out = s;
    return true;
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

int SynthVariantCount(SynthSoundKind kind) noexcept {
    switch (kind) {
        case SynthSoundKind::Typing: return kSynthTypingSoundCount;
        case SynthSoundKind::Click: return kSynthClickSoundCount;
        case SynthSoundKind::Whoosh: break;
    }
    return kSynthWhooshSoundCount;
}

const char* ToString(SynthSoundKind v) noexcept {
    switch (v) {
        case SynthSoundKind::Typing: return "typing";
        case SynthSoundKind::Click: return "click";
        case SynthSoundKind::Whoosh: return "whoosh";
    }
    return "typing";
}

bool ParseSynthSoundKind(const std::string& text, SynthSoundKind& out) noexcept {
    if (text == "typing" || text == "key") { out = SynthSoundKind::Typing; return true; }
    if (text == "click") { out = SynthSoundKind::Click; return true; }
    if (text == "whoosh" || text == "zoom") { out = SynthSoundKind::Whoosh; return true; }
    return false;
}

// Name of variant `index` of a kind (the settings enum name of that category).
const char* SynthVariantName(SynthSoundKind kind, int index) noexcept {
    switch (kind) {
        case SynthSoundKind::Typing:
            return ToString(static_cast<SynthTypingSound>(index >= 0 && index < kSynthTypingSoundCount ? index : 0));
        case SynthSoundKind::Click:
            return ToString(static_cast<SynthClickSound>(index >= 0 && index < kSynthClickSoundCount ? index : 0));
        case SynthSoundKind::Whoosh:
            break;
    }
    return ToString(static_cast<SynthWhooshSound>(index == static_cast<int>(SynthWhooshSound::Cinematic) ? 1 : 0));
}

double SynthSoundDurationMs(SynthSoundKind kind, int variant) noexcept {
    return DurationMsOf(kind, std::clamp(variant, 0, SynthVariantCount(kind) - 1));
}

int64_t SynthSound::Duration100ns() const noexcept {
    return static_cast<int64_t>(static_cast<double>(frames) * 1e7 / 48000.0);
}

SynthSound RenderSynthSound(SynthSoundKind kind, int variant, double pitch, uint32_t sampleRate) {
    SynthSound out{};
    if (sampleRate < 8000 || sampleRate > 192000) sampleRate = 48000;
    if (!std::isfinite(pitch)) pitch = 1.0;
    pitch = std::clamp(pitch, 0.1, 4.0);
    const int v = std::clamp(variant, 0, SynthVariantCount(kind) - 1);
    const uint64_t seed = 0xC0FFEE11ULL + (static_cast<uint64_t>(static_cast<int>(kind)) * 1000ULL) + static_cast<uint64_t>(v);
    std::vector<double> l, r;
    switch (kind) {
        case SynthSoundKind::Typing: {
            l = RenderRecipeMono(TypingRecipe(v), pitch, sampleRate, seed);
            r = l;
            // Mechanical / Typewriter: add a second, band-limited noise body for texture.
            if (v == 0 || v == 3) {
                Recipe body{};
                body.durationMs = DurationMsOf(kind, v);
                body.noise = v == 0 ? NoisePart{true, 0.55, 2600.0, 1.2, 22.0, 0.3, 0.0}
                                    : NoisePart{true, 0.35, 1500.0, 1.0, 30.0, 0.3, 0.0};
                const std::vector<double> b = RenderRecipeMono(body, pitch, sampleRate, seed ^ 0xABCDEF01ULL);
                for (size_t n = 0; n < l.size(); ++n) l[n] += b[n];
                r = l;
            }
            break;
        }
        case SynthSoundKind::Click: {
            l = RenderRecipeMono(ClickRecipe(v), pitch, sampleRate, seed);
            r = l;
            if (v == 2) { // Deep: low body noise
                Recipe body{};
                body.durationMs = DurationMsOf(kind, v);
                body.noise = NoisePart{true, 0.30, 400.0, 1.0, 30.0, 0.5, 0.0};
                const std::vector<double> b = RenderRecipeMono(body, pitch, sampleRate, seed ^ 0xABCDEF01ULL);
                for (size_t n = 0; n < l.size(); ++n) l[n] += b[n];
                r = l;
            }
            break;
        }
        case SynthSoundKind::Whoosh:
            RenderWhoosh(WhooshRecipe(v), pitch, sampleRate, seed, l, r);
            break;
    }
    FinishToPcm(l, r, sampleRate, out);
    return out;
}

// ---------------------------------------------------------------------------
// Event alignment
// ---------------------------------------------------------------------------

std::vector<SynthEvent> BuildSynthEvents(const SoundSynthSettings& settings, const SynthEventInputs& in) {
    std::vector<SynthEvent> events;
    if (!settings.enabled) return events;
    const double lim = in.timelineDuration100ns > 0 ? static_cast<double>(in.timelineDuration100ns) : -1.0;
    auto push = [&](SynthSoundKind kind, int variant, double gainDb, int index) {
        const double jitterCycle[] = {0.0, 0.04, -0.03, 0.02, -0.04, 0.01, 0.03, -0.01, -0.02};
        const double j = jitterCycle[static_cast<size_t>(index) % 9];
        SynthEvent ev{};
        ev.kind = kind;
        ev.variant = variant;
        ev.gainDb = gainDb;
        ev.pitch = std::clamp(settings.pitch * (1.0 + j), 0.1, 4.0);
        ev.duration100ns = static_cast<int64_t>(std::llround(DurationMsOf(kind, variant) * 1e4));
        events.push_back(ev);
        return events.size() - 1;
    };
    if (settings.typingEnabled && in.keyEvents) {
        int64_t lastMs = -1'000'000'000'000'000LL;
        size_t idx = 0;
        for (const KeyEventRecord& k : *in.keyEvents) {
            const int64_t ms = k.tMs;
            const double t100ns = static_cast<double>(ms) * 10000.0;
            if (lim >= 0.0 && t100ns >= lim) break;
            if (ms - lastMs < static_cast<int64_t>(std::llround(settings.typingMinGapMs))) continue;
            lastMs = ms;
            const size_t n = push(SynthSoundKind::Typing, static_cast<int>(settings.typingSound), settings.typingGainDb, static_cast<int>(idx));
            events[n].time100ns = static_cast<int64_t>(t100ns);
            ++idx;
        }
    }
    if (settings.clickEnabled && in.mouseEvents) {
        size_t idx = 0;
        for (const MouseEventRecord& m : *in.mouseEvents) {
            if (m.type != "down") continue;
            const double t100ns = static_cast<double>(m.tMs) * 10000.0;
            if (lim >= 0.0 && t100ns >= lim) break;
            const size_t n = push(SynthSoundKind::Click, static_cast<int>(settings.clickSound), settings.clickGainDb, static_cast<int>(idx));
            events[n].time100ns = static_cast<int64_t>(t100ns);
            ++idx;
        }
    }
    if (settings.whooshEnabled && in.zoomIntervals) {
        size_t idx = 0;
        for (const auto& z : *in.zoomIntervals) {
            if (z.second <= z.first) continue;
            if (lim >= 0.0 && static_cast<double>(z.first) >= lim) continue;
            const size_t n = push(SynthSoundKind::Whoosh, static_cast<int>(settings.whooshSound), settings.whooshGainDb, static_cast<int>(idx));
            events[n].time100ns = z.first;
            ++idx;
        }
    }
    std::stable_sort(events.begin(), events.end(), [](const SynthEvent& a, const SynthEvent& b) { return a.time100ns < b.time100ns; });
    return events;
}

SynthSound RenderSynthEventTrack(const std::vector<SynthEvent>& events, int64_t duration100ns, uint32_t sampleRate) {
    SynthSound out{};
    if (sampleRate < 8000 || sampleRate > 192000) sampleRate = 48000;
    const int64_t total = std::max<int64_t>(0, duration100ns);
    const uint64_t frames = static_cast<uint64_t>(std::llround(static_cast<double>(total) * sampleRate / 1e7));
    std::vector<double> acc(frames * 2, 0.0);
    for (const SynthEvent& ev : events) {
        if (ev.time100ns < 0) continue;
        const SynthSound s = RenderSynthSound(ev.kind, ev.variant, ev.pitch, sampleRate);
        const double gain = std::pow(10.0, ev.gainDb / 20.0);
        const uint64_t start = static_cast<uint64_t>(std::llround(static_cast<double>(ev.time100ns) * sampleRate / 1e7));
        if (start >= frames) continue;
        const uint64_t n = std::min<uint64_t>(s.frames, frames - start);
        for (uint64_t i = 0; i < n; ++i) {
            acc[(start + i) * 2] += static_cast<double>(s.pcm[i * 2]) * gain;
            acc[(start + i) * 2 + 1] += static_cast<double>(s.pcm[i * 2 + 1]) * gain;
        }
    }
    out.pcm.assign(static_cast<size_t>(frames) * 2, 0);
    out.frames = static_cast<uint32_t>(frames);
    for (uint64_t i = 0; i < frames; ++i) {
        out.pcm[i * 2] = static_cast<int16_t>(std::clamp<long>(std::lround(acc[i * 2]), -32768, 32767));
        out.pcm[i * 2 + 1] = static_cast<int16_t>(std::clamp<long>(std::lround(acc[i * 2 + 1]), -32768, 32767));
    }
    return out;
}

} // namespace mortalsc
