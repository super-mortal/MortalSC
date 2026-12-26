#include "mortalsc/desktop_guard.h"
#include "mortalsc/app_paths.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace mortalsc {

namespace {

bool IsJsonWhitespace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

int HexDigit(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void AppendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// Minimal strict JSON reader for the recovery marker. Only complete,
// well-formed objects with exact types for every required field are accepted;
// truncated, duplicated or wrongly-typed fields are treated as corruption.
struct StrictJsonReader {
    const std::string& text;
    size_t pos = 0;
    int depth = 0;

    void SkipWhitespace() noexcept {
        while (pos < text.size() && IsJsonWhitespace(text[pos])) {
            ++pos;
        }
    }

    bool Consume(char expected) noexcept {
        if (pos < text.size() && text[pos] == expected) {
            ++pos;
            return true;
        }
        return false;
    }

    bool ParseString(std::string& out) {
        if (pos >= text.size() || text[pos] != '"') {
            return false;
        }
        ++pos;
        out.clear();
        while (pos < text.size()) {
            const unsigned char c = static_cast<unsigned char>(text[pos++]);
            if (c == '"') {
                return true;
            }
            if (c < 0x20) {
                return false;
            }
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (pos >= text.size()) {
                return false;
            }
            const char esc = text[pos++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (pos + 4 > text.size()) {
                        return false;
                    }
                    uint32_t cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        const int d = HexDigit(text[pos + static_cast<size_t>(i)]);
                        if (d < 0) {
                            return false;
                        }
                        cp = (cp << 4) | static_cast<uint32_t>(d);
                    }
                    pos += 4;
                    AppendUtf8Codepoint(out, cp);
                    break;
                }
                default:
                    return false;
            }
        }
        return false;
    }

    bool ParseIntegerToken(int& outValue) {
        const size_t start = pos;
        if (pos < text.size() && text[pos] == '-') {
            ++pos;
        }
        if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') {
            return false;
        }
        if (text[pos] == '0') {
            ++pos;
            if (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
                return false; // leading zeros are not valid JSON
            }
        } else {
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
                ++pos;
            }
        }
        // Integers only: fractions/exponents are not valid for the version field.
        if (pos < text.size() && (text[pos] == '.' || text[pos] == 'e' || text[pos] == 'E')) {
            return false;
        }
        try {
            outValue = std::stoi(text.substr(start, pos - start));
        } catch (...) {
            return false;
        }
        return true;
    }

    bool ParseBool(bool& outValue) {
        if (text.compare(pos, 4, "true") == 0) {
            pos += 4;
            outValue = true;
            return true;
        }
        if (text.compare(pos, 5, "false") == 0) {
            pos += 5;
            outValue = false;
            return true;
        }
        return false;
    }

    bool ParseNumber() {
        if (pos < text.size() && text[pos] == '-') {
            ++pos;
        }
        if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') {
            return false;
        }
        if (text[pos] == '0') {
            ++pos;
        } else {
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
                ++pos;
            }
        }
        if (pos < text.size() && text[pos] == '.') {
            ++pos;
            if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') {
                return false;
            }
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
                ++pos;
            }
        }
        if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E')) {
            ++pos;
            if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) {
                ++pos;
            }
            if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') {
                return false;
            }
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
                ++pos;
            }
        }
        return true;
    }

    bool SkipValue() {
        if (depth >= 32) {
            return false;
        }
        SkipWhitespace();
        if (pos >= text.size()) {
            return false;
        }
        const char c = text[pos];
        if (c == '{') {
            ++pos;
            ++depth;
            SkipWhitespace();
            if (Consume('}')) {
                --depth;
                return true;
            }
            while (true) {
                std::string key;
                SkipWhitespace();
                if (!ParseString(key)) {
                    return false;
                }
                SkipWhitespace();
                if (!Consume(':') || !SkipValue()) {
                    return false;
                }
                SkipWhitespace();
                if (Consume(',')) {
                    continue;
                }
                if (Consume('}')) {
                    --depth;
                    return true;
                }
                return false;
            }
        }
        if (c == '[') {
            ++pos;
            ++depth;
            SkipWhitespace();
            if (Consume(']')) {
                --depth;
                return true;
            }
            while (true) {
                if (!SkipValue()) {
                    return false;
                }
                SkipWhitespace();
                if (Consume(',')) {
                    continue;
                }
                if (Consume(']')) {
                    --depth;
                    return true;
                }
                return false;
            }
        }
        if (c == '"') {
            std::string ignored;
            return ParseString(ignored);
        }
        if (text.compare(pos, 4, "true") == 0) {
            pos += 4;
            return true;
        }
        if (text.compare(pos, 5, "false") == 0) {
            pos += 5;
            return true;
        }
        if (text.compare(pos, 4, "null") == 0) {
            pos += 4;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return ParseNumber();
        }
        return false;
    }
};

} // namespace

bool Win32DesktopGuardBackend::SetDesktopIconsVisible(bool visible) {
    HWND progman = FindWindowW(L"Progman", nullptr);
    HWND defView = nullptr;
    if (progman) {
        defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    }
    if (!defView) {
        // Desktop icon host may be parented under a WorkerW window on newer shell layouts.
        HWND worker = nullptr;
        while ((worker = FindWindowExW(nullptr, worker, L"WorkerW", nullptr)) != nullptr) {
            defView = FindWindowExW(worker, nullptr, L"SHELLDLL_DefView", nullptr);
            if (defView) {
                break;
            }
        }
    }
    if (!defView) {
        return false;
    }
    HWND listView = FindWindowExW(defView, nullptr, L"SysListView32", nullptr);
    if (!listView) {
        return false;
    }
    ShowWindow(listView, visible ? SW_SHOW : SW_HIDE);
    return true;
}

bool Win32DesktopGuardBackend::IsTaskbarAutoHideEnabled() {
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    const UINT_PTR state = SHAppBarMessage(ABM_GETSTATE, &abd);
    return (state & ABS_AUTOHIDE) != 0;
}

bool Win32DesktopGuardBackend::SetTaskbarAutoHideEnabled(bool enable) {
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.lParam = enable ? (ABS_AUTOHIDE | ABS_ALWAYSONTOP) : ABS_ALWAYSONTOP;
    return SHAppBarMessage(ABM_SETSTATE, &abd) != 0;
}

DesktopIconGuard::DesktopIconGuard(const std::string& markerPathUtf8, DesktopGuardBackend* backend) {
    if (backend) {
        backend_ = backend;
    } else {
        ownedBackend_ = std::make_unique<Win32DesktopGuardBackend>();
        backend_ = ownedBackend_.get();
    }

    if (!markerPathUtf8.empty()) {
        markerPathUtf8_ = markerPathUtf8;
    } else {
        std::filesystem::path p = PathFromUtf8(GetConfigDirUtf8()) / L"desktop_guard.json";
        markerPathUtf8_ = PathToUtf8(p);
    }
}

DesktopIconGuard::~DesktopIconGuard() = default;

std::string DesktopIconGuard::SerializeMarkerState(const DesktopGuardState& state) {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"version\": 1,\n";
    oss << "  \"active\": " << (state.active ? "true" : "false") << ",\n";
    oss << "  \"iconsHidden\": " << (state.iconsHidden ? "true" : "false") << ",\n";
    oss << "  \"taskbarAutoHideChanged\": " << (state.taskbarAutoHideChanged ? "true" : "false") << ",\n";
    oss << "  \"originalTaskbarAutoHide\": " << (state.originalTaskbarAutoHide ? "true" : "false") << "\n";
    oss << "}\n";
    return oss.str();
}

bool DesktopIconGuard::ParseMarkerState(const std::string& jsonText, DesktopGuardState& outState) {
    size_t start = 0;
    if (jsonText.size() >= 3 &&
        static_cast<unsigned char>(jsonText[0]) == 0xEF &&
        static_cast<unsigned char>(jsonText[1]) == 0xBB &&
        static_cast<unsigned char>(jsonText[2]) == 0xBF) {
        start = 3;
    }
    StrictJsonReader reader{jsonText, start, 0};
    reader.SkipWhitespace();
    if (!reader.Consume('{')) {
        return false;
    }
    reader.SkipWhitespace();

    DesktopGuardState parsed{};
    bool hasVersion = false;
    bool hasActive = false;
    bool hasIconsHidden = false;
    bool hasTaskbarChanged = false;
    bool hasOriginalTaskbar = false;
    bool seenVersion = false;
    bool seenActive = false;
    bool seenIcons = false;
    bool seenTaskbar = false;
    bool seenOriginal = false;
    std::unordered_set<std::string> seenKeys;

    if (!reader.Consume('}')) {
        while (true) {
            reader.SkipWhitespace();
            std::string key;
            if (!reader.ParseString(key)) {
                return false;
            }
            // Duplicate keys (including unknown ones) make the marker ambiguous.
            if (!seenKeys.insert(key).second) {
                return false;
            }
            reader.SkipWhitespace();
            if (!reader.Consume(':')) {
                return false;
            }
            reader.SkipWhitespace();

            if (key == "version") {
                if (seenVersion) return false;
                seenVersion = true;
                int version = 0;
                if (!reader.ParseIntegerToken(version) || version != 1) {
                    return false;
                }
                hasVersion = true;
            } else if (key == "active") {
                if (seenActive) return false;
                seenActive = true;
                if (!reader.ParseBool(parsed.active)) return false;
                hasActive = true;
            } else if (key == "iconsHidden") {
                if (seenIcons) return false;
                seenIcons = true;
                if (!reader.ParseBool(parsed.iconsHidden)) return false;
                hasIconsHidden = true;
            } else if (key == "taskbarAutoHideChanged") {
                if (seenTaskbar) return false;
                seenTaskbar = true;
                if (!reader.ParseBool(parsed.taskbarAutoHideChanged)) return false;
                hasTaskbarChanged = true;
            } else if (key == "originalTaskbarAutoHide") {
                if (seenOriginal) return false;
                seenOriginal = true;
                if (!reader.ParseBool(parsed.originalTaskbarAutoHide)) return false;
                hasOriginalTaskbar = true;
            } else {
                if (!reader.SkipValue()) {
                    return false;
                }
            }

            reader.SkipWhitespace();
            if (reader.Consume(',')) {
                continue; // a trailing comma fails in ParseString on the next iteration
            }
            if (reader.Consume('}')) {
                break;
            }
            return false;
        }
    }

    reader.SkipWhitespace();
    if (reader.pos != jsonText.size()) {
        return false; // trailing garbage after the closing brace
    }
    if (!hasVersion || !hasActive || !hasIconsHidden || !hasTaskbarChanged || !hasOriginalTaskbar) {
        return false;
    }
    outState = parsed;
    return true;
}

bool DesktopIconGuard::MarkerExists() const {
    std::error_code ec;
    return std::filesystem::exists(PathFromUtf8(markerPathUtf8_), ec);
}

bool DesktopIconGuard::ReadMarker(std::string& outText) const {
    std::ifstream ifs(PathFromUtf8(markerPathUtf8_), std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::ostringstream buffer;
    buffer << ifs.rdbuf();
    outText = buffer.str();
    return true;
}

bool DesktopIconGuard::WriteMarker(const DesktopGuardState& state) {
    const std::filesystem::path markerPath = PathFromUtf8(markerPathUtf8_);
    if (markerPath.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(markerPath.parent_path()));
        if (!dirErr.Ok()) {
            lastError_ = dirErr.message;
            return false;
        }
    }

    const std::string json = SerializeMarkerState(state);
    const std::filesystem::path tmpPath = markerPath.wstring() + L".tmp";
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            lastError_ = "Failed to open desktop guard marker for writing.";
            return false;
        }
        ofs.write(json.data(), static_cast<std::streamsize>(json.size()));
        ofs.flush();
        if (!ofs.good()) {
            lastError_ = "Failed to write desktop guard marker.";
            return false;
        }
    }

    std::error_code ec;
    std::filesystem::rename(tmpPath, markerPath, ec);
    if (ec) {
        std::filesystem::copy_file(tmpPath, markerPath, std::filesystem::copy_options::overwrite_existing, ec);
        std::error_code rmEc;
        std::filesystem::remove(tmpPath, rmEc);
        if (ec) {
            lastError_ = "Failed to persist desktop guard marker: " + ec.message();
            return false;
        }
    }
    return true;
}

bool DesktopIconGuard::RemoveMarker() {
    std::error_code ec;
    std::filesystem::remove(PathFromUtf8(markerPathUtf8_), ec);
    return !ec;
}

bool DesktopIconGuard::Activate(bool hideIcons, bool experimentalTaskbarAutoHide) {
    lastError_.clear();
    if (!backend_) {
        lastError_ = "Desktop guard backend unavailable.";
        return false;
    }
    if (!hideIcons && !experimentalTaskbarAutoHide) {
        return true;
    }
    if (state_.active) {
        return true;
    }

    DesktopGuardState pending{};
    pending.active = true;
    pending.iconsHidden = hideIcons;
    pending.taskbarAutoHideChanged = false;
    pending.originalTaskbarAutoHide = false;

    if (experimentalTaskbarAutoHide) {
        const bool originalAutoHide = backend_->IsTaskbarAutoHideEnabled();
        pending.originalTaskbarAutoHide = originalAutoHide;
        pending.taskbarAutoHideChanged = !originalAutoHide;
    }

    // Persist recovery intent before touching the shell so a hard kill can be recovered.
    if (!WriteMarker(pending)) {
        return false;
    }

    state_ = pending;
    state_.iconsHidden = false;
    bool anyApplied = false;

    if (hideIcons) {
        if (backend_->SetDesktopIconsVisible(false)) {
            state_.iconsHidden = true;
            anyApplied = true;
        } else {
            lastError_ = "Desktop icon view was not found.";
        }
    }

    if (pending.taskbarAutoHideChanged) {
        if (backend_->SetTaskbarAutoHideEnabled(true)) {
            state_.taskbarAutoHideChanged = true;
            anyApplied = true;
        } else {
            state_.taskbarAutoHideChanged = false;
            lastError_ = "Taskbar auto-hide could not be toggled.";
        }
    }

    if (!anyApplied) {
        // Nothing was actually changed; drop the marker so startup does not report recovery.
        RemoveMarker();
        state_ = DesktopGuardState{};
        return false;
    }

    // Keep marker in sync with actual mutations (iconsHidden reflects reality).
    WriteMarker(state_);
    return true;
}

bool DesktopIconGuard::Restore() {
    lastError_.clear();
    if (state_.active) {
        if (!backend_) {
            lastError_ = "Desktop guard backend unavailable.";
            return false;
        }
        std::string failures;
        if (state_.iconsHidden) {
            if (!backend_->SetDesktopIconsVisible(true)) {
                failures += "Failed to restore desktop icons.";
            }
        }
        if (state_.taskbarAutoHideChanged) {
            if (!backend_->SetTaskbarAutoHideEnabled(state_.originalTaskbarAutoHide)) {
                if (!failures.empty()) failures += " ";
                failures += "Failed to restore taskbar auto-hide setting.";
            }
        }
        if (!failures.empty()) {
            // Keep both the in-memory state and the on-disk marker so a later
            // call can retry only the remaining restore work.
            lastError_ = failures + " Recovery marker retained for retry.";
            return false;
        }
        if (!RemoveMarker()) {
            lastError_ = "Failed to remove desktop guard marker; recovery marker retained for retry.";
            return false;
        }
        state_ = DesktopGuardState{};
        return true;
    }
    if (MarkerExists()) {
        // Active flag lost but marker persisted: recover defensively.
        return RecoverIfNeeded();
    }
    state_ = DesktopGuardState{};
    return true;
}

bool DesktopIconGuard::RecoverIfNeeded() {
    lastError_.clear();
    if (!backend_) {
        lastError_ = "Desktop guard backend unavailable.";
        return false;
    }
    if (state_.active || !MarkerExists()) {
        return false;
    }

    DesktopGuardState markerState{};
    std::string markerText;
    const bool parsed = ReadMarker(markerText) && ParseMarkerState(markerText, markerState);

    std::string failures;
    if (parsed) {
        if (markerState.iconsHidden) {
            if (!backend_->SetDesktopIconsVisible(true)) {
                failures += "Failed to restore desktop icons.";
            }
        }
        if (markerState.taskbarAutoHideChanged) {
            if (!backend_->SetTaskbarAutoHideEnabled(markerState.originalTaskbarAutoHide)) {
                if (!failures.empty()) failures += " ";
                failures += "Failed to restore taskbar auto-hide setting.";
            }
        }
    } else {
        // Corrupted/truncated marker: icons may have been hidden, so restore
        // them; never touch taskbar state that the marker no longer records.
        if (!backend_->SetDesktopIconsVisible(true)) {
            failures += "Failed to restore desktop icons.";
        }
    }

    if (!failures.empty()) {
        // Retain the marker (never delete evidence of an incomplete restore)
        // so the next launch or explicit Restore() can retry.
        lastError_ = failures + " Recovery marker retained for retry.";
        return false;
    }
    if (!RemoveMarker()) {
        lastError_ = "Failed to remove desktop guard marker; recovery marker retained for retry.";
        return false;
    }
    state_ = DesktopGuardState{};
    return true;
}

} // namespace mortalsc
