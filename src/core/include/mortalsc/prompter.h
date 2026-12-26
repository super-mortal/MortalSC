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

} // namespace mortalsc
