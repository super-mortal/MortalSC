#pragma once

#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace mortalsc {

class RecordingTimeline;

struct InputModifiers {
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    bool win = false;
};

// Canonical modifier string, e.g. "Ctrl+Alt+Shift".
std::string FormatInputModifiers(const InputModifiers& mods);

struct MouseEventRecord {
    int64_t tMs = 0;
    std::string type; // "move", "down", "up"
    int32_t x = 0;
    int32_t y = 0;
    std::string button; // "", "left", "right", "middle", "x1", "x2"
    std::string mods;
    int32_t cursorShapeId = 0;
    bool visible = false;
};

struct KeyEventRecord {
    int64_t tMs = 0;
    std::string kind; // "combo" or "modifier"
    std::string mods;
    // Canonical shortcut token (e.g. "Ctrl+Shift+K"). Never contains typed text.
    std::string combo;
};

// Serializes one JSON object per line. These functions intentionally have no
// field capable of carrying typed characters or window text.
std::string FormatMouseEventJsonLine(const MouseEventRecord& ev);
std::string FormatKeyEventJsonLine(const KeyEventRecord& ev);

// Cursor shape IDs matching standard Windows cursors and a renderer hint name.
// v0.7 compositing can map these IDs to a vector cursor renderer.
int32_t CursorShapeIdForHandle(void* hCursor);
const char* CursorShapeName(int32_t shapeId) noexcept;

// Three-state result for password-focus detection. Unknown is treated as
// password context (fail-closed) by ShouldSuppressKeyCaptureState.
enum class PasswordFocusState {
    No = 0,
    Yes = 1,
    Unknown = 2
};

// Pure privacy decision: key capture is skipped whenever any password/secure
// context indicator is active.
bool ShouldSuppressKeyCapture(bool windowEsPassword, bool uiaIsPassword, bool secureDesktop) noexcept;
// Fail-closed decision: only releases capture when both the focused-child
// style check and the UIA check conclusively report "not a password field"
// and the desktop is the normal interactive desktop.
bool ShouldSuppressKeyCaptureState(
    PasswordFocusState childEsPassword,
    PasswordFocusState uiaIsPassword,
    bool secureDesktop) noexcept;
// Pure helper: classifies a focused child window's style. When no focused
// window is available the state is Unknown (fail-closed).
PasswordFocusState ClassifyFocusedWindowStyle(bool hasFocusedWindow, uint32_t windowStyle) noexcept;
bool IsPasswordControlStyle(uint32_t windowStyle) noexcept;
// Only the normal "Default" input desktop is capturable; Winlogon/UAC desktops suppress capture.
bool IsSecureDesktopName(const std::string& desktopNameUtf8) noexcept;

// Virtual-key to a safe non-text token (letters/digits/function keys/punctuation names).
// Used only for combo labels; typed characters are never logged.
std::string VirtualKeyComboToken(uint32_t virtualKey);

// Pure classification for the privacy-safe "typing" cadence pulse: true for
// letters, digits, Space/Backspace and the US/ISO OEM punctuation keys (including
// VK_OEM_102 `<>` on ISO keyboards). Enter/Tab, navigation, function keys, numpad
// and modifiers are not typing-cadence keys. No character or scancode is involved.
bool IsTypingCadenceKey(uint32_t virtualKey) noexcept;

struct EventCaptureConfig {
    std::string eventsDirUtf8;
    const RecordingTimeline* timeline = nullptr;
    bool captureMouse = true;
    bool captureKeys = false; // default OFF
};

struct EventCaptureStats {
    uint64_t mouseEventsWritten = 0;
    uint64_t keyEventsWritten = 0;
    uint64_t keyEventsSuppressed = 0;
    bool keyCaptureEnabled = false;
    bool mouseCaptureEnabled = false;
};

// Polling mouse trajectory / button / cursor shape recorder plus default-off
// modifier-combo keyboard hint recorder. Password fields (ES_PASSWORD), UIA
// IsPassword and secure desktops suppress all key events. No typed text is
// ever read from controls or written to disk.
class InputEventCapture {
public:
    InputEventCapture();
    ~InputEventCapture();

    InputEventCapture(const InputEventCapture&) = delete;
    InputEventCapture& operator=(const InputEventCapture&) = delete;

    ErrorInfo Start(const EventCaptureConfig& config);
    void Stop();
    EventCaptureStats GetStats() const;

private:
    void CaptureLoop();

    EventCaptureConfig config_{};
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::thread thread_;
    std::atomic<uint64_t> mouseEventsWritten_{0};
    std::atomic<uint64_t> keyEventsWritten_{0};
    std::atomic<uint64_t> keyEventsSuppressed_{0};
};

} // namespace mortalsc
