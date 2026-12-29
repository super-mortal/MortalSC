#include "mortalsc/subtitle_track.h"

#include "mortalsc/acoustic_pause.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/edit_timeline.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

constexpr int64_t kHnsPerMs = 10'000LL;
constexpr int64_t kHnsPerSec = 10'000'000LL;
constexpr size_t kPrimaryOverlongUnits = 36;    // ~18 CJK chars or 36 Latin chars
constexpr size_t kSecondaryOverlongUnits = 64;  // ~64 Latin chars

std::string LowerAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string TrimWhitespace(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

bool IsHexDigit(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// Decodes one UTF-8 codepoint starting at pos, advances pos, returns codepoint.
uint32_t NextUtf8Codepoint(const std::string& s, size_t& pos) noexcept {
    if (pos >= s.size()) return 0;
    const unsigned char c0 = static_cast<unsigned char>(s[pos]);
    if (c0 < 0x80) {
        pos += 1;
        return c0;
    }
    if ((c0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
        const uint32_t cp = ((c0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3Fu);
        pos += 2;
        return cp;
    }
    if ((c0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        const uint32_t cp = ((c0 & 0x0Fu) << 12) |
                            ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 6) |
                            (static_cast<unsigned char>(s[pos + 2]) & 0x3Fu);
        pos += 3;
        return cp;
    }
    if ((c0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        const uint32_t cp = ((c0 & 0x07u) << 18) |
                            ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 12) |
                            ((static_cast<unsigned char>(s[pos + 2]) & 0x3Fu) << 6) |
                            (static_cast<unsigned char>(s[pos + 3]) & 0x3Fu);
        pos += 4;
        return cp;
    }
    pos += 1;
    return c0;
}

bool IsWideCjkCodepoint(uint32_t cp) noexcept {
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x3000 && cp <= 0x303F) ||
           (cp >= 0xFF00 && cp <= 0xFFEF) ||
           (cp >= 0xAC00 && cp <= 0xD7AF);
}

size_t VisualWidthUnits(const std::string& utf8) noexcept {
    size_t pos = 0;
    size_t units = 0;
    while (pos < utf8.size()) {
        const uint32_t cp = NextUtf8Codepoint(utf8, pos);
        if (cp == '\r' || cp == '\n') continue;
        units += IsWideCjkCodepoint(cp) ? 2u : 1u;
    }
    return units;
}

bool IsBreakPunctuation(uint32_t cp) noexcept {
    switch (cp) {
        case ',': case '.': case ';': case ':': case '!': case '?':
        case 0xFF0C: // ，
        case 0x3002: // 。
        case 0xFF1B: // ；
        case 0xFF1A: // ：
        case 0xFF01: // ！
        case 0xFF1F: // ？
        case 0x3001: // 、
            return true;
        default:
            return false;
    }
}

bool HasAbnormalPunctuation(const std::string& text) noexcept {
    if (text.empty()) return false;
    size_t pos = 0;
    std::vector<uint32_t> cps;
    while (pos < text.size()) cps.push_back(NextUtf8Codepoint(text, pos));
    if (cps.empty()) return false;

    // Leading sentence-ending punctuation
    if (IsBreakPunctuation(cps.front())) return true;

    int parenDepth = 0;
    int cnParenDepth = 0;
    for (size_t i = 0; i < cps.size(); ++i) {
        const uint32_t c = cps[i];
        if (c == '(') ++parenDepth;
        else if (c == ')') --parenDepth;
        else if (c == 0xFF08) ++cnParenDepth; // （
        else if (c == 0xFF09) --cnParenDepth; // ）
        if (parenDepth < 0 || cnParenDepth < 0) return true;

        // Repeated punctuation like "，，", "。。", "!!", "??" (excluding ellipsis "..." / "……")
        if (i + 1 < cps.size() && IsBreakPunctuation(c) && cps[i + 1] == c) {
            if (c != '.' && c != 0x2026) {
                return true;
            }
        }
    }
    if (parenDepth != 0 || cnParenDepth != 0) return true;
    return false;
}

std::string MakeUniqueSubtitleId(const EditTimeline& tl) {
    std::set<std::string> used;
    for (const auto& c : tl.clips) used.insert(c.id);
    for (const auto& s : tl.sources) used.insert(s.id);
    for (const auto& m : tl.markers) used.insert(m.id);
    for (const auto& z : tl.motion.zooms) used.insert(z.id);
    for (const auto& d : tl.motion.clips3d) used.insert(d.id);
    for (const auto& cm : tl.scene.cameraMotions) used.insert(cm.id);
    for (const auto& q : tl.subtitles.cues) used.insert(q.id);
    for (size_t i = 1;; ++i) {
        std::string cand = "sub-" + std::to_string(i);
        if (used.find(cand) == used.end()) return cand;
    }
}

bool ParseSrtTimestamp100ns(const std::string& raw, int64_t& out100ns) noexcept {
    const std::string s = TrimWhitespace(raw);
    int hh = 0, mm = 0, ss = 0, ms = 0;
    char sep1 = 0, sep2 = 0, sep3 = 0;
    int consumed = 0;
    if (std::sscanf(s.c_str(), "%d%c%d%c%d%c%d%n", &hh, &sep1, &mm, &sep2, &ss, &sep3, &ms, &consumed) != 7) {
        return false;
    }
    if (consumed != static_cast<int>(s.size())) return false;
    if (sep1 != ':' || sep2 != ':' || (sep3 != ',' && sep3 != '.')) return false;
    if (hh < 0 || mm < 0 || mm >= 60 || ss < 0 || ss >= 60 || ms < 0 || ms > 999) return false;
    const int64_t totalMs = (static_cast<int64_t>(hh) * 3600LL + static_cast<int64_t>(mm) * 60LL + ss) * 1000LL + ms;
    out100ns = totalMs * kHnsPerMs;
    return true;
}

std::string FormatSrtTimestamp100ns(int64_t time100ns) {
    if (time100ns < 0) time100ns = 0;
    const int64_t totalMs = (time100ns + kHnsPerMs / 2) / kHnsPerMs;
    const int64_t hh = totalMs / 3'600'000LL;
    const int64_t mm = (totalMs % 3'600'000LL) / 60'000LL;
    const int64_t ss = (totalMs % 60'000LL) / 1'000LL;
    const int64_t ms = totalMs % 1'000LL;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld,%03lld",
        static_cast<long long>(hh), static_cast<long long>(mm), static_cast<long long>(ss), static_cast<long long>(ms));
    return std::string(buf);
}

// Finds best byte split offset near the midpoint of UTF-8 text (preferring punctuation, then space, then codepoint midpoint).
size_t FindNaturalSplitByteOffset(const std::string& text) {
    if (text.empty()) return 0;
    struct CpPos {
        size_t byteStart;
        size_t byteEnd;
        uint32_t cp;
        size_t cumUnits;
    };
    std::vector<CpPos> items;
    size_t pos = 0;
    size_t units = 0;
    while (pos < text.size()) {
        const size_t b0 = pos;
        const uint32_t cp = NextUtf8Codepoint(text, pos);
        units += IsWideCjkCodepoint(cp) ? 2u : 1u;
        items.push_back({b0, pos, cp, units});
    }
    if (items.size() < 2) return 0;
    const double halfUnits = static_cast<double>(units) * 0.5;

    // 1. Prefer break punctuation in middle 25%..75% band.
    int bestPunct = -1;
    double bestPunctDist = 1e9;
    for (size_t i = 0; i + 1 < items.size(); ++i) {
        if (!IsBreakPunctuation(items[i].cp)) continue;
        const double frac = static_cast<double>(items[i].cumUnits) / static_cast<double>(std::max<size_t>(1, units));
        if (frac < 0.20 || frac > 0.80) continue;
        const double dist = std::abs(static_cast<double>(items[i].cumUnits) - halfUnits);
        if (dist < bestPunctDist) {
            bestPunctDist = dist;
            bestPunct = static_cast<int>(i);
        }
    }
    if (bestPunct >= 0) {
        return items[static_cast<size_t>(bestPunct)].byteEnd;
    }

    // 2. Prefer ASCII whitespace in middle 25%..75% band.
    int bestSpace = -1;
    double bestSpaceDist = 1e9;
    for (size_t i = 0; i + 1 < items.size(); ++i) {
        if (items[i].cp != ' ' && items[i].cp != '\t') continue;
        const double frac = static_cast<double>(items[i].cumUnits) / static_cast<double>(std::max<size_t>(1, units));
        if (frac < 0.25 || frac > 0.75) continue;
        const double dist = std::abs(static_cast<double>(items[i].cumUnits) - halfUnits);
        if (dist < bestSpaceDist) {
            bestSpaceDist = dist;
            bestSpace = static_cast<int>(i);
        }
    }
    if (bestSpace >= 0) {
        return items[static_cast<size_t>(bestSpace)].byteEnd;
    }

    // 3. Fallback: nearest codepoint to visual midpoint.
    size_t bestIdx = items.size() / 2;
    double bestDist = 1e9;
    for (size_t i = 0; i + 1 < items.size(); ++i) {
        const double dist = std::abs(static_cast<double>(items[i].cumUnits) - halfUnits);
        if (dist < bestDist) {
            bestDist = dist;
            bestIdx = i;
        }
    }
    return items[bestIdx].byteEnd;
}

double EaseOutCubic(double t) noexcept {
    t = std::clamp(t, 0.0, 1.0);
    const double inv = 1.0 - t;
    return 1.0 - inv * inv * inv;
}

double EaseOutBack(double t) noexcept {
    t = std::clamp(t, 0.0, 1.0);
    constexpr double c1 = 1.70158;
    constexpr double c3 = c1 + 1.0;
    const double u = t - 1.0;
    return 1.0 + c3 * u * u * u + c1 * u * u;
}

} // namespace

const char* ToString(SubtitleAnimationStyle style) noexcept {
    switch (style) {
        case SubtitleAnimationStyle::None: return "none";
        case SubtitleAnimationStyle::FadeIn: return "fade";
        case SubtitleAnimationStyle::SlideUp: return "slide-up";
        case SubtitleAnimationStyle::Pop: return "pop";
        case SubtitleAnimationStyle::Typewriter: return "typewriter";
    }
    return "fade";
}

bool ParseSubtitleAnimationStyle(const std::string& text, SubtitleAnimationStyle& out) noexcept {
    const std::string l = LowerAscii(text);
    if (l == "none" || l == "off") { out = SubtitleAnimationStyle::None; return true; }
    if (l == "fade" || l == "fadein" || l == "fade_in" || l == "fade-in") { out = SubtitleAnimationStyle::FadeIn; return true; }
    if (l == "slide-up" || l == "slide_up" || l == "slideup" || l == "float") { out = SubtitleAnimationStyle::SlideUp; return true; }
    if (l == "pop" || l == "bounce" || l == "scale") { out = SubtitleAnimationStyle::Pop; return true; }
    if (l == "typewriter" || l == "type") { out = SubtitleAnimationStyle::Typewriter; return true; }
    return false;
}

const char* ToString(SubtitleBilingualMode mode) noexcept {
    switch (mode) {
        case SubtitleBilingualMode::PrimaryOnly: return "primary";
        case SubtitleBilingualMode::SecondaryOnly: return "secondary";
        case SubtitleBilingualMode::BilingualStack: return "bilingual";
    }
    return "bilingual";
}

bool ParseSubtitleBilingualMode(const std::string& text, SubtitleBilingualMode& out) noexcept {
    const std::string l = LowerAscii(text);
    if (l == "primary" || l == "primary_only" || l == "primary-only") { out = SubtitleBilingualMode::PrimaryOnly; return true; }
    if (l == "secondary" || l == "secondary_only" || l == "secondary-only") { out = SubtitleBilingualMode::SecondaryOnly; return true; }
    if (l == "bilingual" || l == "both" || l == "stack" || l == "bilingual_stack") { out = SubtitleBilingualMode::BilingualStack; return true; }
    return false;
}

const char* ToString(SrtLanguageSlot slot) noexcept {
    switch (slot) {
        case SrtLanguageSlot::Primary: return "primary";
        case SrtLanguageSlot::Secondary: return "secondary";
        case SrtLanguageSlot::Bilingual: return "bilingual";
    }
    return "bilingual";
}

bool ParseSrtLanguageSlot(const std::string& text, SrtLanguageSlot& out) noexcept {
    const std::string l = LowerAscii(text);
    if (l == "primary" || l == "main") { out = SrtLanguageSlot::Primary; return true; }
    if (l == "secondary" || l == "sub" || l == "second") { out = SrtLanguageSlot::Secondary; return true; }
    if (l == "bilingual" || l == "both") { out = SrtLanguageSlot::Bilingual; return true; }
    return false;
}

bool IsValidHexColor(const std::string& hex) noexcept {
    if (hex.size() != 7 && hex.size() != 9) return false;
    if (hex[0] != '#') return false;
    for (size_t i = 1; i < hex.size(); ++i) {
        if (!IsHexDigit(hex[i])) return false;
    }
    return true;
}

const SubtitleCue* SubtitleTrack::FindCue(const std::string& id) const noexcept {
    for (const auto& c : cues) {
        if (c.id == id) return &c;
    }
    return nullptr;
}

void SubtitleTrack::Sort() noexcept {
    std::stable_sort(cues.begin(), cues.end(), [](const SubtitleCue& a, const SubtitleCue& b) {
        if (a.start100ns != b.start100ns) return a.start100ns < b.start100ns;
        if (a.end100ns != b.end100ns) return a.end100ns < b.end100ns;
        return a.id < b.id;
    });
}

bool IsSubtitleStyleDefault(const SubtitleStyle& s) noexcept {
    const SubtitleStyle d{};
    return std::abs(s.fontSizeScale - d.fontSizeScale) < 1e-6 &&
           std::abs(s.bottomMarginRatio - d.bottomMarginRatio) < 1e-6 &&
           s.primaryColorHex == d.primaryColorHex &&
           s.secondaryColorHex == d.secondaryColorHex &&
           s.backdropColorHex == d.backdropColorHex &&
           std::abs(s.backdropOpacity - d.backdropOpacity) < 1e-6 &&
           s.fontFamily == d.fontFamily &&
           s.bold == d.bold &&
           s.bilingualMode == d.bilingualMode &&
           s.showPrimary == d.showPrimary &&
           s.showSecondary == d.showSecondary &&
           s.animation == d.animation &&
           s.animationIn100ns == d.animationIn100ns &&
           s.holdToNext == d.holdToNext &&
           s.maxHoldGap100ns == d.maxHoldGap100ns;
}

bool IsSubtitleTrackIdentity(const SubtitleTrack& track) noexcept {
    return track.enabled &&
           track.cues.empty() &&
           track.primaryLanguage == "zh-CN" &&
           track.secondaryLanguage == "en-US" &&
           IsSubtitleStyleDefault(track.style);
}

ErrorInfo ValidateSubtitleStyle(const SubtitleStyle& s) {
    if (!std::isfinite(s.fontSizeScale) || s.fontSizeScale < 0.5 || s.fontSizeScale > 2.5) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕字号比例必须在 0.5~2.5 之间。");
    }
    if (!std::isfinite(s.bottomMarginRatio) || s.bottomMarginRatio < 0.01 || s.bottomMarginRatio > 0.45) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕底边距比例必须在 0.01~0.45 之间。");
    }
    if (!IsValidHexColor(s.primaryColorHex)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "主字幕颜色格式无效（期望 #RRGGBB 或 #RRGGBBAA）。");
    }
    if (!IsValidHexColor(s.secondaryColorHex)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "副字幕颜色格式无效（期望 #RRGGBB 或 #RRGGBBAA）。");
    }
    if (!IsValidHexColor(s.backdropColorHex)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕底板颜色格式无效（期望 #RRGGBB 或 #RRGGBBAA）。");
    }
    if (!std::isfinite(s.backdropOpacity) || s.backdropOpacity < 0.0 || s.backdropOpacity > 1.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕底板不透明度必须在 0.0~1.0 之间。");
    }
    if (s.fontFamily.empty() || s.fontFamily.size() > 128) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕字体名称无效。");
    }
    if (s.animationIn100ns < 0 || s.animationIn100ns > kSubtitleMaxAnimIn100ns) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕入场动画时长必须在 0~1500 ms 之间。");
    }
    if (s.maxHoldGap100ns < 0 || s.maxHoldGap100ns > kSubtitleMaxCueDuration100ns) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕保持至下一句的最大间隔无效。");
    }
    return ErrorInfo::Success();
}

size_t CountUtf8Codepoints(const std::string& utf8) noexcept {
    size_t pos = 0;
    size_t count = 0;
    while (pos < utf8.size()) {
        NextUtf8Codepoint(utf8, pos);
        ++count;
    }
    return count;
}

std::string SliceUtf8Codepoints(const std::string& utf8, size_t maxCodepoints) {
    if (maxCodepoints == 0 || utf8.empty()) return {};
    size_t pos = 0;
    size_t count = 0;
    while (pos < utf8.size() && count < maxCodepoints) {
        NextUtf8Codepoint(utf8, pos);
        ++count;
    }
    return utf8.substr(0, pos);
}

EvaluatedSubtitleFrame EvaluateSubtitleFrame(
    const SubtitleTrack& track,
    int64_t timeline100ns)
{
    EvaluatedSubtitleFrame out{};
    out.style = track.style;
    if (!track.enabled || track.cues.empty() || timeline100ns < 0) return out;

    const SubtitleCue* activeCue = nullptr;
    bool held = false;

    for (size_t i = 0; i < track.cues.size(); ++i) {
        const SubtitleCue& c = track.cues[i];
        if (timeline100ns >= c.start100ns && timeline100ns < c.end100ns) {
            activeCue = &c;
            held = false;
            break;
        }
        if (track.style.holdToNext && timeline100ns >= c.end100ns) {
            int64_t nextStart = -1;
            if (i + 1 < track.cues.size()) {
                nextStart = track.cues[i + 1].start100ns;
            }
            if (nextStart > c.end100ns) {
                int64_t holdLimit = nextStart;
                if (track.style.maxHoldGap100ns > 0) {
                    holdLimit = std::min(nextStart, c.end100ns + track.style.maxHoldGap100ns);
                }
                if (timeline100ns < holdLimit) {
                    activeCue = &c;
                    held = true;
                    break;
                }
            }
        }
    }

    if (!activeCue) return out;

    std::string pText;
    std::string sText;
    const bool allowPrimary = track.style.showPrimary &&
        (track.style.bilingualMode == SubtitleBilingualMode::PrimaryOnly ||
         track.style.bilingualMode == SubtitleBilingualMode::BilingualStack);
    const bool allowSecondary = track.style.showSecondary &&
        (track.style.bilingualMode == SubtitleBilingualMode::SecondaryOnly ||
         track.style.bilingualMode == SubtitleBilingualMode::BilingualStack);

    if (allowPrimary) pText = activeCue->primaryText;
    if (allowSecondary) sText = activeCue->secondaryText;
    if (pText.empty() && sText.empty()) return out;

    const int64_t elapsed = std::max<int64_t>(0, timeline100ns - activeCue->start100ns);
    const int64_t cueDur = std::max<int64_t>(1, activeCue->Duration100ns());
    const int64_t animDur = (track.style.animationIn100ns > 0)
        ? std::min<int64_t>(track.style.animationIn100ns, cueDur)
        : 0;
    const double rawT = (animDur > 0) ? std::clamp(static_cast<double>(elapsed) / static_cast<double>(animDur), 0.0, 1.0) : 1.0;

    out.visible = true;
    out.cueId = activeCue->id;
    out.heldUntilNext = held;
    out.opacity = 1.0;
    out.offsetYPxAt1080 = 0.0;
    out.scale = 1.0;

    switch (track.style.animation) {
        case SubtitleAnimationStyle::None:
            out.primaryText = pText;
            out.secondaryText = sText;
            break;
        case SubtitleAnimationStyle::FadeIn:
            out.opacity = EaseOutCubic(rawT);
            out.primaryText = pText;
            out.secondaryText = sText;
            break;
        case SubtitleAnimationStyle::SlideUp: {
            const double e = EaseOutCubic(rawT);
            out.opacity = e;
            out.offsetYPxAt1080 = (1.0 - e) * 26.0 * track.style.fontSizeScale;
            out.primaryText = pText;
            out.secondaryText = sText;
            break;
        }
        case SubtitleAnimationStyle::Pop: {
            const double e = EaseOutBack(rawT);
            out.opacity = std::clamp(rawT * 1.4, 0.0, 1.0);
            out.scale = 0.80 + 0.20 * e;
            out.primaryText = pText;
            out.secondaryText = sText;
            break;
        }
        case SubtitleAnimationStyle::Typewriter: {
            // Typewriter reveals characters progressively:
            // - When word-level timestamps are present on the cue, reveal words up to `timeline100ns`.
            // - Otherwise reveal codepoints smoothly across animationIn100ns (or first 70% of cue when animationIn100ns == 0).
            const size_t pTotal = CountUtf8Codepoints(pText);
            const size_t sTotal = CountUtf8Codepoints(sText);
            double typeT = 1.0;
            if (!activeCue->words.empty()) {
                size_t revealedChars = 0;
                size_t totalWordChars = 0;
                for (const auto& w : activeCue->words) {
                    const size_t wCp = CountUtf8Codepoints(w.text);
                    totalWordChars += wCp;
                    if (timeline100ns >= w.end100ns) {
                        revealedChars += wCp;
                    } else if (timeline100ns > w.start100ns && w.end100ns > w.start100ns) {
                        const double frac = static_cast<double>(timeline100ns - w.start100ns) /
                                            static_cast<double>(w.end100ns - w.start100ns);
                        revealedChars += static_cast<size_t>(std::ceil(static_cast<double>(wCp) * std::clamp(frac, 0.0, 1.0)));
                    }
                }
                typeT = (totalWordChars > 0)
                    ? std::clamp(static_cast<double>(revealedChars) / static_cast<double>(totalWordChars), 0.0, 1.0)
                    : 1.0;
            } else {
                const int64_t revealSpan = std::max<int64_t>(
                    animDur > 0 ? animDur : (cueDur * 7 / 10),
                    std::min<int64_t>(cueDur, 150LL * kHnsPerMs));
                typeT = std::clamp(static_cast<double>(elapsed) / static_cast<double>(std::max<int64_t>(1, revealSpan)), 0.0, 1.0);
            }
            const size_t pShow = (pTotal == 0) ? 0 : std::max<size_t>(1, static_cast<size_t>(std::ceil(static_cast<double>(pTotal) * typeT)));
            const size_t sShow = (sTotal == 0) ? 0 : std::max<size_t>(1, static_cast<size_t>(std::ceil(static_cast<double>(sTotal) * typeT)));
            out.primaryText = SliceUtf8Codepoints(pText, pShow);
            out.secondaryText = SliceUtf8Codepoints(sText, sShow);
            out.opacity = 1.0;
            break;
        }
    }

    return out;
}

SubtitleCueDiagnostic AnalyzeSubtitleCueDiagnostic(const SubtitleCue& cue) {
    SubtitleCueDiagnostic d{};
    d.cueId = cue.id;
    d.primaryVisualUnits = VisualWidthUnits(cue.primaryText);
    d.secondaryVisualUnits = VisualWidthUnits(cue.secondaryText);
    d.overlongPrimary = d.primaryVisualUnits > kPrimaryOverlongUnits;
    d.overlongSecondary = d.secondaryVisualUnits > kSecondaryOverlongUnits;
    d.abnormalPunctuation = HasAbnormalPunctuation(cue.primaryText) || HasAbnormalPunctuation(cue.secondaryText);
    const SemanticSplitSuggestion sug = SuggestSemanticSplit(cue);
    d.canSemanticSplit = sug.valid;

    std::vector<std::string> reasons;
    if (d.overlongPrimary) reasons.push_back("主字幕超长，建议语义拆分");
    if (d.overlongSecondary) reasons.push_back("副字幕超长，建议语义拆分");
    if (d.abnormalPunctuation) reasons.push_back("检测到异常标点或未闭合括号");
    for (size_t i = 0; i < reasons.size(); ++i) {
        if (i) d.message += "；";
        d.message += reasons[i];
    }
    return d;
}

std::vector<SubtitleCueDiagnostic> AnalyzeSubtitleTrackDiagnostics(const SubtitleTrack& track) {
    std::vector<SubtitleCueDiagnostic> out;
    out.reserve(track.cues.size());
    for (const auto& c : track.cues) {
        out.push_back(AnalyzeSubtitleCueDiagnostic(c));
    }
    return out;
}

SemanticSplitSuggestion SuggestSemanticSplit(const SubtitleCue& cue) {
    SemanticSplitSuggestion s{};
    if (cue.Duration100ns() < 2 * kSubtitleMinCueDuration100ns) return s;

    const std::string pTrim = TrimWhitespace(cue.primaryText);
    const std::string sTrim = TrimWhitespace(cue.secondaryText);
    if (pTrim.empty() && sTrim.empty()) return s;

    double splitRatio = 0.5;
    if (!pTrim.empty() && CountUtf8Codepoints(pTrim) >= 2) {
        const size_t off = FindNaturalSplitByteOffset(pTrim);
        if (off > 0 && off < pTrim.size()) {
            s.leftPrimary = TrimWhitespace(pTrim.substr(0, off));
            s.rightPrimary = TrimWhitespace(pTrim.substr(off));
            if (!s.leftPrimary.empty() && !s.rightPrimary.empty()) {
                const size_t lUnits = VisualWidthUnits(s.leftPrimary);
                const size_t rUnits = VisualWidthUnits(s.rightPrimary);
                splitRatio = static_cast<double>(lUnits) / static_cast<double>(std::max<size_t>(1, lUnits + rUnits));
            }
        }
    }

    if (!sTrim.empty() && CountUtf8Codepoints(sTrim) >= 2) {
        const size_t off = FindNaturalSplitByteOffset(sTrim);
        if (off > 0 && off < sTrim.size()) {
            s.leftSecondary = TrimWhitespace(sTrim.substr(0, off));
            s.rightSecondary = TrimWhitespace(sTrim.substr(off));
            if (pTrim.empty() && !s.leftSecondary.empty() && !s.rightSecondary.empty()) {
                const size_t lUnits = VisualWidthUnits(s.leftSecondary);
                const size_t rUnits = VisualWidthUnits(s.rightSecondary);
                splitRatio = static_cast<double>(lUnits) / static_cast<double>(std::max<size_t>(1, lUnits + rUnits));
            }
        }
    }

    if (s.leftPrimary.empty() && s.leftSecondary.empty()) return s;

    // Never silently drop a non-empty 1-codepoint side when the other side splits:
    // preserve the unsplit text on the left cue so zero characters are lost.
    if (!pTrim.empty() && s.leftPrimary.empty() && s.rightPrimary.empty()) {
        s.leftPrimary = pTrim;
    }
    if (!sTrim.empty() && s.leftSecondary.empty() && s.rightSecondary.empty()) {
        s.leftSecondary = sTrim;
    }

    splitRatio = std::clamp(splitRatio, 0.2, 0.8);
    int64_t splitTime = cue.start100ns + static_cast<int64_t>(std::llround(static_cast<double>(cue.Duration100ns()) * splitRatio));

    // If word timestamps are available, snap split timestamp to nearest word boundary.
    if (cue.words.size() >= 2) {
        int64_t bestTime = splitTime;
        int64_t bestDist = std::abs(cue.words[0].end100ns - splitTime);
        for (size_t i = 0; i + 1 < cue.words.size(); ++i) {
            const int64_t cand = cue.words[i].end100ns;
            if (cand <= cue.start100ns + kSubtitleMinCueDuration100ns ||
                cand >= cue.end100ns - kSubtitleMinCueDuration100ns) continue;
            const int64_t dist = std::abs(cand - splitTime);
            if (dist < bestDist) {
                bestDist = dist;
                bestTime = cand;
            }
        }
        splitTime = bestTime;
    }

    splitTime = std::clamp(splitTime, cue.start100ns + kSubtitleMinCueDuration100ns, cue.end100ns - kSubtitleMinCueDuration100ns);
    s.valid = true;
    s.splitTime100ns = splitTime;
    s.reason = "按标点/词边界语义拆分";
    return s;
}

// ---------------------------------------------------------------------------
// Standard .srt Import / Export
// ---------------------------------------------------------------------------

Result<std::vector<SubtitleCue>> ParseSrtText(
    const std::string& srtText,
    const SrtParseOptions& options)
{
    std::string text = srtText;
    // Strip UTF-8 BOM if present.
    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }

    // Normalize CRLF and CR to LF while preserving empty lines as block separators.
    std::vector<std::string> lines;
    {
        std::string cur;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\r') {
                if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
                lines.push_back(cur);
                cur.clear();
            } else if (text[i] == '\n') {
                lines.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(text[i]);
            }
        }
        lines.push_back(cur);
    }

    std::vector<SubtitleCue> cues;
    size_t i = 0;
    int cueIndex = 1;
    int prevSrtSeq = 0;
    while (i < lines.size()) {
        while (i < lines.size() && TrimWhitespace(lines[i]).empty()) ++i;
        if (i >= lines.size()) break;

        // Collect non-empty lines for this block.
        std::vector<std::string> block;
        while (i < lines.size() && !TrimWhitespace(lines[i]).empty()) {
            block.push_back(lines[i]);
            ++i;
        }
        if (block.size() < 2) {
            return Result<std::vector<SubtitleCue>>::Failure(
                ErrorCode::InvalidArgument, "SRT 块格式不完整（缺少时间轴或文本）。");
        }

        size_t timeLineIdx = 0;
        int parsedSeq = 0;
        if (block[0].find("-->") == std::string::npos) {
            // Sequence number line must be a strictly increasing positive integer.
            const std::string seq = TrimWhitespace(block[0]);
            bool allDigits = !seq.empty() && seq.size() <= 9;
            for (char ch : seq) {
                if (ch < '0' || ch > '9') { allDigits = false; break; }
            }
            if (!allDigits) {
                return Result<std::vector<SubtitleCue>>::Failure(
                    ErrorCode::InvalidArgument, "SRT 序号行无效：" + seq);
            }
            parsedSeq = std::stoi(seq);
            if (parsedSeq <= 0) {
                return Result<std::vector<SubtitleCue>>::Failure(
                    ErrorCode::InvalidArgument, "SRT 序号必须为正整数：" + seq);
            }
            if (parsedSeq <= prevSrtSeq) {
                return Result<std::vector<SubtitleCue>>::Failure(
                    ErrorCode::InvalidArgument, "SRT 序号必须严格递增且不可重复：" + seq);
            }
            prevSrtSeq = parsedSeq;
            timeLineIdx = 1;
        }
        if (timeLineIdx >= block.size()) {
            return Result<std::vector<SubtitleCue>>::Failure(
                ErrorCode::InvalidArgument, "SRT 块缺少时间轴行。");
        }

        const std::string& tline = block[timeLineIdx];
        const size_t arrow = tline.find("-->");
        if (arrow == std::string::npos) {
            return Result<std::vector<SubtitleCue>>::Failure(
                ErrorCode::InvalidArgument, "SRT 时间轴行缺少 '-->'：" + tline);
        }
        int64_t start100ns = 0;
        int64_t end100ns = 0;
        if (!ParseSrtTimestamp100ns(tline.substr(0, arrow), start100ns) ||
            !ParseSrtTimestamp100ns(tline.substr(arrow + 3), end100ns)) {
            return Result<std::vector<SubtitleCue>>::Failure(
                ErrorCode::InvalidArgument, "SRT 时间戳格式无效：" + tline);
        }
        if (end100ns <= start100ns) {
            return Result<std::vector<SubtitleCue>>::Failure(
                ErrorCode::InvalidArgument, "SRT 字幕结束时间必须晚于开始时间：" + tline);
        }

        std::vector<std::string> textLines;
        for (size_t k = timeLineIdx + 1; k < block.size(); ++k) {
            textLines.push_back(block[k]);
        }
        if (textLines.empty()) continue;

        SubtitleCue cue{};
        cue.id = "sub-" + std::to_string(cueIndex++);
        cue.start100ns = start100ns;
        cue.end100ns = end100ns;
        cue.srtIndex = parsedSeq;

        if (options.slot == SrtLanguageSlot::Primary) {
            for (size_t k = 0; k < textLines.size(); ++k) {
                if (k) cue.primaryText += "\n";
                cue.primaryText += textLines[k];
            }
        } else if (options.slot == SrtLanguageSlot::Secondary) {
            for (size_t k = 0; k < textLines.size(); ++k) {
                if (k) cue.secondaryText += "\n";
                cue.secondaryText += textLines[k];
            }
        } else {
            // Bilingual: first line = primary, remaining lines = secondary (if present).
            cue.primaryText = textLines[0];
            for (size_t k = 1; k < textLines.size(); ++k) {
                if (k > 1) cue.secondaryText += "\n";
                cue.secondaryText += textLines[k];
            }
        }
        cues.push_back(std::move(cue));
    }

    std::stable_sort(cues.begin(), cues.end(), [](const SubtitleCue& a, const SubtitleCue& b) {
        return a.start100ns < b.start100ns;
    });
    return Result<std::vector<SubtitleCue>>::Success(std::move(cues));
}

Result<std::vector<SubtitleCue>> LoadSrtFile(
    const std::string& pathUtf8,
    const SrtParseOptions& options)
{
    if (pathUtf8.empty()) {
        return Result<std::vector<SubtitleCue>>::Failure(ErrorCode::InvalidArgument, "SRT 文件路径为空。");
    }
    std::ifstream ifs(PathFromUtf8(pathUtf8), std::ios::binary);
    if (!ifs.is_open()) {
        return Result<std::vector<SubtitleCue>>::Failure(ErrorCode::IoError, "无法打开 SRT 文件：" + pathUtf8);
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return ParseSrtText(oss.str(), options);
}

std::string SerializeSrtText(
    const std::vector<SubtitleCue>& cues,
    const SrtSerializeOptions& options)
{
    const std::string nl = options.useCrlf ? "\r\n" : "\n";
    std::ostringstream oss;
    if (options.includeUtf8Bom) {
        oss << "\xEF\xBB\xBF";
    }

    std::vector<SubtitleCue> sorted = cues;
    std::stable_sort(sorted.begin(), sorted.end(), [](const SubtitleCue& a, const SubtitleCue& b) {
        if (a.start100ns != b.start100ns) return a.start100ns < b.start100ns;
        return a.end100ns < b.end100ns;
    });

    int lastEmittedSeq = 0;
    size_t emittedCount = 0;
    for (const auto& c : sorted) {
        std::string body;
        if (options.slot == SrtLanguageSlot::Primary) {
            body = c.primaryText;
        } else if (options.slot == SrtLanguageSlot::Secondary) {
            body = c.secondaryText;
        } else {
            if (!c.primaryText.empty() && !c.secondaryText.empty()) {
                body = c.primaryText + nl + c.secondaryText;
            } else if (!c.primaryText.empty()) {
                body = c.primaryText;
            } else {
                body = c.secondaryText;
            }
        }
        if (body.empty()) continue;

        // Normalize internal line endings to match options.useCrlf.
        std::string normBody;
        normBody.reserve(body.size() + 8);
        for (size_t i = 0; i < body.size(); ++i) {
            if (body[i] == '\r') {
                if (i + 1 < body.size() && body[i + 1] == '\n') ++i;
                normBody += nl;
            } else if (body[i] == '\n') {
                normBody += nl;
            } else {
                normBody.push_back(body[i]);
            }
        }

        // Preserve original strictly increasing SRT sequence number when present;
        // assign next monotonic number for newly added/split cues.
        const int emitSeq = (c.srtIndex > 0 && c.srtIndex > lastEmittedSeq)
            ? c.srtIndex
            : (lastEmittedSeq + 1);
        lastEmittedSeq = emitSeq;

        if (emittedCount > 0) oss << nl;
        ++emittedCount;
        oss << emitSeq << nl
            << FormatSrtTimestamp100ns(c.start100ns) << " --> " << FormatSrtTimestamp100ns(c.end100ns) << nl
            << normBody << nl;
    }
    return oss.str();
}

ErrorInfo ExportSrtFile(
    const std::vector<SubtitleCue>& cues,
    const std::string& pathUtf8,
    const SrtSerializeOptions& options)
{
    if (pathUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "导出 SRT 文件路径为空。");
    }
    const std::string text = SerializeSrtText(cues, options);
    const std::filesystem::path dst = PathFromUtf8(pathUtf8);
    if (dst.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(dst.parent_path()));
        if (!dirErr.Ok()) return dirErr;
    }
    const std::filesystem::path tmp = PathFromUtf8(pathUtf8 + ".tmp");
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return ErrorInfo::Make(ErrorCode::IoError, "无法创建 SRT 文件：" + pathUtf8);
        }
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return ErrorInfo::Make(ErrorCode::IoError, "写入 SRT 文件失败：" + pathUtf8);
        }
    }
    return ReplaceFileAtomically(PathToUtf8(tmp), pathUtf8);
}

// ---------------------------------------------------------------------------
// DirectWrite Local System Font Enumeration
// ---------------------------------------------------------------------------

std::vector<std::string> EnumerateSystemFontFamilies() {
    std::vector<std::string> out;
    ComPtr<IDWriteFactory> factory;
    HRESULT hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(factory.GetAddressOf()));
    if (FAILED(hr) || !factory) {
        return {"Microsoft YaHei UI", "Segoe UI", "SimHei", "Consolas"};
    }
    ComPtr<IDWriteFontCollection> collection;
    hr = factory->GetSystemFontCollection(&collection, FALSE);
    if (FAILED(hr) || !collection) {
        return {"Microsoft YaHei UI", "Segoe UI", "SimHei", "Consolas"};
    }

    const UINT32 count = collection->GetFontFamilyCount();
    std::set<std::string> unique;
    for (UINT32 i = 0; i < count; ++i) {
        ComPtr<IDWriteFontFamily> family;
        if (FAILED(collection->GetFontFamily(i, &family)) || !family) continue;
        ComPtr<IDWriteLocalizedStrings> names;
        if (FAILED(family->GetFamilyNames(&names)) || !names) continue;
        UINT32 idx = 0;
        BOOL exists = FALSE;
        if (FAILED(names->FindLocaleName(L"en-us", &idx, &exists)) || !exists) {
            idx = 0;
        }
        UINT32 len = 0;
        if (FAILED(names->GetStringLength(idx, &len)) || len == 0) continue;
        std::wstring buf(len + 1, L'\0');
        if (FAILED(names->GetString(idx, buf.data(), len + 1))) continue;
        buf.resize(len);
        const std::string utf8 = WideToUtf8(buf);
        if (!utf8.empty()) unique.insert(utf8);
    }
    out.assign(unique.begin(), unique.end());
    if (out.empty()) {
        out = {"Microsoft YaHei UI", "Segoe UI", "SimHei", "Consolas"};
    }
    return out;
}

// ---------------------------------------------------------------------------
// Immutable EditTimeline Subtitle Operations
// ---------------------------------------------------------------------------

Result<EditTimeline> SetTimelineSubtitleEnabled(const EditTimeline& timeline, bool enabled) {
    EditTimeline next = timeline;
    next.subtitles.enabled = enabled;
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> SetTimelineSubtitleStyle(const EditTimeline& timeline, const SubtitleStyle& style) {
    ErrorInfo err = ValidateSubtitleStyle(style);
    if (!err.Ok()) return Result<EditTimeline>::Failure(err);
    EditTimeline next = timeline;
    next.subtitles.style = style;
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> AddTimelineSubtitleCue(const EditTimeline& timeline, SubtitleCue cue) {
    const int64_t total = timeline.Duration100ns();
    if (cue.start100ns < 0 || cue.end100ns <= cue.start100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "字幕起止时间无效。");
    }
    if (cue.Duration100ns() < kSubtitleMinCueDuration100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "字幕时长不能短于 50 ms。");
    }
    if (total > 0 && cue.end100ns > total) {
        cue.end100ns = total;
        if (cue.Duration100ns() < kSubtitleMinCueDuration100ns) {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "字幕超出时间线总时长。");
        }
    }
    if (TrimWhitespace(cue.primaryText).empty() && TrimWhitespace(cue.secondaryText).empty()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "字幕主/副文本不能同时为空。");
    }

    for (const auto& existing : timeline.subtitles.cues) {
        if (cue.start100ns < existing.end100ns && cue.end100ns > existing.start100ns) {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "新增字幕与现有字幕时间重叠。");
        }
    }

    EditTimeline next = timeline;
    if (cue.id.empty() || next.subtitles.FindCue(cue.id) != nullptr) {
        cue.id = MakeUniqueSubtitleId(next);
    }
    next.subtitles.cues.push_back(std::move(cue));
    next.subtitles.Sort();
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> SetTimelineSubtitleCueLocked(
    const EditTimeline& timeline,
    const std::string& cueId,
    bool locked)
{
    if (cueId.empty()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "字幕 ID 不能为空。");
    }
    EditTimeline next = timeline;
    for (auto& existing : next.subtitles.cues) {
        if (existing.id == cueId) {
            existing.locked = locked;
            return NormalizeEditTimeline(std::move(next));
        }
    }
    return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "未找到 ID 为 \"" + cueId + "\" 的字幕。");
}

Result<EditTimeline> UpdateTimelineSubtitleCue(const EditTimeline& timeline, const SubtitleCue& cue) {
    if (cue.id.empty()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "字幕 ID 不能为空。");
    }
    if (cue.start100ns < 0 || cue.end100ns <= cue.start100ns || cue.Duration100ns() < kSubtitleMinCueDuration100ns) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "字幕时间范围无效（至少 50 ms）。");
    }
    if (TrimWhitespace(cue.primaryText).empty() && TrimWhitespace(cue.secondaryText).empty()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "字幕主/副文本不能同时为空。");
    }
    const int64_t total = timeline.Duration100ns();
    if (total > 0 && cue.end100ns > total) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "字幕结束时间超出时间线总时长。");
    }

    EditTimeline next = timeline;
    bool found = false;
    for (auto& existing : next.subtitles.cues) {
        if (existing.id == cue.id) {
            if (existing.locked) {
                return Result<EditTimeline>::Failure(
                    ErrorCode::InvalidArgument,
                    "该字幕已锁定，请先调用解锁操作后再编辑。");
            }
            existing = cue;
            found = true;
        } else if (cue.start100ns < existing.end100ns && cue.end100ns > existing.start100ns) {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "修改后的字幕时间与其他字幕重叠。");
        }
    }
    if (!found) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "未找到 ID 为 \"" + cue.id + "\" 的字幕。");
    }
    next.subtitles.Sort();
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> MoveOrTrimTimelineSubtitleCue(
    const EditTimeline& timeline,
    const std::string& cueId,
    int64_t newStart100ns,
    int64_t newEnd100ns)
{
    const SubtitleCue* cur = timeline.subtitles.FindCue(cueId);
    if (!cur) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "未找到 ID 为 \"" + cueId + "\" 的字幕。");
    }
    if (cur->locked) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "该字幕已锁定，请先解锁后再移动或微调。");
    }
    SubtitleCue updated = *cur;
    updated.start100ns = newStart100ns;
    updated.end100ns = newEnd100ns;
    return UpdateTimelineSubtitleCue(timeline, updated);
}

Result<EditTimeline> RemoveTimelineSubtitleCue(const EditTimeline& timeline, const std::string& cueId) {
    EditTimeline next = timeline;
    for (auto it = next.subtitles.cues.begin(); it != next.subtitles.cues.end(); ++it) {
        if (it->id == cueId) {
            if (it->locked) {
                return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "该字幕已锁定，请先解锁后再删除。");
            }
            next.subtitles.cues.erase(it);
            return NormalizeEditTimeline(std::move(next));
        }
    }
    return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "未找到 ID 为 \"" + cueId + "\" 的字幕。");
}

Result<EditTimeline> SplitTimelineSubtitleCue(
    const EditTimeline& timeline,
    const std::string& cueId,
    int64_t explicitSplit100ns)
{
    const SubtitleCue* cur = timeline.subtitles.FindCue(cueId);
    if (!cur) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "未找到 ID 为 \"" + cueId + "\" 的字幕。");
    }
    if (cur->locked) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "该字幕已锁定，请先解锁后再拆分。");
    }
    const SemanticSplitSuggestion sug = SuggestSemanticSplit(*cur);
    if (!sug.valid) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "该字幕过短或无法进行语义拆分。");
    }
    int64_t splitTime = (explicitSplit100ns > cur->start100ns + kSubtitleMinCueDuration100ns &&
                         explicitSplit100ns < cur->end100ns - kSubtitleMinCueDuration100ns)
        ? explicitSplit100ns
        : sug.splitTime100ns;

    EditTimeline next = timeline;
    SubtitleCue left = *cur;
    SubtitleCue right = *cur;
    left.end100ns = splitTime;
    left.primaryText = sug.leftPrimary;
    left.secondaryText = sug.leftSecondary;
    left.words.clear();

    right.id = MakeUniqueSubtitleId(next);
    right.start100ns = splitTime;
    right.primaryText = sug.rightPrimary;
    right.secondaryText = sug.rightSecondary;
    right.srtIndex = 0; // Newly created split cue gets auto-assigned sequence number on export
    right.words.clear();

    for (const auto& w : cur->words) {
        if (w.start100ns < splitTime) {
            SubtitleWordTiming lw = w;
            lw.end100ns = std::min(lw.end100ns, splitTime);
            if (lw.end100ns > lw.start100ns) left.words.push_back(std::move(lw));
        } else {
            right.words.push_back(w);
        }
    }

    for (auto& c : next.subtitles.cues) {
        if (c.id == cueId) {
            c = std::move(left);
            break;
        }
    }
    next.subtitles.cues.push_back(std::move(right));
    next.subtitles.Sort();
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> ReplaceTimelineSubtitleCues(
    const EditTimeline& timeline,
    std::vector<SubtitleCue> cues)
{
    for (const auto& existing : timeline.subtitles.cues) {
        if (existing.locked) {
            return Result<EditTimeline>::Failure(
                ErrorCode::InvalidArgument,
                "存在已锁定字幕（ID: " + existing.id + "），批量替换已拒绝；请先解锁后再替换。");
        }
    }
    EditTimeline next = timeline;
    const int64_t total = next.Duration100ns();
    std::stable_sort(cues.begin(), cues.end(), [](const SubtitleCue& a, const SubtitleCue& b) {
        return a.start100ns < b.start100ns;
    });

    next.subtitles.cues.clear();
    int64_t prevEnd = 0;
    for (auto& c : cues) {
        if (total > 0) {
            c.start100ns = std::clamp<int64_t>(c.start100ns, 0, total);
            c.end100ns = std::clamp<int64_t>(c.end100ns, 0, total);
        }
        if (c.start100ns < prevEnd) c.start100ns = prevEnd;
        if (c.end100ns - c.start100ns < kSubtitleMinCueDuration100ns) continue;
        if (TrimWhitespace(c.primaryText).empty() && TrimWhitespace(c.secondaryText).empty()) continue;
        c.id = MakeUniqueSubtitleId(next);
        prevEnd = c.end100ns;
        next.subtitles.cues.push_back(std::move(c));
    }
    next.subtitles.Sort();
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> ImportSrtIntoTimeline(
    const EditTimeline& timeline,
    const std::string& srtPathUtf8,
    SrtLanguageSlot slot)
{
    auto parsed = LoadSrtFile(srtPathUtf8, SrtParseOptions{slot});
    if (!parsed.Ok()) return Result<EditTimeline>::Failure(parsed.error);

    if (slot == SrtLanguageSlot::Secondary && !timeline.subtitles.cues.empty()) {
        // Merge secondary lines onto existing cues by greatest temporal overlap (or index fallback).
        EditTimeline next = timeline;
        for (const auto& imp : parsed.value) {
            int bestIdx = -1;
            int64_t bestOverlap = 0;
            for (size_t i = 0; i < next.subtitles.cues.size(); ++i) {
                const auto& cur = next.subtitles.cues[i];
                const int64_t ov = std::min(cur.end100ns, imp.end100ns) - std::max(cur.start100ns, imp.start100ns);
                if (ov > bestOverlap) {
                    bestOverlap = ov;
                    bestIdx = static_cast<int>(i);
                }
            }
            if (bestIdx >= 0) {
                if (next.subtitles.cues[static_cast<size_t>(bestIdx)].locked) {
                    return Result<EditTimeline>::Failure(
                        ErrorCode::InvalidArgument,
                        "目标字幕已锁定（ID: " + next.subtitles.cues[static_cast<size_t>(bestIdx)].id +
                        "），副语合并已拒绝；请先解锁后再导入。");
                }
                next.subtitles.cues[static_cast<size_t>(bestIdx)].secondaryText = imp.secondaryText;
            } else {
                SubtitleCue extra = imp;
                extra.id = MakeUniqueSubtitleId(next);
                if (extra.end100ns <= next.Duration100ns() &&
                    extra.Duration100ns() >= kSubtitleMinCueDuration100ns) {
                    bool overlaps = false;
                    for (const auto& cur : next.subtitles.cues) {
                        if (extra.start100ns < cur.end100ns && extra.end100ns > cur.start100ns) {
                            overlaps = true;
                            break;
                        }
                    }
                    if (!overlaps) next.subtitles.cues.push_back(std::move(extra));
                }
            }
        }
        next.subtitles.Sort();
        return NormalizeEditTimeline(std::move(next));
    }

    return ReplaceTimelineSubtitleCues(timeline, std::move(parsed.value));
}

Result<EditTimeline> SnapTimelineSubtitleCueToSilence(
    const EditTimeline& timeline,
    const std::string& cueId,
    const std::vector<DetectedPause>& pauses,
    int64_t breathPad100ns)
{
    const SubtitleCue* cur = timeline.subtitles.FindCue(cueId);
    if (!cur) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "未找到 ID 为 \"" + cueId + "\" 的字幕。");
    }
    if (cur->locked) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "该字幕已锁定，请先解锁后再吸附静音边缘。");
    }
    if (pauses.empty()) {
        return Result<EditTimeline>::Success(timeline);
    }

    int64_t newStart = cur->start100ns;
    int64_t newEnd = cur->end100ns;
    const int64_t pad = std::max<int64_t>(0, breathPad100ns);

    // Only tighten inward (never expand cue bounds even when a pause is shorter than pad).
    for (const auto& p : pauses) {
        if (newStart >= p.start100ns && newStart < p.end100ns) {
            const int64_t snapped = std::max(newStart, p.end100ns - pad);
            if (snapped > newStart && snapped < newEnd - kSubtitleMinCueDuration100ns) {
                newStart = snapped;
            }
        }
        if (newEnd > p.start100ns && newEnd <= p.end100ns) {
            const int64_t snapped = std::min(newEnd, p.start100ns + pad);
            if (snapped < newEnd && snapped > newStart + kSubtitleMinCueDuration100ns) {
                newEnd = snapped;
            }
        }
    }

    return MoveOrTrimTimelineSubtitleCue(timeline, cueId, newStart, newEnd);
}

// ---------------------------------------------------------------------------
// Ripple remapping, validation & JSON persistence
// ---------------------------------------------------------------------------

void RemapSubtitleTrackIntervals(
    SubtitleTrack& track,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd)
{
    if (!mapPoint || track.cues.empty()) return;
    const auto& endFn = mapEnd ? mapEnd : mapPoint;

    std::vector<SubtitleCue> kept;
    kept.reserve(track.cues.size());
    for (auto& c : track.cues) {
        const auto s = mapPoint(c.start100ns);
        const auto e = endFn(c.end100ns);
        if (!s || !e) continue;
        if (*e - *s < kSubtitleMinCueDuration100ns) continue;
        c.start100ns = *s;
        c.end100ns = *e;
        std::vector<SubtitleWordTiming> remappedWords;
        for (auto& w : c.words) {
            const auto ws = mapPoint(w.start100ns);
            const auto we = endFn(w.end100ns);
            if (ws && we && *we > *ws) {
                w.start100ns = *ws;
                w.end100ns = *we;
                remappedWords.push_back(std::move(w));
            }
        }
        c.words = std::move(remappedWords);
        kept.push_back(std::move(c));
    }
    track.cues = std::move(kept);
    track.Sort();

    // Prevent any overlap created by rounding after ripple deletion.
    for (size_t i = 1; i < track.cues.size(); ++i) {
        if (track.cues[i].start100ns < track.cues[i - 1].end100ns) {
            track.cues[i - 1].end100ns = track.cues[i].start100ns;
        }
    }
    track.cues.erase(
        std::remove_if(track.cues.begin(), track.cues.end(), [](const SubtitleCue& c) {
            return c.Duration100ns() < kSubtitleMinCueDuration100ns;
        }),
        track.cues.end());
}

std::vector<ErrorInfo> ValidateSubtitleTrack(
    const SubtitleTrack& track,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& reservedIds)
{
    std::vector<ErrorInfo> problems;
    ErrorInfo styleErr = ValidateSubtitleStyle(track.style);
    if (!styleErr.Ok()) problems.push_back(std::move(styleErr));

    std::set<std::string> seen(reservedIds.begin(), reservedIds.end());
    int64_t prevEnd = -1;
    for (const auto& c : track.cues) {
        if (c.id.empty()) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕存在空 ID。"));
        } else if (!seen.insert(c.id).second) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕 ID 重复：" + c.id));
        }
        if (c.start100ns < 0 || c.end100ns <= c.start100ns) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕 " + c.id + " 起止时间无效。"));
        } else if (c.Duration100ns() < kSubtitleMinCueDuration100ns || c.Duration100ns() > kSubtitleMaxCueDuration100ns) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕 " + c.id + " 时长超出有效范围。"));
        }
        if (timelineDuration100ns > 0 && c.end100ns > timelineDuration100ns + kHnsPerMs) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕 " + c.id + " 超出时间线总时长。"));
        }
        if (prevEnd > c.start100ns) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕 " + c.id + " 与前一条字幕时间重叠。"));
        }
        prevEnd = std::max(prevEnd, c.end100ns);
        if (TrimWhitespace(c.primaryText).empty() && TrimWhitespace(c.secondaryText).empty()) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "字幕 " + c.id + " 文本为空。"));
        }
    }
    return problems;
}

Result<SubtitleTrack> ParseSubtitleTrackJson(const JsonValue& value) {
    if (!value.IsObject()) {
        return Result<SubtitleTrack>::Failure(ErrorCode::InvalidArgument, "subtitles 必须是 JSON 对象。");
    }
    SubtitleTrack track{};
    track.enabled = value.GetBool("enabled", true);
    track.primaryLanguage = value.GetString("primaryLanguage", "zh-CN");
    track.secondaryLanguage = value.GetString("secondaryLanguage", "en-US");

    if (const JsonValue* st = value.Find("style")) {
        if (!st->IsObject()) {
            return Result<SubtitleTrack>::Failure(ErrorCode::InvalidArgument, "subtitles.style 必须是对象。");
        }
        SubtitleStyle& s = track.style;
        s.fontSizeScale = st->GetNumber("fontSizeScale", s.fontSizeScale);
        s.bottomMarginRatio = st->GetNumber("bottomMarginRatio", s.bottomMarginRatio);
        s.primaryColorHex = st->GetString("primaryColorHex", s.primaryColorHex);
        s.secondaryColorHex = st->GetString("secondaryColorHex", s.secondaryColorHex);
        s.backdropColorHex = st->GetString("backdropColorHex", s.backdropColorHex);
        s.backdropOpacity = st->GetNumber("backdropOpacity", s.backdropOpacity);
        s.fontFamily = st->GetString("fontFamily", s.fontFamily);
        s.bold = st->GetBool("bold", s.bold);
        s.showPrimary = st->GetBool("showPrimary", s.showPrimary);
        s.showSecondary = st->GetBool("showSecondary", s.showSecondary);
        if (const JsonValue* bm = st->Find("bilingualMode")) {
            if (!bm->IsString() || !ParseSubtitleBilingualMode(bm->stringVal, s.bilingualMode)) {
                return Result<SubtitleTrack>::Failure(ErrorCode::InvalidArgument, "subtitles.style.bilingualMode 无效。");
            }
        }
        if (const JsonValue* an = st->Find("animation")) {
            if (!an->IsString() || !ParseSubtitleAnimationStyle(an->stringVal, s.animation)) {
                return Result<SubtitleTrack>::Failure(ErrorCode::InvalidArgument, "subtitles.style.animation 无效。");
            }
        }
        s.animationIn100ns = st->GetInt("animationIn100ns", s.animationIn100ns);
        s.holdToNext = st->GetBool("holdToNext", s.holdToNext);
        s.maxHoldGap100ns = st->GetInt("maxHoldGap100ns", s.maxHoldGap100ns);

        ErrorInfo styleErr = ValidateSubtitleStyle(s);
        if (!styleErr.Ok()) return Result<SubtitleTrack>::Failure(styleErr);
    }

    if (const JsonValue* cuesVal = value.Find("cues")) {
        if (!cuesVal->IsArray()) {
            return Result<SubtitleTrack>::Failure(ErrorCode::InvalidArgument, "subtitles.cues 必须是数组。");
        }
        for (const auto& cv : cuesVal->arrayVal) {
            if (!cv.IsObject()) {
                return Result<SubtitleTrack>::Failure(ErrorCode::InvalidArgument, "subtitles.cues 元素必须是对象。");
            }
            SubtitleCue c{};
            c.id = cv.GetString("id");
            c.start100ns = cv.GetInt("start100ns", -1);
            c.end100ns = cv.GetInt("end100ns", -1);
            c.primaryText = cv.GetString("primary");
            c.secondaryText = cv.GetString("secondary");
            c.locked = cv.GetBool("locked", false);
            c.srtIndex = static_cast<int>(std::max<int64_t>(0, cv.GetInt("srtIndex", 0)));
            if (const JsonValue* wv = cv.Find("words")) {
                if (!wv->IsArray()) {
                    return Result<SubtitleTrack>::Failure(ErrorCode::InvalidArgument, "subtitles.cues[].words 必须是数组。");
                }
                for (const auto& item : wv->arrayVal) {
                    if (!item.IsObject()) continue;
                    SubtitleWordTiming wt{};
                    wt.text = item.GetString("text");
                    wt.start100ns = item.GetInt("start100ns", 0);
                    wt.end100ns = item.GetInt("end100ns", 0);
                    wt.confidence = static_cast<float>(item.GetNumber("confidence", 1.0));
                    if (!wt.text.empty() && wt.end100ns > wt.start100ns) {
                        c.words.push_back(std::move(wt));
                    }
                }
            }
            track.cues.push_back(std::move(c));
        }
    }

    track.Sort();
    return Result<SubtitleTrack>::Success(std::move(track));
}

JsonValue SubtitleTrackToJson(const SubtitleTrack& track) {
    JsonValue root = JsonValue::MakeObject();
    root["enabled"] = JsonValue::MakeBool(track.enabled);
    root["primaryLanguage"] = JsonValue::MakeString(track.primaryLanguage);
    root["secondaryLanguage"] = JsonValue::MakeString(track.secondaryLanguage);

    JsonValue st = JsonValue::MakeObject();
    st["fontSizeScale"] = JsonValue::MakeNumber(track.style.fontSizeScale);
    st["bottomMarginRatio"] = JsonValue::MakeNumber(track.style.bottomMarginRatio);
    st["primaryColorHex"] = JsonValue::MakeString(track.style.primaryColorHex);
    st["secondaryColorHex"] = JsonValue::MakeString(track.style.secondaryColorHex);
    st["backdropColorHex"] = JsonValue::MakeString(track.style.backdropColorHex);
    st["backdropOpacity"] = JsonValue::MakeNumber(track.style.backdropOpacity);
    st["fontFamily"] = JsonValue::MakeString(track.style.fontFamily);
    st["bold"] = JsonValue::MakeBool(track.style.bold);
    st["bilingualMode"] = JsonValue::MakeString(ToString(track.style.bilingualMode));
    st["showPrimary"] = JsonValue::MakeBool(track.style.showPrimary);
    st["showSecondary"] = JsonValue::MakeBool(track.style.showSecondary);
    st["animation"] = JsonValue::MakeString(ToString(track.style.animation));
    st["animationIn100ns"] = JsonValue::MakeNumber(static_cast<double>(track.style.animationIn100ns));
    st["holdToNext"] = JsonValue::MakeBool(track.style.holdToNext);
    st["maxHoldGap100ns"] = JsonValue::MakeNumber(static_cast<double>(track.style.maxHoldGap100ns));
    root["style"] = std::move(st);

    JsonValue cues = JsonValue::MakeArray();
    for (const auto& c : track.cues) {
        JsonValue cv = JsonValue::MakeObject();
        cv["id"] = JsonValue::MakeString(c.id);
        cv["start100ns"] = JsonValue::MakeNumber(static_cast<double>(c.start100ns));
        cv["end100ns"] = JsonValue::MakeNumber(static_cast<double>(c.end100ns));
        if (!c.primaryText.empty()) cv["primary"] = JsonValue::MakeString(c.primaryText);
        if (!c.secondaryText.empty()) cv["secondary"] = JsonValue::MakeString(c.secondaryText);
        if (c.locked) cv["locked"] = JsonValue::MakeBool(true);
        if (c.srtIndex > 0) cv["srtIndex"] = JsonValue::MakeNumber(static_cast<double>(c.srtIndex));
        if (!c.words.empty()) {
            JsonValue wArr = JsonValue::MakeArray();
            for (const auto& w : c.words) {
                JsonValue wv = JsonValue::MakeObject();
                wv["text"] = JsonValue::MakeString(w.text);
                wv["start100ns"] = JsonValue::MakeNumber(static_cast<double>(w.start100ns));
                wv["end100ns"] = JsonValue::MakeNumber(static_cast<double>(w.end100ns));
                wv["confidence"] = JsonValue::MakeNumber(static_cast<double>(w.confidence));
                wArr.Push(std::move(wv));
            }
            cv["words"] = std::move(wArr);
        }
        cues.Push(std::move(cv));
    }
    root["cues"] = std::move(cues);
    return root;
}

std::string FormatSubtitleSummary(const SubtitleTrack& track) {
    std::ostringstream oss;
    oss << "字幕 " << track.cues.size() << " 条（"
        << (track.enabled ? "开启" : "隐藏") << "，"
        << ToString(track.style.bilingualMode) << "，"
        << ToString(track.style.animation) << "）";
    return oss.str();
}

} // namespace mortalsc
