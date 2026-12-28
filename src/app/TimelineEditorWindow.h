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
//   Every worker marshals its result back through the window's
//   DispatcherQueue, capturing weak_from_this() plus a shared AliveToken so a
//   callback can never touch a destroyed window.
//
// Shortcuts (also listed in the Ctrl+/ sheet): Space play/pause, Left/Right step
// one frame, Shift+Left/Right five frames, Home/End, S split, Q/W ripple trim
// before/after the playhead, D/Delete ripple delete, F freeze frame, B black,
// M marker, Ctrl+Z / Ctrl+Y / Ctrl+Shift+Z undo redo, Ctrl+S save, Ctrl+E export
// panel, Alt+X export selected range, Ctrl+/ shortcut sheet, Esc close overlay,
// + / - zoom, Ctrl+0 fit.
// ---------------------------------------------------------------------------

#include "TimelineEditorCommon.h"
#include "TimelineEditorTimeline.h"
#include "AppIcon.h"

#include <mmsystem.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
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

        inline const wchar_t* ClipKindLabel(EditClipKind kind) noexcept
        {
            switch (kind)
            {
            case EditClipKind::Freeze: return L"冻结帧";
            case EditClipKind::Black: return L"黑场";
            default: return L"媒体";
            }
        }

        inline std::wstring SourceKindLabel(EditSourceKind kind) noexcept
        {
            return kind == EditSourceKind::Screen ? L"屏幕轨" : L"外部媒体";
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
            std::string successMessage;
            std::string failurePrefix;
            bool copied = false;
            std::string storedPathUtf8;
            std::shared_ptr<const EditTimeline> timeline;   // result (worker)
            std::string error;                               // failure (worker)
            std::function<bool(BgEditJob&)> work;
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
        te::ctl::Button MakeToolButton(const wchar_t* glyph, const std::wstring& text, const wchar_t* tooltip, te::ctl::Button* out = nullptr);
        te::prim::ToggleButton MakeToolToggle(const wchar_t* glyph, const std::wstring& text, const wchar_t* tooltip, te::prim::ToggleButton* out = nullptr);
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
        void ApplyTimeline(std::shared_ptr<const EditTimeline> next, bool record, const char* status);
        void AfterTimelineChanged(bool structureChanged);
        void RecomputeMergeBoundaries();
        void CommitLiveSpeed();
        void ScheduleSave();
        void FlushSave();
        std::vector<std::string> EffectiveSelection() const;
        const EditClip* ClipForEdit() const noexcept;
        std::vector<std::string> SortedSelectionByStart() const;
        bool ApplyToEachSelected(const std::function<Result<EditTimeline>(const EditTimeline&, const std::string&)>& op,
            std::shared_ptr<const EditTimeline>& out, const char* failureStatus);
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
        void SetPlayButtonGlyph(const wchar_t* glyph, const wchar_t* tooltip);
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
        if (m_iconBig) { DestroyIcon(m_iconBig); m_iconBig = nullptr; }
        if (m_iconSmall) { DestroyIcon(m_iconSmall); m_iconSmall = nullptr; }
    }

    inline void TimelineEditorWindow::Construct()
    {
        if (m_constructed) return;
        m_constructed = true;
        CreateWindowShell();

        // Timers first: UI builders install handlers that reference them.
        m_playTimer = m_dq.CreateTimer();
        m_playTimer.Interval(std::chrono::milliseconds(33));
        m_playTimer.IsRepeating(true);
        m_playTimer.Tick([this](auto&&, auto&&) { OnPlaybackTick(); });
        m_saveTimer = m_dq.CreateTimer();
        m_saveTimer.Interval(std::chrono::milliseconds(600));
        m_saveTimer.IsRepeating(false);
        m_saveTimer.Tick([this](auto&&, auto&&) { FlushSave(); });
        m_layoutTimer = m_dq.CreateTimer();
        m_layoutTimer.Interval(std::chrono::milliseconds(400));
        m_layoutTimer.IsRepeating(false);
        m_layoutTimer.Tick([this](auto&&, auto&&) { PersistLayout(); });
        m_speedCommitTimer = m_dq.CreateTimer();
        m_speedCommitTimer.Interval(std::chrono::milliseconds(700));
        m_speedCommitTimer.IsRepeating(false);
        m_speedCommitTimer.Tick([this](auto&&, auto&&) { CommitLiveSpeed(); });

        BuildUi();
        m_window.Content(m_root);
        RegisterTimelineCallbacks();
        HookWindowEvents();

        LoadTimelineFromDisk(true);
        ApplyLayoutToWindow(true);
        ApplyTheme();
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
        m_window.Activate();
        // The window handle / AppWindow may only be materialised on first activation.
        RefreshWindowHandle();
        ApplyWindowIcons();
        if (!m_appWindowHooked) HookAppWindowEvents();
        if (!m_initialRectApplied) ApplyInitialWindowRect();
        if (!m_appWindow) LogWarn("[timeline-editor] AppWindow unavailable; using window-handle fallback");
        FocusRoot();
        RequestPreviewFrame(m_playhead100ns, true);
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

        m_undoBtn = MakeToolButton(L"\uE7A7", L"撤销", L"撤销 (Ctrl+Z)");
        hook(m_undoBtn, [this]() { Undo(); });
        m_redoBtn = MakeToolButton(L"\uE7A6", L"重做", L"重做 (Ctrl+Y)");
        hook(m_redoBtn, [this]() { Redo(); });
        bar.Children().Append(m_undoBtn);
        bar.Children().Append(m_redoBtn);
        bar.Children().Append(separator());

        m_splitBtn = MakeToolButton(L"\uE8C6", L"分割", L"在播放头分割 (S)");
        hook(m_splitBtn, [this]() { SplitAtPlayhead(); });
        m_deleteBtn = MakeToolButton(L"\uE74D", L"删除", L"删除所选片段，后续前移 (D / Delete)");
        hook(m_deleteBtn, [this]() { DeleteSelected(); });
        m_freezeBtn = MakeToolButton(L"\uE769", L"冻结帧", L"在播放头插入冻结帧 (F)");
        hook(m_freezeBtn, [this]() { InsertFreezeAtPlayhead(te::kTeDefaultFreezeSec); });
        m_blackBtn = MakeToolButton(L"\uE790", L"黑场", L"在播放头插入黑场 (B)");
        hook(m_blackBtn, [this]() { InsertBlackAtPlayhead(te::kTeDefaultBlackSec); });
        m_markerBtn = MakeToolButton(L"\uE7A1", L"标记", L"在播放头添加 / 移除标记 (M)");
        hook(m_markerBtn, [this]() { ToggleMarkerAtPlayhead(); });
        bar.Children().Append(m_splitBtn);
        bar.Children().Append(m_deleteBtn);
        bar.Children().Append(m_freezeBtn);
        bar.Children().Append(m_blackBtn);
        bar.Children().Append(m_markerBtn);
        bar.Children().Append(separator());

        m_fitBtn = MakeToolButton(L"\uE9A6", L"适应", L"适应整个时间线 (Ctrl+0)");
        hook(m_fitBtn, [this]() { ZoomToFit(); });
        bar.Children().Append(m_fitBtn);

        m_snapBtn = MakeToolToggle(L"\uE718", L"吸附", L"吸附到片段边界 / 标记 / 播放头");
        m_snapBtn.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetSnapEnabled(true); FocusRoot(); });
        m_snapBtn.Unchecked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetSnapEnabled(false); FocusRoot(); });
        bar.Children().Append(m_snapBtn);
        m_lowResBtn = MakeToolToggle(L"\uE9D2", L"流畅", L"低分辨率流畅预览（关闭为原画预览）");
        m_lowResBtn.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetLowResPreview(true); FocusRoot(); });
        m_lowResBtn.Unchecked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetLowResPreview(false); FocusRoot(); });
        bar.Children().Append(m_lowResBtn);
        m_binToggleBtn = MakeToolToggle(L"\uE8B7", L"媒体区", L"显示 / 隐藏左侧媒体区");
        m_binToggleBtn.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetMediaBinVisible(true); FocusRoot(); });
        m_binToggleBtn.Unchecked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetMediaBinVisible(false); FocusRoot(); });
        bar.Children().Append(m_binToggleBtn);
        m_inspectorToggleBtn = MakeToolToggle(L"\uE70F", L"属性", L"显示 / 隐藏右侧属性区");
        m_inspectorToggleBtn.Checked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetInspectorVisible(true); FocusRoot(); });
        m_inspectorToggleBtn.Unchecked([this](te::wf::IInspectable const&, x::RoutedEventArgs const&) { SetInspectorVisible(false); FocusRoot(); });
        bar.Children().Append(m_inspectorToggleBtn);
        bar.Children().Append(separator());

        m_helpBtn = MakeToolButton(L"\uE897", L"快捷键", L"快捷键一览 (Ctrl+/)");
        hook(m_helpBtn, [this]() { SetShortcutSheetVisible(!m_shortcutSheetVisible); });
        m_exportBtn = MakeToolButton(L"\uE72E", L"导出", L"导出 (Ctrl+E)");
        if (m_theme.primaryStyle) m_exportBtn.Style(m_theme.primaryStyle);
        hook(m_exportBtn, [this]() { SetExportPanelVisible(true, false); });
        bar.Children().Append(m_helpBtn);
        bar.Children().Append(m_exportBtn);

        m_toolbar.Children().Append(bar);
    }

    inline te::ctl::Button TimelineEditorWindow::MakeToolButton(
        const wchar_t* glyph, const std::wstring& text, const wchar_t* tooltip, te::ctl::Button* out)
    {
        te::ctl::Button b = te::TeGlyphButton(m_theme, glyph, text, m_theme.ghostStyle);
        b.Padding(te::xaml::Thickness{ 8, 4, 8, 4 });
        te::ctl::ToolTipService::SetToolTip(b, winrt::box_value(winrt::hstring(tooltip)));
        if (out) *out = b;
        return b;
    }

    inline te::prim::ToggleButton TimelineEditorWindow::MakeToolToggle(
        const wchar_t* glyph, const std::wstring& text, const wchar_t* tooltip, te::prim::ToggleButton* out)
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
        // Pointer positions are taken relative to the root so a splitter that
        // moves with the layout does not feed its own displacement back in.
        splitter.PointerEntered([this, splitter](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const&)
        {
            splitter.Background(m_theme.splitterHover);
        });
        splitter.PointerExited([this, splitter, id](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const&)
        {
            if (m_splitterDrag != id) splitter.Background(m_theme.splitter);
        });
        splitter.PointerPressed([this, splitter, id, horizontal](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto pt = e.GetCurrentPoint(m_root);
            if (!pt.Properties().IsLeftButtonPressed()) return;
            m_splitterDrag = id;
            m_splitterStartPos = horizontal ? pt.Position().Y : pt.Position().X;
            switch (id)
            {
            case 1: m_splitterStartValue = m_binCol.Width().Value; break;
            case 2: m_splitterStartValue = m_inspectorCol.Width().Value; break;
            default: m_splitterStartValue = m_timelineRow.Height().Value; break;
            }
            m_splitterElement = splitter;
            splitter.CapturePointer(e.Pointer());
            splitter.Background(m_theme.splitterHover);
            e.Handled(true);
        });
        splitter.PointerMoved([this, splitter, id, horizontal](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (m_splitterDrag != id) return;
            auto pt = e.GetCurrentPoint(m_root);
            const double pos = horizontal ? pt.Position().Y : pt.Position().X;
            const double delta = (pos - m_splitterStartPos) * (id == 2 ? -1.0 : 1.0);
            OnSplitterMoved(id, m_splitterStartValue + delta);
            e.Handled(true);
        });
        auto finish = [this, splitter, id](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (m_splitterDrag != id) return;
            m_splitterDrag = 0;
            m_splitterElement = nullptr;
            try { splitter.ReleasePointerCapture(e.Pointer()); } catch (...) {}
            splitter.Background(m_theme.splitter);
            PersistLayout();
            e.Handled(true);
        };
        splitter.PointerReleased(finish);
        splitter.PointerCaptureLost([this, splitter, id](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const&)
        {
            if (m_splitterDrag != id) return;
            m_splitterDrag = 0;
            m_splitterElement = nullptr;
            splitter.Background(m_theme.splitter);
            PersistLayout();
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
        c::ToolTipService::SetToolTip(m_importCopyBtn, winrt::box_value(winrt::hstring(L"复制 MP4 / 其他项目到本项目的 media 目录后插入时间线")));
        c::ToolTipService::SetToolTip(m_importRefBtn, winrt::box_value(winrt::hstring(L"原地引用外部媒体（不复制文件）并插入时间线")));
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

        m_monitorImage = c::Image{};
        m_monitorImage.Stretch(m::Stretch::Uniform);
        m_monitorImage.HorizontalAlignment(x::HorizontalAlignment::Center);
        m_monitorImage.VerticalAlignment(x::VerticalAlignment::Center);
        m_monitorImage.Visibility(x::Visibility::Collapsed);
        m_monitorGrid.Children().Append(m_monitorImage);

        m_monitorEmpty = te::TeText(m_theme, L"正在打开预览…", 13.0, true);
        m_monitorEmpty.HorizontalAlignment(x::HorizontalAlignment::Center);
        m_monitorEmpty.VerticalAlignment(x::VerticalAlignment::Center);
        m_monitorEmpty.IsHitTestVisible(false);
        m_monitorGrid.Children().Append(m_monitorEmpty);

        m_monitorGrid.SizeChanged([this](te::wf::IInspectable const&, x::SizeChangedEventArgs const&)
        {
            ComputePreviewSize();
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
        transport.Children().Append(m_toStartBtn);
        transport.Children().Append(m_stepBackBtn);
        transport.Children().Append(m_playBtn);
        transport.Children().Append(m_stepFwdBtn);
        transport.Children().Append(m_toEndBtn);
        transport.Children().Append(m_timecodeText);
        transport.Children().Append(m_durationText);
        transport.Children().Append(m_monitorBadge);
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

        body.Children().Append(MakeSectionTitle(L"片段"));
        m_clipInfoText = te::TeText(m_theme, L"未选择片段", 11.0, true);
        m_clipInfoText.TextWrapping(x::TextWrapping::Wrap);
        body.Children().Append(m_clipInfoText);

        auto labelRow = c::Grid{};
        labelRow.ColumnDefinitions().Append(te::TeColumn(44.0));
        labelRow.ColumnDefinitions().Append(te::TeColumnStar());
        auto labelCaption = te::TeText(m_theme, L"标签", 11.5, true);
        m_labelBox = c::TextBox{};
        m_labelBox.FontSize(12.5);
        m_labelBox.PlaceholderText(winrt::hstring(L"片段标签（可选）"));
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

        body.Children().Append(MakeSectionTitle(L"标记"));
        m_markerEmpty = te::TeText(m_theme, L"没有标记。双击标尺或在播放头按 M 添加。", 11.0, true);
        m_markerEmpty.TextWrapping(x::TextWrapping::Wrap);
        body.Children().Append(m_markerEmpty);
        m_markerList = te::TeStack(c::Orientation::Vertical, 4);
        body.Children().Append(m_markerList);

        body.Children().Append(MakeSectionTitle(L"项目"));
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
                SetStatus("设置标签失败：" + result.error.message);
                return;
            }
            ApplyTimeline(std::make_shared<EditTimeline>(std::move(result.value)), true, "已更新片段标签");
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
                next, "设置速度失败：") && next && next != m_timeline)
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
        c::ToolTipService::SetToolTip(m_zoomSlider, winrt::box_value(winrt::hstring(L"时间线缩放：滚轮缩放，Shift+滚轮 / 中键拖动平移")));
        m_zoomInBtn = te::TeIconButton(L"\uE8A3", L"放大 (+)", m_theme, 28.0);
        m_zoomFitBtn = te::TeIconButton(L"\uE9A6", L"适应整条时间线 (Ctrl+0)", m_theme, 28.0);
        m_snapToggleBtn = MakeToolToggle(L"\uE718", L"吸附", L"吸附到片段边界 / 标记 / 播放头");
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
        host.SizeChanged([this](te::wf::IInspectable const&, x::SizeChangedEventArgs const& e)
        {
            m_timelineCtl.SetTrackHeight(static_cast<double>(e.NewSize().Height) - 14.0 - te::kTeTrackTop);
        });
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
        m_expRangeWholeRadio.Content(winrt::box_value(winrt::hstring(L"整个时间线")));
        m_expRangeWholeRadio.GroupName(L"te_export_range");
        m_expRangeWholeRadio.IsChecked(true);
        m_expRangeSelectedRadio = c::RadioButton{};
        m_expRangeSelectedRadio.Content(winrt::box_value(winrt::hstring(L"所选连续片段范围 (Alt+X)")));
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
        body.Children().Append(makeCombo(L"分辨率", { L"原始分辨率", L"1080p", L"1440p", L"4K" }, m_expResolutionCombo));
        body.Children().Append(makeCombo(L"帧率", { L"30 fps", L"60 fps" }, m_expFpsCombo));
        body.Children().Append(makeCombo(L"编码", { L"H.264", L"HEVC (H.265)" }, m_expCodecCombo));
        body.Children().Append(makeCombo(L"质量", { L"紧凑", L"高", L"母版" }, m_expQualityCombo));
        m_expResolutionCombo.SelectedIndex(m_expResolutionIndex);
        m_expFpsCombo.SelectedIndex(m_expFpsIndex);
        m_expCodecCombo.SelectedIndex(m_expCodecIndex);
        m_expQualityCombo.SelectedIndex(m_expQualityIndex);

        m_expEstimateText = te::TeText(m_theme, L"", 11.5, true);
        m_expEstimateText.TextWrapping(x::TextWrapping::Wrap);
        body.Children().Append(m_expEstimateText);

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

        static const struct { const wchar_t* group; const wchar_t* keys; const wchar_t* desc; } kRows[] = {
            { L"播放", L"Space", L"播放 / 暂停" },
            { nullptr, L"\u2190 / \u2192", L"上一帧 / 下一帧" },
            { nullptr, L"Shift+\u2190 / Shift+\u2192", L"后退 / 前进 5 帧" },
            { nullptr, L"Home / End", L"跳到开头 / 结尾" },
            { L"编辑", L"S", L"在播放头分割片段" },
            { nullptr, L"Alt+\u70B9\u51FB\u7247\u6BB5", L"\u5728\u70B9\u51FB\u4F4D\u7F6E\u5206\u5272" },
            { nullptr, L"Q / W", L"\u6CE2\u7EB9\u4FEE\u526A\u64AD\u653E\u5934\u4E4B\u524D / \u4E4B\u540E" },
            { nullptr, L"D / Delete", L"\u5220\u9664\u6240\u9009\u7247\u6BB5\uFF08\u540E\u7EED\u524D\u79FB\uFF09" },
            { nullptr, L"F", L"\u63D2\u5165\u51BB\u7ED3\u5E27" },
            { nullptr, L"B", L"\u63D2\u5165\u9ED1\u573A" },
            { nullptr, L"M / \u53CC\u51FB\u6807\u5C3A", L"\u6DFB\u52A0 / \u79FB\u9664\u6807\u8BB0" },
            { nullptr, L"\u60AC\u505C\u5207\u53E3\u5904", L"\u5408\u5E76\u76F8\u90BB\u540C\u6E90\u7247\u6BB5" },
            { L"\u5386\u53F2", L"Ctrl+Z", L"\u64A4\u9500" },
            { nullptr, L"Ctrl+Y / Ctrl+Shift+Z", L"\u91CD\u505A" },
            { L"\u89C6\u56FE", L"+ / - / \u6EDA\u8F6E", L"\u653E\u5927 / \u7F29\u5C0F\u65F6\u95F4\u7EBF" },
            { nullptr, L"Ctrl+0", L"\u9002\u5E94\u6574\u4E2A\u65F6\u95F4\u7EBF" },
            { nullptr, L"Shift+\u6EDA\u8F6E / \u4E2D\u952E\u62D6\u52A8", L"\u5E73\u79FB\u65F6\u95F4\u7EBF" },
            { L"\u9762\u677F", L"Ctrl+E", L"\u5BFC\u51FA\u9762\u677F" },
            { nullptr, L"Alt+X", L"\u5BFC\u51FA\u6240\u9009\u8303\u56F4" },
            { nullptr, L"Ctrl+S", L"\u4FDD\u5B58\u65F6\u95F4\u7EBF" },
            { nullptr, L"Ctrl+/", L"\u5FEB\u6377\u952E\u4E00\u89C8" },
            { nullptr, L"Esc", L"\u5173\u95ED\u6D6E\u5C42" },
        };
        auto columns = c::Grid{};
        columns.ColumnDefinitions().Append(te::TeColumnStar());
        columns.ColumnDefinitions().Append(te::TeColumnStar());
        auto left = te::TeStack(c::Orientation::Vertical, 2);
        auto right = te::TeStack(c::Orientation::Vertical, 2);
        left.Margin(x::Thickness{ 0, 0, 12, 0 });
        right.Margin(x::Thickness{ 12, 0, 0, 0 });
        c::StackPanel target[2] = { left, right };
        int col = 0;
        for (const auto& row : kRows)
        {
            if (row.group)
            {
                auto g = te::TeText(m_theme, row.group, 11.0, true);
                g.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
                g.Margin(x::Thickness{ 0, 6, 0, 2 });
                target[col].Children().Append(g);
                if (row.group == std::wstring_view(L"\u5386\u53F2")) col = 1;   // 历史 starts the right column
            }
            auto line = c::Grid{};
            line.ColumnDefinitions().Append(te::TeColumn(150.0));
            line.ColumnDefinitions().Append(te::TeColumnStar());
            auto k = te::TeText(m_theme, row.keys, 11.5, false, true);
            auto d = te::TeText(m_theme, row.desc, 11.5, true);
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
            [this](wf::IInspectable const&, x::WindowActivatedEventArgs const& e)
            {
                if (e.WindowActivationState() == x::WindowActivationState::Deactivated)
                {
                    CommitLiveSpeed();
                    return;
                }
                FocusRoot();
            });
        if (m_root)
        {
            m_rootSizeRevoker = m_root.SizeChanged(winrt::auto_revoke,
                [this](wf::IInspectable const&, x::SizeChangedEventArgs const&) { SchedulePersistLayout(); });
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
                SetStatus("合并失败：" + r.error.message);
                return;
            }
            ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, "已合并相邻片段");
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
        m_timelineCtl.SetZoom(m_layout.zoomPxPerSec);
        ApplyPaneWidths();
        UpdateToolbarState();
        UpdateZoomUi();
        ComputePreviewSize();
        RequestPreviewFrame(m_playhead100ns, false);
        PersistLayout();
        SetStatus("已恢复默认布局");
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
        if (visible) m_exportPanelVisible = false;
        ShowOverlays();
        if (visible) FocusRoot();
    }

    inline void TimelineEditorWindow::SetExportPanelVisible(bool visible, bool rangeOnly)
    {
        if (visible)
        {
            m_exportPanelVisible = true;
            m_shortcutSheetVisible = false;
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
        namespace x = te::xaml;
        if (m_exportPanel) m_exportPanel.Visibility(m_exportPanelVisible ? x::Visibility::Visible : x::Visibility::Collapsed);
        if (m_shortcutSheet) m_shortcutSheet.Visibility(m_shortcutSheetVisible ? x::Visibility::Visible : x::Visibility::Collapsed);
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
                SetStatus("读取 edit_timeline.json 失败：" + result.error.message);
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
        m_previewError.clear();
        m_playhead100ns = previousPlayhead;
        if (m_playhead100ns > Duration100ns()) m_playhead100ns = 0;
        m_shown100ns = -1;
        AfterTimelineChanged(true);
        UpdateTitle();
        UpdateStatusBar();
        UpdateToolbarState();
    }

    inline void TimelineEditorWindow::OpenProject(std::string packageDirUtf8)
    {
        if (packageDirUtf8 == m_packageDirUtf8) return;
        StopPlayback();
        CommitLiveSpeed();
        if (m_dirty) FlushSave();
        CancelExportInternal(true);
        ++m_exportGen;   // stale completion callbacks of the old project are ignored
        if (m_bgJob) m_bgJob->cancel.store(true);
        if (m_bgThread.joinable() && m_bgThread.get_id() != std::this_thread::get_id()) m_bgThread.join();
        m_bgRunning.store(false);
        m_bgJob.reset();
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
        LoadTimelineFromDisk(false);
        StartPreviewWorker();
        RequestPreviewFrame(m_playhead100ns, true);
        m_window.Activate();
        FocusRoot();
        SetStatus("已打开项目：" + m_projectName);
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

    inline void TimelineEditorWindow::ApplyTimeline(std::shared_ptr<const EditTimeline> next, bool record, const char* status)
    {
        if (!next) return;
        if (m_speedLive) CommitLiveSpeed();
        if (record) m_history.Push(next);
        else if (!m_history.HasState()) m_history.Reset(next);
        m_timeline = next;
        m_dirty = true;
        AfterTimelineChanged(true);
        ScheduleSave();
        if (status) SetStatus(status);
    }

    inline void TimelineEditorWindow::AfterTimelineChanged(bool structureChanged)
    {
        if (!m_timeline) return;
        RecomputeMergeBoundaries();
        m_timelineCtl.SetTimeline(m_timeline);
        m_timelineCtl.SetSnapTimes(te_detail::CollectSnapTimes(*m_timeline, m_playhead100ns));
        m_timelineCtl.SetMergeBoundaries(m_mergeBoundaries);
        // Drop selections that no longer exist, then honour a pending selection.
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
        m_timelineCtl.SetPlayhead(m_playhead100ns);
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
        // Edits only rebind the preview session (SetTimeline); a real reopen is
        // requested by RebuildSourceList when the source set changed.
        RequestPreviewFrame(m_hover100ns >= 0 ? m_hover100ns : m_playhead100ns, false);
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
            SetStatus("已设置速度");
        }
        m_speedLiveBase.reset();
        UpdateToolbarState();
    }

    inline void TimelineEditorWindow::ScheduleSave()
    {
        if (m_closingStarted || !m_saveTimer) return;
        m_saveTimer.Stop();
        m_saveTimer.Start();
    }

    inline void TimelineEditorWindow::FlushSave()
    {
        if (m_saveTimer) m_saveTimer.Stop();
        if (!m_dirty || !m_timeline) return;
        const ErrorInfo saved = SaveEditTimeline(m_packageDirUtf8, *m_timeline, true);
        if (!saved.Ok())
        {
            SetStatus("保存 edit_timeline.json 失败：" + saved.message);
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
        if (m_dirty)
        {
            FlushSave();
            if (!m_dirty) SetStatus("已保存");
        }
        else
        {
            SetStatus("没有需要保存的更改");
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
        std::shared_ptr<const EditTimeline>& out, const char* failureStatus)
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
                if (failureStatus) SetStatus(std::string(failureStatus) + r.error.message);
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
        if (!m_history.Undo())
        {
            SetStatus("没有可撤销的操作");
            return;
        }
        m_timeline = m_history.Current();
        m_dirty = true;
        AfterTimelineChanged(true);
        ScheduleSave();
        SetStatus("已撤销");
    }

    inline void TimelineEditorWindow::Redo()
    {
        CommitLiveSpeed();
        if (!m_history.Redo())
        {
            SetStatus("没有可重做的操作");
            return;
        }
        m_timeline = m_history.Current();
        m_dirty = true;
        AfterTimelineChanged(true);
        ScheduleSave();
        SetStatus("已重做");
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
            SetStatus("时间线为空，无法播放");
            return;
        }
        if (m_playhead100ns >= Duration100ns()) SetPlayhead100ns(0);
        CommitLiveSpeed();
        m_playing = true;
        m_playStartClock = std::chrono::steady_clock::now();
        m_playStart100ns = m_playhead100ns;
        if (m_playTimer) m_playTimer.Start();
        UpdateToolbarState();
    }

    inline void TimelineEditorWindow::StopPlayback()
    {
        if (!m_playing) return;
        m_playing = false;
        if (m_playTimer) m_playTimer.Stop();
        UpdateToolbarState();
        RequestPreviewFrame(m_playhead100ns, false);
    }

    inline void TimelineEditorWindow::OnPlaybackTick()
    {
        if (!m_playing) return;
        const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - m_playStartClock).count();
        int64_t t = m_playStart100ns + elapsedNs / 100;
        const int64_t dur = Duration100ns();
        if (t >= dur)
        {
            m_playhead100ns = dur;
            m_timelineCtl.SetPlayhead(dur);
            UpdateTimeDisplay();
            StopPlayback();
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
            SetStatus("播放头不在片段内，无法分割");
            return false;
        }
        if (m_playhead100ns <= clip->timelineStart100ns || m_playhead100ns >= clip->TimelineEnd100ns())
        {
            SetStatus("播放头位于片段边界，无法分割");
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
            SetStatus("分割失败：" + r.error.message);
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
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, "已分割片段");
        return true;
    }

    inline bool TimelineEditorWindow::RippleTrimAtPlayhead(EditTrimSide side)
    {
        if (!m_timeline) return false;
        const EditClip* clip = m_timeline->ClipAt(m_playhead100ns);
        if (!clip)
        {
            SetStatus("播放头不在片段内，无法修剪");
            return false;
        }
        Result<EditTimeline> r = RippleTrimClip(*m_timeline, clip->id, side, m_playhead100ns);
        if (!r.Ok())
        {
            SetStatus("修剪失败：" + r.error.message);
            return false;
        }
        const int64_t dur = r.value.Duration100ns();
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true,
            side == EditTrimSide::Before ? "已修剪播放头之前的内容" : "已修剪播放头之后的内容");
        if (m_playhead100ns > dur) SetPlayhead100ns(dur);
        if (side == EditTrimSide::Before && clip->timelineStart100ns < m_playhead100ns) SetPlayhead100ns(clip->timelineStart100ns);
        return true;
    }

    inline bool TimelineEditorWindow::SetSpeedSelected(double speed)
    {
        if (!m_timeline) return false;
        std::shared_ptr<const EditTimeline> next;
        if (!ApplyToEachSelected([speed](const EditTimeline& tl, const std::string& id) { return SetClipSpeed(tl, id, speed); },
                next, "设置速度失败："))
        {
            return next == nullptr ? false : true;
        }
        ApplyTimeline(std::move(next), true, "已设置片段速度");
        return true;
    }

    inline bool TimelineEditorWindow::DeleteSelected()
    {
        if (!m_timeline) return false;
        std::vector<std::string> ids = SortedSelectionByStart();
        if (ids.empty())
        {
            SetStatus("没有可删除的片段");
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
                SetStatus("删除失败：" + r.error.message);
                return false;
            }
            current = std::make_shared<EditTimeline>(std::move(r.value));
        }
        m_pendingSelection.clear();
        m_selection.clear();
        ApplyTimeline(std::move(current), true, ids.size() == 1 ? "已删除片段（后续前移）" : "已删除所选片段（后续前移）");
        return true;
    }

    inline bool TimelineEditorWindow::MergeBoundary(int index)
    {
        if (!m_timeline || index < 0 || index >= static_cast<int>(m_mergeBoundaries.size())) return false;
        const TimelineEditorMergeBoundary& b = m_mergeBoundaries[static_cast<size_t>(index)];
        Result<EditTimeline> r = MergeClips(*m_timeline, b.firstId, b.secondId);
        if (!r.Ok())
        {
            SetStatus("合并失败：" + r.error.message);
            return false;
        }
        m_pendingSelection.clear();
        m_pendingSelection.push_back(b.firstId);
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, "已合并相邻同源片段");
        return true;
    }

    inline int TimelineEditorWindow::MergeAllAdjacent()
    {
        if (!m_timeline) return 0;
        size_t merged = 0;
        Result<EditTimeline> r = MergeAllAdjacentClips(*m_timeline, &merged);
        if (!r.Ok())
        {
            SetStatus("合并失败：" + r.error.message);
            return 0;
        }
        if (merged == 0)
        {
            SetStatus("没有可合并的相邻同源片段");
            return 0;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true,
            ("已合并 " + std::to_string(merged) + " 处相邻片段").c_str());
        return static_cast<int>(merged);
    }

    inline bool TimelineEditorWindow::InsertFreezeAtPlayhead(double seconds)
    {
        if (!m_timeline) return false;
        const EditClip* clip = m_timeline->ClipAt(m_playhead100ns);
        if (!clip || clip->kind != EditClipKind::Media)
        {
            SetStatus("播放头需要位于媒体片段内才能插入冻结帧");
            return false;
        }
        const int64_t dur = std::max<int64_t>(te::TeSecTo100(seconds), 1);
        Result<EditTimeline> r = InsertFreezeFrame(*m_timeline, clip->id, m_playhead100ns, dur);
        if (!r.Ok())
        {
            SetStatus("插入冻结帧失败：" + r.error.message);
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
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, "已插入冻结帧");
        return true;
    }

    inline bool TimelineEditorWindow::InsertBlackAtPlayhead(double seconds)
    {
        if (!m_timeline) return false;
        const int64_t dur = std::max<int64_t>(te::TeSecTo100(seconds), 1);
        Result<EditTimeline> r = InsertBlack(*m_timeline, m_playhead100ns, dur);
        if (!r.Ok())
        {
            SetStatus("插入黑场失败：" + r.error.message);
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
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, "已插入黑场");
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
        Result<EditTimeline> r = AddMarker(*m_timeline, t, "标记 " + std::to_string(m_timeline->markers.size() + 1));
        if (!r.Ok())
        {
            SetStatus("添加标记失败：" + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, "已添加标记");
        return true;
    }

    inline bool TimelineEditorWindow::RemoveMarker(const std::string& markerId)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = mortalsc::RemoveMarker(*m_timeline, markerId);   // core op (not the member)
        if (!r.Ok())
        {
            SetStatus("移除标记失败：" + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, "已移除标记");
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
        UpdateSelectionUi();
        UpdateInspector();
        UpdateToolbarState();
    }

    inline void TimelineEditorWindow::OnSourceDropped(int64_t at100ns, const TimelineEditorDragPayload& payload)
    {
        if (!m_timeline || payload.sourceId.empty()) return;
        const int64_t at = at100ns < 0 ? m_playhead100ns : at100ns;
        Result<EditTimeline> r = InsertClipFromSource(*m_timeline, payload.sourceId, at,
            payload.sourceIn100ns, payload.sourceOut100ns);
        if (!r.Ok())
        {
            SetStatus("插入失败：" + r.error.message);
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
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, "已从媒体区插入片段");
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
            SetStatus("上一个后台任务尚未完成，请稍候");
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
                if (!ok && j->error.empty()) j->error = "未知错误";
            }
            catch (const std::exception& ex)
            {
                j->error = ex.what();
                ok = false;
            }
            catch (...)
            {
                j->error = "未知错误";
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
            if (!job->clipIdToSelect.empty()) m_pendingSelection.push_back(job->clipIdToSelect);
            ApplyTimeline(job->timeline, true, job->successMessage.c_str());
            if (!job->clipIdToSelect.empty() && m_timeline)
            {
                if (const EditClip* clip = m_timeline->FindClip(job->clipIdToSelect))
                {
                    SetPlayhead100ns(clip->timelineStart100ns);
                    m_timelineCtl.ScrollToPlayhead();
                }
            }
            return;
        }
        const std::string error = job->failurePrefix + (job->error.empty() ? std::string("未知错误") : job->error);
        SetStatus(error);
        LogWarn("[timeline-editor] background edit failed: " + error);
    }

    inline void TimelineEditorWindow::StartImportDialog(ImportMediaMode mode)
    {
        if (m_host.automation) return;
        std::wstring path;
        if (!te::TePickMediaFileDialog(m_hwnd, mode == ImportMediaMode::Copy ? L"复制导入媒体" : L"引用导入媒体", L"", path)) return;
        ImportMediaPath(WideToUtf8(path), mode);
    }

    inline bool TimelineEditorWindow::ImportMediaPath(const std::string& pathUtf8, ImportMediaMode mode)
    {
        if (pathUtf8.empty() || !m_timeline) return false;
        if (m_bgRunning.load())
        {
            SetStatus("上一个后台任务尚未完成，请稍候");
            return false;
        }
        auto job = std::make_shared<BgEditJob>();
        const bool copy = mode == ImportMediaMode::Copy;
        job->title = copy ? "正在复制并导入媒体" : "正在引用导入媒体";
        job->successMessage = copy ? "已复制导入媒体并插入时间线" : "已引用导入媒体并插入时间线";
        job->failurePrefix = "导入失败：";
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
        if (!te::TePickMediaFileDialog(m_hwnd, L"重新链接媒体文件", initialDir, path)) return;
        RelinkSourcePath(sourceId, WideToUtf8(path));
    }

    inline bool TimelineEditorWindow::RelinkSourcePath(const std::string& sourceId, const std::string& pathUtf8)
    {
        if (sourceId.empty() || pathUtf8.empty() || !m_timeline) return false;
        if (m_bgRunning.load())
        {
            SetStatus("上一个后台任务尚未完成，请稍候");
            return false;
        }
        auto job = std::make_shared<BgEditJob>();
        job->title = "正在重新链接媒体";
        job->successMessage = "已重新链接媒体源";
        job->failurePrefix = "重新链接失败：";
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
        UnhookAppWindowEvents();
        StopPlayback();
        CommitLiveSpeed();
        if (m_dirty) FlushSave();
        PersistLayout();
        if (m_saveTimer) m_saveTimer.Stop();
        if (m_layoutTimer) m_layoutTimer.Stop();
        if (m_speedCommitTimer) m_speedCommitTimer.Stop();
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
        if (!force && !m_host.automation && m_exportState == ExportState::Running)
        {
            cancel = true;
            std::weak_ptr<TimelineEditorWindow> weak = weak_from_this();
            ShowConfirm(L"导出仍在进行", L"关闭剪辑台会取消当前导出并删除未完成的文件。确定要关闭吗？",
                [weak]() { auto self = weak.lock(); if (self) self->Close(true); });
            return;
        }
        BeginShutdown(force);
    }

    inline void TimelineEditorWindow::HandleClosed()
    {
        m_closed = true;
        BeginShutdown(true);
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
        dlg.CloseButtonText(winrt::hstring(L"确定"));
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
        dlg.PrimaryButtonText(winrt::hstring(L"确定"));
        dlg.CloseButtonText(winrt::hstring(L"取消"));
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
            meta += source.hasAudio ? L" \u00B7 \u6709\u97F3\u9891" : L" \u00B7 \u65E0\u97F3\u9891";
            if (source.external) meta += L" \u00B7 \u5916\u90E8\u6587\u4EF6";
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
            const wchar_t* label = te::TeCacheStateLabel(state);
            if (state == te::TeCacheState::Ready)
            {
                text += L"\u2713";
            }
            else if (label && *label)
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
                summary = std::to_wstring(sourceCount) + L" \u4E2A\u5A92\u4F53\u6E90 \u00B7 " +
                    std::to_wstring(m_timeline->clips.size()) + L" \u4E2A\u7247\u6BB5";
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
            L"\u62D6\u5230\u65F6\u95F4\u7EBF\u63D2\u5165\u6240\u9009\u8303\u56F4\u7684\u7247\u6BB5")));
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
            L"\u5728\u6761\u4E0A\u62D6\u52A8\u9884\u9009\u6765\u6E90\u8303\u56F4\uFF1B\u53CC\u51FB\u6062\u590D\u6574\u6BB5")));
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
                rangeText.Text(winrt::hstring(L"\u8303\u56F4 " + te::TeFormatTimecode(te::TeSecTo100(inSec)) + L" \u2013 " +
                    te::TeFormatTimecode(te::TeSecTo100(outSec)) + L" \u00B7 \u53CC\u51FB\u6761\u6062\u590D\u6574\u6BB5"));
            }
            else
            {
                rangeText.Text(winrt::hstring(L"\u5168\u6BB5 " + te::TeFormatTimecode(sourceDuration) +
                    L" \u00B7 \u5728\u6761\u4E0A\u62D6\u52A8\u53EF\u9884\u9009\u8303\u56F4"));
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
                SetStatus("\u5DF2\u9009\u4E2D\u8BE5\u5A92\u4F53\u6E90\u7684\u5168\u90E8\u7247\u6BB5");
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
                e.Data().Properties().Title(winrt::hstring(L"\u63D2\u5165\u5A92\u4F53\u7247\u6BB5"));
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
        struct UiGuard
        {
            bool& flag;
            explicit UiGuard(bool& f) : flag(f) { flag = true; }
            ~UiGuard() { flag = false; }
        } guard(m_updatingUi);

        const EditClip* clip = ClipForEdit();
        const EditMediaSource* source = (clip && m_timeline) ? m_timeline->FindSource(clip->sourceId) : nullptr;
        if (m_clipInfoText)
        {
            std::wstring info;
            if (!m_timeline || m_timeline->clips.empty())
            {
                info = L"\u65F6\u95F4\u7EBF\u8FD8\u6CA1\u6709\u7247\u6BB5\u3002\n\u4F7F\u7528\u5A92\u4F53\u533A\u7684\u300C\u590D\u5236\u5BFC\u5165 / \u5F15\u7528\u5BFC\u5165\u300D\u6DFB\u52A0\u5A92\u4F53\u3002";
            }
            else if (!clip)
            {
                info = L"\u672A\u9009\u62E9\u7247\u6BB5\u3002\n\u70B9\u51FB\u65F6\u95F4\u7EBF\u4E2D\u7684\u7247\u6BB5\uFF0C\u6216\u628A\u64AD\u653E\u5934\u79FB\u5230\u7247\u6BB5\u5185\u3002";
            }
            else
            {
                info = std::wstring(te_detail::ClipKindLabel(clip->kind));
                if (clip->kind == EditClipKind::Media)
                {
                    info += L" \u00B7 ";
                    info += source ? mortalsc::Utf8ToWide(te_detail::SourceNameUtf8(*source)) : L"\uFF08\u5A92\u4F53\u6E90\u7F3A\u5931\uFF09";
                }
                info += L"\n\u65F6\u95F4\u7EBF ";
                info += te_detail::SpanText(clip->timelineStart100ns, clip->TimelineEnd100ns());
                info += L" \u00B7 " + te::TeFormatDurationHuman(clip->duration100ns);
                if (clip->kind == EditClipKind::Media)
                {
                    info += L"\n\u6765\u6E90 " + te_detail::SpanText(clip->sourceIn100ns, clip->sourceOut100ns);
                    if (std::abs(clip->speed - 1.0) > 1e-9) info += L" \u00B7 \u901F\u5EA6 " + te_detail::SpeedText(clip->speed);
                }
                if (!clip->label.empty()) info += L"\n\u6807\u7B7E\uFF1A" + mortalsc::Utf8ToWide(clip->label);
                if (m_selection.size() > 1) info += L"\n\u5DF2\u9009\u62E9 " + std::to_wstring(m_selection.size()) + L" \u4E2A\u7247\u6BB5";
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
                ? std::wstring(L"\u5408\u5E76\u5168\u90E8\u76F8\u90BB\u540C\u6E90\u7247\u6BB5")
                : L"\u5408\u5E76\u5168\u90E8\u76F8\u90BB\u540C\u6E90\u7247\u6BB5 (" + std::to_wstring(m_mergeBoundaries.size()) + L")")));
        }
        if (m_projectInfoText)
        {
            std::wstring info = L"\u9879\u76EE\uFF1A" + mortalsc::Utf8ToWide(m_projectName);
            if (m_timeline)
            {
                info += L"\n\u7247\u6BB5 " + std::to_wstring(m_timeline->clips.size()) +
                    L" \u00B7 \u6807\u8BB0 " + std::to_wstring(m_timeline->markers.size()) +
                    L" \u00B7 \u5A92\u4F53\u6E90 " + std::to_wstring(m_timeline->sources.size());
                info += L"\n\u65F6\u957F " + te::TeFormatDurationHuman(m_timeline->Duration100ns());
                if (m_primaryW && m_primaryH)
                {
                    info += L" \u00B7 " + std::to_wstring(m_primaryW) + L"\u00D7" + std::to_wstring(m_primaryH);
                }
                info += m_timeline->derivedFromLegacyProject
                    ? L"\n\u6765\u6E90\uFF1A\u65E7\u7248\u5DE5\u7A0B\uFF08\u6574\u6BB5\u7247\u6BB5\uFF0C\u9996\u6B21\u7F16\u8F91\u540E\u5199\u5165 edit_timeline.json\uFF09"
                    : L"\n\u6765\u6E90\uFF1A\u526A\u8F91\u65F6\u95F4\u7EBF\uFF08edit_timeline.json\uFF09";
            }
            info += m_dirty ? L"\n\u6709\u672A\u4FDD\u5B58\u7684\u66F4\u6539" : (TimelineFileExists() ? L"\n\u5DF2\u4FDD\u5B58" : L"\n\u5C1A\u672A\u5199\u5165 edit_timeline.json");
            if (m_previewError.empty()) info += L"\n\u7F13\u5B58\u76EE\u5F55\uFF1A<\u7528\u6237\u76EE\u5F55>\\.mortalsc\\cache";
            else info += L"\n\u9884\u89C8\uFF1A" + mortalsc::Utf8ToWide(m_previewError);
            m_projectInfoText.Text(winrt::hstring(info));
        }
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
                L"\u2026 \u53E6\u6709 " + std::to_wstring(count - shown) + L" \u4E2A\u6807\u8BB0", 10.5, true));
        }
    }

    inline void TimelineEditorWindow::SetPlayButtonGlyph(const wchar_t* glyph, const wchar_t* tooltip)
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
            explicit UiGuard(bool& f) : flag(f) { flag = true; }
            ~UiGuard() { flag = false; }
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
        te_detail::TeSetToggle(m_snapBtn, m_layout.snapEnabled);
        te_detail::TeSetToggle(m_snapToggleBtn, m_layout.snapEnabled);
        te_detail::TeSetToggle(m_lowResBtn, m_layout.lowResPreview);
        te_detail::TeSetToggle(m_binToggleBtn, m_layout.mediaBinVisible);
        te_detail::TeSetToggle(m_inspectorToggleBtn, m_layout.inspectorVisible);
        SetPlayButtonGlyph(m_playing ? L"\uE769" : L"\uE768",
            m_playing ? L"\u6682\u505C (Space)" : L"\u64AD\u653E / \u6682\u505C (Space)");
        if (m_exportBtn) m_exportBtn.IsEnabled(!busy && hasClips);
        if (m_expStartBtn) m_expStartBtn.IsEnabled(!busy && hasClips);
        if (m_importCopyBtn) m_importCopyBtn.IsEnabled(!m_bgRunning.load());
        if (m_importRefBtn) m_importRefBtn.IsEnabled(!m_bgRunning.load());
        if (m_exportCancelBtn)
        {
            const bool cancelling = busy && m_exportJob && m_exportJob->cancel.load();
            m_exportCancelBtn.IsEnabled(busy && !cancelling);
            m_exportCancelBtn.Content(winrt::box_value(winrt::hstring(cancelling ? L"\u6B63\u5728\u53D6\u6D88\u2026" : L"\u53D6\u6D88\u5BFC\u51FA")));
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
                stats += m_layout.lowResPreview ? L" \u6D41\u7545" : L" \u539F\u753B";
            }
            if (m_lastFrameUsedGpu) stats += L" \u00B7 GPU";
            stats += m_layout.snapEnabled ? L" \u00B7 \u5438\u9644\u5F00" : L" \u00B7 \u5438\u9644\u5173";
            if (m_bgRunning.load()) stats += L" \u00B7 \u540E\u53F0\u4EFB\u52A1\u4E2D";
            if (m_exportState == ExportState::Running) stats += L" \u00B7 \u5BFC\u51FA\u4E2D";
            if (stats.empty()) stats = L"\u5C31\u7EEA";
            m_statsText.Text(winrt::hstring(stats));
        }
        if (m_statusText && m_statusUtf8.empty()) m_statusText.Text(winrt::hstring(L"\u5C31\u7EEA"));
    }

    inline void TimelineEditorWindow::UpdateTitle()
    {
        std::wstring title = L"\u526A\u8F91\u53F0 \u2014 " + mortalsc::Utf8ToWide(m_projectName);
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
                    badge += L" \u00B7 \u7247\u6BB5 " + std::to_wstring(index + 1) + L"/" + std::to_wstring(m_timeline->clips.size());
                }
                else
                {
                    badge = m_timeline->clips.empty() ? L"\u7A7A\u65F6\u95F4\u7EBF" : L"\u7ED3\u5C3E";
                }
            }
            if (m_hover100ns >= 0) badge += L" \u00B7 \u60AC\u505C\u9884\u89C8";
            if (m_lastFrameHasPip) badge += L" \u00B7 \u753B\u4E2D\u753B";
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
            text = L"\u65F6\u95F4\u7EBF\u4E3A\u7A7A\u3002\n\u4ECE\u5A92\u4F53\u533A\u62D6\u5165\u7247\u6BB5\uFF0C\u6216\u4F7F\u7528\u300C\u590D\u5236\u5BFC\u5165 / \u5F15\u7528\u5BFC\u5165\u300D\u6DFB\u52A0\u5A92\u4F53\u3002";
        }
        else if (!m_previewError.empty())
        {
            text = L"\u9884\u89C8\u4E0D\u53EF\u7528\uFF1A\n" + mortalsc::Utf8ToWide(m_previewError) + L"\n\uFF08\u5BFC\u51FA\u4E0D\u53D7\u5F71\u54CD\uFF09";
        }
        else if (m_shown100ns < 0)
        {
            text = m_layout.lowResPreview ? L"\u6B63\u5728\u6253\u5F00\u6D41\u7545\u9884\u89C8\u2026" : L"\u6B63\u5728\u6253\u5F00\u539F\u753B\u9884\u89C8\u2026";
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
            std::wstring info = L"\u7F29\u653E " + std::wstring(zoom) + L" px/s";
            if (m_timeline)
            {
                info += L" \u00B7 \u7247\u6BB5 " + std::to_wstring(m_timeline->clips.size()) +
                    L" \u00B7 \u6807\u8BB0 " + std::to_wstring(m_timeline->markers.size()) +
                    L" \u00B7 \u65F6\u957F " + te::TeFormatDurationHuman(m_timeline->Duration100ns());
            }
            m_timelineInfo.Text(winrt::hstring(info));
        }
    }

    inline void TimelineEditorWindow::UpdateExportPanelUi()
    {
        if (m_expResolutionCombo && m_expResolutionCombo.SelectedIndex() >= 0) m_expResolutionIndex = m_expResolutionCombo.SelectedIndex();
        if (m_expFpsCombo && m_expFpsCombo.SelectedIndex() >= 0) m_expFpsIndex = m_expFpsCombo.SelectedIndex();
        if (m_expCodecCombo && m_expCodecCombo.SelectedIndex() >= 0) m_expCodecIndex = m_expCodecCombo.SelectedIndex();
        if (m_expQualityCombo && m_expQualityCombo.SelectedIndex() >= 0) m_expQualityIndex = m_expQualityCombo.SelectedIndex();
        int64_t start100ns = 0;
        int64_t end100ns = 0;
        const bool hasRange = SelectedContiguousRange(start100ns, end100ns);
        if (m_expRangeSelectedRadio)
        {
            m_expRangeSelectedRadio.IsEnabled(hasRange);
            m_expRangeSelectedRadio.Content(winrt::box_value(winrt::hstring(hasRange
                ? L"\u6240\u9009\u8FDE\u7EED\u7247\u6BB5\u8303\u56F4 " + te_detail::SpanText(start100ns, end100ns) + L" (Alt+X)"
                : L"\u6240\u9009\u8FDE\u7EED\u7247\u6BB5\u8303\u56F4 (Alt+X) \u2014 \u8BF7\u5148\u9009\u4E2D\u8FDE\u7EED\u7247\u6BB5")));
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
                ? L"\u5BFC\u51FA\u6240\u9009\u8303\u56F4" : L"\u5BFC\u51FA\u6574\u4E2A\u65F6\u95F4\u7EBF")));
        }
        RefreshExportEstimate();
    }

    inline void TimelineEditorWindow::RefreshExportEstimate()
    {
        if (!m_expEstimateText) return;
        if (!m_timeline || m_timeline->clips.empty())
        {
            m_expEstimateText.Text(winrt::hstring(L"\u65F6\u95F4\u7EBF\u4E3A\u7A7A\uFF0C\u65E0\u6CD5\u5BFC\u51FA\u3002"));
            return;
        }
        EnsureHevcCapability();
        const TimelineExportOptions options = BuildExportOptions(m_expRangeOnly, "", true);
        Result<TimelineExportEstimate> estimate = EstimateTimelineExport(*m_timeline, options, m_primaryW, m_primaryH);
        if (!estimate.Ok())
        {
            m_expEstimateText.Text(winrt::hstring(L"\u65E0\u6CD5\u4F30\u7B97\uFF1A" + mortalsc::Utf8ToWide(estimate.error.message)));
            return;
        }
        const TimelineExportEstimate& e = estimate.value;
        std::wstring text = L"\u8F93\u51FA " + std::to_wstring(e.width) + L"\u00D7" + std::to_wstring(e.height) +
            L" \u00B7 " + std::to_wstring(e.fps) + L" fps \u00B7 " + mortalsc::Utf8ToWide(ToString(e.codec)) +
            L" \u00B7 " + mortalsc::Utf8ToWide(TimelineExportQualityLabel(e.quality)) +
            L" \u00B7 \u65F6\u957F " + te::TeFormatDurationHuman(e.duration100ns);
        text += L"\n\u89C6\u9891 " + std::to_wstring(e.videoBitrateMbps) + L" Mbps";
        if (e.audioKbps > 0) text += L" \u00B7 \u97F3\u9891 " + std::to_wstring(e.audioKbps) + L" kbps";
        text += L" \u00B7 \u9884\u8BA1\u7EA6 " + mortalsc::Utf8ToWide(FormatFileSizeHuman(e.estimatedSizeBytes));
        if (m_expRangeOnly)
        {
            int64_t start100ns = 0;
            int64_t end100ns = 0;
            if (SelectedContiguousRange(start100ns, end100ns))
            {
                text += L"\n\u8303\u56F4 " + te_detail::SpanText(start100ns, end100ns);
            }
        }
        if (e.hevcSpaceSaving && e.codec == VideoCodec::H264)
        {
            text += L"\n\u63D0\u793A\uFF1A\u5207\u6362\u5230 HEVC \u53EF\u660E\u663E\u51CF\u5C0F\u6587\u4EF6\u4F53\u79EF\u3002";
        }
        if (e.codec == VideoCodec::Hevc && m_hevcChecked && !m_hevcAvailable)
        {
            text += L"\n\u6CE8\u610F\uFF1A\u672A\u68C0\u6D4B\u5230\u53EF\u7528\u7684 HEVC \u786C\u4EF6\u7F16\u7801\u5668\uFF0C\u5BFC\u51FA\u53EF\u80FD\u5931\u8D25\u3002";
        }
        m_expEstimateText.Text(winrt::hstring(text));
    }

    inline void TimelineEditorWindow::UpdateExportStrip()
    {
        namespace x = te::xaml;
        if (!m_exportStrip) return;
        const bool running = m_exportState == ExportState::Running;
        const bool show = m_exportStripVisible &&
            (running || !m_exportLastPath.empty() || !m_exportLastError.empty() || m_exportState == ExportState::Cancelled);
        m_exportStrip.Visibility(show ? x::Visibility::Visible : x::Visibility::Collapsed);
        if (!show) return;
        std::wstring status;
        switch (m_exportState)
        {
        case ExportState::Running:
            status = (m_exportJob && m_exportJob->cancel.load()) ? L"\u6B63\u5728\u53D6\u6D88\u5BFC\u51FA\u2026"
                : L"\u6B63\u5728\u5BFC\u51FA\u2026 " + (m_exportJob ? mortalsc::Utf8ToWide(te_detail::FileNameOf(m_exportJob->outputPathUtf8)) : L"");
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
            status = L"\u5BFC\u51FA\u5B8C\u6210\uFF1A" + mortalsc::Utf8ToWide(m_exportLastPath) +
                L"\uFF08" + mortalsc::Utf8ToWide(FormatFileSizeHuman(size)) + L"\uFF09";
            break;
        }
        case ExportState::Cancelled:
            status = L"\u5DF2\u53D6\u6D88\u5BFC\u51FA\uFF0C\u672A\u5B8C\u6210\u7684\u6587\u4EF6\u5DF2\u6E05\u7406\u3002";
            break;
        case ExportState::Failed:
            status = L"\u5BFC\u51FA\u5931\u8D25\uFF1A" + mortalsc::Utf8ToWide(m_exportLastError);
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
            visual->waveError = "\u6587\u4EF6\u7F3A\u5931";
            visual->thumbError = "\u6587\u4EF6\u7F3A\u5931";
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
        if (!visual) return;
        namespace x = te::xaml;
        const std::string& id = visual->sourceId;
        auto badgeText = [](const wchar_t* prefix, te::TeCacheState state, bool exists) -> std::wstring
        {
            if (!exists) return std::wstring(prefix) + L" \u00B7 \u6587\u4EF6\u7F3A\u5931";
            const wchar_t* label = te::TeCacheStateLabel(state);
            if (!label || !*label) return std::wstring(prefix);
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
            waveIt->second.Text(winrt::hstring(badgeText(L"\u6CE2\u5F62", visual->waveState, visual->fileExists)));
            waveIt->second.Foreground(brushFor(visual->waveState, visual->fileExists));
        }
        auto thumbIt = m_cardThumbBadge.find(id);
        if (thumbIt != m_cardThumbBadge.end() && thumbIt->second)
        {
            thumbIt->second.Text(winrt::hstring(badgeText(L"\u7F29\u7565\u56FE", visual->thumbState, visual->fileExists)));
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
        uint32_t fitW = 0;
        uint32_t fitH = 0;
        te::TeFitEven(m_primaryW, m_primaryH, boxW, boxH, fitW, fitH);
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
        fitW = (std::max)(320u, fitW);
        fitH = (std::max)(180u, fitH);
        if (fitW == m_previewW && fitH == m_previewH) return;
        m_previewW = fitW;
        m_previewH = fitH;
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
            OnPreviewFailed(error.empty() ? "\u672A\u77E5\u9519\u8BEF" : error);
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
        }
        UpdateMonitorHint();
        UpdateStatusBar();
    }

    inline void TimelineEditorWindow::OnPreviewFrame(uint64_t epoch, TimelinePreviewFrameResult frame)
    {
        if (epoch < m_shownEpoch) return;    // a newer frame is already on screen
        if (!frame.success)
        {
            if (frame.cancelled) return;
            OnPreviewFailed(frame.error.message.empty() ? "\u6E32\u67D3\u5931\u8D25" : frame.error.message);
            return;
        }
        if (!frame.bgraPixels.empty() && frame.width && frame.height)
        {
            m_shownEpoch = epoch;
            m_monitorBitmap = te::TeBitmapFromBgra(frame.bgraPixels.data(), frame.width, frame.height, m_monitorBitmap);
            if (m_monitorImage && m_monitorBitmap)
            {
                m_monitorImage.Source(m_monitorBitmap);
                m_shown100ns = frame.timeline100ns;
                m_framesRendered.fetch_add(1);
            }
            m_previewW = frame.width;
            m_previewH = frame.height;
        }
        m_previewError.clear();
        m_framePending = false;
        m_lastFrameUsedGpu = frame.usedHardwareGpu;
        m_lastFrameComposited = frame.compositorApplied;
        m_lastFrameHasPip = frame.cameraPipApplied;
        m_lastFrameClipIndex = frame.clipIndex;
        m_lastFrameKind = frame.clipKind;
        for (const std::string& warning : frame.warnings)
        {
            LogWarn("[timeline-editor] preview frame: " + warning);
        }
        UpdateMonitorHint();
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
            SetStatus("\u5DF2\u6709\u5BFC\u51FA\u4EFB\u52A1\u5728\u8FD0\u884C");
            return false;
        }
        if (!m_timeline || m_timeline->clips.empty())
        {
            SetStatus("\u65F6\u95F4\u7EBF\u4E3A\u7A7A\uFF0C\u65E0\u6CD5\u5BFC\u51FA");
            return false;
        }
        if (rangeOnly)
        {
            int64_t start100ns = 0;
            int64_t end100ns = 0;
            if (!SelectedContiguousRange(start100ns, end100ns))
            {
                SetStatus("\u8BF7\u5148\u9009\u4E2D\u8FDE\u7EED\u7684\u7247\u6BB5\u8303\u56F4");
                return false;
            }
        }
        EnsureHevcCapability();
        CommitLiveSpeed();               // the export must see the slider's current speed
        if (m_dirty) FlushSave();

        const std::string dir = m_host.exportDirUtf8.empty() ? GetDefaultVideosDirUtf8() : m_host.exportDirUtf8;
        ErrorInfo made = EnsureDirectoryExists(dir);
        if (made.Ok()) made = CheckDirectoryWritable(dir);
        if (!made.Ok())
        {
            SetStatus("\u5BFC\u51FA\u76EE\u5F55\u4E0D\u53EF\u7528");
            ShowMessage(L"\u65E0\u6CD5\u5BFC\u51FA",
                L"\u5BFC\u51FA\u76EE\u5F55\u4E0D\u53EF\u7528\uFF1A\n" + mortalsc::Utf8ToWide(dir) + L"\n" + mortalsc::Utf8ToWide(made.message));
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
            SetStatus("\u5BFC\u51FA\u53C2\u6570\u65E0\u6548");
            ShowMessage(L"\u65E0\u6CD5\u5BFC\u51FA", L"\u5BFC\u51FA\u53C2\u6570\u65E0\u6548\uFF1A" + mortalsc::Utf8ToWide(valid.message));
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
        SetStatus(rangeOnly ? "\u6B63\u5728\u5BFC\u51FA\u6240\u9009\u8303\u56F4\u2026" : "\u6B63\u5728\u5BFC\u51FA\u6574\u4E2A\u65F6\u95F4\u7EBF\u2026");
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
            result.error = ErrorInfo::Make(ErrorCode::RuntimeError, std::string("\u5BFC\u51FA\u7EBF\u7A0B\u5F02\u5E38\uFF1A") + ex.what());
        }
        catch (...)
        {
            result = TimelineExportResult{};
            result.error = ErrorInfo::Make(ErrorCode::RuntimeError, "\u5BFC\u51FA\u7EBF\u7A0B\u5F02\u5E38");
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
            SetStatus("\u5DF2\u53D6\u6D88\u5BFC\u51FA\uFF0C\u672A\u5B8C\u6210\u7684\u6587\u4EF6\u5DF2\u6E05\u7406");
            LogInfo("[timeline-editor] export cancelled: " + job->outputPathUtf8);
        }
        else if (result.success)
        {
            m_exportState = ExportState::Completed;
            m_exportLastPath = result.outputPath.empty() ? job->outputPathUtf8 : result.outputPath;
            m_exportLastError.clear();
            m_exportLastPercent = 100;
            SetStatus("\u5BFC\u51FA\u5B8C\u6210\uFF1A" + te_detail::FileNameOf(m_exportLastPath) +
                "\uFF08" + FormatFileSizeHuman(result.fileSizeBytes) + "\uFF09");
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
            SetStatus("\u5BFC\u51FA\u5931\u8D25\uFF1A" + result.error.message);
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
            ShowMessage(L"\u5BFC\u51FA\u5931\u8D25",
                L"\u5BFC\u51FA\u5931\u8D25\uFF1A\n" + mortalsc::Utf8ToWide(result.error.message) +
                L"\n\n\u8F93\u51FA\uFF1A" + mortalsc::Utf8ToWide(job->outputPathUtf8));
        }
    }

    inline void TimelineEditorWindow::CancelExport()
    {
        const std::shared_ptr<ExportJob> job = m_exportJob;
        if (m_exportState != ExportState::Running || !job) return;
        job->cancel.store(true);
        SetStatus("\u6B63\u5728\u53D6\u6D88\u5BFC\u51FA\u2026");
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
        // to commit); Esc always leaves the control / overlay.
        bool inTextEntry = false;
        {
            x::DependencyObject node = e.OriginalSource().try_as<x::DependencyObject>();
            int depth = 0;
            while (node && depth < 16)
            {
                if (node.try_as<c::TextBox>() || node.try_as<c::ComboBox>() || node.try_as<c::Slider>() ||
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
            if (m_exportPanelVisible)
            {
                SetExportPanelVisible(false);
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

        auto done = [&]() { e.Handled(true); FocusRoot(); };

        // Ctrl+/ (OEM 2 = 191 on US layouts; Divide = numpad).
        const bool slash = vk == 191 || key == VirtualKey::Divide;
        if (ctrl && slash && !alt)
        {
            SetShortcutSheetVisible(!m_shortcutSheetVisible);
            done();
            return;
        }
        if (ctrl && !alt)
        {
            switch (vk)
            {
            case 'Z':
                if (shift) Redo(); else Undo();
                done();
                return;
            case 'Y':
                Redo();
                done();
                return;
            case 'S':
                SaveNow();   // sets its own status line
                done();
                return;
            case 'E':
                SetExportPanelVisible(true, false);
                done();
                return;
            case '0':
            case VK_NUMPAD0:
                ZoomToFit();
                done();
                return;
            default:
                break;
            }
            return;
        }
        if (alt)
        {
            if (vk == 'X')
            {
                SetExportPanelVisible(true, true);
                done();
            }
            return;
        }
        if (m_exportPanelVisible)
        {
            if (key == VirtualKey::Enter)
            {
                StartExport(m_expRangeOnly);
                done();
            }
            return;
        }
        if (m_shortcutSheetVisible)
        {
            if (key == VirtualKey::Enter || key == VirtualKey::Space)
            {
                SetShortcutSheetVisible(false);
                done();
            }
            return;
        }

        switch (vk)
        {
        case VK_SPACE:
            SetPlaying(!m_playing);
            done();
            return;
        case VK_LEFT:
            StepPlayhead(-(shift ? 5 : 1) * FrameStep100ns());
            m_timelineCtl.ScrollToPlayhead();
            done();
            return;
        case VK_RIGHT:
            StepPlayhead((shift ? 5 : 1) * FrameStep100ns());
            m_timelineCtl.ScrollToPlayhead();
            done();
            return;
        case VK_HOME:
            SetPlayhead100ns(0);
            m_timelineCtl.ScrollToPlayhead();
            done();
            return;
        case VK_END:
            SetPlayhead100ns(Duration100ns());
            m_timelineCtl.ScrollToPlayhead();
            done();
            return;
        case 'S':
            SplitAtPlayhead();
            done();
            return;
        case 'D':
        case VK_DELETE:
            DeleteSelected();
            done();
            return;
        case 'Q':
            RippleTrimAtPlayhead(EditTrimSide::Before);
            done();
            return;
        case 'W':
            RippleTrimAtPlayhead(EditTrimSide::After);
            done();
            return;
        case 'F':
            InsertFreezeAtPlayhead(te::kTeDefaultFreezeSec);
            done();
            return;
        case 'B':
            InsertBlackAtPlayhead(te::kTeDefaultBlackSec);
            done();
            return;
        case 'M':
            ToggleMarkerAtPlayhead();
            done();
            return;
        case VK_ADD:
        case 187:   // OEM plus on US layouts
            m_timelineCtl.ZoomBy(1.5);
            done();
            return;
        case VK_SUBTRACT:
        case 189:   // OEM minus on US layouts
            m_timelineCtl.ZoomBy(1.0 / 1.5);
            done();
            return;
        default:
            break;
        }
    }
    // ==== TE_DEFINITIONS_END ====
    // ==== TE_DEFINITIONS_APPEND_POINT ====
} // namespace mortalsc::ui
