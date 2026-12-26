#include "mortalsc/hotkeys.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace mortalsc {

namespace {

std::string TrimAscii(std::string_view text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

std::string UpperAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    return s;
}

struct NamedKey {
    const char* name;
    uint32_t vk;
};

constexpr NamedKey kNamedKeys[] = {
    {"SPACE", 0x20},
    {"TAB", 0x09},
    {"ENTER", 0x0D},
    {"RETURN", 0x0D},
    {"ESC", 0x1B},
    {"ESCAPE", 0x1B},
    {"BACKSPACE", 0x08},
    {"BACK", 0x08},
    {"DELETE", 0x2E},
    {"DEL", 0x2E},
    {"INSERT", 0x2D},
    {"INS", 0x2D},
    {"HOME", 0x24},
    {"END", 0x23},
    {"PAGEUP", 0x21},
    {"PGUP", 0x21},
    {"PAGEDOWN", 0x22},
    {"PGDN", 0x22},
    {"UP", 0x26},
    {"DOWN", 0x28},
    {"LEFT", 0x25},
    {"RIGHT", 0x27},
    {"PRINTSCREEN", 0x2C},
    {"PRTSC", 0x2C},
    {"PRINT", 0x2C},
    {"PAUSE", 0x13},
    {"SCROLLLOCK", 0x91},
    {"SCROLL", 0x91},
    {"NUMLOCK", 0x90},
    {"CAPSLOCK", 0x14},
    {"MINUS", 0xBD},
    {"EQUALS", 0xBB},
    {"COMMA", 0xBC},
    {"PERIOD", 0xBE},
    {"SLASH", 0xBF},
    {"SEMICOLON", 0xBA},
    {"QUOTE", 0xDE},
    {"BRACKETLEFT", 0xDB},
    {"BRACKETRIGHT", 0xDD},
    {"BACKSLASH", 0xDC},
    {"TILDE", 0xC0},
};

bool ParseKeyToken(const std::string& token, uint32_t& outVk) {
    const std::string upper = UpperAscii(token);
    if (upper.empty()) {
        return false;
    }
    if (upper.size() == 1) {
        const char c = upper[0];
        if (c >= 'A' && c <= 'Z') {
            outVk = static_cast<uint32_t>(c);
            return true;
        }
        if (c >= '0' && c <= '9') {
            outVk = static_cast<uint32_t>(c);
            return true;
        }
        return false;
    }
    if (upper.size() >= 2 && upper[0] == 'F') {
        bool digits = true;
        for (size_t i = 1; i < upper.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(upper[i]))) {
                digits = false;
                break;
            }
        }
        if (digits) {
            const int fn = std::atoi(upper.c_str() + 1);
            if (fn >= 1 && fn <= 24) {
                outVk = static_cast<uint32_t>(0x70 + (fn - 1));
                return true;
            }
            return false;
        }
    }
    for (const auto& named : kNamedKeys) {
        if (upper == named.name) {
            outVk = named.vk;
            return true;
        }
    }
    return false;
}

bool IsFunctionKey(uint32_t vk) noexcept {
    return vk >= 0x70 && vk <= 0x87;
}

} // namespace

bool HotkeyBinding::IsValid() const noexcept {
    if (virtualKey == 0) {
        return false;
    }
    if ((modifiers & ~kHotkeyModifierMask) != 0 && (modifiers & ~(kHotkeyModifierMask | kHotkeyModNoRepeat)) != 0) {
        return false;
    }
    const uint32_t normalized = NormalizedModifiers();
    if (normalized == 0 && !IsFunctionKey(virtualKey)) {
        return false;
    }
    if (virtualKey > 0xFE) {
        return false;
    }
    // A bare modifier as the key is never valid.
    switch (virtualKey) {
        case 0x10: // VK_SHIFT
        case 0x11: // VK_CONTROL
        case 0x12: // VK_MENU
        case 0x5B: // VK_LWIN
        case 0x5C: // VK_RWIN
            return false;
        default:
            break;
    }
    return true;
}

Result<HotkeyBinding> ParseHotkey(std::string_view text) {
    const std::string trimmed = TrimAscii(text);
    if (trimmed.empty()) {
        return Result<HotkeyBinding>::Failure(ErrorCode::InvalidArgument, "Hotkey text is empty.");
    }

    HotkeyBinding binding{};
    bool hasKey = false;
    size_t start = 0;
    while (start <= trimmed.size()) {
        const size_t plus = trimmed.find('+', start);
        const size_t end = (plus == std::string::npos) ? trimmed.size() : plus;
        const std::string token = TrimAscii(std::string_view(trimmed).substr(start, end - start));
        if (token.empty()) {
            return Result<HotkeyBinding>::Failure(ErrorCode::InvalidArgument, "Hotkey contains an empty token.");
        }
        const std::string upper = UpperAscii(token);
        uint32_t mod = 0;
        if (upper == "CTRL" || upper == "CONTROL") mod = kHotkeyModControl;
        else if (upper == "ALT" || upper == "MENU") mod = kHotkeyModAlt;
        else if (upper == "SHIFT") mod = kHotkeyModShift;
        else if (upper == "WIN" || upper == "WINDOWS" || upper == "SUPER") mod = kHotkeyModWin;

        if (mod != 0) {
            if ((binding.modifiers & mod) != 0) {
                return Result<HotkeyBinding>::Failure(ErrorCode::InvalidArgument, "Hotkey contains a duplicate modifier.");
            }
            binding.modifiers |= mod;
        } else {
            uint32_t vk = 0;
            if (!ParseKeyToken(token, vk)) {
                return Result<HotkeyBinding>::Failure(ErrorCode::InvalidArgument, "Unknown hotkey key: " + token);
            }
            if (hasKey) {
                return Result<HotkeyBinding>::Failure(ErrorCode::InvalidArgument, "Hotkey must contain exactly one key.");
            }
            binding.virtualKey = vk;
            hasKey = true;
        }

        if (plus == std::string::npos) {
            break;
        }
        start = plus + 1;
    }

    if (!hasKey) {
        return Result<HotkeyBinding>::Failure(ErrorCode::InvalidArgument, "Hotkey is missing a key.");
    }
    if (!binding.IsValid()) {
        return Result<HotkeyBinding>::Failure(
            ErrorCode::InvalidArgument,
            "Hotkey requires Ctrl, Alt, Shift or Win (or a function key F1-F24).");
    }
    return Result<HotkeyBinding>::Success(binding);
}

std::string HotkeyKeyName(uint32_t virtualKey) {
    if (virtualKey >= 'A' && virtualKey <= 'Z') {
        return std::string(1, static_cast<char>(virtualKey));
    }
    if (virtualKey >= '0' && virtualKey <= '9') {
        return std::string(1, static_cast<char>(virtualKey));
    }
    if (IsFunctionKey(virtualKey)) {
        return "F" + std::to_string(virtualKey - 0x70 + 1);
    }
    switch (virtualKey) {
        case 0x20: return "Space";
        case 0x09: return "Tab";
        case 0x0D: return "Enter";
        case 0x1B: return "Esc";
        case 0x08: return "Backspace";
        case 0x2E: return "Delete";
        case 0x2D: return "Insert";
        case 0x24: return "Home";
        case 0x23: return "End";
        case 0x21: return "PageUp";
        case 0x22: return "PageDown";
        case 0x26: return "Up";
        case 0x28: return "Down";
        case 0x25: return "Left";
        case 0x27: return "Right";
        case 0x2C: return "PrintScreen";
        case 0x13: return "Pause";
        case 0x91: return "ScrollLock";
        case 0x90: return "NumLock";
        case 0x14: return "CapsLock";
        case 0xBD: return "Minus";
        case 0xBB: return "Equals";
        case 0xBC: return "Comma";
        case 0xBE: return "Period";
        case 0xBF: return "Slash";
        case 0xBA: return "Semicolon";
        case 0xDE: return "Quote";
        case 0xDB: return "BracketLeft";
        case 0xDD: return "BracketRight";
        case 0xDC: return "Backslash";
        case 0xC0: return "Tilde";
        default: return {};
    }
}

std::string SerializeHotkey(const HotkeyBinding& binding) {
    if (!binding.IsValid()) {
        return {};
    }
    std::string out;
    const uint32_t mods = binding.NormalizedModifiers();
    auto append = [&](const char* token) {
        if (!out.empty()) {
            out.push_back('+');
        }
        out += token;
    };
    if ((mods & kHotkeyModControl) != 0) append("Ctrl");
    if ((mods & kHotkeyModAlt) != 0) append("Alt");
    if ((mods & kHotkeyModShift) != 0) append("Shift");
    if ((mods & kHotkeyModWin) != 0) append("Win");
    const std::string keyName = HotkeyKeyName(binding.virtualKey);
    if (keyName.empty()) {
        return {};
    }
    append(keyName.c_str());
    return out;
}

HotkeySettings DefaultHotkeySettings() {
    HotkeySettings settings{};
    settings[HotkeyAction::StartStopRecording] = HotkeyBinding{kHotkeyModControl | kHotkeyModAlt, 'R'};
    settings[HotkeyAction::PauseResume] = HotkeyBinding{kHotkeyModControl | kHotkeyModAlt, 'P'};
    settings[HotkeyAction::AddMarker] = HotkeyBinding{kHotkeyModControl | kHotkeyModAlt, 'M'};
    settings[HotkeyAction::ToggleMainWindow] = HotkeyBinding{kHotkeyModControl | kHotkeyModAlt, 'H'};
    return settings;
}

std::vector<HotkeyConflict> FindHotkeyConflicts(const HotkeySettings& settings) {
    std::vector<HotkeyConflict> conflicts;
    for (size_t i = 0; i < kHotkeyActionCount; ++i) {
        const HotkeyBinding& a = settings.bindings[i];
        if (!a.IsValid()) {
            continue;
        }
        for (size_t j = i + 1; j < kHotkeyActionCount; ++j) {
            const HotkeyBinding& b = settings.bindings[j];
            if (!b.IsValid()) {
                continue;
            }
            if (a == b) {
                conflicts.push_back(HotkeyConflict{
                    static_cast<HotkeyAction>(i),
                    static_cast<HotkeyAction>(j)});
            }
        }
    }
    return conflicts;
}

bool FindConflictForAction(
    const HotkeySettings& settings,
    HotkeyAction action,
    HotkeyAction& outOtherAction)
{
    const HotkeyBinding& target = settings[action];
    if (!target.IsValid()) {
        return false;
    }
    for (size_t i = 0; i < kHotkeyActionCount; ++i) {
        const HotkeyAction other = static_cast<HotkeyAction>(i);
        if (other == action) {
            continue;
        }
        if (target == settings[other]) {
            outOtherAction = other;
            return true;
        }
    }
    return false;
}

} // namespace mortalsc
