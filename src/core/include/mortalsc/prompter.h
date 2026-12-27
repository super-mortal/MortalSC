#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mortalsc {

// User-tunable overlay preferences shared by the memo note and teleprompter.
struct PrompterSettings {
    float fontSize = 28.0f;      // 16..40 px
    float backgroundOpacity = 0.86f; // 0.25..1.0
    int visibleLines = 3;        // 1..3 highlighted lines
    int scrollSpeed = 45;        // 10..180 lines per minute
    bool speechFollow = false;   // optional Windows offline speech follow
};

// Clamps every field into its supported visual range.
PrompterSettings SanitizePrompterSettings(const PrompterSettings& input) noexcept;

// Splits UTF-8 script text into non-empty trimmed lines.
// CRLF and lone CR newlines are normalized before splitting.
std::vector<std::string> SplitPrompterLines(const std::string& textUtf8);

// Maps a UTF-8 byte cursor offset inside the original script text to the index
// of the resolved (non-empty) prompter line that the cursor is currently on.
// Returns 0 when there is no usable line; never returns an out-of-range index.
int FindPrompterLineForCursor(const std::string& textUtf8, size_t cursorByteOffset);

struct PrompterViewport {
    int firstLine = 0;     // index of the topmost visible line
    int activeLine = 0;    // index of the highlighted reading line
    int activeRow = 0;     // zero-based row inside the viewport
    int visibleLines = 1;  // clamped 1..3
};

// Computes the visible window around the active line. The active line is
// vertically centered whenever enough lines exist above and below.
PrompterViewport ComputePrompterViewport(int activeLine, size_t lineCount, int visibleLines) noexcept;

struct PrompterScrollState {
    double offsetLines = 0.0; // continuous reading position in line units
    int activeLine = 0;       // floor(offsetLines), clamped to available lines
};

// Advances smooth auto-scroll by deltaSeconds at scrollSpeed lines per minute.
// The returned activeLine stays within [0, max(0, lineCount - 1)].
PrompterScrollState AdvancePrompterScroll(
    const PrompterScrollState& current,
    double deltaSeconds,
    int scrollSpeed,
    size_t lineCount) noexcept;

// Converts a fractional line offset into a pixel scroll offset (sub-line smoothness).
float ComputePrompterPixelOffset(double offsetLines, float lineHeight, float visibleRows) noexcept;

enum class SpeechFollowAvailability {
    Available = 0,
    UnavailableNoRuntime = 1,
    UnavailableNoLanguagePack = 2
};

struct SpeechFollowDecision {
    bool requested = false;
    bool active = false;
    SpeechFollowAvailability availability = SpeechFollowAvailability::Available;
    std::string hint; // user-facing fallback explanation when requested but inactive
};

// Decides whether speech-follow can be enabled without external model bundles.
// When unavailable, gracefully falls back to manual / constant-speed scrolling.
SpeechFollowDecision ResolveSpeechFollow(bool requested, bool runtimeAvailable, bool languagePackAvailable);

// Normalizes UTF-8 text for speech-line matching: ASCII letters are lowercased,
// whitespace/punctuation/symbols are removed, and Unicode letters/digits (CJK)
// are kept. Only in-memory text is processed; nothing is logged or persisted.
std::string NormalizeSpeechMatchText(const std::string& textUtf8);

// Scores how well recognized speech matches a single prompter line.
// Returns a value in [0.0, 1.0]; 0.0 for empty inputs.
double ScoreSpeechLineMatch(const std::string& normalizedSpeech, const std::string& normalizedLine) noexcept;

struct SpeechFollowProgress {
    int currentLine = 0; // current reading line, clamped by callers/state machine
    bool matched = false; // latest recognized utterance matched a candidate line
    int matchedLine = -1; // candidate line matched by the latest utterance (-1 = none)
    double score = 0.0;  // best match score in [0.0, 1.0]
};

// Advances speech-follow progress using a recognized utterance. Matching is
// forward-only within [currentLine, currentLine + maxForwardJump] so noise or
// repeated phrases never scroll backwards. Returns the updated progress.
SpeechFollowProgress AdvanceSpeechFollow(
    const SpeechFollowProgress& current,
    const std::string& recognizedTextUtf8,
    const std::vector<std::string>& linesUtf8,
    int maxForwardJump = 3);

// Pure no-match timeout rule: while a local recognition session is active and
// not paused, degrade to constant-speed scrolling after timeoutSec without a
// matched utterance. Non-finite or non-positive inputs never trigger degradation.
bool ShouldDegradeSpeechFollowByNoMatch(
    bool sessionActive,
    bool paused,
    double secondsSinceMatch,
    double timeoutSec = 8.0) noexcept;

} // namespace mortalsc
