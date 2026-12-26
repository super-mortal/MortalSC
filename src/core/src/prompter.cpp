#include "mortalsc/prompter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace mortalsc {

namespace {

bool IsTrimWhitespace(unsigned char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

std::string TrimAsciiWhitespace(const std::string& s) {
    size_t begin = 0;
    size_t end = s.size();
    while (begin < end && IsTrimWhitespace(static_cast<unsigned char>(s[begin]))) {
        ++begin;
    }
    while (end > begin && IsTrimWhitespace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(begin, end - begin);
}

} // namespace

PrompterSettings SanitizePrompterSettings(const PrompterSettings& input) noexcept {
    PrompterSettings out{};
    out.fontSize = std::isfinite(input.fontSize) ? std::clamp(input.fontSize, 16.0f, 40.0f) : 28.0f;
    out.backgroundOpacity = std::isfinite(input.backgroundOpacity)
        ? std::clamp(input.backgroundOpacity, 0.25f, 1.0f)
        : 0.86f;
    out.visibleLines = std::clamp(input.visibleLines, 1, 3);
    out.scrollSpeed = std::clamp(input.scrollSpeed, 10, 180);
    out.speechFollow = input.speechFollow;
    return out;
}

std::vector<std::string> SplitPrompterLines(const std::string& textUtf8) {
    std::vector<std::string> lines;
    std::string current;
    current.reserve(128);

    auto flushLine = [&]() {
        std::string trimmed = TrimAsciiWhitespace(current);
        if (!trimmed.empty()) {
            lines.push_back(std::move(trimmed));
        }
        current.clear();
    };

    const size_t n = textUtf8.size();
    for (size_t i = 0; i < n; ++i) {
        const char c = textUtf8[i];
        if (c == '\r') {
            if (i + 1 < n && textUtf8[i + 1] == '\n') {
                ++i;
            }
            flushLine();
        } else if (c == '\n') {
            flushLine();
        } else {
            current.push_back(c);
        }
    }
    flushLine();
    return lines;
}

int FindPrompterLineForCursor(const std::string& textUtf8, size_t cursorByteOffset) {
    struct RawLine {
        size_t start = 0;
        size_t end = 0; // exclusive, excluding newline bytes
    };
    std::vector<RawLine> rawLines;
    const size_t n = textUtf8.size();
    size_t lineStart = 0;
    for (size_t i = 0; i < n; ++i) {
        if (textUtf8[i] == '\r' || textUtf8[i] == '\n') {
            rawLines.push_back(RawLine{lineStart, i});
            if (textUtf8[i] == '\r' && i + 1 < n && textUtf8[i + 1] == '\n') {
                ++i;
            }
            lineStart = i + 1;
        }
    }
    rawLines.push_back(RawLine{lineStart, n});

    const size_t clampedCursor = std::min(cursorByteOffset, n);

    // Determine which raw line holds the cursor.
    size_t rawIndex = rawLines.size() - 1;
    for (size_t i = 0; i < rawLines.size(); ++i) {
        if (clampedCursor <= rawLines[i].end) {
            rawIndex = i;
            break;
        }
    }

    std::vector<int> resolvedByRaw(rawLines.size(), -1);
    int resolvedCount = 0;
    for (size_t i = 0; i < rawLines.size(); ++i) {
        const std::string trimmed = TrimAsciiWhitespace(
            textUtf8.substr(rawLines[i].start, rawLines[i].end - rawLines[i].start));
        if (!trimmed.empty()) {
            resolvedByRaw[i] = resolvedCount++;
        }
    }
    if (resolvedCount == 0) {
        return 0;
    }
    if (resolvedByRaw[rawIndex] >= 0) {
        return resolvedByRaw[rawIndex];
    }

    // Cursor sits on a blank line: prefer the next non-empty line, then previous.
    for (size_t i = rawIndex + 1; i < rawLines.size(); ++i) {
        if (resolvedByRaw[i] >= 0) {
            return resolvedByRaw[i];
        }
    }
    for (size_t i = rawIndex; i-- > 0;) {
        if (resolvedByRaw[i] >= 0) {
            return resolvedByRaw[i];
        }
    }
    return 0;
}

PrompterViewport ComputePrompterViewport(int activeLine, size_t lineCount, int visibleLines) noexcept {
    PrompterViewport vp{};
    vp.visibleLines = std::clamp(visibleLines, 1, 3);
    if (lineCount == 0) {
        vp.firstLine = 0;
        vp.activeLine = 0;
        vp.activeRow = 0;
        return vp;
    }

    const int count = static_cast<int>(lineCount);
    vp.activeLine = std::clamp(activeLine, 0, count - 1);
    const int rows = std::min(vp.visibleLines, count);
    vp.visibleLines = rows;
    const int maxFirst = std::max(0, count - rows);
    const int centered = vp.activeLine - (rows - 1) / 2;
    vp.firstLine = std::clamp(centered, 0, maxFirst);
    vp.activeRow = vp.activeLine - vp.firstLine;
    return vp;
}

PrompterScrollState AdvancePrompterScroll(
    const PrompterScrollState& current,
    double deltaSeconds,
    int scrollSpeed,
    size_t lineCount) noexcept
{
    PrompterScrollState next = current;
    if (lineCount == 0) {
        next.offsetLines = 0.0;
        next.activeLine = 0;
        return next;
    }
    const int clampedSpeed = std::clamp(scrollSpeed, 10, 180);
    const double safeDelta = std::isfinite(deltaSeconds) ? std::max(0.0, deltaSeconds) : 0.0;
    const double maxLine = static_cast<double>(lineCount - 1);
    next.offsetLines = std::clamp(current.offsetLines + safeDelta * (clampedSpeed / 60.0), 0.0, maxLine);
    next.activeLine = std::clamp(static_cast<int>(std::floor(next.offsetLines)), 0, static_cast<int>(lineCount - 1));
    return next;
}

float ComputePrompterPixelOffset(double offsetLines, float lineHeight, float visibleRows) noexcept {
    if (!std::isfinite(offsetLines) || lineHeight <= 0.0f) {
        return 0.0f;
    }
    const double maxOffset = std::max(0.0, static_cast<double>(visibleRows) - 1.0);
    const double clamped = std::clamp(offsetLines, 0.0, maxOffset);
    return static_cast<float>(-clamped * lineHeight);
}

namespace {

// Decodes UTF-8 into code points, skipping malformed bytes.
std::u32string DecodeUtf8ForMatch(const std::string& textUtf8) {
    std::u32string out;
    out.reserve(textUtf8.size());
    size_t i = 0;
    const size_t n = textUtf8.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(textUtf8[i]);
        uint32_t cp = 0;
        size_t extra = 0;
        if (c < 0x80) {
            cp = c;
            extra = 0;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            extra = 3;
        } else {
            ++i;
            continue;
        }
        if (i + extra >= n) {
            break;
        }
        bool ok = true;
        for (size_t k = 1; k <= extra; ++k) {
            const unsigned char cc = static_cast<unsigned char>(textUtf8[i + k]);
            if ((cc & 0xC0) != 0x80) {
                ok = false;
                break;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) {
            ++i;
            continue;
        }
        i += extra + 1;
        out.push_back(static_cast<char32_t>(cp));
    }
    return out;
}

bool IsMatchKept(char32_t cp) noexcept {
    if (cp >= U'0' && cp <= U'9') return true;
    if (cp >= U'A' && cp <= U'Z') return true;
    if (cp >= U'a' && cp <= U'z') return true;
    // CJK unified ideographs, kana, hangul and other alphanumeric scripts.
    if (cp >= 0x00C0 && cp <= 0x024F) return true; // Latin extended
    if (cp >= 0x0370 && cp <= 0x03FF) return true; // Greek
    if (cp >= 0x0400 && cp <= 0x04FF) return true; // Cyrillic
    if (cp >= 0x3040 && cp <= 0x30FF) return true; // Hiragana / Katakana
    if (cp >= 0x3400 && cp <= 0x4DBF) return true; // CJK ext A
    if (cp >= 0x4E00 && cp <= 0x9FFF) return true; // CJK unified
    if (cp >= 0xAC00 && cp <= 0xD7AF) return true; // Hangul
    if (cp >= 0xF900 && cp <= 0xFAFF) return true; // CJK compat
    return false;
}

char32_t LowerAscii(char32_t cp) noexcept {
    if (cp >= U'A' && cp <= U'Z') {
        return cp - U'A' + U'a';
    }
    return cp;
}

// Small, bounded normalization for common Chinese homophone/near-homophone
// dictation confusions. It never downloads or embeds a dictionary; only
// in-memory character folding is applied before scoring.
char32_t CanonicalizeHomophone(char32_t cp) noexcept {
    switch (cp) {
        case U'的': case U'地': case U'得': return U'的';
        case U'他': case U'她': case U'它': return U'他';
        case U'在': case U'再': return U'在';
        case U'做': case U'作': return U'做';
        case U'吗': case U'嘛': return U'吗';
        case U'那': case U'哪': return U'那';
        case U'账': case U'帐': return U'账';
        case U'已': case U'以': return U'以';
        default: return cp;
    }
}

std::u32string NormalizeForMatch32(const std::string& textUtf8) {
    const std::u32string decoded = DecodeUtf8ForMatch(textUtf8);
    std::u32string out;
    out.reserve(decoded.size());
    for (char32_t cp : decoded) {
        if (IsMatchKept(cp)) {
            out.push_back(CanonicalizeHomophone(LowerAscii(cp)));
        }
    }
    return out;
}

size_t LongestCommonSubsequence(const std::u32string& a, const std::u32string& b) noexcept {
    if (a.empty() || b.empty()) {
        return 0;
    }
    // Rolling DP row keeps memory bounded for long lines.
    std::vector<size_t> prev(b.size() + 1, 0);
    std::vector<size_t> cur(b.size() + 1, 0);
    for (size_t i = 1; i <= a.size(); ++i) {
        cur[0] = 0;
        for (size_t j = 1; j <= b.size(); ++j) {
            if (a[i - 1] == b[j - 1]) {
                cur[j] = prev[j - 1] + 1;
            } else {
                cur[j] = std::max(prev[j], cur[j - 1]);
            }
        }
        prev.swap(cur);
    }
    return prev[b.size()];
}

constexpr double kSpeechMatchThreshold = 0.58;

struct MatchScore {
    double score = 0.0;
    size_t lcs = 0;
};

MatchScore ScoreNormalizedMatch(const std::u32string& speech, const std::u32string& line) noexcept {
    MatchScore out{};
    if (speech.empty() || line.empty()) {
        return out;
    }
    // A single recognized character against a longer line is noise-prone;
    // ignore it so short hallucinations never advance the script.
    if (speech.size() == 1 && line.size() > 1) {
        return out;
    }
    const size_t lcs = LongestCommonSubsequence(speech, line);
    if (lcs == 0) {
        return out;
    }
    const size_t minLen = std::min(speech.size(), line.size());
    const size_t maxLen = std::max(speech.size(), line.size());
    out.lcs = lcs;
    out.score = 0.5 * (static_cast<double>(lcs) / static_cast<double>(minLen)) +
                0.5 * (static_cast<double>(lcs) / static_cast<double>(maxLen));
    return out;
}

} // namespace

std::string NormalizeSpeechMatchText(const std::string& textUtf8) {
    const std::u32string normalized = NormalizeForMatch32(textUtf8);
    std::string out;
    out.reserve(normalized.size() * 3);
    for (char32_t cp : normalized) {
        const uint32_t v = static_cast<uint32_t>(cp);
        if (v < 0x80) {
            out.push_back(static_cast<char>(v));
        } else if (v < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (v >> 6)));
            out.push_back(static_cast<char>(0x80 | (v & 0x3F)));
        } else if (v < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (v >> 12)));
            out.push_back(static_cast<char>(0x80 | ((v >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (v & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (v >> 18)));
            out.push_back(static_cast<char>(0x80 | ((v >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((v >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (v & 0x3F)));
        }
    }
    return out;
}

double ScoreSpeechLineMatch(const std::string& normalizedSpeech, const std::string& normalizedLine) noexcept {
    return ScoreNormalizedMatch(DecodeUtf8ForMatch(normalizedSpeech), DecodeUtf8ForMatch(normalizedLine)).score;
}

SpeechFollowProgress AdvanceSpeechFollow(
    const SpeechFollowProgress& current,
    const std::string& recognizedTextUtf8,
    const std::vector<std::string>& linesUtf8,
    int maxForwardJump)
{
    SpeechFollowProgress next = current;
    next.matched = false;
    next.matchedLine = -1;
    next.score = 0.0;
    const int count = static_cast<int>(linesUtf8.size());
    if (count <= 0) {
        next.currentLine = 0;
        return next;
    }
    next.currentLine = std::clamp(current.currentLine, 0, count - 1);
    const std::u32string speech = NormalizeForMatch32(recognizedTextUtf8);
    if (speech.empty()) {
        return next;
    }
    const int jump = std::clamp(maxForwardJump, 0, 32);
    const int last = std::min(count - 1, next.currentLine + jump);
    int bestLine = -1;
    double bestScore = 0.0;
    for (int i = next.currentLine; i <= last; ++i) {
        const std::u32string line = NormalizeForMatch32(linesUtf8[static_cast<size_t>(i)]);
        if (line.empty()) {
            continue;
        }
        const MatchScore match = ScoreNormalizedMatch(speech, line);
        if (match.score <= 0.0) {
            continue;
        }
        // Require at least two matched characters when both inputs allow it;
        // single-character scripts/lines can still match on one character.
        const size_t needed = std::min<size_t>(2, std::min(speech.size(), line.size()));
        if (match.lcs < needed) {
            continue;
        }
        // Near-ties prefer the earlier (nearer) line so adjacent lines sharing
        // common phrases do not cause accidental skips.
        if (bestLine < 0 || match.score > bestScore + 0.05) {
            bestScore = match.score;
            bestLine = i;
        }
    }
    if (bestLine >= 0 && bestScore >= kSpeechMatchThreshold) {
        next.matched = true;
        next.matchedLine = bestLine;
        next.score = bestScore;
        next.currentLine = std::max(next.currentLine, bestLine);
    }
    return next;
}

bool ShouldDegradeSpeechFollowByNoMatch(
    bool sessionActive,
    bool paused,
    double secondsSinceMatch,
    double timeoutSec) noexcept
{
    if (!sessionActive || paused) {
        return false;
    }
    if (!std::isfinite(secondsSinceMatch) || secondsSinceMatch <= 0.0) {
        return false;
    }
    if (!std::isfinite(timeoutSec) || timeoutSec <= 0.0) {
        return false;
    }
    return secondsSinceMatch >= timeoutSec;
}

SpeechFollowDecision ResolveSpeechFollow(bool requested, bool runtimeAvailable, bool languagePackAvailable) {
    SpeechFollowDecision decision{};
    decision.requested = requested;
    if (!requested) {
        decision.active = false;
        decision.availability = SpeechFollowAvailability::Available;
        return decision;
    }
    if (!runtimeAvailable) {
        decision.active = false;
        decision.availability = SpeechFollowAvailability::UnavailableNoRuntime;
        decision.hint = "未检测到系统离线语音识别组件，已自动切换为快捷键/匀速滚动提词。";
        return decision;
    }
    if (!languagePackAvailable) {
        decision.active = false;
        decision.availability = SpeechFollowAvailability::UnavailableNoLanguagePack;
        decision.hint = "未检测到已安装的 Windows 离线语音识别语言包，已自动切换为快捷键/匀速滚动提词。";
        return decision;
    }
    decision.active = true;
    decision.availability = SpeechFollowAvailability::Available;
    return decision;
}

} // namespace mortalsc
