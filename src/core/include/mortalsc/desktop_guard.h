#pragma once

#include <memory>
#include <string>

namespace mortalsc {

struct DesktopGuardState {
    bool active = false;
    bool iconsHidden = false;
    bool taskbarAutoHideChanged = false;
    bool originalTaskbarAutoHide = false;
};

// Minimal injectable boundary around desktop shell mutations so the guard
// state machine and crash-recovery marker logic can be unit tested without
// touching the real desktop.
class DesktopGuardBackend {
public:
    virtual ~DesktopGuardBackend() = default;

    virtual bool SetDesktopIconsVisible(bool visible) = 0;
    virtual bool IsTaskbarAutoHideEnabled() = 0;
    virtual bool SetTaskbarAutoHideEnabled(bool enable) = 0;
};

// Real Win32 shell backend: toggles SysListView32 visibility inside
// Progman/WorkerW -> SHELLDLL_DefView and adjusts taskbar auto-hide via
// SHAppBarMessage(ABM_GETSTATE / ABM_SETSTATE).
class Win32DesktopGuardBackend final : public DesktopGuardBackend {
public:
    bool SetDesktopIconsVisible(bool visible) override;
    bool IsTaskbarAutoHideEnabled() override;
    bool SetTaskbarAutoHideEnabled(bool enable) override;
};

// State machine that hides desktop icons (and optionally switches the taskbar
// into experimental auto-hide mode) during recording. A JSON recovery marker
// is written before any shell mutation so an unclean exit can restore the
// desktop on next launch. Restore() is idempotent.
class DesktopIconGuard {
public:
    explicit DesktopIconGuard(
        const std::string& markerPathUtf8 = {},
        DesktopGuardBackend* backend = nullptr);
    ~DesktopIconGuard();

    DesktopIconGuard(const DesktopIconGuard&) = delete;
    DesktopIconGuard& operator=(const DesktopIconGuard&) = delete;

    // Applies the requested anti-distraction mode. Writes the marker before
    // mutating the shell; refuses to mutate if the marker cannot be persisted.
    // Returns true when the request was applied (or was a no-op).
    bool Activate(bool hideIcons, bool experimentalTaskbarAutoHide);

    // Restores icons/taskbar and removes the marker only after every required
    // backend restore succeeds. On failure the marker is kept, LastError()
    // describes the cause, and a later call may retry. Safe to call repeatedly.
    // Returns true when nothing remains to restore (or restoration succeeded).
    bool Restore();

    // Startup crash recovery: if a valid marker exists, restores icons and
    // (only when the marker records it) taskbar auto-hide. A corrupted or
    // partially-written marker restores icons but never touches taskbar state.
    // The marker is removed only after all restore steps succeed; failures keep
    // it for retry. Returns true when a stale marker was found and recovered.
    bool RecoverIfNeeded();

    bool IsActive() const noexcept { return state_.active; }
    bool IconsHidden() const noexcept { return state_.iconsHidden; }
    bool TaskbarAutoHideChanged() const noexcept { return state_.taskbarAutoHideChanged; }
    const DesktopGuardState& State() const noexcept { return state_; }
    const std::string& MarkerPath() const noexcept { return markerPathUtf8_; }
    const std::string& LastError() const noexcept { return lastError_; }

    static std::string SerializeMarkerState(const DesktopGuardState& state);
    static bool ParseMarkerState(const std::string& jsonText, DesktopGuardState& outState);

private:
    bool WriteMarker(const DesktopGuardState& state);
    bool RemoveMarker();
    bool MarkerExists() const;
    bool ReadMarker(std::string& outText) const;

    std::string markerPathUtf8_;
    std::unique_ptr<DesktopGuardBackend> ownedBackend_;
    DesktopGuardBackend* backend_ = nullptr;
    DesktopGuardState state_{};
    std::string lastError_;
};

} // namespace mortalsc
