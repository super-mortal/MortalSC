#pragma once

#include "mortalsc/types.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mortalsc {

// Modifier bit flags match Win32 RegisterHotKey / HOT_KEY_MODIFIERS values.
constexpr uint32_t kHotkeyModAlt = 0x0001;
constexpr uint32_t kHotkeyModControl = 0x0002;
constexpr uint32_t kHotkeyModShift = 0x0004;
constexpr uint32_t kHotkeyModWin = 0x0008;
constexpr uint32_t kHotkeyModNoRepeat = 0x4000;
constexpr uint32_t kHotkeyModifierMask = kHotkeyModAlt | kHotkeyModControl | kHotkeyModShift | kHotkeyModWin;

enum class HotkeyAction {
    StartStopRecording = 0,
    PauseResume = 1,
    AddMarker = 2,
    ToggleMainWindow = 3
};

constexpr size_t kHotkeyActionCount = 4;

struct HotkeyBinding {
    uint32_t modifiers = 0; // kHotkeyMod* flags (kHotkeyModNoRepeat ignored for identity)
    uint32_t virtualKey = 0; // Win32 virtual-key code

    bool IsValid() const noexcept;
    uint32_t NormalizedModifiers() const noexcept { return modifiers & kHotkeyModifierMask; }
    uint32_t EffectiveModifiers() const noexcept { return NormalizedModifiers() | kHotkeyModNoRepeat; }

    bool operator==(const HotkeyBinding& other) const noexcept {
        return IsValid() && other.IsValid() &&
               NormalizedModifiers() == other.NormalizedModifiers() &&
               virtualKey == other.virtualKey;
    }
    bool operator!=(const HotkeyBinding& other) const noexcept { return !(*this == other); }
};

struct HotkeySettings {
    std::array<HotkeyBinding, kHotkeyActionCount> bindings{};

    HotkeyBinding& operator[](HotkeyAction action) noexcept {
        return bindings[static_cast<size_t>(action)];
    }
    const HotkeyBinding& operator[](HotkeyAction action) const noexcept {
        return bindings[static_cast<size_t>(action)];
    }
};

struct HotkeyConflict {
    HotkeyAction first = HotkeyAction::StartStopRecording;
    HotkeyAction second = HotkeyAction::StartStopRecording;
};

// Parses a human-readable hotkey string such as "Ctrl+Alt+R", "Ctrl+Shift+F9" or "Alt+Space".
// Requires at least one modifier (or a function key F1-F24) and exactly one non-modifier key.
Result<HotkeyBinding> ParseHotkey(std::string_view text);

// Serializes in canonical order: Ctrl+Alt+Shift+Win+Key.
std::string SerializeHotkey(const HotkeyBinding& binding);

// Returns a canonical key name ("A", "F9", "Space", ...), or empty string for unknown keys.
std::string HotkeyKeyName(uint32_t virtualKey);

// Default global hotkeys: Ctrl+Alt+R (start/stop), Ctrl+Alt+P (pause/resume),
// Ctrl+Alt+M (marker), Ctrl+Alt+H (show/hide main window).
HotkeySettings DefaultHotkeySettings();

// Returns all pairs of actions that resolve to the same modifier+key combination.
std::vector<HotkeyConflict> FindHotkeyConflicts(const HotkeySettings& settings);

// Returns the conflicting action paired with the given action, or false if unique.
bool FindConflictForAction(
    const HotkeySettings& settings,
    HotkeyAction action,
    HotkeyAction& outOtherAction);

} // namespace mortalsc
