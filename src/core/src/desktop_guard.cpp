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

namespace mortalsc {

namespace {

bool FindBoolField(const std::string& json, const char* key, bool& outValue) {
    const std::string token = std::string("\"") + key + "\"";
    const size_t keyPos = json.find(token);
    if (keyPos == std::string::npos) {
        return false;
    }
    const size_t colon = json.find(':', keyPos + token.size());
    if (colon == std::string::npos) {
        return false;
    }
    size_t pos = colon + 1;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) {
        ++pos;
    }
    if (json.compare(pos, 4, "true") == 0) {
        outValue = true;
        return true;
    }
    if (json.compare(pos, 5, "false") == 0) {
        outValue = false;
        return true;
    }
    if (json.compare(pos, 1, "1") == 0) {
        outValue = true;
        return true;
    }
    if (json.compare(pos, 1, "0") == 0) {
        outValue = false;
        return true;
    }
    return false;
}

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
    DesktopGuardState parsed{};
    bool sawAny = false;
    if (FindBoolField(jsonText, "active", parsed.active)) sawAny = true;
    if (FindBoolField(jsonText, "iconsHidden", parsed.iconsHidden)) sawAny = true;
    if (FindBoolField(jsonText, "taskbarAutoHideChanged", parsed.taskbarAutoHideChanged)) sawAny = true;
    if (FindBoolField(jsonText, "originalTaskbarAutoHide", parsed.originalTaskbarAutoHide)) sawAny = true;
    if (!sawAny) {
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

void DesktopIconGuard::Restore() {
    if (state_.active) {
        if (state_.iconsHidden) {
            backend_->SetDesktopIconsVisible(true);
        }
        if (state_.taskbarAutoHideChanged) {
            backend_->SetTaskbarAutoHideEnabled(state_.originalTaskbarAutoHide);
        }
        RemoveMarker();
    } else if (MarkerExists()) {
        // Active flag lost but marker persisted: recover defensively.
        RecoverIfNeeded();
        return;
    }
    state_ = DesktopGuardState{};
}

bool DesktopIconGuard::RecoverIfNeeded() {
    lastError_.clear();
    if (!backend_ || state_.active || !MarkerExists()) {
        return false;
    }

    DesktopGuardState markerState{};
    std::string markerText;
    bool parsed = ReadMarker(markerText) && ParseMarkerState(markerText, markerState);

    if (parsed) {
        if (markerState.iconsHidden) {
            backend_->SetDesktopIconsVisible(true);
        }
        if (markerState.taskbarAutoHideChanged) {
            backend_->SetTaskbarAutoHideEnabled(markerState.originalTaskbarAutoHide);
        }
    } else {
        // Corrupted/truncated marker: icons may have been hidden, restore them; leave taskbar untouched.
        backend_->SetDesktopIconsVisible(true);
    }

    RemoveMarker();
    state_ = DesktopGuardState{};
    return true;
}

} // namespace mortalsc
