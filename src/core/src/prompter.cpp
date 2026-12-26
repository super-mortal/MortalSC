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
