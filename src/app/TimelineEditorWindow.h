#pragma once

// ---------------------------------------------------------------------------
// v0.8 剪辑台 window: a three-pane NLE editor (left media bin | centre monitor |
// right inspector) above a multi-track timeline. Header-only like
// TimelineEditorCommon.h; compiled as part of MainWindow.xaml.cpp.
//
// Threading model
//   UI thread       all XAML objects, EditHistory snapshots, selection, timers.
//   preview thread  owns the TimelinePreviewSession (Media Foundation decoders +
//                   the v0.7 GPU compositor); one latest-wins request slot.
//   media cache     MediaCache::Shared() workers (waveform / thumbnails).
//   export thread   ExportEditTimelineToMp4 (one per job).
//   import thread   ImportMedia / RelinkSource (Media Foundation probing).
//   audio thread    v0.11: owns the TimelineAudioSession (export mix engine)
//                   and the WASAPI PcmPlayer; renders the playhead through the
//                   same chain the MP4 / .m4a export uses and publishes the
//                   played position as the playback master clock.
//   analysis thread v0.11: AnalyzeTimelineAudioMix (ducking envelope + LUFS).
//   m4a thread      ExportEditTimelineToM4a (one per job).
//   Every worker marshals its result back through the window's
//   DispatcherQueue, capturing weak_from_this() plus a shared AliveToken so a
//   callback can never touch a destroyed window.
//
// Shortcuts (also listed in the Ctrl+/ sheet): Space play/pause, Left/Right step
// one frame, Shift+Left/Right five frames, Home/End, S split, Q/W ripple trim
// before/after the playhead, D/Delete ripple delete, F freeze frame, B black,
// M marker, Ctrl+Z / Ctrl+Y / Ctrl+Shift+Z undo redo, Ctrl+S save, Ctrl+E export
// panel, Alt+X export selected range, Ctrl+/ shortcut sheet, Esc close overlay,
// + / - zoom, Ctrl+0 fit. v0.11: Alt+click an audio clip splits it, Space /
// Esc end / discard a running voice-over recording.
// ---------------------------------------------------------------------------

#include "TimelineEditorCommon.h"
#include "TimelineEditorTimeline.h"
#include "TimelineEditorScene.h"
#include "TimelineEditorVisual.h"
#include "TimelineEditorSubtitle.h"
#include "TimelineEditorHtmlMotion.h"
#include "EditorShortcutTable.h"
#include "AppIcon.h"

#include <mmsystem.h>
#include <mfapi.h>

#include "mortalsc/audio_mixer.h"
#include "mortalsc/audio_player.h"
#include "mortalsc/audio_session.h"
#include "mortalsc/prerender_cache.h"
#include "mortalsc/project.h"
#include "mortalsc/wav_writer.h"
// v0.15 editing assistant: atomic rounds, the local MCP bridge (named pipe) and
// the tool registry shared with mortalsc-mcp.exe.
#include "mortalsc/assistant_round.h"
#include "mortalsc/cli_args.h"
#include "mortalsc/mcp_bridge.h"
#include "mortalsc/mcp_bridge_queue.h"
#include "mortalsc/mcp_snapshot.h"
#include "mortalsc/mcp_tools.h"
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#pragma comment(lib, "winmm.lib")

namespace mortalsc::ui
{
    // -----------------------------------------------------------------------
    // Small helpers that only the window needs
    // -----------------------------------------------------------------------
    namespace te_detail
    {
        struct AliveToken
        {
            std::atomic<bool> alive{ true };
        };

        inline bool IsKeyDown(int vk) noexcept
        {
            return (GetKeyState(vk) & 0x8000) != 0;
        }

        inline std::wstring PercentText(int pct)
        {
            wchar_t buf[16]{};
            swprintf_s(buf, L"%d%%", pct);
            return buf;
        }

        inline std::wstring ClipKindLabel(EditClipKind kind)
        {
            switch (kind)
            {
            case EditClipKind::Freeze: return TrSource(L"冻结帧");
            case EditClipKind::Black: return TrSource(L"黑场");
            default: return TrSource(L"媒体");
            }
        }

        inline std::wstring SourceKindLabel(EditSourceKind kind) noexcept
        {
            return kind == EditSourceKind::Screen ? TrSource(L"屏幕轨") : TrSource(L"外部媒体");
        }

        // Mergeable cuts: adjacent Media clips of the same source, same speed and
        // contiguous source ranges (exactly what MergeClips accepts).
        inline std::vector<TimelineEditorMergeBoundary> CollectMergeBoundaries(const EditTimeline& tl)
        {
            std::vector<TimelineEditorMergeBoundary> out;
            const auto& clips = tl.clips;
            for (size_t i = 0; i + 1 < clips.size(); ++i)
            {
                const EditClip& a = clips[i];
                const EditClip& b = clips[i + 1];
                if (a.kind != EditClipKind::Media || b.kind != EditClipKind::Media) continue;
                if (a.sourceId != b.sourceId) continue;
                if (std::abs(a.speed - b.speed) > 1e-9) continue;
                if (a.TimelineEnd100ns() != b.timelineStart100ns) continue;
                if (a.sourceOut100ns != b.sourceIn100ns) continue;
                out.push_back({ a.id, b.id, a.TimelineEnd100ns() });
            }
            return out;
        }

        // Snap candidates: every clip start/end, marker and the playhead.
        inline std::vector<int64_t> CollectSnapTimes(const EditTimeline& tl, int64_t playhead100ns)
        {
            std::vector<int64_t> times;
            times.reserve(tl.clips.size() * 2 + tl.markers.size() + 1);
            for (const EditClip& c : tl.clips)
            {
                times.push_back(c.timelineStart100ns);
                times.push_back(c.TimelineEnd100ns());
            }
            for (const EditMarker& m : tl.markers) times.push_back(m.timeline100ns);
            times.push_back(playhead100ns);
            return times;
        }

        inline std::string MakeStatus(const char* text)
        {
            return text ? std::string(text) : std::string();
        }

        inline void RemoveExportJobFiles(const std::string& tempPathUtf8, const std::string& outputPathUtf8, bool outputExistedBefore)
        {
            std::error_code ec;
            if (!tempPathUtf8.empty())
            {
                std::filesystem::remove(mortalsc::PathFromUtf8(tempPathUtf8), ec);
                std::filesystem::remove(mortalsc::PathFromUtf8(outputPathUtf8 + ".partial.mp4"), ec);
            }
            if (!outputPathUtf8.empty() && !outputExistedBefore)
            {
                std::filesystem::remove(mortalsc::PathFromUtf8(outputPathUtf8), ec);
            }
        }

        inline int64_t Now100ns()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count() / 100;
        }

        // Converts a window-relative position in physical pixels to DIPs.
        inline double PxToDip(double px, HWND hwnd) noexcept
        {
            const UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96u;
            return px * 96.0 / static_cast<double>(dpi ? dpi : 96u);
        }

        inline int32_t DipToPx(double dip, HWND hwnd) noexcept
        {
            const UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96u;
            return static_cast<int32_t>(std::lround(dip * static_cast<double>(dpi ? dpi : 96u) / 96.0));
        }

        inline std::string FileNameOf(std::string pathUtf8)
        {
            while (!pathUtf8.empty() && (pathUtf8.back() == '/' || pathUtf8.back() == '\\'))
            {
                pathUtf8.pop_back();
            }
            const size_t pos = pathUtf8.find_last_of("/\\");
            return pos == std::string::npos ? pathUtf8 : pathUtf8.substr(pos + 1);
        }

        inline std::string ParentDirOf(const std::string& pathUtf8)
        {
            std::string p = pathUtf8;
            while (!p.empty() && (p.back() == '/' || p.back() == '\\'))
            {
                p.pop_back();
            }
            const size_t pos = p.find_last_of("/\\");
            if (pos == std::string::npos) return {};
            p.erase(pos);
            while (!p.empty() && (p.back() == '/' || p.back() == '\\'))
            {
                p.pop_back();
            }
            return p;
        }

        inline std::wstring SpeedText(double speed)
        {
            wchar_t buf[32]{};
            if (speed >= 10.0)
            {
                swprintf_s(buf, L"%.1f\u00D7", speed);
            }
            else
            {
                swprintf_s(buf, L"%.2f\u00D7", speed);
            }
            return buf;
        }

        // Logarithmic speed slider mapping: v in [0, 1] <-> speed = 100^v.
        inline double SpeedFromSlider(double v) noexcept
        {
            return std::pow(100.0, v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v));
        }
        inline double SliderFromSpeed(double speed) noexcept
        {
            if (!(speed > 0.0)) return 0.0;
            return te::TeClamp(std::log(speed) / std::log(100.0), 0.0, 1.0);
        }
        inline double SpeedFromSliderClamped(double v) noexcept
        {
            return std::clamp(SpeedFromSlider(v), 1.0, 100.0);
        }

        inline RECT MonitorWorkAreaPx(HWND hwnd) noexcept
        {
            POINT origin{};
            HMONITOR monitor = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                                     : MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
            MONITORINFO info{};
            info.cbSize = sizeof(info);
            if (!monitor || !GetMonitorInfoW(monitor, &info))
            {
                return RECT{ 0, 0, 1920, 1080 };
            }
            return info.rcWork;
        }

        inline std::string SourceNameUtf8(const EditMediaSource& source)
        {
            if (!source.displayName.empty()) return source.displayName;
            return FileNameOf(source.path);
        }

        inline std::wstring SpanText(int64_t start100ns, int64_t end100ns)
        {
            return te::TeFormatTimecode(start100ns) + L" \u2013 " + te::TeFormatTimecode(end100ns);
        }
    } // namespace te_detail

    // -----------------------------------------------------------------------
    // Host (MainWindow) callbacks + environment for the editor window.
    // -----------------------------------------------------------------------
    struct TimelineEditorHost
    {
        bool darkTheme = true;
        bool automation = false;              // smoke mode: no dialogs, no sounds
        std::string exportDirUtf8;            // empty = GetDefaultVideosDirUtf8()
        std::function<void(const EditorLayoutConfig&)> onLayoutChanged;
        std::function<void()> onClosed;
        std::function<void()> onTimelineSaved;
        std::function<void()> onExportFinished;
    };

    // =======================================================================
    // TimelineEditorWindow
    // =======================================================================
    class TimelineEditorWindow : public std::enable_shared_from_this<TimelineEditorWindow>
    {
    public:
        enum class ExportState { Idle = 0, Running = 1, Completed = 2, Cancelled = 3, Failed = 4 };

        static std::shared_ptr<TimelineEditorWindow> Create(
            std::string packageDirUtf8, TimelineEditorHost host, EditorLayoutConfig layout);
        ~TimelineEditorWindow();
        TimelineEditorWindow(const TimelineEditorWindow&) = delete;
        TimelineEditorWindow& operator=(const TimelineEditorWindow&) = delete;

        // ---- lifecycle -----------------------------------------------------
        void OpenProject(std::string packageDirUtf8);
        void Activate();
        void Close(bool force);
        // v0.16: re-applies the current interface language to every text in this
        // window (called by the main window after a language hot switch).
        void RelocalizeTexts();
        bool IsClosed() const noexcept { return m_closed; }
        HWND WindowHandle() const noexcept { return m_hwnd; }
        const std::string& PackageDirUtf8() const noexcept { return m_packageDirUtf8; }
        std::shared_ptr<const EditTimeline> Timeline() const noexcept { return m_timeline; }
        size_t ClipCount() const noexcept { return m_timeline ? m_timeline->clips.size() : 0; }
        int MarkerCount() const noexcept { return m_timeline ? static_cast<int>(m_timeline->markers.size()) : 0; }
        int64_t Duration100ns() const noexcept { return m_timeline ? m_timeline->Duration100ns() : 0; }
        bool CanUndo() const noexcept { return m_history.CanUndo(); }
        bool CanRedo() const noexcept { return m_history.CanRedo(); }
        bool TimelineFileExists() const;

        // v0.13 subtitle workbench public controls / smoke probes
        void SwitchLeftPaneTab(int tabIndex);
        size_t SubtitleCueCount() const noexcept { return m_timeline ? m_timeline->subtitles.cues.size() : 0; }
        int LeftPaneTab() const noexcept { return m_leftPaneTab; }
        size_t DetectedPauseCount() const noexcept { return m_lastPauseReport.pauses.size(); }
        bool ApplySubtitleEditForTest(EditTimeline next, const std::string& status)
        {
            CommitTimelineEdit(std::move(next), status);
            return true;
        }
        void ApplySubtitleLiveForTest(EditTimeline next, const std::string& status)
        {
            ApplySubtitleLive(std::move(next), status);
        }
        bool IsSubtitleLivePending() const noexcept { return m_subLive; }
        // v0.13.x selection-exclusivity smoke probes (--smoke-v11 step 3): select
        // a cue the way the workbench list does (without moving the playhead)
        // and read back the window-level cue selection.
        bool SelectSubtitleCueForTest(const std::string& id)
        {
            if (!m_timeline || !m_timeline->subtitles.FindCue(id)) return false;
            SelectSubtitleCue(id, false);
            return m_subSelId == id;
        }
        std::string SelectedSubtitleCueId() const noexcept { return m_subSelId; }

        // ---- v0.15 editing assistant public / automation APIs ---------------
        // Optimistic-lock token of the committed timeline (EditHistory generation).
        uint64_t RevisionForTest() const noexcept { return m_history.Generation(); }
        struct AssistantRoundOutcome
        {
            bool ok = false;            // round completed without a fatal error
            bool cancelled = false;
            size_t steps = 0;
            size_t writes = 0;
            bool undoRoundAvailable = false;
            std::string finalText;      // assistant reply / summary
            std::string lastErrorCode;  // "" when every step succeeded
        };
        // Runs one assistant round synchronously on the calling (UI) thread with
        // the saved provider and returns its outcome. Used by --smoke-v15: the
        // worker code path is identical except that the UI apply step is
        // executed directly instead of being posted through the queue.
        AssistantRoundOutcome RunAssistantRoundForTest(const std::string& promptUtf8);
        // Starts a round on the real worker thread (posted UI apply); poll
        // AssistantRoundRunningForTest() and read AssistantRoundOutcomeForTest().
        void StartAssistantRoundForTest(const std::string& promptUtf8);
        bool AssistantRoundRunningForTest() const noexcept { return m_aiRoundRunning.load(); }
        AssistantRoundOutcome AssistantRoundOutcomeForTest() const;
        bool UndoAssistantRoundForTest();
        bool CanUndoAssistantRoundForTest() const noexcept { return m_aiRound.CanUndoRound(m_history); }
        size_t AssistantStepCountForTest() const noexcept { return m_aiRound.StepCount(); }
        // Direct tool call through the same transaction path the bridge and
        // the providers use (UI thread apply, revision check). Returns the
        // stable error code ("" = ok); `persistedOut` tells whether the write
        // entered the history.
        std::string CallAssistantToolForTest(const std::string& toolName, const std::string& argsJsonUtf8,
            bool* persistedOut = nullptr, std::string* textOut = nullptr);
        // Enables / disables the assistant for automation without touching the
        // on-disk config (the smoke must not rewrite the user's config.json).
        void SetAssistantEnabledForTest(bool enabled);
        // Overrides the provider for automation (smoke) without touching the on-disk config.
        void SetAssistantProviderForTest(const std::string& provider);
        bool AssistantBridgeRunningForTest() const noexcept { return m_aiBridge.Running(); }
        std::string AssistantBridgePipeForTest() const noexcept { return m_aiBridge.Running() ? m_aiBridge.Endpoint().pipeName : std::string(); }
        // Inspection pointer (blue range marker, never moves the playhead).
        void SetInspectionRangeForTest(int64_t start100ns, int64_t end100ns) { m_timelineCtl.SetInspectionRange(start100ns, end100ns); }
        void ClearInspectionRangeForTest() { m_timelineCtl.ClearInspectionRange(); }
        bool HasInspectionRangeForTest() const noexcept { return m_timelineCtl.HasInspectionRange(); }
        std::pair<int64_t, int64_t> InspectionRangeForTest() const noexcept
        {
            return { m_timelineCtl.InspectionStart100ns(), m_timelineCtl.InspectionEnd100ns() };
        }
        int64_t PlayheadForTest() const noexcept { return m_playhead100ns; }
        // Whether the assistant tab shows the configuration guidance (nothing
        // is enabled yet) — the "zero background cost" state.
        bool AssistantUnconfiguredForTest() const noexcept;
        // Exercises the provider combo box -> cliBox/apiBox visibility and UI
        // validation/save flow (in automation mode; config.json untouched).
        bool VerifyAssistantProviderUiForTest(std::string& detailOut);
        // v0.16 integration: the main-window settings center ("智能助手" page)
        // writes the same config.json fields through its own load-modify-save.
        // Re-read them, mirror them into the config card and apply the
        // environment / bridge decision again (an open editor follows the save).
        void ReloadAssistantConfigFromDisk();

        // ---- transport -----------------------------------------------------
        int64_t Playhead100ns() const noexcept { return m_playhead100ns; }
        void SetPlayhead100ns(int64_t t);
        void StepPlayhead(int64_t delta100ns);
        void SetPlaying(bool playing);
        bool IsPlaying() const noexcept { return m_playing; }

        // ---- edits (all recorded in EditHistory) ---------------------------
        bool SplitAtPlayhead();
        bool SplitClipAt(const std::string& clipId, int64_t t);
        bool RippleTrimAtPlayhead(EditTrimSide side);
        bool SetSpeedSelected(double speed);
        bool DeleteSelected();
        int MergeBoundaryCount() const noexcept { return static_cast<int>(m_mergeBoundaries.size()); }
        bool MergeBoundary(int index);
        int MergeAllAdjacent();
        bool InsertFreezeAtPlayhead(double seconds);
        bool InsertBlackAtPlayhead(double seconds);
        bool ToggleMarkerAtPlayhead();
        bool ToggleMarkerAt(int64_t t);
        bool RemoveMarker(const std::string& markerId);
        void Undo();
        void Redo();
        bool ImportMediaPath(const std::string& pathUtf8, ImportMediaMode mode);
        bool RelinkSourcePath(const std::string& sourceId, const std::string& pathUtf8);
        bool ImportInProgress() const noexcept { return m_bgRunning.load(); }

        // ---- selection -----------------------------------------------------
        size_t SelectedCount() const noexcept { return m_selection.size(); }
        std::vector<std::string> SelectedClipIds() const { return m_selection; }
        void SelectClipIds(std::vector<std::string> ids);
        std::string SelectedClipId() const;

        // ---- view / layout -------------------------------------------------
        double Zoom() const noexcept { return m_timelineCtl.Zoom(); }
        void SetZoom(double pxPerSec);
        void ZoomToFit();
        void SetMediaBinVisible(bool visible);
        bool MediaBinVisible() const noexcept { return m_layout.mediaBinVisible; }
        void SetInspectorVisible(bool visible);
        bool InspectorVisible() const noexcept { return m_layout.inspectorVisible; }
        void SetLowResPreview(bool lowRes);
        bool LowResPreview() const noexcept { return m_layout.lowResPreview; }
        void SetSnapEnabled(bool enabled);
        bool SnapEnabled() const noexcept { return m_layout.snapEnabled; }
        // v0.14 idle pre-render cache preference (toolbar toggle; remembered).
        void SetPrerenderCacheEnabled(bool enabled);
        bool PrerenderCacheEnabled() const noexcept { return m_layout.prerenderCacheEnabled; }
        void SetTimelineHeight(double px);
        void SetMediaBinWidth(double px);
        void SetInspectorWidth(double px);
        void ResetLayout();
        EditorLayoutConfig Layout() const noexcept { return m_layout; }
        void SetShortcutSheetVisible(bool visible);
        bool ShortcutSheetVisible() const noexcept { return m_shortcutSheetVisible; }
        void SetExportPanelVisible(bool visible, bool rangeOnly = false);
        bool ExportPanelVisible() const noexcept { return m_exportPanelVisible; }

        // ---- export --------------------------------------------------------
        bool StartExport(bool rangeOnly);
        void CancelExport();
        ExportState GetExportState() const noexcept { return m_exportState; }
        bool ExportThreadRunning() const noexcept;
        int ExportLastPercent() const noexcept { return m_exportLastPercent; }
        std::string ExportOutputPathUtf8() const { return m_exportLastPath; }
        std::string ExportErrorUtf8() const { return m_exportLastError; }
        void DismissExportStrip();

        // ---- v0.11 audio mix ----------------------------------------------
        // Every setter is a recorded edit (ApplyTimeline) and returns false
        // with a status line when the core rejects the value.
        bool SetAudioBusSettings(AudioBusRole role, const AudioBusSettings& settings);
        bool SetAudioDuckingSettings(const AudioDuckingSettings& settings);
        bool SetAudioLoudnessSettings(const AudioLoudnessSettings& settings);
        bool SetAudioLimiterSettings(const AudioLimiterSettings& settings);
        bool SetSoundSynthSettings(const SoundSynthSettings& settings);
        // Background import (copy into the package) of an audio file at the
        // playhead (`at100ns` < 0) or at a given position; false when busy.
        bool ImportAudioFile(const std::string& pathUtf8, AudioClipKind kind, int64_t at100ns = -1);
        // True while a background edit (audio import / voice-over placement ...)
        // is running; the completion is delivered through the DispatcherQueue.
        bool BackgroundEditRunning() const noexcept { return m_bgRunning.load(); }
        // Adds an existing voice-over WAV as a Voiceover clip at `at100ns`.
        bool PlaceVoiceover(const std::string& wavPathUtf8, int64_t at100ns);
        bool CompactAudioLanes();
        bool AudioClipSelected() const noexcept { return !m_audioSelId.empty(); }
        std::string SelectedAudioClipId() const noexcept { return m_audioSelId; }
        bool SelectAudioClip(const std::string& clipId);
        int AudioClipCount() const noexcept { return m_timeline ? static_cast<int>(m_timeline->audio.clips.size()) : 0; }
        // One-line Chinese summary of the audio block (settings + counts).
        std::string AudioSummaryUtf8() const { return m_timeline ? FormatAudioSummary(m_timeline->audio) : std::string(); }
        bool SplitAudioClipAt(const std::string& clipId, int64_t t100ns);
        bool RemoveAudioClipSelected();
        // Audio-only export (.m4a, same mix chain as the MP4 export). `pathUtf8`
        // empty picks a unique file in the export directory.
        bool StartAudioExport(std::string pathUtf8 = {});
        void CancelAudioExport();
        ExportState AudioExportState() const noexcept { return m_audioExportState; }
        int AudioExportPercent() const noexcept { return m_audioExportPercent; }
        std::string AudioExportOutputPathUtf8() const { return m_audioExportLastPath; }
        std::string AudioExportErrorUtf8() const { return m_audioExportLastError; }
        bool AudioExportThreadRunning() const noexcept;
        // Whole-timeline loudness analysis (background): 0 = not run / stale,
        // 1 = running, 2 = done for the current timeline, 3 = failed.
        int AudioAnalysisState() const noexcept;
        bool AudioAnalysisValues(double& integratedLufs, double& gainDb, bool& fromCache) const noexcept;
        // Voice-over recording through the microphone (needs a device; the
        // automation host has none, so it reports false there).
        bool IsVoiceoverRecording() const noexcept { return m_voJob != nullptr; }
        // Editor audio preview (WASAPI push renderer + the export mix engine).
        bool AudioPreviewRunning() const noexcept { return m_audioThreadRunning.load(); }
        uint64_t AudioPreviewUnderruns() const noexcept { return m_audioUnderruns.load(); }
        bool ToggleSoundSynth(bool enabled);

        // ---- persistence / diagnostics ------------------------------------
        bool SaveNow();
        bool IsDirty() const noexcept { return m_dirty; }
        std::string StatusUtf8() const { return m_statusUtf8; }
        std::string VisualStatesUtf8() const;
        uint64_t FramesRendered() const noexcept { return m_framesRendered.load(); }
        uint32_t MonitorWidth() const noexcept { return m_previewW; }
        uint32_t MonitorHeight() const noexcept { return m_previewH; }
        bool LastFrameUsedGpu() const noexcept { return m_lastFrameUsedGpu; }
        bool LastFrameComposited() const noexcept { return m_lastFrameComposited; }
        bool LastFrameHasPip() const noexcept { return m_lastFrameHasPip; }

        // ---- v0.9 camera motion (all recorded in EditHistory) ------------
        // One-click Auto-Zoom from the recorded clicks (replaces the automatic
        // clips). False when no clip could be generated (status says why).
        bool GenerateAutoZoom();
        bool ClearAutoZoom();
        int AutoZoomClipCount() const noexcept;
        // New manual clip at an exact position (duration in seconds). When the
        // slot is taken / runs past the end the paste slot rule applies.
        bool AddZoomClipAt(int64_t start100ns, double durationSec);
        bool Add3dClipAt(int64_t start100ns, double durationSec);
        std::string AddZoomClipAtId(int64_t start100ns, double durationSec);
        std::string Add3dClipAtId(int64_t start100ns, double durationSec);
        bool SelectMotionClip(MotionClipKind kind, const std::string& id);
        void ClearMotionSelection();
        bool MotionClipSelected() const noexcept { return !m_motionSel.Empty(); }
        MotionClipKind SelectedMotionClipKind() const noexcept { return m_motionSel.kind; }
        std::string SelectedMotionClipId() const noexcept { return m_motionSel.id; }
        int MotionClipCount(MotionClipKind kind) const noexcept;
        // Selected-clip edits (true on success; status line explains failures).
        bool SetZoomClipProps(const ZoomClip& props);
        bool SetZoomClipTiming(int64_t start100ns, int64_t duration100ns);
        bool Set3dClipTiming(int64_t start100ns, int64_t duration100ns);
        bool SetZoomClipFocus(double focusX, double focusY);
        bool ToggleZoomAutomatic();
        bool RemoveMotionClipSelected();
        bool Set3dKeyframeValues(size_t index, const Motion3dValues& values);
        bool Set3dKeyframeEasing(size_t index, MotionEasing easing, const MotionEasingParams& params);
        bool Add3dKeyframeAtPlayhead();
        bool Remove3dKeyframe(size_t index);
        int Selected3dKeyframeIndex() const noexcept { return m_3dKeyframeIndex; }
        size_t Selected3dKeyframeCount() const noexcept;
        bool SetMotionSettings(const te_motion::SettingsEdit& edit);
        bool SetOpening(const te_motion::OpeningEdit& edit);
        bool CopyMotionClipSelected();
        // Full paste at the playhead (or right after a selected clip of the
        // same kind) through the paste slot rule; attributes-only keeps the
        // target's timing.
        bool PasteMotionClip(bool attributesOnly);
        bool HasMotionClipboard() const noexcept { return m_motionClipboard.has_value(); }
        std::string MotionSummaryUtf8() const;
        std::string MotionQualityHintUtf8() const;
        bool LastFrameMotionApplied() const noexcept { return m_lastFrameMotionApplied; }
        int LastFrameMotionSubframes() const noexcept { return m_lastFrameMotionSubframes; }
        int LastFrameMotionSupersample() const noexcept { return m_lastFrameMotionSupersample; }
        int FocusBoardOverlayVisible() const noexcept { return m_focusOverlayShown; }
        // Smoke-test probes (read-only apart from the short-lived drag emulation).
        // Focus reach / clamp of the shown frame for a picture of the given
        // pixel size on the given canvas, in source-normalized units: the
        // result must be the same on the fluent (960x540) and the
        // full-resolution canvas, and the clamp bounds must be the reach.
        struct FocusReachProbe
        {
            bool valid = false;
            double zoom = 1.0;
            double reachMinX = 0.0, reachMaxX = 0.0, reachMinY = 0.0, reachMaxY = 0.0;
            double clampMinX = 0.0, clampMaxX = 0.0, clampMinY = 0.0, clampMaxY = 0.0;
        };
        bool ProbeFocusReach(uint32_t pictureW, uint32_t pictureH, uint32_t canvasW, uint32_t canvasH, int64_t t100ns,
            FocusReachProbe& out) const;
        // Clip rectangle of the two focus overlay canvases and their panel
        // sizes (DIPs); a canvas that is not laid out reports 0.
        struct FocusOverlayClipState
        {
            double monitorCanvasW = 0.0, monitorCanvasH = 0.0;
            double monitorClipW = 0.0, monitorClipH = 0.0;
            double thumbCanvasW = 0.0, thumbCanvasH = 0.0;
            double thumbClipW = 0.0, thumbClipH = 0.0;
        };
        FocusOverlayClipState FocusOverlayClips() const noexcept;
        // Emulates an anchor drag that started on a board of the given size
        // (the inspector thumbnail) and reports the zoomed picture rect both
        // overlays draw: each must follow its own board, not the drag source.
        // Needs a selected zoom clip under the playhead; the drag state is
        // restored before returning.
        struct FocusDragProbe
        {
            bool valid = false;
            double zoom = 1.0;
            double monitorBoardW = 0.0, monitorBoardH = 0.0;
            double monitorPictureW = 0.0, monitorPictureH = 0.0;
            double thumbBoardW = 0.0, thumbBoardH = 0.0;
            double thumbPictureW = 0.0, thumbPictureH = 0.0;
            double anchorX = 0.0, anchorY = 0.0;        // monitor anchor (DIPs)
        };
        bool ProbeFocusDragFromBoard(double boardW, double boardH, FocusDragProbe& out);
        // The accelerator command path used by OnKeyDown (Ctrl+C / V /
        // Shift+V included). Returns true when the key was consumed.
        bool ProcessAccelerator(int vk, bool ctrl, bool shift, bool alt);

        // ---- v0.10 Visual Scene public / automation APIs -------------------
        struct SceneOverlayClipState
        {
            double cropCanvasW = 0.0, cropCanvasH = 0.0;
            double cropClipW = 0.0, cropClipH = 0.0;
            double camCanvasW = 0.0, camCanvasH = 0.0;
            double camClipW = 0.0, camClipH = 0.0;
        };
        struct SceneOverlayCoordProbe
        {
            bool valid = false;
            bool lowRes = false;
            uint32_t previewW = 0, previewH = 0;
            NormalizedRect2D cropNorm{};
            NormalizedRect2D cameraNorm{};
        };
        bool SetSceneCanvasAspect(CanvasAspectPreset preset, uint32_t customW = 1920u, uint32_t customH = 1080u);
        bool SetSceneCrop(const NormalizedRect2D& rect, bool clipOverride);
        bool ResetSceneCrop(bool clipOverride);
        void SetCropOverlayActive(bool active);
        bool IsCropOverlayActive() const noexcept { return m_cropOverlayActive; }
        void SetCameraOverlayActive(bool active);
        bool IsCameraOverlayActive() const noexcept { return m_cameraOverlayActive; }
        bool SetSceneBackground(const CanvasBackgroundConfig& bg, bool enabled);
        bool SetSceneCardLayout(const CardLayoutSettings& card);
        bool SetSceneMockup(const MockupSettings& mockup, bool follow3dMotion = true);
        bool SetSceneCameraPost(const CameraPostLayout& cam, bool customized = true);
        bool SetSceneCameraBeauty(const CameraBeautySettings& beauty);
        bool AddCameraMotionClipAt(int64_t start100ns, double durationSec, CameraShapePreset targetShape, std::string* outId = nullptr);
        bool SelectCameraMotionClip(const std::string& id);
        void ClearCameraMotionSelection();
        bool RemoveCameraMotionClipSelected();
        int CameraMotionClipCount() const noexcept;
        std::string SelectedCameraMotionId() const noexcept { return m_camMotionSelId; }
        bool SaveCurrentScenePreset(const std::string& id, const std::string& name, bool isDefault, const std::string& presetsDirOverride = {});
        bool ApplyScenePreset(const ScenePreset& preset, bool clipOnly);
        bool SetSceneCutTransition(double durationSec, PresetTransitionEasing easing);
        std::string SceneSummaryUtf8() const;
        bool LastFrameSceneApplied() const noexcept { return m_lastFrameSceneApplied; }
        SceneOverlayClipState SceneOverlayClips() const noexcept;
        bool ProbeSceneOverlayCoords(SceneOverlayCoordProbe& out) const;
        bool ProbeCodecExportEstimate(uint32_t srcW, uint32_t srcH, VideoCodec codec, TimelineExportResolution res,
            TimelineExportEstimate& outEst, std::wstring& outNotice) const;
        // ---- v0.12 visual layers (automation / smoke API) ----
        bool AddBlurAt(int64_t start100ns, double durationSec, std::string* outId = nullptr);
        bool AddSpotlightAt(int64_t start100ns, double durationSec, std::string* outId = nullptr);
        bool AddOverlayFromSource(const std::string& sourceId, int64_t start100ns, double durationSec, std::string* outId = nullptr);
        bool AddStickerFromImage(const std::string& imagePathUtf8, int64_t start100ns, double durationSec, std::string* outId = nullptr);
        bool SelectVisualClip(const std::string& id);
        void ClearVisualSelection();
        bool RemoveVisualClipSelected();
        bool OrganizeVisualLayersSelected();
        bool SetVisualRect(const std::string& id, const NormalizedRect2D& rect);
        bool SetVisualTrack(const std::string& id, int track);
        int VisualClipCount() const noexcept;
        const std::string& SelectedVisualClipId() const noexcept { return m_visualSelId; }
        std::string VisualSummaryUtf8() const;
        // Inspector radius slider of the selected visual clip: false when no
        // clip is selected or the row is hidden; otherwise its visible value.
        bool ProbeVisualRadiusSlider(double& outValue) const noexcept;
        bool LastFrameVisualApplied() const noexcept { return m_lastFrameVisualApplied; }
        void SetVisualLanesPinned(bool pinned);
        bool VisualLanesPinned() const noexcept { return m_timelineCtl.VisualLanesPinned(); }
        // ---- v0.14 HTML motion (automation / smoke API) ----
        // Adds an overlay clip (`track` < 0 = lowest free layer); returns the
        // new clip id through `outId`.
        bool AddHtmlOverlayAt(int64_t start100ns, double durationSec, const std::string& templateId, std::string* outId = nullptr, int track = -1);
        // Inserts a full-screen chapter transition (Motion clip) on the main
        // track at `at100ns`; later clips shift by the transition duration.
        bool InsertHtmlTransitionAt(int64_t at100ns, double durationSec, const std::string& templateId, std::string* outId = nullptr);
        bool SelectHtmlClip(const std::string& id);
        void ClearHtmlSelection();
        bool RemoveHtmlClipSelected();
        bool SetHtmlParamSelected(const std::string& name, const std::string& value);
        bool SetHtmlElementEditSelected(const std::string& elementId, const MotionElementEdit& edit);
        bool SetHtmlElementHiddenSelected(const std::string& elementId, bool hidden);
        bool SetHtmlTrack(const std::string& id, int track);
        int HtmlClipCount() const noexcept;
        int HtmlTransitionCount() const noexcept;
        const std::string& SelectedHtmlClipId() const noexcept { return m_htmlSelId; }
        const std::string& SelectedHtmlElementId() const noexcept { return m_htmlSelElementId; }
        std::string HtmlSummaryUtf8() const;
        bool ProbeHtmlGainSlider(double& outValue) const noexcept;
        bool LastFrameHtmlApplied() const noexcept { return m_lastFrameHtmlApplied; }
        bool HtmlRuntimeAvailable() const noexcept;
        std::string HtmlRuntimeStateUtf8() const;

    private:
        friend struct te_detail::AliveToken;

        // Passkey: only Create() can mint it. The constructor is public solely so
        // std::make_shared can reach it; external callers cannot name the tag.
        struct CtorTag { explicit CtorTag() = default; };
    public:
        TimelineEditorWindow(CtorTag, std::string packageDirUtf8, TimelineEditorHost host, EditorLayoutConfig layout);
    private:

        // ---- nested job / state types --------------------------------------
        struct SourceRangeState
        {
            double inSec = 0.0;
            double outSec = -1.0;      // < 0 = source end
            bool touched = false;
        };

        struct PreviewRequest
        {
            std::string packageDirUtf8;
            std::shared_ptr<const EditTimeline> timeline;
            int64_t time100ns = 0;
            uint32_t width = 0;
            uint32_t height = 0;
            uint64_t epoch = 0;
            bool reopen = false;
            double fps = 30.0;                 // export frame rate (motion-blur sub-frame interval)
            std::shared_ptr<std::atomic<bool>> cancel;
        };

        struct ExportJob
        {
            std::atomic<bool> cancel{ false };
            std::atomic<bool> finished{ false };
            std::atomic<bool> threadDone{ false };
            std::atomic<int> lastPercent{ 0 };
            std::atomic<int64_t> lastProgressMs{ 0 };
            uint64_t generation = 0;
            std::string packageDirUtf8;
            std::shared_ptr<const EditTimeline> timeline;
            std::string outputPathUtf8;
            std::string tempPathUtf8;
            std::string tempFileTag;
            bool outputExistedBefore = false;
            bool rangeOnly = false;
            TimelineExportOptions options;
            TimelineExportResult result{};
        };

        struct BgEditJob
        {
            std::atomic<bool> cancel{ false };
            std::atomic<bool> done{ false };
            uint64_t generation = 0;
            std::string title;
            std::string clipIdToSelect;          // filled by the worker
            MotionClipKind motionKind = MotionClipKind::Zoom;
            std::string motionIdToSelect;        // v0.9: motion clip to select after applying
            std::string audioClipIdToSelect;     // v0.11: audio clip to select after applying
            std::string successMessage;
            std::string failurePrefix;
            bool copied = false;
            std::string storedPathUtf8;
            std::shared_ptr<const EditTimeline> timeline;   // result (worker)
            std::string error;                               // failure (worker)
            std::function<bool(BgEditJob&)> work;
        };

        // v0.14 idle pre-render job (one at a time; caller-owned thread).
        struct PrerenderJob
        {
            std::atomic<bool> cancel{ false };
            std::atomic<bool> done{ false };
            uint64_t generation = 0;
            std::string packageDirUtf8;
            std::shared_ptr<const EditTimeline> timeline;
            PrerenderKeyInputs inputs{};
            PrerenderSegment segment{};
            size_t plannedCount = 0;
            size_t cachedCount = 0;
            PrerenderJobResult result{};
        };

        // v0.11 audio-only export (.m4a) job; same lifetime rules as ExportJob.
        struct AudioExportJob
        {
            std::atomic<bool> cancel{ false };
            std::atomic<bool> finished{ false };
            std::atomic<bool> threadDone{ false };
            std::atomic<int> lastPercent{ 0 };
            uint64_t generation = 0;
            std::string packageDirUtf8;
            std::shared_ptr<const EditTimeline> timeline;
            std::string outputPathUtf8;
            bool outputExistedBefore = false;
            TimelineAudioExportResult result{};
        };

        // v0.11 voice-over take: the mixer's drain thread writes the WAV and
        // the per-chunk peaks (mutex), the UI thread owns the job object.
        struct VoiceoverJob
        {
            std::string wavPathUtf8;
            int64_t start100ns = 0;                 // playhead when the take started
            std::atomic<bool> cancel{ false };      // Esc / shutdown: discard the file
            std::atomic<bool> micOk{ false };
            std::atomic<uint64_t> frames{ 0 };
            std::atomic<float> lastPeak{ 0.0f };
            std::string micStatus;                   // guarded by mutex after Start()
            std::mutex mutex;
            std::vector<float> peaks;                // one peak per 20 ms chunk (guarded)
            std::vector<std::string> warnings;       // mixer warnings (guarded)
            WavWriter writer;
        };

        // ---- construction / UI builders ------------------------------------
        void Construct();
        void BuildUi();
        void BuildTitleBar();
        void BuildToolbar();
        void BuildMediaBin();
        void BuildMonitor();
        void BuildInspector();
        void BuildTimelineArea();
        void BuildExportStrip();
        void BuildStatusBar();
        void BuildExportPanel();
        void BuildShortcutSheet();
        te::ctl::Button MakeToolButton(const wchar_t* glyph, const std::wstring& text, const std::wstring& tooltip, te::ctl::Button* out = nullptr);
        te::prim::ToggleButton MakeToolToggle(const wchar_t* glyph, const std::wstring& text, const std::wstring& tooltip, te::prim::ToggleButton* out = nullptr);
        te::ctl::TextBlock MakeSectionTitle(const std::wstring& text);
        te::ctl::Border MakeSplitter(bool horizontal);
        void HookSplitter(const te::ctl::Border& splitter, int id, bool horizontal);
        void CreateWindowShell();
        void ApplyLayoutToWindow(bool firstTime);
        void ApplyTheme();
        void HookWindowEvents();
        void HookAppWindowEvents();
        void UnhookAppWindowEvents();
        void RefreshWindowHandle();
        bool EnsureAppWindow();
        void ApplyInitialWindowRect();
        void ApplyWindowIcons();
        void CaptureWindowBounds();
        void FocusRoot();
        void RegisterTimelineCallbacks();

        // ---- model / edits -------------------------------------------------
        void LoadTimelineFromDisk(bool keepPlayhead);
        void ApplyTimeline(std::shared_ptr<const EditTimeline> next, bool record, const std::string& status);
        void AfterTimelineChanged(bool structureChanged);
        // The window-level lane selections (main track / motion / camera motion /
        // audio / visual / subtitle) are mutually exclusive: one inspector card and
        // one Delete/D target. A pending selection honoured by AfterTimelineChanged
        // drops the realised selection of every other lane through this helper
        // (state, the visual crop-drag flags and the control mirrors; no UI
        // refresh, the caller refreshes once at the end). Pending requests of the
        // other lanes are left alone, so a later pending lane still wins as before.
        enum class LaneSelection : uint8_t { MainTrack, Motion, CameraMotion, Audio, Visual, Subtitle, Html };
        void DropOtherLaneSelections(LaneSelection keep);
        void RecomputeMergeBoundaries();
        void CommitLiveSpeed();
        void ScheduleSave();
        void FlushSave();
        std::vector<std::string> EffectiveSelection() const;
        const EditClip* ClipForEdit() const noexcept;
        std::vector<std::string> SortedSelectionByStart() const;
        bool ApplyToEachSelected(const std::function<Result<EditTimeline>(const EditTimeline&, const std::string&)>& op,
            std::shared_ptr<const EditTimeline>& out, const std::string& failureStatus);
        void RunBackgroundEdit(std::shared_ptr<BgEditJob> job);
        void OnBgEditFinished(uint64_t generation);
        void StartImportDialog(ImportMediaMode mode);
        void StartRelinkDialog(const std::string& sourceId);
        void BeginShutdown(bool force);

        // ---- UI refresh ----------------------------------------------------
        void RebuildSourceList();
        void RebuildSourceCards();
        te::xaml::UIElement BuildSourceCard(const te::TeSourceVisual& visual, const EditMediaSource& source);
        void RefreshTimelineControl();
        void UpdateSelectionUi();
        void UpdateInspector();
        void UpdateMarkerList();
        void UpdateToolbarState();
        void SetPlayButtonGlyph(const wchar_t* glyph, const std::wstring& tooltip);
        void UpdateStatusBar();
        void UpdateTitle();
        void UpdateTimeDisplay();
        void UpdateMonitorHint();
        void UpdateZoomUi();
        void UpdatePaneVisibility();
        void UpdateExportPanelUi();
        void UpdateExportStrip();
        void SetStatus(const std::string& utf8);
        void SetStatusW(const std::wstring& text);
        void ShowMessage(const std::wstring& title, const std::wstring& body);
        void ShowConfirm(const std::wstring& title, const std::wstring& body, std::function<void()> onConfirm);
        void ShowOverlays();

        // ---- playback / preview -------------------------------------------
        void RequestPreviewFrame(int64_t time100ns, bool reopen);
        void RequestHoverFrame(int64_t time100ns);
        void StartPlayback();
        void StopPlayback();
        void OnPlaybackTick();
        int64_t FrameStep100ns() const noexcept;
        void StartPreviewWorker();
        void StopPreviewWorker();
        void PreviewWorkerLoop(std::shared_ptr<te_detail::AliveToken> alive);
        void ComputePreviewSize();
        void OnPreviewOpened(bool ok, const std::string& error, uint32_t srcW, uint32_t srcH, bool hasCamera, bool hasOverlays,
            bool hasBakedCursor, std::vector<std::string> warnings);
        void OnPreviewFrame(uint64_t epoch, TimelinePreviewFrameResult frame);
        void OnPreviewFailed(const std::string& error);

        // ---- media cache ---------------------------------------------------
        void EnsureVisualRequests(const std::shared_ptr<te::TeSourceVisual>& visual);
        void CancelVisualRequests();
        void OnVisualResult(const std::string& sourceId, bool waveform, int state, std::shared_ptr<void> payload, const std::string& error);
        void UpdateSourceCardBadges(const std::shared_ptr<te::TeSourceVisual>& visual);

        // ---- export -------------------------------------------------------
        void EnsureHevcCapability();
        TimelineExportOptions BuildExportOptions(bool rangeOnly, const std::string& tempTag, bool estimateOnly) const;
        bool SelectedContiguousRange(int64_t& start100ns, int64_t& end100ns) const;
        void RefreshExportEstimate();
        // Runs on the export thread; touches nothing but the job, so the window
        // may be destroyed while an export is still winding down.
        static void RunExportJob(std::shared_ptr<ExportJob> job, std::weak_ptr<TimelineEditorWindow> weak,
            std::shared_ptr<te_detail::AliveToken> alive, te::dqns::DispatcherQueue dq);
        void OnExportProgress(uint64_t generation, int percent);
        void OnExportFinished(uint64_t generation);
        void CancelExportInternal(bool waitForThread);
        void NotifyExportFinishedHost(const ExportJob& job);

        // ---- layout persistence -------------------------------------------
        void PersistLayout();
        void SchedulePersistLayout();
        void ApplyPaneWidths();
        void OnSplitterMoved(int id, double positionPx);

        // ---- input ---------------------------------------------------------
        void OnKeyDown(te::inp::KeyRoutedEventArgs const& e);
        void OnTimelinePlayheadChanged(int64_t t);
        void OnTimelineHover(int64_t t);
        void OnTimelineSelectionChanged(const std::vector<std::string>& ids);
        void OnSourceDropped(int64_t at100ns, const TimelineEditorDragPayload& payload);
        void OnViewChanged(double zoom, double scrollSec);
        void TogglePane(bool bin);
        void InsertSourceAtPlayhead(const std::string& sourceId);

        // ---- close ---------------------------------------------------------
        void OnClosing(bool force, bool& cancel);
        void HandleClosed();

        // ---- v0.9 camera motion --------------------------------------------
        // Inspector section (selected zoom / 3D clip + track settings + opening)
        // and the focus-board overlays (monitor + inspector thumbnail).
        struct MotionSlider
        {
            te::ctl::Slider slider{ nullptr };
            te::ctl::TextBlock value{ nullptr };
            int decimals = 2;
            std::wstring suffix;        // value label suffix ("×", "°", " ms"...)
            double min = 0.0;
            double max = 1.0;
        };
        struct FocusOverlay
        {
            te::ctl::Canvas canvas{ nullptr };
            te::shp::Rectangle reach{ nullptr };      // focus-centre range (edge-safe inset included)
            te::shp::Rectangle picture{ nullptr };    // letterboxed source as composited
            te::shp::Ellipse anchor{ nullptr };       // focus point
            te::shp::Line crossH{ nullptr };
            te::shp::Line crossV{ nullptr };
            te::ctl::Border tag{ nullptr };          // "3D 运镜" / "开场姿态" caption (scrim)
            te::ctl::TextBlock tagText{ nullptr };
        };
        struct MotionInspectorUi
        {
            te::ctl::StackPanel section{ nullptr };
            te::ctl::TextBlock info{ nullptr };
            te::ctl::Button autoZoomBtn{ nullptr };
            te::ctl::Button clearAutoBtn{ nullptr };
            // focus board (thumbnail)
            te::ctl::Border focusCard{ nullptr };
            te::ctl::Grid focusHost{ nullptr };
            te::ctl::Image focusImage{ nullptr };
            FocusOverlay focusOverlay;
            te::ctl::TextBlock focusHint{ nullptr };
            // zoom clip
            te::ctl::Border zoomCard{ nullptr };
            te::prim::ToggleButton autoToggle{ nullptr };
            te::ctl::TextBox startBox{ nullptr };
            te::ctl::TextBox endBox{ nullptr };
            te::ctl::ComboBox holdCombo{ nullptr };
            te::ctl::ComboBox easingCombo{ nullptr };
            te::xaml::UIElement springRow{ nullptr };
            te::ctl::StackPanel bezierRows{ nullptr };
            MotionSlider zoom, push, focusX, focusY, transIn, transOut, springDamping, bezierX1, bezierY1, bezierX2, bezierY2;
            te::ctl::Button copyBtn{ nullptr };
            te::ctl::Button pasteBtn{ nullptr };
            te::ctl::Button pasteAttrsBtn{ nullptr };
            te::ctl::Button deleteBtn{ nullptr };
            // 3D clip
            te::ctl::Border d3Card{ nullptr };
            te::ctl::ComboBox keyframeCombo{ nullptr };
            te::ctl::Button addKeyBtn{ nullptr };
            te::ctl::Button removeKeyBtn{ nullptr };
            te::ctl::ComboBox d3EasingCombo{ nullptr };
            MotionSlider pitch, yaw, roll, perspective, d3Zoom, offsetX, offsetY;
            te::ctl::TextBox d3StartBox{ nullptr };
            te::ctl::TextBox d3EndBox{ nullptr };
            te::ctl::Button d3CopyBtn{ nullptr };
            te::ctl::Button d3PasteBtn{ nullptr };
            te::ctl::Button d3PasteAttrsBtn{ nullptr };
            te::ctl::Button d3DeleteBtn{ nullptr };
            // track-wide settings
            te::ctl::Border settingsCard{ nullptr };
            te::ctl::CheckBox parallaxToggle{ nullptr };
            te::ctl::CheckBox vignetteToggle{ nullptr };
            te::ctl::CheckBox blurToggle{ nullptr };
            te::ctl::CheckBox dofToggle{ nullptr };
            MotionSlider parallax, vignette, subframes, shutter, dof, inset;
            te::ctl::TextBlock qualityText{ nullptr };
            // opening
            te::ctl::Border openingCard{ nullptr };
            te::ctl::ComboBox presetCombo{ nullptr };
            te::ctl::CheckBox screenToggle{ nullptr };
            te::ctl::CheckBox cameraToggle{ nullptr };
            te::ctl::CheckBox posterToggle{ nullptr };
            MotionSlider openDuration, openStagger;
            std::wstring keyframeKey;           // labels of the keyframe combo (rebuild only on change)
        };
        void BuildMotionInspector(te::ctl::StackPanel& body);
        void UpdateMotionInspector();
        te::xaml::UIElement MakeMotionSliderRow(const std::wstring& caption, MotionSlider& out, double min, double max, double step,
            int decimals, std::function<void(double)> onChanged);
        void HookSecondsBox(const te::ctl::TextBox& box, const std::function<bool(double)>& applySec);
        // Focus board (monitor overlay + inspector thumbnail share the geometry).
        void UpdateFocusBoard();
        void UpdateMonitorOverlaySize();
        void BuildFocusOverlay(FocusOverlay& overlay);
        void DrawFocusOverlay(FocusOverlay& overlay, const te_motion::BoardGeometry& g, double markerPx, bool draggable,
            const wchar_t* tagText, bool isMonitor);
        void SetOverlayClip(FocusOverlay& overlay, double w, double h);
        bool BeginFocusDrag(const ZoomClip& clip, const te::wf::Rect& board);
        void FocusDragStart(te::xaml::UIElement const& source, te::wf::Rect board, te::inp::PointerRoutedEventArgs const& e);
        void FocusDragMove(te::xaml::UIElement const& source, te::inp::PointerRoutedEventArgs const& e, te::wf::Rect board);
        void FocusDragEnd();
        bool ZoomClipDraggable() const noexcept;
        // Live edits (one history entry per gesture, like the speed slider).
        bool ApplyMotionLive(Result<EditTimeline> next, const std::string& failureStatus);
        void SetMotionLiveStatus(const std::string& status);
        void CommitMotionLive();
        void OnMotionClipClicked(MotionClipKind kind, const std::string& id, bool ctrl);
        void OnMotionLaneCreate(MotionClipKind kind, int64_t start100ns, int64_t duration100ns);
        void OnMotionClipDrag(MotionClipKind kind, const std::string& id, int64_t start100ns, int64_t duration100ns, bool final);
        const ZoomClip* SelectedZoom() const noexcept;
        const Motion3dClip* Selected3d() const noexcept;
        bool SelectNewMotionClip(const EditTimeline& tl, MotionClipKind kind, int64_t at100ns);
        bool AddMotionClip(MotionClipKind kind, int64_t start100ns, double durationSec, std::string* outId);

        // ---- v0.10 visual scene overlays & inspector -----------------------
        struct CropOverlay
        {
            te::ctl::Canvas canvas{ nullptr };
            te::shp::Rectangle masks[4]{ nullptr, nullptr, nullptr, nullptr };
            te::shp::Rectangle box{ nullptr };
            te::shp::Line thirds[4]{ nullptr, nullptr, nullptr, nullptr };
            te::shp::Rectangle handles[8]{ nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
        };
        struct CameraOverlay
        {
            te::ctl::Canvas canvas{ nullptr };
            te::shp::Rectangle box{ nullptr };
            te::shp::Rectangle resizeHandle{ nullptr };
        };
        struct SceneInspectorUi
        {
            te::ctl::StackPanel section{ nullptr };
            te::ctl::ComboBox aspectCombo{ nullptr };
            te::xaml::UIElement customSizeRow{ nullptr };
            te::ctl::TextBox customWidthBox{ nullptr };
            te::ctl::TextBox customHeightBox{ nullptr };
            te::ctl::Button applyCustomBtn{ nullptr };
            te::ctl::CheckBox cropOverlayCheck{ nullptr };
            te::ctl::CheckBox cropClipScopeCheck{ nullptr };
            te::ctl::Button cropResetBtn{ nullptr };
            te::ctl::TextBlock cropReadoutText{ nullptr };

            te::ctl::ComboBox bgModeCombo{ nullptr };
            MotionSlider bgDensitySlider, bgOpacitySlider, bgSpeedSlider;
            te::ctl::Button bgPickFileBtn{ nullptr };
            te::ctl::TextBlock bgFileText{ nullptr };
            te::ctl::ComboBox winWallpaperCombo{ nullptr };
            MotionSlider cardPaddingSlider, cardScaleSlider, cardRadiusSlider, cardBorderSlider, cardShadowSlider, cardBlurSlider;

            te::ctl::ComboBox mockupCombo{ nullptr };
            te::ctl::TextBox mockupTitleBox{ nullptr };
            te::ctl::TextBox mockupUrlBox{ nullptr };
            te::ctl::CheckBox mockupFollow3dCheck{ nullptr };

            te::ctl::ComboBox camShapeCombo{ nullptr };
            te::ctl::CheckBox camOverlayCheck{ nullptr };
            te::ctl::CheckBox camAvoidCheck{ nullptr };
            MotionSlider camRadiusSlider, camSizeSlider, camZoomSlider;
            te::ctl::CheckBox beautyEnableCheck{ nullptr };
            MotionSlider beautySmoothSlider, beautyBrightenSlider;
            MotionSlider camSyncSlider;
            te::ctl::Button camSyncAddBtn{ nullptr };
            te::ctl::Button camSyncClearBtn{ nullptr };
            te::ctl::TextBlock camSyncInfoText{ nullptr };
            te::ctl::Button camMotionAddBtn{ nullptr };
            te::ctl::Button camMotionDelBtn{ nullptr };
            te::ctl::ComboBox camMotionShapeCombo{ nullptr };
            te::ctl::TextBlock camMotionInfoText{ nullptr };

            te::ctl::TextBox presetNameBox{ nullptr };
            te::ctl::Button presetSaveBtn{ nullptr };
            te::ctl::ComboBox presetCombo{ nullptr };
            te::ctl::Button presetApplyAllBtn{ nullptr };
            te::ctl::Button presetApplyClipBtn{ nullptr };
            te::ctl::Button presetClearClipBtn{ nullptr };
            te::ctl::Button presetSetDefaultBtn{ nullptr };
            te::ctl::Button presetDeleteBtn{ nullptr };
            MotionSlider cutDurationSlider;
            te::ctl::ComboBox cutEasingCombo{ nullptr };
        };
        // v0.11 audio mix inspector: buses, ducking, loudness / limiter, sound
        // synth, the selected audio clip, track actions and the live voice-over.
        struct AudioInspectorUi
        {
            te::ctl::StackPanel section{ nullptr };
            te::ctl::TextBlock trackInfoText{ nullptr };
            te::ctl::StackPanel busCard{ nullptr };
            MotionSlider systemGainSlider, micGainSlider;
            te::ctl::CheckBox systemMuteCheck{ nullptr };
            te::ctl::CheckBox micMuteCheck{ nullptr };
            te::ctl::ComboBox denoiseCombo{ nullptr };
            te::ctl::CheckBox duckEnableCheck{ nullptr };
            te::ctl::StackPanel duckBody{ nullptr };
            MotionSlider duckAttackSlider, duckReleaseSlider, duckDepthSlider, duckThresholdSlider;
            te::ctl::CheckBox loudEnableCheck{ nullptr };
            MotionSlider loudTargetSlider;
            te::ctl::TextBlock loudInfoText{ nullptr };
            te::ctl::CheckBox limiterEnableCheck{ nullptr };
            MotionSlider limiterCeilingSlider;
            te::ctl::CheckBox synthEnableCheck{ nullptr };
            te::ctl::StackPanel synthBody{ nullptr };
            te::ctl::CheckBox synthTypingCheck{ nullptr };
            te::ctl::CheckBox synthClickCheck{ nullptr };
            te::ctl::CheckBox synthWhooshCheck{ nullptr };
            te::ctl::ComboBox synthTypingCombo{ nullptr };
            te::ctl::ComboBox synthClickCombo{ nullptr };
            te::ctl::ComboBox synthWhooshCombo{ nullptr };
            MotionSlider synthTypingGainSlider, synthClickGainSlider, synthWhooshGainSlider, synthPitchSlider, synthGapSlider;
            te::ctl::Button synthAuditionTypingBtn{ nullptr };
            te::ctl::Button synthAuditionClickBtn{ nullptr };
            te::ctl::Button synthAuditionWhooshBtn{ nullptr };
            te::ctl::TextBlock synthInfoText{ nullptr };
            te::ctl::StackPanel clipCard{ nullptr };
            te::ctl::Border clipCardBorder{ nullptr };
            te::ctl::TextBlock clipInfoText{ nullptr };
            te::ctl::TextBox clipLabelBox{ nullptr };
            te::ctl::ComboBox clipKindCombo{ nullptr };
            te::ctl::ComboBox clipLaneCombo{ nullptr };
            MotionSlider clipGainSlider, clipFadeInSlider, clipFadeOutSlider, clipSpeedSlider;
            te::ctl::CheckBox clipMuteCheck{ nullptr };
            te::ctl::CheckBox clipLockCheck{ nullptr };
            te::ctl::Button clipSplitBtn{ nullptr };
            te::ctl::Button clipDeleteBtn{ nullptr };
            te::ctl::Button importBtn{ nullptr };
            te::ctl::Button compactBtn{ nullptr };
            te::ctl::Button voiceoverBtn{ nullptr };
            te::ctl::Button exportM4aBtn{ nullptr };
            te::ctl::StackPanel voCard{ nullptr };
            te::ctl::Border voCardBorder{ nullptr };
            te::ctl::TextBlock voStatusText{ nullptr };
            te::ctl::Canvas voCanvas{ nullptr };
            te::shp::Polyline voWave{ nullptr };
        };
        void BuildSceneOverlays();
        void UpdateSceneOverlays();
        void SetCanvasRectClip(te::ctl::Canvas const& canvas, double w, double h);
        void BuildSceneInspector(te::ctl::StackPanel& body);
        void UpdateSceneInspector();
        void RefreshWindowsWallpapersList();
        void RefreshScenePresetsList(const std::string& presetsDirOverride);
        te::xaml::UIElement MakeSceneSliderRow(const std::wstring& caption, MotionSlider& out, double min, double max, double step,
            int decimals, std::function<void(double)> onChanged);
        // Same row layout with a value suffix ("dB", " ms", "×", " LUFS").
        te::xaml::UIElement MakeAudioSliderRow(const std::wstring& caption, MotionSlider& out, double min, double max, double step,
            int decimals, const std::wstring& suffix, std::function<void(double)> onChanged);
        void ApplySceneLive(EditTimeline next, const std::string& status);
        void CommitSceneLive();
        void OnCameraMotionClicked(const std::string& id, bool ctrl);
        void OnCameraMotionLaneCreate(int64_t start100ns, int64_t duration100ns);
        void OnCameraMotionDrag(const std::string& id, int64_t start100ns, int64_t duration100ns, bool final);

        // ---- v0.11 audio mix -----------------------------------------------
        // Inspector section (buses, ducking, loudness / limiter, sound synth,
        // selected audio clip, track actions, live voice-over) and its refresh.
        void BuildAudioInspector(te::ctl::StackPanel& body);
        void UpdateAudioInspector();
        // Slider gestures share the debounced commit funnel of the scene
        // sliders (one history entry per gesture, committed by CommitSceneLive).
        void ApplyAudioLive(EditTimeline next, const std::string& status);
        void OnAudioClipClicked(const std::string& id, bool ctrl);
        void OnAudioSplitAt(int64_t time100ns, const std::string& clipId);
        void ClearAudioSelection();
        std::wstring AudioAnalysisText();
        // Audio preview thread (export mix engine + WASAPI push renderer).
        void StartAudioThread();
        void StopAudioThread();
        void AudioThreadMain();
        void AudioPreviewPlay();
        void AudioPreviewStop();
        void AudioPreviewSetMuted(bool muted);
        void AudioPreviewReopen();
        // Plays one synthesized sound through the preview device (idle only).
        void AuditionSynth(SynthSoundKind kind);
        // Background whole-timeline loudness / ducking analysis.
        void ScheduleAudioAnalysis();
        void RunAudioAnalysis();
        void StartAudioAnalysisThread();
        void StopAudioAnalysisThread();
        void AudioAnalysisThreadMain(const std::weak_ptr<TimelineEditorWindow>& weak,
            const std::shared_ptr<te_detail::AliveToken>& alive, const te::dqns::DispatcherQueue& dq);
        void CancelAudioAnalysisJobs();
        void OnAudioAnalysisFinished(uint64_t generation, std::shared_ptr<TimelineAudioAnalysis> result,
            std::shared_ptr<const EditTimeline> timeline);
        // Voice-over recording through AudioCaptureMixer (microphone only).
        bool StartVoiceoverRecording();
        void FinishVoiceover(bool placeClip);
        void OnVoiceoverTick();
        void UpdateVoiceoverWave();
        // Audio import / .m4a export.
        void StartAudioImportDialog(AudioClipKind kind);
        // Runs on the export thread (never touches the window: static body).
        static void RunAudioExportJob(std::shared_ptr<AudioExportJob> job, std::weak_ptr<TimelineEditorWindow> weak,
            std::shared_ptr<te_detail::AliveToken> alive, te::dqns::DispatcherQueue dq);
        void OnAudioExportProgress(uint64_t generation, int percent);
        void OnAudioExportFinished(uint64_t generation);
        void CancelAudioExportInternal(bool waitForThread);
        // Project switch / shutdown teardown.
        void ResetAudioForProjectChange();
        void ShutdownAudio();
        // ---- v0.12 visual layers: privacy blur / spotlight, B-Roll, stickers --
        // Monitor overlay for the selected visual clip (drag = move, 8 handles =
        // resize, Alt skips canvas snapping). The rect is canvas-normalized
        // (or source-normalized for follow-motion clips, drawn approximately).
        struct VisualOverlay
        {
            te::ctl::Canvas canvas{ nullptr };
            te::shp::Rectangle box{ nullptr };
            te::shp::Line guides[4]{ nullptr, nullptr, nullptr, nullptr };   // snapped guide highlights (2 vertical + 2 horizontal)
            te::shp::Rectangle handles[8]{ nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
            te::ctl::Border tagBg{ nullptr };
            te::ctl::TextBlock tag{ nullptr };
        };
        struct VisualInspectorUi
        {
            te::ctl::StackPanel section{ nullptr };
            te::ctl::Border addCard{ nullptr };
            te::ctl::Button addBlurBtn{ nullptr };
            te::ctl::Button addSpotlightBtn{ nullptr };
            te::ctl::Button addOverlayBtn{ nullptr };
            te::ctl::Button addStickerBtn{ nullptr };
            te::ctl::Button organizeBtn{ nullptr };
            te::ctl::Button pinLanesBtn{ nullptr };
            te::ctl::CheckBox aboveCameraCheck{ nullptr };
            te::ctl::TextBlock infoText{ nullptr };
            // Selected clip card (rows toggled per family).
            te::ctl::Border clipCard{ nullptr };
            te::ctl::TextBlock clipTitle{ nullptr };
            te::ctl::Button deleteBtn{ nullptr };
            te::ctl::Button layerUpBtn{ nullptr };
            te::ctl::Button layerDownBtn{ nullptr };
            te::ctl::TextBlock layerText{ nullptr };
            te::ctl::TextBlock rectText{ nullptr };
            te::xaml::UIElement radiusRow{ nullptr };
            MotionSlider xSlider, ySlider, wSlider, hSlider, fadeInSlider, fadeOutSlider, radiusSlider;
            te::ctl::StackPanel blurRows{ nullptr };
            MotionSlider strengthSlider;
            te::ctl::StackPanel spotRows{ nullptr };
            MotionSlider dimmingSlider, concentrationSlider;
            te::ctl::StackPanel overlayRows{ nullptr };
            te::ctl::ComboBox sourceCombo{ nullptr };
            te::ctl::ComboBox maskCombo{ nullptr };
            MotionSlider opacitySlider, volumeSlider, speedSlider;
            te::ctl::CheckBox followMotionCheck{ nullptr };
            std::string sourceComboKey;             // sources identity when the combo was last filled
            te::ctl::StackPanel stickerRows{ nullptr };
            MotionSlider stkOpacitySlider, rotationSlider, strokeSlider, shadowSlider, backdropBlurSlider;
            te::ctl::ComboBox enterAnimCombo{ nullptr };
            te::ctl::ComboBox exitAnimCombo{ nullptr };
            te::ctl::CheckBox stkFollowMotionCheck{ nullptr };
            te::ctl::CheckBox hideBelowCheck{ nullptr };
        };
        void BuildVisualOverlays();
        void UpdateVisualOverlays();
        void BuildVisualInspector(te::ctl::StackPanel& body);
        void UpdateVisualInspector();
        void OnVisualClipClicked(VisualLaneFamily family, const std::string& id, bool ctrl);
        void OnVisualLaneCreate(VisualLaneFamily family, int64_t start100ns, int64_t duration100ns);
        void OnVisualClipDrag(VisualLaneFamily family, const std::string& id, int64_t start100ns, int64_t duration100ns, bool final);
        void ApplyVisualLive(Result<EditTimeline> next, const std::string& status);
        void CommitVisualLive();
        int FreeTrackFor(VisualClipFamily family, int64_t start100ns, int64_t end100ns, const std::string& excludeId) const noexcept;
        bool AddVisualClipTiming(int64_t start100ns, double durationSec, int64_t* outStart, int64_t* outDur) const noexcept;
        void SetVisualRectLive(const std::string& id, const NormalizedRect2D& rect, const std::string& status);
        bool SetVisualTrackSelected(int newTrack);
        // ---- v0.14 HTML motion: overlay-lane clips + main-track transitions --
        // Monitor overlay for the selected element of the selected clip
        // (click = select, drag = move, 8 handles = scale, stem = rotate).
        // Every gesture becomes a MotionElementEdit on the clip.
        struct HtmlOverlay
        {
            te::ctl::Canvas canvas{ nullptr };
            te::ctl::Canvas outlines{ nullptr };
            te::shp::Rectangle box{ nullptr };
            te::shp::Rectangle handles[8]{ nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
            te::shp::Line rotStem{ nullptr };
            te::shp::Rectangle rotHandle{ nullptr };
            te::ctl::Border tagBg{ nullptr };
            te::ctl::TextBlock tag{ nullptr };
        };
        struct HtmlInspectorUi
        {
            te::ctl::StackPanel section{ nullptr };
            te::ctl::Border addCard{ nullptr };
            te::ctl::ComboBox templateCombo{ nullptr };
            te::ctl::Button addOverlayBtn{ nullptr };
            te::ctl::Button insertTransitionBtn{ nullptr };
            te::ctl::TextBlock runtimeText{ nullptr };
            te::ctl::TextBlock infoText{ nullptr };
            // Selected clip card.
            te::ctl::Border clipCard{ nullptr };
            te::ctl::TextBlock clipTitle{ nullptr };
            te::ctl::Button deleteBtn{ nullptr };
            te::ctl::ComboBox clipTemplateCombo{ nullptr };
            te::ctl::TextBlock timingText{ nullptr };
            te::ctl::StackPanel trackRow{ nullptr };
            te::ctl::Button trackUpBtn{ nullptr };
            te::ctl::Button trackDownBtn{ nullptr };
            te::ctl::TextBlock trackText{ nullptr };
            te::ctl::StackPanel overlayRows{ nullptr };
            MotionSlider opacitySlider, fadeInSlider, fadeOutSlider;
            te::ctl::StackPanel paramsHost{ nullptr };
            std::vector<std::pair<std::string, te::ctl::TextBox>> paramBoxes;   // declared parameter -> text box
            std::string paramsKey;                 // clip|template when the rows were last built
            te::ctl::ComboBox elementCombo{ nullptr };
            std::string elementComboKey;
            te::ctl::StackPanel elementRows{ nullptr };
            te::ctl::CheckBox hiddenCheck{ nullptr };
            te::ctl::StackPanel transformRows{ nullptr };
            MotionSlider offXSlider, offYSlider, scaleSlider, rotSlider;
            te::xaml::UIElement colorRow{ nullptr };
            te::ctl::TextBox colorBox{ nullptr };
            te::xaml::UIElement weightRow{ nullptr };
            te::ctl::ComboBox weightCombo{ nullptr };
            te::ctl::StackPanel imageRow{ nullptr };
            te::ctl::Button imageBtn{ nullptr };
            te::ctl::TextBlock imageText{ nullptr };
            te::ctl::Button resetElementBtn{ nullptr };
            te::ctl::StackPanel cameraRows{ nullptr };
            te::ctl::CheckBox cameraCheck{ nullptr };
            MotionSlider camXSlider, camYSlider, camWSlider, camHSlider, camRadiusSlider;
            te::ctl::StackPanel audioRows{ nullptr };
            te::ctl::CheckBox audioMuteCheck{ nullptr };
            MotionSlider gainSlider;
            te::xaml::UIElement labelRow{ nullptr };
            te::ctl::TextBox labelBox{ nullptr };
        };
        void BuildHtmlOverlays();
        void UpdateHtmlOverlays();
        void BuildHtmlInspector(te::ctl::StackPanel& body);
        void UpdateHtmlInspector();
        void SelectHtmlElement(const std::string& elementId);
        void BeginHtmlElementDrag(CropDragHandle handle, const std::string& elementId, const HtmlMotionClipData& data,
            const te_scene::OverlayRectDip& box, double px, double py) noexcept;
        void ApplyHtmlLive(Result<EditTimeline> next, const std::string& status);
        void CommitHtmlLive();
        void SetHtmlElementEditLive(const std::string& elementId, const MotionElementEdit& edit, const std::string& status);
        void OnHtmlClipClicked(const std::string& id, bool ctrl);
        void OnHtmlLaneCreate(int track, int64_t start100ns, int64_t duration100ns);
        void OnHtmlClipDrag(const std::string& id, int64_t start100ns, int64_t duration100ns, bool final);
        bool SetHtmlTrackSelected(int newTrack);
        bool AddHtmlOverlayTiming(int64_t start100ns, double durationSec, double maxSec, int64_t* outStart, int64_t* outDur) const noexcept;
        int FreeHtmlTrackFor(int64_t start100ns, int64_t end100ns, const std::string& excludeId) const noexcept;
        std::string SelectedTemplateIdForAdd() const;
        MotionElementEdit CurrentHtmlElementEdit() const noexcept;
        void ApplyHtmlCameraRectLive(int field, double value);
        bool ReplaceHtmlImageSlotSelected();
        void RebuildHtmlParamRows(const HtmlMotionTemplateInfo& tpl, const std::string& clipId);

        // ---- v0.14 idle pre-render cache ----
        // AC power + user idle + editor not busy: renders the first uncached
        // chunk (>= 10 s clips, <= 30 s pieces) of the current export settings
        // on an IDLE-priority thread so that a later export reuses the video.
        void StartPrerenderScheduler();
        void StopPrerenderScheduler(bool joinWorker);
        void PrerenderTick();
        bool PrerenderBusy() const noexcept;
        void LaunchPrerenderJob();
        void OnPrerenderFinished(uint64_t generation, bool ok, bool cancelled, uint64_t bytes, const std::string& error);

        // ---- v0.13 subtitle workbench & acoustic pause helpers (defined in TimelineEditorSubtitleUi.h)
        void BuildSubtitleWorkbench(te::ctl::Grid const& binLayout, te::ctl::ScrollViewer const& mediaScroll);
        void UpdateSubtitleWorkbench();
        void BuildSubtitleInspector(te::ctl::StackPanel const& body);
        void UpdateSubtitleInspector();
        void SelectSubtitleCue(const std::string& id, bool seekPlayhead = true);
        void ClearSubtitleSelection();
        bool RemoveSubtitleCueSelected();
        void ApplySubtitleLive(EditTimeline next, const std::string& status);
        void CommitSubtitleLive();
        void CommitTimelineEdit(EditTimeline next, const std::string& status)
        {
            ApplyTimeline(std::make_shared<EditTimeline>(std::move(next)), true, status);
        }
        void SetSubtitleJobBusy(bool busy, const std::wstring& label = {});
        void CancelSubtitleBackgroundJob(bool waitBounded);
        void StartSpeechTranscribeWorker(SpeechTranscribeOptions opts, bool appendMode);
        AudioExtractTrackScope SelectedSubtitleAudioScope() const;
        void InvalidateStalePausePlanIfNeeded();
        void AnalyzeTimelinePausesUi();
        void TightenTimelinePausesUi();
        void RunSpeechTranscribeUi();
        void HandleSubtitleTimelineDrag(const std::string& cueId, int64_t start100ns, int64_t duration100ns, bool finalCommit);

        // ---- v0.15 editing assistant (defined in TimelineEditorAssistant.h / TimelineEditorAssistantUi.h)
        // The only state worker threads may touch: a mutex-guarded copy of the
        // committed timeline + revision token + environment, published by the
        // UI thread (PublishAssistantSnapshot). Worker threads never dereference
        // `this`; they post the UI apply through the DispatcherQueue.
        struct AssistantSharedState
        {
            std::mutex mutex;
            std::shared_ptr<const EditTimeline> timeline;   // last committed state
            uint64_t revision = 0;                          // EditHistory::Generation() at that moment
            std::string packageDirUtf8;
            std::string projectName;
            bool projectOpen = false;
            SpeechTranscribeOptions speech{};
            bool speechConfigured = false;
            std::string speechStatusHint;
            bool shuttingDown = false;
            std::vector<std::shared_ptr<std::atomic<bool>>> inFlight;   // cancel flags of running tool calls
            // Bumped by the UI thread whenever another project is opened. A
            // worker that started against an earlier generation drops its
            // UI callbacks and refuses to commit, whatever revision it holds.
            uint64_t sessionGen = 0;
        };
        // Bridge requests wait here for the dedicated bridge worker thread,
        // so the pipe thread keeps reading (and can deliver
        // notifications/cancelled) while a tool call is in flight. The queue,
        // the pipe handler and the worker loop live in the core header so the
        // unit tests run the very same code (no UI dependency).
        using AssistantBridgeQueue = mortalsc::McpBridgeQueue;
        struct AssistantPaneUi
        {
            te::ctl::ScrollViewer scroll{ nullptr };
            te::ctl::TextBlock statusText{ nullptr };
            te::ctl::CheckBox enabledCheck{ nullptr };
            te::ctl::ComboBox providerCombo{ nullptr };
            te::ctl::StackPanel cliBox{ nullptr };
            te::ctl::TextBox cliBoxEdit{ nullptr };
            te::ctl::TextBlock cliHint{ nullptr };
            te::ctl::StackPanel apiBox{ nullptr };
            te::ctl::TextBox apiUrlBox{ nullptr };
            te::ctl::TextBox apiModelBox{ nullptr };
            te::ctl::PasswordBox apiKeyBox{ nullptr };
            te::ctl::ComboBox timeoutCombo{ nullptr };
            te::ctl::Button saveConfigBtn{ nullptr };
            te::ctl::TextBlock saveStatusText{ nullptr };
            // v0.16: the save-status sentence is rebuilt from this state on a language
            // switch; validation / save errors are one-shot overlays that fall back to
            // the unsaved-changes hint (the card is still dirty).
            enum class SaveStatus : uint8_t { Clean, Dirty, SavedEnabled, SavedDisabled };
            SaveStatus saveStatus{ SaveStatus::Clean };
            te::ctl::TextBox promptBox{ nullptr };
            te::ctl::Button runBtn{ nullptr };
            te::ctl::Button cancelBtn{ nullptr };
            te::ctl::Button undoRoundBtn{ nullptr };
            te::ctl::Button clearInspectionBtn{ nullptr };
            te::ctl::ProgressBar progress{ nullptr };
            te::ctl::TextBlock roundText{ nullptr };
            te::ctl::StackPanel stepsPanel{ nullptr };
            te::ctl::Button toggleStepsBtn{ nullptr };
            te::ctl::TextBlock resultText{ nullptr };
            bool stepsExpanded = false;
        };
        // Configuration resolved for one round (copied on the UI thread).
        struct AssistantRoundConfig
        {
            std::string provider = "local";   // local | cli | api
            std::string cliCommand;
            std::string apiBaseUrl;
            std::string apiModel;
            std::string apiKey;
            uint32_t timeoutMs = kAssistantTimeoutDefaultMs;
        };
        void RefreshAssistantEnvironment();
        void PublishAssistantSnapshot();
        AssistantRoundConfig LoadAssistantConfig() const;
        bool AssistantEnabled() const;
        void BuildAssistantPane(te::ctl::Grid const& binLayout);
        void BuildAssistantQuickBar();
        void UpdateAssistantPane();
        void UpdateAssistantSteps();
        void SetAssistantQuickBarVisible(bool visible);
        void SaveAssistantConfigFromUi();
        void LoadAssistantConfigIntoUi();
        // v0.16: rebuilds the config card's save-status sentence from m_ai.saveStatus
        // in the current language (hot switch); see AssistantPaneUi::SaveStatus.
        void UpdateAssistantSaveStatusText();
        void StartAssistantRound(const std::string& promptUtf8);
        // inlineOnUiThread: the smoke runs the worker on the UI thread so the
        // result is deterministic (the apply step then skips the queue hop).
        void StartAssistantRoundInternal(const std::string& promptUtf8, bool inlineOnUiThread);
        void CancelAssistantRound();
        void FinishAssistantRound(bool ok, bool cancelled, const std::string& text, const std::string& lastErrorCode);
        void UndoAssistantRound();
        void AppendAssistantStep(AssistantStepRecord step);
        void ClearAssistantSteps();
        void UpdateAssistantBridge();
        void StartAssistantBridge();
        void StopAssistantBridge();
        void ShutdownAssistant();
        // UI thread: validates the optimistic lock (generation + snapshot identity)
        // and commits the staged write as ONE history entry of the round.
        Result<EditTimeline> CommitAssistantWriteOnUi(const std::shared_ptr<const EditTimeline>& snapshot, uint64_t revision,
            EditTimeline next, const std::string& toolName);
        // Worker threads (round thread / bridge pipe thread): runs one tool against
        // the published snapshot; the apply step is posted to the UI thread
        // (or executed directly when inlineOnUiThread — the caller IS the UI thread).
        static McpToolResult CallAssistantToolOnWorker(const std::shared_ptr<AssistantSharedState>& state,
            const te::dqns::DispatcherQueue& dq, const std::weak_ptr<TimelineEditorWindow>& weak,
            const std::shared_ptr<te_detail::AliveToken>& alive, const std::shared_ptr<std::atomic<bool>>& cancel,
            const std::string& name, const JsonValue& args, std::chrono::steady_clock::time_point deadline,
            bool inlineOnUiThread, AssistantStepRecord& stepOut);
        static void AssistantRoundWorker(std::weak_ptr<TimelineEditorWindow> weak, std::shared_ptr<te_detail::AliveToken> alive,
            std::shared_ptr<AssistantSharedState> state, te::dqns::DispatcherQueue dq, std::shared_ptr<std::atomic<bool>> cancel,
            AssistantRoundConfig cfg, std::string promptUtf8, std::string playheadLabelUtf8, bool inlineOnUiThread);
        static McpToolResult AssistantCallWithStep(const std::shared_ptr<AssistantSharedState>& state,
            const te::dqns::DispatcherQueue& dq, const std::weak_ptr<TimelineEditorWindow>& weak,
            const std::shared_ptr<te_detail::AliveToken>& alive, const std::shared_ptr<std::atomic<bool>>& cancel,
            const AssistantRoundConfig& cfg, const std::string& name, const JsonValue& args, AssistantStepRecord& stepOut,
            std::chrono::steady_clock::time_point deadline, bool inlineOnUiThread);
        static std::string AssistantApiChatTurn(const AssistantRoundConfig& cfg, const std::string& bodyJson,
            const std::atomic<bool>& cancel, std::string& errorOut);
        static std::string AssistantCliRun(const AssistantRoundConfig& cfg, const std::string& promptUtf8,
            const std::atomic<bool>& cancel, std::string& errorOut, bool& timedOut);

    private:
        // identity / host
        std::string m_packageDirUtf8;
        TimelineEditorHost m_host;
        EditorLayoutConfig m_layout;
        std::shared_ptr<te_detail::AliveToken> m_alive{ std::make_shared<te_detail::AliveToken>() };
        bool m_closed = false;
        bool m_closingStarted = false;
        bool m_constructed = false;
        std::string m_projectName;

        // window objects
        te::xaml::Window m_window{ nullptr };
        te::mwing::AppWindow m_appWindow{ nullptr };
        bool m_appWindowHooked = false;
        bool m_initialRectApplied = false;
        bool m_iconsApplied = false;
        te::ctl::UserControl m_root{ nullptr };
        te::dqns::DispatcherQueue m_dq{ nullptr };
        HWND m_hwnd = nullptr;
        HICON m_iconBig = nullptr;
        HICON m_iconSmall = nullptr;
        te::TeTheme m_theme;

        // root layout
        te::ctl::Grid m_rootGrid{ nullptr };
        te::ctl::Grid m_titleBar{ nullptr };
        te::ctl::TextBlock m_titleText{ nullptr };
        te::ctl::Grid m_mainGrid{ nullptr };
        te::ctl::ColumnDefinition m_binCol{ nullptr };
        te::ctl::ColumnDefinition m_inspectorCol{ nullptr };
        te::ctl::RowDefinition m_timelineRow{ nullptr };
        te::ctl::Border m_binSplitter{ nullptr };
        te::ctl::Border m_inspectorSplitter{ nullptr };
        te::ctl::Border m_timelineSplitter{ nullptr };

        // toolbar
        te::ctl::Grid m_toolbar{ nullptr };
        te::ctl::Button m_undoBtn{ nullptr };
        te::ctl::Button m_redoBtn{ nullptr };
        te::ctl::Button m_splitBtn{ nullptr };
        te::ctl::Button m_deleteBtn{ nullptr };
        te::ctl::Button m_freezeBtn{ nullptr };
        te::ctl::Button m_blackBtn{ nullptr };
        te::ctl::Button m_markerBtn{ nullptr };
        te::ctl::Button m_fitBtn{ nullptr };
        te::prim::ToggleButton m_snapBtn{ nullptr };
        te::prim::ToggleButton m_lowResBtn{ nullptr };
        te::prim::ToggleButton m_prerenderBtn{ nullptr };   // v0.14 idle pre-render cache toggle
        te::prim::ToggleButton m_binToggleBtn{ nullptr };
        te::prim::ToggleButton m_inspectorToggleBtn{ nullptr };
        te::ctl::Button m_helpBtn{ nullptr };
        te::ctl::Button m_exportBtn{ nullptr };

        // media bin
        te::ctl::Border m_binPane{ nullptr };
        te::ctl::Grid m_binHeader{ nullptr };
        te::ctl::TextBlock m_binSummary{ nullptr };
        te::ctl::Button m_importCopyBtn{ nullptr };
        te::ctl::Button m_importRefBtn{ nullptr };
        te::ctl::StackPanel m_binList{ nullptr };
        te::ctl::TextBlock m_binEmpty{ nullptr };

        // monitor
        te::ctl::Border m_monitorStage{ nullptr };
        te::ctl::Grid m_monitorGrid{ nullptr };
        te::ctl::Image m_monitorImage{ nullptr };
        te::WriteableBitmap m_monitorBitmap{ nullptr };
        te::ctl::TextBlock m_monitorEmpty{ nullptr };
        te::ctl::Border m_transportBar{ nullptr };
        te::ctl::Button m_toStartBtn{ nullptr };
        te::ctl::Button m_stepBackBtn{ nullptr };
        te::ctl::Button m_playBtn{ nullptr };
        te::ctl::Button m_stepFwdBtn{ nullptr };
        te::ctl::Button m_toEndBtn{ nullptr };
        te::ctl::TextBlock m_timecodeText{ nullptr };
        te::ctl::TextBlock m_durationText{ nullptr };
        te::ctl::TextBlock m_monitorBadge{ nullptr };

        // inspector
        te::ctl::Border m_inspectorPane{ nullptr };
        te::ctl::TextBox m_labelBox{ nullptr };
        te::ctl::Slider m_speedSlider{ nullptr };
        te::ctl::TextBlock m_speedValueText{ nullptr };
        te::ctl::TextBlock m_clipInfoText{ nullptr };
        te::ctl::Button m_mergeAllBtn{ nullptr };
        te::ctl::TextBlock m_projectInfoText{ nullptr };
        te::ctl::StackPanel m_markerList{ nullptr };
        te::ctl::TextBlock m_markerEmpty{ nullptr };
        te::ctl::Button m_resetLayoutBtn{ nullptr };
        te::ctl::Button m_saveBtn{ nullptr };

        // timeline area
        TimelineEditorTimelineControl m_timelineCtl;
        te::ctl::Grid m_timelineArea{ nullptr };
        te::ctl::Grid m_timelineHost{ nullptr };           // sized area of the timeline control (rows re-fit on visual lanes)
        te::ctl::Slider m_zoomSlider{ nullptr };
        te::ctl::Button m_zoomInBtn{ nullptr };
        te::ctl::Button m_zoomOutBtn{ nullptr };
        te::ctl::Button m_zoomFitBtn{ nullptr };
        te::prim::ToggleButton m_snapToggleBtn{ nullptr };
        te::ctl::TextBlock m_timelineInfo{ nullptr };

        // export strip
        te::ctl::Grid m_exportStrip{ nullptr };
        te::ctl::ProgressBar m_exportProgress{ nullptr };
        te::ctl::TextBlock m_exportPercentText{ nullptr };
        te::ctl::TextBlock m_exportStatusText{ nullptr };
        te::ctl::Button m_exportBackgroundBtn{ nullptr };
        te::ctl::Button m_exportCancelBtn{ nullptr };
        te::ctl::Button m_exportLocateBtn{ nullptr };
        te::ctl::Button m_exportOpenBtn{ nullptr };
        te::ctl::Button m_exportStripCloseBtn{ nullptr };

        // export panel (overlay)
        te::ctl::Border m_exportPanel{ nullptr };        // scrim + centered card
        bool m_expRangeOnly = false;
        te::ctl::RadioButton m_expRangeWholeRadio{ nullptr };
        te::ctl::RadioButton m_expRangeSelectedRadio{ nullptr };
        te::ctl::ComboBox m_expResolutionCombo{ nullptr };
        te::ctl::ComboBox m_expFpsCombo{ nullptr };
        te::ctl::ComboBox m_expCodecCombo{ nullptr };
        te::ctl::ComboBox m_expQualityCombo{ nullptr };
        te::ctl::TextBlock m_expEstimateText{ nullptr };
        te::ctl::Button m_expStartBtn{ nullptr };
        te::ctl::Button m_expCloseBtn{ nullptr };

        // shortcut sheet (overlay)
        te::ctl::Border m_shortcutSheet{ nullptr };

        // status bar
        te::ctl::Grid m_statusBar{ nullptr };
        te::ctl::TextBlock m_statusText{ nullptr };
        te::ctl::TextBlock m_statsText{ nullptr };
        bool m_dialogOpen = false;                // a ContentDialog is showing
        std::string m_timelineSourcesKey;         // detects source-list changes (preview reopen)

        // model
        EditHistory m_history;
        std::shared_ptr<const EditTimeline> m_timeline;
        bool m_dirty = false;
        std::vector<std::string> m_selection;
        std::vector<std::string> m_pendingSelection;
        std::map<std::string, SourceRangeState> m_ranges;
        std::vector<TimelineEditorMergeBoundary> m_mergeBoundaries;
        int64_t m_playhead100ns = 0;
        int64_t m_shown100ns = 0;
        int64_t m_hover100ns = -1;
        bool m_playing = false;
        std::chrono::steady_clock::time_point m_playStartClock{};
        int64_t m_playStart100ns = 0;
        uint64_t m_renderEpoch = 0;
        uint64_t m_shownEpoch = 0;               // newest epoch whose frame reached the monitor
        bool m_framePending = false;
        int m_markerSeq = 1;
        bool m_speedLive = false;
        std::shared_ptr<const EditTimeline> m_speedLiveBase;
        bool m_updatingUi = false;
        bool m_updatingZoomSlider = false;
        TimelineEditorDragPayload m_dragPayload;
        std::string m_statusUtf8;

        // timers
        te::dqns::DispatcherQueueTimer m_playTimer{ nullptr };
        te::dqns::DispatcherQueueTimer m_saveTimer{ nullptr };
        te::dqns::DispatcherQueueTimer m_layoutTimer{ nullptr };
        te::dqns::DispatcherQueueTimer m_speedCommitTimer{ nullptr };
        te::dqns::DispatcherQueueTimer m_motionCommitTimer{ nullptr };
        te::dqns::DispatcherQueueTimer m_sceneCommitTimer{ nullptr };
        te::dqns::DispatcherQueueTimer m_subCommitTimer{ nullptr };

        // preview worker
        std::thread m_previewThread;
        std::mutex m_previewMutex;
        std::condition_variable m_previewCv;
        std::optional<PreviewRequest> m_previewPending;
        std::atomic<bool> m_previewStop{ false };
        std::shared_ptr<std::atomic<bool>> m_activePreviewCancel;
        std::atomic<bool> m_previewThreadRunning{ false };
        std::atomic<uint64_t> m_framesRendered{ 0 };
        std::string m_previewOpenPackage;
        bool m_previewOpened = false;
        std::string m_previewError;
        uint32_t m_primaryW = 0;
        uint32_t m_primaryH = 0;
        uint32_t m_previewW = 0;
        uint32_t m_previewH = 0;
        bool m_previewHasCamera = false;
        bool m_previewHasOverlays = false;
        bool m_previewHasBakedCursor = false;
        bool m_lastFrameUsedGpu = false;
        bool m_lastFrameComposited = false;
        bool m_lastFrameHasPip = false;
        int64_t m_lastFrameClipIndex = -1;
        EditClipKind m_lastFrameKind = EditClipKind::Media;

        // media cache
        std::vector<std::shared_ptr<te::TeSourceVisual>> m_visuals;
        std::map<std::string, std::shared_ptr<te::TeSourceVisual>> m_visualById;
        std::map<std::string, te::ctl::TextBlock> m_cardWaveBadge;
        std::map<std::string, te::ctl::TextBlock> m_cardThumbBadge;
        std::map<std::string, te::ctl::Border> m_cardMissingBadge;

        // background edits (import / relink)
        std::shared_ptr<BgEditJob> m_bgJob;
        std::thread m_bgThread;
        std::atomic<uint64_t> m_bgGen{ 0 };
        std::atomic<bool> m_bgRunning{ false };

        // v0.14 idle pre-render (one low-priority worker; keys = export keys)
        std::shared_ptr<PrerenderJob> m_prerenderJob;
        std::thread m_prerenderThread;
        std::atomic<uint64_t> m_prerenderGen{ 0 };
        std::atomic<bool> m_prerenderRunning{ false };
        std::string m_prerenderLastStatus;      // last finished chunk (status bar / log)
        size_t m_prerenderPlannedCount = 0;
        size_t m_prerenderCachedCount = 0;

        // export
        std::shared_ptr<ExportJob> m_exportJob;
        std::thread m_exportThread;
        std::atomic<uint64_t> m_exportGen{ 0 };
        ExportState m_exportState = ExportState::Idle;
        std::string m_exportLastPath;
        std::string m_exportLastError;
        int m_exportLastPercent = -1;
        bool m_exportStripVisible = false;
        bool m_hevcChecked = false;
        bool m_hevcAvailable = false;
        int m_expResolutionIndex = 0;
        int m_expFpsIndex = 0;
        int m_expCodecIndex = 0;
        int m_expQualityIndex = 1;
        te::ctl::TextBlock m_expMotionText{ nullptr };       // export panel: motion summary + quality hint
        te::ctl::TextBlock m_expSceneText{ nullptr };        // v0.10 export panel: scene summary
        te::ctl::TextBlock m_expClampNoticeText{ nullptr };  // v0.10 export panel: H.264 4096px auto-clamp notice

        // v0.10 visual scene UI state
        te::ctl::Button m_sceneSettingsBtn{ nullptr };
        te::prim::ToggleButton m_cropToggleBtn{ nullptr };
        te::ctl::Button m_addCamMotionBtn{ nullptr };
        te::prim::ToggleButton m_monitorCropToggleBtn{ nullptr };
        te::prim::ToggleButton m_monitorCamToggleBtn{ nullptr };
        CropOverlay m_cropOverlay;
        CameraOverlay m_cameraOverlay;
        SceneInspectorUi m_sceneUi;
        bool m_sceneLive = false;
        std::shared_ptr<const EditTimeline> m_sceneLiveBase;
        std::string m_sceneLiveStatus;
        std::string m_camMotionSelId;
        std::string m_pendingCamMotionSelId;
        bool m_cropOverlayActive = false;
        bool m_cropScopeClip = false;
        bool m_cropDragging = false;
        CropDragHandle m_cropDragHandle = CropDragHandle::None;
        NormalizedRect2D m_cropDragStartRect{};
        double m_cropDragStartX = 0.0;
        double m_cropDragStartY = 0.0;
        bool m_cameraOverlayActive = false;
        bool m_cameraDragging = false;
        bool m_cameraResizing = false;
        CameraPostLayout m_cameraDragStartLayout{};
        double m_cameraDragStartX = 0.0;
        double m_cameraDragStartY = 0.0;
        bool m_lastFrameSceneApplied = false;
        // v0.12 visual layers
        VisualOverlay m_visualOverlay;
        VisualInspectorUi m_visualUi;
        std::string m_visualSelId;
        std::string m_pendingVisualSelId;
        bool m_visualDragging = false;
        CropDragHandle m_visualDragHandle = CropDragHandle::None;
        NormalizedRect2D m_visualDragStartRect{};
        double m_visualDragStartX = 0.0;
        double m_visualDragStartY = 0.0;
        CanvasSnapResult m_visualSnap{};      // last snap result (guide highlights)
        bool m_lastFrameVisualApplied = false;
        // v0.14 HTML motion
        HtmlOverlay m_htmlOverlay;
        HtmlInspectorUi m_htmlUi;
        std::string m_htmlSelId;
        std::string m_pendingHtmlSelId;
        std::string m_htmlSelElementId;
        bool m_htmlDragging = false;
        CropDragHandle m_htmlDragHandle = CropDragHandle::None;
        std::string m_htmlDragElementId;
        MotionElementEdit m_htmlDragStartEdit{};
        te_scene::OverlayRectDip m_htmlDragBox{};
        double m_htmlDragStartX = 0.0;
        double m_htmlDragStartY = 0.0;
        double m_htmlDragCentreX = 0.0;
        double m_htmlDragCentreY = 0.0;
        double m_htmlDragAngleDeg = 0.0;
        std::vector<HtmlMotionLayerLayout> m_lastFrameHtmlLayers;   // element boxes of the frame on screen
        bool m_lastFrameHtmlApplied = false;
        uint64_t m_htmlOutlineEpoch = 0;      // shown epoch the outlines were built for (0 = none)
        std::string m_htmlOutlineClip;
        std::string m_htmlOutlineSel;
        std::vector<WallpaperEntry> m_windowsWallpapers;
        std::vector<ScenePreset> m_cachedScenePresets;

        // v0.11 audio mix UI state
        te::ctl::Button m_audioSettingsBtn{ nullptr };
        te::ctl::Button m_voiceoverBtn{ nullptr };
        AudioInspectorUi m_audioUi;
        std::string m_audioSelId;
        std::string m_pendingAudioSelId;
        bool m_audioLive = false;                      // the live slider gesture touched the audio block
        // audio preview thread: the thread owns the session + player; the UI
        // only posts commands through the mutex / condition variable below and
        // reads the published atomics.
        std::thread m_audioThread;
        std::mutex m_audioMutex;
        std::condition_variable m_audioCv;
        std::atomic<bool> m_audioStop{ false };
        std::atomic<bool> m_audioThreadRunning{ false };
        std::atomic<bool> m_audioPlaying{ false };
        std::atomic<uint32_t> m_audioPlayGen{ 0 };          // generation of the current play command
        std::atomic<uint32_t> m_audioPlayedGen{ 0 };        // generation the published position belongs to
        std::atomic<int64_t> m_audioPlayed100ns{ -1 };       // output-clock position heard (-1 = no audio clock)
        std::atomic<uint64_t> m_audioUnderruns{ 0 };
        std::string m_audioLastError;                        // guarded by m_audioMutex
        std::string m_audioErrorForUi;                       // copied under the mutex, read by the UI
        // command slot (guarded by m_audioMutex)
        bool m_audioCmdReopen = false;
        bool m_audioCmdPlay = false;
        bool m_audioCmdStop = false;
        bool m_audioCmdAudition = false;
        bool m_audioCmdMute = false;
        bool m_audioCmdMutedValue = false;
        uint32_t m_audioCmdPlayGen = 0;
        int64_t m_audioCmdPlayStart100ns = 0;
        SynthSoundKind m_audioCmdAuditionKind = SynthSoundKind::Typing;
        int m_audioCmdAuditionVariant = 0;
        double m_audioCmdAuditionGainDb = 0.0;
        double m_audioCmdAuditionPitch = 1.0;
        std::shared_ptr<const EditTimeline> m_audioCmdTimeline;     // timeline to bind at the next play
        std::string m_audioCmdPackageUtf8;                          // package the timeline belongs to
        std::shared_ptr<TimelineAudioAnalysis> m_audioCmdAnalysis;   // analysis made for that timeline
        std::shared_ptr<const EditTimeline> m_audioCmdAnalysisTimeline;   // snapshot m_audioCmdAnalysis was made for
        // loudness / ducking analysis (background)
        te::dqns::DispatcherQueueTimer m_audioAnalysisTimer{ nullptr };
        // One worker for every pass. `RunAudioAnalysis` only drops the latest
        // snapshot into the slot and cancels the pass in flight (flag checked
        // between blocks and between source opens); the UI thread never joins
        // the worker, so a slow previous pass never blocks an edit.
        struct AudioAnalysisJob {
            std::shared_ptr<const EditTimeline> timeline;
            std::string packageDirUtf8;
            uint64_t generation = 0;
            std::shared_ptr<std::atomic<bool>> cancel;
        };
        std::thread m_audioAnalysisThread;
        std::mutex m_audioAnalysisMutex;
        std::condition_variable m_audioAnalysisCv;
        std::shared_ptr<AudioAnalysisJob> m_audioAnalysisJob;      // latest queued, not started
        std::shared_ptr<AudioAnalysisJob> m_audioAnalysisRunning;  // being analyzed by the worker
        std::atomic<bool> m_audioAnalysisStop{ false };
        std::atomic<bool> m_audioAnalysisThreadRunning{ false };
        std::atomic<uint64_t> m_audioAnalysisGen{ 0 };
        std::atomic<int> m_audioAnalysisState{ 0 };
        std::shared_ptr<TimelineAudioAnalysis> m_audioAnalysis;
        std::shared_ptr<const EditTimeline> m_audioAnalysisTimeline;   // snapshot m_audioAnalysis was made for (O(1) staleness check)
        // .m4a export
        std::shared_ptr<AudioExportJob> m_audioExportJob;
        std::thread m_audioExportThread;
        std::atomic<uint64_t> m_audioExportGen{ 0 };
        ExportState m_audioExportState = ExportState::Idle;
        std::string m_audioExportLastPath;
        std::string m_audioExportLastError;
        int m_audioExportPercent = -1;
        // voice-over recording
        std::shared_ptr<VoiceoverJob> m_voJob;
        std::unique_ptr<AudioCaptureMixer> m_voMixer;
        RecordingTimeline m_voTimeline;
        te::dqns::DispatcherQueueTimer m_voTimer{ nullptr };
        te::dqns::DispatcherQueueTimer m_prerenderTimer{ nullptr };   // v0.14 idle pre-render tick
        int64_t m_voStart100ns = 0;
        bool m_voPlaybackStarted = false;
        int m_voTicks = 0;

        // v0.13 subtitle workbench & acoustic pause state
        te::ctl::Button m_subtitleToolBtn{ nullptr };
        SubtitleWorkbenchUi m_subWorkbench;
        SubtitleInspectorUi m_subUi;
        int m_leftPaneTab = 0; // 0 = 媒体区, 1 = 字幕校对
        std::string m_subSelId;
        bool m_subLive = false;
        std::shared_ptr<const EditTimeline> m_subLiveBase;
        std::string m_subLiveStatus;
        AcousticPauseReport m_lastPauseReport;
        PauseTightenPlan m_lastPausePlan;
        std::vector<std::string> m_systemFontFamilies;
        struct SubtitleBgJobState
        {
            std::atomic<bool> cancel{ false };
            std::atomic<bool> done{ false };
        };
        std::shared_ptr<SubtitleBgJobState> m_subBgJob;
        std::thread m_subBgThread;
        std::atomic<bool> m_subBgRunning{ false };

        // v0.15 editing assistant state (UI thread unless noted)
        te::ctl::Button m_aiToolBtn{ nullptr };
        std::shared_ptr<AssistantSharedState> m_aiState{ std::make_shared<AssistantSharedState>() };  // shared with worker threads
        AssistantPaneUi m_ai;
        McpBridgeServer m_aiBridge;                      // named-pipe server, only while provider == cli
        std::shared_ptr<McpServerHandler> m_aiBridgeHandler;
        std::thread m_aiBridgeThread;                    // executes bridge requests off the pipe thread
        std::shared_ptr<AssistantBridgeQueue> m_aiBridgeQueue;
        std::atomic<uint64_t> m_aiSessionGen{ 0 };       // project session generation (mirrored into AssistantSharedState)
        AssistantRoundTracker m_aiRound;
        std::thread m_aiThread;                         // one assistant round
        std::shared_ptr<std::atomic<bool>> m_aiRoundCancel;
        std::shared_ptr<std::atomic<bool>> m_aiRoundDone;   // set by the worker right before it posts the completion
        std::atomic<bool> m_aiRoundRunning{ false };
        bool m_aiLastOk = false;
        bool m_aiLastCancelled = false;
        std::string m_aiFinalText;
        std::string m_aiLastError;
        bool m_aiAutomationEnabled = false;             // SetAssistantEnabledForTest (smoke): override the saved flag
        bool m_aiAutomationOverride = false;
        std::string m_aiAutomationProvider;             // SetAssistantProviderForTest (smoke): "" = saved value
        std::vector<te::ctl::TextBlock> m_aiStepDetails;
        std::string m_aiStepsKey;                       // identity of the rendered step list (rebuild only on change)
        bool m_aiQuickBarVisible = false;
        te::ctl::Border m_aiQuickBar{ nullptr };
        te::ctl::TextBox m_aiQuickBox{ nullptr };
        te::ctl::TextBlock m_aiQuickHint{ nullptr };

        // v0.9 camera motion
        te::ctl::Button m_autoZoomBtn{ nullptr };
        te::ctl::Button m_addZoomBtn{ nullptr };
        te::ctl::Button m_add3dBtn{ nullptr };
        te::ctl::Button m_motionSettingsBtn{ nullptr };
        te::ctl::Grid m_monitorFrame{ nullptr };             // wraps the monitor image + overlay (fitted size)
        FocusOverlay m_monitorOverlay;                       // focus board over the latest composited frame
        MotionInspectorUi m_motionUi;
        te_motion::Selection m_motionSel;
        te_motion::Selection m_pendingMotionSel;
        std::optional<MotionClipboard> m_motionClipboard;
        bool m_motionLive = false;
        std::shared_ptr<const EditTimeline> m_motionLiveBase;
        std::string m_motionLiveStatus;
        bool m_focusDragging = false;
        te_motion::Pt m_focusDragOffset;                     // pointer - anchor (board DIPs) at drag start
        te_motion::BoardGeometry m_focusDragGeom;            // drag-start geometry (frozen mapping, drag-source board)
        MotionViewState m_focusDragView;                     // the dragged clip's target view (frozen for the gesture)
        bool m_focusDragMoved = false;
        te_motion::BoardGeometry m_focusGeom;                // latest board geometry (monitor space)
        int m_focusOverlayShown = 0;                         // 0 hidden, 1 anchor + reach, 2 annotated (3D / opening)
        int m_3dKeyframeIndex = 0;
        bool m_lastFrameMotionApplied = false;
        int m_lastFrameMotionSubframes = 1;
        int m_lastFrameMotionSupersample = 1;
        double m_monitorFrameW = 0.0;
        double m_monitorFrameH = 0.0;

        // splitters
        int m_splitterDrag = 0;          // 0 none, 1 media bin, 2 inspector, 3 timeline
        double m_splitterStartPos = 0.0;
        double m_splitterStartValue = 0.0;
        te::ctl::Border m_splitterElement{ nullptr };

        // overlays
        bool m_shortcutSheetVisible = false;
        bool m_exportPanelVisible = false;

        // revokers
        te::xaml::Window::Closed_revoker m_closedRevoker{};
        te::xaml::Window::Activated_revoker m_activatedRevoker{};
        // AppWindow events use explicit tokens (AppWindow lacks weak-reference support,
        // so auto_revoke revokers cannot be used); revoked in UnhookAppWindowEvents().
        winrt::event_token m_closingToken{};
        winrt::event_token m_changedToken{};
        te::xaml::FrameworkElement::SizeChanged_revoker m_rootSizeRevoker{};
        te::xaml::UIElement::KeyDown_revoker m_keyDownRevoker{};
    };

    // ==== TE_DEFINITIONS_BEGIN ====
// ---- from te_defs_A1.inc ----

    // =======================================================================
    // TimelineEditorWindow — construction / window shell / toolbar
    // =======================================================================

    inline std::shared_ptr<TimelineEditorWindow> TimelineEditorWindow::Create(
        std::string packageDirUtf8, TimelineEditorHost host, EditorLayoutConfig layout)
    {
        layout = SanitizeEditorLayout(layout);
        auto self = std::make_shared<TimelineEditorWindow>(CtorTag{}, std::move(packageDirUtf8), std::move(host), layout);
        self->Construct();
        return self;
    }

    inline TimelineEditorWindow::TimelineEditorWindow(
        CtorTag, std::string packageDirUtf8, TimelineEditorHost host, EditorLayoutConfig layout)
        : m_packageDirUtf8(std::move(packageDirUtf8))
        , m_host(std::move(host))
        , m_layout(layout)
    {
        m_theme = te::ResolveTeTheme(m_host.darkTheme);
        m_projectName = te_detail::FileNameOf(m_packageDirUtf8);
        m_playhead100ns = te::TeSecTo100(m_layout.playheadSec);
        m_shown100ns = -1;
        if (m_playhead100ns < 0) m_playhead100ns = 0;
    }

    inline TimelineEditorWindow::~TimelineEditorWindow()
    {
        m_alive->alive.store(false);
        BeginShutdown(true);
        UnhookAppWindowEvents();
        m_appWindow = nullptr;
        if (m_previewThread.joinable() && m_previewThread.get_id() != std::this_thread::get_id()) m_previewThread.join();
        if (m_bgThread.joinable() && m_bgThread.get_id() != std::this_thread::get_id()) m_bgThread.join();
        if (m_exportThread.joinable() && m_exportThread.get_id() != std::this_thread::get_id()) m_exportThread.join();
        // v0.11 audio workers (BeginShutdown already asked them to stop).
        if (m_audioThread.joinable() && m_audioThread.get_id() != std::this_thread::get_id()) m_audioThread.join();
        if (m_audioAnalysisThread.joinable() && m_audioAnalysisThread.get_id() != std::this_thread::get_id()) m_audioAnalysisThread.join();
        if (m_audioExportThread.joinable() && m_audioExportThread.get_id() != std::this_thread::get_id()) m_audioExportThread.join();
        // v0.15 assistant round thread (BeginShutdown already asked it to stop).
        if (m_aiThread.joinable() && m_aiThread.get_id() != std::this_thread::get_id()) m_aiThread.join();
        // v0.15 bridge worker (BeginShutdown -> ShutdownAssistant -> StopAssistantBridge
        // already stopped its queue; a detached one holds no reference to `this`).
        if (m_aiBridgeThread.joinable() && m_aiBridgeThread.get_id() != std::this_thread::get_id()) m_aiBridgeThread.join();
        if (m_iconBig) { DestroyIcon(m_iconBig); m_iconBig = nullptr; }
        if (m_iconSmall) { DestroyIcon(m_iconSmall); m_iconSmall = nullptr; }
    }

    inline void TimelineEditorWindow::Construct()
    {
        if (m_constructed) return;
        m_constructed = true;
        CreateWindowShell();

        // Timers first: UI builders install handlers that reference them.
        auto weakTimer = weak_from_this();
        auto aliveTimer = m_alive;
        m_playTimer = m_dq.CreateTimer();
        m_playTimer.Interval(std::chrono::milliseconds(33));
        m_playTimer.IsRepeating(true);
        m_playTimer.Tick([weakTimer, aliveTimer](auto&&, auto&&)
        {
            auto self = weakTimer.lock();
            if (!self || !aliveTimer->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->OnPlaybackTick();
        });
        m_saveTimer = m_dq.CreateTimer();
        m_saveTimer.Interval(std::chrono::milliseconds(600));
        m_saveTimer.IsRepeating(false);
        m_saveTimer.Tick([weakTimer, aliveTimer](auto&&, auto&&)
        {
            auto self = weakTimer.lock();
            if (!self || !aliveTimer->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->FlushSave();
        });
        m_layoutTimer = m_dq.CreateTimer();
        m_layoutTimer.Interval(std::chrono::milliseconds(400));
        m_layoutTimer.IsRepeating(false);
        m_layoutTimer.Tick([weakTimer, aliveTimer](auto&&, auto&&)
        {
            auto self = weakTimer.lock();
            if (!self || !aliveTimer->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->PersistLayout();
        });
        m_speedCommitTimer = m_dq.CreateTimer();
        m_speedCommitTimer.Interval(std::chrono::milliseconds(700));
        m_speedCommitTimer.IsRepeating(false);
        m_speedCommitTimer.Tick([weakTimer, aliveTimer](auto&&, auto&&)
        {
            auto self = weakTimer.lock();
            if (!self || !aliveTimer->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->CommitLiveSpeed();
        });
        m_motionCommitTimer = m_dq.CreateTimer();
        m_motionCommitTimer.Interval(std::chrono::milliseconds(700));
        m_motionCommitTimer.IsRepeating(false);
        m_motionCommitTimer.Tick([weakTimer, aliveTimer](auto&&, auto&&)
        {
            auto self = weakTimer.lock();
            if (!self || !aliveTimer->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->CommitMotionLive();
        });
        m_sceneCommitTimer = m_dq.CreateTimer();
        m_sceneCommitTimer.Interval(std::chrono::milliseconds(700));
        m_sceneCommitTimer.IsRepeating(false);
        m_sceneCommitTimer.Tick([weakTimer, aliveTimer](auto&&, auto&&)
        {
            auto self = weakTimer.lock();
            if (!self || !aliveTimer->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->CommitSceneLive();
        });
        // v0.11: debounced whole-timeline loudness / ducking analysis.
        m_audioAnalysisTimer = m_dq.CreateTimer();
        m_audioAnalysisTimer.Interval(std::chrono::milliseconds(900));
        m_audioAnalysisTimer.IsRepeating(false);
        m_audioAnalysisTimer.Tick([weakTimer, aliveTimer](auto&&, auto&&)
        {
            auto self = weakTimer.lock();
            if (!self || !aliveTimer->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->RunAudioAnalysis();
        });
        // v0.11: voice-over live waveform / status refresh.
        m_voTimer = m_dq.CreateTimer();
        m_voTimer.Interval(std::chrono::milliseconds(50));
        m_voTimer.IsRepeating(true);
        m_voTimer.Tick([weakTimer, aliveTimer](auto&&, auto&&)
        {
            auto self = weakTimer.lock();
            if (!self || !aliveTimer->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->OnVoiceoverTick();
        });
        // v0.13: debounced subtitle style commit timer.
        m_subCommitTimer = m_dq.CreateTimer();
        m_subCommitTimer.Interval(std::chrono::milliseconds(700));
        m_subCommitTimer.IsRepeating(false);
        m_subCommitTimer.Tick([weakTimer, aliveTimer](auto&&, auto&&)
        {
            auto self = weakTimer.lock();
            if (!self || !aliveTimer->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->CommitSubtitleLive();
        });
        // v0.14: idle pre-render scheduler (AC power + user idle + not busy).
        m_prerenderTimer = m_dq.CreateTimer();
        m_prerenderTimer.Interval(std::chrono::milliseconds(5000));
        m_prerenderTimer.IsRepeating(true);
        m_prerenderTimer.Tick([weakTimer, aliveTimer](auto&&, auto&&)
        {
            auto self = weakTimer.lock();
            if (!self || !aliveTimer->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->PrerenderTick();
        });

        BuildUi();
        m_window.Content(m_root);
        RegisterTimelineCallbacks();
        HookWindowEvents();

        LoadTimelineFromDisk(true);
        ApplyLayoutToWindow(true);
        ApplyTheme();
        // v0.15: the assistant pane reflects the saved config; the local MCP
        // bridge only starts when the CLI provider is enabled (zero cost otherwise).
        LoadAssistantConfigIntoUi();
        UpdateAssistantPane();
        UpdateAssistantBridge();
        UpdateToolbarState();
        UpdateInspector();
        UpdateMarkerList();
        UpdateStatusBar();
        UpdateTitle();
        UpdateTimeDisplay();
        UpdateMonitorHint();
        UpdateZoomUi();
        UpdateExportPanelUi();
        UpdateExportStrip();
        ShowOverlays();
        StartPreviewWorker();
        StartAudioThread();
        StartAudioAnalysisThread();
        m_window.Activate();
        // The window handle / AppWindow may only be materialised on first activation.
        RefreshWindowHandle();
        ApplyWindowIcons();
        if (!m_appWindowHooked) HookAppWindowEvents();
        if (!m_initialRectApplied) ApplyInitialWindowRect();
        if (!m_appWindow) LogWarn("[timeline-editor] AppWindow unavailable; using window-handle fallback");
        FocusRoot();
        RequestPreviewFrame(m_playhead100ns, true);
        StartPrerenderScheduler();
        LogInfo("[timeline-editor] opened package: " + m_packageDirUtf8);
    }

    inline void TimelineEditorWindow::CreateWindowShell()
    {
        namespace inp = te::inp;
        m_window = te::xaml::Window{};
        m_dq = m_window.DispatcherQueue();
        m_window.ExtendsContentIntoTitleBar(true);
        RefreshWindowHandle();
        // Window.AppWindow() is optional in this app (the main window guards it the same way);
        // fall back to the HWND and re-acquire after the first activation.
        EnsureAppWindow();
        ApplyWindowIcons();
        m_root = te::ctl::UserControl{};
        m_root.IsTabStop(true);
        m_root.Background(m_theme.canvas);
        m_keyDownRevoker = m_root.KeyDown(winrt::auto_revoke,
            [this](te::wf::IInspectable const&, inp::KeyRoutedEventArgs const& e) { OnKeyDown(e); });
    }

    inline void TimelineEditorWindow::RefreshWindowHandle()
    {
        if (!m_window) return;
        try
        {
            if (auto windowNative = m_window.try_as<::IWindowNative>())
            {
                HWND handle = nullptr;
                if (SUCCEEDED(windowNative->get_WindowHandle(&handle)) && handle) m_hwnd = handle;
            }
        }
        catch (...) {}
    }

    inline bool TimelineEditorWindow::EnsureAppWindow()
    {
        if (m_appWindow) return true;
        if (!m_window) return false;
        try
        {
            m_appWindow = m_window.AppWindow();
        }
        catch (...) { m_appWindow = nullptr; }
        return static_cast<bool>(m_appWindow);
    }

    inline void TimelineEditorWindow::ApplyWindowIcons()
    {
        if (!m_hwnd || m_iconsApplied) return;
        m_iconsApplied = true;
        m_iconBig = CreateMortalSCIcon(32, IconVisualState::Idle);
        m_iconSmall = CreateMortalSCIcon(16, IconVisualState::Idle);
        if (m_iconBig) SendMessageW(m_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(m_iconBig));
        if (m_iconSmall) SendMessageW(m_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(m_iconSmall));
    }

    inline void TimelineEditorWindow::BuildUi()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        m_rootGrid = c::Grid{};
        m_rootGrid.Background(m_theme.canvas);
        auto rows = m_rootGrid.RowDefinitions();
        rows.Append(te::TeRow(40.0));                 // 0 title bar
        rows.Append(te::TeRowAuto());                 // 1 toolbar
        rows.Append(te::TeRowStar());                 // 2 main panes
        rows.Append(te::TeRowAuto());                 // 3 timeline splitter
        rows.Append(te::TeRow(te::TeClamp(m_layout.timelineHeight, 160.0, 640.0))); // 4 timeline
        rows.Append(te::TeRowAuto());                 // 5 export strip
        rows.Append(te::TeRow(26.0));                 // 6 status bar
        m_timelineRow = rows.GetAt(4);

        BuildTitleBar();
        c::Grid::SetRow(m_titleBar, 0);
        m_rootGrid.Children().Append(m_titleBar);

        BuildToolbar();
        c::Grid::SetRow(m_toolbar, 1);
        m_rootGrid.Children().Append(m_toolbar);

        m_mainGrid = c::Grid{};
        m_binCol = te::TeColumn(te::TeClamp(m_layout.mediaBinWidth, 200.0, 480.0));
        m_mainGrid.ColumnDefinitions().Append(m_binCol);
        m_mainGrid.ColumnDefinitions().Append(te::TeColumn(6.0));
        m_mainGrid.ColumnDefinitions().Append(te::TeColumnStar());
        m_mainGrid.ColumnDefinitions().Append(te::TeColumn(6.0));
        m_inspectorCol = te::TeColumn(te::TeClamp(m_layout.inspectorWidth, 240.0, 520.0));
        m_mainGrid.ColumnDefinitions().Append(m_inspectorCol);
        m_mainGrid.RowDefinitions().Append(te::TeRowStar());

        BuildMediaBin();
        c::Grid::SetColumn(m_binPane, 0);
        m_mainGrid.Children().Append(m_binPane);
        m_binSplitter = MakeSplitter(false);
        HookSplitter(m_binSplitter, 1, false);
        c::Grid::SetColumn(m_binSplitter, 1);
        m_mainGrid.Children().Append(m_binSplitter);
        BuildMonitor();
        c::Grid::SetColumn(m_monitorStage, 2);
        m_mainGrid.Children().Append(m_monitorStage);
        m_inspectorSplitter = MakeSplitter(false);
        HookSplitter(m_inspectorSplitter, 2, false);
        c::Grid::SetColumn(m_inspectorSplitter, 3);
        m_mainGrid.Children().Append(m_inspectorSplitter);
        BuildInspector();
        c::Grid::SetColumn(m_inspectorPane, 4);
        m_mainGrid.Children().Append(m_inspectorPane);

        c::Grid::SetRow(m_mainGrid, 2);
        m_rootGrid.Children().Append(m_mainGrid);

        m_timelineSplitter = MakeSplitter(true);
        HookSplitter(m_timelineSplitter, 3, true);
        c::Grid::SetRow(m_timelineSplitter, 3);
        m_rootGrid.Children().Append(m_timelineSplitter);

        BuildTimelineArea();
        c::Grid::SetRow(m_timelineArea, 4);
        m_rootGrid.Children().Append(m_timelineArea);

        BuildExportStrip();
        c::Grid::SetRow(m_exportStrip, 5);
        m_rootGrid.Children().Append(m_exportStrip);

        BuildStatusBar();
        c::Grid::SetRow(m_statusBar, 6);
        m_rootGrid.Children().Append(m_statusBar);

        // Overlays sit on top of every row.
        BuildExportPanel();
        c::Grid::SetRowSpan(m_exportPanel, 7);
        m_rootGrid.Children().Append(m_exportPanel);
        BuildShortcutSheet();
        c::Grid::SetRowSpan(m_shortcutSheet, 7);
        m_rootGrid.Children().Append(m_shortcutSheet);
        // v0.15: Ctrl+K quick-command bar (assistant), above everything else.
        BuildAssistantQuickBar();
        c::Grid::SetRowSpan(m_aiQuickBar, 7);
        m_rootGrid.Children().Append(m_aiQuickBar);

        m_root.Content(m_rootGrid);
    }

    inline void TimelineEditorWindow::BuildTitleBar()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        m_titleBar = c::Grid{};
        m_titleBar.Background(m_theme.canvas);
        m_titleBar.ColumnDefinitions().Append(te::TeColumnStar());
        m_titleBar.ColumnDefinitions().Append(te::TeColumn(140.0));   // system caption buttons
        auto left = te::TeStack(c::Orientation::Horizontal, 8);
        left.Margin(x::Thickness{ 12, 0, 0, 0 });
        left.VerticalAlignment(x::VerticalAlignment::Center);
        te::shp::Rectangle mark;
        mark.Width(10);
        mark.Height(10);
        mark.RadiusX(2);
        mark.RadiusY(2);
        mark.Fill(m_theme.accent);
        mark.VerticalAlignment(x::VerticalAlignment::Center);
        left.Children().Append(mark);
        m_titleText = te::TeText(m_theme, L"剪辑台", 12.5);
        m_titleText.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        left.Children().Append(m_titleText);
        c::Grid::SetColumn(left, 0);
        m_titleBar.Children().Append(left);
        m_window.SetTitleBar(m_titleBar);
    }

    inline void TimelineEditorWindow::BuildToolbar()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        m_toolbar = c::Grid{};
        m_toolbar.Background(m_theme.card);
        auto bar = te::TeStack(c::Orientation::Horizontal, 2);
        bar.Margin(x::Thickness{ 8, 5, 8, 5 });
        bar.VerticalAlignment(x::VerticalAlignment::Center);

        auto hook = [this](c::Button const& button, std::function<void()> action)
        {
            button.Click([this, action = std::move(action)](te::wf::IInspectable const&, x::RoutedEventArgs const&)
            {
                action();
                FocusRoot();
            });
        };
        auto separator = [&]() -> c::Border
        {
            c::Border line;
            line.Width(1);
            line.Height(18);
            line.Background(m_theme.border);
            line.Margin(x::Thickness{ 6, 0, 6, 0 });
            line.VerticalAlignment(x::VerticalAlignment::Center);
            return line;
        };

        m_undoBtn = MakeToolButton(L"\uE7A7", TrSource(L"撤销"), TrSource(L"撤销 (Ctrl+Z)"));
        hook(m_undoBtn, [this]() { Undo(); });
        m_redoBtn = MakeToolButton(L"\uE7A6", TrSource(L"重做"), TrSource(L"重做 (Ctrl+Y)"));
        hook(m_redoBtn, [this]() { Redo(); });
        bar.Children().Append(m_undoBtn);
        bar.Children().Append(m_redoBtn);
        bar.Children().Append(separator());

        m_splitBtn = MakeToolButton(L"\uE8C6", TrSource(L"分割"), TrSource(L"在播放头分割 (S)"));
        hook(m_splitBtn, [this]() { SplitAtPlayhead(); });
        m_deleteBtn = MakeToolButton(L"\uE74D", TrSource(L"删除"), TrSource(L"删除所选片段，后续前移 (D / Delete)"));
        hook(m_deleteBtn, [this]() { DeleteSelected(); });
        m_freezeBtn = MakeToolButton(L"\uE769", TrSource(L"冻结帧"), TrSource(L"在播放头插入冻结帧 (F)"));
        hook(m_freezeBtn, [this]() { InsertFreezeAtPlayhead(te::kTeDefaultFreezeSec); });
        m_blackBtn = MakeToolButton(L"\uE790", TrSource(L"黑场"), TrSource(L"在播放头插入黑场 (B)"));
        hook(m_blackBtn, [this]() { InsertBlackAtPlayhead(te::kTeDefaultBlackSec); });
        m_markerBtn = MakeToolButton(L"\uE7A1", TrSource(L"标记"), TrSource(L"在播放头添加 / 移除标记 (M)"));
        hook(m_markerBtn, [this]() { ToggleMarkerAtPlayhead(); });
        bar.Children().Append(m_splitBtn);
        bar.Children().Append(m_deleteBtn);
        bar.Children().Append(m_freezeBtn);
        bar.Children().Append(m_blackBtn);
        bar.Children().Append(m_markerBtn);
        bar.Children().Append(separator());

        // v0.9 camera motion: one-click Auto-Zoom from the recorded clicks, new
        // manual zoom / 3D clips at the playhead, and the motion inspector.
        m_autoZoomBtn = MakeToolButton(L"\uE8A3", TrSource(L"自动缩放"), TrSource(L"按录制的鼠标点击一键生成自动缩放（替换现有自动片段，可撤销）"));
        hook(m_autoZoomBtn, [this]() { GenerateAutoZoom(); });
        bar.Children().Append(m_autoZoomBtn);
        m_addZoomBtn = MakeToolButton(L"\uE710", TrSource(L"新建缩放"), TrSource(L"在播放头新建缩放片段（也可在缩放轨道空白处点击 / 拖拽新建）"));
        hook(m_addZoomBtn, [this]() { AddZoomClipAt(m_playhead100ns, te_motion::kDefaultZoomDurationSec); });
        bar.Children().Append(m_addZoomBtn);
        m_add3dBtn = MakeToolButton(L"\uE710", TrSource(L"新建 3D"), TrSource(L"在播放头新建 3D 运镜片段（也可在 3D 轨道空白处点击 / 拖拽新建）"));
        hook(m_add3dBtn, [this]() { Add3dClipAt(m_playhead100ns, te_motion::kDefault3dDurationSec); });
        bar.Children().Append(m_add3dBtn);
        m_motionSettingsBtn = MakeToolButton(L"\uE713", TrSource(L"运镜"), TrSource(L"运镜属性：缩放 / 3D 片段、全局视差 / 模糊 / 景深、开场"));
        hook(m_motionSettingsBtn, [this]()
        {
            SetInspectorVisible(true);
            if (m_motionUi.section) m_motionUi.section.StartBringIntoView();
        });
        bar.Children().Append(m_motionSettingsBtn);
        {
            auto weak = weak_from_this();
            auto alive = m_alive;
            m_cropToggleBtn = MakeToolToggle(L"\uE7A8", TrSource(L"裁切"), TrSource(L"切换无损裁切叠加层（九宫格与 8 向手柄）"));
            m_cropToggleBtn.Checked([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (!self->m_updatingUi) self->SetCropOverlayActive(true);
                self->FocusRoot();
            });
            m_cropToggleBtn.Unchecked([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (!self->m_updatingUi) self->SetCropOverlayActive(false);
                self->FocusRoot();
            });
            bar.Children().Append(m_cropToggleBtn);
            m_addCamMotionBtn = MakeToolButton(L"\uE714", TrSource(L"摄像头段"), TrSource(L"在播放头新建摄像头姿态 / 全屏口播过渡段"));
            hook(m_addCamMotionBtn, [weak, alive]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                self->AddCameraMotionClipAt(self->m_playhead100ns, te_scene::kDefaultCameraMotionDurationSec, CameraShapePreset::FullScreen, nullptr);
            });
            bar.Children().Append(m_addCamMotionBtn);
            m_sceneSettingsBtn = MakeToolButton(L"\uE790", TrSource(L"场景"), TrSource(L"画布比例、无损裁切、背景卡片、样机外框、摄像头美颜与预设"));
            hook(m_sceneSettingsBtn, [weak, alive]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                self->SetInspectorVisible(true);
                if (self->m_sceneUi.section) self->m_sceneUi.section.StartBringIntoView();
            });
            bar.Children().Append(m_sceneSettingsBtn);
            m_subtitleToolBtn = MakeToolButton(L"\uE8C1", TrSource(L"字幕"), TrSource(L"打开左侧双语字幕校对与声学停顿工作台 (v0.13)"));
            hook(m_subtitleToolBtn, [weak, alive]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                self->SetMediaBinVisible(true);
                self->SwitchLeftPaneTab(1);
                self->SetInspectorVisible(true);
                if (self->m_subUi.section) self->m_subUi.section.StartBringIntoView();
            });
            bar.Children().Append(m_subtitleToolBtn);
            // v0.15: the editing assistant tab (same left pane, third tab).
            m_aiToolBtn = MakeToolButton(L"\uE995", TrSource(L"助手"), TrSource(L"智能助手：Ctrl+K 快捷指令、本轮步骤记录与撤销本轮 (v0.15)"));
            hook(m_aiToolBtn, [weak, alive]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                self->SetMediaBinVisible(true);
                self->SwitchLeftPaneTab(2);
            });
            bar.Children().Append(m_aiToolBtn);
        }
        // v0.11 audio mix: inspector section + voice-over recording toggle.
        m_audioSettingsBtn = MakeToolButton(L"\uE76F", TrSource(L"音频"), TrSource(L"音频混音：系统声 / 麦克风、闪避、响度、限幅、合成音效、音频轨道与 .m4a 导出"));
        hook(m_audioSettingsBtn, [this]()
        {
            SetInspectorVisible(true);
            if (m_audioUi.section) m_audioUi.section.StartBringIntoView();
        });
        bar.Children().Append(m_audioSettingsBtn);
        {
            auto weak = weak_from_this();
            auto alive = m_alive;
            m_voiceoverBtn = MakeToolButton(L"\uE767", TrSource(L"旁白"), TrSource(L"在播放头录制旁白（原片静音播放；空格落轨，Esc 放弃）"));
            m_voiceoverBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (self->IsVoiceoverRecording()) self->FinishVoiceover(true);
                else self->StartVoiceoverRecording();
                self->FocusRoot();
            });
            bar.Children().Append(m_voiceoverBtn);
        }
        bar.Children().Append(separator());

        m_fitBtn = MakeToolButton(L"\uE9A6", TrSource(L"适应"), TrSource(L"适应整个时间线 (Ctrl+0)"));
        hook(m_fitBtn, [this]() { ZoomToFit(); });
        bar.Children().Append(m_fitBtn);

        m_snapBtn = MakeToolToggle(L"\uE718", TrSource(L"吸附"), TrSource(L"吸附到片段边界 / 标记 / 播放头"));
        m_snapBtn.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetSnapEnabled(true); FocusRoot(); });
        m_snapBtn.Unchecked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetSnapEnabled(false); FocusRoot(); });
        bar.Children().Append(m_snapBtn);
        m_lowResBtn = MakeToolToggle(L"\uE9D2", TrSource(L"流畅"), TrSource(L"低分辨率流畅预览（关闭为原画预览）"));
        m_lowResBtn.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetLowResPreview(true); FocusRoot(); });
        m_lowResBtn.Unchecked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetLowResPreview(false); FocusRoot(); });
        bar.Children().Append(m_lowResBtn);
        // v0.14: idle pre-render cache (scheduler + reuse on export) on / off.
        m_prerenderBtn = MakeToolToggle(L"\uE8C8", TrSource(L"缓存"), TrSource(L"空闲预渲染缓存：编辑空闲时后台预渲染长片段，导出时复用（关闭则始终实时渲染）"));
        m_prerenderBtn.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetPrerenderCacheEnabled(true); FocusRoot(); });
        m_prerenderBtn.Unchecked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetPrerenderCacheEnabled(false); FocusRoot(); });
        bar.Children().Append(m_prerenderBtn);
        m_binToggleBtn = MakeToolToggle(L"\uE8B7", TrSource(L"媒体区"), TrSource(L"显示 / 隐藏左侧媒体区"));
        m_binToggleBtn.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetMediaBinVisible(true); FocusRoot(); });
        m_binToggleBtn.Unchecked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetMediaBinVisible(false); FocusRoot(); });
        bar.Children().Append(m_binToggleBtn);
        m_inspectorToggleBtn = MakeToolToggle(L"\uE70F", TrSource(L"属性"), TrSource(L"显示 / 隐藏右侧属性区"));
        m_inspectorToggleBtn.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetInspectorVisible(true); FocusRoot(); });
        m_inspectorToggleBtn.Unchecked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetInspectorVisible(false); FocusRoot(); });
        bar.Children().Append(m_inspectorToggleBtn);
        bar.Children().Append(separator());

        m_helpBtn = MakeToolButton(L"\uE897", TrSource(L"快捷键"), TrSource(L"快捷键一览 (Ctrl+/)"));
        hook(m_helpBtn, [this]() { SetShortcutSheetVisible(!m_shortcutSheetVisible); });
        m_exportBtn = MakeToolButton(L"\uE72E", TrSource(L"导出"), TrSource(L"导出 (Ctrl+E)"));
        if (m_theme.primaryStyle) m_exportBtn.Style(m_theme.primaryStyle);
        hook(m_exportBtn, [this]() { SetExportPanelVisible(true, false); });
        bar.Children().Append(m_helpBtn);
        bar.Children().Append(m_exportBtn);

        m_toolbar.Children().Append(bar);
    }

    inline te::ctl::Button TimelineEditorWindow::MakeToolButton(
        const wchar_t* glyph, const std::wstring& text, const std::wstring& tooltip, te::ctl::Button* out)
    {
        te::ctl::Button b = te::TeGlyphButton(m_theme, glyph, text, m_theme.ghostStyle);
        b.Padding(te::xaml::Thickness{ 8, 4, 8, 4 });
        te::ctl::ToolTipService::SetToolTip(b, winrt::box_value(winrt::hstring(tooltip)));
        if (out) *out = b;
        return b;
    }

    inline te::prim::ToggleButton TimelineEditorWindow::MakeToolToggle(
        const wchar_t* glyph, const std::wstring& text, const std::wstring& tooltip, te::prim::ToggleButton* out)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        te::prim::ToggleButton b;
        b.Padding(x::Thickness{ 8, 4, 8, 4 });
        b.FontSize(12.0);
        b.FontFamily(m_theme.appFont);
        b.VerticalAlignment(x::VerticalAlignment::Center);
        c::StackPanel sp = te::TeStack(c::Orientation::Horizontal, 6);
        sp.Children().Append(te::TeIcon(m_theme, glyph, 12.0, m_theme.textPrimary));
        sp.Children().Append(te::TeText(m_theme, text, 12.0));
        b.Content(sp);
        c::ToolTipService::SetToolTip(b, winrt::box_value(winrt::hstring(tooltip)));
        if (out) *out = b;
        return b;
    }
// ---- from te_defs_A2.inc ----

    inline te::ctl::TextBlock TimelineEditorWindow::MakeSectionTitle(const std::wstring& text)
    {
        auto tb = te::TeText(m_theme, text, 11.0, true);
        tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        tb.Margin(te::xaml::Thickness{ 0, 6, 0, 0 });
        return tb;
    }

    inline te::ctl::Border TimelineEditorWindow::MakeSplitter(bool horizontal)
    {
        namespace x = te::xaml;
        te::ctl::Border b;
        b.Background(m_theme.splitter);
        b.IsTabStop(false);
        if (horizontal)
        {
            b.Height(6);
            b.HorizontalAlignment(x::HorizontalAlignment::Stretch);
            b.VerticalAlignment(x::VerticalAlignment::Stretch);
        }
        else
        {
            b.Width(6);
            b.HorizontalAlignment(x::HorizontalAlignment::Stretch);
            b.VerticalAlignment(x::VerticalAlignment::Stretch);
        }
        return b;
    }

    inline void TimelineEditorWindow::HookSplitter(const te::ctl::Border& splitter, int id, bool horizontal)
    {
        namespace x = te::xaml;
        namespace inp = te::inp;
        auto weak = weak_from_this();
        auto alive = m_alive;
        // Pointer positions are taken relative to the root so a splitter that
        // moves with the layout does not feed its own displacement back in.
        splitter.PointerEntered([weak, alive, splitter](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            splitter.Background(self->m_theme.splitterHover);
        });
        splitter.PointerExited([weak, alive, splitter, id](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (self->m_splitterDrag != id) splitter.Background(self->m_theme.splitter);
        });
        splitter.PointerPressed([weak, alive, splitter, id, horizontal](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            auto pt = e.GetCurrentPoint(self->m_root);
            if (!pt.Properties().IsLeftButtonPressed()) return;
            self->m_splitterDrag = id;
            self->m_splitterStartPos = horizontal ? pt.Position().Y : pt.Position().X;
            switch (id)
            {
            case 1: self->m_splitterStartValue = self->m_binCol.Width().Value; break;
            case 2: self->m_splitterStartValue = self->m_inspectorCol.Width().Value; break;
            default: self->m_splitterStartValue = self->m_timelineRow.Height().Value; break;
            }
            self->m_splitterElement = splitter;
            splitter.CapturePointer(e.Pointer());
            splitter.Background(self->m_theme.splitterHover);
            e.Handled(true);
        });
        splitter.PointerMoved([weak, alive, splitter, id, horizontal](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (self->m_splitterDrag != id) return;
            auto pt = e.GetCurrentPoint(self->m_root);
            const double pos = horizontal ? pt.Position().Y : pt.Position().X;
            const double delta = (pos - self->m_splitterStartPos) * (id == 2 ? -1.0 : 1.0);
            self->OnSplitterMoved(id, self->m_splitterStartValue + delta);
            e.Handled(true);
        });
        auto finish = [weak, alive, splitter, id](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (self->m_splitterDrag != id) return;
            self->m_splitterDrag = 0;
            self->m_splitterElement = nullptr;
            try { splitter.ReleasePointerCapture(e.Pointer()); } catch (...) {}
            splitter.Background(self->m_theme.splitter);
            self->PersistLayout();
            e.Handled(true);
        };
        splitter.PointerReleased(finish);
        splitter.PointerCaptureLost([weak, alive, splitter, id](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (self->m_splitterDrag != id) return;
            self->m_splitterDrag = 0;
            self->m_splitterElement = nullptr;
            splitter.Background(self->m_theme.splitter);
            self->PersistLayout();
        });
        splitter.PointerCanceled(finish);
    }

    inline void TimelineEditorWindow::BuildMediaBin()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        m_binPane = te::TeCard(m_theme, 0.0, x::Thickness{ 0, 0, 0, 0 });
        m_binPane.CornerRadius(x::CornerRadius{ 0, 0, 0, 0 });
        m_binPane.BorderThickness(x::Thickness{ 0, 0, 1, 0 });
        auto layout = c::Grid{};
        layout.RowDefinitions().Append(te::TeRowAuto());
        layout.RowDefinitions().Append(te::TeRowStar());

        m_binHeader = c::Grid{};
        m_binHeader.ColumnDefinitions().Append(te::TeColumnStar());
        m_binHeader.ColumnDefinitions().Append(te::TeColumnAuto());
        auto heading = te::TeStack(c::Orientation::Vertical, 2);
        heading.Margin(x::Thickness{ 12, 10, 6, 6 });
        auto title = te::TeText(m_theme, L"媒体区", 13.0);
        title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        m_binSummary = te::TeText(m_theme, L"", 11.0, true);
        heading.Children().Append(title);
        heading.Children().Append(m_binSummary);
        c::Grid::SetColumn(heading, 0);
        m_binHeader.Children().Append(heading);

        auto importRow = te::TeStack(c::Orientation::Horizontal, 4);
        importRow.Margin(x::Thickness{ 4, 10, 10, 6 });
        importRow.VerticalAlignment(x::VerticalAlignment::Top);
        m_importCopyBtn = te::TeButton(m_theme, L"复制导入", m_theme.secondaryStyle, 11.5);
        m_importRefBtn = te::TeButton(m_theme, L"引用导入", m_theme.ghostStyle, 11.5);
        c::ToolTipService::SetToolTip(m_importCopyBtn, winrt::box_value(winrt::hstring(TrSource(L"复制 MP4 / 其他项目到本项目的 media 目录后插入时间线"))));
        c::ToolTipService::SetToolTip(m_importRefBtn, winrt::box_value(winrt::hstring(TrSource(L"原地引用外部媒体（不复制文件）并插入时间线"))));
        importRow.Children().Append(m_importCopyBtn);
        importRow.Children().Append(m_importRefBtn);
        c::Grid::SetColumn(importRow, 1);
        m_binHeader.Children().Append(importRow);
        layout.Children().Append(m_binHeader);

        m_binList = te::TeStack(c::Orientation::Vertical, 8);
        m_binList.Margin(x::Thickness{ 10, 4, 10, 10 });
        m_binEmpty = te::TeText(m_theme, L"时间线还没有媒体源。\n使用上方「复制导入 / 引用导入」添加 MP4 或其他项目文件。", 11.5, true);
        m_binEmpty.TextWrapping(x::TextWrapping::Wrap);
        m_binEmpty.Margin(x::Thickness{ 14, 14, 14, 0 });
        m_binEmpty.VerticalAlignment(x::VerticalAlignment::Top);
        m_binEmpty.Visibility(x::Visibility::Collapsed);
        auto listHost = c::Grid{};
        listHost.Children().Append(m_binList);
        listHost.Children().Append(m_binEmpty);
        c::ScrollViewer scroll;
        scroll.Content(listHost);
        scroll.VerticalScrollBarVisibility(c::ScrollBarVisibility::Auto);
        scroll.HorizontalScrollBarVisibility(c::ScrollBarVisibility::Disabled);
        scroll.VerticalScrollMode(c::ScrollMode::Enabled);
        scroll.HorizontalScrollMode(c::ScrollMode::Disabled);
        c::Grid::SetRow(scroll, 1);
        layout.Children().Append(scroll);
        BuildSubtitleWorkbench(layout, scroll);
        m_binPane.Child(layout);

        m_importCopyBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            StartImportDialog(ImportMediaMode::Copy);
            FocusRoot();
        });
        m_importRefBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            StartImportDialog(ImportMediaMode::Reference);
            FocusRoot();
        });
    }

    inline void TimelineEditorWindow::BuildMonitor()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace m = te::med;
        m_monitorStage = c::Border{};
        m_monitorStage.Background(m_theme.stage);
        m_monitorStage.Padding(x::Thickness{ 8, 8, 8, 8 });
        m_monitorGrid = c::Grid{};
        m_monitorGrid.RowDefinitions().Append(te::TeRowStar());
        m_monitorGrid.RowDefinitions().Append(te::TeRowAuto());

        // v0.9: the image sits in a frame that carries the focus-board overlay
        // canvas; the frame is sized to the fitted picture (UpdateMonitorOverlaySize).
        m_monitorFrame = c::Grid{};
        m_monitorFrame.HorizontalAlignment(x::HorizontalAlignment::Center);
        m_monitorFrame.VerticalAlignment(x::VerticalAlignment::Center);
        m_monitorImage = c::Image{};
        m_monitorImage.Stretch(m::Stretch::Uniform);
        m_monitorImage.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        m_monitorImage.VerticalAlignment(x::VerticalAlignment::Stretch);
        m_monitorImage.Visibility(x::Visibility::Collapsed);
        m_monitorFrame.Children().Append(m_monitorImage);
        BuildFocusOverlay(m_monitorOverlay);
        m_monitorOverlay.canvas.IsHitTestVisible(false);
        m_monitorOverlay.canvas.Visibility(x::Visibility::Collapsed);
        m_monitorFrame.Children().Append(m_monitorOverlay.canvas);
        BuildSceneOverlays();
        m_monitorFrame.Children().Append(m_cropOverlay.canvas);
        m_monitorFrame.Children().Append(m_cameraOverlay.canvas);
        // v0.12 visual clip overlay sits on top of the v0.10 overlays (it only
        // takes the pointer while a visual clip is selected).
        BuildVisualOverlays();
        m_monitorFrame.Children().Append(m_visualOverlay.canvas);
        // v0.14 HTML motion element overlay sits above the visual clip overlay
        // (only takes the pointer while an HTML motion clip is selected).
        BuildHtmlOverlays();
        m_monitorFrame.Children().Append(m_htmlOverlay.canvas);
        m_monitorGrid.Children().Append(m_monitorFrame);

        // Focus-board drag on the monitor overlay (the frozen board is the
        // overlay canvas itself, which fills the fitted picture frame).
        auto weakMon = weak_from_this();
        auto aliveMon = m_alive;
        m_monitorOverlay.canvas.PointerPressed([weakMon, aliveMon](te::wf::IInspectable const&, te::inp::PointerRoutedEventArgs const& e)
        {
            auto self = weakMon.lock();
            if (!self || !aliveMon->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->FocusDragStart(self->m_monitorOverlay.canvas, te::wf::Rect{ 0.0f, 0.0f,
                static_cast<float>(self->m_monitorOverlay.canvas.ActualWidth()), static_cast<float>(self->m_monitorOverlay.canvas.ActualHeight()) }, e);
        });
        m_monitorOverlay.canvas.PointerMoved([weakMon, aliveMon](te::wf::IInspectable const&, te::inp::PointerRoutedEventArgs const& e)
        {
            auto self = weakMon.lock();
            if (!self || !aliveMon->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (!self->m_focusDragging) return;
            self->FocusDragMove(self->m_monitorOverlay.canvas, e, te::wf::Rect{ 0.0f, 0.0f,
                static_cast<float>(self->m_monitorOverlay.canvas.ActualWidth()), static_cast<float>(self->m_monitorOverlay.canvas.ActualHeight()) });
            e.Handled(true);
        });
        auto endFocus = [weakMon, aliveMon](te::wf::IInspectable const&, te::inp::PointerRoutedEventArgs const& e)
        {
            auto self = weakMon.lock();
            if (!self || !aliveMon->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (!self->m_focusDragging) return;
            try { self->m_monitorOverlay.canvas.ReleasePointerCapture(e.Pointer()); } catch (...) {}
            self->FocusDragEnd();
            e.Handled(true);
        };
        m_monitorOverlay.canvas.PointerReleased(endFocus);
        m_monitorOverlay.canvas.PointerCanceled(endFocus);
        m_monitorOverlay.canvas.PointerCaptureLost([weakMon, aliveMon](te::wf::IInspectable const&, te::wf::IInspectable const&)
        {
            auto self = weakMon.lock();
            if (!self || !aliveMon->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (self->m_focusDragging) self->FocusDragEnd();
        });

        m_monitorEmpty = te::TeText(m_theme, L"正在打开预览…", 13.0, true);
        m_monitorEmpty.HorizontalAlignment(x::HorizontalAlignment::Center);
        m_monitorEmpty.VerticalAlignment(x::VerticalAlignment::Center);
        m_monitorEmpty.IsHitTestVisible(false);
        m_monitorGrid.Children().Append(m_monitorEmpty);

        m_monitorGrid.SizeChanged([weakMon, aliveMon](te::wf::IInspectable const&, x::SizeChangedEventArgs const&)
        {
            auto self = weakMon.lock();
            if (!self || !aliveMon->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->ComputePreviewSize();
            self->UpdateMonitorOverlaySize();
        });

        m_transportBar = te::TeCard(m_theme, 8.0, x::Thickness{ 10, 4, 10, 4 });
        m_transportBar.HorizontalAlignment(x::HorizontalAlignment::Center);
        m_transportBar.Margin(x::Thickness{ 0, 6, 0, 0 });
        auto transport = te::TeStack(c::Orientation::Horizontal, 2);
        m_toStartBtn = te::TeIconButton(L"\uEB9E", L"回到开头 (Home)", m_theme, 32.0);
        m_stepBackBtn = te::TeIconButton(L"\uE892", L"上一帧 (←)", m_theme, 32.0);
        m_playBtn = te::TeIconButton(L"\uE768", L"播放 / 暂停 (Space)", m_theme, 36.0);
        if (m_theme.secondaryStyle) m_playBtn.Style(m_theme.secondaryStyle);
        m_stepFwdBtn = te::TeIconButton(L"\uE893", L"下一帧 (→)", m_theme, 32.0);
        m_toEndBtn = te::TeIconButton(L"\uEB9D", L"跳到结尾 (End)", m_theme, 32.0);
        m_timecodeText = te::TeText(m_theme, L"00:00.000", 13.0, false, true);
        m_timecodeText.Margin(x::Thickness{ 10, 0, 2, 0 });
        m_durationText = te::TeText(m_theme, L"/ 00:00.000", 12.0, true, true);
        m_monitorBadge = te::TeText(m_theme, L"", 10.5, true, true);
        m_monitorBadge.Margin(x::Thickness{ 10, 0, 2, 0 });
        {
            auto weak = weak_from_this();
            auto alive = m_alive;
            m_monitorCropToggleBtn = MakeToolToggle(L"\uE7A8", TrSource(L"裁切"), TrSource(L"交互式无损裁切"));
            m_monitorCropToggleBtn.Margin(x::Thickness{ 6, 0, 0, 0 });
            m_monitorCropToggleBtn.Checked([weak, alive](auto&&, auto&&)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (!self->m_updatingUi) self->SetCropOverlayActive(true);
                self->FocusRoot();
            });
            m_monitorCropToggleBtn.Unchecked([weak, alive](auto&&, auto&&)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (!self->m_updatingUi) self->SetCropOverlayActive(false);
                self->FocusRoot();
            });
            m_monitorCamToggleBtn = MakeToolToggle(L"\uE714", TrSource(L"摄像头框"), TrSource(L"画布拖动与缩放摄像头"));
            m_monitorCamToggleBtn.Margin(x::Thickness{ 4, 0, 0, 0 });
            m_monitorCamToggleBtn.Checked([weak, alive](auto&&, auto&&)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (!self->m_updatingUi) self->SetCameraOverlayActive(true);
                self->FocusRoot();
            });
            m_monitorCamToggleBtn.Unchecked([weak, alive](auto&&, auto&&)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (!self->m_updatingUi) self->SetCameraOverlayActive(false);
                self->FocusRoot();
            });
        }
        transport.Children().Append(m_toStartBtn);
        transport.Children().Append(m_stepBackBtn);
        transport.Children().Append(m_playBtn);
        transport.Children().Append(m_stepFwdBtn);
        transport.Children().Append(m_toEndBtn);
        transport.Children().Append(m_timecodeText);
        transport.Children().Append(m_durationText);
        transport.Children().Append(m_monitorBadge);
        transport.Children().Append(m_monitorCropToggleBtn);
        transport.Children().Append(m_monitorCamToggleBtn);
        m_transportBar.Child(transport);
        c::Grid::SetRow(m_transportBar, 1);
        m_monitorGrid.Children().Append(m_transportBar);
        m_monitorStage.Child(m_monitorGrid);

        m_toStartBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetPlayhead100ns(0); m_timelineCtl.ScrollToPlayhead(); FocusRoot(); });
        m_stepBackBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { StepPlayhead(-FrameStep100ns()); FocusRoot(); });
        m_playBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetPlaying(!m_playing); FocusRoot(); });
        m_stepFwdBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { StepPlayhead(FrameStep100ns()); FocusRoot(); });
        m_toEndBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetPlayhead100ns(Duration100ns()); m_timelineCtl.ScrollToPlayhead(); FocusRoot(); });
    }

    inline void TimelineEditorWindow::BuildInspector()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace inp = te::inp;
        m_inspectorPane = c::Border{};
        m_inspectorPane.Background(m_theme.card);
        m_inspectorPane.BorderBrush(m_theme.border);
        m_inspectorPane.BorderThickness(x::Thickness{ 1, 0, 0, 0 });
        auto body = te::TeStack(c::Orientation::Vertical, 10);
        body.Margin(x::Thickness{ 12, 10, 12, 12 });

        body.Children().Append(MakeSectionTitle(TrSource(L"片段")));
        m_clipInfoText = te::TeText(m_theme, L"未选择片段", 11.0, true);
        m_clipInfoText.TextWrapping(x::TextWrapping::Wrap);
        body.Children().Append(m_clipInfoText);

        auto labelRow = c::Grid{};
        labelRow.ColumnDefinitions().Append(te::TeColumn(44.0));
        labelRow.ColumnDefinitions().Append(te::TeColumnStar());
        auto labelCaption = te::TeText(m_theme, L"标签", 11.5, true);
        m_labelBox = c::TextBox{};
        m_labelBox.FontSize(12.5);
        m_labelBox.PlaceholderText(winrt::hstring(TrSource(L"片段标签（可选）")));
        m_labelBox.MaxLength(120);
        m_labelBox.IsEnabled(false);
        c::Grid::SetColumn(labelCaption, 0);
        labelRow.Children().Append(labelCaption);
        c::Grid::SetColumn(m_labelBox, 1);
        labelRow.Children().Append(m_labelBox);
        body.Children().Append(labelRow);

        auto speedRow = c::Grid{};
        speedRow.ColumnDefinitions().Append(te::TeColumn(44.0));
        speedRow.ColumnDefinitions().Append(te::TeColumnStar());
        speedRow.ColumnDefinitions().Append(te::TeColumnAuto());
        auto speedCaption = te::TeText(m_theme, L"速度", 11.5, true);
        m_speedSlider = c::Slider{};
        m_speedSlider.Minimum(0.0);
        m_speedSlider.Maximum(1.0);
        m_speedSlider.StepFrequency(0.001);
        m_speedSlider.IsEnabled(false);
        m_speedSlider.VerticalAlignment(x::VerticalAlignment::Center);
        m_speedValueText = te::TeText(m_theme, L"1.00\u00D7", 12.0, false, true);
        m_speedValueText.MinWidth(56);
        m_speedValueText.Margin(x::Thickness{ 8, 0, 0, 0 });
        c::Grid::SetColumn(speedCaption, 0);
        speedRow.Children().Append(speedCaption);
        c::Grid::SetColumn(m_speedSlider, 1);
        speedRow.Children().Append(m_speedSlider);
        c::Grid::SetColumn(m_speedValueText, 2);
        speedRow.Children().Append(m_speedValueText);
        body.Children().Append(speedRow);

        m_mergeAllBtn = te::TeButton(m_theme, L"合并全部相邻同源片段", m_theme.secondaryStyle, 11.5);
        m_mergeAllBtn.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        m_mergeAllBtn.Margin(x::Thickness{ 0, 2, 0, 0 });
        body.Children().Append(m_mergeAllBtn);

        // v0.9 camera motion: selected zoom / 3D clip, focus board, track settings, opening.
        BuildMotionInspector(body);

        // v0.10 visual scene: canvas ratio, lossless crop, background & card, mockup, camera post/beauty/motion, presets.
        BuildSceneInspector(body);
        // v0.12 visual layers: privacy blur / spotlight, B-Roll overlays, stickers.
        BuildVisualInspector(body);
        // v0.14 HTML motion: offline templates, overlays + chapter transitions, element editing.
        BuildHtmlInspector(body);

        // v0.11 audio mix: buses, ducking, loudness / limiter, sound synth, audio clip, track actions, voice-over.
        BuildAudioInspector(body);

        // v0.13 bilingual subtitle style inspector & cue actions.
        BuildSubtitleInspector(body);

        body.Children().Append(MakeSectionTitle(TrSource(L"标记")));
        m_markerEmpty = te::TeText(m_theme, L"没有标记。双击标尺或在播放头按 M 添加。", 11.0, true);
        m_markerEmpty.TextWrapping(x::TextWrapping::Wrap);
        body.Children().Append(m_markerEmpty);
        m_markerList = te::TeStack(c::Orientation::Vertical, 4);
        body.Children().Append(m_markerList);

        body.Children().Append(MakeSectionTitle(TrSource(L"项目")));
        m_projectInfoText = te::TeText(m_theme, L"", 11.0, true);
        m_projectInfoText.TextWrapping(x::TextWrapping::Wrap);
        body.Children().Append(m_projectInfoText);

        auto buttonRow = te::TeStack(c::Orientation::Horizontal, 6);
        buttonRow.Margin(x::Thickness{ 0, 4, 0, 0 });
        m_resetLayoutBtn = te::TeButton(m_theme, L"恢复默认布局", m_theme.ghostStyle, 11.5);
        m_saveBtn = te::TeButton(m_theme, L"保存 (Ctrl+S)", m_theme.secondaryStyle, 11.5);
        buttonRow.Children().Append(m_resetLayoutBtn);
        buttonRow.Children().Append(m_saveBtn);
        body.Children().Append(buttonRow);

        c::ScrollViewer scroll;
        scroll.Content(body);
        scroll.VerticalScrollBarVisibility(c::ScrollBarVisibility::Auto);
        scroll.HorizontalScrollBarVisibility(c::ScrollBarVisibility::Disabled);
        scroll.VerticalScrollMode(c::ScrollMode::Enabled);
        scroll.HorizontalScrollMode(c::ScrollMode::Disabled);
        m_inspectorPane.Child(scroll);

        auto applyLabel = [this]()
        {
            if (m_updatingUi || !m_timeline) return;
            const EditClip* clip = ClipForEdit();
            if (!clip) return;
            const std::string label = mortalsc::WideToUtf8(m_labelBox.Text().c_str());
            if (label == clip->label) return;
            auto result = mortalsc::SetClipLabel(*m_timeline, clip->id, label);
            if (!result.Ok())
            {
                SetStatus(TrS("设置标签失败：") + result.error.message);
                return;
            }
            ApplyTimeline(std::make_shared<EditTimeline>(std::move(result.value)), true, TrS("已更新片段标签"));
        };
        m_labelBox.LostFocus([applyLabel](te::wf::IInspectable const&, x::RoutedEventArgs const&) { applyLabel(); });
        m_labelBox.KeyDown([this, applyLabel](te::wf::IInspectable const&, inp::KeyRoutedEventArgs const& e)
        {
            if (e.Key() == te::ws::VirtualKey::Enter && !te_detail::IsKeyDown(VK_SHIFT))
            {
                applyLabel();
                FocusRoot();
                e.Handled(true);
            }
        });
        m_speedSlider.ValueChanged([this](te::wf::IInspectable const&, te::prim::RangeBaseValueChangedEventArgs const& e)
        {
            if (m_updatingUi || !m_timeline) return;
            if (!m_speedLive)
            {
                m_speedLive = true;
                m_speedLiveBase = m_timeline;
            }
            const double speed = te_detail::SpeedFromSliderClamped(e.NewValue());
            m_speedValueText.Text(winrt::hstring(te_detail::SpeedText(speed)));
            std::shared_ptr<const EditTimeline> next;
            if (ApplyToEachSelected([speed](const EditTimeline& tl, const std::string& id) { return mortalsc::SetClipSpeed(tl, id, speed); },
                next, TrS("设置速度失败：")) && next && next != m_timeline)
            {
                m_timeline = next;
                m_dirty = true;
                AfterTimelineChanged(false);
            }
            m_speedCommitTimer.Stop();
            m_speedCommitTimer.Start();
        });
        m_mergeAllBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { MergeAllAdjacent(); FocusRoot(); });
        m_resetLayoutBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { ResetLayout(); FocusRoot(); });
        m_saveBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SaveNow(); FocusRoot(); });
    }

    inline void TimelineEditorWindow::BuildTimelineArea()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        m_timelineArea = c::Grid{};
        m_timelineArea.Background(m_theme.canvas);
        m_timelineArea.RowDefinitions().Append(te::TeRowAuto());
        m_timelineArea.RowDefinitions().Append(te::TeRowStar());

        auto header = c::Grid{};
        header.Background(m_theme.card);
        header.ColumnDefinitions().Append(te::TeColumnStar());
        header.ColumnDefinitions().Append(te::TeColumnAuto());
        auto left = te::TeStack(c::Orientation::Horizontal, 8);
        left.Margin(x::Thickness{ 12, 4, 8, 4 });
        left.VerticalAlignment(x::VerticalAlignment::Center);
        auto title = te::TeText(m_theme, L"时间线", 12.5);
        title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        m_timelineInfo = te::TeText(m_theme, L"", 11.0, true, true);
        left.Children().Append(title);
        left.Children().Append(m_timelineInfo);
        c::Grid::SetColumn(left, 0);
        header.Children().Append(left);

        auto right = te::TeStack(c::Orientation::Horizontal, 4);
        right.Margin(x::Thickness{ 8, 3, 12, 3 });
        right.VerticalAlignment(x::VerticalAlignment::Center);
        m_zoomOutBtn = te::TeIconButton(L"\uE71F", L"缩小 (-)", m_theme, 28.0);
        m_zoomSlider = c::Slider{};
        m_zoomSlider.Minimum(0.0);
        m_zoomSlider.Maximum(1.0);
        m_zoomSlider.StepFrequency(0.002);
        m_zoomSlider.Width(150);
        m_zoomSlider.VerticalAlignment(x::VerticalAlignment::Center);
        c::ToolTipService::SetToolTip(m_zoomSlider, winrt::box_value(winrt::hstring(TrSource(L"时间线缩放：滚轮缩放，Shift+滚轮 / 中键拖动平移"))));
        m_zoomInBtn = te::TeIconButton(L"\uE8A3", L"放大 (+)", m_theme, 28.0);
        m_zoomFitBtn = te::TeIconButton(L"\uE9A6", L"适应整条时间线 (Ctrl+0)", m_theme, 28.0);
        m_snapToggleBtn = MakeToolToggle(L"\uE718", TrSource(L"吸附"), TrSource(L"吸附到片段边界 / 标记 / 播放头"));
        right.Children().Append(m_zoomOutBtn);
        right.Children().Append(m_zoomSlider);
        right.Children().Append(m_zoomInBtn);
        right.Children().Append(m_zoomFitBtn);
        right.Children().Append(m_snapToggleBtn);
        c::Grid::SetColumn(right, 1);
        header.Children().Append(right);
        m_timelineArea.Children().Append(header);

        m_timelineCtl.Build(m_theme);
        m_timelineCtl.SetSourceVisuals(&m_visuals);
        auto host = c::Grid{};
        m_timelineHost = host;
        {
            auto weak = weak_from_this();
            auto alive = m_alive;
            host.SizeChanged([weak, alive](te::wf::IInspectable const&, x::SizeChangedEventArgs const& e)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                // The control's total height = track + the three motion lanes
                // + the two v0.11 audio rows + the dynamic v0.12 visual rows.
                self->m_timelineCtl.SetTrackHeight(static_cast<double>(e.NewSize().Height) - 14.0 - te::kTeTrackTop - te::kTeMotionLanesBlock - te::kTeAudioLanesBlock - self->m_timelineCtl.VisualLanesBlock());
            });
        }
        auto controlRoot = m_timelineCtl.Root();
        controlRoot.VerticalAlignment(x::VerticalAlignment::Top);
        host.Children().Append(controlRoot);
        c::Grid::SetRow(host, 1);
        m_timelineArea.Children().Append(host);

        m_zoomOutBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { m_timelineCtl.ZoomBy(1.0 / 1.5); FocusRoot(); });
        m_zoomInBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { m_timelineCtl.ZoomBy(1.5); FocusRoot(); });
        m_zoomFitBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { ZoomToFit(); FocusRoot(); });
        m_zoomSlider.ValueChanged([this](te::wf::IInspectable const&, te::prim::RangeBaseValueChangedEventArgs const& e)
        {
            if (m_updatingZoomSlider) return;
            const double v = te::TeClamp(e.NewValue(), 0.0, 1.0);
            m_timelineCtl.SetZoom(te::kTeMinZoom * std::pow(te::kTeMaxZoom / te::kTeMinZoom, v));
        });
        m_snapToggleBtn.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetSnapEnabled(true); FocusRoot(); });
        m_snapToggleBtn.Unchecked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetSnapEnabled(false); FocusRoot(); });
    }

    inline void TimelineEditorWindow::BuildExportStrip()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        m_exportStrip = c::Grid{};
        m_exportStrip.Background(m_theme.cardAlt);
        m_exportStrip.RowDefinitions().Append(te::TeRow(1.0));
        m_exportStrip.RowDefinitions().Append(te::TeRowAuto());
        m_exportStrip.ColumnDefinitions().Append(te::TeColumnStar());
        m_exportStrip.ColumnDefinitions().Append(te::TeColumnAuto());
        te::shp::Rectangle topLine;
        topLine.Height(1);
        topLine.Fill(m_theme.border);
        topLine.VerticalAlignment(x::VerticalAlignment::Top);
        c::Grid::SetColumnSpan(topLine, 2);
        m_exportStrip.Children().Append(topLine);

        auto left = te::TeStack(c::Orientation::Horizontal, 10);
        left.Margin(x::Thickness{ 12, 6, 6, 6 });
        left.VerticalAlignment(x::VerticalAlignment::Center);
        m_exportStatusText = te::TeText(m_theme, L"", 11.5);
        m_exportStatusText.TextTrimming(x::TextTrimming::CharacterEllipsis);
        m_exportProgress = c::ProgressBar{};
        m_exportProgress.Minimum(0.0);
        m_exportProgress.Maximum(100.0);
        m_exportProgress.Width(220);
        m_exportProgress.VerticalAlignment(x::VerticalAlignment::Center);
        m_exportPercentText = te::TeText(m_theme, L"", 11.5, false, true);
        m_exportPercentText.MinWidth(44);
        left.Children().Append(m_exportStatusText);
        left.Children().Append(m_exportProgress);
        left.Children().Append(m_exportPercentText);
        c::Grid::SetRow(left, 1);
        m_exportStrip.Children().Append(left);

        auto right = te::TeStack(c::Orientation::Horizontal, 6);
        right.Margin(x::Thickness{ 6, 4, 12, 4 });
        right.VerticalAlignment(x::VerticalAlignment::Center);
        m_exportBackgroundBtn = te::TeButton(m_theme, L"继续后台", m_theme.ghostStyle, 11.5);
        m_exportCancelBtn = te::TeButton(m_theme, L"取消导出", m_theme.secondaryStyle, 11.5);
        m_exportLocateBtn = te::TeButton(m_theme, L"定位文件", m_theme.secondaryStyle, 11.5);
        m_exportOpenBtn = te::TeButton(m_theme, L"打开", m_theme.ghostStyle, 11.5);
        m_exportStripCloseBtn = te::TeIconButton(L"\uE711", L"关闭", m_theme, 28.0);
        right.Children().Append(m_exportBackgroundBtn);
        right.Children().Append(m_exportCancelBtn);
        right.Children().Append(m_exportLocateBtn);
        right.Children().Append(m_exportOpenBtn);
        right.Children().Append(m_exportStripCloseBtn);
        c::Grid::SetRow(right, 1);
        c::Grid::SetColumn(right, 1);
        m_exportStrip.Children().Append(right);
        m_exportStrip.Visibility(x::Visibility::Collapsed);

        m_exportBackgroundBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { DismissExportStrip(); FocusRoot(); });
        m_exportCancelBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { CancelExport(); FocusRoot(); });
        m_exportStripCloseBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { DismissExportStrip(); FocusRoot(); });
        auto locate = [this]()
        {
            if (m_exportLastPath.empty()) return;
            const std::wstring wide = mortalsc::Utf8ToWide(m_exportLastPath);
            if (!mortalsc::ui::RevealFileInExplorer(wide))
            {
                const std::string parent = te_detail::ParentDirOf(m_exportLastPath);
                if (!parent.empty()) mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(parent));
            }
            FocusRoot();
        };
        m_exportLocateBtn.Click([this, locate](te::wf::IInspectable const&, x::RoutedEventArgs const&) { locate(); });
        m_exportOpenBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            if (!m_exportLastPath.empty()) mortalsc::ui::ShellOpenPath(mortalsc::Utf8ToWide(m_exportLastPath));
            FocusRoot();
        });
    }

    inline void TimelineEditorWindow::BuildStatusBar()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        m_statusBar = c::Grid{};
        m_statusBar.Background(m_theme.cardAlt);
        m_statusBar.ColumnDefinitions().Append(te::TeColumnStar());
        m_statusBar.ColumnDefinitions().Append(te::TeColumnAuto());
        m_statusText = te::TeText(m_theme, L"", 11.0, true);
        m_statusText.Margin(x::Thickness{ 12, 0, 0, 0 });
        m_statsText = te::TeText(m_theme, L"", 10.5, true, true);
        m_statsText.Margin(x::Thickness{ 0, 0, 12, 0 });
        m_statusBar.Children().Append(m_statusText);
        c::Grid::SetColumn(m_statsText, 1);
        m_statusBar.Children().Append(m_statsText);
    }
// ---- from te_defs_A3.inc ----

    // =======================================================================
    // TimelineEditorWindow — overlays / layout / window events
    // =======================================================================

    inline void TimelineEditorWindow::BuildExportPanel()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        m_exportPanel = c::Border{};
        m_exportPanel.Background(m_theme.overlayScrim);
        m_exportPanel.Visibility(x::Visibility::Collapsed);
        auto center = c::Grid{};
        center.VerticalAlignment(x::VerticalAlignment::Stretch);
        auto card = te::TeCard(m_theme, 12.0, x::Thickness{ 20, 16, 20, 16 });
        card.Width(460);
        card.Background(m_theme.card);
        card.BorderBrush(m_theme.border);
        card.BorderThickness(x::Thickness{ 1, 1, 1, 1 });
        card.VerticalAlignment(x::VerticalAlignment::Center);
        card.HorizontalAlignment(x::HorizontalAlignment::Center);
        auto body = te::TeStack(c::Orientation::Vertical, 10);

        auto header = c::Grid{};
        header.ColumnDefinitions().Append(te::TeColumnStar());
        header.ColumnDefinitions().Append(te::TeColumnAuto());
        auto title = te::TeText(m_theme, L"导出", 15.0);
        title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        header.Children().Append(title);
        m_expCloseBtn = te::TeIconButton(L"\uE711", L"关闭 (Esc)", m_theme, 28.0);
        c::Grid::SetColumn(m_expCloseBtn, 1);
        header.Children().Append(m_expCloseBtn);
        body.Children().Append(header);

        body.Children().Append(te::TeText(m_theme, L"范围", 11.5, true));
        m_expRangeWholeRadio = c::RadioButton{};
        m_expRangeWholeRadio.Content(winrt::box_value(winrt::hstring(TrSource(L"整个时间线"))));
        m_expRangeWholeRadio.GroupName(L"te_export_range");
        m_expRangeWholeRadio.IsChecked(true);
        m_expRangeSelectedRadio = c::RadioButton{};
        m_expRangeSelectedRadio.Content(winrt::box_value(winrt::hstring(TrSource(L"所选连续片段范围 (Alt+X)"))));
        m_expRangeSelectedRadio.GroupName(L"te_export_range");
        auto rangeRow = te::TeStack(c::Orientation::Horizontal, 18);
        rangeRow.Children().Append(m_expRangeWholeRadio);
        rangeRow.Children().Append(m_expRangeSelectedRadio);
        body.Children().Append(rangeRow);

        auto makeCombo = [&](const std::wstring& caption, std::vector<std::wstring> items, c::ComboBox& out) -> c::Grid
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumn(70.0));
            row.ColumnDefinitions().Append(te::TeColumnStar());
            auto label = te::TeText(m_theme, caption, 11.5, true);
            label.VerticalAlignment(x::VerticalAlignment::Center);
            c::Grid::SetColumn(label, 0);
            row.Children().Append(label);
            out = c::ComboBox{};
            out.HorizontalAlignment(x::HorizontalAlignment::Stretch);
            out.FontSize(12.5);
            for (const auto& it : items)
            {
                c::ComboBoxItem ci;
                ci.Content(winrt::box_value(winrt::hstring(it)));
                ci.FontSize(12.5);
                out.Items().Append(ci);
            }
            c::Grid::SetColumn(out, 1);
            row.Children().Append(out);
            return row;
        };
        body.Children().Append(makeCombo(TrSource(L"分辨率"), { TrSource(L"原始分辨率"), L"1080p", L"1440p", L"4K" }, m_expResolutionCombo));
        body.Children().Append(makeCombo(TrSource(L"帧率"), { L"30 fps", L"60 fps" }, m_expFpsCombo));
        body.Children().Append(makeCombo(TrSource(L"编码"), { L"H.264", L"HEVC (H.265)" }, m_expCodecCombo));
        body.Children().Append(makeCombo(TrSource(L"质量"), { TrSource(L"紧凑"), TrSource(L"高"), TrSource(L"母版") }, m_expQualityCombo));
        m_expResolutionCombo.SelectedIndex(m_expResolutionIndex);
        m_expFpsCombo.SelectedIndex(m_expFpsIndex);
        m_expCodecCombo.SelectedIndex(m_expCodecIndex);
        m_expQualityCombo.SelectedIndex(m_expQualityIndex);

        m_expEstimateText = te::TeText(m_theme, L"", 11.5, true);
        m_expEstimateText.TextWrapping(x::TextWrapping::Wrap);
        body.Children().Append(m_expEstimateText);
        // v0.9: motion summary + hardware / software quality hint (text only;
        // the export reuses the v0.8 panel and the shared motion pipeline).
        m_expMotionText = te::TeText(m_theme, L"", 11.0, true);
        m_expMotionText.TextWrapping(x::TextWrapping::Wrap);
        body.Children().Append(m_expMotionText);
        m_expSceneText = te::TeText(m_theme, L"", 11.0, true);
        m_expSceneText.TextWrapping(x::TextWrapping::Wrap);
        body.Children().Append(m_expSceneText);
        m_expClampNoticeText = te::TeTextBrush(m_theme, L"", 11.0, m_theme.amber);
        m_expClampNoticeText.TextWrapping(x::TextWrapping::Wrap);
        m_expClampNoticeText.Visibility(x::Visibility::Collapsed);
        body.Children().Append(m_expClampNoticeText);

        auto buttons = te::TeStack(c::Orientation::Horizontal, 8);
        buttons.HorizontalAlignment(x::HorizontalAlignment::Right);
        buttons.Margin(x::Thickness{ 0, 4, 0, 0 });
        m_expStartBtn = te::TeButton(m_theme, L"开始导出", m_theme.primaryStyle, 12.5);
        buttons.Children().Append(m_expStartBtn);
        body.Children().Append(buttons);

        card.Child(body);
        center.Children().Append(card);
        m_exportPanel.Child(center);

        auto close = [this]() { SetExportPanelVisible(false); FocusRoot(); };
        m_expCloseBtn.Click([close](te::wf::IInspectable const&, x::RoutedEventArgs const&) { close(); });
        m_expRangeWholeRadio.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { m_expRangeOnly = false; UpdateExportPanelUi(); });
        m_expRangeSelectedRadio.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { m_expRangeOnly = true; UpdateExportPanelUi(); });
        auto onCombo = [this](te::wf::IInspectable const&, c::SelectionChangedEventArgs const&) { UpdateExportPanelUi(); };
        m_expResolutionCombo.SelectionChanged(onCombo);
        m_expFpsCombo.SelectionChanged(onCombo);
        m_expCodecCombo.SelectionChanged(onCombo);
        m_expQualityCombo.SelectionChanged(onCombo);
        m_expStartBtn.Click([this](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            StartExport(m_expRangeOnly);
        });
    }

    inline void TimelineEditorWindow::BuildShortcutSheet()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        m_shortcutSheet = c::Border{};
        m_shortcutSheet.Background(m_theme.overlayScrim);
        m_shortcutSheet.Visibility(x::Visibility::Collapsed);
        m_shortcutSheet.PointerPressed([this](te::wf::IInspectable const&, te::inp::PointerRoutedEventArgs const& e)
        {
            // Clicking the scrim (not the card) closes the sheet.
            if (e.OriginalSource().try_as<c::Border>() == m_shortcutSheet)
            {
                SetShortcutSheetVisible(false);
            }
            e.Handled(true);
        });
        auto center = c::Grid{};
        auto card = te::TeCard(m_theme, 12.0, x::Thickness{ 22, 16, 22, 18 });
        card.Width(720);
        card.Background(m_theme.card);
        card.BorderBrush(m_theme.border);
        card.BorderThickness(x::Thickness{ 1, 1, 1, 1 });
        card.VerticalAlignment(x::VerticalAlignment::Center);
        card.HorizontalAlignment(x::HorizontalAlignment::Center);
        auto body = te::TeStack(c::Orientation::Vertical, 8);

        auto header = c::Grid{};
        header.ColumnDefinitions().Append(te::TeColumnStar());
        header.ColumnDefinitions().Append(te::TeColumnAuto());
        auto title = te::TeText(m_theme, L"快捷键一览", 15.0);
        title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        header.Children().Append(title);
        auto hint = te::TeText(m_theme, L"Esc 或 Ctrl+/ 关闭", 11.0, true);
        hint.VerticalAlignment(x::VerticalAlignment::Center);
        c::Grid::SetColumn(hint, 1);
        header.Children().Append(hint);
        body.Children().Append(header);

        auto columns = c::Grid{};
        columns.ColumnDefinitions().Append(te::TeColumnStar());
        columns.ColumnDefinitions().Append(te::TeColumnStar());
        auto left = te::TeStack(c::Orientation::Vertical, 2);
        auto right = te::TeStack(c::Orientation::Vertical, 2);
        left.Margin(x::Thickness{ 0, 0, 12, 0 });
        right.Margin(x::Thickness{ 12, 0, 0, 0 });
        c::StackPanel target[2] = { left, right };
        int col = 0;
        for (const auto& row : mortalsc::ui::kEditorShortcutRows)
        {
            if (row.group)
            {
                auto g = te::TeText(m_theme, TrSource(row.group).str(), 11.0, true);
                g.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                g.Margin(x::Thickness{ 0, 6, 0, 2 });
                target[col].Children().Append(g);
                if (wcscmp(row.group, L"\u5386\u53F2") == 0) col = 1;   // history group starts the right column
            }
            auto line = c::Grid{};
            line.ColumnDefinitions().Append(te::TeColumn(150.0));
            line.ColumnDefinitions().Append(te::TeColumnStar());
            auto k = te::TeText(m_theme, TrSource(row.keys).str(), 11.5, false, true);
            auto d = te::TeText(m_theme, TrSource(row.desc).str(), 11.5, true);
            d.TextWrapping(x::TextWrapping::Wrap);
            c::Grid::SetColumn(d, 1);
            line.Children().Append(k);
            line.Children().Append(d);
            target[col].Children().Append(line);
        }
        c::Grid::SetColumn(left, 0);
        columns.Children().Append(left);
        c::Grid::SetColumn(right, 1);
        columns.Children().Append(right);
        body.Children().Append(columns);

        card.Child(body);
        center.Children().Append(card);
        m_shortcutSheet.Child(center);
    }

    inline void TimelineEditorWindow::ApplyLayoutToWindow(bool firstTime)
    {
        if (firstTime)
        {
            RefreshWindowHandle();
            EnsureAppWindow();
            ApplyInitialWindowRect();
        }
        ApplyPaneWidths();
        UpdateToolbarState();
        UpdateZoomUi();
        UpdatePaneVisibility();
        ComputePreviewSize();
    }

    inline void TimelineEditorWindow::ApplyInitialWindowRect()
    {
        if (m_initialRectApplied || !m_hwnd) return;
        const RECT work = te_detail::MonitorWorkAreaPx(m_hwnd);
        const double widthDip = m_layout.windowWidth > 0 ? m_layout.windowWidth : 1400.0;
        const double heightDip = m_layout.windowHeight > 0 ? m_layout.windowHeight : 860.0;
        int32_t w = te_detail::DipToPx(widthDip, m_hwnd);
        int32_t h = te_detail::DipToPx(heightDip, m_hwnd);
        const int32_t maxW = work.right - work.left;
        const int32_t maxH = work.bottom - work.top;
        if (w > maxW) w = maxW;
        if (h > maxH) h = maxH;
        int32_t x = m_layout.windowX;
        int32_t y = m_layout.windowY;
        if (x < 0 || y < 0)
        {
            x = work.left + (maxW - w) / 2;
            y = work.top + (maxH - h) / 2;
        }
        if (x + w > work.right) x = work.right - w;
        if (y + h > work.bottom) y = work.bottom - h;
        if (x < work.left) x = work.left;
        if (y < work.top) y = work.top;
        if (w <= 0 || h <= 0) return;
        bool applied = false;
        if (m_appWindow)
        {
            te::wg::RectInt32 rect;
            rect.X = x;
            rect.Y = y;
            rect.Width = w;
            rect.Height = h;
            try { m_appWindow.MoveAndResize(rect); applied = true; }
            catch (...) {}
        }
        if (!applied)
        {
            SetWindowPos(m_hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        m_initialRectApplied = true;
    }

    inline void TimelineEditorWindow::ApplyPaneWidths()
    {
        namespace x = te::xaml;
        const double binPx = te::TeClamp(m_layout.mediaBinWidth, 200.0, 480.0);
        const double insPx = te::TeClamp(m_layout.inspectorWidth, 240.0, 520.0);
        const double tlPx = te::TeClamp(m_layout.timelineHeight, 160.0, 640.0);
        if (m_binCol) m_binCol.Width(x::GridLength{ m_layout.mediaBinVisible ? binPx : 0.0, x::GridUnitType::Pixel });
        if (m_inspectorCol) m_inspectorCol.Width(x::GridLength{ m_layout.inspectorVisible ? insPx : 0.0, x::GridUnitType::Pixel });
        if (m_timelineRow) m_timelineRow.Height(x::GridLength{ tlPx, x::GridUnitType::Pixel });
        UpdatePaneVisibility();
    }

    inline void TimelineEditorWindow::UpdatePaneVisibility()
    {
        if (m_closed || m_closingStarted) return;
        namespace x = te::xaml;
        const auto vis = [&](bool on) { return on ? x::Visibility::Visible : x::Visibility::Collapsed; };
        if (m_binPane) m_binPane.Visibility(vis(m_layout.mediaBinVisible));
        if (m_binSplitter) m_binSplitter.Visibility(vis(m_layout.mediaBinVisible));
        if (m_inspectorPane) m_inspectorPane.Visibility(vis(m_layout.inspectorVisible));
        if (m_inspectorSplitter) m_inspectorSplitter.Visibility(vis(m_layout.inspectorVisible));
    }

    inline void TimelineEditorWindow::OnSplitterMoved(int id, double positionPx)
    {
        switch (id)
        {
        case 1: m_layout.mediaBinWidth = static_cast<int32_t>(std::lround(te::TeClamp(positionPx, 200.0, 480.0))); break;
        case 2: m_layout.inspectorWidth = static_cast<int32_t>(std::lround(te::TeClamp(positionPx, 240.0, 520.0))); break;
        default: m_layout.timelineHeight = static_cast<int32_t>(std::lround(te::TeClamp(positionPx, 160.0, 640.0))); break;
        }
        ApplyPaneWidths();
        if (m_host.onLayoutChanged) m_host.onLayoutChanged(m_layout);
    }

    inline void TimelineEditorWindow::PersistLayout()
    {
        if (m_layoutTimer) m_layoutTimer.Stop();
        CaptureWindowBounds();
        m_layout.zoomPxPerSec = m_timelineCtl.Zoom();
        m_layout.playheadSec = te::Te100ToSec(m_playhead100ns);
        if (m_host.onLayoutChanged) m_host.onLayoutChanged(m_layout);
    }

    inline void TimelineEditorWindow::CaptureWindowBounds()
    {
        if (!m_hwnd) return;
        int32_t x = 0;
        int32_t y = 0;
        int32_t w = 0;
        int32_t h = 0;
        if (m_appWindow)
        {
            try
            {
                const te::wg::PointInt32 pos = m_appWindow.Position();
                const te::wg::SizeInt32 size = m_appWindow.Size();
                x = pos.X;
                y = pos.Y;
                w = size.Width;
                h = size.Height;
            }
            catch (...) { w = 0; h = 0; }
        }
        if (w <= 0 || h <= 0)
        {
            RECT rc{};
            if (!GetWindowRect(m_hwnd, &rc)) return;
            x = rc.left;
            y = rc.top;
            w = rc.right - rc.left;
            h = rc.bottom - rc.top;
        }
        if (w <= 0 || h <= 0 || x <= -30000 || y <= -30000) return;
        m_layout.windowX = x;
        m_layout.windowY = y;
        m_layout.windowWidth = static_cast<int32_t>(std::lround(te_detail::PxToDip(w, m_hwnd)));
        m_layout.windowHeight = static_cast<int32_t>(std::lround(te_detail::PxToDip(h, m_hwnd)));
    }

    inline void TimelineEditorWindow::SchedulePersistLayout()
    {
        if (!m_layoutTimer || m_closingStarted || m_closed) return;
        m_layoutTimer.Stop();
        m_layoutTimer.Start();
    }

    inline void TimelineEditorWindow::HookWindowEvents()
    {
        namespace x = te::xaml;
        namespace wf = te::wf;
        m_closedRevoker = m_window.Closed(winrt::auto_revoke,
            [this](wf::IInspectable const&, x::WindowEventArgs const&)
            {
                m_closed = true;
                auto alive = m_alive;
                auto weak = weak_from_this();
                m_dq.TryEnqueue([alive, weak]()
                {
                    auto self = weak.lock();
                    if (!self || !alive->alive) return;
                    self->HandleClosed();
                });
            });
        m_activatedRevoker = m_window.Activated(winrt::auto_revoke,
            [weak = weak_from_this(), alive = m_alive](wf::IInspectable const&, x::WindowActivatedEventArgs const& e)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (e.WindowActivationState() == x::WindowActivationState::Deactivated)
                {
                    self->CommitLiveSpeed();
                    return;
                }
                self->FocusRoot();
            });
        if (m_root)
        {
            m_rootSizeRevoker = m_root.SizeChanged(winrt::auto_revoke,
                [weak = weak_from_this(), alive = m_alive](wf::IInspectable const&, x::SizeChangedEventArgs const&)
                {
                    auto self = weak.lock();
                    if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                    self->SchedulePersistLayout();
                });
        }
        HookAppWindowEvents();
    }

    inline void TimelineEditorWindow::HookAppWindowEvents()
    {
        namespace mwing = te::mwing;
        if (m_appWindowHooked) return;
        if (!EnsureAppWindow()) return;
        m_appWindowHooked = true;
        // AppWindow does not support weak references in this runtime (the auto_revoke form
        // faults inside weak_ref), so the plain token form is used and revoked explicitly
        // in UnhookAppWindowEvents() from BeginShutdown().
        try
        {
            m_closingToken = m_appWindow.Closing(
                [this](mwing::AppWindow const&, mwing::AppWindowClosingEventArgs const& args)
                {
                    bool cancel = false;
                    OnClosing(false, cancel);
                    if (cancel) args.Cancel(true);
                });
        }
        catch (...) { m_closingToken = {}; }
        try
        {
            m_changedToken = m_appWindow.Changed(
                [this](mwing::AppWindow const&, mwing::AppWindowChangedEventArgs const& e)
                {
                    if (e.DidPositionChange() || e.DidSizeChange()) SchedulePersistLayout();
                });
        }
        catch (...) { m_changedToken = {}; }
    }

    inline void TimelineEditorWindow::UnhookAppWindowEvents()
    {
        const winrt::event_token closing = m_closingToken;
        const winrt::event_token changed = m_changedToken;
        m_closingToken = {};
        m_changedToken = {};
        m_appWindowHooked = false;
        if (!m_appWindow) return;
        if (closing.value)
        {
            try { m_appWindow.Closing(closing); } catch (...) {}
        }
        if (changed.value)
        {
            try { m_appWindow.Changed(changed); } catch (...) {}
        }
    }

    inline void TimelineEditorWindow::FocusRoot()
    {
        if (!m_root) return;
        try
        {
            m_root.Focus(te::xaml::FocusState::Programmatic);
        }
        catch (...) {}
    }

    inline void TimelineEditorWindow::RegisterTimelineCallbacks()
    {
        namespace x = te::xaml;
        namespace wf = te::wf;
        auto& cb = m_timelineCtl.callbacks;
        cb.onPlayheadChanged = [this](int64_t t) { OnTimelinePlayheadChanged(t); };
        cb.onHoverTime = [this](int64_t t) { OnTimelineHover(t); };
        // v0.9 motion lanes
        cb.onMotionClipClicked = [this](MotionClipKind kind, const std::string& id, bool ctrl) { OnMotionClipClicked(kind, id, ctrl); };
        cb.onMotionLaneCreate = [this](MotionClipKind kind, int64_t start, int64_t dur) { OnMotionLaneCreate(kind, start, dur); };
        cb.onMotionClipDrag = [this](MotionClipKind kind, const std::string& id, int64_t start, int64_t dur, bool final)
        {
            OnMotionClipDrag(kind, id, start, dur, final);
        };
        // v0.10 camera motion lane
        cb.onCameraMotionClicked = [this](const std::string& id, bool ctrl) { OnCameraMotionClicked(id, ctrl); };
        cb.onCameraMotionLaneCreate = [this](int64_t start, int64_t dur) { OnCameraMotionLaneCreate(start, dur); };
        cb.onCameraMotionDrag = [this](const std::string& id, int64_t start, int64_t dur, bool final)
        {
            OnCameraMotionDrag(id, start, dur, final);
        };
        // v0.11 audio lanes
        cb.onAudioClipClicked = [this](const std::string& id, bool ctrl) { OnAudioClipClicked(id, ctrl); };
        cb.onAudioSplitAt = [this](int64_t t, const std::string& clipId) { OnAudioSplitAt(t, clipId); };
        // v0.12 visual lanes
        cb.onVisualClipClicked = [this](VisualLaneFamily family, const std::string& id, bool ctrl) { OnVisualClipClicked(family, id, ctrl); };
        cb.onVisualLaneCreate = [this](VisualLaneFamily family, int64_t start, int64_t dur) { OnVisualLaneCreate(family, start, dur); };
        cb.onVisualClipDrag = [this](VisualLaneFamily family, const std::string& id, int64_t start, int64_t dur, bool final)
        {
            OnVisualClipDrag(family, id, start, dur, final);
        };
        // v0.14 HTML motion lanes
        cb.onHtmlClipClicked = [this](const std::string& id, bool ctrl) { OnHtmlClipClicked(id, ctrl); };
        cb.onHtmlLaneCreate = [this](int track, int64_t start, int64_t dur) { OnHtmlLaneCreate(track, start, dur); };
        cb.onHtmlClipDrag = [this](const std::string& id, int64_t start, int64_t dur, bool final) { OnHtmlClipDrag(id, start, dur, final); };
        cb.onVisualLanesChanged = [this](double block)
        {
            if (!m_timelineHost) return;
            const double h = static_cast<double>(m_timelineHost.ActualHeight());
            if (h > 20.0)
            {
                m_timelineCtl.SetTrackHeight(h - 14.0 - te::kTeTrackTop - te::kTeMotionLanesBlock - te::kTeAudioLanesBlock - block);
            }
        };
        // v0.13 blue subtitle lane
        cb.onSubtitleClicked = [this](const std::string& id, bool ctrl)
        {
            (void)ctrl;
            SelectSubtitleCue(id, true);
        };
        cb.onSubtitleLaneCreate = [this](int64_t start, int64_t dur)
        {
            if (!m_timeline) return;
            const int64_t total = m_timeline->Duration100ns();
            const int64_t len = dur >= kSubtitleMinCueDuration100ns ? dur : 2 * te::kTeSec;
            const int64_t end = std::min(total, start + len);
            if (end - start < kSubtitleMinCueDuration100ns) return;
            SubtitleCue cue{};
            cue.start100ns = start;
            cue.end100ns = end;
            cue.primaryText = TrS("新字幕内容");
            auto r = AddTimelineSubtitleCue(*m_timeline, std::move(cue));
            if (r.Ok())
            {
                std::string createdId;
                for (const auto& c : r.value.subtitles.cues)
                {
                    if (c.start100ns == start) { createdId = c.id; break; }
                }
                CommitTimelineEdit(std::move(r.value), TrS("已新建字幕块"));
                if (!createdId.empty()) SelectSubtitleCue(createdId, false);
            }
        };
        cb.onSubtitleDrag = [this](const std::string& id, int64_t start, int64_t dur, bool final)
        {
            HandleSubtitleTimelineDrag(id, start, dur, final);
        };
        cb.onSplitAt = [this](int64_t t, const std::string& clipId)
        {
            if (!clipId.empty()) SplitClipAt(clipId, t);
        };
        cb.onMarkerToggle = [this](int64_t t) { ToggleMarkerAt(t); };
        cb.onMerge = [this](const std::string& first, const std::string& second)
        {
            if (!m_timeline) return;
            auto r = MergeClips(*m_timeline, first, second);
            if (!r.Ok())
            {
                SetStatus(TrS("合并失败：") + r.error.message);
                return;
            }
            ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已合并相邻片段"));
        };
        cb.onSelectionChanged = [this](const std::vector<std::string>& ids) { OnTimelineSelectionChanged(ids); };
        cb.onSourceDropped = [this](int64_t at, const TimelineEditorDragPayload& payload) { OnSourceDropped(at, payload); };
        cb.onViewChanged = [this](double zoom, double scrollSec) { OnViewChanged(zoom, scrollSec); };
    }

    inline void TimelineEditorWindow::SetMediaBinVisible(bool visible)
    {
        m_layout.mediaBinVisible = visible;
        ApplyPaneWidths();
        UpdateToolbarState();
        SchedulePersistLayout();
    }

    inline void TimelineEditorWindow::SetInspectorVisible(bool visible)
    {
        m_layout.inspectorVisible = visible;
        ApplyPaneWidths();
        UpdateToolbarState();
        SchedulePersistLayout();
    }

    inline void TimelineEditorWindow::SetLowResPreview(bool lowRes)
    {
        if (m_layout.lowResPreview == lowRes) return;
        m_layout.lowResPreview = lowRes;
        UpdateToolbarState();
        UpdateMonitorHint();
        ComputePreviewSize();
        RequestPreviewFrame(m_hover100ns >= 0 ? m_hover100ns : m_playhead100ns, false);
        SchedulePersistLayout();
    }

    inline void TimelineEditorWindow::SetSnapEnabled(bool enabled)
    {
        m_layout.snapEnabled = enabled;
        m_timelineCtl.SetSnapEnabled(enabled);
        UpdateToolbarState();
        SchedulePersistLayout();
    }

    inline void TimelineEditorWindow::SetPrerenderCacheEnabled(bool enabled)
    {
        if (m_layout.prerenderCacheEnabled == enabled) return;
        m_layout.prerenderCacheEnabled = enabled;
        UpdateToolbarState();
        SchedulePersistLayout();
        // Off: cancel the chunk being rendered (cached chunks stay valid for
        // the next time the toggle is switched back on). On: the next idle
        // tick starts planning again.
        if (!enabled) StopPrerenderScheduler(true);
        else StartPrerenderScheduler();
    }

    inline void TimelineEditorWindow::SetTimelineHeight(double px)
    {
        m_layout.timelineHeight = static_cast<int32_t>(std::lround(te::TeClamp(px, 160.0, 640.0)));
        ApplyPaneWidths();
        SchedulePersistLayout();
    }

    inline void TimelineEditorWindow::SetMediaBinWidth(double px)
    {
        m_layout.mediaBinWidth = static_cast<int32_t>(std::lround(te::TeClamp(px, 200.0, 480.0)));
        ApplyPaneWidths();
        SchedulePersistLayout();
    }

    inline void TimelineEditorWindow::SetInspectorWidth(double px)
    {
        m_layout.inspectorWidth = static_cast<int32_t>(std::lround(te::TeClamp(px, 240.0, 520.0)));
        ApplyPaneWidths();
        SchedulePersistLayout();
    }

    inline void TimelineEditorWindow::ResetLayout()
    {
        const double playheadSec = te::Te100ToSec(m_playhead100ns);
        m_layout = MakeDefaultEditorLayout();
        m_layout.playheadSec = playheadSec;
        if (m_appWindow && m_hwnd)
        {
            const RECT work = te_detail::MonitorWorkAreaPx(m_hwnd);
            te::wg::RectInt32 rect;
            rect.Width = te_detail::DipToPx(1400.0, m_hwnd);
            rect.Height = te_detail::DipToPx(860.0, m_hwnd);
            rect.Width = (std::min)(rect.Width, static_cast<int32_t>(work.right - work.left));
            rect.Height = (std::min)(rect.Height, static_cast<int32_t>(work.bottom - work.top));
            rect.X = work.left + (static_cast<int32_t>(work.right - work.left) - rect.Width) / 2;
            rect.Y = work.top + (static_cast<int32_t>(work.bottom - work.top) - rect.Height) / 2;
            try { m_appWindow.MoveAndResize(rect); } catch (...) {}
        }
        m_timelineCtl.SetSnapEnabled(m_layout.snapEnabled);
        m_timelineCtl.SetVisualLanesPinned(m_layout.visualLanesPinned);
        m_timelineCtl.SetZoom(m_layout.zoomPxPerSec);
        ApplyPaneWidths();
        UpdateToolbarState();
        UpdateZoomUi();
        ComputePreviewSize();
        RequestPreviewFrame(m_playhead100ns, false);
        PersistLayout();
        SetStatus(TrS("已恢复默认布局"));
    }

    inline void TimelineEditorWindow::TogglePane(bool bin)
    {
        if (bin) SetMediaBinVisible(!m_layout.mediaBinVisible);
        else SetInspectorVisible(!m_layout.inspectorVisible);
    }

    inline void TimelineEditorWindow::SetShortcutSheetVisible(bool visible)
    {
        if (m_shortcutSheetVisible == visible) return;
        m_shortcutSheetVisible = visible;
        if (visible) { m_exportPanelVisible = false; m_aiQuickBarVisible = false; }
        ShowOverlays();
        if (visible) FocusRoot();
    }

    inline void TimelineEditorWindow::SetExportPanelVisible(bool visible, bool rangeOnly)
    {
        if (visible)
        {
            m_exportPanelVisible = true;
            m_shortcutSheetVisible = false;
            m_aiQuickBarVisible = false;
            if (rangeOnly && m_expRangeSelectedRadio)
            {
                m_expRangeSelectedRadio.IsChecked(true);
            }
            RefreshExportEstimate();
        }
        else
        {
            m_exportPanelVisible = false;
        }
        ShowOverlays();
        UpdateExportPanelUi();
        if (!visible) FocusRoot();
    }

    inline void TimelineEditorWindow::ShowOverlays()
    {
        if (m_closed || m_closingStarted) return;
        namespace x = te::xaml;
        if (m_exportPanel) m_exportPanel.Visibility(m_exportPanelVisible ? x::Visibility::Visible : x::Visibility::Collapsed);
        if (m_shortcutSheet) m_shortcutSheet.Visibility(m_shortcutSheetVisible ? x::Visibility::Visible : x::Visibility::Collapsed);
        if (m_aiQuickBar) m_aiQuickBar.Visibility(m_aiQuickBarVisible ? x::Visibility::Visible : x::Visibility::Collapsed);
    }
// ---- from te_defs_B1.inc ----

    // =======================================================================
    // TimelineEditorWindow — model / history / persistence / selection
    // =======================================================================

    inline void TimelineEditorWindow::ApplyTheme()
    {
        if (m_root) m_root.Background(m_theme.canvas);
        if (m_rootGrid) m_rootGrid.Background(m_theme.canvas);
        m_timelineCtl.SetTheme(m_theme);
        UpdateToolbarState();
    }

    inline bool TimelineEditorWindow::TimelineFileExists() const
    {
        return HasEditTimelineFile(m_packageDirUtf8);
    }

    inline void TimelineEditorWindow::LoadTimelineFromDisk(bool keepPlayhead)
    {
        const int64_t previousPlayhead = keepPlayhead ? m_playhead100ns : 0;
        std::shared_ptr<EditTimeline> loaded;
        auto result = LoadEditTimeline(m_packageDirUtf8);
        if (result.Ok())
        {
            loaded = std::make_shared<EditTimeline>(std::move(result.value));
        }
        else
        {
            if (HasEditTimelineFile(m_packageDirUtf8))
            {
                SetStatus(TrS("读取 edit_timeline.json 失败：") + result.error.message);
                LogError("[timeline-editor] load failed (" + m_packageDirUtf8 + "): " + result.error.message);
            }
            loaded = std::make_shared<EditTimeline>();
        }
        m_history.Reset(loaded);
        m_timeline = loaded;
        m_dirty = false;
        m_selection.clear();
        m_pendingSelection.clear();
        m_speedLive = false;
        m_speedLiveBase.reset();
        m_motionSel.Clear();
        m_pendingMotionSel.Clear();
        m_motionLive = false;
        m_motionLiveBase.reset();
        m_camMotionSelId.clear();
        m_pendingCamMotionSelId.clear();
        m_audioSelId.clear();
        m_pendingAudioSelId.clear();
        m_visualSelId.clear();
        m_pendingVisualSelId.clear();
        m_visualDragging = false;
        m_visualDragHandle = CropDragHandle::None;
        m_htmlSelId.clear();
        m_pendingHtmlSelId.clear();
        m_htmlSelElementId.clear();
        m_htmlDragging = false;
        m_htmlDragHandle = CropDragHandle::None;
        m_lastFrameHtmlLayers.clear();
        m_lastFrameHtmlApplied = false;
        m_htmlOutlineEpoch = 0;
        m_sceneLive = false;
        m_sceneLiveBase.reset();
        m_3dKeyframeIndex = 0;
        m_previewError.clear();
        m_playhead100ns = previousPlayhead;
        if (m_playhead100ns > Duration100ns()) m_playhead100ns = 0;
        m_shown100ns = -1;
        AfterTimelineChanged(true);
        UpdateTitle();
        UpdateStatusBar();
        UpdateToolbarState();
        // The audio session binds the new snapshot at the next play; the
        // analysis result of the previous project is stale.
        m_audioAnalysis.reset();
        m_audioAnalysisTimeline.reset();
        m_audioAnalysisState.store(0);
        AudioPreviewReopen();
        ScheduleAudioAnalysis();
    }

    inline void TimelineEditorWindow::OpenProject(std::string packageDirUtf8)
    {
        if (packageDirUtf8 == m_packageDirUtf8) return;
        StopPlayback();
        CommitLiveSpeed();
        CommitMotionLive();
        if (m_dirty) FlushSave();
        CancelExportInternal(true);
        ++m_exportGen;   // stale completion callbacks of the old project are ignored
        // v0.11: stop the voice-over, the analysis and the .m4a export of the old project.
        ResetAudioForProjectChange();
        // v0.15: a project switch retires everything the assistant was doing
        // for the OLD project: bump the session generation FIRST so queued UI
        // callbacks and in-flight commits for the old project are rejected
        // immediately, cancel the round & bridge in-flight calls, reclaim the
        // thread, and clear the inspection pointer.
        {
            const uint64_t sessionGen = m_aiSessionGen.fetch_add(1) + 1;
            if (m_aiState)
            {
                std::lock_guard<std::mutex> lk(m_aiState->mutex);
                m_aiState->sessionGen = sessionGen;
                for (const auto& flag : m_aiState->inFlight) if (flag) flag->store(true);
            }
        }
        if (m_aiRoundCancel) m_aiRoundCancel->store(true);
        StopAssistantBridge();
        if (m_aiThread.joinable() && m_aiThread.get_id() != std::this_thread::get_id())
        {
            bool aiDone = m_aiRoundDone && m_aiRoundDone->load();
            for (int i = 0; i < 150 && !aiDone; ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                aiDone = m_aiRoundDone && m_aiRoundDone->load();
            }
            if (aiDone) m_aiThread.join();
            else m_aiThread.detach();   // never touches `this`; its posts are dropped by the session generation
        }
        m_aiRoundRunning.store(false);
        m_aiRoundCancel.reset();
        m_aiRoundDone.reset();
        m_aiRound.End();
        ClearAssistantSteps();
        m_timelineCtl.ClearInspectionRange();
        if (m_bgJob) m_bgJob->cancel.store(true);
        if (m_bgThread.joinable() && m_bgThread.get_id() != std::this_thread::get_id()) m_bgThread.join();
        m_bgRunning.store(false);
        m_bgJob.reset();
        // v0.14: the pre-render of the old project is stale; stop it (the
        // cached chunks stay valid through their keys) and tidy the cache.
        ++m_prerenderGen;
        StopPrerenderScheduler(true);
        StopPreviewWorker();
        CancelVisualRequests();
        for (auto& visual : m_visuals) visual->thumbBitmaps.clear();
        m_visuals.clear();
        m_visualById.clear();
        m_cardWaveBadge.clear();
        m_cardThumbBadge.clear();
        m_cardMissingBadge.clear();
        m_ranges.clear();
        m_packageDirUtf8 = std::move(packageDirUtf8);
        m_projectName = te_detail::FileNameOf(m_packageDirUtf8);
        m_timelineSourcesKey.clear();
        m_previewOpened = false;
        m_exportState = ExportState::Idle;
        m_exportStripVisible = false;
        m_closed = false;
        m_closingStarted = false;
        // v0.15: re-evaluate the bridge for the new package (the old round
        // was retired above).
        LoadTimelineFromDisk(false);
        UpdateAssistantBridge();
        StartPreviewWorker();
        RequestPreviewFrame(m_playhead100ns, true);
        m_window.Activate();
        FocusRoot();
        SetStatus(TrS("已打开项目：") + m_projectName);
        RunPrerenderCacheMaintenance();
        StartPrerenderScheduler();
    }

    inline void TimelineEditorWindow::Activate()
    {
        if (m_closed) return;
        try
        {
            m_window.Activate();
        }
        catch (...) {}
        FocusRoot();
    }

    inline void TimelineEditorWindow::ApplyTimeline(std::shared_ptr<const EditTimeline> next, bool record, const std::string& status)
    {
        if (!next) return;
        if (m_speedLive) CommitLiveSpeed();
        if (m_motionLive) CommitMotionLive();
        if (m_sceneLive) CommitSceneLive();
        if (m_subCommitTimer) m_subCommitTimer.Stop();
        if (m_subLive) CommitSubtitleLive();
        if (record) m_history.Push(next);
        else if (!m_history.HasState()) m_history.Reset(next);
        m_timeline = next;
        m_dirty = true;
        AfterTimelineChanged(true);
        ScheduleSave();
        if (!status.empty()) SetStatus(status);
    }

    inline void TimelineEditorWindow::AfterTimelineChanged(bool structureChanged)
    {
        if (!m_timeline) return;
        RecomputeMergeBoundaries();
        m_timelineCtl.SetTimeline(m_timeline);
        m_timelineCtl.SetSnapTimes(te_detail::CollectSnapTimes(*m_timeline, m_playhead100ns));
        m_timelineCtl.SetMergeBoundaries(m_mergeBoundaries);
        // Drop selections that no longer exist, then honour a pending selection.
        // The pending ids are honoured in lane order (main track, motion, camera
        // motion, audio, visual, HTML); the first one that lands owns the selection
        // (see DropOtherLaneSelections).
        if (!m_pendingSelection.empty())
        {
            m_selection.clear();
            for (const auto& id : m_pendingSelection)
            {
                if (m_timeline->FindClip(id) && std::find(m_selection.begin(), m_selection.end(), id) == m_selection.end())
                {
                    m_selection.push_back(id);
                }
            }
            m_pendingSelection.clear();
            // v0.13.x: a newly created / restored main-track clip takes the
            // selection on its own, exactly like clicking it does.
            if (!m_selection.empty()) DropOtherLaneSelections(LaneSelection::MainTrack);
            m_timelineCtl.SetSelection(m_selection);
        }
        else
        {
            std::vector<std::string> kept;
            for (const auto& id : m_selection)
            {
                if (m_timeline->FindClip(id)) kept.push_back(id);
            }
            if (kept.size() != m_selection.size())
            {
                m_selection = std::move(kept);
                m_timelineCtl.SetSelection(m_selection);
            }
        }
        if (m_playhead100ns > Duration100ns()) m_playhead100ns = Duration100ns();
        // v0.9: motion selection follows the same rules (pending first, then prune).
        if (!m_pendingMotionSel.Empty())
        {
            if (te_motion::ClipExists(*m_timeline, m_pendingMotionSel.kind, m_pendingMotionSel.id))
            {
                m_motionSel = m_pendingMotionSel;
                m_3dKeyframeIndex = 0;
                // The main-track selection and the motion selection are
                // exclusive (the inspector shows exactly one of them); v0.13.x:
                // so are the camera-motion, audio, visual and subtitle selections
                // (window level included, not only the control mirrors).
                DropOtherLaneSelections(LaneSelection::Motion);
                m_timelineCtl.SetMotionSelection(m_motionSel.kind, m_motionSel.id);
                // Bring the playhead into the newly selected clip so the
                // monitor / focus board show it.
                int64_t start = 0;
                if (m_motionSel.kind == MotionClipKind::Zoom) start = te_motion::FindZoom(*m_timeline, m_motionSel.id)->start100ns;
                else start = te_motion::Find3d(*m_timeline, m_motionSel.id)->start100ns;
                m_playhead100ns = start;
            }
            m_pendingMotionSel.Clear();
        }
        else if (!m_motionSel.Empty() && !te_motion::ClipExists(*m_timeline, m_motionSel.kind, m_motionSel.id))
        {
            m_motionSel.Clear();
        }
        // v0.10 camera motion clip selection sync
        if (!m_pendingCamMotionSelId.empty())
        {
            if (te_scene::FindCameraMotion(*m_timeline, m_pendingCamMotionSelId))
            {
                m_camMotionSelId = m_pendingCamMotionSelId;
                // v0.13.x: a newly added camera motion clip is exclusive with the
                // main-track, motion, audio, visual and subtitle selections at
                // window level too (the control only drops its own mirrors in
                // SetCameraMotionSelection).
                DropOtherLaneSelections(LaneSelection::CameraMotion);
                m_timelineCtl.SetCameraMotionSelection(m_camMotionSelId);
            }
            m_pendingCamMotionSelId.clear();
        }
        else if (!m_camMotionSelId.empty() && !te_scene::FindCameraMotion(*m_timeline, m_camMotionSelId))
        {
            m_camMotionSelId.clear();
            m_timelineCtl.SetCameraMotionSelection({});
        }
        // v0.11 audio clip selection sync (pending first, then prune)
        if (!m_pendingAudioSelId.empty())
        {
            if (m_timeline->audio.FindClip(m_pendingAudioSelId))
            {
                m_audioSelId = m_pendingAudioSelId;
                // v0.13.x: the pending audio selection (the head of a split, a
                // placed / restored clip) is exclusive with every other lane at
                // window level too, so no stale highlight, visual crop-drag state
                // or subtitle card survives beside it and Delete/D routes by its
                // id alone.
                DropOtherLaneSelections(LaneSelection::Audio);
                m_timelineCtl.SetAudioSelection(m_audioSelId);
                if (const AudioClip* placed = m_timeline->audio.FindClip(m_audioSelId))
                {
                    if (m_playhead100ns < placed->start100ns || m_playhead100ns >= placed->End100ns()) m_playhead100ns = placed->start100ns;
                }
            }
            m_pendingAudioSelId.clear();
        }
        else if (!m_audioSelId.empty() && !m_timeline->audio.FindClip(m_audioSelId))
        {
            m_audioSelId.clear();
            m_timelineCtl.SetAudioSelection(std::string());
        }
        // The audio session cannot be hot-updated: bind the new snapshot at
        // the next play (or now while idle) and re-run the analysis.
        AudioPreviewReopen();
        // v0.12 visual clip selection sync
        if (!m_pendingVisualSelId.empty())
        {
            if (te_visual_ui::ClipExists(*m_timeline, m_pendingVisualSelId))
            {
                m_visualSelId = m_pendingVisualSelId;
                // A freshly added clip is not inside a crop-drag gesture.
                m_visualDragging = false;
                m_visualDragHandle = CropDragHandle::None;
                // v0.13.x: the pending visual selection (a newly added blur /
                // spotlight / overlay / sticker) is exclusive with every other
                // lane at window level too.
                DropOtherLaneSelections(LaneSelection::Visual);
                m_timelineCtl.SetVisualSelection(m_visualSelId);
                m_playhead100ns = te_visual_ui::StartOf(*m_timeline, m_visualSelId);
            }
            m_pendingVisualSelId.clear();
        }
        else if (!m_visualSelId.empty() && !te_visual_ui::ClipExists(*m_timeline, m_visualSelId))
        {
            m_visualSelId.clear();
            m_visualDragging = false;
            m_visualDragHandle = CropDragHandle::None;
            m_timelineCtl.SetVisualSelection({});
        }
        // v0.14 HTML motion clip selection sync (pending first, then prune)
        if (!m_pendingHtmlSelId.empty())
        {
            if (te_html_ui::ClipExists(*m_timeline, m_pendingHtmlSelId))
            {
                m_htmlSelId = m_pendingHtmlSelId;
                // A freshly added card is neither inside an element edit nor a crop-drag gesture.
                m_htmlSelElementId.clear();
                m_htmlDragging = false;
                m_htmlDragHandle = CropDragHandle::None;
                // v0.13.x / v0.14: the pending HTML selection is exclusive with every
                // other lane at window level too; the shared helper also resets the
                // visual crop-drag flags exactly like the other pending branches.
                DropOtherLaneSelections(LaneSelection::Html);
                m_timelineCtl.SetHtmlSelection(m_htmlSelId);
                m_playhead100ns = te_html_ui::StartOf(*m_timeline, m_htmlSelId);
            }
            m_pendingHtmlSelId.clear();
        }
        else if (!m_htmlSelId.empty() && !te_html_ui::ClipExists(*m_timeline, m_htmlSelId))
        {
            m_htmlSelId.clear();
            m_htmlSelElementId.clear();
            m_timelineCtl.SetHtmlSelection(std::string());
        }
        else if (!m_htmlSelElementId.empty() && !m_htmlSelId.empty())
        {
            // The element must still exist in the (possibly switched) template.
            const HtmlMotionTemplateInfo* tpl = te_html_ui::TemplateInfoOf(*m_timeline, m_htmlSelId);
            if (!tpl || !FindMotionElementDecl(*tpl, m_htmlSelElementId)) m_htmlSelElementId.clear();
        }
        m_timelineCtl.SetPlayhead(m_playhead100ns);
        InvalidateStalePausePlanIfNeeded();
        if (structureChanged) RebuildSourceList();
        RefreshTimelineControl();
        UpdateSelectionUi();
        UpdateInspector();
        UpdateMarkerList();
        UpdateToolbarState();
        UpdateStatusBar();
        UpdateTitle();
        UpdateTimeDisplay();
        UpdateExportPanelUi();
        UpdateFocusBoard();
        UpdateSceneOverlays();
        ComputePreviewSize();
        // v0.15: the assistant (and the local MCP bridge) always read the
        // freshly committed state; the revision token is the history generation.
        PublishAssistantSnapshot();
        // Edits only rebind the preview session (SetTimeline); a real reopen is
        // requested by RebuildSourceList when the source set changed.
        RequestPreviewFrame(m_hover100ns >= 0 ? m_hover100ns : m_playhead100ns, false);
    }

    inline void TimelineEditorWindow::DropOtherLaneSelections(LaneSelection keep)
    {
        // Pending-selection rule: AfterTimelineChanged honours the pending ids in lane
        // order (main track, motion, camera motion, audio, visual, HTML). The lane that
        // lands drops every other lane's current selection AND its pending id, so when
        // an operation ever sets two pending ids the earliest lane in that order wins.
        // Every existing operation sets at most one pending id.
        // Subtitle first: the main-track SetSelection({}) below raises
        // OnTimelineSelectionChanged -> UpdateInspector, whose subtitle part
        // mirrors m_subSelId back into the control, so it must be gone by then.
        if (keep != LaneSelection::Subtitle && !m_subSelId.empty())
        {
            m_subSelId.clear();
            m_timelineCtl.SetSubtitleSelection(std::string());
        }
        if (keep != LaneSelection::Motion && (!m_motionSel.Empty() || !m_pendingMotionSel.Empty()))
        {
            m_motionSel.Clear();
            m_pendingMotionSel.Clear();
            m_3dKeyframeIndex = 0;
            m_timelineCtl.SetMotionSelection(MotionClipKind::Zoom, std::string());
        }
        if (keep != LaneSelection::CameraMotion && (!m_camMotionSelId.empty() || !m_pendingCamMotionSelId.empty()))
        {
            m_camMotionSelId.clear();
            m_pendingCamMotionSelId.clear();
            m_timelineCtl.SetCameraMotionSelection(std::string());
        }
        if (keep != LaneSelection::Audio && (!m_audioSelId.empty() || !m_pendingAudioSelId.empty()))
        {
            m_audioSelId.clear();
            m_pendingAudioSelId.clear();
            m_timelineCtl.SetAudioSelection(std::string());
        }
        if (keep != LaneSelection::Visual && (!m_visualSelId.empty() || !m_pendingVisualSelId.empty()))
        {
            m_visualSelId.clear();
            m_pendingVisualSelId.clear();
            m_visualDragging = false;
            m_visualDragHandle = CropDragHandle::None;
            m_timelineCtl.SetVisualSelection(std::string());
        }
        // v0.14: the HTML motion clip selection (a pending one included).
        if (keep != LaneSelection::Html && (!m_htmlSelId.empty() || !m_pendingHtmlSelId.empty()))
        {
            m_htmlSelId.clear();
            m_pendingHtmlSelId.clear();
            m_htmlSelElementId.clear();
            m_htmlDragging = false;
            m_htmlDragHandle = CropDragHandle::None;
            m_timelineCtl.SetHtmlSelection(std::string());
        }
        if (keep != LaneSelection::MainTrack && (!m_selection.empty() || !m_pendingSelection.empty()))
        {
            m_selection.clear();
            m_pendingSelection.clear();
            m_timelineCtl.SetSelection({});
        }
    }

    inline void TimelineEditorWindow::RecomputeMergeBoundaries()
    {
        m_mergeBoundaries = m_timeline ? te_detail::CollectMergeBoundaries(*m_timeline) : std::vector<TimelineEditorMergeBoundary>{};
    }

    inline void TimelineEditorWindow::CommitLiveSpeed()
    {
        if (m_speedCommitTimer) m_speedCommitTimer.Stop();
        if (!m_speedLive) return;
        m_speedLive = false;
        if (m_timeline && m_speedLiveBase && m_timeline != m_speedLiveBase)
        {
            m_history.Push(m_timeline);
            m_dirty = true;
            ScheduleSave();
            SetStatus(TrS("已设置速度"));
        }
        m_speedLiveBase.reset();
        UpdateToolbarState();
    }

    inline void TimelineEditorWindow::ScheduleSave()
    {
        if (m_closingStarted || !m_saveTimer) return;
        m_saveTimer.Stop();
        m_saveTimer.Start();
        // v0.11: every edit can move audio (ripple remaps clips, timing
        // changes the synth onsets), so the analysis follows the save funnel.
        ScheduleAudioAnalysis();
    }

    inline void TimelineEditorWindow::FlushSave()
    {
        if (m_saveTimer) m_saveTimer.Stop();
        if (!m_dirty || !m_timeline) return;
        const ErrorInfo saved = SaveEditTimeline(m_packageDirUtf8, *m_timeline, true);
        if (!saved.Ok())
        {
            SetStatus(TrS("保存 edit_timeline.json 失败：") + saved.message);
            LogError("[timeline-editor] save failed: " + saved.message);
            return;
        }
        m_dirty = false;
        UpdateTitle();
        UpdateStatusBar();
        if (m_host.onTimelineSaved) m_host.onTimelineSaved();
    }

    inline bool TimelineEditorWindow::SaveNow()
    {
        CommitLiveSpeed();
        CommitMotionLive();
        CommitSceneLive();
        CommitSubtitleLive();
        if (m_dirty)
        {
            FlushSave();
            if (!m_dirty) SetStatus(TrS("已保存"));
        }
        else
        {
            SetStatus(TrS("没有需要保存的更改"));
        }
        return !m_dirty;
    }

    inline std::vector<std::string> TimelineEditorWindow::EffectiveSelection() const
    {
        std::vector<std::string> ids;
        if (!m_timeline) return ids;
        for (const auto& id : m_selection)
        {
            if (m_timeline->FindClip(id) && std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
        }
        if (ids.empty())
        {
            if (const EditClip* atPlayhead = m_timeline->ClipAt(m_playhead100ns))
            {
                ids.push_back(atPlayhead->id);
            }
        }
        return ids;
    }

    inline const EditClip* TimelineEditorWindow::ClipForEdit() const noexcept
    {
        if (!m_timeline) return nullptr;
        for (const auto& id : m_selection)
        {
            if (const EditClip* clip = m_timeline->FindClip(id)) return clip;
        }
        return m_timeline->ClipAt(m_playhead100ns);
    }

    inline std::vector<std::string> TimelineEditorWindow::SortedSelectionByStart() const
    {
        std::vector<std::string> ids = EffectiveSelection();
        std::sort(ids.begin(), ids.end(), [this](const std::string& a, const std::string& b)
        {
            const EditClip* ca = m_timeline->FindClip(a);
            const EditClip* cb = m_timeline->FindClip(b);
            if (!ca || !cb) return ca != nullptr;
            if (ca->timelineStart100ns != cb->timelineStart100ns) return ca->timelineStart100ns < cb->timelineStart100ns;
            return ca->id < cb->id;
        });
        return ids;
    }

    inline bool TimelineEditorWindow::ApplyToEachSelected(
        const std::function<Result<EditTimeline>(const EditTimeline&, const std::string&)>& op,
        std::shared_ptr<const EditTimeline>& out, const std::string& failureStatus)
    {
        if (!m_timeline) return false;
        const std::vector<std::string> ids = EffectiveSelection();
        if (ids.empty()) return false;
        std::shared_ptr<const EditTimeline> current = m_timeline;
        for (const auto& id : ids)
        {
            Result<EditTimeline> r = op(*current, id);
            if (!r.Ok())
            {
                if (!failureStatus.empty()) SetStatus(failureStatus + r.error.message);
                return false;
            }
            current = std::make_shared<EditTimeline>(std::move(r.value));
        }
        out = std::move(current);
        return true;
    }

    inline void TimelineEditorWindow::Undo()
    {
        CommitLiveSpeed();
        CommitMotionLive();
        CommitSceneLive();
        CommitSubtitleLive();
        if (!m_history.Undo())
        {
            SetStatus(TrS("没有可撤销的操作"));
            return;
        }
        m_timeline = m_history.Current();
        m_dirty = true;
        AfterTimelineChanged(true);
        ScheduleSave();
        SetStatus(TrS("已撤销"));
    }

    inline void TimelineEditorWindow::Redo()
    {
        CommitLiveSpeed();
        CommitMotionLive();
        CommitSceneLive();
        CommitSubtitleLive();
        if (!m_history.Redo())
        {
            SetStatus(TrS("没有可重做的操作"));
            return;
        }
        m_timeline = m_history.Current();
        m_dirty = true;
        AfterTimelineChanged(true);
        ScheduleSave();
        SetStatus(TrS("已重做"));
    }

    inline std::string TimelineEditorWindow::SelectedClipId() const
    {
        for (const auto& id : m_selection)
        {
            if (!m_timeline || m_timeline->FindClip(id)) return id;
        }
        if (m_timeline)
        {
            if (const EditClip* atPlayhead = m_timeline->ClipAt(m_playhead100ns)) return atPlayhead->id;
        }
        return {};
    }

    inline void TimelineEditorWindow::SelectClipIds(std::vector<std::string> ids)
    {
        m_selection.clear();
        for (const auto& id : ids)
        {
            if (m_timeline && m_timeline->FindClip(id) && std::find(m_selection.begin(), m_selection.end(), id) == m_selection.end())
            {
                m_selection.push_back(id);
            }
        }
        m_timelineCtl.SetSelection(m_selection);
        UpdateSelectionUi();
        UpdateInspector();
        UpdateToolbarState();
    }
// ---- from te_defs_B2.inc ----

    // =======================================================================
    // TimelineEditorWindow — transport / edits / timeline callbacks
    // =======================================================================

    inline int64_t TimelineEditorWindow::FrameStep100ns() const noexcept
    {
        const EditMediaSource* source = m_timeline ? m_timeline->PrimaryScreenSource() : nullptr;
        double fps = 30.0;
        if (source && source->fps > 1.0 && source->fps < 1000.0) fps = source->fps;
        const int64_t step = te::TeSecTo100(1.0 / fps);
        return step > 0 ? step : 333333;
    }

    inline void TimelineEditorWindow::SetPlayhead100ns(int64_t t)
    {
        if (t < 0) t = 0;
        const int64_t dur = Duration100ns();
        if (dur > 0 && t > dur) t = dur;
        m_playhead100ns = t;
        m_timelineCtl.SetPlayhead(t);
        UpdateTimeDisplay();
        RequestPreviewFrame(t, false);
    }

    inline void TimelineEditorWindow::StepPlayhead(int64_t delta100ns)
    {
        SetPlayhead100ns(m_playhead100ns + delta100ns);
        m_timelineCtl.ScrollToPlayhead();
    }

    inline void TimelineEditorWindow::SetPlaying(bool playing)
    {
        if (playing) StartPlayback();
        else StopPlayback();
    }

    inline void TimelineEditorWindow::StartPlayback()
    {
        if (!m_timeline || m_timeline->clips.empty())
        {
            SetStatus(TrS("时间线为空，无法播放"));
            return;
        }
        if (m_playhead100ns >= Duration100ns()) SetPlayhead100ns(0);
        CommitLiveSpeed();
        m_playing = true;
        m_playStartClock = std::chrono::steady_clock::now();
        m_playStart100ns = m_playhead100ns;
        if (m_playTimer) m_playTimer.Start();
        // v0.11: the audio thread renders the export mix from the playhead and
        // becomes the master clock while it reports a position.
        AudioPreviewPlay();
        UpdateToolbarState();
    }

    inline void TimelineEditorWindow::StopPlayback()
    {
        if (!m_playing) return;
        m_playing = false;
        if (m_playTimer) m_playTimer.Stop();
        AudioPreviewStop();
        UpdateToolbarState();
        RequestPreviewFrame(m_playhead100ns, false);
    }

    inline void TimelineEditorWindow::OnPlaybackTick()
    {
        if (!m_playing) return;
        int64_t t = -1;
        // Audio master clock: valid only for the current play generation.
        {
            const uint32_t g1 = m_audioPlayedGen.load();
            const int64_t pos = m_audioPlayed100ns.load();
            const uint32_t g2 = m_audioPlayedGen.load();
            if (g1 == g2 && g1 != 0 && g1 == m_audioPlayGen.load() && pos >= 0) t = pos;
        }
        if (t < 0)
        {
            const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - m_playStartClock).count();
            t = m_playStart100ns + elapsedNs / 100;
        }
        const int64_t dur = Duration100ns();
        if (t >= dur)
        {
            m_playhead100ns = dur;
            m_timelineCtl.SetPlayhead(dur);
            UpdateTimeDisplay();
            StopPlayback();
            // A voice-over take that reached the end of the timeline is placed.
            if (m_voJob && m_voPlaybackStarted) FinishVoiceover(true);
            return;
        }
        m_playhead100ns = t;
        m_timelineCtl.SetPlayhead(t);
        // Follow the playhead only once it leaves the visible range.
        try
        {
            const double width = m_timelineCtl.Root().ActualWidth();
            const double x = (te::Te100ToSec(t) - m_timelineCtl.ScrollSec()) * m_timelineCtl.Zoom();
            if (width > 0 && (x < 0.0 || x > width - 24.0)) m_timelineCtl.ScrollToPlayhead();
        }
        catch (...) {}
        UpdateTimeDisplay();
        RequestPreviewFrame(t, false);
    }

    inline bool TimelineEditorWindow::SplitAtPlayhead()
    {
        if (!m_timeline) return false;
        const EditClip* clip = m_timeline->ClipAt(m_playhead100ns);
        if (!clip)
        {
            SetStatus(TrS("播放头不在片段内，无法分割"));
            return false;
        }
        if (m_playhead100ns <= clip->timelineStart100ns || m_playhead100ns >= clip->TimelineEnd100ns())
        {
            SetStatus(TrS("播放头位于片段边界，无法分割"));
            return false;
        }
        return SplitClipAt(clip->id, m_playhead100ns);
    }

    inline bool TimelineEditorWindow::SplitClipAt(const std::string& clipId, int64_t t)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = SplitClip(*m_timeline, clipId, t);
        if (!r.Ok())
        {
            SetStatus(TrS("分割失败：") + r.error.message);
            return false;
        }
        std::string rightId;
        for (const EditClip& c : r.value.clips)
        {
            if (c.timelineStart100ns == t && c.kind == EditClipKind::Media)
            {
                rightId = c.id;
                break;
            }
        }
        m_pendingSelection.clear();
        if (!rightId.empty()) m_pendingSelection.push_back(rightId);
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已分割片段"));
        return true;
    }

    inline bool TimelineEditorWindow::RippleTrimAtPlayhead(EditTrimSide side)
    {
        if (!m_timeline) return false;
        const EditClip* clip = m_timeline->ClipAt(m_playhead100ns);
        if (!clip)
        {
            SetStatus(TrS("播放头不在片段内，无法修剪"));
            return false;
        }
        Result<EditTimeline> r = RippleTrimClip(*m_timeline, clip->id, side, m_playhead100ns);
        if (!r.Ok())
        {
            SetStatus(TrS("修剪失败：") + r.error.message);
            return false;
        }
        const int64_t dur = r.value.Duration100ns();
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true,
            side == EditTrimSide::Before ? TrS("已修剪播放头之前的内容") : TrS("已修剪播放头之后的内容"));
        if (m_playhead100ns > dur) SetPlayhead100ns(dur);
        if (side == EditTrimSide::Before && clip->timelineStart100ns < m_playhead100ns) SetPlayhead100ns(clip->timelineStart100ns);
        return true;
    }

    inline bool TimelineEditorWindow::SetSpeedSelected(double speed)
    {
        if (!m_timeline) return false;
        std::shared_ptr<const EditTimeline> next;
        if (!ApplyToEachSelected([speed](const EditTimeline& tl, const std::string& id) { return SetClipSpeed(tl, id, speed); },
                next, TrS("设置速度失败：")))
        {
            return next == nullptr ? false : true;
        }
        ApplyTimeline(std::move(next), true, TrS("已设置片段速度"));
        return true;
    }

    inline bool TimelineEditorWindow::DeleteSelected()
    {
        if (!m_timeline) return false;
        std::vector<std::string> ids = SortedSelectionByStart();
        if (ids.empty())
        {
            SetStatus(TrS("没有可删除的片段"));
            return false;
        }
        // Delete from the end so earlier ripple deletes never shift later targets.
        std::reverse(ids.begin(), ids.end());
        std::shared_ptr<const EditTimeline> current = m_timeline;
        for (const auto& id : ids)
        {
            Result<EditTimeline> r = RippleDeleteClip(*current, id);
            if (!r.Ok())
            {
                SetStatus(TrS("删除失败：") + r.error.message);
                return false;
            }
            current = std::make_shared<EditTimeline>(std::move(r.value));
        }
        m_pendingSelection.clear();
        m_selection.clear();
        ApplyTimeline(std::move(current), true, ids.size() == 1 ? TrS("已删除片段（后续前移）") : TrS("已删除所选片段（后续前移）"));
        return true;
    }

    inline bool TimelineEditorWindow::MergeBoundary(int index)
    {
        if (!m_timeline || index < 0 || index >= static_cast<int>(m_mergeBoundaries.size())) return false;
        const TimelineEditorMergeBoundary& b = m_mergeBoundaries[static_cast<size_t>(index)];
        Result<EditTimeline> r = MergeClips(*m_timeline, b.firstId, b.secondId);
        if (!r.Ok())
        {
            SetStatus(TrS("合并失败：") + r.error.message);
            return false;
        }
        m_pendingSelection.clear();
        m_pendingSelection.push_back(b.firstId);
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已合并相邻同源片段"));
        return true;
    }

    inline int TimelineEditorWindow::MergeAllAdjacent()
    {
        if (!m_timeline) return 0;
        size_t merged = 0;
        Result<EditTimeline> r = MergeAllAdjacentClips(*m_timeline, &merged);
        if (!r.Ok())
        {
            SetStatus(TrS("合并失败：") + r.error.message);
            return 0;
        }
        if (merged == 0)
        {
            SetStatus(TrS("没有可合并的相邻同源片段"));
            return 0;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true,
            (TrS("已合并 ") + std::to_string(merged) + TrS(" 处相邻片段")).c_str());
        return static_cast<int>(merged);
    }

    inline bool TimelineEditorWindow::InsertFreezeAtPlayhead(double seconds)
    {
        if (!m_timeline) return false;
        const EditClip* clip = m_timeline->ClipAt(m_playhead100ns);
        if (!clip || clip->kind != EditClipKind::Media)
        {
            SetStatus(TrS("播放头需要位于媒体片段内才能插入冻结帧"));
            return false;
        }
        const int64_t dur = std::max<int64_t>(te::TeSecTo100(seconds), 1);
        Result<EditTimeline> r = InsertFreezeFrame(*m_timeline, clip->id, m_playhead100ns, dur);
        if (!r.Ok())
        {
            SetStatus(TrS("插入冻结帧失败：") + r.error.message);
            return false;
        }
        m_pendingSelection.clear();
        for (const EditClip& c : r.value.clips)
        {
            if (c.kind == EditClipKind::Freeze && c.timelineStart100ns == m_playhead100ns)
            {
                m_pendingSelection.push_back(c.id);
                break;
            }
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已插入冻结帧"));
        return true;
    }

    inline bool TimelineEditorWindow::InsertBlackAtPlayhead(double seconds)
    {
        if (!m_timeline) return false;
        const int64_t dur = std::max<int64_t>(te::TeSecTo100(seconds), 1);
        Result<EditTimeline> r = InsertBlack(*m_timeline, m_playhead100ns, dur);
        if (!r.Ok())
        {
            SetStatus(TrS("插入黑场失败：") + r.error.message);
            return false;
        }
        m_pendingSelection.clear();
        for (const EditClip& c : r.value.clips)
        {
            if (c.kind == EditClipKind::Black && c.timelineStart100ns == m_playhead100ns)
            {
                m_pendingSelection.push_back(c.id);
                break;
            }
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已插入黑场"));
        return true;
    }

    inline bool TimelineEditorWindow::ToggleMarkerAtPlayhead()
    {
        return ToggleMarkerAt(m_playhead100ns);
    }

    inline bool TimelineEditorWindow::ToggleMarkerAt(int64_t t)
    {
        if (!m_timeline) return false;
        const int64_t tolerance = te::TeSecTo100(0.5);
        for (const EditMarker& m : m_timeline->markers)
        {
            const int64_t dist = m.timeline100ns > t ? m.timeline100ns - t : t - m.timeline100ns;
            if (dist <= tolerance) return RemoveMarker(m.id);
        }
        Result<EditTimeline> r = AddMarker(*m_timeline, t, TrS("标记 ") + std::to_string(m_timeline->markers.size() + 1));
        if (!r.Ok())
        {
            SetStatus(TrS("添加标记失败：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已添加标记"));
        return true;
    }

    inline bool TimelineEditorWindow::RemoveMarker(const std::string& markerId)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = mortalsc::RemoveMarker(*m_timeline, markerId);   // core op (not the member)
        if (!r.Ok())
        {
            SetStatus(TrS("移除标记失败：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已移除标记"));
        return true;
    }

    inline void TimelineEditorWindow::OnTimelinePlayheadChanged(int64_t t)
    {
        m_playhead100ns = t;
        UpdateTimeDisplay();
        RequestPreviewFrame(t, false);
    }

    inline void TimelineEditorWindow::OnTimelineHover(int64_t t)
    {
        if (t < 0)
        {
            if (m_hover100ns >= 0)
            {
                m_hover100ns = -1;
                RequestPreviewFrame(m_playhead100ns, false);
            }
            return;
        }
        m_hover100ns = t;
        RequestHoverFrame(t);
    }

    inline void TimelineEditorWindow::OnTimelineSelectionChanged(const std::vector<std::string>& ids)
    {
        m_selection = ids;
        // A main-track clip selection replaces the motion selection (the
        // inspector shows one of the two). Clearing the main selection from
        // SelectMotionClip arrives here as an empty list and keeps the motion clip.
        if (!ids.empty() && !m_motionSel.Empty())
        {
            m_motionSel.Clear();
            m_3dKeyframeIndex = 0;
            m_timelineCtl.SetMotionSelection(MotionClipKind::Zoom, std::string());
        }
        if (!ids.empty() && !m_camMotionSelId.empty())
        {
            m_camMotionSelId.clear();
            m_timelineCtl.SetCameraMotionSelection(std::string());
        }
        if (!ids.empty() && !m_audioSelId.empty())
        {
            m_audioSelId.clear();
            m_timelineCtl.SetAudioSelection(std::string());
        }
        // v0.12: a main-track selection also replaces the visual clip selection.
        if (!ids.empty() && !m_visualSelId.empty())
        {
            m_visualSelId.clear();
            m_timelineCtl.SetVisualSelection(std::string());
        }
        // v0.13: a main-track selection also replaces the subtitle cue selection.
        if (!ids.empty() && !m_subSelId.empty())
        {
            ClearSubtitleSelection();
        }
        // v0.14: ... and the HTML motion clip selection (element selection included).
        if (!ids.empty() && (!m_htmlSelId.empty() || !m_pendingHtmlSelId.empty()))
        {
            m_htmlSelId.clear();
            m_pendingHtmlSelId.clear();
            m_htmlSelElementId.clear();
            m_htmlDragging = false;
            m_htmlDragHandle = CropDragHandle::None;
            m_timelineCtl.SetHtmlSelection(std::string());
        }
        UpdateSelectionUi();
        UpdateSceneOverlays();
        UpdateInspector();
        UpdateToolbarState();
        UpdateFocusBoard();
    }

    inline void TimelineEditorWindow::OnSourceDropped(int64_t at100ns, const TimelineEditorDragPayload& payload)
    {
        if (!m_timeline || payload.sourceId.empty()) return;
        const int64_t at = at100ns < 0 ? m_playhead100ns : at100ns;
        Result<EditTimeline> r = InsertClipFromSource(*m_timeline, payload.sourceId, at,
            payload.sourceIn100ns, payload.sourceOut100ns);
        if (!r.Ok())
        {
            SetStatus(TrS("插入失败：") + r.error.message);
            return;
        }
        m_pendingSelection.clear();
        for (const EditClip& c : r.value.clips)
        {
            if (c.sourceId == payload.sourceId && c.timelineStart100ns == at)
            {
                m_pendingSelection.push_back(c.id);
                break;
            }
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已从媒体区插入片段"));
        SetPlayhead100ns(at);
    }

    inline void TimelineEditorWindow::InsertSourceAtPlayhead(const std::string& sourceId)
    {
        if (sourceId.empty()) return;
        TimelineEditorDragPayload payload;
        payload.sourceId = sourceId;
        auto it = m_ranges.find(sourceId);
        if (it != m_ranges.end() && it->second.touched)
        {
            const EditMediaSource* source = m_timeline ? m_timeline->FindSource(sourceId) : nullptr;
            const double srcDurSec = source ? te::Te100ToSec(source->duration100ns) : 0.0;
            double inSec = te::TeClamp(it->second.inSec, 0.0, std::max(0.0, srcDurSec));
            double outSec = it->second.outSec;
            if (outSec < 0.0 || outSec > srcDurSec) outSec = srcDurSec;
            if (outSec - inSec < 0.05)
            {
                inSec = 0.0;
                outSec = srcDurSec;
            }
            payload.sourceIn100ns = te::TeSecTo100(inSec);
            payload.sourceOut100ns = outSec >= srcDurSec ? -1 : te::TeSecTo100(outSec);
        }
        OnSourceDropped(m_playhead100ns, payload);
    }

    inline void TimelineEditorWindow::OnViewChanged(double zoom, double scrollSec)
    {
        (void)scrollSec;
        m_layout.zoomPxPerSec = te::TeClamp(zoom, te::kTeMinZoom, te::kTeMaxZoom);
        UpdateZoomUi();
        SchedulePersistLayout();
    }

    inline void TimelineEditorWindow::SetZoom(double pxPerSec)
    {
        m_timelineCtl.SetZoom(te::TeClamp(pxPerSec, te::kTeMinZoom, te::kTeMaxZoom));
        UpdateZoomUi();
        SchedulePersistLayout();
    }

    inline void TimelineEditorWindow::ZoomToFit()
    {
        m_timelineCtl.Fit();
        UpdateZoomUi();
        SchedulePersistLayout();
    }
// ---- from te_defs_B3.inc ----

    // =======================================================================
    // TimelineEditorWindow — background edits / shutdown / dialogs
    // =======================================================================

    inline void TimelineEditorWindow::RunBackgroundEdit(std::shared_ptr<BgEditJob> job)
    {
        if (!job) return;
        if (m_bgRunning.load())
        {
            SetStatus(TrS("上一个后台任务尚未完成，请稍候"));
            return;
        }
        if (m_bgThread.joinable() && m_bgThread.get_id() != std::this_thread::get_id()) m_bgThread.join();
        job->generation = m_bgGen.fetch_add(1) + 1;
        job->done.store(false);
        job->cancel.store(false);
        m_bgJob = job;
        m_bgRunning.store(true);
        SetStatus(job->title + "…");
        UpdateToolbarState();
        auto alive = m_alive;
        std::weak_ptr<TimelineEditorWindow> weak = weak_from_this();
        auto dq = m_dq;
        std::shared_ptr<BgEditJob> j = job;
        m_bgThread = std::thread([alive, weak, dq, j]()
        {
            bool ok = false;
            try
            {
                ok = static_cast<bool>(j->work) && j->work(*j);
                if (!ok && j->error.empty()) j->error = TrS("未知错误");
            }
            catch (const std::exception& ex)
            {
                j->error = ex.what();
                ok = false;
            }
            catch (...)
            {
                j->error = TrS("未知错误");
                ok = false;
            }
            j->done.store(true);
            if (dq)
            {
                dq.TryEnqueue([alive, weak, j]()
                {
                    auto self = weak.lock();
                    if (!self || !alive->alive.load() || self->m_closed) return;
                    self->OnBgEditFinished(j->generation);
                });
            }
        });
    }

    inline void TimelineEditorWindow::OnBgEditFinished(uint64_t generation)
    {
        std::shared_ptr<BgEditJob> job = m_bgJob;
        if (!job || job->generation != generation) return;
        m_bgRunning.store(false);
        m_bgJob.reset();
        UpdateToolbarState();
        if (job->timeline)
        {
            m_pendingSelection.clear();
            m_pendingMotionSel.Clear();
            m_pendingAudioSelId.clear();
            if (!job->clipIdToSelect.empty()) m_pendingSelection.push_back(job->clipIdToSelect);
            if (!job->motionIdToSelect.empty()) m_pendingMotionSel.Set(job->motionKind, job->motionIdToSelect);
            if (!job->audioClipIdToSelect.empty()) m_pendingAudioSelId = job->audioClipIdToSelect;
            ApplyTimeline(job->timeline, true, job->successMessage.c_str());
            if (!job->clipIdToSelect.empty() && m_timeline)
            {
                if (const EditClip* clip = m_timeline->FindClip(job->clipIdToSelect))
                {
                    SetPlayhead100ns(clip->timelineStart100ns);
                    m_timelineCtl.ScrollToPlayhead();
                }
            }
            if (!job->audioClipIdToSelect.empty() && m_timeline)
            {
                if (const AudioClip* clip = m_timeline->audio.FindClip(job->audioClipIdToSelect))
                {
                    SetPlayhead100ns(clip->start100ns);
                    m_timelineCtl.ScrollToPlayhead();
                }
            }
            return;
        }
        const std::string error = job->failurePrefix + (job->error.empty() ? std::string(TrS("未知错误")) : job->error);
        SetStatus(error);
        LogWarn("[timeline-editor] background edit failed: " + error);
    }

    inline void TimelineEditorWindow::StartImportDialog(ImportMediaMode mode)
    {
        if (m_host.automation) return;
        std::wstring path;
        if (!te::TePickMediaFileDialog(m_hwnd, mode == ImportMediaMode::Copy ? TrSource(L"复制导入媒体") : TrSource(L"引用导入媒体"), L"", path)) return;
        ImportMediaPath(WideToUtf8(path), mode);
    }

    inline bool TimelineEditorWindow::ImportMediaPath(const std::string& pathUtf8, ImportMediaMode mode)
    {
        if (pathUtf8.empty() || !m_timeline) return false;
        if (m_bgRunning.load())
        {
            SetStatus(TrS("上一个后台任务尚未完成，请稍候"));
            return false;
        }
        auto job = std::make_shared<BgEditJob>();
        const bool copy = mode == ImportMediaMode::Copy;
        job->title = copy ? TrS("正在复制并导入媒体") : TrS("正在引用导入媒体");
        job->successMessage = copy ? TrS("已复制导入媒体并插入时间线") : TrS("已引用导入媒体并插入时间线");
        job->failurePrefix = TrS("导入失败：");
        std::shared_ptr<const EditTimeline> base = m_timeline;
        const std::string packageDir = m_packageDirUtf8;
        const std::string mediaPath = pathUtf8;
        const int64_t at = m_playhead100ns;
        job->work = [base, packageDir, mediaPath, mode, at, copy](BgEditJob& j) -> bool
        {
            ImportMediaRequest request;
            request.packageDirUtf8 = packageDir;
            request.mediaPathUtf8 = mediaPath;
            request.mode = mode;
            request.atTimeline100ns = at;
            Result<ImportMediaOutcome> r = ImportMedia(*base, request, &j.cancel);
            if (!r.Ok())
            {
                j.error = r.error.message;
                return false;
            }
            j.clipIdToSelect = r.value.clipId;
            j.copied = r.value.copied;
            j.storedPathUtf8 = r.value.storedPathUtf8;
            j.timeline = std::make_shared<EditTimeline>(std::move(r.value.timeline));
            (void)copy;
            return true;
        };
        RunBackgroundEdit(job);
        return !m_bgRunning.load() ? false : true;
    }

    inline void TimelineEditorWindow::StartRelinkDialog(const std::string& sourceId)
    {
        if (m_host.automation || !m_timeline) return;
        const EditMediaSource* source = m_timeline->FindSource(sourceId);
        if (!source) return;
        std::wstring initialDir;
        if (Result<std::string> resolved = ResolveEditSourcePathUtf8(*source, m_packageDirUtf8); resolved.Ok())
        {
            initialDir = Utf8ToWide(te_detail::ParentDirOf(resolved.value));
        }
        std::wstring path;
        if (!te::TePickMediaFileDialog(m_hwnd, TrSource(L"重新链接媒体文件"), initialDir, path)) return;
        RelinkSourcePath(sourceId, WideToUtf8(path));
    }

    inline bool TimelineEditorWindow::RelinkSourcePath(const std::string& sourceId, const std::string& pathUtf8)
    {
        if (sourceId.empty() || pathUtf8.empty() || !m_timeline) return false;
        if (m_bgRunning.load())
        {
            SetStatus(TrS("上一个后台任务尚未完成，请稍候"));
            return false;
        }
        auto job = std::make_shared<BgEditJob>();
        job->title = TrS("正在重新链接媒体");
        job->successMessage = TrS("已重新链接媒体源");
        job->failurePrefix = TrS("重新链接失败：");
        std::shared_ptr<const EditTimeline> base = m_timeline;
        const std::string packageDir = m_packageDirUtf8;
        const std::string mediaPath = pathUtf8;
        const std::string id = sourceId;
        job->work = [base, packageDir, mediaPath, id](BgEditJob& j) -> bool
        {
            Result<EditTimeline> r = RelinkSource(*base, id, mediaPath, packageDir, &j.cancel);
            if (!r.Ok())
            {
                j.error = r.error.message;
                return false;
            }
            j.timeline = std::make_shared<EditTimeline>(std::move(r.value));
            return true;
        };
        RunBackgroundEdit(job);
        return true;
    }

    inline void TimelineEditorWindow::BeginShutdown(bool force)
    {
        (void)force;
        if (m_closingStarted) return;
        m_closingStarted = true;
        m_timelineCtl.Detach();
        UnhookAppWindowEvents();
        StopPlayback();
        CommitLiveSpeed();
        CommitMotionLive();
        CommitSceneLive();
        CommitSubtitleLive();
        CancelSubtitleBackgroundJob(true);
        // v0.15: stop the bridge, cancel in-flight tool calls, join the round thread.
        ShutdownAssistant();
        if (m_dirty) FlushSave();
        PersistLayout();
        if (m_saveTimer) m_saveTimer.Stop();
        if (m_layoutTimer) m_layoutTimer.Stop();
        if (m_speedCommitTimer) m_speedCommitTimer.Stop();
        if (m_motionCommitTimer) m_motionCommitTimer.Stop();
        if (m_sceneCommitTimer) m_sceneCommitTimer.Stop();
        // v0.11 audio: discard a running voice-over, cancel the analysis and
        // the .m4a export, then join the preview thread.
        if (m_audioAnalysisTimer) m_audioAnalysisTimer.Stop();
        ShutdownAudio();
        if (m_subCommitTimer) m_subCommitTimer.Stop();
        // v0.14: idle pre-render scheduler off; cancel the chunk being rendered
        // and wait briefly for the low-priority worker before the preview joins.
        StopPrerenderScheduler(true);
        // Background edit: cooperative cancel + bounded wait on the worker's own
        // `done` flag (the UI thread cannot pump the completion callback here).
        if (m_bgJob)
        {
            m_bgJob->cancel.store(true);
            for (int i = 0; i < 150 && !m_bgJob->done.load(); ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        if (m_bgThread.joinable() && m_bgThread.get_id() != std::this_thread::get_id())
        {
            if (!m_bgJob || m_bgJob->done.load()) m_bgThread.join();
            else m_bgThread.detach();
        }
        m_bgRunning.store(false);
        m_bgJob.reset();
        CancelExportInternal(true);
        StopPreviewWorker();
        CancelVisualRequests();
    }

    inline void TimelineEditorWindow::Close(bool force)
    {
        if (m_closed) return;
        bool cancel = false;
        OnClosing(force, cancel);
        if (cancel) return;
        BeginShutdown(force);
        try
        {
            m_window.Close();
        }
        catch (...) {}
    }

    inline void TimelineEditorWindow::OnClosing(bool force, bool& cancel)
    {
        if (m_closingStarted) return;
        CommitLiveSpeed();
        CommitMotionLive();
        CommitSceneLive();
        if (!force && !m_host.automation && m_exportState == ExportState::Running)
        {
            cancel = true;
            std::weak_ptr<TimelineEditorWindow> weak = weak_from_this();
            ShowConfirm(TrSource(L"导出仍在进行"), TrSource(L"关闭剪辑台会取消当前导出并删除未完成的文件。确定要关闭吗？"),
                [weak]() { auto self = weak.lock(); if (self) self->Close(true); });
            return;
        }
        BeginShutdown(force);
    }

    inline void TimelineEditorWindow::HandleClosed()
    {
        m_closed = true;
        BeginShutdown(true);
        m_alive->alive.store(false);
        m_timelineCtl.Detach();
        try
        {
            if (m_window) m_window.Content(nullptr);
        }
        catch (...) {}
        TimelineEditorHost host = m_host;
        m_host = TimelineEditorHost{};
        if (host.onClosed) host.onClosed();
    }

    inline void TimelineEditorWindow::SetStatus(const std::string& utf8)
    {
        m_statusUtf8 = utf8;
        if (m_statusText) m_statusText.Text(winrt::hstring(Utf8ToWide(utf8)));
    }

    inline void TimelineEditorWindow::SetStatusW(const std::wstring& text)
    {
        SetStatus(WideToUtf8(text));
    }

    inline void TimelineEditorWindow::ShowMessage(const std::wstring& title, const std::wstring& body)
    {
        if (m_host.automation)
        {
            LogInfo("[timeline-editor] message: " + WideToUtf8(title) + " - " + WideToUtf8(body));
            return;
        }
        if (m_dialogOpen || !m_root) return;
        namespace c = te::ctl;
        namespace wf = te::wf;
        if (!m_root.XamlRoot()) return;
        c::ContentDialog dlg;
        dlg.XamlRoot(m_root.XamlRoot());
        dlg.Title(winrt::box_value(winrt::hstring(title)));
        dlg.Content(winrt::box_value(winrt::hstring(body)));
        dlg.CloseButtonText(winrt::hstring(TrSource(L"确定")));
        dlg.DefaultButton(c::ContentDialogButton::Close);
        m_dialogOpen = true;
        auto weak = weak_from_this();
        auto dq = m_dq;
        try
        {
            auto op = dlg.ShowAsync();
            op.Completed([weak, dq, dlg](wf::IAsyncOperation<c::ContentDialogResult> const&, wf::AsyncStatus) mutable
            {
                if (!dq) return;
                dq.TryEnqueue([weak]() { if (auto self = weak.lock()) self->m_dialogOpen = false; });
            });
        }
        catch (const winrt::hresult_error& e)
        {
            m_dialogOpen = false;
            LogError("[timeline-editor] dialog failed: " + WideToUtf8(e.message().c_str()));
        }
        catch (...)
        {
            m_dialogOpen = false;
        }
    }

    inline void TimelineEditorWindow::ShowConfirm(const std::wstring& title, const std::wstring& body, std::function<void()> onConfirm)
    {
        if (m_host.automation)
        {
            LogInfo("[timeline-editor] confirm (automation auto-yes): " + WideToUtf8(title));
            if (onConfirm) onConfirm();
            return;
        }
        if (m_dialogOpen || !m_root || !m_root.XamlRoot())
        {
            return;
        }
        namespace c = te::ctl;
        namespace wf = te::wf;
        c::ContentDialog dlg;
        dlg.XamlRoot(m_root.XamlRoot());
        dlg.Title(winrt::box_value(winrt::hstring(title)));
        dlg.Content(winrt::box_value(winrt::hstring(body)));
        dlg.PrimaryButtonText(winrt::hstring(TrSource(L"确定")));
        dlg.CloseButtonText(winrt::hstring(TrSource(L"取消")));
        dlg.DefaultButton(c::ContentDialogButton::Close);
        m_dialogOpen = true;
        auto weak = weak_from_this();
        auto dq = m_dq;
        try
        {
            auto op = dlg.ShowAsync();
            op.Completed([weak, dq, dlg, onConfirm](wf::IAsyncOperation<c::ContentDialogResult> const& sender, wf::AsyncStatus status) mutable
            {
                bool confirmed = false;
                try
                {
                    confirmed = status == wf::AsyncStatus::Completed && sender.GetResults() == c::ContentDialogResult::Primary;
                }
                catch (...) {}
                auto callback = confirmed ? std::move(onConfirm) : std::function<void()>{};
                if (!dq) return;
                dq.TryEnqueue([weak, callback]() mutable
                {
                    auto self = weak.lock();
                    if (!self) return;
                    self->m_dialogOpen = false;
                    if (callback) callback();
                });
            });
        }
        catch (const winrt::hresult_error& e)
        {
            m_dialogOpen = false;
            LogError("[timeline-editor] confirm dialog failed: " + WideToUtf8(e.message().c_str()));
        }
        catch (...)
        {
            m_dialogOpen = false;
        }
    }

    inline std::string TimelineEditorWindow::VisualStatesUtf8() const
    {
        std::string out;
        for (const auto& visual : m_visuals)
        {
            if (!out.empty()) out += ';';
            out += visual->sourceId;
            out += ":wave=";
            out += te::TeCacheStateKey(visual->waveState);
            out += ",thumb=";
            out += te::TeCacheStateKey(visual->thumbState);
            out += ",file=";
            out += visual->fileExists ? "ok" : "missing";
        }
        return out;
    }
// ---- from te_defs_C.inc ----

    // =======================================================================
    // TimelineEditorWindow — media bin (source list / cards / range preselect)
    //                     + UI refresh (inspector / toolbar / status / export)
    // =======================================================================

    namespace te_detail
    {
        inline bool TeToggleOn(const te::prim::ToggleButton& button) noexcept
        {
            try
            {
                auto value = button.IsChecked();
                return value && value.Value();
            }
            catch (...)
            {
                return false;
            }
        }

        inline void TeSetToggle(const te::prim::ToggleButton& button, bool on)
        {
            if (!button) return;
            if (TeToggleOn(button) != on) button.IsChecked(on);
        }

        // Identity of the source set: ids + paths + external flag.
        inline std::string SourcesKeyOf(const EditTimeline* timeline)
        {
            std::string key;
            if (!timeline) return key;
            for (const EditMediaSource& source : timeline->sources)
            {
                key += source.id;
                key += '\x1f';
                key += source.path;
                key += '\x1f';
                key += source.external ? '1' : '0';
                key += '\x1e';
            }
            return key;
        }

        inline std::wstring SourceMetaText(const EditMediaSource& source)
        {
            std::wstring meta;
            if (source.width > 0 && source.height > 0)
            {
                meta += std::to_wstring(source.width) + L"\u00D7" + std::to_wstring(source.height);
            }
            if (source.fps > 0.0)
            {
                wchar_t buf[32]{};
                swprintf_s(buf, L"%.2g fps", source.fps);
                if (!meta.empty()) meta += L" \u00B7 ";
                meta += buf;
            }
            if (source.duration100ns > 0)
            {
                if (!meta.empty()) meta += L" \u00B7 ";
                meta += te::TeFormatDurationHuman(source.duration100ns);
            }
            meta += source.hasAudio ? TrSource(L" \u00B7 \u6709\u97F3\u9891") : TrSource(L" \u00B7 \u65E0\u97F3\u9891");
            if (source.external) meta += TrSource(L" \u00B7 \u5916\u90E8\u6587\u4EF6");
            return meta;
        }

        // Absolute media path + existence for a source of the current package.
        inline void ResolveSourceVisualPath(const EditMediaSource& source, const std::string& packageDirUtf8,
            std::string& resolvedPathUtf8, bool& fileExists)
        {
            Result<std::string> resolved = ResolveEditSourcePathUtf8(source, packageDirUtf8);
            resolvedPathUtf8.clear();
            fileExists = false;
            if (!resolved.Ok()) return;
            resolvedPathUtf8 = resolved.value;
            std::error_code ec;
            fileExists = std::filesystem::exists(mortalsc::PathFromUtf8(resolvedPathUtf8), ec) && !ec;
        }

        inline std::wstring CacheBadgeText(const wchar_t* prefix, te::TeCacheState state, const std::string& error)
        {
            std::wstring text(prefix);
            const std::wstring label = te::TeCacheStateLabel(state);
            if (state == te::TeCacheState::Ready)
            {
                text += L"\u2713";
            }
            else if (!label.empty())
            {
                text += label;
            }
            if (state == te::TeCacheState::Failed && !error.empty())
            {
                text += L" (";
                std::wstring wide = mortalsc::Utf8ToWide(error);
                if (wide.size() > 40) wide = wide.substr(0, 39) + L"\u2026";
                text += wide;
                text += L")";
            }
            return text;
        }
    } // namespace te_detail

    inline void TimelineEditorWindow::RebuildSourceList()
    {
        const std::string key = te_detail::SourcesKeyOf(m_timeline.get());
        const bool sourcesChanged = key != m_timelineSourcesKey;
        m_timelineSourcesKey = key;
        if (sourcesChanged)
        {
            std::map<std::string, std::shared_ptr<te::TeSourceVisual>> keep;
            std::vector<std::shared_ptr<te::TeSourceVisual>> visuals;
            if (m_timeline)
            {
                for (const EditMediaSource& source : m_timeline->sources)
                {
                    std::shared_ptr<te::TeSourceVisual> visual;
                    auto existing = m_visualById.find(source.id);
                    if (existing != m_visualById.end() && existing->second->pathUtf8 == source.path)
                    {
                        visual = existing->second;
                    }
                    else
                    {
                        if (existing != m_visualById.end())
                        {
                            if (existing->second->waveRequest) existing->second->waveRequest->Cancel();
                            if (existing->second->thumbRequest) existing->second->thumbRequest->Cancel();
                        }
                        visual = std::make_shared<te::TeSourceVisual>();
                        visual->sourceId = source.id;
                        visual->pathUtf8 = source.path;
                    }
                    keep[source.id] = visual;
                    visuals.push_back(visual);
                }
            }
            for (const auto& entry : m_visualById)
            {
                if (keep.find(entry.first) == keep.end())
                {
                    if (entry.second->waveRequest) entry.second->waveRequest->Cancel();
                    if (entry.second->thumbRequest) entry.second->thumbRequest->Cancel();
                }
            }
            m_visualById = std::move(keep);
            m_visuals = std::move(visuals);
        }
        RebuildSourceCards();
        if (sourcesChanged && m_previewThreadRunning.load())
        {
            // New / relinked / removed sources need the preview session rebound.
            RequestPreviewFrame(m_hover100ns >= 0 ? m_hover100ns : m_playhead100ns, true);
        }
    }

    inline void TimelineEditorWindow::RebuildSourceCards()
    {
        namespace x = te::xaml;
        if (!m_binList) return;
        m_binList.Children().Clear();
        m_cardWaveBadge.clear();
        m_cardThumbBadge.clear();
        m_cardMissingBadge.clear();
        const size_t sourceCount = m_timeline ? m_timeline->sources.size() : 0;
        if (m_binEmpty)
        {
            m_binEmpty.Visibility(sourceCount == 0 ? x::Visibility::Visible : x::Visibility::Collapsed);
        }
        if (m_binSummary)
        {
            std::wstring summary;
            if (m_timeline)
            {
                summary = std::to_wstring(sourceCount) + TrSource(L" \u4E2A\u5A92\u4F53\u6E90 \u00B7 ") +
                    std::to_wstring(m_timeline->clips.size()) + TrSource(L" \u4E2A\u7247\u6BB5");
                if (m_timeline->Duration100ns() > 0) summary += L" \u00B7 " + te::TeFormatTimecode(m_timeline->Duration100ns());
            }
            m_binSummary.Text(winrt::hstring(summary));
        }
        if (!m_timeline) return;
        for (const EditMediaSource& source : m_timeline->sources)
        {
            auto it = m_visualById.find(source.id);
            if (it == m_visualById.end()) continue;
            const std::shared_ptr<te::TeSourceVisual>& visual = it->second;
            te_detail::ResolveSourceVisualPath(source, m_packageDirUtf8, visual->resolvedPathUtf8, visual->fileExists);
            m_binList.Children().Append(BuildSourceCard(*visual, source));
        }
        // Cache requests are issued once the badges exist so they can update.
        for (const EditMediaSource& source : m_timeline->sources)
        {
            auto it = m_visualById.find(source.id);
            if (it != m_visualById.end()) EnsureVisualRequests(it->second);
        }
    }

    inline te::xaml::UIElement TimelineEditorWindow::BuildSourceCard(const te::TeSourceVisual& visual, const EditMediaSource& source)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace shp = te::shp;
        namespace m = te::med;
        namespace inp = te::inp;
        namespace wf = te::wf;
        namespace wadt = te::wadt;
        const std::string sourceId = source.id;
        const double srcDurSec = te::Te100ToSec(source.duration100ns);

        c::Border card = te::TeCard(m_theme, 8.0, x::Thickness{ 10, 8, 10, 8 });
        card.Background(m_theme.cardAlt);
        auto body = te::TeStack(c::Orientation::Vertical, 6);

        // Row 1: name + kind / cache badges | drag grip.
        auto head = c::Grid{};
        head.ColumnDefinitions().Append(te::TeColumnStar());
        head.ColumnDefinitions().Append(te::TeColumnAuto());
        auto titleBlock = te::TeStack(c::Orientation::Vertical, 3);
        auto name = te::TeText(m_theme, mortalsc::Utf8ToWide(te_detail::SourceNameUtf8(source)), 12.0);
        name.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        name.TextWrapping(x::TextWrapping::Wrap);
        name.MaxLines(2);
        titleBlock.Children().Append(name);
        auto badges = te::TeStack(c::Orientation::Horizontal, 4);
        badges.Children().Append(te::TeBadge(te_detail::SourceKindLabel(source.kind), m_theme.badgeBg, m_theme.textSecondary));

        auto makeBadge = [&](const m::Brush& foreground) -> std::pair<c::Border, c::TextBlock>
        {
            auto tb = te::TeTextBrush(m_theme, L"", 10.0, foreground);
            c::Border b;
            b.Background(m_theme.badgeBg);
            b.CornerRadius(x::CornerRadius{ 999, 999, 999, 999 });
            b.Padding(x::Thickness{ 7, 1, 7, 2 });
            b.VerticalAlignment(x::VerticalAlignment::Center);
            b.Child(tb);
            return { b, tb };
        };
        auto wave = makeBadge(m_theme.textSecondary);
        badges.Children().Append(wave.first);
        m_cardWaveBadge[sourceId] = wave.second;
        auto thumb = makeBadge(m_theme.textSecondary);
        badges.Children().Append(thumb.first);
        m_cardThumbBadge[sourceId] = thumb.second;

        auto missingTb = te::TeTextBrush(m_theme, L"\u6587\u4EF6\u7F3A\u5931 \u00B7 \u70B9\u51FB\u91CD\u65B0\u94FE\u63A5", 10.0, m_theme.red);
        c::Border missing;
        missing.Background(m_theme.redSubtle);
        missing.CornerRadius(x::CornerRadius{ 999, 999, 999, 999 });
        missing.Padding(x::Thickness{ 7, 1, 7, 2 });
        missing.VerticalAlignment(x::VerticalAlignment::Center);
        missing.Child(missingTb);
        missing.Visibility(x::Visibility::Collapsed);
        missing.Tapped([this, sourceId](wf::IInspectable const&, inp::TappedRoutedEventArgs const& e)
        {
            StartRelinkDialog(sourceId);
            e.Handled(true);
        });
        badges.Children().Append(missing);
        m_cardMissingBadge[sourceId] = missing;
        titleBlock.Children().Append(badges);
        c::Grid::SetColumn(titleBlock, 0);
        head.Children().Append(titleBlock);

        // Drag grip: starts a timeline drag carrying the preselected range.
        c::Border grip;
        grip.Width(28);
        grip.Height(28);
        grip.CornerRadius(x::CornerRadius{ 6, 6, 6, 6 });
        grip.Background(m_theme.badgeBg);
        grip.VerticalAlignment(x::VerticalAlignment::Center);
        auto gripIcon = te::TeIcon(m_theme, L"\uE76F", 13.0, m_theme.textSecondary);
        grip.Child(gripIcon);
        c::ToolTipService::SetToolTip(grip, winrt::box_value(winrt::hstring(
            TrSource(L"\u62D6\u5230\u65F6\u95F4\u7EBF\u63D2\u5165\u6240\u9009\u8303\u56F4\u7684\u7247\u6BB5"))));
        c::Grid::SetColumn(grip, 1);
        head.Children().Append(grip);
        body.Children().Append(head);

        // Row 2: media meta line.
        body.Children().Append(te::TeText(m_theme, te_detail::SourceMetaText(source), 10.5, true));

        // Row 3: range preselect bar (drag on the bar = in..out, double-tap = whole).
        c::Border bar;
        bar.Height(14);
        bar.Background(m_theme.trackBackdropBrush);
        bar.CornerRadius(x::CornerRadius{ 4, 4, 4, 4 });
        bar.Margin(x::Thickness{ 0, 2, 0, 0 });
        c::Canvas barCanvas;
        shp::Rectangle hi;
        hi.Fill(m_theme.accent);
        hi.RadiusX(4);
        hi.RadiusY(4);
        hi.Height(14);
        hi.Width(0);
        barCanvas.Children().Append(hi);
        bar.Child(barCanvas);
        c::ToolTipService::SetToolTip(bar, winrt::box_value(winrt::hstring(
            TrSource(L"\u5728\u6761\u4E0A\u62D6\u52A8\u9884\u9009\u6765\u6E90\u8303\u56F4\uFF1B\u53CC\u51FB\u6062\u590D\u6574\u6BB5"))));
        auto rangeText = te::TeText(m_theme, L"", 10.5, true, true);

        auto updateRange = [bar, hi, rangeText, srcDurSec, sourceId, sourceDuration = source.duration100ns, this]()
        {
            SourceRangeState r;
            auto it = m_ranges.find(sourceId);
            if (it != m_ranges.end()) r = it->second;
            double inSec = r.inSec;
            double outSec = r.outSec < 0.0 ? srcDurSec : r.outSec;
            if (!r.touched)
            {
                inSec = 0.0;
                outSec = srcDurSec;
            }
            if (outSec < inSec) std::swap(inSec, outSec);
            const double width = bar.ActualWidth();
            if (width > 0.0 && srcDurSec > 0.0)
            {
                const double left = te::TeClamp(inSec / srcDurSec, 0.0, 1.0) * width;
                const double right = te::TeClamp(outSec / srcDurSec, 0.0, 1.0) * width;
                c::Canvas::SetLeft(hi, left);
                hi.Width((std::max)(0.0, right - left));
            }
            hi.Opacity(r.touched ? 0.95 : 0.35);
            if (r.touched)
            {
                rangeText.Text(winrt::hstring(TrSource(L"\u8303\u56F4 ") + te::TeFormatTimecode(te::TeSecTo100(inSec)) + L" \u2013 " +
                    te::TeFormatTimecode(te::TeSecTo100(outSec)) + TrSource(L" \u00B7 \u53CC\u51FB\u6761\u6062\u590D\u6574\u6BB5")));
            }
            else
            {
                rangeText.Text(winrt::hstring(TrSource(L"\u5168\u6BB5 ") + te::TeFormatTimecode(sourceDuration) +
                    TrSource(L" \u00B7 \u5728\u6761\u4E0A\u62D6\u52A8\u53EF\u9884\u9009\u8303\u56F4")));
            }
        };
        auto secAt = [bar, srcDurSec](inp::PointerRoutedEventArgs const& e) -> double
        {
            const double width = bar.ActualWidth();
            if (width <= 0.0 || srcDurSec <= 0.0) return 0.0;
            return te::TeClamp(e.GetCurrentPoint(bar).Position().X / width * srcDurSec, 0.0, srcDurSec);
        };
        auto dragging = std::make_shared<bool>(false);
        bar.PointerPressed([this, bar, updateRange, secAt, sourceId, dragging](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (!e.GetCurrentPoint(bar).Properties().IsLeftButtonPressed()) return;
            const double sec = secAt(e);
            SourceRangeState& r = m_ranges[sourceId];
            r.inSec = sec;
            r.outSec = sec;
            r.touched = true;
            *dragging = true;
            try { bar.CapturePointer(e.Pointer()); } catch (...) {}
            updateRange();
            e.Handled(true);
        });
        bar.PointerMoved([this, updateRange, secAt, sourceId, dragging](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (!*dragging) return;
            m_ranges[sourceId].outSec = secAt(e);
            updateRange();
            e.Handled(true);
        });
        auto finishDrag = [bar, dragging](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (!*dragging) return;
            *dragging = false;
            try { bar.ReleasePointerCapture(e.Pointer()); } catch (...) {}
            e.Handled(true);
        };
        bar.PointerReleased(finishDrag);
        bar.PointerCanceled(finishDrag);
        bar.PointerCaptureLost([dragging](wf::IInspectable const&, inp::PointerRoutedEventArgs const&) { *dragging = false; });
        bar.DoubleTapped([this, updateRange, sourceId](wf::IInspectable const&, inp::DoubleTappedRoutedEventArgs const& e)
        {
            m_ranges[sourceId] = SourceRangeState{};
            updateRange();
            e.Handled(true);
        });
        bar.SizeChanged([updateRange](wf::IInspectable const&, x::SizeChangedEventArgs const&) { updateRange(); });
        // Paint once now (the bar has no size yet; SizeChanged repaints).
        hi.Opacity(0.35);
        updateRange();
        body.Children().Append(bar);
        body.Children().Append(rangeText);

        // Row 4: insert at playhead.
        auto insertBtn = te::TeButton(m_theme, L"\u63D2\u5165\u5230\u64AD\u653E\u5934", m_theme.ghostStyle, 11.0);
        insertBtn.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        insertBtn.Click([this, sourceId](wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            InsertSourceAtPlayhead(sourceId);
            FocusRoot();
        });
        body.Children().Append(insertBtn);

        // Name tap: select every clip of this source.
        name.Tapped([this, sourceId](wf::IInspectable const&, inp::TappedRoutedEventArgs const& e)
        {
            std::vector<std::string> ids;
            if (m_timeline)
            {
                for (const EditClip& clip : m_timeline->clips)
                {
                    if (clip.sourceId == sourceId) ids.push_back(clip.id);
                }
            }
            if (!ids.empty())
            {
                SelectClipIds(ids);
                SetStatus(TrS("\u5DF2\u9009\u4E2D\u8BE5\u5A92\u4F53\u6E90\u7684\u5168\u90E8\u7247\u6BB5"));
            }
            e.Handled(true);
        });

        grip.PointerPressed([this, grip, srcDurSec, sourceId](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto pt = e.GetCurrentPoint(grip);
            if (!pt.Properties().IsLeftButtonPressed()) return;
            SourceRangeState r;
            auto it = m_ranges.find(sourceId);
            if (it != m_ranges.end()) r = it->second;
            double inSec = r.inSec;
            double outSec = r.outSec < 0.0 ? srcDurSec : r.outSec;
            if (r.touched && outSec < inSec) std::swap(inSec, outSec);
            m_dragPayload = TimelineEditorDragPayload{};
            m_dragPayload.sourceId = sourceId;
            m_dragPayload.sourceIn100ns = r.touched ? te::TeSecTo100(inSec) : 0;
            m_dragPayload.sourceOut100ns = (r.touched && outSec < srcDurSec) ? te::TeSecTo100(outSec) : -1;
            m_timelineCtl.SetDragPayload(&m_dragPayload);
            auto weak = weak_from_this();
            auto alive = m_alive;
            auto dq = m_dq;
            try
            {
                auto op = grip.StartDragAsync(pt);
                op.Completed([weak, alive, dq](wf::IAsyncOperation<wadt::DataPackageOperation> const&, wf::AsyncStatus)
                {
                    if (!dq) return;
                    dq.TryEnqueue([weak, alive]()
                    {
                        auto self = weak.lock();
                        if (!self || !alive->alive.load() || self->m_closed) return;
                        self->m_timelineCtl.SetDragPayload(nullptr);
                        self->m_timelineCtl.SetInsertGhost(-1, 0);
                    });
                });
            }
            catch (...)
            {
                m_timelineCtl.SetDragPayload(nullptr);
            }
            e.Handled(true);
        });
        grip.DragStarting([this](wf::IInspectable const&, x::DragStartingEventArgs const& e)
        {
            e.AllowedOperations(wadt::DataPackageOperation::Copy);
            e.Data().SetText(winrt::hstring(te::TeEncodeDragPayload(
                m_dragPayload.sourceId, m_dragPayload.sourceIn100ns, m_dragPayload.sourceOut100ns)));
            try
            {
                e.Data().Properties().Title(winrt::hstring(TrSource(L"\u63D2\u5165\u5A92\u4F53\u7247\u6BB5")));
            }
            catch (...) {}
        });

        card.Child(body);
        auto visIt = m_visualById.find(sourceId);
        if (visIt != m_visualById.end()) UpdateSourceCardBadges(visIt->second);
        return card;
    }

    inline void TimelineEditorWindow::RefreshTimelineControl()
    {
        if (m_timeline)
        {
            m_timelineCtl.SetSnapTimes(te_detail::CollectSnapTimes(*m_timeline, m_playhead100ns));
        }
        m_timelineCtl.Refresh();
        UpdateZoomUi();
    }

    inline void TimelineEditorWindow::UpdateSelectionUi()
    {
        UpdateInspector();
        UpdateToolbarState();
        if (m_exportPanelVisible) UpdateExportPanelUi();
    }

    inline void TimelineEditorWindow::UpdateInspector()
    {
        if (m_closed || m_closingStarted) return;
        struct UiGuard
        {
            bool& flag;
            bool previous;
            explicit UiGuard(bool& f) : flag(f), previous(f) { flag = true; }
            ~UiGuard() { flag = previous; }   // nested refreshes keep the outer guard
        } guard(m_updatingUi);

        const EditClip* clip = ClipForEdit();
        const EditMediaSource* source = (clip && m_timeline) ? m_timeline->FindSource(clip->sourceId) : nullptr;
        if (m_clipInfoText)
        {
            std::wstring info;
            if (!m_timeline || m_timeline->clips.empty())
            {
                info = TrSource(L"\u65F6\u95F4\u7EBF\u8FD8\u6CA1\u6709\u7247\u6BB5\u3002\n\u4F7F\u7528\u5A92\u4F53\u533A\u7684\u300C\u590D\u5236\u5BFC\u5165 / \u5F15\u7528\u5BFC\u5165\u300D\u6DFB\u52A0\u5A92\u4F53\u3002");
            }
            else if (!clip)
            {
                info = TrSource(L"\u672A\u9009\u62E9\u7247\u6BB5\u3002\n\u70B9\u51FB\u65F6\u95F4\u7EBF\u4E2D\u7684\u7247\u6BB5\uFF0C\u6216\u628A\u64AD\u653E\u5934\u79FB\u5230\u7247\u6BB5\u5185\u3002");
            }
            else
            {
                info = te_detail::ClipKindLabel(clip->kind);
                if (clip->kind == EditClipKind::Media)
                {
                    info += L" \u00B7 ";
                    info += source ? mortalsc::Utf8ToWide(te_detail::SourceNameUtf8(*source)) : TrSource(L"\uFF08\u5A92\u4F53\u6E90\u7F3A\u5931\uFF09");
                }
                info += TrSource(L"\n\u65F6\u95F4\u7EBF ");
                info += te_detail::SpanText(clip->timelineStart100ns, clip->TimelineEnd100ns());
                info += L" \u00B7 " + te::TeFormatDurationHuman(clip->duration100ns);
                if (clip->kind == EditClipKind::Media)
                {
                    info += TrSource(L"\n\u6765\u6E90 ") + te_detail::SpanText(clip->sourceIn100ns, clip->sourceOut100ns);
                    if (std::abs(clip->speed - 1.0) > 1e-9) info += TrSource(L" \u00B7 \u901F\u5EA6 ") + te_detail::SpeedText(clip->speed);
                }
                if (!clip->label.empty()) info += TrSource(L"\n\u6807\u7B7E\uFF1A") + mortalsc::Utf8ToWide(clip->label);
                if (m_selection.size() > 1) info += TrSource(L"\n\u5DF2\u9009\u62E9 ") + std::to_wstring(m_selection.size()) + TrSource(L" \u4E2A\u7247\u6BB5");
            }
            m_clipInfoText.Text(winrt::hstring(info));
        }
        if (m_labelBox)
        {
            const std::wstring label = clip ? mortalsc::Utf8ToWide(clip->label) : std::wstring();
            m_labelBox.IsEnabled(clip != nullptr);
            if (m_labelBox.Text() != winrt::hstring(label)) m_labelBox.Text(winrt::hstring(label));
        }
        if (m_speedSlider)
        {
            m_speedSlider.IsEnabled(clip && clip->kind == EditClipKind::Media);
            m_speedSlider.Value(clip && clip->kind == EditClipKind::Media ? te_detail::SliderFromSpeed(clip->speed) : 0.0);
        }
        if (m_speedValueText)
        {
            m_speedValueText.Text(winrt::hstring(clip && clip->kind == EditClipKind::Media
                ? te_detail::SpeedText(clip->speed) : std::wstring(L"\u2014")));
        }
        if (m_mergeAllBtn)
        {
            m_mergeAllBtn.IsEnabled(!m_mergeBoundaries.empty());
            m_mergeAllBtn.Content(winrt::box_value(winrt::hstring(m_mergeBoundaries.empty()
                ? std::wstring(TrSource(L"\u5408\u5E76\u5168\u90E8\u76F8\u90BB\u540C\u6E90\u7247\u6BB5"))
                : TrSource(L"\u5408\u5E76\u5168\u90E8\u76F8\u90BB\u540C\u6E90\u7247\u6BB5 (") + std::to_wstring(m_mergeBoundaries.size()) + L")")));
        }
        if (m_projectInfoText)
        {
            std::wstring info = TrSource(L"\u9879\u76EE\uFF1A") + mortalsc::Utf8ToWide(m_projectName);
            if (m_timeline)
            {
                info += TrSource(L"\n\u7247\u6BB5 ") + std::to_wstring(m_timeline->clips.size()) +
                    TrSource(L" \u00B7 \u6807\u8BB0 ") + std::to_wstring(m_timeline->markers.size()) +
                    TrSource(L" \u00B7 \u5A92\u4F53\u6E90 ") + std::to_wstring(m_timeline->sources.size());
                info += TrSource(L"\n\u65F6\u957F ") + te::TeFormatDurationHuman(m_timeline->Duration100ns());
                if (m_primaryW && m_primaryH)
                {
                    info += L" \u00B7 " + std::to_wstring(m_primaryW) + L"\u00D7" + std::to_wstring(m_primaryH);
                }
                info += m_timeline->derivedFromLegacyProject
                    ? TrSource(L"\n\u6765\u6E90\uFF1A\u65E7\u7248\u5DE5\u7A0B\uFF08\u6574\u6BB5\u7247\u6BB5\uFF0C\u9996\u6B21\u7F16\u8F91\u540E\u5199\u5165 edit_timeline.json\uFF09")
                    : TrSource(L"\n\u6765\u6E90\uFF1A\u526A\u8F91\u65F6\u95F4\u7EBF\uFF08edit_timeline.json\uFF09");
            }
            info += m_dirty ? TrSource(L"\n\u6709\u672A\u4FDD\u5B58\u7684\u66F4\u6539") : (TimelineFileExists() ? TrSource(L"\n\u5DF2\u4FDD\u5B58") : TrSource(L"\n\u5C1A\u672A\u5199\u5165 edit_timeline.json"));
            if (m_previewError.empty()) info += TrSource(L"\n\u7F13\u5B58\u76EE\u5F55\uFF1A<\u7528\u6237\u76EE\u5F55>\\.mortalsc\\cache");
            else info += TrSource(L"\n\u9884\u89C8\uFF1A") + mortalsc::Utf8ToWide(m_previewError);
            if (m_timeline && m_timeline->schemaVersion > 0)
            {
                info += TrSource(L"\n\u65F6\u95F4\u7EBF\u7ED3\u6784 v") + std::to_wstring(m_timeline->schemaVersion);
            }
            m_projectInfoText.Text(winrt::hstring(info));
        }
        // v0.9 motion section (nested under the same guard).
        UpdateMotionInspector();
        // v0.10 scene section (nested under the same guard).
        UpdateSceneInspector();
        // v0.11 audio mix section (nested under the same guard).
        UpdateAudioInspector();
        // v0.12 visual layers section (nested under the same guard).
        UpdateVisualInspector();
        // v0.13 subtitle workbench & style inspector.
        UpdateSubtitleWorkbench();
        UpdateSubtitleInspector();
        // v0.14 HTML motion section (nested under the same guard).
        UpdateHtmlInspector();
    }

    inline void TimelineEditorWindow::UpdateMarkerList()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        if (!m_markerList) return;
        m_markerList.Children().Clear();
        const size_t count = m_timeline ? m_timeline->markers.size() : 0;
        if (m_markerEmpty)
        {
            m_markerEmpty.Visibility(count == 0 ? x::Visibility::Visible : x::Visibility::Collapsed);
        }
        if (!m_timeline) return;
        const size_t shown = (std::min)(count, static_cast<size_t>(80));
        for (size_t i = 0; i < shown; ++i)
        {
            const EditMarker& marker = m_timeline->markers[i];
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            row.ColumnDefinitions().Append(te::TeColumnStar());
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            row.Children().Append(te::TeIcon(m_theme, L"\uE7A1", 11.0, m_theme.amber));
            auto label = te::TeTextBrush(m_theme,
                te::TeFormatTimecode(marker.timeline100ns) + (marker.label.empty() ? L"" : L"  " + mortalsc::Utf8ToWide(marker.label)),
                11.0, m_theme.textPrimary, true);
            label.Margin(x::Thickness{ 6, 0, 6, 0 });
            label.VerticalAlignment(x::VerticalAlignment::Center);
            label.TextTrimming(x::TextTrimming::CharacterEllipsis);
            c::Grid::SetColumn(label, 1);
            row.Children().Append(label);
            auto jump = te::TeButton(m_theme, L"\u8DF3\u8F6C", m_theme.ghostStyle, 10.5);
            jump.Padding(x::Thickness{ 6, 2, 6, 2 });
            auto del = te::TeIconButton(L"\uE74D", L"\u79FB\u9664\u6807\u8BB0", m_theme, 24.0);
            c::Grid::SetColumn(jump, 2);
            row.Children().Append(jump);
            c::Grid::SetColumn(del, 3);
            row.Children().Append(del);
            const std::string markerId = marker.id;
            const int64_t at = marker.timeline100ns;
            jump.Click([this, at](te::wf::IInspectable const&, x::RoutedEventArgs const&)
            {
                SetPlayhead100ns(at);
                m_timelineCtl.ScrollToPlayhead();
                FocusRoot();
            });
            del.Click([this, markerId](te::wf::IInspectable const&, x::RoutedEventArgs const&)
            {
                RemoveMarker(markerId);
                FocusRoot();
            });
            m_markerList.Children().Append(row);
        }
        if (count > shown)
        {
            m_markerList.Children().Append(te::TeText(m_theme,
                TrSource(L"\u2026 \u53E6\u6709 ") + std::to_wstring(count - shown) + TrSource(L" \u4E2A\u6807\u8BB0"), 10.5, true));
        }
    }

    inline void TimelineEditorWindow::SetPlayButtonGlyph(const wchar_t* glyph, const std::wstring& tooltip)
    {
        if (!m_playBtn) return;
        m_playBtn.Content(te::TeIcon(m_theme, glyph, 14.0, m_theme.textPrimary));
        te::ctl::ToolTipService::SetToolTip(m_playBtn, winrt::box_value(winrt::hstring(tooltip)));
    }

    inline void TimelineEditorWindow::UpdateToolbarState()
    {
        struct UiGuard
        {
            bool& flag;
            bool previous;
            explicit UiGuard(bool& f) : flag(f), previous(f) { flag = true; }
            ~UiGuard() { flag = previous; }   // nested refreshes keep the outer guard
        } guard(m_updatingUi);
        const bool hasClips = m_timeline && !m_timeline->clips.empty();
        const bool busy = m_exportState == ExportState::Running;
        if (m_undoBtn) m_undoBtn.IsEnabled(m_history.CanUndo());
        if (m_redoBtn) m_redoBtn.IsEnabled(m_history.CanRedo());
        if (m_splitBtn) m_splitBtn.IsEnabled(hasClips && !busy);
        if (m_deleteBtn) m_deleteBtn.IsEnabled(!m_selection.empty() && !busy);
        if (m_freezeBtn) m_freezeBtn.IsEnabled(hasClips && !busy);
        if (m_blackBtn) m_blackBtn.IsEnabled(hasClips && !busy);
        if (m_markerBtn) m_markerBtn.IsEnabled(hasClips && !busy);
        if (m_fitBtn) m_fitBtn.IsEnabled(hasClips);
        // v0.9 motion
        const bool motionBusy = busy || m_bgRunning.load();
        if (m_autoZoomBtn) m_autoZoomBtn.IsEnabled(hasClips && !motionBusy);
        if (m_addZoomBtn) m_addZoomBtn.IsEnabled(hasClips && !busy);
        if (m_add3dBtn) m_add3dBtn.IsEnabled(hasClips && !busy);
        if (m_motionSettingsBtn) m_motionSettingsBtn.IsEnabled(true);
        if (m_motionUi.autoZoomBtn) m_motionUi.autoZoomBtn.IsEnabled(hasClips && !motionBusy);
        if (m_motionUi.clearAutoBtn)
        {
            const bool anyAuto = m_timeline && te_motion::CountAutoZoomClips(*m_timeline) > 0;
            m_motionUi.clearAutoBtn.IsEnabled(anyAuto && !busy);
            m_motionUi.clearAutoBtn.Visibility(anyAuto ? te::xaml::Visibility::Visible : te::xaml::Visibility::Collapsed);
        }
        te_detail::TeSetToggle(m_snapBtn, m_layout.snapEnabled);
        te_detail::TeSetToggle(m_snapToggleBtn, m_layout.snapEnabled);
        te_detail::TeSetToggle(m_lowResBtn, m_layout.lowResPreview);
        te_detail::TeSetToggle(m_prerenderBtn, m_layout.prerenderCacheEnabled);
        te_detail::TeSetToggle(m_binToggleBtn, m_layout.mediaBinVisible);
        te_detail::TeSetToggle(m_inspectorToggleBtn, m_layout.inspectorVisible);
        te_detail::TeSetToggle(m_cropToggleBtn, m_cropOverlayActive);
        te_detail::TeSetToggle(m_monitorCropToggleBtn, m_cropOverlayActive);
        te_detail::TeSetToggle(m_monitorCamToggleBtn, m_cameraOverlayActive);
        if (m_addCamMotionBtn) m_addCamMotionBtn.IsEnabled(hasClips && !busy);
        // v0.11 audio
        if (m_audioSettingsBtn) m_audioSettingsBtn.IsEnabled(true);
        if (m_voiceoverBtn)
        {
            const bool recording = m_voJob != nullptr;
            m_voiceoverBtn.IsEnabled(hasClips && !busy);
            if (recording)
            {
                auto sp = te::TeStack(te::ctl::Orientation::Horizontal, 6);
                auto icon = te::TeIcon(m_theme, L"\uE71A", 12.0, m_theme.amber);
                sp.Children().Append(icon);
                auto text = te::TeText(m_theme, L"完成旁白", 12.0);
                text.Foreground(m_theme.amber);
                sp.Children().Append(text);
                m_voiceoverBtn.Content(sp);
            }
            else if (m_voiceoverBtn.Content().try_as<te::ctl::StackPanel>())
            {
                // Restore the normal glyph + caption after a take.
                auto sp = te::TeStack(te::ctl::Orientation::Horizontal, 6);
                sp.Children().Append(te::TeIcon(m_theme, L"\uE767", 12.0, m_theme.textPrimary));
                sp.Children().Append(te::TeText(m_theme, L"旁白", 12.0));
                m_voiceoverBtn.Content(sp);
            }
            te::ctl::ToolTipService::SetToolTip(m_voiceoverBtn, winrt::box_value(winrt::hstring(recording
                ? TrSource(L"停止录制并把旁白落到播放头处 (Space)")
                : TrSource(L"在播放头录制旁白（原片静音播放；空格落轨，Esc 放弃）"))));
        }
        if (m_audioUi.importBtn) m_audioUi.importBtn.IsEnabled(!m_bgRunning.load() && hasClips && m_voJob == nullptr);
        if (m_audioUi.compactBtn) m_audioUi.compactBtn.IsEnabled(!busy && m_timeline && !m_timeline->audio.clips.empty());
        if (m_audioUi.voiceoverBtn)
        {
            m_audioUi.voiceoverBtn.IsEnabled(hasClips && !busy && !m_host.automation);
            if (m_host.automation) m_audioUi.voiceoverBtn.IsEnabled(false);
            m_audioUi.voiceoverBtn.Content(winrt::box_value(winrt::hstring(m_voJob ? TrSource(L"停止并落轨 (Space)") : TrSource(L"录制旁白"))));
        }
        if (m_audioUi.exportM4aBtn)
        {
            const bool m4aBusy = m_audioExportState == ExportState::Running;
            m_audioUi.exportM4aBtn.IsEnabled(hasClips && !busy && !m4aBusy);
            m_audioUi.exportM4aBtn.Content(winrt::box_value(winrt::hstring(m4aBusy
                ? std::wstring(TrSource(L"导出中 ")) + std::to_wstring(m_audioExportPercent) + L"%"
                : TrSource(L"导出纯音频 .m4a"))));
        }
        if (m_audioUi.synthAuditionTypingBtn) m_audioUi.synthAuditionTypingBtn.IsEnabled(!m_voJob);
        if (m_audioUi.synthAuditionClickBtn) m_audioUi.synthAuditionClickBtn.IsEnabled(!m_voJob);
        if (m_audioUi.synthAuditionWhooshBtn) m_audioUi.synthAuditionWhooshBtn.IsEnabled(!m_voJob);
        SetPlayButtonGlyph(m_playing ? L"\uE769" : L"\uE768",
            m_playing ? TrSource(L"\u6682\u505C (Space)") : TrSource(L"\u64AD\u653E / \u6682\u505C (Space)"));
        if (m_exportBtn) m_exportBtn.IsEnabled(!busy && hasClips);
        if (m_expStartBtn) m_expStartBtn.IsEnabled(!busy && hasClips);
        if (m_importCopyBtn) m_importCopyBtn.IsEnabled(!m_bgRunning.load());
        if (m_importRefBtn) m_importRefBtn.IsEnabled(!m_bgRunning.load());
        if (m_exportCancelBtn)
        {
            const bool cancelling = busy && m_exportJob && m_exportJob->cancel.load();
            m_exportCancelBtn.IsEnabled(busy && !cancelling);
            m_exportCancelBtn.Content(winrt::box_value(winrt::hstring(cancelling ? TrSource(L"\u6B63\u5728\u53D6\u6D88\u2026") : TrSource(L"\u53D6\u6D88\u5BFC\u51FA"))));
        }
    }

    inline void TimelineEditorWindow::UpdateStatusBar()
    {
        if (m_statsText)
        {
            std::wstring stats;
            if (m_previewW > 0 && m_previewH > 0)
            {
                stats += std::to_wstring(m_previewW) + L"\u00D7" + std::to_wstring(m_previewH);
                stats += m_layout.lowResPreview ? TrSource(L" \u6D41\u7545") : TrSource(L" \u539F\u753B");
            }
            if (m_lastFrameUsedGpu) stats += L" \u00B7 GPU";
            stats += m_layout.snapEnabled ? TrSource(L" \u00B7 \u5438\u9644\u5F00") : TrSource(L" \u00B7 \u5438\u9644\u5173");
            if (m_timeline && te_motion::HasMotion(*m_timeline))
            {
                stats += TrSource(L" \u00B7 \u8FD0\u955C");
                if (m_lastFrameMotionApplied) stats += m_lastFrameMotionSubframes > 1
                    ? L" \u00B7 " + std::to_wstring(m_lastFrameMotionSubframes) + TrSource(L" \u5B50\u5E27")
                    : std::wstring();
            }
            if (m_bgRunning.load()) stats += TrSource(L" \u00B7 \u540E\u53F0\u4EFB\u52A1\u4E2D");
            // v0.14: idle pre-render in progress (low priority) / chunks cached
            if (m_prerenderRunning.load()) stats += TrSource(L" \u00B7 \u7A7A\u95F2\u9884\u6E32\u67D3");
            else if (m_prerenderPlannedCount > 0)
            {
                stats += TrSource(L" \u00B7 \u9884\u6E32\u67D3 ") + std::to_wstring(m_prerenderCachedCount) + L"/" + std::to_wstring(m_prerenderPlannedCount);
            }
            if (m_exportState == ExportState::Running) stats += TrSource(L" \u00B7 \u5BFC\u51FA\u4E2D");
            // v0.11 audio
            if (m_voJob) stats += TrSource(L" \u00B7 \u65C1\u767D\u5F55\u5236\u4E2D");
            if (m_audioExportState == ExportState::Running) stats += TrSource(L" \u00B7 .m4a \u5BFC\u51FA\u4E2D");
            if (m_audioAnalysisState.load() == 1) stats += TrSource(L" \u00B7 \u54CD\u5EA6\u5206\u6790\u4E2D");
            if (m_audioPlaying.load()) stats += TrSource(L" \u00B7 \u97F3\u9891\u9884\u89C8");
            if (stats.empty()) stats = TrSource(L"\u5C31\u7EEA");
            m_statsText.Text(winrt::hstring(stats));
        }
        if (m_statusText && m_statusUtf8.empty()) m_statusText.Text(winrt::hstring(TrSource(L"\u5C31\u7EEA")));
    }

    inline void TimelineEditorWindow::RelocalizeTexts()
    {
        if (m_closed || !m_root) return;
        mortalsc::ui::RelocalizeXamlTree(m_root);
        UpdateTitle();
        UpdateToolbarState();
        UpdateTimeDisplay();
        // v0.16 integration: composite / dynamic text of every inspector section
        // (v0.9 .. v0.14 HTML motion) and the v0.15 assistant pane is rebuilt from
        // the dictionary so a hot switch also covers text that the XAML re-walk
        // cannot resolve (numbers / names interleaved with dictionary fragments).
        UpdateStatusBar();
        UpdateMonitorHint();
        UpdateInspector();
        // The config card's save-status sentence is a one-shot / state text the
        // XAML re-walk cannot resolve: rebuild it from the card state.
        UpdateAssistantSaveStatusText();
        // The step log is guarded by a change-detection key; force a rebuild so its
        // localized tag fragments ("· 已写入历史", "· 版本冲突（未写入）" ...) switch too.
        m_aiStepsKey.clear();
        UpdateAssistantPane();
    }

    inline void TimelineEditorWindow::UpdateTitle()
    {
        std::wstring title = TrSource(L"\u526A\u8F91\u53F0 \u2014 ") + mortalsc::Utf8ToWide(m_projectName);
        if (m_dirty) title += L" *";
        if (m_titleText) m_titleText.Text(winrt::hstring(title));
        try { m_window.Title(winrt::hstring(title)); } catch (...) {}
    }

    inline void TimelineEditorWindow::UpdateTimeDisplay()
    {
        if (m_timecodeText) m_timecodeText.Text(winrt::hstring(te::TeFormatTimecode(m_playhead100ns)));
        if (m_durationText) m_durationText.Text(winrt::hstring(L"/ " + te::TeFormatTimecode(Duration100ns())));
        if (m_monitorBadge)
        {
            const int64_t at = m_hover100ns >= 0 ? m_hover100ns : m_playhead100ns;
            std::wstring badge;
            if (m_timeline)
            {
                const int index = m_timeline->FindClipIndexAt(at);
                if (index >= 0)
                {
                    const EditClip& clip = m_timeline->clips[static_cast<size_t>(index)];
                    badge = te_detail::ClipKindLabel(clip.kind);
                    if (clip.kind == EditClipKind::Media && std::abs(clip.speed - 1.0) > 1e-9) badge += L" \u00B7 " + te_detail::SpeedText(clip.speed);
                    badge += TrSource(L" \u00B7 \u7247\u6BB5 ") + std::to_wstring(index + 1) + L"/" + std::to_wstring(m_timeline->clips.size());
                }
                else
                {
                    badge = m_timeline->clips.empty() ? TrSource(L"\u7A7A\u65F6\u95F4\u7EBF") : TrSource(L"\u7ED3\u5C3E");
                }
            }
            if (m_hover100ns >= 0) badge += TrSource(L" \u00B7 \u60AC\u505C\u9884\u89C8");
            if (m_lastFrameHasPip) badge += TrSource(L" \u00B7 \u753B\u4E2D\u753B");
            m_monitorBadge.Text(winrt::hstring(badge));
        }
    }

    inline void TimelineEditorWindow::UpdateMonitorHint()
    {
        namespace x = te::xaml;
        if (!m_monitorEmpty) return;
        std::wstring text;
        if (!m_timeline || m_timeline->clips.empty())
        {
            text = TrSource(L"\u65F6\u95F4\u7EBF\u4E3A\u7A7A\u3002\n\u4ECE\u5A92\u4F53\u533A\u62D6\u5165\u7247\u6BB5\uFF0C\u6216\u4F7F\u7528\u300C\u590D\u5236\u5BFC\u5165 / \u5F15\u7528\u5BFC\u5165\u300D\u6DFB\u52A0\u5A92\u4F53\u3002");
        }
        else if (!m_previewError.empty())
        {
            text = TrSource(L"\u9884\u89C8\u4E0D\u53EF\u7528\uFF1A\n") + mortalsc::Utf8ToWide(m_previewError) + TrSource(L"\n\uFF08\u5BFC\u51FA\u4E0D\u53D7\u5F71\u54CD\uFF09");
        }
        else if (m_shown100ns < 0)
        {
            text = m_layout.lowResPreview ? TrSource(L"\u6B63\u5728\u6253\u5F00\u6D41\u7545\u9884\u89C8\u2026") : TrSource(L"\u6B63\u5728\u6253\u5F00\u539F\u753B\u9884\u89C8\u2026");
        }
        if (!text.empty())
        {
            m_monitorEmpty.Text(winrt::hstring(text));
            m_monitorEmpty.Visibility(x::Visibility::Visible);
        }
        else
        {
            m_monitorEmpty.Visibility(x::Visibility::Collapsed);
        }
    }

    inline void TimelineEditorWindow::UpdateZoomUi()
    {
        if (m_zoomSlider)
        {
            const double v = std::log(m_timelineCtl.Zoom() / te::kTeMinZoom) / std::log(te::kTeMaxZoom / te::kTeMinZoom);
            m_updatingZoomSlider = true;
            m_zoomSlider.Value(te::TeClamp(v, 0.0, 1.0));
            m_updatingZoomSlider = false;
        }
        if (m_timelineInfo)
        {
            wchar_t zoom[32]{};
            swprintf_s(zoom, L"%.0f", m_timelineCtl.Zoom());
            std::wstring info = TrSource(L"\u7F29\u653E ") + std::wstring(zoom) + L" px/s";
            if (m_timeline)
            {
                info += TrSource(L" \u00B7 \u7247\u6BB5 ") + std::to_wstring(m_timeline->clips.size()) +
                    TrSource(L" \u00B7 \u6807\u8BB0 ") + std::to_wstring(m_timeline->markers.size()) +
                    TrSource(L" \u00B7 \u65F6\u957F ") + te::TeFormatDurationHuman(m_timeline->Duration100ns());
            }
            m_timelineInfo.Text(winrt::hstring(info));
        }
    }

    inline void TimelineEditorWindow::UpdateExportPanelUi()
    {
        const int fpsBefore = m_expFpsIndex;
        if (m_expResolutionCombo && m_expResolutionCombo.SelectedIndex() >= 0) m_expResolutionIndex = m_expResolutionCombo.SelectedIndex();
        if (m_expFpsCombo && m_expFpsCombo.SelectedIndex() >= 0) m_expFpsIndex = m_expFpsCombo.SelectedIndex();
        // The preview samples motion-blur sub-frames over the export frame interval:
        // a frame-rate change reopens the session with the new interval.
        if (m_expFpsIndex != fpsBefore && m_timeline && !m_timeline->clips.empty()) RequestPreviewFrame(m_playhead100ns, true);
        if (m_expCodecCombo && m_expCodecCombo.SelectedIndex() >= 0) m_expCodecIndex = m_expCodecCombo.SelectedIndex();
        if (m_expQualityCombo && m_expQualityCombo.SelectedIndex() >= 0) m_expQualityIndex = m_expQualityCombo.SelectedIndex();
        int64_t start100ns = 0;
        int64_t end100ns = 0;
        const bool hasRange = SelectedContiguousRange(start100ns, end100ns);
        if (m_expRangeSelectedRadio)
        {
            m_expRangeSelectedRadio.IsEnabled(hasRange);
            m_expRangeSelectedRadio.Content(winrt::box_value(winrt::hstring(hasRange
                ? TrSource(L"\u6240\u9009\u8FDE\u7EED\u7247\u6BB5\u8303\u56F4 ") + te_detail::SpanText(start100ns, end100ns) + L" (Alt+X)"
                : TrSource(L"\u6240\u9009\u8FDE\u7EED\u7247\u6BB5\u8303\u56F4 (Alt+X) \u2014 \u8BF7\u5148\u9009\u4E2D\u8FDE\u7EED\u7247\u6BB5"))));
        }
        if (!hasRange && m_expRangeOnly)
        {
            m_expRangeOnly = false;
            if (m_expRangeWholeRadio) m_expRangeWholeRadio.IsChecked(true);
        }
        if (m_expStartBtn)
        {
            const bool hasClips = m_timeline && !m_timeline->clips.empty();
            m_expStartBtn.IsEnabled(hasClips && m_exportState != ExportState::Running);
            m_expStartBtn.Content(winrt::box_value(winrt::hstring(m_expRangeOnly
                ? TrSource(L"\u5BFC\u51FA\u6240\u9009\u8303\u56F4") : TrSource(L"\u5BFC\u51FA\u6574\u4E2A\u65F6\u95F4\u7EBF"))));
        }
        RefreshExportEstimate();
    }

    inline void TimelineEditorWindow::RefreshExportEstimate()
    {
        if (!m_expEstimateText) return;
        if (!m_timeline || m_timeline->clips.empty())
        {
            m_expEstimateText.Text(winrt::hstring(TrSource(L"\u65F6\u95F4\u7EBF\u4E3A\u7A7A\uFF0C\u65E0\u6CD5\u5BFC\u51FA\u3002")));
            if (m_expMotionText) m_expMotionText.Text(winrt::hstring(L""));
            return;
        }
        EnsureHevcCapability();
        const TimelineExportOptions options = BuildExportOptions(m_expRangeOnly, "", true);
        Result<TimelineExportEstimate> estimate = EstimateTimelineExport(*m_timeline, options, m_primaryW, m_primaryH);
        if (!estimate.Ok())
        {
            m_expEstimateText.Text(winrt::hstring(TrSource(L"\u65E0\u6CD5\u4F30\u7B97\uFF1A") + mortalsc::Utf8ToWide(estimate.error.message)));
            return;
        }
        const TimelineExportEstimate& e = estimate.value;
        std::wstring text = TrSource(L"\u8F93\u51FA ") + std::to_wstring(e.width) + L"\u00D7" + std::to_wstring(e.height) +
            L" \u00B7 " + std::to_wstring(e.fps) + L" fps \u00B7 " + mortalsc::Utf8ToWide(ToString(e.codec)) +
            L" \u00B7 " + mortalsc::Utf8ToWide(TimelineExportQualityLabel(e.quality)) +
            TrSource(L" \u00B7 \u65F6\u957F ") + te::TeFormatDurationHuman(e.duration100ns);
        text += TrSource(L"\n\u89C6\u9891 ") + std::to_wstring(e.videoBitrateMbps) + L" Mbps";
        if (e.audioKbps > 0) text += TrSource(L" \u00B7 \u97F3\u9891 ") + std::to_wstring(e.audioKbps) + L" kbps";
        text += TrSource(L" \u00B7 \u9884\u8BA1\u7EA6 ") + mortalsc::Utf8ToWide(FormatFileSizeHuman(e.estimatedSizeBytes));
        if (m_expRangeOnly)
        {
            int64_t start100ns = 0;
            int64_t end100ns = 0;
            if (SelectedContiguousRange(start100ns, end100ns))
            {
                text += TrSource(L"\n\u8303\u56F4 ") + te_detail::SpanText(start100ns, end100ns);
            }
        }
        if (e.hevcSpaceSaving && e.codec == VideoCodec::H264)
        {
            text += TrSource(L"\n\u63D0\u793A\uFF1A\u5207\u6362\u5230 HEVC \u53EF\u660E\u663E\u51CF\u5C0F\u6587\u4EF6\u4F53\u79EF\u3002");
        }
        if (e.codec == VideoCodec::Hevc && m_hevcChecked && !m_hevcAvailable)
        {
            text += TrSource(L"\n\u6CE8\u610F\uFF1A\u672A\u68C0\u6D4B\u5230\u53EF\u7528\u7684 HEVC \u786C\u4EF6\u7F16\u7801\u5668\uFF0C\u5BFC\u51FA\u53EF\u80FD\u5931\u8D25\u3002");
        }
        m_expEstimateText.Text(winrt::hstring(text));
        if (m_expMotionText)
        {
            const std::string summary = MotionSummaryUtf8();
            m_expMotionText.Text(winrt::hstring(summary.empty() ? std::wstring() : TrSource(L"\u8FD0\u955C\uFF1A") + mortalsc::Utf8ToWide(summary)));
        }
        if (m_expSceneText)
        {
            std::wstring sceneLine;
            const std::string scSummary = SceneSummaryUtf8();
            if (!scSummary.empty()) sceneLine = TrSource(L"\u573A\u666F\uFF1A") + mortalsc::Utf8ToWide(scSummary);
            // v0.11: the mix chain summary travels with the scene line.
            if (m_timeline && !IsAudioIdentity(m_timeline->audio))
            {
                if (!sceneLine.empty()) sceneLine += L"\n";
                sceneLine += mortalsc::Utf8ToWide(FormatAudioSummary(m_timeline->audio));
            }
            m_expSceneText.Text(winrt::hstring(sceneLine));
        }
        if (m_expClampNoticeText)
        {
            const std::wstring clampNotice = te_scene::FormatCodecClampNotice(e);
            m_expClampNoticeText.Text(winrt::hstring(clampNotice));
            m_expClampNoticeText.Visibility(clampNotice.empty() ? te::xaml::Visibility::Collapsed : te::xaml::Visibility::Visible);
        }
    }

    inline void TimelineEditorWindow::UpdateExportStrip()
    {
        namespace x = te::xaml;
        if (m_closed || m_closingStarted || !m_exportStrip) return;
        const bool running = m_exportState == ExportState::Running;
        const bool show = m_exportStripVisible &&
            (running || !m_exportLastPath.empty() || !m_exportLastError.empty() || m_exportState == ExportState::Cancelled);
        m_exportStrip.Visibility(show ? x::Visibility::Visible : x::Visibility::Collapsed);
        if (!show) return;
        std::wstring status;
        switch (m_exportState)
        {
        case ExportState::Running:
            status = (m_exportJob && m_exportJob->cancel.load()) ? TrSource(L"\u6B63\u5728\u53D6\u6D88\u5BFC\u51FA\u2026")
                : TrSource(L"\u6B63\u5728\u5BFC\u51FA\u2026 ") + (m_exportJob ? mortalsc::Utf8ToWide(te_detail::FileNameOf(m_exportJob->outputPathUtf8)) : L"");
            break;
        case ExportState::Completed:
        {
            uint64_t size = 0;
            if (!m_exportLastPath.empty())
            {
                std::error_code ec;
                size = std::filesystem::file_size(mortalsc::PathFromUtf8(m_exportLastPath), ec);
                if (ec) size = 0;
            }
            status = TrSource(L"\u5BFC\u51FA\u5B8C\u6210\uFF1A") + mortalsc::Utf8ToWide(m_exportLastPath) +
                TrSource(L"\uFF08") + mortalsc::Utf8ToWide(FormatFileSizeHuman(size)) + TrSource(L"\uFF09");
            break;
        }
        case ExportState::Cancelled:
            status = TrSource(L"\u5DF2\u53D6\u6D88\u5BFC\u51FA\uFF0C\u672A\u5B8C\u6210\u7684\u6587\u4EF6\u5DF2\u6E05\u7406\u3002");
            break;
        case ExportState::Failed:
            status = TrSource(L"\u5BFC\u51FA\u5931\u8D25\uFF1A") + mortalsc::Utf8ToWide(m_exportLastError);
            break;
        default:
            break;
        }
        if (m_exportStatusText) m_exportStatusText.Text(winrt::hstring(status));
        if (m_exportProgress)
        {
            m_exportProgress.IsIndeterminate(running && m_exportLastPercent < 0);
            m_exportProgress.Value(static_cast<double>(running ? (std::max)(0, m_exportLastPercent)
                : (m_exportState == ExportState::Completed ? 100 : 0)));
        }
        if (m_exportPercentText)
        {
            m_exportPercentText.Text(winrt::hstring(running
                ? (m_exportLastPercent < 0 ? L"" : te_detail::PercentText(m_exportLastPercent))
                : (m_exportState == ExportState::Completed ? L"100%" : L"")));
        }
        const auto vis = [&](bool on) { return on ? x::Visibility::Visible : x::Visibility::Collapsed; };
        if (m_exportBackgroundBtn) m_exportBackgroundBtn.Visibility(vis(running));
        if (m_exportCancelBtn) m_exportCancelBtn.Visibility(vis(running));
        const bool hasFile = m_exportState == ExportState::Completed && !m_exportLastPath.empty();
        if (m_exportLocateBtn) m_exportLocateBtn.Visibility(vis(hasFile));
        if (m_exportOpenBtn) m_exportOpenBtn.Visibility(vis(hasFile));
        if (m_exportStripCloseBtn) m_exportStripCloseBtn.Visibility(vis(!running));
    }
// ---- from te_defs_D.inc ----

    // =======================================================================
    // TimelineEditorWindow — media cache (waveform / thumbnail strips)
    // =======================================================================
    namespace te_detail
    {
        // Maps a MediaCache result to the per-source visual state.
        template <typename T>
        inline int CacheStateOf(const Result<T>& result) noexcept
        {
            if (result.Ok()) return static_cast<int>(te::TeCacheState::Ready);
            if (result.error.code == ErrorCode::Cancelled) return static_cast<int>(te::TeCacheState::Cancelled);
            return static_cast<int>(te::TeCacheState::Failed);
        }
    } // namespace te_detail

    inline void TimelineEditorWindow::EnsureVisualRequests(const std::shared_ptr<te::TeSourceVisual>& visual)
    {
        if (!visual || !m_timeline || m_closed) return;
        const EditMediaSource* source = m_timeline->FindSource(visual->sourceId);
        if (!source) return;
        if (visual->resolvedPathUtf8.empty() || !visual->fileExists)
        {
            visual->waveState = te::TeCacheState::Failed;
            visual->thumbState = te::TeCacheState::Failed;
            visual->waveError = TrS("\u6587\u4EF6\u7F3A\u5931");
            visual->thumbError = TrS("\u6587\u4EF6\u7F3A\u5931");
            return;
        }
        if (!source->hasAudio)
        {
            visual->waveState = te::TeCacheState::Unsupported;
            visual->wave.reset();
        }
        else if (!visual->wave && !visual->waveRequest)
        {
            visual->waveState = te::TeCacheState::Loading;
            WaveformRequest request;
            request.pathUtf8 = visual->resolvedPathUtf8;
            auto weak = weak_from_this();
            auto alive = m_alive;
            auto dq = m_dq;
            auto visualRef = visual;
            visual->waveRequest = MediaCache::Shared().RequestWaveformAsync(request,
                [weak, alive, dq, visualRef](Result<WaveformEnvelope> result)
            {
                if (!dq || !alive->alive.load()) return;
                const int state = te_detail::CacheStateOf(result);
                const std::string error = result.Ok() ? std::string() : result.error.message;
                auto payload = std::make_shared<Result<WaveformEnvelope>>(std::move(result));
                dq.TryEnqueue([weak, alive, visualRef, state, error, payload]() mutable
                {
                    auto self = weak.lock();
                    if (!self || !alive->alive.load() || self->m_closed) return;
                    auto it = self->m_visualById.find(visualRef->sourceId);
                    if (it == self->m_visualById.end() || it->second != visualRef) return;
                    self->OnVisualResult(visualRef->sourceId, true, state, std::move(payload), error);
                });
            });
        }
        if (!visual->thumbs && !visual->thumbRequest)
        {
            visual->thumbState = te::TeCacheState::Loading;
            ThumbnailRequest request;
            request.pathUtf8 = visual->resolvedPathUtf8;
            request.width = 160;
            request.count = 20;
            auto weak = weak_from_this();
            auto alive = m_alive;
            auto dq = m_dq;
            auto visualRef = visual;
            visual->thumbRequest = MediaCache::Shared().RequestThumbnailsAsync(request,
                [weak, alive, dq, visualRef](Result<ThumbnailStrip> result)
            {
                if (!dq || !alive->alive.load()) return;
                const int state = te_detail::CacheStateOf(result);
                const std::string error = result.Ok() ? std::string() : result.error.message;
                auto payload = std::make_shared<Result<ThumbnailStrip>>(std::move(result));
                dq.TryEnqueue([weak, alive, visualRef, state, error, payload]() mutable
                {
                    auto self = weak.lock();
                    if (!self || !alive->alive.load() || self->m_closed) return;
                    auto it = self->m_visualById.find(visualRef->sourceId);
                    if (it == self->m_visualById.end() || it->second != visualRef) return;
                    self->OnVisualResult(visualRef->sourceId, false, state, std::move(payload), error);
                });
            });
        }
    }

    inline void TimelineEditorWindow::CancelVisualRequests()
    {
        for (const auto& entry : m_visualById)
        {
            const std::shared_ptr<te::TeSourceVisual>& visual = entry.second;
            if (!visual) continue;
            if (visual->waveRequest && !visual->waveRequest->IsDone())
            {
                visual->waveRequest->Cancel();
                visual->waveState = te::TeCacheState::Cancelled;
            }
            if (visual->thumbRequest && !visual->thumbRequest->IsDone())
            {
                visual->thumbRequest->Cancel();
                visual->thumbState = te::TeCacheState::Cancelled;
            }
        }
    }

    inline void TimelineEditorWindow::OnVisualResult(const std::string& sourceId, bool waveform, int state,
        std::shared_ptr<void> payload, const std::string& error)
    {
        auto it = m_visualById.find(sourceId);
        if (it == m_visualById.end()) return;
        const std::shared_ptr<te::TeSourceVisual>& visual = it->second;
        const te::TeCacheState cacheState = static_cast<te::TeCacheState>(state);
        if (waveform)
        {
            auto* result = static_cast<Result<WaveformEnvelope>*>(payload.get());
            visual->waveRequest.reset();
            if (cacheState == te::TeCacheState::Ready && result && result->Ok())
            {
                visual->wave = std::make_shared<WaveformEnvelope>(std::move(result->value));
                visual->waveError.clear();
            }
            else
            {
                visual->wave.reset();
                visual->waveError = error;
            }
            visual->waveState = cacheState;
        }
        else
        {
            auto* result = static_cast<Result<ThumbnailStrip>*>(payload.get());
            visual->thumbRequest.reset();
            visual->thumbBitmaps.clear();
            if (cacheState == te::TeCacheState::Ready && result && result->Ok())
            {
                auto strip = std::make_shared<ThumbnailStrip>(std::move(result->value));
                visual->thumbBitmaps.reserve(strip->thumbs.size());
                for (const ThumbnailImage& image : strip->thumbs)
                {
                    visual->thumbBitmaps.push_back(te::TeBitmapFromBgra(
                        image.bgra.data(), image.width, image.height, nullptr));
                }
                visual->thumbs = std::move(strip);
                visual->thumbError.clear();
            }
            else
            {
                visual->thumbs.reset();
                visual->thumbError = error;
            }
            visual->thumbState = cacheState;
        }
        UpdateSourceCardBadges(visual);
        m_timelineCtl.Refresh();
        if (!m_host.automation)
        {
            const te::TeCacheState state = waveform ? visual->waveState : visual->thumbState;
            LogInfo(std::string("[timeline-editor] ") + (waveform ? "waveform " : "thumbnails ") + sourceId +
                " state=" + te::TeCacheStateKey(state));
        }
    }

    inline void TimelineEditorWindow::UpdateSourceCardBadges(const std::shared_ptr<te::TeSourceVisual>& visual)
    {
        if (m_closed || m_closingStarted || !visual) return;
        namespace x = te::xaml;
        const std::string& id = visual->sourceId;
        auto badgeText = [](const std::wstring& prefix, te::TeCacheState state, bool exists) -> std::wstring
        {
            if (!exists) return std::wstring(prefix) + TrSource(L" \u00B7 \u6587\u4EF6\u7F3A\u5931");
            const std::wstring label = te::TeCacheStateLabel(state);
            if (label.empty()) return std::wstring(prefix);
            return std::wstring(prefix) + L" \u00B7 " + label;
        };
        auto brushFor = [this](te::TeCacheState state, bool exists) -> te::med::Brush
        {
            if (!exists || state == te::TeCacheState::Failed) return m_theme.red;
            if (state == te::TeCacheState::Ready) return m_theme.emerald;
            if (state == te::TeCacheState::Cancelled) return m_theme.amber;
            return m_theme.textSecondary;
        };
        auto waveIt = m_cardWaveBadge.find(id);
        if (waveIt != m_cardWaveBadge.end() && waveIt->second)
        {
            waveIt->second.Text(winrt::hstring(badgeText(TrSource(L"\u6CE2\u5F62"), visual->waveState, visual->fileExists)));
            waveIt->second.Foreground(brushFor(visual->waveState, visual->fileExists));
        }
        auto thumbIt = m_cardThumbBadge.find(id);
        if (thumbIt != m_cardThumbBadge.end() && thumbIt->second)
        {
            thumbIt->second.Text(winrt::hstring(badgeText(TrSource(L"\u7F29\u7565\u56FE"), visual->thumbState, visual->fileExists)));
            thumbIt->second.Foreground(brushFor(visual->thumbState, visual->fileExists));
        }
        auto missingIt = m_cardMissingBadge.find(id);
        if (missingIt != m_cardMissingBadge.end() && missingIt->second)
        {
            missingIt->second.Visibility(visual->fileExists ? x::Visibility::Collapsed : x::Visibility::Visible);
        }
    }
// ---- from te_defs_E.inc ----

    // =======================================================================
    // TimelineEditorWindow — preview (latest-wins worker owning the
    // TimelinePreviewSession; frames are delivered on the DispatcherQueue)
    // =======================================================================

    inline void TimelineEditorWindow::RequestPreviewFrame(int64_t time100ns, bool reopen)
    {
        if (!m_previewThreadRunning.load() || m_closed) return;
        std::lock_guard<std::mutex> lock(m_previewMutex);
        if (m_previewStop) return;
        if (m_previewPending)
        {
            // Supersede the pending request; a pending reopen must survive.
            if (m_previewPending->reopen) reopen = true;
            if (m_previewPending->cancel) m_previewPending->cancel->store(true);
        }
        PreviewRequest request;
        request.packageDirUtf8 = m_packageDirUtf8;
        request.timeline = m_timeline;
        request.time100ns = time100ns;
        request.width = m_previewW;
        request.height = m_previewH;
        if (request.width == 0 || request.height == 0)
        {
            request.width = m_layout.lowResPreview ? 960u : 1920u;
            request.height = m_layout.lowResPreview ? 540u : 1080u;
        }
        request.reopen = reopen;
        request.fps = m_expFpsIndex == 1 ? 60.0 : 30.0;
        request.cancel = std::make_shared<std::atomic<bool>>(false);
        request.epoch = ++m_renderEpoch;
        m_previewPending = std::move(request);
        m_framePending = true;
        m_previewCv.notify_all();
    }

    inline void TimelineEditorWindow::RequestHoverFrame(int64_t time100ns)
    {
        m_hover100ns = time100ns;
        RequestPreviewFrame(time100ns >= 0 ? time100ns : m_playhead100ns, false);
    }

    inline void TimelineEditorWindow::StartPreviewWorker()
    {
        if (m_closed || m_previewThreadRunning.load()) return;
        if (m_previewThread.joinable() && m_previewThread.get_id() != std::this_thread::get_id()) m_previewThread.join();
        {
            std::lock_guard<std::mutex> lock(m_previewMutex);
            m_previewStop = false;
            m_previewPending.reset();
        }
        m_previewThreadRunning.store(true);
        std::weak_ptr<TimelineEditorWindow> weak = weak_from_this();
        auto alive = m_alive;
        m_previewThread = std::thread([weak, alive]()
        {
            auto self = weak.lock();
            if (!self) return;
            self->PreviewWorkerLoop(alive);
        });
    }

    inline void TimelineEditorWindow::StopPreviewWorker()
    {
        {
            std::lock_guard<std::mutex> lock(m_previewMutex);
            m_previewStop = true;
            if (m_activePreviewCancel) m_activePreviewCancel->store(true);
            if (m_previewPending && m_previewPending->cancel) m_previewPending->cancel->store(true);
        }
        m_previewCv.notify_all();
        m_previewThreadRunning.store(false);
        if (m_previewThread.joinable() && m_previewThread.get_id() != std::this_thread::get_id())
        {
            m_previewThread.join();
        }
        m_framePending = false;
    }

    inline void TimelineEditorWindow::PreviewWorkerLoop(std::shared_ptr<te_detail::AliveToken> alive)
    {
        const HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            TimelinePreviewSession session;
            std::string openedPackage;
            std::shared_ptr<const EditTimeline> boundTimeline;
            while (true)
            {
                PreviewRequest request;
                {
                    std::unique_lock<std::mutex> lock(m_previewMutex);
                    m_previewCv.wait(lock, [this]() { return m_previewStop || m_previewPending.has_value(); });
                    if (m_previewStop) break;
                    request = std::move(*m_previewPending);
                    m_previewPending.reset();
                    m_activePreviewCancel = request.cancel;
                }
                if (!request.timeline || !request.cancel) continue;
                auto cancelRequested = [&]() { return m_previewStop || request.cancel->load() || !alive->alive.load(); };
                if (cancelRequested()) continue;

                bool opened = session.IsOpen();
                if (opened && (request.reopen || openedPackage != request.packageDirUtf8))
                {
                    session.Close();
                    opened = false;
                }
                if (!opened)
                {
                    TimelinePreviewOpenOptions options;
                    options.width = request.width;
                    options.height = request.height;
                    options.includeCamera = true;
                    // The motion-blur sub-frames are sampled over the export frame interval.
                    options.fps = request.fps;
                    ErrorInfo err = session.Open(request.packageDirUtf8, *request.timeline, options, request.cancel.get());
                    if (!alive->alive.load()) break;
                    if (cancelRequested()) { session.Close(); continue; }
                    opened = err.Ok();
                    openedPackage = request.packageDirUtf8;
                    boundTimeline.reset();
                    uint32_t srcW = 0;
                    uint32_t srcH = 0;
                    std::vector<std::string> warnings;
                    bool hasCamera = false;
                    bool hasOverlays = false;
                    bool hasBakedCursor = false;
                    if (opened)
                    {
                        session.PrimarySourceSize(srcW, srcH);
                        hasCamera = session.HasCamera();
                        hasOverlays = session.HasOverlays();
                        hasBakedCursor = session.HasBakedCursorTrack();
                        warnings = session.Warnings();
                    }
                    const bool ok = opened;
                    const std::string message = err.Ok() ? std::string() : err.message;
                    std::weak_ptr<TimelineEditorWindow> weak = weak_from_this();
                    auto dq = m_dq;
                    auto token = alive;
                    if (dq)
                    {
                        dq.TryEnqueue([weak, token, ok, message, srcW, srcH, hasCamera, hasOverlays, hasBakedCursor, warnings]() mutable
                        {
                            auto self = weak.lock();
                            if (!self || !token->alive.load() || self->m_closed) return;
                            self->OnPreviewOpened(ok, message, srcW, srcH, hasCamera, hasOverlays, hasBakedCursor, std::move(warnings));
                        });
                    }
                    if (!opened) continue;
                }
                if (boundTimeline.get() != request.timeline.get())
                {
                    ErrorInfo err = session.SetTimeline(*request.timeline);
                    if (!err.Ok())
                    {
                        std::weak_ptr<TimelineEditorWindow> weak = weak_from_this();
                        auto dq = m_dq;
                        auto token = alive;
                        std::string message = err.message;
                        if (dq)
                        {
                            dq.TryEnqueue([weak, token, message]()
                            {
                                auto self = weak.lock();
                                if (!self || !token->alive.load() || self->m_closed) return;
                                self->OnPreviewFailed(message);
                            });
                        }
                        continue;
                    }
                    boundTimeline = request.timeline;
                }
                if (request.width && request.height &&
                    (request.width != session.Width() || request.height != session.Height()))
                {
                    session.SetOutputSize(request.width, request.height);
                }
                if (cancelRequested()) continue;

                TimelinePreviewFrameResult frame = session.RenderFrame(request.time100ns, nullptr, request.cancel.get());
                if (!alive->alive.load()) break;
                if (frame.cancelled || (!frame.success && cancelRequested())) continue;

                std::weak_ptr<TimelineEditorWindow> weak = weak_from_this();
                auto dq = m_dq;
                auto token = alive;
                const uint64_t epoch = request.epoch;
                if (dq)
                {
                    dq.TryEnqueue([weak, token, epoch, frame = std::move(frame)]() mutable
                    {
                        auto self = weak.lock();
                        if (!self || !token->alive.load() || self->m_closed) return;
                        self->OnPreviewFrame(epoch, std::move(frame));
                    });
                }
            }
            {
                std::lock_guard<std::mutex> lock(m_previewMutex);
                m_activePreviewCancel = nullptr;
            }
            session.Close();
        }
        if (SUCCEEDED(hrInit)) CoUninitialize();
    }

    inline void TimelineEditorWindow::ComputePreviewSize()
    {
        double areaW = 0.0;
        double areaH = 0.0;
        if (m_monitorGrid)
        {
            areaW = m_monitorGrid.ActualWidth();
            areaH = m_monitorGrid.ActualHeight();
        }
        const uint32_t boxW = m_layout.lowResPreview ? 960u : 1920u;
        const uint32_t boxH = m_layout.lowResPreview ? 540u : 1080u;
        uint32_t targetSrcW = m_primaryW;
        uint32_t targetSrcH = m_primaryH;
        if (m_timeline && !IsSceneIdentity(m_timeline->scene) && m_primaryW >= 2u && m_primaryH >= 2u)
        {
            const ResolvedCanvasDimensions rcd = ResolveTimelineExportCanvasDimensions(
                *m_timeline, m_primaryW, m_primaryH, TimelineExportResolution::Original, VideoCodec::Hevc);
            if (rcd.width >= 2u && rcd.height >= 2u)
            {
                targetSrcW = rcd.width;
                targetSrcH = rcd.height;
            }
        }
        uint32_t fitW = 0;
        uint32_t fitH = 0;
        te::TeFitEven(targetSrcW, targetSrcH, boxW, boxH, fitW, fitH);
        // Never render more pixels than the monitor area can show (DIPs x 1.5
        // head-room for high-DPI displays), but keep a readable minimum.
        if (areaW >= 16.0 && areaH >= 16.0)
        {
            const uint32_t capW = static_cast<uint32_t>(areaW * 1.5) & ~1u;
            const uint32_t capH = static_cast<uint32_t>(areaH * 1.5) & ~1u;
            if (capW >= 320u && capH >= 180u)
            {
                te::TeFitEven(fitW, fitH, capW, capH, fitW, fitH);
            }
        }
        fitW = (std::max)(180u, fitW);
        fitH = (std::max)(180u, fitH);
        if (fitW == m_previewW && fitH == m_previewH) return;
        m_previewW = fitW;
        m_previewH = fitH;
        UpdateMonitorOverlaySize();
        UpdateStatusBar();
        RequestPreviewFrame(m_hover100ns >= 0 ? m_hover100ns : m_playhead100ns, false);
    }

    inline void TimelineEditorWindow::OnPreviewOpened(bool ok, const std::string& error, uint32_t srcW, uint32_t srcH,
        bool hasCamera, bool hasOverlays, bool hasBakedCursor, std::vector<std::string> warnings)
    {
        m_previewOpened = ok;
        m_previewOpenPackage = m_packageDirUtf8;
        m_previewHasCamera = hasCamera;
        m_previewHasOverlays = hasOverlays;
        m_previewHasBakedCursor = hasBakedCursor;
        for (const std::string& warning : warnings)
        {
            LogWarn("[timeline-editor] preview: " + warning);
        }
        if (!ok)
        {
            OnPreviewFailed(error.empty() ? TrS("\u672A\u77E5\u9519\u8BEF") : error);
            return;
        }
        m_previewError.clear();
        if ((srcW && srcH) && (srcW != m_primaryW || srcH != m_primaryH))
        {
            m_primaryW = srcW;
            m_primaryH = srcH;
            ComputePreviewSize();
            UpdateInspector();
            RefreshExportEstimate();
            UpdateFocusBoard();
        }
        UpdateMonitorHint();
        UpdateStatusBar();
    }

    inline void TimelineEditorWindow::OnPreviewFrame(uint64_t epoch, TimelinePreviewFrameResult frame)
    {
        if (m_closed || m_closingStarted) return;
        if (epoch < m_shownEpoch) return;    // a newer frame is already on screen
        if (!frame.success)
        {
            if (frame.cancelled) return;
            OnPreviewFailed(frame.error.message.empty() ? TrS("\u6E32\u67D3\u5931\u8D25") : frame.error.message);
            return;
        }
        if (!frame.bgraPixels.empty() && frame.width && frame.height)
        {
            m_shownEpoch = epoch;
            m_monitorBitmap = te::TeBitmapFromBgra(frame.bgraPixels.data(), frame.width, frame.height, m_monitorBitmap);
            if (m_monitorImage && m_monitorBitmap)
            {
                m_monitorImage.Source(m_monitorBitmap);
                // The image starts collapsed (BuildMonitor) and was never made
                // visible in v0.8, so the monitor showed only the "opening"
                // hint; show it with the first frame.
                m_monitorImage.Visibility(te::xaml::Visibility::Visible);
                m_shown100ns = frame.timeline100ns;
                m_framesRendered.fetch_add(1);
            }
            const bool sizeChanged = frame.width != m_previewW || frame.height != m_previewH;
            m_previewW = frame.width;
            m_previewH = frame.height;
            if (sizeChanged) UpdateMonitorOverlaySize();
        }
        m_previewError.clear();
        m_framePending = false;
        const bool gpuBefore = m_lastFrameUsedGpu;
        m_lastFrameUsedGpu = frame.usedHardwareGpu;
        m_lastFrameComposited = frame.compositorApplied;
        m_lastFrameHasPip = frame.cameraPipApplied;
        m_lastFrameClipIndex = frame.clipIndex;
        m_lastFrameKind = frame.clipKind;
        m_lastFrameMotionApplied = frame.motionApplied;
        m_lastFrameMotionSubframes = frame.motionSubframes;
        m_lastFrameMotionSupersample = frame.supersample;
        m_lastFrameSceneApplied = frame.sceneApplied;
        m_lastFrameVisualApplied = frame.sceneApplied && m_timeline && !IsVisualIdentity(m_timeline->visual);
        // v0.14: the element boxes of the frame on screen drive the monitor overlay.
        m_lastFrameHtmlApplied = frame.htmlApplied;
        m_lastFrameHtmlLayers = std::move(frame.htmlLayers);
        for (const std::string& warning : frame.warnings)
        {
            LogWarn("[timeline-editor] preview frame: " + warning);
        }
        UpdateMonitorHint();
        UpdateFocusBoard();
        UpdateSceneOverlays();
        // The hardware / software quality hint depends on the renderer.
        if (gpuBefore != m_lastFrameUsedGpu && m_timeline && te_motion::HasMotion(*m_timeline)) UpdateMotionInspector();
        if (m_framesRendered.load() % 10u == 0u) UpdateStatusBar();
    }

    inline void TimelineEditorWindow::OnPreviewFailed(const std::string& error)
    {
        const bool changed = m_previewError != error;
        m_previewError = error;
        m_framePending = false;
        LogError("[timeline-editor] preview failed: " + error);
        UpdateMonitorHint();
        if (changed)
        {
            UpdateInspector();
            UpdateStatusBar();
        }
    }
// ---- from te_defs_F.inc ----

    // =======================================================================
    // TimelineEditorWindow — export (estimate / background job / progress /
    // cancel with bounded wait / completion notification)
    // =======================================================================

    inline void TimelineEditorWindow::EnsureHevcCapability()
    {
        if (m_hevcChecked) return;
        m_hevcChecked = true;
        try
        {
            m_hevcAvailable = QueryEncoderCapabilities().hevcHardwareAvailable;
        }
        catch (...)
        {
            m_hevcAvailable = false;
        }
    }

    inline TimelineExportOptions TimelineEditorWindow::BuildExportOptions(bool rangeOnly, const std::string& tempTag, bool estimateOnly) const
    {
        TimelineExportOptions options;
        if (rangeOnly)
        {
            int64_t start100ns = 0;
            int64_t end100ns = 0;
            if (SelectedContiguousRange(start100ns, end100ns))
            {
                options.rangeStart100ns = start100ns;
                options.rangeEnd100ns = end100ns;
            }
        }
        int resolution = m_expResolutionIndex;
        if (resolution < 0 || resolution > 3) resolution = 0;
        options.resolution = static_cast<TimelineExportResolution>(resolution);
        options.fps = m_expFpsIndex == 1 ? 60u : 30u;
        options.codec = m_expCodecIndex == 1 ? VideoCodec::Hevc : VideoCodec::H264;
        int quality = m_expQualityIndex;
        if (quality < 0 || quality > 2) quality = 1;
        options.quality = static_cast<TimelineExportQuality>(quality);
        options.tempFileTag = tempTag;
        options.estimateOnly = estimateOnly;
        // v0.14: the idle pre-render cache is reused by default (the lossless
        // fast path still wins when the project is eligible); the toolbar
        // toggle turns both the scheduler and the reuse off.
        options.usePrerenderCache = m_layout.prerenderCacheEnabled;
        return options;
    }

    inline bool TimelineEditorWindow::SelectedContiguousRange(int64_t& start100ns, int64_t& end100ns) const
    {
        start100ns = 0;
        end100ns = 0;
        if (!m_timeline || m_selection.empty()) return false;
        std::vector<int> indices;
        indices.reserve(m_selection.size());
        for (const std::string& id : m_selection)
        {
            int index = -1;
            for (size_t i = 0; i < m_timeline->clips.size(); ++i)
            {
                if (m_timeline->clips[i].id == id)
                {
                    index = static_cast<int>(i);
                    break;
                }
            }
            if (index < 0) return false;
            indices.push_back(index);
        }
        std::sort(indices.begin(), indices.end());
        for (size_t i = 1; i < indices.size(); ++i)
        {
            if (indices[i] != indices[i - 1] + 1) return false;
        }
        const EditClip& first = m_timeline->clips[static_cast<size_t>(indices.front())];
        const EditClip& last = m_timeline->clips[static_cast<size_t>(indices.back())];
        if (last.TimelineEnd100ns() <= first.timelineStart100ns) return false;
        start100ns = first.timelineStart100ns;
        end100ns = last.TimelineEnd100ns();
        return true;
    }

    inline bool TimelineEditorWindow::StartExport(bool rangeOnly)
    {
        if (m_exportState == ExportState::Running)
        {
            SetStatus(TrS("\u5DF2\u6709\u5BFC\u51FA\u4EFB\u52A1\u5728\u8FD0\u884C"));
            return false;
        }
        if (!m_timeline || m_timeline->clips.empty())
        {
            SetStatus(TrS("\u65F6\u95F4\u7EBF\u4E3A\u7A7A\uFF0C\u65E0\u6CD5\u5BFC\u51FA"));
            return false;
        }
        if (rangeOnly)
        {
            int64_t start100ns = 0;
            int64_t end100ns = 0;
            if (!SelectedContiguousRange(start100ns, end100ns))
            {
                SetStatus(TrS("\u8BF7\u5148\u9009\u4E2D\u8FDE\u7EED\u7684\u7247\u6BB5\u8303\u56F4"));
                return false;
            }
        }
        EnsureHevcCapability();
        CommitLiveSpeed();               // the export must see the slider's current speed
        CommitMotionLive();
        CommitSceneLive();
        if (m_dirty) FlushSave();

        const std::string dir = m_host.exportDirUtf8.empty() ? GetDefaultVideosDirUtf8() : m_host.exportDirUtf8;
        ErrorInfo made = EnsureDirectoryExists(dir);
        if (made.Ok()) made = CheckDirectoryWritable(dir);
        if (!made.Ok())
        {
            SetStatus(TrS("\u5BFC\u51FA\u76EE\u5F55\u4E0D\u53EF\u7528"));
            ShowMessage(TrSource(L"\u65E0\u6CD5\u5BFC\u51FA"),
                TrSource(L"\u5BFC\u51FA\u76EE\u5F55\u4E0D\u53EF\u7528\uFF1A\n") + mortalsc::Utf8ToWide(dir) + L"\n" + mortalsc::Utf8ToWide(made.message));
            return false;
        }

        auto job = std::make_shared<ExportJob>();
        job->generation = m_exportGen.fetch_add(1) + 1;
        job->packageDirUtf8 = m_packageDirUtf8;
        job->timeline = m_timeline;
        job->rangeOnly = rangeOnly;
        job->outputPathUtf8 = BuildUniqueRecordingFilePath(dir);
        job->tempFileTag = "tle" + std::to_string(::GetCurrentProcessId()) + "_" + std::to_string(job->generation);
        job->tempPathUtf8 = job->outputPathUtf8 + "." + job->tempFileTag + ".partial.mp4";
        {
            std::error_code ec;
            job->outputExistedBefore = std::filesystem::exists(mortalsc::PathFromUtf8(job->outputPathUtf8), ec);
        }
        job->options = BuildExportOptions(rangeOnly, job->tempFileTag, false);
        ErrorInfo valid = ValidateTimelineExportOptions(job->options, *job->timeline);
        if (!valid.Ok())
        {
            SetStatus(TrS("\u5BFC\u51FA\u53C2\u6570\u65E0\u6548"));
            ShowMessage(TrSource(L"\u65E0\u6CD5\u5BFC\u51FA"), TrSource(L"\u5BFC\u51FA\u53C2\u6570\u65E0\u6548\uFF1A") + mortalsc::Utf8ToWide(valid.message));
            return false;
        }

        if (m_exportThread.joinable() && m_exportThread.get_id() != std::this_thread::get_id()) m_exportThread.join();
        m_exportJob = job;
        m_exportState = ExportState::Running;
        m_exportLastError.clear();
        m_exportLastPath.clear();
        m_exportLastPercent = -1;
        m_exportStripVisible = true;
        SetExportPanelVisible(false);
        SetShortcutSheetVisible(false);
        SetStatus(rangeOnly ? TrS("\u6B63\u5728\u5BFC\u51FA\u6240\u9009\u8303\u56F4\u2026") : TrS("\u6B63\u5728\u5BFC\u51FA\u6574\u4E2A\u65F6\u95F4\u7EBF\u2026"));
        UpdateExportStrip();
        UpdateToolbarState();
        UpdateStatusBar();
        LogInfo("[timeline-editor] export start -> " + job->outputPathUtf8 + (rangeOnly ? " (range)" : " (whole)"));

        m_exportThread = std::thread([job, weak = weak_from_this(), alive = m_alive, dq = m_dq]()
        {
            TimelineEditorWindow::RunExportJob(job, weak, alive, dq);
        });
        return true;
    }

    inline void TimelineEditorWindow::RunExportJob(std::shared_ptr<ExportJob> job, std::weak_ptr<TimelineEditorWindow> weak,
        std::shared_ptr<te_detail::AliveToken> alive, te::dqns::DispatcherQueue dq)
    {
        if (!job || !job->timeline) return;
        TimelineExportOptions options = job->options;
        options.cancelFlag = &job->cancel;
        options.progressCallback = [job, weak, alive, dq](double progress)
        {
            const int pct = std::clamp(static_cast<int>(std::lround(progress * 100.0)), 0, 100);
            const int prev = job->lastPercent.load();
            if (pct <= prev) return;
            const int64_t now = te_detail::Now100ns();
            if (pct < 100 && prev >= 0 && now - job->lastProgressMs.load() < 1'000'000LL) return;   // <= 10 UI updates / s
            job->lastPercent.store(pct);
            job->lastProgressMs.store(now);
            if (!dq || !alive->alive.load()) return;
            const uint64_t generation = job->generation;
            dq.TryEnqueue([weak, alive, generation, pct]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed) return;
                self->OnExportProgress(generation, pct);
            });
        };
        TimelineExportResult result{};
        try
        {
            result = ExportEditTimelineToMp4(job->packageDirUtf8, *job->timeline, job->outputPathUtf8, &options);
        }
        catch (const std::exception& ex)
        {
            result = TimelineExportResult{};
            result.error = ErrorInfo::Make(ErrorCode::RuntimeError, std::string(TrS("\u5BFC\u51FA\u7EBF\u7A0B\u5F02\u5E38\uFF1A")) + ex.what());
        }
        catch (...)
        {
            result = TimelineExportResult{};
            result.error = ErrorInfo::Make(ErrorCode::RuntimeError, TrS("\u5BFC\u51FA\u7EBF\u7A0B\u5F02\u5E38"));
        }
        if (job->cancel.load()) result.cancelled = true;
        if (result.cancelled || !result.success)
        {
            // Only this job's staging temp and its own (never pre-existing) target.
            te_detail::RemoveExportJobFiles(job->tempPathUtf8, job->outputPathUtf8, job->outputExistedBefore);
        }
        job->result = std::move(result);
        job->finished.store(true);
        job->threadDone.store(true);
        if (!dq || !alive->alive.load()) return;
        const uint64_t generation = job->generation;
        dq.TryEnqueue([weak, alive, generation]()
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed) return;
            self->OnExportFinished(generation);
        });
    }

    inline void TimelineEditorWindow::OnExportProgress(uint64_t generation, int percent)
    {
        if (!m_exportJob || m_exportJob->generation != generation) return;
        if (m_exportState != ExportState::Running) return;
        m_exportLastPercent = percent;
        UpdateExportStrip();
    }

    inline void TimelineEditorWindow::OnExportFinished(uint64_t generation)
    {
        const std::shared_ptr<ExportJob> job = m_exportJob;
        if (!job || job->generation != generation || job->generation != m_exportGen.load()) return;
        if (m_exportState != ExportState::Running) return;   // already delivered (e.g. by CancelExportInternal)
        const bool shuttingDown = m_closed || m_closingStarted;
        if (job->threadDone.load() && m_exportThread.joinable() && m_exportThread.get_id() != std::this_thread::get_id())
        {
            m_exportThread.join();
        }
        const TimelineExportResult& result = job->result;
        if (result.cancelled || job->cancel.load())
        {
            m_exportState = ExportState::Cancelled;
            m_exportLastError.clear();
            m_exportLastPath.clear();
            m_exportLastPercent = -1;
            SetStatus(TrS("\u5DF2\u53D6\u6D88\u5BFC\u51FA\uFF0C\u672A\u5B8C\u6210\u7684\u6587\u4EF6\u5DF2\u6E05\u7406"));
            LogInfo("[timeline-editor] export cancelled: " + job->outputPathUtf8);
        }
        else if (result.success)
        {
            m_exportState = ExportState::Completed;
            m_exportLastPath = result.outputPath.empty() ? job->outputPathUtf8 : result.outputPath;
            m_exportLastError.clear();
            m_exportLastPercent = 100;
            SetStatus(TrS("\u5BFC\u51FA\u5B8C\u6210\uFF1A") + te_detail::FileNameOf(m_exportLastPath) +
                TrS("\uFF08") + FormatFileSizeHuman(result.fileSizeBytes) + TrS("\uFF09"));
            LogInfo("[timeline-editor] export finished: " + m_exportLastPath + " bytes=" +
                std::to_string(result.fileSizeBytes) + " frames=" + std::to_string(result.videoFramesWritten) +
                " fastPath=" + std::to_string(result.usedFastPath ? 1 : 0));
            NotifyExportFinishedHost(*job);
            if (!m_host.automation && !shuttingDown)
            {
                // System notification sound (no bundled asset).
                PlaySoundW(L"SystemNotification", nullptr, SND_ALIAS | SND_ASYNC | SND_NODEFAULT);
            }
        }
        else
        {
            m_exportState = ExportState::Failed;
            m_exportLastError = result.error.message;
            m_exportLastPath.clear();
            m_exportLastPercent = -1;
            SetStatus(TrS("\u5BFC\u51FA\u5931\u8D25\uFF1A") + result.error.message);
            LogError("[timeline-editor] export failed: " + result.error.message);
        }
        for (const std::string& warning : result.warnings)
        {
            LogWarn("[timeline-editor] export: " + warning);
        }
        m_exportStripVisible = true;
        UpdateExportStrip();
        UpdateToolbarState();
        UpdateStatusBar();
        UpdateInspector();
        if (m_exportState == ExportState::Failed && !m_host.automation && !shuttingDown)
        {
            ShowMessage(TrSource(L"\u5BFC\u51FA\u5931\u8D25"),
                TrSource(L"\u5BFC\u51FA\u5931\u8D25\uFF1A\n") + mortalsc::Utf8ToWide(result.error.message) +
                TrSource(L"\n\n\u8F93\u51FA\uFF1A") + mortalsc::Utf8ToWide(job->outputPathUtf8));
        }
    }

    inline void TimelineEditorWindow::CancelExport()
    {
        const std::shared_ptr<ExportJob> job = m_exportJob;
        if (m_exportState != ExportState::Running || !job) return;
        job->cancel.store(true);
        SetStatus(TrS("\u6B63\u5728\u53D6\u6D88\u5BFC\u51FA\u2026"));
        UpdateExportStrip();
        UpdateToolbarState();
    }

    inline void TimelineEditorWindow::CancelExportInternal(bool waitForThread)
    {
        const std::shared_ptr<ExportJob> job = m_exportJob;
        if (job && !job->finished.load())
        {
            job->cancel.store(true);
            if (waitForThread)
            {
                // Bounded wait: the encoder checks the flag between frames, so this
                // returns quickly in practice; 5 s is the hard ceiling on close.
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (!job->finished.load() && std::chrono::steady_clock::now() < deadline)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            }
        }
        if (job && job->finished.load() && m_exportState == ExportState::Running && !m_closed && !m_closingStarted)
        {
            // The job completed while we waited: deliver its outcome (completion
            // strip / failure cleanup) before the caller moves on.
            OnExportFinished(job->generation);
        }
        const bool done = !job || job->finished.load();
        if (m_exportThread.joinable() && m_exportThread.get_id() != std::this_thread::get_id())
        {
            if (done) m_exportThread.join();
            else m_exportThread.detach();   // static body: it never touches the window
        }
        if (m_exportState == ExportState::Running)
        {
            m_exportState = ExportState::Cancelled;
            m_exportLastError.clear();
            m_exportLastPath.clear();
            m_exportLastPercent = -1;
            if (!job || !job->finished.load()) m_exportJob.reset();
        }
    }

    inline bool TimelineEditorWindow::ExportThreadRunning() const noexcept
    {
        return m_exportJob && !m_exportJob->threadDone.load();
    }

    inline void TimelineEditorWindow::DismissExportStrip()
    {
        m_exportStripVisible = false;
        UpdateExportStrip();
    }

    inline void TimelineEditorWindow::NotifyExportFinishedHost(const ExportJob& job)
    {
        (void)job;
        if (!m_host.onExportFinished) return;
        try
        {
            m_host.onExportFinished();
        }
        catch (...)
        {
        }
    }
// ---- from te_defs_G.inc ----

    // =======================================================================
    // TimelineEditorWindow — keyboard shortcuts (root KeyDown)
    // =======================================================================

    inline void TimelineEditorWindow::OnKeyDown(te::inp::KeyRoutedEventArgs const& e)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        using te::ws::VirtualKey;
        const VirtualKey key = e.Key();
        const int vk = static_cast<int>(key);
        const bool ctrl = te_detail::IsKeyDown(VK_CONTROL);
        const bool shift = te_detail::IsKeyDown(VK_SHIFT);
        const bool alt = te_detail::IsKeyDown(VK_MENU);

        // Text-entry controls keep their own keys (typing, caret movement, Enter
        // to commit); Esc always leaves the control / overlay. Sliders are not
        // text entry: they handle their own arrow keys (marked handled), so the
        // command keys (Space, Ctrl+Z, ...) keep working after a slider drag —
        // the v0.9 inspector holds a dozen motion sliders.
        bool inTextEntry = false;
        {
            x::DependencyObject node = e.OriginalSource().try_as<x::DependencyObject>();
            int depth = 0;
            while (node && depth < 16)
            {
                if (node.try_as<c::TextBox>() || node.try_as<c::ComboBox>() ||
                    node.try_as<c::PasswordBox>() || node.try_as<c::NumberBox>())
                {
                    inTextEntry = true;
                    break;
                }
                x::FrameworkElement element = node.try_as<x::FrameworkElement>();
                if (!element) break;
                node = element.Parent();   // FrameworkElement::Parent -> DependencyObject
                ++depth;
            }
        }

        if (key == VirtualKey::Escape)
        {
            // v0.11: Esc during a voice-over take discards it.
            if (m_voJob)
            {
                FinishVoiceover(false);
                SetStatus(TrS("已放弃旁白录制"));
                FocusRoot();
                e.Handled(true);
                return;
            }
            if (m_exportPanelVisible)
            {
                SetExportPanelVisible(false);
                FocusRoot();
                e.Handled(true);
                return;
            }
            // v0.15: Esc leaves the quick-command bar first when it is on top.
            if (m_aiQuickBarVisible)
            {
                SetAssistantQuickBarVisible(false);
                FocusRoot();
                e.Handled(true);
                return;
            }
            if (m_shortcutSheetVisible)
            {
                SetShortcutSheetVisible(false);
                FocusRoot();
                e.Handled(true);
                return;
            }
            if (m_playing)
            {
                SetPlaying(false);
                e.Handled(true);
                return;
            }
            if (inTextEntry) FocusRoot();
            return;
        }
        if (inTextEntry) return;
        if (ProcessAccelerator(vk, ctrl, shift, alt))
        {
            e.Handled(true);
            FocusRoot();
        }
    }

    // The accelerator command path (shared by OnKeyDown and the automation
    // smoke, which drives the real command path instead of synthesizing
    // keystrokes). Returns true when the key was consumed. v0.8 bindings are
    // unchanged; v0.9 adds Ctrl+C / Ctrl+V / Ctrl+Shift+V for motion clips.
    inline bool TimelineEditorWindow::ProcessAccelerator(int vk, bool ctrl, bool shift, bool alt)
    {
        using te::ws::VirtualKey;
        const bool slash = vk == 191 || vk == static_cast<int>(VirtualKey::Divide);   // OEM 2 / numpad Divide
        if (ctrl && slash && !alt)
        {
            SetShortcutSheetVisible(!m_shortcutSheetVisible);
            return true;
        }
        if (ctrl && !alt)
        {
            switch (vk)
            {
            case 'Z':
                if (shift) Redo(); else Undo();
                return true;
            case 'Y':
                Redo();
                return true;
            case 'S':
                SaveNow();   // sets its own status line
                return true;
            case 'E':
                SetExportPanelVisible(true, false);
                return true;
            case 'K':
                // v0.15: quick-command bar of the editing assistant.
                SetAssistantQuickBarVisible(!m_aiQuickBarVisible);
                return true;
            case 'C':
                CopyMotionClipSelected();
                return true;
            case 'V':
                PasteMotionClip(shift);
                return true;
            case '0':
            case VK_NUMPAD0:
                ZoomToFit();
                return true;
            default:
                break;
            }
            return false;
        }
        if (alt)
        {
            if (vk == 'X')
            {
                SetExportPanelVisible(true, true);
                return true;
            }
            return false;
        }
        if (m_exportPanelVisible)
        {
            if (vk == static_cast<int>(VirtualKey::Enter))
            {
                StartExport(m_expRangeOnly);
                return true;
            }
            return false;
        }
        if (m_shortcutSheetVisible)
        {
            if (vk == static_cast<int>(VirtualKey::Enter) || vk == VK_SPACE)
            {
                SetShortcutSheetVisible(false);
                return true;
            }
            return false;
        }

        switch (vk)
        {
        case VK_SPACE:
            // v0.11: Space during a voice-over take stops it and places the clip.
            if (m_voJob)
            {
                FinishVoiceover(true);
                return true;
            }
            SetPlaying(!m_playing);
            return true;
        case VK_LEFT:
            StepPlayhead(-(shift ? 5 : 1) * FrameStep100ns());
            m_timelineCtl.ScrollToPlayhead();
            return true;
        case VK_RIGHT:
            StepPlayhead((shift ? 5 : 1) * FrameStep100ns());
            m_timelineCtl.ScrollToPlayhead();
            return true;
        case VK_HOME:
            SetPlayhead100ns(0);
            m_timelineCtl.ScrollToPlayhead();
            return true;
        case VK_END:
            SetPlayhead100ns(Duration100ns());
            m_timelineCtl.ScrollToPlayhead();
            return true;
        case 'S':
            SplitAtPlayhead();
            return true;
        case 'D':
        case VK_DELETE:
            // A selected motion, camera motion, visual, audio, subtitle or HTML motion item takes precedence over the main-track clip.
            if (!m_motionSel.Empty()) RemoveMotionClipSelected();
            else if (!m_camMotionSelId.empty()) RemoveCameraMotionClipSelected();
            else if (!m_visualSelId.empty()) RemoveVisualClipSelected();
            else if (!m_htmlSelId.empty())
            {
                // v0.14: Delete hides / restores the selected template element, otherwise removes the clip.
                if (!m_htmlSelElementId.empty()) SetHtmlElementHiddenSelected(m_htmlSelElementId, !CurrentHtmlElementEdit().hidden);
                else RemoveHtmlClipSelected();
            }
            else if (!m_audioSelId.empty()) RemoveAudioClipSelected();
            else if (!m_subSelId.empty()) RemoveSubtitleCueSelected();
            else DeleteSelected();
            return true;
        case 'Q':
            RippleTrimAtPlayhead(EditTrimSide::Before);
            return true;
        case 'W':
            RippleTrimAtPlayhead(EditTrimSide::After);
            return true;
        case 'F':
            InsertFreezeAtPlayhead(te::kTeDefaultFreezeSec);
            return true;
        case 'B':
            InsertBlackAtPlayhead(te::kTeDefaultBlackSec);
            return true;
        case 'M':
            ToggleMarkerAtPlayhead();
            return true;
        case VK_ADD:
        case 187:   // OEM plus on US layouts
            m_timelineCtl.ZoomBy(1.5);
            return true;
        case VK_SUBTRACT:
        case 189:   // OEM minus on US layouts
            m_timelineCtl.ZoomBy(1.0 / 1.5);
            return true;
        default:
            break;
        }
        return false;
    }
    // ==== TE_DEFINITIONS_END ====
    // =======================================================================
    // v0.9 camera motion — definitions
    //
    // Every motion edit goes through te_motion (pure functions over the
    // immutable EditTimeline) and lands in the window through the same
    // ApplyTimeline / EditHistory funnel as the v0.8 clip edits, so undo /
    // redo, autosave and the schema-2 file come for free. Slider, focus-board
    // and lane drags are "live" edits: the model is updated immediately and
    // one history entry is recorded when the gesture ends (commit timer or the
    // next command that needs a settled history) — the speed-slider pattern.
    // =======================================================================

    namespace te_motion_ui
    {
        inline te::ctl::ComboBox MakeCombo(const std::vector<std::wstring>& items, double fontSize = 12.0)
        {
            te::ctl::ComboBox combo;
            combo.HorizontalAlignment(te::xaml::HorizontalAlignment::Stretch);
            combo.FontSize(fontSize);
            for (const auto& it : items) combo.Items().Append(winrt::box_value(winrt::hstring(it)));
            return combo;
        }

        inline te::ctl::CheckBox MakeCheck(const std::wstring& text, double fontSize = 12.0)
        {
            te::ctl::CheckBox box;
            box.Content(winrt::box_value(winrt::hstring(text)));
            box.FontSize(fontSize);
            box.VerticalAlignment(te::xaml::VerticalAlignment::Center);
            return box;
        }

        inline std::wstring FormatValue(double v, int decimals, const std::wstring& suffix)
        {
            wchar_t buf[64]{};
            swprintf_s(buf, L"%.*f%s", decimals, v, suffix.c_str());
            return buf;
        }

        inline std::wstring SecondsText(int64_t t100ns)
        {
            wchar_t buf[32]{};
            swprintf_s(buf, L"%.3f", static_cast<double>(t100ns) / static_cast<double>(te::kTeSec));
            return buf;
        }

        // Clip of the kind starting exactly at `at` (ids are minted by the core,
        // so a fresh paste is found by its position).
        inline std::string MotionIdAtStart(const EditTimeline& tl, MotionClipKind kind, int64_t at)
        {
            if (kind == MotionClipKind::Zoom)
            {
                for (const auto& z : tl.motion.zooms) if (z.start100ns == at) return z.id;
            }
            else
            {
                for (const auto& c : tl.motion.clips3d) if (c.start100ns == at) return c.id;
            }
            return {};
        }

        inline int KeyframeIndexOfTime(const Motion3dClip& c, int64_t rel100ns) noexcept
        {
            for (size_t i = 0; i < c.keyframes.size(); ++i)
            {
                if (c.keyframes[i].time100ns == rel100ns) return static_cast<int>(i);
            }
            return -1;
        }

        // Hand cursor while the focus anchor can be dragged (ProtectedCursor
        // lives on the protected UIElement interface).
        inline void SetHandCursor(const te::xaml::UIElement& element, bool hand) noexcept
        {
            if (!element) return;
            try
            {
                te::xaml::IUIElementProtected protectedElement = element.as<te::xaml::IUIElementProtected>();
                if (hand) protectedElement.ProtectedCursor(te::mi::InputSystemCursor::Create(te::mi::InputSystemCursorShape::Hand));
                else protectedElement.ProtectedCursor(te::mi::InputCursor{ nullptr });
            }
            catch (...) {}
        }
    }

    // -----------------------------------------------------------------------
    // Selection lookups
    // -----------------------------------------------------------------------

    inline const ZoomClip* TimelineEditorWindow::SelectedZoom() const noexcept
    {
        if (!m_timeline || m_motionSel.kind != MotionClipKind::Zoom) return nullptr;
        return te_motion::FindZoom(*m_timeline, m_motionSel.id);
    }

    inline const Motion3dClip* TimelineEditorWindow::Selected3d() const noexcept
    {
        if (!m_timeline || m_motionSel.kind != MotionClipKind::ThreeD) return nullptr;
        return te_motion::Find3d(*m_timeline, m_motionSel.id);
    }

    // The anchor is draggable only while the shown frame sits inside the
    // selected zoom clip and no 3D / opening pose warps the picture (a warped
    // quad has no single focus point to drag).
    inline bool TimelineEditorWindow::ZoomClipDraggable() const noexcept
    {
        const ZoomClip* z = SelectedZoom();
        return z && m_shown100ns >= z->start100ns && m_shown100ns < z->End100ns()
            && m_focusGeom.valid && !m_focusGeom.threeDActive;
    }

    // -----------------------------------------------------------------------
    // Live edits
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::SetMotionLiveStatus(const std::string& status)
    {
        m_motionLiveStatus = status;
    }

    inline bool TimelineEditorWindow::ApplyMotionLive(Result<EditTimeline> next, const std::string& failureStatus)
    {
        if (!m_timeline) return false;
        if (!next.Ok())
        {
            if (!failureStatus.empty()) SetStatus(failureStatus + next.error.message);
            return false;
        }
        if (!m_motionLive)
        {
            m_motionLive = true;
            m_motionLiveBase = m_timeline;
        }
        m_timeline = std::make_shared<EditTimeline>(std::move(next.value));
        m_dirty = true;
        AfterTimelineChanged(false);
        if (m_motionCommitTimer)
        {
            m_motionCommitTimer.Stop();
            m_motionCommitTimer.Start();
        }
        return true;
    }

    inline void TimelineEditorWindow::CommitMotionLive()
    {
        if (m_motionCommitTimer) m_motionCommitTimer.Stop();
        if (!m_motionLive) return;
        m_motionLive = false;
        const std::string status = m_motionLiveStatus;
        m_motionLiveStatus.clear();
        if (m_timeline && m_motionLiveBase && m_timeline != m_motionLiveBase)
        {
            m_history.Push(m_timeline);
            m_dirty = true;
            ScheduleSave();
            SetStatus(status.empty() ? std::string(TrS("已更新运镜")) : status);
        }
        m_motionLiveBase.reset();
        UpdateToolbarState();
    }

    // -----------------------------------------------------------------------
    // Motion selection / lane interaction
    // -----------------------------------------------------------------------

    inline bool TimelineEditorWindow::SelectMotionClip(MotionClipKind kind, const std::string& id)
    {
        if (!m_timeline || !te_motion::ClipExists(*m_timeline, kind, id)) return false;
        m_motionSel.Set(kind, id);
        m_3dKeyframeIndex = 0;
        // The main-track selection and the motion selection are exclusive: the
        // inspector shows exactly one of them.
        m_pendingSelection.clear();
        if (!m_selection.empty())
        {
            m_selection.clear();
            m_timelineCtl.SetSelection({});
        }
        // v0.11: likewise exclusive with the audio clip selection.
        if (!m_audioSelId.empty())
        {
            m_audioSelId.clear();
            m_timelineCtl.SetAudioSelection(std::string());
        }
        m_timelineCtl.SetMotionSelection(kind, id);
        // v0.12: the visual clip selection is exclusive with the motion selection.
        if (!m_visualSelId.empty())
        {
            m_visualSelId.clear();
            m_timelineCtl.SetVisualSelection(std::string());
        }
        // v0.13: exclusive with the subtitle cue selection as well.
        if (!m_subSelId.empty())
        {
            ClearSubtitleSelection();
        }
        // v0.14: ... and with the HTML motion clip selection.
        if (!m_htmlSelId.empty() || !m_pendingHtmlSelId.empty())
        {
            m_htmlSelId.clear();
            m_pendingHtmlSelId.clear();
            m_htmlSelElementId.clear();
            m_timelineCtl.SetHtmlSelection(std::string());
        }
        int64_t start = 0;
        int64_t end = 0;
        if (kind == MotionClipKind::Zoom)
        {
            const ZoomClip* z = te_motion::FindZoom(*m_timeline, id);
            start = z->start100ns;
            end = z->End100ns();
        }
        else
        {
            const Motion3dClip* c = te_motion::Find3d(*m_timeline, id);
            start = c->start100ns;
            end = c->End100ns();
        }
        // Bring the playhead into the clip unless it already shows a frame of it.
        if (m_playhead100ns < start || m_playhead100ns >= end) SetPlayhead100ns(start);
        UpdateInspector();
        UpdateToolbarState();
        UpdateFocusBoard();
        UpdateVisualOverlays();
        return true;
    }

    inline void TimelineEditorWindow::ClearMotionSelection()
    {
        if (m_motionSel.Empty()) return;
        m_motionSel.Clear();
        m_3dKeyframeIndex = 0;
        m_focusDragging = false;
        m_timelineCtl.SetMotionSelection(MotionClipKind::Zoom, std::string());
        UpdateInspector();
        UpdateToolbarState();
        UpdateFocusBoard();
    }

    inline void TimelineEditorWindow::OnMotionClipClicked(MotionClipKind kind, const std::string& id, bool ctrl)
    {
        if (ctrl && m_motionSel.Is(kind, id)) ClearMotionSelection();
        else SelectMotionClip(kind, id);
    }

    inline void TimelineEditorWindow::OnMotionLaneCreate(MotionClipKind kind, int64_t start100ns, int64_t duration100ns)
    {
        const double durSec = duration100ns > 0
            ? te_motion::ToSec(duration100ns)
            : (kind == MotionClipKind::Zoom ? te_motion::kDefaultZoomDurationSec : te_motion::kDefault3dDurationSec);
        AddMotionClip(kind, start100ns, durSec, nullptr);
    }

    inline void TimelineEditorWindow::OnMotionClipDrag(MotionClipKind kind, const std::string& id, int64_t start100ns, int64_t duration100ns, bool final)
    {
        if (!m_timeline) return;
        const Result<EditTimeline> r = kind == MotionClipKind::Zoom
            ? te_motion::SetZoomTiming(*m_timeline, id, start100ns, duration100ns)
            : te_motion::Set3dTiming(*m_timeline, id, start100ns, duration100ns);
        if (!r.Ok()) return;   // an intermediate drag state the core rejects is simply not shown
        if (!m_motionLive)
        {
            m_motionLive = true;
            m_motionLiveBase = m_timeline;
        }
        m_timeline = std::make_shared<EditTimeline>(std::move(r.value));
        m_dirty = true;
        if (final)
        {
            SetMotionLiveStatus(TrS("已调整运镜片段时机"));
            AfterTimelineChanged(false);
            CommitMotionLive();
            return;
        }
        // Light live path: rebind the lanes, the focus board and the preview;
        // the full inspector refresh happens once at the end of the gesture.
        m_timelineCtl.SetTimeline(m_timeline);
        m_timelineCtl.SetMotionSelection(kind, id);
        UpdateFocusBoard();
        RequestPreviewFrame(m_playhead100ns, false);
    }

    inline bool TimelineEditorWindow::SelectNewMotionClip(const EditTimeline& tl, MotionClipKind kind, int64_t at100ns)
    {
        const std::string id = te_motion_ui::MotionIdAtStart(tl, kind, at100ns);
        if (id.empty()) return false;
        m_pendingMotionSel.Set(kind, id);
        return true;
    }

    // -----------------------------------------------------------------------
    // Public motion API
    // -----------------------------------------------------------------------

    inline bool TimelineEditorWindow::AddMotionClip(MotionClipKind kind, int64_t start100ns, double durationSec, std::string* outId)
    {
        if (!m_timeline) return false;
        const int64_t total = Duration100ns();
        if (total <= 0)
        {
            SetStatus(TrS("时间线为空，无法新建运镜片段"));
            return false;
        }
        int64_t dur = te_motion::SecTo100(durationSec);
        dur = std::clamp<int64_t>(dur, kMotionMinClipDuration100ns, total);
        const int64_t anchor = std::clamp<int64_t>(start100ns, 0, total);
        const MotionClipboard cb = kind == MotionClipKind::Zoom
            ? te_motion::MakeZoomClipboard(anchor, dur)
            : te_motion::Make3dClipboard(anchor, dur);
        int64_t at = anchor;
        Result<EditTimeline> r = te_motion::PasteAtNextFreeSlot(*m_timeline, cb, anchor, &at);
        if (!r.Ok())
        {
            SetStatus(std::string(TrS("新建失败：")) + r.error.message);
            return false;
        }
        if (!SelectNewMotionClip(r.value, kind, at))
        {
            SetStatus(TrS("新建失败：未找到新建的运镜片段"));
            return false;
        }
        std::string id = m_pendingMotionSel.id;
        m_3dKeyframeIndex = 0;
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true,
            kind == MotionClipKind::Zoom ? TrS("已新建缩放片段（可拖动监视器上的锚点调整焦点）") : TrS("已新建 3D 运镜片段"));
        if (outId) *outId = id;
        return true;
    }

    inline bool TimelineEditorWindow::AddZoomClipAt(int64_t start100ns, double durationSec)
    {
        return AddMotionClip(MotionClipKind::Zoom, start100ns, durationSec, nullptr);
    }

    inline bool TimelineEditorWindow::Add3dClipAt(int64_t start100ns, double durationSec)
    {
        return AddMotionClip(MotionClipKind::ThreeD, start100ns, durationSec, nullptr);
    }

    inline std::string TimelineEditorWindow::AddZoomClipAtId(int64_t start100ns, double durationSec)
    {
        std::string id;
        AddMotionClip(MotionClipKind::Zoom, start100ns, durationSec, &id);
        return id;
    }

    inline std::string TimelineEditorWindow::Add3dClipAtId(int64_t start100ns, double durationSec)
    {
        std::string id;
        AddMotionClip(MotionClipKind::ThreeD, start100ns, durationSec, &id);
        return id;
    }

    inline int TimelineEditorWindow::AutoZoomClipCount() const noexcept
    {
        return m_timeline ? te_motion::CountAutoZoomClips(*m_timeline) : 0;
    }

    inline int TimelineEditorWindow::MotionClipCount(MotionClipKind kind) const noexcept
    {
        if (!m_timeline) return 0;
        return kind == MotionClipKind::Zoom
            ? static_cast<int>(m_timeline->motion.zooms.size())
            : static_cast<int>(m_timeline->motion.clips3d.size());
    }

    // One-click Auto-Zoom: same inputs as the CLI --timeline-auto-zoom command
    // (project manifest + mouse event track -> output-clock clicks ->
    // GenerateAutoZoomClips with the exporter letterbox geometry), run on the
    // background edit thread so the UI stays responsive.
    inline bool TimelineEditorWindow::GenerateAutoZoom()
    {
        if (!m_timeline || m_timeline->clips.empty())
        {
            SetStatus(TrS("时间线为空，无法生成自动缩放"));
            return false;
        }
        if (m_bgRunning.load())
        {
            SetStatus(TrS("上一个后台任务尚未完成，请稍候"));
            return false;
        }
        auto job = std::make_shared<BgEditJob>();
        job->title = TrS("正在按录制的鼠标点击生成自动缩放");
        job->failurePrefix = TrS("自动缩放失败：");
        job->motionKind = MotionClipKind::Zoom;
        std::shared_ptr<const EditTimeline> base = m_timeline;
        const std::string packageDir = m_packageDirUtf8;
        job->work = [base, packageDir](BgEditJob& j) -> bool
        {
            const te_motion::AutoZoomRequest request{};
            Result<te_motion::AutoZoomOutcome> r = te_motion::GenerateAutoZoom(*base, packageDir, request, &j.cancel);
            if (!r.Ok())
            {
                j.error = r.error.message;
                return false;
            }
            if (r.value.stats.clipsAdded == 0)
            {
                j.error = TrS("没有从录制的鼠标点击生成片段（需要工程内 events/mouse.jsonl 中的左键点击）");
                return false;
            }
            for (const ZoomClip& z : r.value.timeline.motion.zooms)
            {
                if (z.automatic)
                {
                    j.motionIdToSelect = z.id;
                    break;
                }
            }
            j.successMessage = TrS("已生成自动缩放：") + std::to_string(r.value.stats.clipsAdded) + TrS(" 个片段（") +
                std::to_string(r.value.stats.clicks) + TrS(" 次点击）");
            j.timeline = std::make_shared<EditTimeline>(std::move(r.value.timeline));
            return true;
        };
        RunBackgroundEdit(job);
        return m_bgRunning.load();
    }

    inline bool TimelineEditorWindow::ClearAutoZoom()
    {
        if (!m_timeline) return false;
        if (te_motion::CountAutoZoomClips(*m_timeline) == 0)
        {
            SetStatus(TrS("没有自动缩放片段"));
            return false;
        }
        const int removed = te_motion::CountAutoZoomClips(*m_timeline);
        Result<EditTimeline> r = te_motion::ClearAutoZoom(*m_timeline);
        if (!r.Ok())
        {
            SetStatus(TrS("清除失败：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true,
            (TrS("已清除 ") + std::to_string(removed) + TrS(" 个自动缩放片段")).c_str());
        return true;
    }

    inline bool TimelineEditorWindow::SetZoomClipProps(const ZoomClip& props)
    {
        const ZoomClip* z = SelectedZoom();
        if (!z)
        {
            SetStatus(TrS("请先选中一个缩放片段"));
            return false;
        }
        Result<EditTimeline> r = te_motion::MutateZoom(*m_timeline, z->id, [&props](ZoomClip& t)
        {
            t.zoom = props.zoom;
            t.focusX = props.focusX;
            t.focusY = props.focusY;
            t.easing = props.easing;
            t.easingParams = props.easingParams;
            t.holdMode = props.holdMode;
            t.pushZoom = props.pushZoom;
            t.transitionIn100ns = props.transitionIn100ns;
            t.transitionOut100ns = props.transitionOut100ns;
            t.label = props.label;
        });
        if (!r.Ok())
        {
            SetStatus(TrS("设置失败：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已更新缩放片段"));
        return true;
    }

    inline bool TimelineEditorWindow::SetZoomClipTiming(int64_t start100ns, int64_t duration100ns)
    {
        const ZoomClip* z = SelectedZoom();
        if (!z)
        {
            SetStatus(TrS("请先选中一个缩放片段"));
            return false;
        }
        Result<EditTimeline> r = te_motion::SetZoomTiming(*m_timeline, z->id, start100ns, duration100ns);
        if (!r.Ok())
        {
            SetStatus(TrS("设置时机失败：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已调整缩放片段时机"));
        return true;
    }

    inline bool TimelineEditorWindow::Set3dClipTiming(int64_t start100ns, int64_t duration100ns)
    {
        const Motion3dClip* c = Selected3d();
        if (!c)
        {
            SetStatus(TrS("请先选中一个 3D 运镜片段"));
            return false;
        }
        Result<EditTimeline> r = te_motion::Set3dTiming(*m_timeline, c->id, start100ns, duration100ns);
        if (!r.Ok())
        {
            SetStatus(TrS("设置时机失败：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已调整 3D 运镜片段时机"));
        return true;
    }

    inline bool TimelineEditorWindow::SetZoomClipFocus(double focusX, double focusY)
    {
        const ZoomClip* z = SelectedZoom();
        if (!z) return false;
        if (std::abs(z->focusX - focusX) < 1e-9 && std::abs(z->focusY - focusY) < 1e-9) return true;
        SetMotionLiveStatus(TrS("已调整焦点"));
        return ApplyMotionLive(te_motion::MutateZoom(*m_timeline, z->id, [focusX, focusY](ZoomClip& t)
        {
            t.focusX = focusX;
            t.focusY = focusY;
        }), TrS("设置焦点失败："));
    }

    inline bool TimelineEditorWindow::ToggleZoomAutomatic()
    {
        const ZoomClip* z = SelectedZoom();
        if (!z)
        {
            SetStatus(TrS("请先选中一个缩放片段"));
            return false;
        }
        const bool automatic = !z->automatic;
        Result<EditTimeline> r = te_motion::SetZoomAutomaticFlag(*m_timeline, z->id, automatic);
        if (!r.Ok())
        {
            SetStatus(TrS("设置失败：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true,
            automatic ? TrS("已标记为自动缩放片段") : TrS("已取消自动标记（「清除自动」不再移除它）"));
        return true;
    }

    inline bool TimelineEditorWindow::RemoveMotionClipSelected()
    {
        if (!m_timeline || m_motionSel.Empty())
        {
            SetStatus(TrS("没有选中的运镜片段"));
            return false;
        }
        Result<EditTimeline> r = mortalsc::RemoveMotionClip(*m_timeline, m_motionSel.id);
        if (!r.Ok())
        {
            SetStatus(TrS("删除失败：") + r.error.message);
            return false;
        }
        const MotionClipKind kind = m_motionSel.kind;
        m_motionSel.Clear();
        m_focusDragging = false;
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true,
            kind == MotionClipKind::Zoom ? TrS("已删除缩放片段") : TrS("已删除 3D 运镜片段"));
        return true;
    }

    inline bool TimelineEditorWindow::Set3dKeyframeValues(size_t index, const Motion3dValues& values)
    {
        const Motion3dClip* c = Selected3d();
        if (!c)
        {
            SetStatus(TrS("请先选中一个 3D 运镜片段"));
            return false;
        }
        te_motion::KeyframeEdit edit{};
        edit.values = values;
        SetMotionLiveStatus(TrS("已更新 3D 关键帧"));
        return ApplyMotionLive(te_motion::Update3dKeyframe(*m_timeline, c->id, index, edit), TrS("设置失败："));
    }

    inline bool TimelineEditorWindow::Set3dKeyframeEasing(size_t index, MotionEasing easing, const MotionEasingParams& params)
    {
        const Motion3dClip* c = Selected3d();
        if (!c)
        {
            SetStatus(TrS("请先选中一个 3D 运镜片段"));
            return false;
        }
        te_motion::KeyframeEdit edit{};
        edit.easing = easing;
        edit.easingParams = params;
        Result<EditTimeline> r = te_motion::Update3dKeyframe(*m_timeline, c->id, index, edit);
        if (!r.Ok())
        {
            SetStatus(TrS("设置失败：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已更新关键帧缓动"));
        return true;
    }

    inline bool TimelineEditorWindow::Add3dKeyframeAtPlayhead()
    {
        const Motion3dClip* c = Selected3d();
        if (!c)
        {
            SetStatus(TrS("请先选中一个 3D 运镜片段"));
            return false;
        }
        const int64_t rel = std::clamp<int64_t>(m_playhead100ns - c->start100ns, 0, c->duration100ns);
        Result<EditTimeline> r = te_motion::Add3dKeyframeAt(*m_timeline, c->id, rel);
        if (!r.Ok())
        {
            SetStatus(TrS("添加关键帧失败：") + r.error.message + TrS("（把播放头移到片段内其他位置）"));
            return false;
        }
        if (const Motion3dClip* updated = te_motion::Find3d(r.value, c->id))
        {
            const int index = te_motion_ui::KeyframeIndexOfTime(*updated, rel);
            if (index >= 0) m_3dKeyframeIndex = index;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已添加 3D 关键帧"));
        return true;
    }

    inline bool TimelineEditorWindow::Remove3dKeyframe(size_t index)
    {
        const Motion3dClip* c = Selected3d();
        if (!c)
        {
            SetStatus(TrS("请先选中一个 3D 运镜片段"));
            return false;
        }
        if (c->keyframes.size() <= 1)
        {
            SetStatus(TrS("至少保留一个关键帧"));
            return false;
        }
        Result<EditTimeline> r = te_motion::Remove3dKeyframeAt(*m_timeline, c->id, index);
        if (!r.Ok())
        {
            SetStatus(TrS("删除关键帧失败：") + r.error.message);
            return false;
        }
        m_3dKeyframeIndex = static_cast<int>(std::min<size_t>(index, c->keyframes.size() - 2));
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已删除 3D 关键帧"));
        return true;
    }

    inline size_t TimelineEditorWindow::Selected3dKeyframeCount() const noexcept
    {
        const Motion3dClip* c = Selected3d();
        return c ? c->keyframes.size() : 0;
    }

    inline bool TimelineEditorWindow::SetMotionSettings(const te_motion::SettingsEdit& edit)
    {
        if (!m_timeline) return false;
        SetMotionLiveStatus(TrS("已更新运镜设置"));
        return ApplyMotionLive(te_motion::ApplySettings(*m_timeline, edit), TrS("设置失败："));
    }

    inline bool TimelineEditorWindow::SetOpening(const te_motion::OpeningEdit& edit)
    {
        if (!m_timeline) return false;
        SetMotionLiveStatus(TrS("已更新开场"));
        return ApplyMotionLive(te_motion::ApplyOpening(*m_timeline, edit), TrS("设置失败："));
    }

    inline bool TimelineEditorWindow::CopyMotionClipSelected()
    {
        if (!m_timeline || m_motionSel.Empty())
        {
            SetStatus(TrS("请先选中一个缩放 / 3D 运镜片段"));
            return false;
        }
        Result<MotionClipboard> r = mortalsc::CopyMotionClip(*m_timeline, m_motionSel.kind, m_motionSel.id);
        if (!r.Ok())
        {
            SetStatus(TrS("复制失败：") + r.error.message);
            return false;
        }
        m_motionClipboard = std::move(r.value);
        SetStatus(m_motionSel.kind == MotionClipKind::Zoom
            ? TrS("已复制缩放片段（Ctrl+V 粘贴到播放头之后，Ctrl+Shift+V 仅粘贴属性）")
            : TrS("已复制 3D 运镜片段（Ctrl+V 粘贴到播放头之后，Ctrl+Shift+V 仅粘贴属性）"));
        UpdateInspector();
        return true;
    }

    // Full paste: right after a selected clip of the same kind, else at the
    // playhead; the paste slot rule moves it past an overlapping clip.
    inline bool TimelineEditorWindow::PasteMotionClip(bool attributesOnly)
    {
        if (!m_timeline || !m_motionClipboard)
        {
            SetStatus(TrS("剪贴板中没有运镜片段（先选中缩放 / 3D 片段按 Ctrl+C）"));
            return false;
        }
        const MotionClipboard& cb = *m_motionClipboard;
        const bool sameKindAsSelection = !m_motionSel.Empty() && (cb.kind == MotionClipKind::Zoom) == (m_motionSel.kind == MotionClipKind::Zoom);
        if (attributesOnly)
        {
            if (!sameKindAsSelection)
            {
                SetStatus(TrS("仅粘贴属性需要先选中一个同类的运镜片段"));
                return false;
            }
            Result<EditTimeline> r = mortalsc::PasteMotionAttributesOnly(*m_timeline, cb, m_motionSel.kind, m_motionSel.id);
            if (!r.Ok())
            {
                SetStatus(TrS("粘贴属性失败：") + r.error.message);
                return false;
            }
            ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已粘贴运镜属性（时机保持不变）"));
            return true;
        }
        int64_t anchor = m_playhead100ns;
        if (sameKindAsSelection)
        {
            if (const ZoomClip* z = SelectedZoom()) anchor = z->End100ns();
            else if (const Motion3dClip* c = Selected3d()) anchor = c->End100ns();
        }
        int64_t at = anchor;
        Result<EditTimeline> r = te_motion::PasteAtNextFreeSlot(*m_timeline, cb, anchor, &at);
        if (!r.Ok())
        {
            SetStatus(TrS("粘贴失败：") + r.error.message);
            return false;
        }
        if (!SelectNewMotionClip(r.value, cb.kind, at))
        {
            SetStatus(TrS("粘贴失败：未找到粘贴的运镜片段"));
            return false;
        }
        m_3dKeyframeIndex = 0;
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true,
            cb.kind == MotionClipKind::Zoom ? TrS("已粘贴缩放片段") : TrS("已粘贴 3D 运镜片段"));
        return true;
    }

    inline std::string TimelineEditorWindow::MotionSummaryUtf8() const
    {
        if (!m_timeline || !te_motion::HasMotion(*m_timeline)) return {};
        const MotionTrack& m = m_timeline->motion;
        std::wstring s;
        if (!m.zooms.empty()) s += TrSource(L"缩放 ") + std::to_wstring(m.zooms.size()) + TrSource(L" 个");
        if (!m.clips3d.empty())
        {
            if (!s.empty()) s += L" · ";
            s += L"3D " + std::to_wstring(m.clips3d.size()) + TrSource(L" 个");
        }
        if (m.opening.duration100ns > 0 && m.opening.preset != OpeningPreset::None)
        {
            if (!s.empty()) s += L" · ";
            s += TrSource(L"开场 ");
            s += te_motion::PresetLabel(m.opening.preset);
        }
        if (m.parallax.enabled) s += TrSource(L" · 视差");
        if (m.vignette.enabled) s += TrSource(L" · 暗角");
        if (m.motionBlur.enabled) s += TrSource(L" · 运动模糊 ") + std::to_wstring(m.motionBlur.subframes) + TrSource(L" 子帧");
        if (m.dof.enabled) s += TrSource(L" · 景深");
        return WideToUtf8(s);
    }

    inline std::string TimelineEditorWindow::MotionQualityHintUtf8() const
    {
        if (!m_timeline || !te_motion::HasMotion(*m_timeline)) return {};
        if (m_framesRendered.load() == 0) return TrS("首帧渲染后显示硬件 / 软件质量档位");
        return WideToUtf8(te_motion::QualityHint(m_lastFrameUsedGpu, m_timeline->motion));
    }

    // -----------------------------------------------------------------------
    // Inspector widgets
    // -----------------------------------------------------------------------

    inline te::xaml::UIElement TimelineEditorWindow::MakeMotionSliderRow(const std::wstring& caption, MotionSlider& out,
        double min, double max, double step, int decimals, std::function<void(double)> onChanged)
    {
        namespace x = te::xaml;
        auto row = te::ctl::Grid{};
        row.ColumnDefinitions().Append(te::TeColumn(84.0));
        row.ColumnDefinitions().Append(te::TeColumnStar());
        row.ColumnDefinitions().Append(te::TeColumnAuto());
        auto label = te::TeText(m_theme, caption, 11.5, true);
        label.VerticalAlignment(x::VerticalAlignment::Center);
        te::ctl::Grid::SetColumn(label, 0);
        row.Children().Append(label);
        out.decimals = decimals;
        out.min = min;
        out.max = max;
        out.slider = te::ctl::Slider{};
        out.slider.Minimum(min);
        out.slider.Maximum(max);
        out.slider.StepFrequency(step);
        out.slider.VerticalAlignment(x::VerticalAlignment::Center);
        out.value = te::TeText(m_theme, L"", 11.0, false, true);
        out.value.MinWidth(58);
        out.value.Margin(x::Thickness{ 8, 0, 0, 0 });
        te::ctl::Grid::SetColumn(out.slider, 1);
        row.Children().Append(out.slider);
        te::ctl::Grid::SetColumn(out.value, 2);
        row.Children().Append(out.value);
        MotionSlider* s = &out;
        out.slider.ValueChanged([this, s, onChanged = std::move(onChanged)](te::wf::IInspectable const&,
            te::prim::RangeBaseValueChangedEventArgs const& e)
        {
            if (s->value) s->value.Text(winrt::hstring(te_motion_ui::FormatValue(e.NewValue(), s->decimals, s->suffix)));
            if (m_updatingUi) return;
            if (onChanged) onChanged(e.NewValue());
        });
        return row;
    }

    // Seconds text box: Enter commits, focus loss commits, garbage restores.
    inline void TimelineEditorWindow::HookSecondsBox(const te::ctl::TextBox& box, const std::function<bool(double)>& applySec)
    {
        namespace x = te::xaml;
        box.FontSize(12.0);
        box.Width(88.0);
        box.PlaceholderText(winrt::hstring(L"0.000"));
        auto commit = [this, box, applySec]()
        {
            if (m_updatingUi) return;
            const std::wstring text(box.Text().c_str());
            wchar_t* end = nullptr;
            const double v = std::wcstod(text.c_str(), &end);
            if (text.empty() || end == text.c_str() || !std::isfinite(v) || v < 0.0)
            {
                SetStatus(TrS("请输入非负秒数，例如 1.250"));
                UpdateInspector();
                return;
            }
            if (!applySec(v)) UpdateInspector();
        };
        box.KeyDown([this, commit](te::wf::IInspectable const&, te::inp::KeyRoutedEventArgs const& e)
        {
            if (e.Key() == te::ws::VirtualKey::Enter && !te_detail::IsKeyDown(VK_SHIFT))
            {
                commit();
                FocusRoot();
                e.Handled(true);
            }
        });
        box.LostFocus([commit](te::wf::IInspectable const&, x::RoutedEventArgs const&) { commit(); });
    }

    inline void TimelineEditorWindow::BuildFocusOverlay(FocusOverlay& o)
    {
        namespace x = te::xaml;
        namespace s = te::shp;
        o.canvas = te::ctl::Canvas{};
        o.canvas.IsHitTestVisible(false);
        o.canvas.Visibility(x::Visibility::Collapsed);
        // Clipped to the laid-out canvas (see SetOverlayClip): the board
        // places the zoomed picture and the focus cross in coordinates that
        // grow with the zoom, and WinUI does not clip children by default.
        o.canvas.SizeChanged([weak = weak_from_this(), alive = m_alive, &o](te::wf::IInspectable const&, x::SizeChangedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->SetOverlayClip(o, e.NewSize().Width, e.NewSize().Height);
        });
        const auto dashed = [this](s::Shape const& shape, const te::med::Brush& brush, double thickness)
        {
            shape.Stroke(brush);
            shape.StrokeThickness(thickness);
            shape.IsHitTestVisible(false);
            shape.Visibility(x::Visibility::Collapsed);
            try
            {
                shape.StrokeDashArray().Append(4.0f);
                shape.StrokeDashArray().Append(3.0f);
            }
            catch (...) {}
        };
        o.picture = s::Rectangle{};
        dashed(o.picture, m_theme.textMuted, 1.0);
        o.reach = s::Rectangle{};
        dashed(o.reach, m_theme.cyan, 1.0);
        const te::med::Brush crossBrush = te::TeBrush(te::TeWithAlpha(m_theme.cyanColor, 110));
        o.crossH = s::Line{};
        o.crossH.Stroke(crossBrush);
        o.crossH.StrokeThickness(1.0);
        o.crossH.IsHitTestVisible(false);
        o.crossH.Visibility(x::Visibility::Collapsed);
        o.crossV = s::Line{};
        o.crossV.Stroke(crossBrush);
        o.crossV.StrokeThickness(1.0);
        o.crossV.IsHitTestVisible(false);
        o.crossV.Visibility(x::Visibility::Collapsed);
        o.anchor = s::Ellipse{};
        o.anchor.Fill(te::TeBrush(te::TeWithAlpha(m_theme.cyanColor, 190)));
        o.anchor.Stroke(m_theme.textPrimary);
        o.anchor.StrokeThickness(1.5);
        o.anchor.IsHitTestVisible(false);
        o.anchor.Visibility(x::Visibility::Collapsed);
        // TextBlock exposes no Background in this projection: the caption is a
        // scrim Border wrapping a TextBlock.
        o.tag = te::ctl::Border{};
        o.tag.Background(m_theme.labelScrim);
        o.tag.CornerRadius(x::CornerRadius{ 4, 4, 4, 4 });
        o.tag.Padding(x::Thickness{ 6, 2, 6, 2 });
        o.tag.IsHitTestVisible(false);
        o.tag.Visibility(x::Visibility::Collapsed);
        o.tagText = te::TeText(m_theme, L"", 10.5, false);
        o.tagText.Foreground(m_theme.textPrimary);
        o.tag.Child(o.tagText);
        o.canvas.Children().Append(o.picture);
        o.canvas.Children().Append(o.reach);
        o.canvas.Children().Append(o.crossH);
        o.canvas.Children().Append(o.crossV);
        o.canvas.Children().Append(o.anchor);
        o.canvas.Children().Append(o.tag);
    }

    inline void TimelineEditorWindow::BuildMotionInspector(te::ctl::StackPanel& body)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace wf = te::wf;
        auto& ui = m_motionUi;

        // ---- shared hooks -------------------------------------------------
        auto hookCombo = [this](c::ComboBox& combo, std::function<void(int)> apply)
        {
            combo.SelectionChanged([this, apply = std::move(apply)](wf::IInspectable const& sender, c::SelectionChangedEventArgs const&)
            {
                if (m_updatingUi || !m_timeline) return;
                const c::ComboBox box = sender.try_as<c::ComboBox>();
                const int index = box ? box.SelectedIndex() : -1;
                if (index < 0) return;
                apply(index);
            });
        };
        auto hookCheck = [this](c::CheckBox& box, std::function<void(bool)> apply)
        {
            box.Checked([this, apply](wf::IInspectable const&, x::RoutedEventArgs const&) { if (!m_updatingUi && m_timeline) apply(true); });
            box.Unchecked([this, apply](wf::IInspectable const&, x::RoutedEventArgs const&) { if (!m_updatingUi && m_timeline) apply(false); });
        };
        auto sliderRow = [this](const std::wstring& caption, MotionSlider& s, double min, double max, double step, int decimals,
            const wchar_t* suffix, std::function<void(double)> onChanged) -> x::UIElement
        {
            s.suffix = suffix ? suffix : L"";
            return MakeMotionSliderRow(caption, s, min, max, step, decimals, std::move(onChanged));
        };
        auto comboRow = [this](const std::wstring& caption, c::ComboBox& combo, std::vector<std::wstring> items) -> c::Grid
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumn(84.0));
            row.ColumnDefinitions().Append(te::TeColumnStar());
            auto label = te::TeText(m_theme, caption, 11.5, true);
            label.VerticalAlignment(x::VerticalAlignment::Center);
            c::Grid::SetColumn(label, 0);
            row.Children().Append(label);
            combo = te_motion_ui::MakeCombo(items);
            c::Grid::SetColumn(combo, 1);
            row.Children().Append(combo);
            return row;
        };
        auto smallButton = [this](const std::wstring& text, const std::wstring& tooltip, x::Style style, std::function<void()> action) -> c::Button
        {
            c::Button b = te::TeButton(m_theme, text, style, 11.0);
            b.Padding(x::Thickness{ 8, 3, 8, 3 });
            b.VerticalAlignment(x::VerticalAlignment::Center);
            te::ctl::ToolTipService::SetToolTip(b, winrt::box_value(winrt::hstring(tooltip)));
            b.Click([this, action = std::move(action)](wf::IInspectable const&, x::RoutedEventArgs const&) { action(); FocusRoot(); });
            return b;
        };
        // Copy / paste / delete row; the buttons are handed back to the caller
        // so UpdateMotionInspector can enable each of them individually.
        auto buttonRow = [&smallButton](std::vector<std::tuple<std::wstring, std::wstring, std::function<void()>>> items,
            std::vector<c::Button*> out) -> c::StackPanel
        {
            auto row = te::TeStack(c::Orientation::Horizontal, 4);
            row.Margin(x::Thickness{ 0, 2, 0, 0 });
            size_t index = 0;
            for (auto& [text, tooltip, action] : items)
            {
                c::Button b = smallButton(text, tooltip, nullptr, std::move(action));
                if (index < out.size()) *out[index] = b;
                row.Children().Append(b);
                ++index;
            }
            return row;
        };
        auto cardTitle = [this](const std::wstring& text) -> c::TextBlock
        {
            auto tb = te::TeText(m_theme, text, 12.0, false);
            tb.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            return tb;
        };
        auto copyAction = [this]() { CopyMotionClipSelected(); };
        auto pasteAction = [this]() { PasteMotionClip(false); };
        auto pasteAttrsAction = [this]() { PasteMotionClip(true); };
        auto deleteAction = [this]() { RemoveMotionClipSelected(); };
        // Timing row: "起点 [box]  终点 [box]".
        auto timingRow = [&](c::TextBox& startBox, c::TextBox& endBox, const std::function<bool(double)>& applyStart,
            const std::function<bool(double)>& applyEnd) -> c::Grid
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            auto startLabel = te::TeText(m_theme, L"起点", 11.5, true);
            startLabel.VerticalAlignment(x::VerticalAlignment::Center);
            row.Children().Append(startLabel);
            startBox = c::TextBox{};
            startBox.Margin(x::Thickness{ 6, 0, 0, 0 });
            HookSecondsBox(startBox, applyStart);
            c::Grid::SetColumn(startBox, 1);
            row.Children().Append(startBox);
            auto endLabel = te::TeText(m_theme, L"终点", 11.5, true);
            endLabel.Margin(x::Thickness{ 10, 0, 0, 0 });
            endLabel.VerticalAlignment(x::VerticalAlignment::Center);
            c::Grid::SetColumn(endLabel, 2);
            row.Children().Append(endLabel);
            endBox = c::TextBox{};
            endBox.Margin(x::Thickness{ 6, 0, 0, 0 });
            HookSecondsBox(endBox, applyEnd);
            c::Grid::SetColumn(endBox, 3);
            row.Children().Append(endBox);
            return row;
        };

        ui.section = te::TeStack(c::Orientation::Vertical, 8);
        ui.section.Children().Append(MakeSectionTitle(TrSource(L"运镜")));

        ui.info = te::TeText(m_theme, L"", 11.0, true);
        ui.info.TextWrapping(x::TextWrapping::Wrap);
        ui.section.Children().Append(ui.info);

        // ---- Auto-Zoom ------------------------------------------------------
        auto autoRow = te::TeStack(c::Orientation::Horizontal, 6);
        ui.autoZoomBtn = te::TeButton(m_theme, L"自动缩放（按录制的点击）", m_theme.secondaryStyle, 11.5);
        ui.autoZoomBtn.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        ui.autoZoomBtn.Click([this](wf::IInspectable const&, x::RoutedEventArgs const&) { GenerateAutoZoom(); FocusRoot(); });
        autoRow.Children().Append(ui.autoZoomBtn);
        ui.clearAutoBtn = te::TeButton(m_theme, L"清除自动", m_theme.ghostStyle, 11.5);
        ui.clearAutoBtn.Click([this](wf::IInspectable const&, x::RoutedEventArgs const&) { ClearAutoZoom(); FocusRoot(); });
        ui.clearAutoBtn.Visibility(x::Visibility::Collapsed);
        autoRow.Children().Append(ui.clearAutoBtn);
        ui.section.Children().Append(autoRow);

        // ---- focus board (thumbnail of the latest frame + anchor) -----------
        auto weakFocus = weak_from_this();
        auto aliveFocus = m_alive;
        auto focusDragHooks = [weakFocus, aliveFocus](c::Canvas const& canvas)
        {
            auto board = [canvas]() -> wf::Rect
            {
                return wf::Rect{ 0.0f, 0.0f, static_cast<float>(canvas.ActualWidth()), static_cast<float>(canvas.ActualHeight()) };
            };
            canvas.PointerPressed([weakFocus, aliveFocus, canvas, board](wf::IInspectable const&, te::inp::PointerRoutedEventArgs const& e)
            {
                auto self = weakFocus.lock();
                if (!self || !aliveFocus->alive.load() || self->m_closed || self->m_closingStarted) return;
                self->FocusDragStart(canvas, board(), e);
            });
            canvas.PointerMoved([weakFocus, aliveFocus, canvas, board](wf::IInspectable const&, te::inp::PointerRoutedEventArgs const& e)
            {
                auto self = weakFocus.lock();
                if (!self || !aliveFocus->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (!self->m_focusDragging) return;
                self->FocusDragMove(canvas, e, board());
                e.Handled(true);
            });
            auto end = [weakFocus, aliveFocus, canvas](wf::IInspectable const&, te::inp::PointerRoutedEventArgs const& e)
            {
                auto self = weakFocus.lock();
                if (!self || !aliveFocus->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (!self->m_focusDragging) return;
                try { canvas.ReleasePointerCapture(e.Pointer()); } catch (...) {}
                self->FocusDragEnd();
                e.Handled(true);
            };
            canvas.PointerReleased(end);
            canvas.PointerCanceled(end);
            canvas.PointerCaptureLost([weakFocus, aliveFocus](wf::IInspectable const&, wf::IInspectable const&)
            {
                auto self = weakFocus.lock();
                if (!self || !aliveFocus->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (self->m_focusDragging) self->FocusDragEnd();
            });
        };
        ui.focusCard = te::TeCard(m_theme);
        auto focusBody = te::TeStack(c::Orientation::Vertical, 6);
        focusBody.Children().Append(te::TeText(m_theme, L"焦点板 · 显示最近一帧与焦点锚点", 11.5, true));
        ui.focusHost = c::Grid{};
        ui.focusHost.Height(150);
        ui.focusHost.Background(m_theme.stage);
        ui.focusImage = c::Image{};
        ui.focusImage.Stretch(te::med::Stretch::Uniform);
        ui.focusHost.Children().Append(ui.focusImage);
        BuildFocusOverlay(ui.focusOverlay);
        focusDragHooks(ui.focusOverlay.canvas);
        ui.focusHost.Children().Append(ui.focusOverlay.canvas);
        ui.focusHost.SizeChanged([weakFocus, aliveFocus](wf::IInspectable const&, x::SizeChangedEventArgs const& e)
        {
            auto self = weakFocus.lock();
            if (!self || !aliveFocus->alive.load() || self->m_closed || self->m_closingStarted) return;
            auto& u = self->m_motionUi;
            double aspect = 9.0 / 16.0;
            if (self->m_previewW > 0 && self->m_previewH > 0) aspect = static_cast<double>(self->m_previewH) / static_cast<double>(self->m_previewW);
            else if (self->m_primaryW > 0 && self->m_primaryH > 0) aspect = static_cast<double>(self->m_primaryH) / static_cast<double>(self->m_primaryW);
            const double h = std::round(e.NewSize().Width * aspect);
            if (h >= 24.0 && std::abs(u.focusHost.Height() - h) > 0.5) u.focusHost.Height(h);
            self->UpdateFocusBoard();
        });
        focusBody.Children().Append(ui.focusHost);
        ui.focusHint = te::TeText(m_theme, L"", 10.5, true);
        ui.focusHint.TextWrapping(x::TextWrapping::Wrap);
        focusBody.Children().Append(ui.focusHint);
        ui.focusCard.Child(focusBody);
        ui.section.Children().Append(ui.focusCard);

        // ---- zoom clip -------------------------------------------------------
        ui.zoomCard = te::TeCard(m_theme);
        auto zoomBody = te::TeStack(c::Orientation::Vertical, 6);
        auto zoomHead = te::TeStack(c::Orientation::Horizontal, 6);
        zoomHead.Children().Append(cardTitle(TrSource(L"缩放片段")));
        ui.autoToggle = te::prim::ToggleButton{};
        ui.autoToggle.Content(winrt::box_value(winrt::hstring(TrSource(L"自动"))));
        ui.autoToggle.FontSize(10.5);
        ui.autoToggle.Padding(x::Thickness{ 8, 2, 8, 2 });
        ui.autoToggle.VerticalAlignment(x::VerticalAlignment::Center);
        te::ctl::ToolTipService::SetToolTip(ui.autoToggle, winrt::box_value(winrt::hstring(
            TrSource(L"自动生成标记：「自动缩放」会替换、 「清除自动」会移除所有自动片段；手动片段不受影响"))));
        ui.autoToggle.Checked([this](wf::IInspectable const&, x::RoutedEventArgs const&) { if (!m_updatingUi) ToggleZoomAutomatic(); });
        ui.autoToggle.Unchecked([this](wf::IInspectable const&, x::RoutedEventArgs const&) { if (!m_updatingUi) ToggleZoomAutomatic(); });
        zoomHead.Children().Append(ui.autoToggle);
        zoomBody.Children().Append(zoomHead);
        zoomBody.Children().Append(timingRow(ui.startBox, ui.endBox,
            [this](double sec)
            {
                const ZoomClip* z = SelectedZoom();
                return z && SetZoomClipTiming(te_motion::SecTo100(sec), z->duration100ns);
            },
            [this](double sec)
            {
                const ZoomClip* z = SelectedZoom();
                return z && SetZoomClipTiming(z->start100ns, std::max<int64_t>(kMotionMinClipDuration100ns,
                    te_motion::SecTo100(sec) - z->start100ns));
            }));
        const auto mutateZoomLive = [this](const std::string& status, auto&& fn) -> bool
        {
            const ZoomClip* z = SelectedZoom();
            if (!z) return false;
            SetMotionLiveStatus(status);
            return ApplyMotionLive(te_motion::MutateZoom(*m_timeline, z->id, std::forward<decltype(fn)>(fn)), TrS("设置失败："));
        };
        zoomBody.Children().Append(sliderRow(TrSource(L"缩放"), ui.zoom, kMotionMinZoom, kMotionMaxZoom, 0.05, 2, L"\u00D7",
            [mutateZoomLive](double v) { mutateZoomLive(TrS("已调整缩放"), [v](ZoomClip& t) { t.zoom = v; }); }));
        zoomBody.Children().Append(comboRow(TrSource(L"保持方式"), ui.holdCombo, { TrSource(L"保持"), TrSource(L"慢推") }));
        hookCombo(ui.holdCombo, [this](int index)
        {
            ZoomClip props{};
            if (const ZoomClip* z = SelectedZoom()) { props = *z; props.holdMode = index == 1 ? ZoomHoldMode::SlowPush : ZoomHoldMode::Hold; SetZoomClipProps(props); }
        });
        zoomBody.Children().Append(sliderRow(TrSource(L"慢推"), ui.push, 1.0, 1.5, 0.01, 2, L"\u00D7",
            [mutateZoomLive](double v) { mutateZoomLive(TrS("已调整慢推"), [v](ZoomClip& t) { t.pushZoom = v; }); }));
        zoomBody.Children().Append(sliderRow(TrSource(L"焦点 X"), ui.focusX, 0.0, 1.0, 0.005, 3, L"",
            [this](double v) { if (const ZoomClip* z = SelectedZoom()) SetZoomClipFocus(v, z->focusY); }));
        zoomBody.Children().Append(sliderRow(TrSource(L"焦点 Y"), ui.focusY, 0.0, 1.0, 0.005, 3, L"",
            [this](double v) { if (const ZoomClip* z = SelectedZoom()) SetZoomClipFocus(z->focusX, v); }));
        zoomBody.Children().Append(comboRow(TrSource(L"缓动"), ui.easingCombo,
            { te_motion::EasingLabel(MotionEasing::Linear), te_motion::EasingLabel(MotionEasing::Quad), te_motion::EasingLabel(MotionEasing::Cubic),
              te_motion::EasingLabel(MotionEasing::Quint), te_motion::EasingLabel(MotionEasing::Spring), te_motion::EasingLabel(MotionEasing::Bezier) }));
        hookCombo(ui.easingCombo, [this](int index)
        {
            ZoomClip props{};
            if (const ZoomClip* z = SelectedZoom()) { props = *z; props.easing = te_motion::EasingFromIndex(index); SetZoomClipProps(props); }
        });
        ui.springRow = sliderRow(TrSource(L"阻尼"), ui.springDamping, 0.5, 2.0, 0.01, 2, L"",
            [mutateZoomLive](double v) { mutateZoomLive(TrS("已调整弹簧阻尼"), [v](ZoomClip& t) { t.easingParams.springDampingRatio = v; }); });
        zoomBody.Children().Append(ui.springRow);
        ui.bezierRows = te::TeStack(c::Orientation::Vertical, 6);
        ui.bezierRows.Children().Append(sliderRow(L"X1", ui.bezierX1, 0.0, 1.0, 0.005, 3, L"",
            [mutateZoomLive](double v) { mutateZoomLive(TrS("已调整贝塞尔曲线"), [v](ZoomClip& t) { t.easingParams.bezierX1 = v; }); }));
        ui.bezierRows.Children().Append(sliderRow(L"Y1", ui.bezierY1, -1.0, 2.0, 0.005, 3, L"",
            [mutateZoomLive](double v) { mutateZoomLive(TrS("已调整贝塞尔曲线"), [v](ZoomClip& t) { t.easingParams.bezierY1 = v; }); }));
        ui.bezierRows.Children().Append(sliderRow(L"X2", ui.bezierX2, 0.0, 1.0, 0.005, 3, L"",
            [mutateZoomLive](double v) { mutateZoomLive(TrS("已调整贝塞尔曲线"), [v](ZoomClip& t) { t.easingParams.bezierX2 = v; }); }));
        ui.bezierRows.Children().Append(sliderRow(L"Y2", ui.bezierY2, -1.0, 2.0, 0.005, 3, L"",
            [mutateZoomLive](double v) { mutateZoomLive(TrS("已调整贝塞尔曲线"), [v](ZoomClip& t) { t.easingParams.bezierY2 = v; }); }));
        zoomBody.Children().Append(ui.bezierRows);
        zoomBody.Children().Append(sliderRow(TrSource(L"入场"), ui.transIn, 0.0, 1000.0, 10.0, 0, L" ms",
            [mutateZoomLive](double v) { mutateZoomLive(TrS("已调整入场过渡"), [v](ZoomClip& t) { t.transitionIn100ns = te_motion::MsTo100(v); }); }));
        zoomBody.Children().Append(sliderRow(TrSource(L"出场"), ui.transOut, 0.0, 1000.0, 10.0, 0, L" ms",
            [mutateZoomLive](double v) { mutateZoomLive(TrS("已调整出场过渡"), [v](ZoomClip& t) { t.transitionOut100ns = te_motion::MsTo100(v); }); }));
        zoomBody.Children().Append(buttonRow({
            { TrSource(L"复制"), TrSource(L"复制所选缩放片段 (Ctrl+C)"), copyAction },
            { TrSource(L"粘贴"), TrSource(L"在所选片段之后 / 播放头粘贴完整片段 (Ctrl+V)"), pasteAction },
            { TrSource(L"粘贴属性"), TrSource(L"把剪贴板中的缩放 / 焦点 / 缓动应用到所选片段 (Ctrl+Shift+V)"), pasteAttrsAction },
            { TrSource(L"删除"), TrSource(L"删除所选缩放片段 (D / Delete)"), deleteAction } },
            { &ui.copyBtn, &ui.pasteBtn, &ui.pasteAttrsBtn, &ui.deleteBtn }));
        ui.zoomCard.Child(zoomBody);
        ui.section.Children().Append(ui.zoomCard);

        // ---- 3D clip ---------------------------------------------------------
        ui.d3Card = te::TeCard(m_theme);
        auto d3Body = te::TeStack(c::Orientation::Vertical, 6);
        d3Body.Children().Append(cardTitle(TrSource(L"3D 运镜片段")));
        d3Body.Children().Append(timingRow(ui.d3StartBox, ui.d3EndBox,
            [this](double sec)
            {
                const Motion3dClip* c = Selected3d();
                return c && Set3dClipTiming(te_motion::SecTo100(sec), c->duration100ns);
            },
            [this](double sec)
            {
                const Motion3dClip* c = Selected3d();
                return c && Set3dClipTiming(c->start100ns, std::max<int64_t>(kMotionMinClipDuration100ns,
                    te_motion::SecTo100(sec) - c->start100ns));
            }));
        auto keyRow = c::Grid{};
        keyRow.ColumnDefinitions().Append(te::TeColumnStar());
        keyRow.ColumnDefinitions().Append(te::TeColumnAuto());
        keyRow.ColumnDefinitions().Append(te::TeColumnAuto());
        ui.keyframeCombo = te_motion_ui::MakeCombo({});
        ui.keyframeCombo.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        keyRow.Children().Append(ui.keyframeCombo);
        ui.addKeyBtn = smallButton(TrSource(L"+帧"), TrSource(L"在播放头位置添加关键帧 (最多 16 个)"), m_theme.ghostStyle, [this]() { Add3dKeyframeAtPlayhead(); });
        ui.addKeyBtn.Margin(x::Thickness{ 6, 0, 0, 0 });
        c::Grid::SetColumn(ui.addKeyBtn, 1);
        keyRow.Children().Append(ui.addKeyBtn);
        ui.removeKeyBtn = smallButton(TrSource(L"\u2212帧"), TrSource(L"移除所选关键帧 (至少保留一个)"), m_theme.ghostStyle, [this]() { Remove3dKeyframe(static_cast<size_t>(m_3dKeyframeIndex)); });
        ui.removeKeyBtn.Margin(x::Thickness{ 4, 0, 0, 0 });
        c::Grid::SetColumn(ui.removeKeyBtn, 2);
        keyRow.Children().Append(ui.removeKeyBtn);
        d3Body.Children().Append(keyRow);
        hookCombo(ui.keyframeCombo, [this](int index) { m_3dKeyframeIndex = index; UpdateMotionInspector(); });
        const auto set3d = [this](double Motion3dValues::* member, double v) -> bool
        {
            const Motion3dClip* c = Selected3d();
            if (!c || c->keyframes.empty()) return false;
            const size_t idx = static_cast<size_t>(std::clamp<int>(m_3dKeyframeIndex, 0, static_cast<int>(c->keyframes.size()) - 1));
            Motion3dValues values = c->keyframes[idx].values;
            values.*member = v;
            return Set3dKeyframeValues(idx, values);
        };
        d3Body.Children().Append(sliderRow(TrSource(L"俯仰"), ui.pitch, -kMotionMaxAngleDeg, kMotionMaxAngleDeg, 0.5, 1, L"\u00B0",
            [set3d](double v) { set3d(&Motion3dValues::pitchDeg, v); }));
        d3Body.Children().Append(sliderRow(TrSource(L"偏航"), ui.yaw, -kMotionMaxAngleDeg, kMotionMaxAngleDeg, 0.5, 1, L"\u00B0",
            [set3d](double v) { set3d(&Motion3dValues::yawDeg, v); }));
        d3Body.Children().Append(sliderRow(TrSource(L"滚转"), ui.roll, -kMotionMaxAngleDeg, kMotionMaxAngleDeg, 0.5, 1, L"\u00B0",
            [set3d](double v) { set3d(&Motion3dValues::rollDeg, v); }));
        d3Body.Children().Append(sliderRow(TrSource(L"透视"), ui.perspective, 0.0, 1.0, 0.01, 2, L"",
            [set3d](double v) { set3d(&Motion3dValues::perspective, v); }));
        d3Body.Children().Append(sliderRow(TrSource(L"缩放"), ui.d3Zoom, kMotionMin3dZoom, kMotionMax3dZoom, 0.05, 2, L"\u00D7",
            [set3d](double v) { set3d(&Motion3dValues::zoom, v); }));
        d3Body.Children().Append(sliderRow(TrSource(L"偏移 X"), ui.offsetX, -kMotionMaxOffset, kMotionMaxOffset, 0.01, 2, L"",
            [set3d](double v) { set3d(&Motion3dValues::offsetX, v); }));
        d3Body.Children().Append(sliderRow(TrSource(L"偏移 Y"), ui.offsetY, -kMotionMaxOffset, kMotionMaxOffset, 0.01, 2, L"",
            [set3d](double v) { set3d(&Motion3dValues::offsetY, v); }));
        d3Body.Children().Append(comboRow(TrSource(L"缓动至下一帧"), ui.d3EasingCombo,
            { te_motion::EasingLabel(MotionEasing::Linear), te_motion::EasingLabel(MotionEasing::Quad), te_motion::EasingLabel(MotionEasing::Cubic),
              te_motion::EasingLabel(MotionEasing::Quint), te_motion::EasingLabel(MotionEasing::Spring), te_motion::EasingLabel(MotionEasing::Bezier) }));
        hookCombo(ui.d3EasingCombo, [this](int index)
        {
            const Motion3dClip* c = Selected3d();
            if (!c || c->keyframes.empty()) return;
            const size_t idx = static_cast<size_t>(std::clamp<int>(m_3dKeyframeIndex, 0, static_cast<int>(c->keyframes.size()) - 1));
            Set3dKeyframeEasing(idx, te_motion::EasingFromIndex(index), c->keyframes[idx].easingParams);
        });
        d3Body.Children().Append(buttonRow({
            { TrSource(L"复制"), TrSource(L"复制所选 3D 运镜片段 (Ctrl+C)"), copyAction },
            { TrSource(L"粘贴"), TrSource(L"在所选片段之后 / 播放头粘贴完整片段 (Ctrl+V)"), pasteAction },
            { TrSource(L"粘贴属性"), TrSource(L"把剪贴板中的关键帧姿态 / 缓动应用到所选片段 (Ctrl+Shift+V)"), pasteAttrsAction },
            { TrSource(L"删除"), TrSource(L"删除所选 3D 运镜片段 (D / Delete)"), deleteAction } },
            { &ui.d3CopyBtn, &ui.d3PasteBtn, &ui.d3PasteAttrsBtn, &ui.d3DeleteBtn }));
        ui.d3Card.Child(d3Body);
        ui.section.Children().Append(ui.d3Card);

        // ---- track-wide settings -----------------------------------------------
        ui.settingsCard = te::TeCard(m_theme);
        auto settingsBody = te::TeStack(c::Orientation::Vertical, 6);
        settingsBody.Children().Append(cardTitle(TrSource(L"全局运镜")));
        ui.parallaxToggle = te_motion_ui::MakeCheck(TrSource(L"鼠标跟随视差（推荐 6°–8°）"));
        hookCheck(ui.parallaxToggle, [this](bool on) { te_motion::SettingsEdit e{}; e.parallaxEnabled = on; SetMotionSettings(e); });
        settingsBody.Children().Append(ui.parallaxToggle);
        settingsBody.Children().Append(sliderRow(TrSource(L"视差强度"), ui.parallax, 0.0, kMotionMaxParallaxDeg, 0.5, 1, L"\u00B0",
            [this](double v) { te_motion::SettingsEdit e{}; e.parallaxStrength = v; SetMotionSettings(e); }));
        ui.vignetteToggle = te_motion_ui::MakeCheck(TrSource(L"暗角"));
        hookCheck(ui.vignetteToggle, [this](bool on) { te_motion::SettingsEdit e{}; e.vignetteEnabled = on; SetMotionSettings(e); });
        settingsBody.Children().Append(ui.vignetteToggle);
        settingsBody.Children().Append(sliderRow(TrSource(L"暗角强度"), ui.vignette, 0.0, 1.0, 0.01, 2, L"",
            [this](double v) { te_motion::SettingsEdit e{}; e.vignetteStrength = v; SetMotionSettings(e); }));
        ui.blurToggle = te_motion_ui::MakeCheck(TrSource(L"多子帧运动模糊"));
        hookCheck(ui.blurToggle, [this](bool on) { te_motion::SettingsEdit e{}; e.blurEnabled = on; SetMotionSettings(e); });
        settingsBody.Children().Append(ui.blurToggle);
        settingsBody.Children().Append(sliderRow(TrSource(L"子帧数"), ui.subframes,
            static_cast<double>(kMotionMinMotionBlurSubframes), static_cast<double>(kMotionMaxMotionBlurSubframes), 1.0, 0, L"",
            [this](double v) { te_motion::SettingsEdit e{}; e.blurSubframes = static_cast<int>(std::lround(v)); SetMotionSettings(e); }));
        settingsBody.Children().Append(sliderRow(TrSource(L"快门"), ui.shutter, 0.01, 1.0, 0.01, 2, L"",
            [this](double v) { te_motion::SettingsEdit e{}; e.blurShutter = v; SetMotionSettings(e); }));
        ui.dofToggle = te_motion_ui::MakeCheck(TrSource(L"景深（硬件 GPU；软件渲染自动降级关闭）"));
        hookCheck(ui.dofToggle, [this](bool on) { te_motion::SettingsEdit e{}; e.dofEnabled = on; SetMotionSettings(e); });
        settingsBody.Children().Append(ui.dofToggle);
        settingsBody.Children().Append(sliderRow(TrSource(L"景深强度"), ui.dof, 0.01, 1.0, 0.01, 2, L"",
            [this](double v) { te_motion::SettingsEdit e{}; e.dofStrength = v; SetMotionSettings(e); }));
        settingsBody.Children().Append(sliderRow(TrSource(L"边缘内缩"), ui.inset, 0.0, kMotionMaxEdgeSafeInset, 0.005, 3, L"",
            [this](double v) { te_motion::SettingsEdit e{}; e.edgeInset = v; SetMotionSettings(e); }));
        ui.qualityText = te::TeText(m_theme, L"", 10.5, true);
        ui.qualityText.TextWrapping(x::TextWrapping::Wrap);
        settingsBody.Children().Append(ui.qualityText);
        ui.settingsCard.Child(settingsBody);
        ui.section.Children().Append(ui.settingsCard);

        // ---- opening --------------------------------------------------------------
        ui.openingCard = te::TeCard(m_theme);
        auto openingBody = te::TeStack(c::Orientation::Vertical, 6);
        openingBody.Children().Append(cardTitle(TrSource(L"开场")));
        openingBody.Children().Append(comboRow(TrSource(L"预设"), ui.presetCombo,
            { te_motion::PresetLabel(OpeningPreset::None), te_motion::PresetLabel(OpeningPreset::Gather),
              te_motion::PresetLabel(OpeningPreset::Slide), te_motion::PresetLabel(OpeningPreset::Light3d) }));
        hookCombo(ui.presetCombo, [this](int index)
        {
            te_motion::OpeningEdit e{};
            e.preset = te_motion::PresetFromIndex(index);
            // Picking a preset on a closed opening gives it a default length;
            // closing it clears duration / stagger (the core does that too).
            if (*e.preset != OpeningPreset::None && m_timeline && m_timeline->motion.opening.duration100ns <= 0)
            {
                e.duration100ns = std::min<int64_t>(te_motion::SecTo100(1.5), Duration100ns());
            }
            SetOpening(e);
        });
        auto elementRow = te::TeStack(c::Orientation::Horizontal, 12);
        ui.screenToggle = te_motion_ui::MakeCheck(TrSource(L"屏幕"));
        ui.cameraToggle = te_motion_ui::MakeCheck(TrSource(L"摄像头"));
        ui.posterToggle = te_motion_ui::MakeCheck(TrSource(L"海报"));
        hookCheck(ui.screenToggle, [this](bool on) { te_motion::OpeningEdit e{}; e.animateScreen = on; SetOpening(e); });
        hookCheck(ui.cameraToggle, [this](bool on) { te_motion::OpeningEdit e{}; e.animateCamera = on; SetOpening(e); });
        hookCheck(ui.posterToggle, [this](bool on) { te_motion::OpeningEdit e{}; e.showPoster = on; SetOpening(e); });
        elementRow.Children().Append(ui.screenToggle);
        elementRow.Children().Append(ui.cameraToggle);
        elementRow.Children().Append(ui.posterToggle);
        openingBody.Children().Append(elementRow);
        openingBody.Children().Append(sliderRow(TrSource(L"时长"), ui.openDuration, 0.0, 10.0, 0.1, 1, L" s",
            [this](double v)
            {
                te_motion::OpeningEdit e{};
                e.duration100ns = te_motion::SecTo100(v);
                // A length on a closed opening switches the default preset on;
                // zero switches the opening off.
                if (m_timeline)
                {
                    if (v > 0.0 && m_timeline->motion.opening.preset == OpeningPreset::None) e.preset = OpeningPreset::Gather;
                    if (v <= 0.0) e.preset = OpeningPreset::None;
                }
                SetOpening(e);
            }));
        openingBody.Children().Append(sliderRow(TrSource(L"交错"), ui.openStagger, 0.0, 10.0, 0.05, 2, L" s",
            [this](double v) { te_motion::OpeningEdit e{}; e.stagger100ns = te_motion::SecTo100(v); SetOpening(e); }));
        ui.openingCard.Child(openingBody);
        ui.section.Children().Append(ui.openingCard);

        body.Children().Append(ui.section);
    }

    inline void TimelineEditorWindow::UpdateMotionInspector()
    {
        namespace x = te::xaml;
        auto& ui = m_motionUi;
        if (m_closed || m_closingStarted || !ui.section) return;
        struct UiGuard
        {
            bool& flag;
            bool previous;
            explicit UiGuard(bool& f) : flag(f), previous(f) { flag = true; }
            ~UiGuard() { flag = previous; }
        } guard(m_updatingUi);

        const bool hasTimeline = m_timeline && !m_timeline->clips.empty();
        const bool busy = m_exportState == ExportState::Running;
        const auto setSlider = [](MotionSlider& s, double v)
        {
            if (!s.slider) return;
            if (std::abs(s.slider.Value() - v) > 1e-9) s.slider.Value(v);
            if (s.value) s.value.Text(winrt::hstring(te_motion_ui::FormatValue(s.slider.Value(), s.decimals, s.suffix)));
        };
        const auto setCombo = [](te::ctl::ComboBox& combo, int index) { if (combo) combo.SelectedIndex(index); };
        const auto setBox = [](te::ctl::TextBox& box, const std::wstring& text)
        {
            if (box && box.Text() != winrt::hstring(text)) box.Text(winrt::hstring(text));
        };
        const auto setVisible = [](const te::xaml::UIElement& element, bool visible)
        {
            if (element) element.Visibility(visible ? x::Visibility::Visible : x::Visibility::Collapsed);
        };

        // ---- summary ----
        std::wstring info;
        if (!hasTimeline) info = TrSource(L"时间线为空。");
        else
        {
            const MotionTrack& m = m_timeline->motion;
            info = TrSource(L"缩放 ") + std::to_wstring(m.zooms.size()) + TrSource(L" 个（自动 ") + std::to_wstring(te_motion::CountAutoZoomClips(*m_timeline)) +
                TrSource(L"）\u00B7 3D ") + std::to_wstring(m.clips3d.size()) + TrSource(L" 个");
            if (m.opening.duration100ns > 0 && m.opening.preset != OpeningPreset::None)
            {
                info += TrSource(L"\u00B7 开场 ");
                info += te_motion::PresetLabel(m.opening.preset);
            }
            info += TrSource(L"\n在下方缩放 / 3D 轨道的空白处点击或拖拽新建片段；选中缩放片段后可拖动监视器上的锚点调整焦点。");
        }
        ui.info.Text(winrt::hstring(info));

        // ---- zoom clip ----
        const ZoomClip* z = SelectedZoom();
        setVisible(ui.zoomCard, z != nullptr);
        if (z)
        {
            te_detail::TeSetToggle(ui.autoToggle, z->automatic);
            setBox(ui.startBox, te_motion_ui::SecondsText(z->start100ns));
            setBox(ui.endBox, te_motion_ui::SecondsText(z->End100ns()));
            setSlider(ui.zoom, z->zoom);
            setSlider(ui.push, z->pushZoom);
            setSlider(ui.focusX, z->focusX);
            setSlider(ui.focusY, z->focusY);
            setCombo(ui.holdCombo, z->holdMode == ZoomHoldMode::SlowPush ? 1 : 0);
            setCombo(ui.easingCombo, te_motion::EasingIndex(z->easing));
            setSlider(ui.springDamping, z->easingParams.springDampingRatio);
            setSlider(ui.bezierX1, z->easingParams.bezierX1);
            setSlider(ui.bezierY1, z->easingParams.bezierY1);
            setSlider(ui.bezierX2, z->easingParams.bezierX2);
            setSlider(ui.bezierY2, z->easingParams.bezierY2);
            setVisible(ui.springRow, z->easing == MotionEasing::Spring);
            setVisible(ui.bezierRows, z->easing == MotionEasing::Bezier);
            // Transitions never exceed half the clip (the core clamps too).
            const double halfMs = static_cast<double>(z->duration100ns / 2) / static_cast<double>(te_motion::kMs);
            ui.transIn.slider.Maximum(halfMs);
            ui.transOut.slider.Maximum(halfMs);
            setSlider(ui.transIn, static_cast<double>(z->transitionIn100ns) / static_cast<double>(te_motion::kMs));
            setSlider(ui.transOut, static_cast<double>(z->transitionOut100ns) / static_cast<double>(te_motion::kMs));
        }

        // ---- 3D clip ----
        const Motion3dClip* d3 = Selected3d();
        setVisible(ui.d3Card, d3 != nullptr);
        if (d3 && !d3->keyframes.empty())
        {
            setBox(ui.d3StartBox, te_motion_ui::SecondsText(d3->start100ns));
            setBox(ui.d3EndBox, te_motion_ui::SecondsText(d3->End100ns()));
            m_3dKeyframeIndex = std::clamp<int>(m_3dKeyframeIndex, 0, static_cast<int>(d3->keyframes.size()) - 1);
            std::wstring key;
            std::vector<std::wstring> labels;
            labels.reserve(d3->keyframes.size());
            for (size_t i = 0; i < d3->keyframes.size(); ++i)
            {
                std::wstring label = TrSource(L"关键帧 ") + std::to_wstring(i + 1) + L" \u00B7 " +
                    te_motion_ui::SecondsText(d3->keyframes[i].time100ns) + L" s";
                key += label;
                key += L'\n';
                labels.push_back(std::move(label));
            }
            if (key != ui.keyframeKey)
            {
                ui.keyframeKey = key;
                ui.keyframeCombo.Items().Clear();
                for (const auto& label : labels) ui.keyframeCombo.Items().Append(winrt::box_value(winrt::hstring(label)));
            }
            setCombo(ui.keyframeCombo, m_3dKeyframeIndex);
            const Motion3dKeyframe& k = d3->keyframes[static_cast<size_t>(m_3dKeyframeIndex)];
            setSlider(ui.pitch, k.values.pitchDeg);
            setSlider(ui.yaw, k.values.yawDeg);
            setSlider(ui.roll, k.values.rollDeg);
            setSlider(ui.perspective, k.values.perspective);
            setSlider(ui.d3Zoom, k.values.zoom);
            setSlider(ui.offsetX, k.values.offsetX);
            setSlider(ui.offsetY, k.values.offsetY);
            setCombo(ui.d3EasingCombo, te_motion::EasingIndex(k.easing));
            ui.addKeyBtn.IsEnabled(!busy && d3->keyframes.size() < static_cast<size_t>(kMotionMaxKeyframes));
            ui.removeKeyBtn.IsEnabled(!busy && d3->keyframes.size() > 1);
        }

        // ---- track-wide settings ----
        const MotionTrack* track = hasTimeline ? &m_timeline->motion : nullptr;
        setVisible(ui.settingsCard, track != nullptr);
        if (track)
        {
            const bool editable = !busy;
            te_detail::TeSetToggle(ui.parallaxToggle, track->parallax.enabled);
            setSlider(ui.parallax, track->parallax.strengthDeg);
            te_detail::TeSetToggle(ui.vignetteToggle, track->vignette.enabled);
            setSlider(ui.vignette, track->vignette.strength);
            te_detail::TeSetToggle(ui.blurToggle, track->motionBlur.enabled);
            setSlider(ui.subframes, static_cast<double>(track->motionBlur.subframes));
            setSlider(ui.shutter, track->motionBlur.shutter);
            te_detail::TeSetToggle(ui.dofToggle, track->dof.enabled);
            setSlider(ui.dof, track->dof.strength);
            setSlider(ui.inset, track->edgeSafeInset);
            for (te::ctl::CheckBox* box : { &ui.parallaxToggle, &ui.vignetteToggle, &ui.blurToggle, &ui.dofToggle }) if (*box) box->IsEnabled(editable);
            for (MotionSlider* s : { &ui.parallax, &ui.vignette, &ui.subframes, &ui.shutter, &ui.dof, &ui.inset }) if (s->slider) s->slider.IsEnabled(editable);
            ui.parallax.slider.IsEnabled(editable && track->parallax.enabled);
            ui.vignette.slider.IsEnabled(editable && track->vignette.enabled);
            ui.subframes.slider.IsEnabled(editable && track->motionBlur.enabled);
            ui.shutter.slider.IsEnabled(editable && track->motionBlur.enabled);
            ui.dof.slider.IsEnabled(editable && track->dof.enabled);
            ui.qualityText.Text(winrt::hstring(mortalsc::Utf8ToWide(MotionQualityHintUtf8())));
        }

        // ---- opening ----
        setVisible(ui.openingCard, track != nullptr);
        if (track)
        {
            const OpeningSettings& o = track->opening;
            const double totalSec = te_motion::ToSec(Duration100ns());
            const bool openingOn = o.duration100ns > 0 && o.preset != OpeningPreset::None;
            setCombo(ui.presetCombo, te_motion::PresetIndex(o.preset));
            te_detail::TeSetToggle(ui.screenToggle, o.animateScreen);
            te_detail::TeSetToggle(ui.cameraToggle, o.animateCamera);
            te_detail::TeSetToggle(ui.posterToggle, o.showPoster);
            for (te::ctl::CheckBox* box : { &ui.screenToggle, &ui.cameraToggle, &ui.posterToggle }) if (*box) box->IsEnabled(!busy && openingOn);
            ui.openDuration.slider.Maximum(std::min(10.0, std::max(0.0, totalSec)));
            setSlider(ui.openDuration, te_motion::ToSec(o.duration100ns));
            ui.openStagger.slider.Maximum(std::min(std::max(0.0, totalSec), std::max(0.0, te_motion::ToSec(o.duration100ns))));
            ui.openStagger.slider.IsEnabled(!busy && openingOn);
            setSlider(ui.openStagger, te_motion::ToSec(o.stagger100ns));
            if (ui.presetCombo) ui.presetCombo.IsEnabled(!busy);
            if (ui.openDuration.slider) ui.openDuration.slider.IsEnabled(!busy);
        }

        // ---- buttons ----
        const bool hasClipboard = m_motionClipboard.has_value();
        const bool clipboardZoom = hasClipboard && m_motionClipboard->kind == MotionClipKind::Zoom;
        if (ui.autoZoomBtn) ui.autoZoomBtn.IsEnabled(hasTimeline && !busy && !m_bgRunning.load());
        ui.copyBtn.IsEnabled(z != nullptr);
        ui.pasteBtn.IsEnabled(hasClipboard && hasTimeline && !busy);
        ui.pasteAttrsBtn.IsEnabled(hasClipboard && clipboardZoom && z != nullptr && !busy);
        ui.deleteBtn.IsEnabled(z != nullptr && !busy);
        ui.d3CopyBtn.IsEnabled(d3 != nullptr);
        ui.d3PasteBtn.IsEnabled(hasClipboard && hasTimeline && !busy);
        ui.d3PasteAttrsBtn.IsEnabled(hasClipboard && !clipboardZoom && d3 != nullptr && !busy);
        ui.d3DeleteBtn.IsEnabled(d3 != nullptr && !busy);
    }

    // -----------------------------------------------------------------------
    // Focus board (monitor overlay + inspector thumbnail share the geometry)
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::UpdateMonitorOverlaySize()
    {
        if (!m_monitorFrame || !m_monitorGrid) return;
        const double areaW = m_monitorGrid.ActualWidth();
        double areaH = m_monitorGrid.ActualHeight();
        if (m_transportBar && m_transportBar.ActualHeight() > 0.0) areaH -= m_transportBar.ActualHeight() + 6.0;
        else areaH -= 44.0;
        if (areaW < 16.0 || areaH < 16.0) return;
        uint32_t pw = m_previewW;
        uint32_t ph = m_previewH;
        if (pw == 0 || ph == 0)
        {
            pw = m_primaryW;
            ph = m_primaryH;
        }
        if (pw > 0 && ph > 0)
        {
            // The frame carries the fitted picture exactly (no letterbox inside
            // the frame), so the overlay canvas maps 1:1 onto the image.
            const te::wf::Rect fitted = te::TeFitRect(static_cast<double>(pw), static_cast<double>(ph), areaW, areaH);
            if (std::abs(m_monitorFrame.Width() - fitted.Width) > 0.5) m_monitorFrame.Width(fitted.Width);
            if (std::abs(m_monitorFrame.Height() - fitted.Height) > 0.5) m_monitorFrame.Height(fitted.Height);
            m_monitorFrameW = fitted.Width;
            m_monitorFrameH = fitted.Height;
        }
        else
        {
            m_monitorFrame.Width(std::numeric_limits<double>::quiet_NaN());
            m_monitorFrame.Height(std::numeric_limits<double>::quiet_NaN());
            m_monitorFrameW = areaW;
            m_monitorFrameH = areaH;
        }
        UpdateFocusBoard();
        UpdateSceneOverlays();
    }

    // The overlay canvas is clipped to its laid-out size like the timeline
    // clip cards: the board places the picture, its reach and the cross lines
    // in canvas coordinates that grow with the zoom (a 2x picture is twice
    // the canvas), and WinUI does not clip children by default.
    inline void TimelineEditorWindow::SetOverlayClip(FocusOverlay& o, double w, double h)
    {
        if (!o.canvas || !(w > 0.5) || !(h > 0.5)) return;
        namespace m = te::med;
        const m::RectangleGeometry current = o.canvas.Clip();
        if (current)
        {
            const te::wf::Rect r = current.Rect();
            if (std::abs(r.X) < 0.01 && std::abs(r.Y) < 0.01 &&
                std::abs(static_cast<double>(r.Width) - w) < 0.5 && std::abs(static_cast<double>(r.Height) - h) < 0.5) return;
        }
        m::RectangleGeometry clipGeom{};
        clipGeom.Rect(te::wf::Rect{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) });
        o.canvas.Clip(clipGeom);
    }

    inline TimelineEditorWindow::FocusOverlayClipState TimelineEditorWindow::FocusOverlayClips() const noexcept
    {
        FocusOverlayClipState s{};
        const auto read = [](const FocusOverlay& o, double& cw, double& ch, double& rw, double& rh) noexcept
        {
            if (!o.canvas) return;
            cw = o.canvas.ActualWidth();
            ch = o.canvas.ActualHeight();
            const te::med::RectangleGeometry clip = o.canvas.Clip();
            if (!clip) return;
            const te::wf::Rect r = clip.Rect();
            rw = r.Width;
            rh = r.Height;
        };
        read(m_monitorOverlay, s.monitorCanvasW, s.monitorCanvasH, s.monitorClipW, s.monitorClipH);
        read(m_motionUi.focusOverlay, s.thumbCanvasW, s.thumbCanvasH, s.thumbClipW, s.thumbClipH);
        return s;
    }

    inline void TimelineEditorWindow::DrawFocusOverlay(FocusOverlay& o, const te_motion::BoardGeometry& g, double markerPx, bool draggable,
        const wchar_t* tagText, bool isMonitor)
    {
        namespace x = te::xaml;
        (void)draggable;
        (void)isMonitor;
        if (m_closed || m_closingStarted || !o.canvas) return;
        const bool annotate = tagText != nullptr;
        const bool show = g.valid && (annotate || g.motionActive);
        o.canvas.Visibility(show ? x::Visibility::Visible : x::Visibility::Collapsed);
        if (!show) return;
        const auto placeRect = [&o](te::shp::Rectangle const& r, const te::wf::Rect& rect)
        {
            te::ctl::Canvas::SetLeft(r, rect.X);
            te::ctl::Canvas::SetTop(r, rect.Y);
            r.Width(std::max(0.0, static_cast<double>(rect.Width)));
            r.Height(std::max(0.0, static_cast<double>(rect.Height)));
            r.Visibility(x::Visibility::Visible);
        };
        placeRect(o.picture, g.picture);
        if (annotate)
        {
            o.reach.Visibility(x::Visibility::Collapsed);
            o.anchor.Visibility(x::Visibility::Collapsed);
            o.crossH.Visibility(x::Visibility::Collapsed);
            o.crossV.Visibility(x::Visibility::Collapsed);
            o.tagText.Text(winrt::hstring(tagText));
            te::ctl::Canvas::SetLeft(o.tag, g.canvas.X + 8.0);
            te::ctl::Canvas::SetTop(o.tag, g.canvas.Y + 8.0);
            o.tag.Visibility(x::Visibility::Visible);
            return;
        }
        o.tag.Visibility(x::Visibility::Collapsed);
        placeRect(o.reach, g.reach);
        const double r = markerPx;
        te::ctl::Canvas::SetLeft(o.anchor, g.anchor.x - r);
        te::ctl::Canvas::SetTop(o.anchor, g.anchor.y - r);
        o.anchor.Width(r * 2.0);
        o.anchor.Height(r * 2.0);
        o.anchor.Visibility(x::Visibility::Visible);
        o.crossH.X1(g.canvas.X);
        o.crossH.X2(g.canvas.X + g.canvas.Width);
        o.crossH.Y1(g.anchor.y);
        o.crossH.Y2(g.anchor.y);
        o.crossV.X1(g.anchor.x);
        o.crossV.X2(g.anchor.x);
        o.crossV.Y1(g.canvas.Y);
        o.crossV.Y2(g.canvas.Y + g.canvas.Height);
        o.crossH.Visibility(x::Visibility::Visible);
        o.crossV.Visibility(x::Visibility::Visible);
    }

    inline void TimelineEditorWindow::UpdateFocusBoard()
    {
        if (m_closed || m_closingStarted) return;
        auto& ui = m_motionUi;
        const bool hasTimeline = m_timeline && m_previewW > 0 && m_previewH > 0 && m_shown100ns >= 0;
        const te::wf::Rect monitorBoard{ 0.0f, 0.0f, static_cast<float>(m_monitorFrameW), static_cast<float>(m_monitorFrameH) };
        te_motion::BoardGeometry monitorGeom{};
        int mode = 0;
        std::wstring tag;
        bool draggable = false;
        if (hasTimeline)
        {
            monitorGeom = te_motion::ComputeBoardGeometry(monitorBoard, m_previewW, m_previewH, *m_timeline, m_shown100ns);
            const MotionEvalContext ctx = te_motion::MakeEvalContext(*m_timeline, m_previewW, m_previewH);
            const bool openingActive = EvaluateOpeningState(m_timeline->motion.opening, m_shown100ns, ctx).active;
            if (monitorGeom.threeDActive || openingActive)
            {
                mode = 2;
                tag = (openingActive ? TrSource(L"开场姿态（3D / 位移）") : TrSource(L"3D 运镜")).str();
            }
            else if (monitorGeom.zoom > 1.0001)
            {
                mode = 1;
            }
        }
        m_focusGeom = monitorGeom;
        m_focusOverlayShown = mode;

        // Geometry of the selected zoom clip's target view (used while the
        // anchor is dragged: the reach is the clip's, the anchor follows the
        // cursor even inside an entry transition). Each board is computed
        // from the frozen view with its own size: the gesture may have
        // started on the inspector thumbnail, whose board is a fraction of
        // the monitor's.
        const ZoomClip* dragZoom = nullptr;
        if (m_focusDragging)
        {
            dragZoom = SelectedZoom();
            if (!dragZoom || mode == 2) m_focusDragging = false;
        }
        if (dragZoom)
        {
            monitorGeom = te_motion::ComputeBoardGeometry(monitorBoard, m_previewW, m_previewH, *m_timeline, m_shown100ns, &m_focusDragView);
            monitorGeom.anchor = monitorGeom.SourceToBoard(dragZoom->focusX, dragZoom->focusY);
            draggable = true;
        }
        else
        {
            draggable = ZoomClipDraggable();
        }
        DrawFocusOverlay(m_monitorOverlay, monitorGeom, 7.0, draggable, tag.empty() ? nullptr : tag.c_str(), true);
        m_monitorOverlay.canvas.IsHitTestVisible(draggable);
        te_motion_ui::SetHandCursor(m_monitorOverlay.canvas, draggable);

        // Inspector thumbnail of the same frame.
        if (ui.focusHost)
        {
            const double w = ui.focusHost.ActualWidth();
            const double h = ui.focusHost.ActualHeight();
            te_motion::BoardGeometry thumbGeom{};
            if (hasTimeline && w > 1.0 && h > 1.0)
            {
                const te::wf::Rect board{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
                if (dragZoom)
                {
                    thumbGeom = te_motion::ComputeBoardGeometry(board, m_previewW, m_previewH, *m_timeline, m_shown100ns, &m_focusDragView);
                    thumbGeom.anchor = thumbGeom.SourceToBoard(dragZoom->focusX, dragZoom->focusY);
                }
                else
                {
                    thumbGeom = te_motion::ComputeBoardGeometry(board, m_previewW, m_previewH, *m_timeline, m_shown100ns);
                }
            }
            DrawFocusOverlay(ui.focusOverlay, thumbGeom, 5.0, draggable, tag.empty() ? nullptr : tag.c_str(), false);
            ui.focusOverlay.canvas.IsHitTestVisible(draggable);
            te_motion_ui::SetHandCursor(ui.focusOverlay.canvas, draggable);
            if (ui.focusImage)
            {
                const te::med::ImageSource shown = ui.focusImage.Source();
                const te::med::ImageSource latest = m_monitorBitmap;   // WriteableBitmap -> ImageSource
                if (shown != latest) ui.focusImage.Source(latest);
            }
            if (ui.focusHint)
            {
                std::wstring hint;
                if (!hasTimeline) hint = TrSource(L"预览打开后显示最近一帧。");
                else if (mode == 2) hint = TrSource(L"当前帧带 3D / 开场姿态，焦点锚点不适用；拖动时间线查看其他位置。");
                else if (mode == 1 && draggable) hint = TrSource(L"拖动锚点调整焦点；虚线框为焦点可达范围（含边缘安全内缩），不会露出黑边。");
                else if (mode == 1) hint = TrSource(L"选中覆盖当前帧的缩放片段后即可拖动锚点。");
                else hint = TrSource(L"当前帧为 1× 全图；把播放头移到缩放片段内查看焦点。");
                if (ui.focusHint.Text() != winrt::hstring(hint)) ui.focusHint.Text(winrt::hstring(hint));
            }
        }
    }

    // Freezes the mapping for the whole gesture: the clip's target zoom /
    // focus at the shown frame, so a drag inside an entry transition still
    // reaches the full focus range of the clip. `board` is the drag source's
    // rect (monitor frame or inspector thumbnail).
    inline bool TimelineEditorWindow::BeginFocusDrag(const ZoomClip& z, const te::wf::Rect& board)
    {
        if (!m_timeline || !(board.Width > 0.0f) || !(board.Height > 0.0f)) return false;
        if (m_shown100ns < z.start100ns || m_shown100ns >= z.End100ns()) return false;
        MotionViewState view = EvaluateMotionState(*m_timeline, m_shown100ns,
            te_motion::MakeEvalContext(*m_timeline, m_previewW, m_previewH));
        view.zoom = z.zoom;
        view.centerX = z.focusX;
        view.centerY = z.focusY;
        m_focusDragView = view;
        m_focusDragGeom = te_motion::ComputeBoardGeometry(board, m_previewW, m_previewH, *m_timeline, m_shown100ns, &m_focusDragView);
        return m_focusDragGeom.valid;
    }

    inline void TimelineEditorWindow::FocusDragStart(te::xaml::UIElement const& source, te::wf::Rect board, te::inp::PointerRoutedEventArgs const& e)
    {
        if (!m_timeline || m_exportState == ExportState::Running) return;
        const ZoomClip* z = SelectedZoom();
        if (!z || m_focusGeom.threeDActive) return;
        if (!BeginFocusDrag(*z, board)) return;
        const auto pt = e.GetCurrentPoint(source);
        if (!pt.Properties().IsLeftButtonPressed()) return;
        const te::wf::Point p = pt.Position();
        if (p.X < board.X || p.Y < board.Y || p.X > board.X + board.Width || p.Y > board.Y + board.Height) return;
        m_focusDragOffset = te_motion::Pt{ p.X - m_focusDragGeom.anchor.x, p.Y - m_focusDragGeom.anchor.y };
        m_focusDragging = true;
        m_focusDragMoved = false;
        try { source.CapturePointer(e.Pointer()); } catch (...) {}
        UpdateFocusBoard();
        e.Handled(true);
    }

    inline void TimelineEditorWindow::FocusDragMove(te::xaml::UIElement const& source, te::inp::PointerRoutedEventArgs const& e, te::wf::Rect board)
    {
        (void)board;
        if (!m_focusDragging) return;
        const ZoomClip* z = SelectedZoom();
        if (!z)
        {
            FocusDragEnd();
            return;
        }
        const te::wf::Point p = e.GetCurrentPoint(source).Position();
        double fx = 0.0;
        double fy = 0.0;
        if (!m_focusDragGeom.BoardToSource(p.X - m_focusDragOffset.x, p.Y - m_focusDragOffset.y, fx, fy)) return;
        m_focusDragGeom.ClampFocus(fx, fy);
        if (std::abs(z->focusX - fx) < 1e-7 && std::abs(z->focusY - fy) < 1e-7) return;
        m_focusDragMoved = true;
        SetZoomClipFocus(fx, fy);
        e.Handled(true);
    }

    inline void TimelineEditorWindow::FocusDragEnd()
    {
        if (!m_focusDragging) return;
        m_focusDragging = false;
        m_focusDragGeom = te_motion::BoardGeometry{};
        m_focusDragView = MotionViewState{};
        if (m_focusDragMoved)
        {
            SetMotionLiveStatus(TrS("已调整焦点"));
            CommitMotionLive();
        }
        m_focusDragMoved = false;
        UpdateFocusBoard();
    }

    // -----------------------------------------------------------------------
    // Smoke-test probes
    // -----------------------------------------------------------------------

    // The focus reach of the shown frame for a picture of the given pixel
    // size on the given canvas. The timeline copy gets the size of its
    // primary screen source overridden, so the probe emulates a 1080p or a
    // 4K recording; reach and clamp bounds are source-normalized and must
    // not depend on the canvas (preview) resolution.
    inline bool TimelineEditorWindow::ProbeFocusReach(uint32_t pictureW, uint32_t pictureH, uint32_t canvasW, uint32_t canvasH,
        int64_t t100ns, FocusReachProbe& out) const
    {
        out = FocusReachProbe{};
        if (!m_timeline || pictureW < 2 || pictureH < 2 || canvasW < 2 || canvasH < 2 || t100ns < 0) return false;
        EditTimeline tl = *m_timeline;
        const EditMediaSource* primary = tl.PrimaryScreenSource();
        bool sized = false;
        for (EditMediaSource& src : tl.sources)
        {
            if (primary ? (src.id == primary->id) : (!sized && src.width >= 2 && src.height >= 2))
            {
                src.width = pictureW;
                src.height = pictureH;
                sized = true;
            }
        }
        if (!sized) return false;
        const te::wf::Rect board{ 0.0f, 0.0f, static_cast<float>(canvasW), static_cast<float>(canvasH) };
        const te_motion::BoardGeometry g = te_motion::ComputeBoardGeometry(board, canvasW, canvasH, tl, t100ns);
        if (!g.valid) return false;
        double loX = -1.0, loY = -1.0;
        double hiX = 2.0, hiY = 2.0;
        g.ClampFocus(loX, loY);
        g.ClampFocus(hiX, hiY);
        out.valid = true;
        out.zoom = g.zoom;
        out.reachMinX = g.reachMinX;
        out.reachMaxX = g.reachMaxX;
        out.reachMinY = g.reachMinY;
        out.reachMaxY = g.reachMaxY;
        out.clampMinX = loX;
        out.clampMinY = loY;
        out.clampMaxX = hiX;
        out.clampMaxY = hiY;
        return true;
    }

    // Emulates an anchor drag that started on a board of the given size (the
    // inspector thumbnail) and reads back what both overlays drew: each must
    // place the zoomed picture relative to its own board, not the drag
    // source. The drag state is restored before returning (no edit).
    inline bool TimelineEditorWindow::ProbeFocusDragFromBoard(double boardW, double boardH, FocusDragProbe& out)
    {
        out = FocusDragProbe{};
        const ZoomClip* z = SelectedZoom();
        if (!z || m_focusDragging || m_focusGeom.threeDActive || m_exportState == ExportState::Running) return false;
        const te::wf::Rect source{ 0.0f, 0.0f, static_cast<float>(boardW), static_cast<float>(boardH) };
        if (!BeginFocusDrag(*z, source)) return false;
        m_focusDragging = true;
        m_focusDragMoved = false;
        m_focusDragOffset = te_motion::Pt{ 0.0, 0.0 };
        UpdateFocusBoard();
        const bool dragging = m_focusDragging;
        out.zoom = m_focusDragView.zoom;
        out.monitorBoardW = m_monitorFrameW;
        out.monitorBoardH = m_monitorFrameH;
        const auto finiteOr0 = [](double v) noexcept { return std::isfinite(v) ? v : 0.0; };
        if (m_monitorOverlay.picture)
        {
            out.monitorPictureW = finiteOr0(m_monitorOverlay.picture.Width());
            out.monitorPictureH = finiteOr0(m_monitorOverlay.picture.Height());
        }
        if (m_monitorOverlay.anchor)
        {
            out.anchorX = finiteOr0(te::ctl::Canvas::GetLeft(m_monitorOverlay.anchor) + m_monitorOverlay.anchor.Width() * 0.5);
            out.anchorY = finiteOr0(te::ctl::Canvas::GetTop(m_monitorOverlay.anchor) + m_monitorOverlay.anchor.Height() * 0.5);
        }
        if (m_motionUi.focusHost)
        {
            out.thumbBoardW = m_motionUi.focusHost.ActualWidth();
            out.thumbBoardH = m_motionUi.focusHost.ActualHeight();
        }
        if (m_motionUi.focusOverlay.picture)
        {
            out.thumbPictureW = finiteOr0(m_motionUi.focusOverlay.picture.Width());
            out.thumbPictureH = finiteOr0(m_motionUi.focusOverlay.picture.Height());
        }
        FocusDragEnd();
        m_focusDragGeom = te_motion::BoardGeometry{};
        m_focusDragView = MotionViewState{};
        out.valid = dragging && out.monitorPictureW > 0.0 && out.monitorPictureH > 0.0;
        return out.valid;
    }

    // ==== TE_DEFINITIONS_APPEND_POINT ====
} // namespace mortalsc::ui

#include "TimelineEditorSceneUi.h"
#include "TimelineEditorAudioUi.h"
#include "TimelineEditorVisualUi.h"
#include "TimelineEditorSubtitleUi.h"
#include "TimelineEditorHtmlMotionUi.h"
#include "TimelineEditorPrerender.h"
// v0.15 editing assistant: logic (snapshot / bridge / worker tool path /
// providers) first, then the WinUI pane + quick bar built on top of it.
#include "TimelineEditorAssistant.h"
#include "TimelineEditorAssistantUi.h"
