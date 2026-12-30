#pragma once

// ---------------------------------------------------------------------------
// v0.8 剪辑台 bottom timeline control (header-only, see TimelineEditorCommon.h).
//
// Manual Canvas drawing: ruler + marker lane + one main track holding Media /
// Freeze / Black clips (thumbnail filmstrip + waveform via the shared media
// cache), markers, playhead, hover-scrub indicator, merge affordance at
// mergeable cuts and the drop target for media-bin drags. Pointer handling
// covers click/drag playhead, hover scrubbing, Alt+click split, Ctrl+click
// multi-select, double-click ruler marker toggle, wheel zoom around the
// pointer, Shift/Ctrl+wheel or middle-drag panning and drag-drop insertion.
//
// v0.9: two always-visible motion lanes under the main track (缩放 / 3D) hold
// the camera-motion clips. Click selects, drag moves, edge drag trims, a
// click / drag on the empty lane creates a clip; the window applies every
// change through the v0.8 history funnel.
// ---------------------------------------------------------------------------

#include "TimelineEditorCommon.h"
#include "TimelineEditorMotion.h"
#include "TimelineEditorScene.h"

#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Input.h>

#include <chrono>
#include <cstring>

namespace mortalsc::ui
{
    // v0.12 visual lane families (declared with the lane constants in te).
    using te::VisualLaneFamily;

    // Media-bin -> timeline drag payload (owned by the window; the control
    // only reads it while a drag is in flight).
    struct TimelineEditorDragPayload
    {
        std::string sourceId;
        int64_t sourceIn100ns = 0;
        int64_t sourceOut100ns = -1;
    };

    struct TimelineEditorMergeBoundary
    {
        std::string firstId;
        std::string secondId;
        int64_t time100ns = 0;
    };

    struct TimelineEditorTimelineCallbacks
    {
        std::function<void(int64_t)> onPlayheadChanged;   // user moved the playhead
        std::function<void(int64_t)> onHoverTime;         // hover scrub (100ns, -1 = left the control)
        std::function<void(int64_t, const std::string&)> onSplitAt;
        std::function<void(int64_t)> onMarkerToggle;
        std::function<void(const std::string&, const std::string&)> onMerge;
        std::function<void(const std::vector<std::string>&)> onSelectionChanged;
        std::function<void(int64_t, const TimelineEditorDragPayload&)> onSourceDropped;
        std::function<void(double, double)> onViewChanged;  // zoom (px/s), scroll (s)
        // v0.9 motion lanes. The control only reports; the window owns the
        // selection, the edits and the history.
        std::function<void(MotionClipKind, const std::string&, bool)> onMotionClipClicked;     // kind, id, ctrl
        std::function<void(MotionClipKind, int64_t, int64_t)> onMotionLaneCreate;              // kind, start, duration (0 = default)
        std::function<void(MotionClipKind, const std::string&, int64_t, int64_t, bool)> onMotionClipDrag;  // kind, id, start, duration, final
        // v0.10 camera motion lane (3rd lane under zoom & 3D).
        std::function<void(const std::string&, bool)> onCameraMotionClicked;                   // id, ctrl
        std::function<void(int64_t, int64_t)> onCameraMotionLaneCreate;                        // start, duration (0 = default)
        std::function<void(const std::string&, int64_t, int64_t, bool)> onCameraMotionDrag;    // id, start, duration, final
        // v0.11 audio lanes (music / sfx row + voice-over row). Click selects
        // (ctrl toggles), Alt+click splits at the clicked position; the window
        // owns the selection, the edits and the history.
        std::function<void(const std::string&, bool)> onAudioClipClicked;                      // id, ctrl
        std::function<void(int64_t, const std::string&)> onAudioSplitAt;                       // time, id
        // v0.12 visual lanes (dynamic rows under the subtitle lane: privacy = blur +
        // spotlight, visual = B-Roll overlays + stickers; one row per layer track).
        std::function<void(VisualLaneFamily, const std::string&, bool)> onVisualClipClicked;            // family, id, ctrl
        std::function<void(VisualLaneFamily, int64_t, int64_t)> onVisualLaneCreate;                     // family, start, duration (0 = default)
        std::function<void(VisualLaneFamily, const std::string&, int64_t, int64_t, bool)> onVisualClipDrag; // family, id, start, duration, final
        // Fired after a rebuild in which the dynamic visual-lane block height
        // changed (rows appeared / disappeared); the host re-fits the track height.
        std::function<void(double)> onVisualLanesChanged;                               // block height (DIPs)
        // v0.13 blue subtitle lane (4th lane under camera).
        std::function<void(const std::string&, bool)> onSubtitleClicked;                       // cueId, ctrl
        std::function<void(int64_t, int64_t)> onSubtitleLaneCreate;                            // start, duration (0 = default)
        std::function<void(const std::string&, int64_t, int64_t, bool)> onSubtitleDrag;        // cueId, start, duration, final
        // v0.14 HTML motion lanes (one row per overlay track in use, under the
        // visual rows). Click selects, drag moves / trims, a press on an empty
        // row creates an overlay on that track; the window owns the selection,
        // the edits and the history.
        std::function<void(const std::string&, bool)> onHtmlClipClicked;                    // id, ctrl
        std::function<void(int, int64_t, int64_t)> onHtmlLaneCreate;                        // track, start, duration (0 = default)
        std::function<void(const std::string&, int64_t, int64_t, bool)> onHtmlClipDrag;     // id, start, duration, final
    };

    class TimelineEditorTimelineControl
    {
    public:
        TimelineEditorTimelineControl() = default;
        ~TimelineEditorTimelineControl() { Detach(); }
        TimelineEditorTimelineControl(const TimelineEditorTimelineControl&) = delete;
        TimelineEditorTimelineControl& operator=(const TimelineEditorTimelineControl&) = delete;

        void Detach() noexcept
        {
            if (m_alive) m_alive->store(false);
            callbacks = {};
        }

        void Build(const te::TeTheme& theme);
        te::xaml::FrameworkElement Root() const noexcept { return m_root; }

        void SetTheme(const te::TeTheme& theme);
        void SetTimeline(std::shared_ptr<const EditTimeline> timeline);
        void SetSourceVisuals(const std::vector<std::shared_ptr<te::TeSourceVisual>>* visuals) noexcept { m_visuals = visuals; }
        void SetSnapTimes(std::vector<int64_t> times);
        void SetMergeBoundaries(std::vector<TimelineEditorMergeBoundary> boundaries);
        void SetZoom(double pxPerSec, double anchorSec = -1.0, double anchorX = -1.0);
        void SetScrollSec(double sec);
        void SetPlayhead(int64_t time100ns);
        void SetSelection(std::vector<std::string> clipIds);
        void SetSnapEnabled(bool enabled) noexcept { m_snapEnabled = enabled; }
        void SetTrackHeight(double px);
        void SetInsertGhost(int64_t time100ns, int64_t duration100ns);
        // v0.15 assistant inspection pointer: an independent blue range marker
        // (band + edge lines) that highlights what the assistant is looking at.
        // It never moves the playhead and is not hit-testable.
        void SetInspectionRange(int64_t start100ns, int64_t end100ns);
        void ClearInspectionRange();
        bool HasInspectionRange() const noexcept { return m_inspectStart100ns >= 0; }
        int64_t InspectionStart100ns() const noexcept { return m_inspectStart100ns; }
        int64_t InspectionEnd100ns() const noexcept { return m_inspectEnd100ns; }
        void SetDragPayload(const TimelineEditorDragPayload* payload) noexcept { m_dragPayload = payload; }
        void Fit();
        void ZoomBy(double factor);
        void ScrollToPlayhead();
        void Refresh();
        // v0.9 motion-lane selection (one clip; owned by the window).
        void SetMotionSelection(MotionClipKind kind, std::string id);
        bool HasMotionSelection() const noexcept { return !m_motionSelId.empty(); }
        MotionClipKind MotionSelectionKind() const noexcept { return m_motionSelKind; }
        const std::string& MotionSelectionId() const noexcept { return m_motionSelId; }
        // v0.10 camera-motion-lane selection.
        void SetCameraMotionSelection(std::string id);
        const std::string& CameraMotionSelectionId() const noexcept { return m_camMotionSelId; }
        // v0.12 visual-lane selection (one blur / spotlight / overlay / sticker clip).
        void SetVisualSelection(std::string id);
        bool HasVisualSelection() const noexcept { return !m_visualSelId.empty(); }
        const std::string& VisualSelectionId() const noexcept { return m_visualSelId; }
        // v0.12 lanes: pinned = always one row per family; otherwise rows only
        // for families with clips (plus one row per layer track in use).
        void SetVisualLanesPinned(bool pinned);
        bool VisualLanesPinned() const noexcept { return m_visualLanesPinned; }
        int VisualPrivacyRows() const noexcept { return m_visualPrivacyRows; }
        int VisualRows() const noexcept { return m_visualRows; }
        double VisualLanesBlock() const noexcept;
        // v0.11 audio-clip selection (one clip; exclusive with the others).
        void SetAudioSelection(std::string id);
        const std::string& AudioSelectionId() const noexcept { return m_audioSelId; }
        bool HasAudioSelection() const noexcept { return !m_audioSelId.empty(); }
        // v0.13 subtitle-lane selection & detected silence overlay.
        void SetSubtitleSelection(std::string id);
        const std::string& SubtitleSelectionId() const noexcept { return m_subSelId; }
        void SetDetectedPauses(std::vector<DetectedPause> pauses) { m_detectedPauses = std::move(pauses); Rebuild(); }
        // v0.14 HTML motion lane selection (one overlay clip; exclusive with
        // the other lane selections).
        void SetHtmlSelection(std::string id);
        bool HasHtmlSelection() const noexcept { return !m_htmlSelId.empty(); }
        const std::string& HtmlSelectionId() const noexcept { return m_htmlSelId; }
        int HtmlRows() const noexcept { return m_htmlRows; }

        double Zoom() const noexcept { return m_zoom; }
        double ScrollSec() const noexcept { return m_scrollSec; }
        int64_t Playhead() const noexcept { return m_playhead100ns; }
        double DurationSec() const noexcept;
        const std::vector<std::string>& Selection() const noexcept { return m_selection; }
        const std::vector<TimelineEditorMergeBoundary>& MergeBoundaries() const noexcept { return m_merges; }
        int64_t Snap(int64_t time100ns) const;
        // v0.14: any pointer interaction in progress (the idle pre-render
        // scheduler must not compete with a drag on the UI thread).
        bool DragActive() const noexcept
        {
            return m_drag != DragMode::None || m_captured || m_dragHtmlLane || m_dragVisualLane || m_dragCameraLane;
        }
        double XToSec(double x) const noexcept { return m_scrollSec + x / m_zoom; }

        TimelineEditorTimelineCallbacks callbacks;

    private:
        enum class DragMode { None, Playhead, Pan, MotionMove, MotionTrimStart, MotionTrimEnd, MotionCreate };

        struct ClipHitRect
        {
            std::string clipId;
            int index = 0;
            double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
        };

        struct MotionHitRect
        {
            MotionClipKind kind = MotionClipKind::Zoom;
            bool isCamera = false;
            bool isSubtitle = false;
            std::string id;
            int64_t start100ns = 0;
            int64_t duration100ns = 0;
            double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
        };
        // v0.12 visual lane clip (blur / spotlight on the privacy rows, overlay /
        // sticker on the visual rows; row = layer track).
        struct VisualHitRect
        {
            VisualLaneFamily family = VisualLaneFamily::Privacy;
            int track = 0;
            std::string id;
            int64_t start100ns = 0;
            int64_t duration100ns = 0;
            double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
        };

        struct AudioHitRect
        {
            std::string id;
            bool voiceover = false;
            int64_t start100ns = 0;
            int64_t duration100ns = 0;
            double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
        };

        // v0.14 HTML motion overlay clip (row = overlay track 0..1).
        struct HtmlHitRect
        {
            int track = 0;
            std::string id;
            int64_t start100ns = 0;
            int64_t duration100ns = 0;
            double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
        };

        void Rebuild();
        void UpdatePlayheadVisual();
        void UpdateHoverVisual(int64_t time100ns);
        void UpdateInspectionVisual();
        void UpdateGhostVisual();
        void UpdateMotionGhostVisual();
        void UpdateMergeBadge(double pointerX);
        void UpdateScrollBar();
        void RaiseViewChanged();
        double SecToX(double sec) const noexcept { return (sec - m_scrollSec) * m_zoom; }
        double TimeToX(int64_t t) const noexcept { return SecToX(static_cast<double>(t) / static_cast<double>(te::kTeSec)); }
        int64_t SecTo100(double s) const noexcept { return static_cast<int64_t>(std::llround(s * static_cast<double>(te::kTeSec))); }
        int HitTestClip(double x, double y) const noexcept;
        int HitTestMotion(double x, double y) const noexcept;
        int HitTestVisual(double x, double y) const noexcept;
        int HitTestHtml(double x, double y) const noexcept;
        int HitTestAudio(double x, double y) const noexcept;
        bool MotionLaneAt(double y, MotionClipKind& kind, bool& isCamera, bool& isSubtitle, double& laneTop) const noexcept;
        bool VisualLaneAt(double y, VisualLaneFamily& family, int& track, double& laneTop) const noexcept;
        bool HtmlLaneAt(double y, int& track, double& laneTop) const noexcept;
        void UpdateVisualLaneRows() noexcept;
        bool IsSelected(const std::string& id) const;
        bool IsMotionSelected(MotionClipKind kind, const std::string& id) const noexcept;
        bool IsCameraMotionSelected(const std::string& id) const noexcept { return !m_camMotionSelId.empty() && m_camMotionSelId == id; }
        bool IsVisualSelected(const std::string& id) const noexcept { return !m_visualSelId.empty() && m_visualSelId == id; }
        bool IsHtmlSelected(const std::string& id) const noexcept { return !m_htmlSelId.empty() && m_htmlSelId == id; }
        bool IsAudioSelected(const std::string& id) const noexcept { return !m_audioSelId.empty() && m_audioSelId == id; }
        bool IsSubtitleSelected(const std::string& id) const noexcept { return !m_subSelId.empty() && m_subSelId == id; }
        bool IsPointInTrack(double y) const noexcept;
        double TrackBottom() const noexcept { return te::kTeTrackTop + m_trackHeight; }
        double MotionZoomLaneTop() const noexcept { return TrackBottom() + 1.0; }
        double Motion3dLaneTop() const noexcept { return MotionZoomLaneTop() + te::kTeMotionLaneHeight + te::kTeMotionLaneGap; }
        double MotionCameraLaneTop() const noexcept { return Motion3dLaneTop() + te::kTeMotionLaneHeight + te::kTeMotionLaneGap; }
        double MotionSubtitleLaneTop() const noexcept { return MotionCameraLaneTop() + te::kTeMotionLaneHeight + te::kTeMotionLaneGap; }
        double MotionLaneBottom() const noexcept { return MotionSubtitleLaneTop() + te::kTeMotionLaneHeight; }
        // v0.12: privacy rows then visual rows, each row = lane height + gap.
        double PrivacyLaneTop() const noexcept { return MotionLaneBottom() + (m_visualPrivacyRows > 0 ? te::kTeMotionLaneGap : 0.0); }
        double VisualLaneTop() const noexcept { return PrivacyLaneTop() + m_visualPrivacyRows * (te::kTeMotionLaneHeight + te::kTeMotionLaneGap); }
        double VisualLaneBottom() const noexcept { return VisualLaneTop() + m_visualRows * te::kTeMotionLaneHeight + (m_visualRows > 0 ? te::kTeMotionLaneGap : 0.0); }
        double VisualLaneRowTop(VisualLaneFamily family, int track) const noexcept
        {
            return family == VisualLaneFamily::Privacy ? PrivacyLaneTop() + track * (te::kTeMotionLaneHeight + te::kTeMotionLaneGap)
                                                       : VisualLaneTop() + track * (te::kTeMotionLaneHeight + te::kTeMotionLaneGap);
        }
        // v0.12 motion / visual block bottom (visual rows end with a gap).
        double MotionLanesBottom() const noexcept { return m_visualRows + m_visualPrivacyRows > 0 ? VisualLaneBottom() : MotionLaneBottom(); }
        // v0.14 HTML motion overlay rows close the block: one row per overlay
        // track in use, trailing gap like the visual rows.
        double HtmlLaneTop() const noexcept { return MotionLanesBottom() + (m_visualRows + m_visualPrivacyRows > 0 ? 0.0 : te::kTeMotionLaneGap); }
        double HtmlLaneRowTop(int track) const noexcept { return HtmlLaneTop() + track * (te::kTeMotionLaneHeight + te::kTeMotionLaneGap); }
        double HtmlLaneBottom() const noexcept { return HtmlLaneTop() + m_htmlRows * (te::kTeMotionLaneHeight + te::kTeMotionLaneGap); }
        double LanesBottom() const noexcept { return m_htmlRows > 0 ? HtmlLaneBottom() : MotionLanesBottom(); }
        // v0.11 audio rows (music / sfx, then voice-over) close the lane block under
        // the visual rows; they are always present (hints when empty).
        double AudioMusicTop() const noexcept { return LanesBottom() + 1.0; }
        double AudioVoiceTop() const noexcept { return AudioMusicTop() + te::kTeAudioLaneHeight + te::kTeAudioLaneGap; }
        double AudioLaneBottom() const noexcept { return AudioVoiceTop() + te::kTeAudioLaneHeight; }
        double FullHeight() const noexcept { return te::kTeTrackTop + m_trackHeight + te::kTeMotionLanesBlock + VisualLanesBlock() + te::kTeAudioLanesBlock; }
        void ClampScroll();
        void AddDecorative(const te::xaml::UIElement& el);
        te::xaml::UIElement BuildClipVisual(const EditTimeline& tl, const EditClip& clip, int index,
            const EditMediaSource* source, double x0, double x1, double y0, double h);
        te::xaml::UIElement BuildMotionClipVisual(MotionClipKind kind, bool isCamera, bool isSubtitle, const std::string& id, const std::wstring& label,
            bool automatic, bool selected, double x0, double x1, double y0, double h, int visualFamily = -1);
        te::xaml::UIElement BuildAudioClipVisual(const AudioClip& clip, const std::wstring& label, bool selected,
            double x0, double x1, double y0, double h, const te::wui::Color& accentColor);
        void BuildRuler(const EditTimeline& tl, double width);
        void BuildMotionLanes(const EditTimeline& tl, double width);
        void BuildVisualLanes(const EditTimeline& tl, double width);
        void BuildHtmlLanes(const EditTimeline& tl, double width);
        void BuildAudioLanes(const EditTimeline& tl, double width);
        void BeginMotionDrag(DragMode mode, int hitIndex, double x, bool visual = false, bool html = false);
        void UpdateMotionDrag(double x);
        void FinishMotionDrag(bool commit);
        bool IsMotionDrag() const noexcept
        {
            return m_drag == DragMode::MotionMove || m_drag == DragMode::MotionTrimStart
                || m_drag == DragMode::MotionTrimEnd || m_drag == DragMode::MotionCreate;
        }

        te::TeTheme m_theme;
        std::shared_ptr<const EditTimeline> m_timeline;
        const std::vector<std::shared_ptr<te::TeSourceVisual>>* m_visuals = nullptr;
        std::vector<int64_t> m_snapTimes;
        std::vector<TimelineEditorMergeBoundary> m_merges;
        const TimelineEditorDragPayload* m_dragPayload = nullptr;

        double m_zoom = te::kTeDefaultZoom;
        double m_scrollSec = 0.0;
        double m_width = 800.0;
        double m_trackHeight = 92.0;
        int64_t m_playhead100ns = 0;
        int64_t m_hover100ns = -1;
        int64_t m_ghost100ns = -1;
        int64_t m_ghostDur100ns = 0;
        std::vector<std::string> m_selection;
        bool m_snapEnabled = true;
        bool m_updatingScroll = false;
        bool m_rebuilding = false;

        std::vector<ClipHitRect> m_hitRects;
        std::vector<MotionHitRect> m_motionHitRects;
        std::vector<VisualHitRect> m_visualHitRects;
        std::vector<AudioHitRect> m_audioHitRects;
        std::vector<HtmlHitRect> m_htmlHitRects;
        int m_mergeHoverIndex = -1;

        MotionClipKind m_motionSelKind = MotionClipKind::Zoom;
        std::string m_motionSelId;
        std::string m_camMotionSelId;
        std::string m_visualSelId;
        bool m_visualLanesPinned = false;
        int m_visualPrivacyRows = 0;   // computed from the timeline in Rebuild()
        int m_visualRows = 0;
        double m_lastVisualBlock = 0.0; // VisualLanesBlock() after the previous Rebuild()
        std::string m_audioSelId;
        std::string m_subSelId;
        std::vector<DetectedPause> m_detectedPauses;
        // v0.14 HTML motion lanes.
        std::string m_htmlSelId;
        int m_htmlRows = 0;            // overlay rows in use (pinned: at least one)
        bool m_dragHtmlLane = false;
        int m_dragHtmlTrack = 0;
        // Live motion drag (snapshot taken at pointer press).
        MotionClipKind m_dragMotionKind = MotionClipKind::Zoom;
        bool m_dragCameraLane = false;
        bool m_dragSubtitleLane = false;
        bool m_dragVisualLane = false;
        VisualLaneFamily m_dragVisualFamily = VisualLaneFamily::Privacy;
        int m_dragVisualTrack = 0;
        std::string m_dragMotionId;
        int64_t m_dragOrigStart = 0;
        int64_t m_dragOrigDur = 0;
        int64_t m_dragLastStart = 0;
        int64_t m_dragLastDur = 0;
        int64_t m_motionGhostA = -1;    // create-drag range [A, B]
        int64_t m_motionGhostB = -1;
        double m_dragStartX = 0.0;
        bool m_dragMoved = false;

        DragMode m_drag = DragMode::None;
        double m_lastPointerX = 0.0;
        bool m_captured = false;
        std::chrono::steady_clock::time_point m_lastRulerTap{};
        double m_lastRulerTapX = -1.0;
        bool m_lastTapValid = false;
        std::shared_ptr<std::atomic<bool>> m_alive{ std::make_shared<std::atomic<bool>>(true) };

        te::ctl::Grid m_root{ nullptr };
        te::ctl::Canvas m_canvas{ nullptr };
        te::shp::Rectangle m_hitBackdrop{ nullptr };
        te::shp::Rectangle m_playhead{ nullptr };
        te::shp::Polygon m_playheadHead{ nullptr };
        te::shp::Rectangle m_hoverLine{ nullptr };
        te::shp::Rectangle m_inspectBand{ nullptr };
        te::shp::Rectangle m_inspectStartLine{ nullptr };
        te::shp::Rectangle m_inspectEndLine{ nullptr };
        int64_t m_inspectStart100ns = -1;
        int64_t m_inspectEnd100ns = -1;
        te::ctl::Border m_hoverTag{ nullptr };
        te::ctl::TextBlock m_hoverTagText{ nullptr };
        te::shp::Line m_ghostLine{ nullptr };
        te::shp::Rectangle m_ghostRect{ nullptr };
        te::shp::Rectangle m_motionGhostRect{ nullptr };
        te::ctl::Border m_mergeBadge{ nullptr };
        te::ctl::TextBlock m_mergeBadgeText{ nullptr };
        te::prim::ScrollBar m_scroll{ nullptr };
    };

    inline double TimelineEditorTimelineControl::DurationSec() const noexcept
    {
        return m_timeline ? static_cast<double>(m_timeline->Duration100ns()) / static_cast<double>(te::kTeSec) : 0.0;
    }

    inline void TimelineEditorTimelineControl::Build(const te::TeTheme& theme)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        namespace m = te::med;
        namespace inp = te::inp;
        namespace wf = te::wf;
        namespace wadt = te::wadt;
        m_theme = theme;

        m_root = c::Grid{};
        m_root.Background(m_theme.canvas);
        m_root.RowDefinitions().Append(te::TeRowAuto());   // ruler + track canvas
        m_root.RowDefinitions().Append(te::TeRow(14.0));   // horizontal scrollbar

        m_canvas = c::Canvas{};
        m_canvas.Height(FullHeight());
        m_hitBackdrop = s::Rectangle{};
        m_hitBackdrop.Fill(m_theme.canvas);
        m_hitBackdrop.IsHitTestVisible(true);
        m_canvas.Children().Append(m_hitBackdrop);
        te::ctl::Grid::SetRow(m_canvas, 0);
        m_root.Children().Append(m_canvas);

        // Persistent overlay elements (re-appended after every rebuild).
        m_hoverLine = s::Rectangle{};
        m_hoverLine.Width(1);
        m_hoverLine.Fill(te::TeBrush(te::TeWithAlpha(m_theme.playheadHover, 150)));
        m_hoverLine.IsHitTestVisible(false);
        // v0.15 inspection pointer (blue, independent of the orange playhead).
        m_inspectBand = s::Rectangle{};
        m_inspectBand.Fill(te::TeBrush(te::TeArgb(38, 96, 165, 250)));
        m_inspectBand.IsHitTestVisible(false);
        m_inspectBand.Visibility(x::Visibility::Collapsed);
        m_inspectStartLine = s::Rectangle{};
        m_inspectStartLine.Width(2);
        m_inspectStartLine.Fill(te::TeBrush(te::TeArgb(230, 96, 165, 250)));
        m_inspectStartLine.IsHitTestVisible(false);
        m_inspectStartLine.Visibility(x::Visibility::Collapsed);
        m_inspectEndLine = s::Rectangle{};
        m_inspectEndLine.Width(2);
        m_inspectEndLine.Fill(te::TeBrush(te::TeArgb(230, 96, 165, 250)));
        m_inspectEndLine.IsHitTestVisible(false);
        m_inspectEndLine.Visibility(x::Visibility::Collapsed);
        m_hoverTag = c::Border{};
        m_hoverTag.Background(m_theme.card);
        m_hoverTag.BorderBrush(m_theme.border);
        m_hoverTag.BorderThickness(te::xaml::Thickness{ 1, 1, 1, 1 });
        m_hoverTag.CornerRadius(te::xaml::CornerRadius{ 4, 4, 4, 4 });
        m_hoverTag.Padding(te::xaml::Thickness{ 6, 1, 6, 1 });
        m_hoverTagText = te::TeText(m_theme, L"", 10.5, false, true);
        m_hoverTagText.Foreground(m_theme.textPrimary);
        m_hoverTag.Child(m_hoverTagText);
        m_hoverTag.IsHitTestVisible(false);
        m_hoverTag.Visibility(x::Visibility::Collapsed);

        m_ghostRect = s::Rectangle{};
        m_ghostRect.Fill(te::TeBrush(te::TeWithAlpha(m_theme.clipMediaBorder, 48)));
        m_ghostRect.RadiusX(6);
        m_ghostRect.RadiusY(6);
        m_ghostRect.IsHitTestVisible(false);
        m_ghostRect.Visibility(x::Visibility::Collapsed);
        m_ghostLine = s::Line{};
        m_ghostLine.Stroke(m_theme.cyan);
        m_ghostLine.StrokeThickness(1.5);
        m_ghostLine.StrokeDashArray().Append(4.0);
        m_ghostLine.StrokeDashArray().Append(3.0);
        m_ghostLine.IsHitTestVisible(false);
        m_ghostLine.Visibility(x::Visibility::Collapsed);

        // v0.9: new motion clip being dragged out on an empty lane.
        m_motionGhostRect = s::Rectangle{};
        m_motionGhostRect.Fill(te::TeBrush(te::TeWithAlpha(m_theme.cyanColor, 70)));
        m_motionGhostRect.Stroke(m_theme.cyan);
        m_motionGhostRect.StrokeThickness(1);
        m_motionGhostRect.RadiusX(4);
        m_motionGhostRect.RadiusY(4);
        m_motionGhostRect.IsHitTestVisible(false);
        m_motionGhostRect.Visibility(x::Visibility::Collapsed);

        m_playhead = s::Rectangle{};
        m_playhead.Width(2);
        m_playhead.Fill(te::TeBrush(m_theme.playhead));
        m_playhead.IsHitTestVisible(false);
        m_playheadHead = s::Polygon{};
        {
            m::PointCollection pts{};
            pts.Append(wf::Point{ -6.0f, 0.0f });
            pts.Append(wf::Point{ 6.0f, 0.0f });
            pts.Append(wf::Point{ 0.0f, 8.0f });
            m_playheadHead.Points(pts);
        }
        m_playheadHead.Fill(te::TeBrush(m_theme.playhead));
        m_playheadHead.IsHitTestVisible(false);

        m_mergeBadge = c::Border{};
        m_mergeBadge.Width(26);
        m_mergeBadge.Height(18);
        m_mergeBadge.CornerRadius(te::xaml::CornerRadius{ 9, 9, 9, 9 });
        m_mergeBadge.Background(m_theme.emerald);
        m_mergeBadgeText = te::TeText(m_theme, L"\u21C4", 11, false, false);
        m_mergeBadgeText.Foreground(te::TeBrush(te::TeArgb(255, 255, 255, 255)));
        m_mergeBadge.Child(m_mergeBadgeText);
        m_mergeBadge.Visibility(x::Visibility::Collapsed);
        m_mergeBadge.IsHitTestVisible(true);
        c::ToolTipService::SetToolTip(m_mergeBadge, winrt::box_value(std::wstring(TrSource(L"\u5408\u5E76\u6B64\u5904\u76F8\u90BB\u7684\u540C\u6E90\u7247\u6BB5"))));
        te::ctl::Canvas::SetZIndex(m_mergeBadge, 50);

        m_scroll = c::Primitives::ScrollBar{};
        m_scroll.Orientation(te::ctl::Orientation::Horizontal);
        m_scroll.Minimum(0);
        m_scroll.Maximum(1000);
        m_scroll.ViewportSize(800);
        m_scroll.LargeChange(600);
        m_scroll.SmallChange(40);
        te::ctl::Grid::SetRow(m_scroll, 1);
        m_root.Children().Append(m_scroll);

        auto alive = m_alive;
        m_canvas.SizeChanged([this, alive](wf::IInspectable const&, x::SizeChangedEventArgs const& e)
        {
            if (!alive->load()) return;
            m_width = std::max(1.0, static_cast<double>(e.NewSize().Width));
            m_hitBackdrop.Width(m_width);
            m_hitBackdrop.Height(FullHeight());
            ClampScroll();
            Rebuild();
        });

        m_canvas.PointerPressed([this, alive](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (!alive->load()) return;
            auto pt = e.GetCurrentPoint(m_canvas);
            const double x = pt.Position().X;
            const double y = pt.Position().Y;
            auto props = pt.Properties();
            if (props.IsMiddleButtonPressed())
            {
                m_drag = DragMode::Pan;
                m_lastPointerX = x;
                m_captured = m_canvas.CapturePointer(e.Pointer());
                e.Handled(true);
                return;
            }
            if (!props.IsLeftButtonPressed())
            {
                return;
            }
            const double dur = std::max(0.0, DurationSec());
            if (y < te::kTeRulerHeight)
            {
                // Ruler: move playhead (snapped) + start drag; double-tap toggles a marker.
                const int64_t t = Snap(SecTo100(te::TeClamp(XToSec(x), 0.0, dur)));
                const auto now = std::chrono::steady_clock::now();
                bool doubleTap = false;
                if (m_lastTapValid)
                {
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastRulerTap).count();
                    doubleTap = ms < 450 && std::abs(x - m_lastRulerTapX) < 6.0;
                }
                m_lastRulerTap = now;
                m_lastRulerTapX = x;
                m_lastTapValid = !doubleTap;
                if (doubleTap)
                {
                    if (callbacks.onMarkerToggle) callbacks.onMarkerToggle(t);
                    e.Handled(true);
                    return;
                }
                m_drag = DragMode::Playhead;
                m_hover100ns = -1;
                UpdateHoverVisual(-1);
                if (callbacks.onHoverTime) callbacks.onHoverTime(-1);
                m_playhead100ns = t;
                UpdatePlayheadVisual();
                if (callbacks.onPlayheadChanged) callbacks.onPlayheadChanged(m_playhead100ns);
                m_captured = m_canvas.CapturePointer(e.Pointer());
                e.Handled(true);
                return;
            }
            if (IsPointInTrack(y))
            {
                const int hit = HitTestClip(x, y);
                const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const int64_t t = SecTo100(XToSec(x));
                if (hit >= 0)
                {
                    if (alt)
                    {
                        if (callbacks.onSplitAt) callbacks.onSplitAt(t, m_hitRects[static_cast<size_t>(hit)].clipId);
                        e.Handled(true);
                        return;
                    }
                    std::vector<std::string> next = m_selection;
                    const std::string id = m_hitRects[static_cast<size_t>(hit)].clipId;
                    if (ctrl)
                    {
                        if (IsSelected(id))
                        {
                            next.erase(std::remove(next.begin(), next.end(), id), next.end());
                        }
                        else
                        {
                            next.push_back(id);
                        }
                    }
                    else
                    {
                        next.clear();
                        next.push_back(id);
                    }
                    SetSelection(std::move(next));
                    e.Handled(true);
                    return;
                }
                // Empty track area: deselect + move the playhead here.
                if (!m_selection.empty())
                {
                    SetSelection({});
                }
                m_drag = DragMode::Playhead;
                m_hover100ns = -1;
                UpdateHoverVisual(-1);
                if (callbacks.onHoverTime) callbacks.onHoverTime(-1);
                m_playhead100ns = Snap(SecTo100(te::TeClamp(XToSec(x), 0.0, dur)));
                UpdatePlayheadVisual();
                if (callbacks.onPlayheadChanged) callbacks.onPlayheadChanged(m_playhead100ns);
                m_captured = m_canvas.CapturePointer(e.Pointer());
                e.Handled(true);
                return;
            }
            MotionClipKind laneKind = MotionClipKind::Zoom;
            bool isCameraLane = false;
            bool isSubtitleLane = false;
            double laneTop = 0.0;
            if (MotionLaneAt(y, laneKind, isCameraLane, isSubtitleLane, laneTop))
            {
                const int hit = HitTestMotion(x, y);
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (hit >= 0)
                {
                    // Copy first: the Set*Selection calls below rebuild the hit rects.
                    const MotionHitRect hr = m_motionHitRects[static_cast<size_t>(hit)];
                    if (hr.isSubtitle)
                    {
                        SetSubtitleSelection(hr.id);
                        if (callbacks.onSubtitleClicked) callbacks.onSubtitleClicked(hr.id, ctrl);
                    }
                    else if (hr.isCamera)
                    {
                        SetCameraMotionSelection(hr.id);
                        if (callbacks.onCameraMotionClicked) callbacks.onCameraMotionClicked(hr.id, ctrl);
                    }
                    else
                    {
                        SetMotionSelection(hr.kind, hr.id);
                        if (callbacks.onMotionClipClicked) callbacks.onMotionClipClicked(hr.kind, hr.id, ctrl);
                    }
                    // Edge handles trim, the body moves. A narrow clip keeps
                    // its body draggable instead of turning into one handle.
                    const double w = hr.x1 - hr.x0;
                    const DragMode mode = (x <= hr.x0 + te::kTeMotionTrimPx && w > te::kTeMotionTrimPx * 2.0)
                        ? DragMode::MotionTrimStart
                        : (x >= hr.x1 - te::kTeMotionTrimPx && w > te::kTeMotionTrimPx * 2.0)
                            ? DragMode::MotionTrimEnd
                            : DragMode::MotionMove;
                    BeginMotionDrag(mode, hit, x);
                }
                else
                {
                    // Empty lane: a click creates a default-length clip, a
                    // drag out defines its timing.
                    m_dragMotionKind = laneKind;
                    m_dragCameraLane = isCameraLane;
                    m_dragSubtitleLane = isSubtitleLane;
                    m_dragMotionId.clear();
                    m_dragOrigStart = Snap(SecTo100(te::TeClamp(XToSec(x), 0.0, dur)));
                    m_motionGhostA = m_dragOrigStart;
                    m_motionGhostB = m_dragOrigStart;
                    m_dragStartX = x;
                    m_dragMoved = false;
                    m_drag = DragMode::MotionCreate;
                    UpdateMotionGhostVisual();
                }
                m_hover100ns = -1;
                UpdateHoverVisual(-1);
                m_captured = m_canvas.CapturePointer(e.Pointer());
                e.Handled(true);
                return;
            }
            // v0.11 audio rows: click selects, Alt+click splits at the pointer.
            if (y >= AudioMusicTop() && y <= AudioLaneBottom())
            {
                const int hit = HitTestAudio(x, y);
                const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (hit >= 0)
                {
                    // Copy first: the window's click handler rebuilds the lanes
                    // (SetSelection / Set*Selection) while still using the id.
                    const AudioHitRect hr = m_audioHitRects[static_cast<size_t>(hit)];
                    if (alt)
                    {
                        if (callbacks.onAudioSplitAt) callbacks.onAudioSplitAt(SecTo100(XToSec(x)), hr.id);
                    }
                    else if (callbacks.onAudioClipClicked)
                    {
                        callbacks.onAudioClipClicked(hr.id, ctrl);
                    }
                }
                else if (callbacks.onAudioClipClicked)
                {
                    callbacks.onAudioClipClicked(std::string(), false);   // empty lane: deselect
                }
                m_hover100ns = -1;
                UpdateHoverVisual(-1);
                e.Handled(true);
            }
            // v0.12 visual lanes (privacy / visual): select + move + trim, or
            // click / drag on an empty row to create a clip of that family.
            VisualLaneFamily vFamily = VisualLaneFamily::Privacy;
            int vTrack = 0;
            double vLaneTop = 0.0;
            if (!m_captured && VisualLaneAt(y, vFamily, vTrack, vLaneTop))
            {
                const int hit = HitTestVisual(x, y);
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (hit >= 0)
                {
                    // Copy first: SetVisualSelection rebuilds the hit rects.
                    const VisualHitRect hr = m_visualHitRects[static_cast<size_t>(hit)];
                    SetVisualSelection(hr.id);
                    if (callbacks.onVisualClipClicked) callbacks.onVisualClipClicked(hr.family, hr.id, ctrl);
                    const double w = hr.x1 - hr.x0;
                    const DragMode mode = (x <= hr.x0 + te::kTeMotionTrimPx && w > te::kTeMotionTrimPx * 2.0)
                        ? DragMode::MotionTrimStart
                        : (x >= hr.x1 - te::kTeMotionTrimPx && w > te::kTeMotionTrimPx * 2.0)
                            ? DragMode::MotionTrimEnd
                            : DragMode::MotionMove;
                    BeginMotionDrag(mode, hit, x, true);
                }
                else
                {
                    m_dragVisualLane = true;
                    m_dragVisualFamily = vFamily;
                    m_dragVisualTrack = vTrack;
                    m_dragCameraLane = false;
                    m_dragMotionId.clear();
                    m_dragOrigStart = Snap(SecTo100(te::TeClamp(XToSec(x), 0.0, dur)));
                    m_motionGhostA = m_dragOrigStart;
                    m_motionGhostB = m_dragOrigStart;
                    m_dragStartX = x;
                    m_dragMoved = false;
                    m_drag = DragMode::MotionCreate;
                    UpdateMotionGhostVisual();
                }
                m_hover100ns = -1;
                UpdateHoverVisual(-1);
                m_captured = m_canvas.CapturePointer(e.Pointer());
                e.Handled(true);
            }
            // v0.14 HTML motion lanes: select + move + trim an overlay clip, or
            // click / drag on an empty row to create one on that track.
            int htmlTrack = 0;
            double htmlLaneTop = 0.0;
            if (!m_captured && HtmlLaneAt(y, htmlTrack, htmlLaneTop))
            {
                const int hit = HitTestHtml(x, y);
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (hit >= 0)
                {
                    // Copy first: SetHtmlSelection rebuilds the hit rects.
                    const HtmlHitRect hr = m_htmlHitRects[static_cast<size_t>(hit)];
                    SetHtmlSelection(hr.id);
                    if (callbacks.onHtmlClipClicked) callbacks.onHtmlClipClicked(hr.id, ctrl);
                    const double w = hr.x1 - hr.x0;
                    const DragMode mode = (x <= hr.x0 + te::kTeMotionTrimPx && w > te::kTeMotionTrimPx * 2.0)
                        ? DragMode::MotionTrimStart
                        : (x >= hr.x1 - te::kTeMotionTrimPx && w > te::kTeMotionTrimPx * 2.0)
                            ? DragMode::MotionTrimEnd
                            : DragMode::MotionMove;
                    BeginMotionDrag(mode, hit, x, false, true);
                }
                else
                {
                    m_dragHtmlLane = true;
                    m_dragHtmlTrack = htmlTrack;
                    m_dragVisualLane = false;
                    m_dragCameraLane = false;
                    m_dragMotionId.clear();
                    m_dragOrigStart = Snap(SecTo100(te::TeClamp(XToSec(x), 0.0, dur)));
                    m_motionGhostA = m_dragOrigStart;
                    m_motionGhostB = m_dragOrigStart;
                    m_dragStartX = x;
                    m_dragMoved = false;
                    m_drag = DragMode::MotionCreate;
                    UpdateMotionGhostVisual();
                }
                m_hover100ns = -1;
                UpdateHoverVisual(-1);
                m_captured = m_canvas.CapturePointer(e.Pointer());
                e.Handled(true);
            }
        });

        m_canvas.PointerMoved([this, alive](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (!alive->load()) return;
            auto pt = e.GetCurrentPoint(m_canvas);
            const double x = pt.Position().X;
            if (m_drag == DragMode::Pan)
            {
                SetScrollSec(m_scrollSec - (x - m_lastPointerX) / m_zoom);
                m_lastPointerX = x;
                e.Handled(true);
                return;
            }
            if (m_drag == DragMode::Playhead)
            {
                const int64_t t = Snap(SecTo100(te::TeClamp(XToSec(x), 0.0, std::max(0.0, DurationSec()))));
                if (t != m_playhead100ns)
                {
                    m_playhead100ns = t;
                    UpdatePlayheadVisual();
                    if (callbacks.onPlayheadChanged) callbacks.onPlayheadChanged(m_playhead100ns);
                }
                e.Handled(true);
                return;
            }
            if (IsMotionDrag())
            {
                UpdateMotionDrag(x);
                e.Handled(true);
                return;
            }
            // Hover scrubbing: preview the hovered frame without moving the playhead.
            const bool inArea = pt.Position().Y < te::kTeRulerHeight || IsPointInTrack(pt.Position().Y)
                || pt.Position().Y <= AudioLaneBottom();
            const int64_t hover = inArea ? SecTo100(te::TeClamp(XToSec(x), 0.0, std::max(0.0, DurationSec()))) : -1;
            if (hover != m_hover100ns)
            {
                m_hover100ns = hover;
                UpdateHoverVisual(hover);
                if (callbacks.onHoverTime) callbacks.onHoverTime(hover);
            }
            UpdateMergeBadge(hover >= 0 ? x : -1.0);
        });

        auto endDrag = [this, alive](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (!alive->load()) return;
            if (IsMotionDrag()) FinishMotionDrag(true);
            if (m_captured)
            {
                m_canvas.ReleasePointerCapture(e.Pointer());
                m_captured = false;
            }
            if (m_drag != DragMode::None)
            {
                m_drag = DragMode::None;
                e.Handled(true);
            }
        };
        m_canvas.PointerReleased(endDrag);
        m_canvas.PointerCanceled(endDrag);
        m_canvas.PointerCaptureLost([this, alive](wf::IInspectable const&, wf::IInspectable const&)
        {
            if (!alive->load()) return;
            if (IsMotionDrag()) FinishMotionDrag(true);
            m_captured = false;
            m_drag = DragMode::None;
        });
        m_canvas.PointerExited([this, alive](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (!alive->load()) return;
            if (m_drag == DragMode::None && !m_captured)
            {
                m_hover100ns = -1;
                UpdateHoverVisual(-1);
                if (callbacks.onHoverTime) callbacks.onHoverTime(-1);
                UpdateMergeBadge(-1.0);
            }
        });

        m_canvas.PointerWheelChanged([this, alive](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (!alive->load()) return;
            auto pt = e.GetCurrentPoint(m_canvas);
            auto props = pt.Properties();
            const int delta = props.MouseWheelDelta();
            if (delta == 0) return;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (shift || ctrl || props.IsHorizontalMouseWheel())
            {
                SetScrollSec(m_scrollSec - static_cast<double>(delta) * 1.2 / m_zoom);
            }
            else
            {
                const double factor = std::pow(1.18, static_cast<double>(delta) / 120.0);
                const double anchorSec = XToSec(pt.Position().X);
                SetZoom(te::TeClamp(m_zoom * factor, te::kTeMinZoom, te::kTeMaxZoom), anchorSec, pt.Position().X);
            }
            e.Handled(true);
        });

        // Media-bin drag target.
        m_canvas.AllowDrop(true);
        m_canvas.DragOver([this, alive](wf::IInspectable const&, x::DragEventArgs const& e)
        {
            if (!alive->load()) return;
            if (!m_dragPayload || !m_timeline)
            {
                e.AcceptedOperation(wadt::DataPackageOperation::None);
                return;
            }
            e.AcceptedOperation(wadt::DataPackageOperation::Copy);
            e.DragUIOverride().IsCaptionVisible(false);
            try
            {
                auto pos = e.GetPosition(m_canvas);
                const int64_t t = Snap(SecTo100(te::TeClamp(XToSec(pos.X), 0.0, DurationSec())));
                SetInsertGhost(t, std::max<int64_t>(0, m_dragPayload->sourceOut100ns - m_dragPayload->sourceIn100ns));
            }
            catch (...) {}
            e.Handled(true);
        });
        m_canvas.DragLeave([this, alive](wf::IInspectable const&, x::DragEventArgs const& e)
        {
            if (!alive->load()) return;
            SetInsertGhost(-1, 0);
            e.Handled(true);
        });
        m_canvas.Drop([this, alive](wf::IInspectable const&, x::DragEventArgs const& e)
        {
            if (!alive->load()) return;
            if (!m_dragPayload || !m_timeline)
            {
                e.AcceptedOperation(wadt::DataPackageOperation::None);
                return;
            }
            try
            {
                auto pos = e.GetPosition(m_canvas);
                const int64_t t = Snap(SecTo100(te::TeClamp(XToSec(pos.X), 0.0, DurationSec())));
                TimelineEditorDragPayload payload = *m_dragPayload;
                SetInsertGhost(-1, 0);
                e.AcceptedOperation(wadt::DataPackageOperation::Copy);
                if (callbacks.onSourceDropped) callbacks.onSourceDropped(t, payload);
            }
            catch (...) {}
            e.Handled(true);
        });

        m_scroll.Scroll([this, alive](wf::IInspectable const&, c::Primitives::ScrollEventArgs const&)
        {
            if (!alive->load()) return;
            if (m_updatingScroll) return;
            const double span = m_width / m_zoom;
            const double minScroll = -std::min(0.5, span * 0.1);
            SetScrollSec(minScroll + m_scroll.Value() / m_zoom);
        });

        m_mergeBadge.PointerPressed([this, alive](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (!alive->load()) return;
            if (m_mergeHoverIndex >= 0 && m_mergeHoverIndex < static_cast<int>(m_merges.size()))
            {
                const auto& mb = m_merges[static_cast<size_t>(m_mergeHoverIndex)];
                if (callbacks.onMerge) callbacks.onMerge(mb.firstId, mb.secondId);
            }
            e.Handled(true);
        });
    }

    inline void TimelineEditorTimelineControl::SetTheme(const te::TeTheme& theme)
    {
        m_theme = theme;
        m_root.Background(m_theme.canvas);
        m_hitBackdrop.Fill(m_theme.canvas);
        m_playhead.Fill(te::TeBrush(m_theme.playhead));
        m_playheadHead.Fill(te::TeBrush(m_theme.playhead));
        m_hoverLine.Fill(te::TeBrush(te::TeWithAlpha(m_theme.playheadHover, 150)));
        m_hoverTag.Background(m_theme.card);
        m_hoverTag.BorderBrush(m_theme.border);
        m_ghostLine.Stroke(m_theme.cyan);
        m_ghostRect.Fill(te::TeBrush(te::TeWithAlpha(m_theme.clipMediaBorder, 48)));
        m_mergeBadge.Background(m_theme.emerald);
        Rebuild();
    }

    inline void TimelineEditorTimelineControl::SetTimeline(std::shared_ptr<const EditTimeline> timeline)
    {
        m_timeline = std::move(timeline);
        if (m_playhead100ns < 0) m_playhead100ns = 0;
        if (m_timeline)
        {
            const int64_t dur = m_timeline->Duration100ns();
            if (m_playhead100ns > dur) m_playhead100ns = dur;
        }
        // Drop selections that no longer resolve.
        std::vector<std::string> kept;
        for (const auto& id : m_selection)
        {
            if (m_timeline && m_timeline->FindClip(id)) kept.push_back(id);
        }
        m_selection = std::move(kept);
        if (!m_motionSelId.empty())
        {
            const bool stillThere = m_timeline && (m_motionSelKind == MotionClipKind::Zoom
                ? m_timeline->motion.FindZoom(m_motionSelId) != nullptr
                : m_timeline->motion.FindClip3d(m_motionSelId) != nullptr);
            if (!stillThere) m_motionSelId.clear();
        }
        ClampScroll();
        Rebuild();
    }

    inline void TimelineEditorTimelineControl::SetMotionSelection(MotionClipKind kind, std::string id)
    {
        if (m_motionSelId == id && (id.empty() || (m_motionSelKind == kind && m_camMotionSelId.empty() && m_subSelId.empty() && m_htmlSelId.empty()))) return;
        m_motionSelKind = kind;
        m_motionSelId = std::move(id);
        if (!m_motionSelId.empty())
        {
            m_camMotionSelId.clear();
            m_visualSelId.clear();
            m_audioSelId.clear();
            m_subSelId.clear();
            m_htmlSelId.clear();
        }
        Rebuild();
    }

    inline void TimelineEditorTimelineControl::SetSnapTimes(std::vector<int64_t> times)
    {
        m_snapTimes = std::move(times);
        std::sort(m_snapTimes.begin(), m_snapTimes.end());
    }

    inline void TimelineEditorTimelineControl::SetMergeBoundaries(std::vector<TimelineEditorMergeBoundary> boundaries)
    {
        m_merges = std::move(boundaries);
        m_mergeHoverIndex = -1;
        if (m_mergeBadge) m_mergeBadge.Visibility(te::xaml::Visibility::Collapsed);
    }

    inline void TimelineEditorTimelineControl::ClampScroll()
    {
        const double span = m_width / m_zoom;
        const double dur = DurationSec();
        const double minScroll = -std::min(0.5, span * 0.1);
        const double maxScroll = std::max(minScroll, dur - span * 0.5);
        m_scrollSec = te::TeClamp(m_scrollSec, minScroll, maxScroll);
    }

    inline void TimelineEditorTimelineControl::SetZoom(double pxPerSec, double anchorSec, double anchorX)
    {
        const double oldZoom = m_zoom;
        m_zoom = te::TeClamp(pxPerSec, te::kTeMinZoom, te::kTeMaxZoom);
        if (std::abs(m_zoom - oldZoom) < 1e-9) return;
        if (anchorSec >= 0.0)
        {
            // Keep the time under the anchor on screen.
            m_scrollSec = anchorSec - anchorX / m_zoom;
        }
        else
        {
            // Keep the playhead at the same pixel.
            const double p = m_playhead100ns / static_cast<double>(te::kTeSec);
            const double px = (p - m_scrollSec) * oldZoom;
            m_scrollSec = p - px / m_zoom;
        }
        ClampScroll();
        Rebuild();
        RaiseViewChanged();
    }

    inline void TimelineEditorTimelineControl::SetScrollSec(double sec)
    {
        const double next = std::isfinite(sec) ? sec : 0.0;
        if (std::abs(next - m_scrollSec) < 1e-9) return;
        m_scrollSec = next;
        ClampScroll();
        Rebuild();
        RaiseViewChanged();
    }

    inline void TimelineEditorTimelineControl::SetPlayhead(int64_t time100ns)
    {
        if (m_timeline)
        {
            time100ns = std::clamp<int64_t>(time100ns, 0, m_timeline->Duration100ns());
        }
        if (time100ns == m_playhead100ns) return;
        m_playhead100ns = time100ns;
        UpdatePlayheadVisual();
    }

    inline void TimelineEditorTimelineControl::SetSelection(std::vector<std::string> clipIds)
    {
        std::sort(clipIds.begin(), clipIds.end());
        clipIds.erase(std::unique(clipIds.begin(), clipIds.end()), clipIds.end());
        if (clipIds == m_selection) return;
        m_selection = std::move(clipIds);
        Rebuild();
        if (callbacks.onSelectionChanged) callbacks.onSelectionChanged(m_selection);
    }

    inline void TimelineEditorTimelineControl::SetTrackHeight(double px)
    {
        px = te::TeClamp(px, 60.0, 400.0);
        if (std::abs(px - m_trackHeight) < 0.5) return;
        m_trackHeight = px;
        m_canvas.Height(FullHeight());
        m_hitBackdrop.Height(FullHeight());
        Rebuild();
    }

    inline void TimelineEditorTimelineControl::SetInsertGhost(int64_t time100ns, int64_t duration100ns)
    {
        if (time100ns < 0)
        {
            if (m_ghost100ns < 0) return;
            m_ghost100ns = -1;
            UpdateGhostVisual();
            return;
        }
        m_ghost100ns = time100ns;
        m_ghostDur100ns = std::max<int64_t>(0, duration100ns);
        UpdateGhostVisual();
    }

    inline void TimelineEditorTimelineControl::Fit()
    {
        const double dur = std::max(0.5, DurationSec() * 1.08);
        SetZoom(te::TeClamp(m_width / dur, te::kTeMinZoom, te::kTeMaxZoom));
        SetScrollSec(0.0);
    }

    inline void TimelineEditorTimelineControl::ZoomBy(double factor)
    {
        const double centerSec = m_scrollSec + (m_width * 0.5) / m_zoom;
        SetZoom(m_zoom * factor, centerSec, m_width * 0.5);
    }

    inline void TimelineEditorTimelineControl::ScrollToPlayhead()
    {
        const double p = m_playhead100ns / static_cast<double>(te::kTeSec);
        const double x = (p - m_scrollSec) * m_zoom;
        if (x < 0 || x > m_width - 24)
        {
            m_scrollSec = p - (x < 0 ? 0 : (m_width - 24) / m_zoom);
            ClampScroll();
            Rebuild();
        }
    }

    inline void TimelineEditorTimelineControl::Refresh()
    {
        ClampScroll();
        Rebuild();
    }

    inline int64_t TimelineEditorTimelineControl::Snap(int64_t time100ns) const
    {
        if (!m_snapEnabled || m_snapTimes.empty()) return time100ns;
        const double threshold = (te::kTeSnapPx / m_zoom) * static_cast<double>(te::kTeSec);
        int64_t best = time100ns;
        double bestDist = threshold;
        for (int64_t t : m_snapTimes)
        {
            const double d = std::abs(static_cast<double>(t - time100ns));
            if (d < bestDist)
            {
                bestDist = d;
                best = t;
            }
        }
        return best;
    }

    inline bool TimelineEditorTimelineControl::IsSelected(const std::string& id) const
    {
        return std::binary_search(m_selection.begin(), m_selection.end(), id);
    }

    inline bool TimelineEditorTimelineControl::IsPointInTrack(double y) const noexcept
    {
        return y >= te::kTeTrackTop && y <= te::kTeTrackTop + m_trackHeight;
    }

    inline int TimelineEditorTimelineControl::HitTestClip(double x, double y) const noexcept
    {
        if (!IsPointInTrack(y)) return -1;
        for (size_t i = 0; i < m_hitRects.size(); ++i)
        {
            const auto& r = m_hitRects[i];
            if (x >= r.x0 && x <= r.x1 && y >= r.y0 && y <= r.y1) return static_cast<int>(i);
        }
        return -1;
    }

    inline bool TimelineEditorTimelineControl::IsMotionSelected(MotionClipKind kind, const std::string& id) const noexcept
    {
        return !m_motionSelId.empty() && m_motionSelKind == kind && m_motionSelId == id;
    }

    inline void TimelineEditorTimelineControl::SetCameraMotionSelection(std::string id)
    {
        if (m_camMotionSelId == id && (id.empty() || m_motionSelId.empty())) return;
        m_camMotionSelId = std::move(id);
        if (!m_camMotionSelId.empty()) { m_motionSelId.clear(); m_subSelId.clear(); m_htmlSelId.clear(); }
        Rebuild();
    }

    inline void TimelineEditorTimelineControl::SetAudioSelection(std::string id)
    {
        if (m_audioSelId == id) return;
        m_audioSelId = std::move(id);
        if (!m_audioSelId.empty())
        {
            // The window keeps the selections exclusive; the control just
            // mirrors them (the window clears its own selection first).
            m_motionSelId.clear();
            m_camMotionSelId.clear();
            m_visualSelId.clear();
            m_subSelId.clear();
            m_htmlSelId.clear();
            m_selection.clear();
        }
        Rebuild();
    }

    inline void TimelineEditorTimelineControl::SetSubtitleSelection(std::string id)
    {
        if (m_subSelId == id) return;
        m_subSelId = std::move(id);
        if (!m_subSelId.empty())
        {
            m_motionSelId.clear();
            m_camMotionSelId.clear();
            m_visualSelId.clear();
            m_audioSelId.clear();
            m_htmlSelId.clear();
            m_selection.clear();
        }
        Rebuild();
    }

    // Which motion/subtitle lane (if any) sits at canvas y.
    inline bool TimelineEditorTimelineControl::MotionLaneAt(double y, MotionClipKind& kind, bool& isCamera, bool& isSubtitle, double& laneTop) const noexcept
    {
        const double zoomTop = MotionZoomLaneTop();
        const double d3Top = Motion3dLaneTop();
        const double camTop = MotionCameraLaneTop();
        const double subTop = MotionSubtitleLaneTop();
        isCamera = false;
        isSubtitle = false;
        if (y >= zoomTop && y <= zoomTop + te::kTeMotionLaneHeight)
        {
            kind = MotionClipKind::Zoom;
            laneTop = zoomTop;
            return true;
        }
        if (y >= d3Top && y <= d3Top + te::kTeMotionLaneHeight)
        {
            kind = MotionClipKind::ThreeD;
            laneTop = d3Top;
            return true;
        }
        if (y >= camTop && y <= camTop + te::kTeMotionLaneHeight)
        {
            kind = MotionClipKind::Zoom;
            isCamera = true;
            laneTop = camTop;
            return true;
        }
        if (y >= subTop && y <= subTop + te::kTeMotionLaneHeight)
        {
            kind = MotionClipKind::Zoom;
            isSubtitle = true;
            laneTop = subTop;
            return true;
        }
        return false;
    }

    inline int TimelineEditorTimelineControl::HitTestMotion(double x, double y) const noexcept
    {
        for (size_t i = 0; i < m_motionHitRects.size(); ++i)
        {
            const auto& r = m_motionHitRects[i];
            if (x >= r.x0 && x <= r.x1 && y >= r.y0 && y <= r.y1) return static_cast<int>(i);
        }
        return -1;
    }

    inline int TimelineEditorTimelineControl::HitTestAudio(double x, double y) const noexcept
    {
        for (size_t i = 0; i < m_audioHitRects.size(); ++i)
        {
            const auto& r = m_audioHitRects[i];
            if (x >= r.x0 && x <= r.x1 && y >= r.y0 && y <= r.y1) return static_cast<int>(i);
        }
        return -1;
    }

    // -----------------------------------------------------------------------
    // v0.12 visual lanes: selection, hit testing, row bookkeeping
    // -----------------------------------------------------------------------

    inline void TimelineEditorTimelineControl::SetVisualSelection(std::string id)
    {
        if (m_visualSelId == id) return;
        m_visualSelId = std::move(id);
        if (!m_visualSelId.empty())
        {
            m_motionSelId.clear();
            m_camMotionSelId.clear();
            m_audioSelId.clear();
            m_subSelId.clear();
            m_htmlSelId.clear();
        }
        Rebuild();
    }

    inline void TimelineEditorTimelineControl::SetVisualLanesPinned(bool pinned)
    {
        if (m_visualLanesPinned == pinned) return;
        m_visualLanesPinned = pinned;
        UpdateVisualLaneRows();
        m_canvas.Height(FullHeight());
        m_hitBackdrop.Height(FullHeight());
        Rebuild();
    }

    inline double TimelineEditorTimelineControl::VisualLanesBlock() const noexcept
    {
        double h = 0.0;
        if (m_visualPrivacyRows > 0) h += te::kTeMotionLaneGap + m_visualPrivacyRows * (te::kTeMotionLaneHeight + te::kTeMotionLaneGap);
        if (m_visualRows > 0) h += m_visualRows * (te::kTeMotionLaneHeight + te::kTeMotionLaneGap);
        // v0.14: the HTML motion rows live in the same dynamic block, so the
        // host's height re-fit (onVisualLanesChanged) covers them too.
        if (m_htmlRows > 0)
        {
            if (m_visualPrivacyRows + m_visualRows == 0) h += te::kTeMotionLaneGap;
            h += m_htmlRows * (te::kTeMotionLaneHeight + te::kTeMotionLaneGap);
        }
        return h;
    }

    // Row count per family: one row per layer track in use (tracks are compacted
    // by OrganizeVisualLayers, but a gap left by hand still gets its own row),
    // or exactly one row when the family is pinned but empty. The v0.14 HTML
    // motion rows follow the same rule (one row per overlay track in use).
    inline void TimelineEditorTimelineControl::UpdateVisualLaneRows() noexcept
    {
        int privacy = 0;
        int visual = 0;
        int html = 0;
        if (m_timeline)
        {
            const auto& v = m_timeline->visual;
            const int blurTrack = v.MaxTrackInUse(VisualClipFamily::Blur);
            const int spotTrack = v.MaxTrackInUse(VisualClipFamily::Spotlight);
            const int ovlTrack = v.MaxTrackInUse(VisualClipFamily::Overlay);
            const int stkTrack = v.MaxTrackInUse(VisualClipFamily::Sticker);
            privacy = std::max({ blurTrack, spotTrack, (blurTrack >= 0 || spotTrack >= 0) ? 0 : -1 }) + 1;
            visual = std::max({ ovlTrack, stkTrack, (ovlTrack >= 0 || stkTrack >= 0) ? 0 : -1 }) + 1;
            html = m_timeline->htmlMotion.MaxTrackInUse() + 1;
        }
        if (m_visualLanesPinned)
        {
            privacy = std::max(privacy, 1);
            visual = std::max(visual, 1);
            html = std::max(html, 1);
        }
        m_visualPrivacyRows = std::clamp(privacy, 0, kVisualMaxTracks);
        m_visualRows = std::clamp(visual, 0, kVisualMaxTracks);
        m_htmlRows = std::clamp(html, 0, kHtmlMotionMaxOverlayTracks);
    }

    inline bool TimelineEditorTimelineControl::VisualLaneAt(double y, VisualLaneFamily& family, int& track, double& laneTop) const noexcept
    {
        if (m_visualPrivacyRows > 0)
        {
            const double top = PrivacyLaneTop();
            for (int t = 0; t < m_visualPrivacyRows; ++t)
            {
                const double y0 = top + t * (te::kTeMotionLaneHeight + te::kTeMotionLaneGap);
                if (y >= y0 && y <= y0 + te::kTeMotionLaneHeight)
                {
                    family = VisualLaneFamily::Privacy;
                    track = t;
                    laneTop = y0;
                    return true;
                }
            }
        }
        if (m_visualRows > 0)
        {
            const double top = VisualLaneTop();
            for (int t = 0; t < m_visualRows; ++t)
            {
                const double y0 = top + t * (te::kTeMotionLaneHeight + te::kTeMotionLaneGap);
                if (y >= y0 && y <= y0 + te::kTeMotionLaneHeight)
                {
                    family = VisualLaneFamily::Visual;
                    track = t;
                    laneTop = y0;
                    return true;
                }
            }
        }
        return false;
    }

    inline int TimelineEditorTimelineControl::HitTestVisual(double x, double y) const noexcept
    {
        for (size_t i = 0; i < m_visualHitRects.size(); ++i)
        {
            const auto& r = m_visualHitRects[i];
            if (x >= r.x0 && x <= r.x1 && y >= r.y0 && y <= r.y1) return static_cast<int>(i);
        }
        return -1;
    }

    // v0.14 HTML motion lanes: selection, hit testing.
    inline void TimelineEditorTimelineControl::SetHtmlSelection(std::string id)
    {
        if (m_htmlSelId == id) return;
        m_htmlSelId = std::move(id);
        if (!m_htmlSelId.empty())
        {
            // Mirror of the window's exclusive selections.
            m_motionSelId.clear();
            m_camMotionSelId.clear();
            m_visualSelId.clear();
            m_audioSelId.clear();
            m_subSelId.clear();
            m_selection.clear();
        }
        Rebuild();
    }

    inline bool TimelineEditorTimelineControl::HtmlLaneAt(double y, int& track, double& laneTop) const noexcept
    {
        for (int t = 0; t < m_htmlRows; ++t)
        {
            const double y0 = HtmlLaneRowTop(t);
            if (y >= y0 && y <= y0 + te::kTeMotionLaneHeight)
            {
                track = t;
                laneTop = y0;
                return true;
            }
        }
        return false;
    }

    inline int TimelineEditorTimelineControl::HitTestHtml(double x, double y) const noexcept
    {
        for (size_t i = 0; i < m_htmlHitRects.size(); ++i)
        {
            const auto& r = m_htmlHitRects[i];
            if (x >= r.x0 && x <= r.x1 && y >= r.y0 && y <= r.y1) return static_cast<int>(i);
        }
        return -1;
    }

    inline void TimelineEditorTimelineControl::RaiseViewChanged()
    {
        if (callbacks.onViewChanged) callbacks.onViewChanged(m_zoom, m_scrollSec);
    }

    inline void TimelineEditorTimelineControl::AddDecorative(const te::xaml::UIElement& el)
    {
        el.IsHitTestVisible(false);
        m_canvas.Children().Append(el);
    }

    inline void TimelineEditorTimelineControl::BuildRuler(const EditTimeline& tl, double width)
    {
        namespace x = te::xaml;
        namespace s = te::shp;
        namespace m = te::med;
        namespace wf = te::wf;

        s::Rectangle rulerBg{};
        rulerBg.Width(width);
        rulerBg.Height(te::kTeRulerHeight);
        rulerBg.Fill(m_theme.card);
        te::ctl::Canvas::SetTop(rulerBg, 0);
        AddDecorative(rulerBg);
        s::Line rulerLine{};
        rulerLine.X1(0); rulerLine.Y1(te::kTeRulerHeight); rulerLine.X2(width); rulerLine.Y2(te::kTeRulerHeight);
        rulerLine.Stroke(te::TeBrush(m_theme.rulerLine));
        rulerLine.StrokeThickness(1);
        AddDecorative(rulerLine);
        s::Line laneLine{};
        laneLine.X1(0); laneLine.Y1(te::kTeTrackTop); laneLine.X2(width); laneLine.Y2(te::kTeTrackTop);
        laneLine.Stroke(te::TeBrush(m_theme.rulerLine));
        laneLine.StrokeThickness(1);
        AddDecorative(laneLine);

        const double step = te::TeRulerStep(m_zoom);
        const bool sub = step < 1.0;
        const double start = std::floor(m_scrollSec / step) * step;
        const double end = m_scrollSec + width / m_zoom;
        const double minor = step / 5.0;
        const bool showMinor = (minor * m_zoom) >= 12.0;
        for (double t = start; t <= end; t += step)
        {
            if (t < -1e-6) continue;
            const double x = SecToX(t);
            if (x < -1 || x > width + 1) continue;
            s::Line tick{};
            tick.X1(x); tick.Y1(te::kTeRulerHeight - 9); tick.X2(x); tick.Y2(te::kTeRulerHeight);
            tick.Stroke(m_theme.textMuted);
            tick.StrokeThickness(1);
            AddDecorative(tick);
            if (showMinor)
            {
                for (int k = 1; k < 5; ++k)
                {
                    const double xm = SecToX(t + minor * k);
                    if (xm < 0 || xm > width) continue;
                    s::Line mt{};
                    mt.X1(xm); mt.Y1(te::kTeRulerHeight - 4); mt.X2(xm); mt.Y2(te::kTeRulerHeight);
                    mt.Stroke(m_theme.border);
                    mt.StrokeThickness(1);
                    AddDecorative(mt);
                }
            }
            auto label = te::TeText(m_theme, te::TeFormatTick(t, sub), 10.5, true, true);
            label.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(label, x + 3);
            te::ctl::Canvas::SetTop(label, 2);
            m_canvas.Children().Append(label);
        }

        // Markers: triangle in the ruler + hairline across the track.
        for (const auto& mk : tl.markers)
        {
            const double x = TimeToX(mk.timeline100ns);
            if (x < -20 || x > width + 20) continue;
            s::Polygon tri{};
            m::PointCollection pts{};
            pts.Append(wf::Point{ static_cast<float>(x - 5.0), static_cast<float>(te::kTeRulerHeight - 10.0) });
            pts.Append(wf::Point{ static_cast<float>(x + 5.0), static_cast<float>(te::kTeRulerHeight - 10.0) });
            pts.Append(wf::Point{ static_cast<float>(x), static_cast<float>(te::kTeRulerHeight - 1.0) });
            tri.Points(pts);
            tri.Fill(m_theme.cyan);
            AddDecorative(tri);
            s::Line hair{};
            hair.X1(x); hair.Y1(te::kTeRulerHeight); hair.X2(x); hair.Y2(LanesBottom());
            hair.Stroke(te::TeBrush(te::TeWithAlpha(m_theme.cyanColor, 120)));
            hair.StrokeThickness(1);
            AddDecorative(hair);
            if (!mk.label.empty() && m_zoom >= 20.0)
            {
                auto lb = te::TeText(m_theme, std::wstring(L"\u25B6 ") + Utf8ToWide(mk.label), 10, false, false);
                lb.Foreground(m_theme.cyan);
                lb.IsHitTestVisible(false);
                te::ctl::Canvas::SetLeft(lb, x + 7);
                te::ctl::Canvas::SetTop(lb, te::kTeRulerHeight + 2);
                m_canvas.Children().Append(lb);
            }
        }
    }

    inline te::xaml::UIElement TimelineEditorTimelineControl::BuildClipVisual(
        const EditTimeline& tl, const EditClip& clip, int index, const EditMediaSource* source,
        double x0, double x1, double y0, double h)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        namespace m = te::med;
        namespace wf = te::wf;
        namespace wui = te::wui;
        (void)tl;
        (void)index;
        const double w = std::max(1.0, x1 - x0);
        const bool selected = IsSelected(clip.id);
        c::Canvas card{};
        card.Width(w);
        card.Height(h);
        card.IsHitTestVisible(false);
        {
            m::RectangleGeometry clipGeom{};
            clipGeom.Rect(wf::Rect{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) });
            card.Clip(clipGeom);
        }
        s::Rectangle bg{};
        bg.Width(w);
        bg.Height(h);
        bg.RadiusX(6);
        bg.RadiusY(6);
        wui::Color fill = m_theme.clipMediaFill;
        wui::Color borderCol = m_theme.clipMediaBorder;
        if (clip.kind == EditClipKind::Freeze) { fill = m_theme.clipFreezeFill; borderCol = m_theme.clipFreezeBorder; }
        else if (clip.kind == EditClipKind::Black) { fill = te::TeArgb(255, 5, 6, 9); borderCol = m_theme.clipBlackBorder; }
        else if (clip.kind == EditClipKind::Motion) { fill = m_theme.clipMotionFill; borderCol = m_theme.clipMotionBorder; }
        bg.Fill(te::TeBrush(fill));
        bg.Stroke(te::TeBrush(selected ? m_theme.playhead : borderCol));
        bg.StrokeThickness(selected ? 2.0 : 1.0);
        card.Children().Append(bg);
        if (selected)
        {
            s::Rectangle sel{};
            sel.Width(w);
            sel.Height(h);
            sel.Fill(te::TeBrush(te::TeWithAlpha(m_theme.playhead, 28)));
            sel.IsHitTestVisible(false);
            card.Children().Append(sel);
        }

        const double pad = 4.0;
        const double innerW = std::max(1.0, w - pad * 2);
        const double labelH = 18.0;
        const double waveH = 18.0;
        const double thumbH = std::max(8.0, h - pad * 2 - labelH - waveH - 2.0);
        const std::shared_ptr<te::TeSourceVisual>* vis = nullptr;
        if (m_visuals && source)
        {
            for (const auto& v : *m_visuals)
            {
                if (v && v->sourceId == source->id) { vis = &v; break; }
            }
        }

        if (clip.kind == EditClipKind::Media)
        {
            // Filmstrip: nearest cached thumbnail per slot.
            bool drewThumb = false;
            s::Rectangle thumbBg{};
            thumbBg.Width(innerW);
            thumbBg.Height(thumbH);
            thumbBg.Fill(te::TeBrush(m_theme.thumbBackdrop));
            thumbBg.RadiusX(3);
            thumbBg.RadiusY(3);
            thumbBg.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(thumbBg, pad);
            te::ctl::Canvas::SetTop(thumbBg, pad);
            card.Children().Append(thumbBg);
            if (vis && *vis && (*vis)->thumbState == te::TeCacheState::Ready && (*vis)->thumbs && !(*vis)->thumbBitmaps.empty())
            {
                const auto& strip = *(*vis)->thumbs;
                const auto& bitmaps = (*vis)->thumbBitmaps;
                const double aspect = strip.height > 0
                    ? static_cast<double>(strip.width) / static_cast<double>(strip.height)
                    : (16.0 / 9.0);
                const double slotW = std::max(8.0, thumbH * aspect);
                const int slots = std::max(1, static_cast<int>(std::ceil(innerW / slotW)));
                for (int k = 0; k < slots; ++k)
                {
                    const double sx0 = pad + k * slotW;
                    const double visible = std::min(slotW, pad + innerW - sx0);
                    if (visible <= 0.5) break;
                    const double centerOutSec = (sx0 + std::min(slotW, visible) * 0.5 - pad) / m_zoom;
                    const int64_t srcTime = MapOutputTimeToClipSource(clip, clip.timelineStart100ns + SecTo100(centerOutSec));
                    const ThumbnailImage* nearest = strip.NearestTo(srcTime);
                    if (!nearest) continue;
                    // NearestTo returns an entry of strip.thumbs; map it to the cached bitmap.
                    size_t idx = static_cast<size_t>(nearest - strip.thumbs.data());
                    if (idx >= bitmaps.size() || !bitmaps[idx]) continue;
                    c::Image img{};
                    img.Source(bitmaps[idx]);
                    img.Width(slotW);
                    img.Height(thumbH);
                    img.Stretch(m::Stretch::UniformToFill);
                    img.IsHitTestVisible(false);
                    m::RectangleGeometry geom{};
                    geom.Rect(wf::Rect{ 0.0f, 0.0f, static_cast<float>(visible), static_cast<float>(thumbH) });
                    img.Clip(geom);
                    te::ctl::Canvas::SetLeft(img, sx0);
                    te::ctl::Canvas::SetTop(img, pad);
                    card.Children().Append(img);
                    drewThumb = true;
                }
            }
            if (!drewThumb && innerW > 70.0 && thumbH > 14.0)
            {
                std::wstring stateText = TrSource(L"\u7F29\u7565\u56FE\u52A0\u8F7D\u4E2D\u2026");  // 缩略图加载中…
                if (vis && *vis)
                {
                    if ((*vis)->thumbState == te::TeCacheState::Failed) stateText = TrSource(L"\u7F29\u7565\u56FE\u4E0D\u53EF\u7528");
                    else if ((*vis)->thumbState == te::TeCacheState::Cancelled) stateText = TrSource(L"\u7F29\u7565\u56FE\u5DF2\u53D6\u6D88");
                }
                auto st = te::TeText(m_theme, stateText, 10, true, false);
                st.IsHitTestVisible(false);
                te::ctl::Canvas::SetLeft(st, pad + 8);
                te::ctl::Canvas::SetTop(st, pad + thumbH * 0.5 - 8);
                card.Children().Append(st);
            }
            // Waveform band.
            const double waveTop = pad + thumbH + 2.0;
            s::Rectangle waveBg{};
            waveBg.Width(innerW);
            waveBg.Height(waveH);
            waveBg.Fill(te::TeBrush(te::TeWithAlpha(m_theme.thumbBackdrop, 200)));
            waveBg.RadiusX(3);
            waveBg.RadiusY(3);
            waveBg.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(waveBg, pad);
            te::ctl::Canvas::SetTop(waveBg, waveTop);
            card.Children().Append(waveBg);
            if (vis && *vis && (*vis)->waveState == te::TeCacheState::Ready && (*vis)->wave && (*vis)->wave->BinCount() > 0)
            {
                const WaveformView view = te::TeBinWaveform(*(*vis)->wave, clip.sourceIn100ns, clip.sourceOut100ns,
                    static_cast<uint32_t>(std::max(4.0, innerW)));
                if (view.binCount > 0)
                {
                    s::Polygon poly{};
                    m::PointCollection pts{};
                    const double binW = innerW / static_cast<double>(view.binCount);
                    const double mid = waveTop + waveH * 0.5;
                    const double amp = waveH * 0.45;
                    for (uint32_t i = 0; i < view.binCount; ++i)
                    {
                        const double px = pad + (static_cast<double>(i) + 0.5) * binW;
                        const double yy = mid - static_cast<double>(std::max(0.5f, view.maxValues[i] * static_cast<float>(amp)));
                        pts.Append(wf::Point{ static_cast<float>(px), static_cast<float>(yy) });
                    }
                    for (int32_t i = static_cast<int32_t>(view.binCount) - 1; i >= 0; --i)
                    {
                        const double px = pad + (static_cast<double>(i) + 0.5) * binW;
                        const double yy = mid + static_cast<double>(std::max(0.5f, -view.minValues[i] * static_cast<float>(amp)));
                        pts.Append(wf::Point{ static_cast<float>(px), static_cast<float>(yy) });
                    }
                    poly.Points(pts);
                    poly.Fill(te::TeBrush(te::TeWithAlpha(m_theme.wave, 170)));
                    poly.IsHitTestVisible(false);
                    card.Children().Append(poly);
                }
            }
            else if (innerW > 90.0 && vis && *vis && source && source->hasAudio)
            {
                std::wstring ws = (*vis)->waveState == te::TeCacheState::Failed ? TrSource(L"\u97F3\u9891\u6CE2\u5F62\u4E0D\u53EF\u7528") : TrSource(L"\u6CE2\u5F62\u52A0\u8F7D\u4E2D\u2026");
                if ((*vis)->waveState == te::TeCacheState::Cancelled) ws = TrSource(L"\u6CE2\u5F62\u5DF2\u53D6\u6D88");
                auto wt = te::TeText(m_theme, ws, 9.5, true, false);
                wt.IsHitTestVisible(false);
                te::ctl::Canvas::SetLeft(wt, pad + 6);
                te::ctl::Canvas::SetTop(wt, waveTop + 1);
                card.Children().Append(wt);
            }
        }

        // Label row.
        std::wstring label;
        if (clip.kind == EditClipKind::Black) label = clip.label.empty() ? std::wstring(TrSource(L"\u9ED1\u573A")) : Utf8ToWide(clip.label);
        else if (clip.kind == EditClipKind::Freeze) label = clip.label.empty() ? std::wstring(TrSource(L"\u5B9A\u683C")) : Utf8ToWide(clip.label);
        else if (clip.kind == EditClipKind::Motion) label = clip.label.empty()
            ? std::wstring(L"HTML ") + Utf8ToWide(mortalsc::HtmlMotionTemplateDisplayName(clip.htmlMotion.templateId))
            : Utf8ToWide(clip.label);
        else if (!clip.label.empty()) label = Utf8ToWide(clip.label);
        else if (source) label = Utf8ToWide(source->displayName.empty() ? source->path : source->displayName);
        else label = Utf8ToWide(clip.sourceId);
        if (clip.kind == EditClipKind::Media && clip.speed != 1.0)
        {
            wchar_t sp[32]{};
            swprintf_s(sp, L" \u00B7 %.2g\u00D7", clip.speed);
            label += sp;
        }
        auto tb = te::TeText(m_theme, label, 11, clip.kind == EditClipKind::Black, false);
        tb.Foreground(clip.kind == EditClipKind::Black ? m_theme.textSecondary : m_theme.textPrimary);
        tb.MaxWidth(std::max(20.0, innerW - (w > 90 ? 60.0 : 0.0)));
        tb.IsHitTestVisible(false);
        te::ctl::Canvas::SetLeft(tb, pad + 6);
        if (clip.kind == EditClipKind::Media)
        {
            te::ctl::Canvas::SetTop(tb, pad + thumbH + waveH + 4.0);
        }
        else
        {
            te::ctl::Canvas::SetTop(tb, pad + (h - pad * 2) * 0.5 - 9.0);
        }
        card.Children().Append(tb);
        if (w > 90)
        {
            auto dur = te::TeText(m_theme, te::TeFormatShort(static_cast<double>(clip.duration100ns) / static_cast<double>(te::kTeSec)), 10, true, true);
            dur.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(dur, w - pad - 54);
            te::ctl::Canvas::SetTop(dur, te::ctl::Canvas::GetTop(tb));
            card.Children().Append(dur);
        }
        if (clip.kind == EditClipKind::Freeze && w > 60)
        {
            auto badge = te::TeText(m_theme, L"\u274F", 10, false, false);
            badge.Foreground(m_theme.amber);
            badge.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(badge, pad + 4);
            te::ctl::Canvas::SetTop(badge, pad + 2);
            card.Children().Append(badge);
        }
        te::ctl::Canvas::SetLeft(card, x0);
        te::ctl::Canvas::SetTop(card, y0);
        return card;
    }

    inline void TimelineEditorTimelineControl::Rebuild()
    {
        namespace x = te::xaml;
        if (!m_canvas || m_rebuilding) return;
        m_rebuilding = true;
        m_hitRects.clear();
        m_motionHitRects.clear();
        m_visualHitRects.clear();
        m_audioHitRects.clear();
        m_htmlHitRects.clear();
        m_canvas.Children().Clear();
        m_canvas.Children().Append(m_hitBackdrop);
        const double width = m_width;
        UpdateVisualLaneRows();
        if (m_timeline)
        {
            const EditTimeline& tl = *m_timeline;
            // Track backdrop.
            te::shp::Rectangle trackBg{};
            trackBg.Width(width);
            trackBg.Height(m_trackHeight);
            trackBg.Fill(te::TeBrush(m_theme.trackBackdrop));
            te::ctl::Canvas::SetTop(trackBg, te::kTeTrackTop);
            AddDecorative(trackBg);
            BuildRuler(tl, width);
            const double y0 = te::kTeTrackTop + 5.0;
            const double h = m_trackHeight - 10.0;
            for (size_t i = 0; i < tl.clips.size(); ++i)
            {
                const EditClip& clip = tl.clips[i];
                const double x0 = TimeToX(clip.timelineStart100ns);
                const double x1 = TimeToX(clip.TimelineEnd100ns());
                if (x1 < 0 || x0 > width) continue;
                ClipHitRect hr{};
                hr.clipId = clip.id;
                hr.index = static_cast<int>(i);
                hr.x0 = x0; hr.x1 = x1; hr.y0 = y0; hr.y1 = y0 + h;
                m_hitRects.push_back(hr);
                const EditMediaSource* source = tl.FindSource(clip.sourceId);
                m_canvas.Children().Append(BuildClipVisual(tl, clip, static_cast<int>(i), source, x0, x1, y0, h));
            }
            if (tl.clips.empty())
            {
                auto hint = te::TeText(m_theme, L"\u65F6\u95F4\u7EBF\u4E3A\u7A7A\uFF1A\u4ECE\u5DE6\u4FA7\u5A92\u4F53\u533A\u62D6\u5165\u7D20\u6750\u6216\u70B9\u51FB\u300C\u63D2\u5165\u300D", 12, true, false);
                hint.IsHitTestVisible(false);
                te::ctl::Canvas::SetLeft(hint, 16);
                te::ctl::Canvas::SetTop(hint, te::kTeTrackTop + m_trackHeight * 0.5 - 10);
                m_canvas.Children().Append(hint);
            }
            BuildMotionLanes(tl, width);
            BuildVisualLanes(tl, width);
            BuildHtmlLanes(tl, width);
            BuildAudioLanes(tl, width);
        }
        // Overlay stack.
        m_canvas.Children().Append(m_inspectBand);
        m_canvas.Children().Append(m_inspectStartLine);
        m_canvas.Children().Append(m_inspectEndLine);
        m_canvas.Children().Append(m_hoverLine);
        m_canvas.Children().Append(m_ghostRect);
        m_canvas.Children().Append(m_ghostLine);
        m_canvas.Children().Append(m_motionGhostRect);
        m_canvas.Children().Append(m_playhead);
        m_canvas.Children().Append(m_playheadHead);
        m_canvas.Children().Append(m_mergeBadge);
        m_canvas.Children().Append(m_hoverTag);
        m_rebuilding = false;
        UpdatePlayheadVisual();
        UpdateHoverVisual(m_hover100ns);
        UpdateInspectionVisual();
        UpdateGhostVisual();
        UpdateMotionGhostVisual();
        UpdateScrollBar();
        // v0.12: the visual rows may have appeared / disappeared with this
        // timeline; keep the canvas height in sync and let the host re-fit.
        const double block = VisualLanesBlock();
        if (std::abs(block - m_lastVisualBlock) > 0.01)
        {
            m_lastVisualBlock = block;
            m_canvas.Height(FullHeight());
            m_hitBackdrop.Height(FullHeight());
            UpdatePlayheadVisual();
            UpdateHoverVisual(m_hover100ns);
            UpdateInspectionVisual();
            UpdateGhostVisual();
            UpdateMotionGhostVisual();
            if (callbacks.onVisualLanesChanged) callbacks.onVisualLanesChanged(block);
        }
    }

    // v0.9 + v0.10: zoom + 3D + camera motion lanes under the main track.
    inline void TimelineEditorTimelineControl::BuildMotionLanes(const EditTimeline& tl, double width)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        namespace wui = te::wui;
        const double zoomTop = MotionZoomLaneTop();
        const double d3Top = Motion3dLaneTop();
        const double camTop = MotionCameraLaneTop();
        const double subTop = MotionSubtitleLaneTop();
        const double bottom = MotionLaneBottom();

        // v0.13: subtle amber pause-cut highlights on the main track when pause analysis is active.
        for (const auto& p : m_detectedPauses)
        {
            if (p.reducibleDuration100ns <= 0) continue;
            const double px0 = TimeToX(p.trimStart100ns);
            const double px1 = TimeToX(p.trimEnd100ns);
            if (px1 < 0 || px0 > width) continue;
            s::Rectangle pr{};
            pr.Width(std::max(2.0, px1 - px0));
            pr.Height(m_trackHeight);
            pr.Fill(te::TeBrush(te::TeArgb(56, 245, 158, 11)));
            pr.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(pr, px0);
            te::ctl::Canvas::SetTop(pr, te::kTeTrackTop);
            te::ctl::Canvas::SetZIndex(pr, 12);
            m_canvas.Children().Append(pr);
        }

        s::Line sep{};
        sep.X1(0); sep.Y1(TrackBottom()); sep.X2(width); sep.Y2(TrackBottom());
        sep.Stroke(te::TeBrush(m_theme.rulerLine));
        sep.StrokeThickness(1);
        AddDecorative(sep);
        const auto laneBg = [&](double top)
        {
            s::Rectangle bg{};
            bg.Width(width);
            bg.Height(te::kTeMotionLaneHeight);
            bg.Fill(te::TeBrush(te::TeWithAlpha(m_theme.trackBackdrop, 255)));
            te::ctl::Canvas::SetTop(bg, top);
            AddDecorative(bg);
        };
        laneBg(zoomTop);
        laneBg(d3Top);
        laneBg(camTop);
        laneBg(subTop);
        s::Line close{};
        close.X1(0); close.Y1(bottom); close.X2(width); close.Y2(bottom);
        close.Stroke(te::TeBrush(m_theme.rulerLine));
        close.StrokeThickness(1);
        AddDecorative(close);

        const double h = te::kTeMotionLaneHeight - 2.0;
        const double y0 = 1.0;
        int zoomDrawn = 0, d3Drawn = 0, camDrawn = 0, subDrawn = 0;
        for (const ZoomClip& z : tl.motion.zooms)
        {
            const double x0 = TimeToX(z.start100ns);
            const double x1 = TimeToX(z.End100ns());
            if (x1 < 0 || x0 > width) continue;
            MotionHitRect hr{};
            hr.kind = MotionClipKind::Zoom;
            hr.isCamera = false;
            hr.isSubtitle = false;
            hr.id = z.id;
            hr.start100ns = z.start100ns;
            hr.duration100ns = z.duration100ns;
            hr.x0 = x0; hr.x1 = x1; hr.y0 = zoomTop + y0; hr.y1 = zoomTop + y0 + h;
            m_motionHitRects.push_back(hr);
            m_canvas.Children().Append(BuildMotionClipVisual(MotionClipKind::Zoom, false, false, z.id, te_motion::ZoomClipLabel(z),
                z.automatic, IsMotionSelected(MotionClipKind::Zoom, z.id), x0, x1, zoomTop + y0, h));
            ++zoomDrawn;
        }
        for (const Motion3dClip& cl : tl.motion.clips3d)
        {
            const double x0 = TimeToX(cl.start100ns);
            const double x1 = TimeToX(cl.End100ns());
            if (x1 < 0 || x0 > width) continue;
            MotionHitRect hr{};
            hr.kind = MotionClipKind::ThreeD;
            hr.isCamera = false;
            hr.isSubtitle = false;
            hr.id = cl.id;
            hr.start100ns = cl.start100ns;
            hr.duration100ns = cl.duration100ns;
            hr.x0 = x0; hr.x1 = x1; hr.y0 = d3Top + y0; hr.y1 = d3Top + y0 + h;
            m_motionHitRects.push_back(hr);
            m_canvas.Children().Append(BuildMotionClipVisual(MotionClipKind::ThreeD, false, false, cl.id, te_motion::Clip3dLabel(cl),
                false, IsMotionSelected(MotionClipKind::ThreeD, cl.id), x0, x1, d3Top + y0, h));
            ++d3Drawn;
        }
        for (const CameraMotionClip& cm : tl.scene.cameraMotions)
        {
            const double x0 = TimeToX(cm.start100ns);
            const double x1 = TimeToX(cm.End100ns());
            if (x1 < 0 || x0 > width) continue;
            MotionHitRect hr{};
            hr.kind = MotionClipKind::Zoom;
            hr.isCamera = true;
            hr.isSubtitle = false;
            hr.id = cm.id;
            hr.start100ns = cm.start100ns;
            hr.duration100ns = cm.duration100ns;
            hr.x0 = x0; hr.x1 = x1; hr.y0 = camTop + y0; hr.y1 = camTop + y0 + h;
            m_motionHitRects.push_back(hr);
            m_canvas.Children().Append(BuildMotionClipVisual(MotionClipKind::Zoom, true, false, cm.id, te_scene::CameraMotionClipLabel(cm),
                false, IsCameraMotionSelected(cm.id), x0, x1, camTop + y0, h));
            ++camDrawn;
        }
        for (const SubtitleCue& cue : tl.subtitles.cues)
        {
            const double x0 = TimeToX(cue.start100ns);
            const double x1 = TimeToX(cue.end100ns);
            if (x1 < 0 || x0 > width) continue;
            MotionHitRect hr{};
            hr.kind = MotionClipKind::Zoom;
            hr.isCamera = false;
            hr.isSubtitle = true;
            hr.id = cue.id;
            hr.start100ns = cue.start100ns;
            hr.duration100ns = cue.Duration100ns();
            hr.x0 = x0; hr.x1 = x1; hr.y0 = subTop + y0; hr.y1 = subTop + y0 + h;
            m_motionHitRects.push_back(hr);
            std::wstring lbl = mortalsc::Utf8ToWide(!cue.primaryText.empty() ? cue.primaryText : cue.secondaryText);
            m_canvas.Children().Append(BuildMotionClipVisual(MotionClipKind::Zoom, false, true, cue.id, lbl,
                false, IsSubtitleSelected(cue.id), x0, x1, subTop + y0, h));
            ++subDrawn;
        }

        const auto chip = [&](const std::wstring& text, double top, const te::med::Brush& accent)
        {
            c::Border b{};
            b.Background(m_theme.card);
            b.BorderBrush(accent);
            b.BorderThickness(x::Thickness{ 1, 1, 1, 1 });
            b.CornerRadius(x::CornerRadius{ 4, 4, 4, 4 });
            b.Padding(x::Thickness{ 6, 0, 6, 0 });
            auto t = te::TeText(m_theme, text, 10, true, false);
            t.Foreground(m_theme.textPrimary);
            b.Child(t);
            b.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(b, 6);
            te::ctl::Canvas::SetTop(b, top + (te::kTeMotionLaneHeight - 18.0) * 0.5);
            te::ctl::Canvas::SetZIndex(b, 30);
            m_canvas.Children().Append(b);
        };
        chip(TrSource(L"\u7F29\u653E"), zoomTop, m_theme.cyan);        // 缩放
        chip(L"3D", d3Top, m_theme.amber);
        chip(TrSource(L"\u6444\u50CF\u5934"), camTop, m_theme.emerald); // 摄像头
        chip(TrSource(L"\u5B57\u5E55"), subTop, te::TeBrush(te::TeArgb(255, 59, 130, 246))); // 字幕 (蓝)
        if (zoomDrawn == 0 && width > 220)
        {
            auto hint = te::TeText(m_theme, L"\u70B9\u51FB\u6216\u62D6\u62FD\u7A7A\u767D\u5904\u65B0\u5EFA\u7F29\u653E\u7247\u6BB5\uFF0C\u6216\u7528\u300C\u81EA\u52A8\u7F29\u653E\u300D", 10, false, false);
            hint.Foreground(m_theme.textMuted);
            hint.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(hint, 58);
            te::ctl::Canvas::SetTop(hint, zoomTop + 5.0);
            m_canvas.Children().Append(hint);
        }
        if (d3Drawn == 0 && width > 220)
        {
            auto hint = te::TeText(m_theme, L"\u70B9\u51FB\u6216\u62D6\u62FD\u7A7A\u767D\u5904\u65B0\u5EFA 3D \u8FD0\u955C", 10, false, false);
            hint.Foreground(m_theme.textMuted);
            hint.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(hint, 58);
            te::ctl::Canvas::SetTop(hint, d3Top + 5.0);
            m_canvas.Children().Append(hint);
        }
        if (camDrawn == 0 && width > 220)
        {
            auto hint = te::TeText(m_theme, L"\u70B9\u51FB\u6216\u62D6\u62FD\u7A7A\u767D\u5904\u65B0\u5EFA\u6444\u50CF\u5934\u59FF\u6001 / \u5168\u5C4F\u8FC7\u6E21\u6BB5", 10, false, false);
            hint.Foreground(m_theme.textMuted);
            hint.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(hint, 68);
            te::ctl::Canvas::SetTop(hint, camTop + 5.0);
            m_canvas.Children().Append(hint);
        }
        if (subDrawn == 0 && width > 220)
        {
            auto hint = te::TeText(m_theme, L"\u5728\u5DE6\u680F\u300C\u5B57\u5E55\u6821\u5BF9\u300D\u8BC6\u522B / \u5BFC\u5165 SRT\uFF0C\u6216\u70B9\u51FB\u7A7A\u767D\u5904\u65B0\u5EFA\u84DD\u8272\u5B57\u5E55\u5757", 10, false, false);
            hint.Foreground(m_theme.textMuted);
            hint.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(hint, 58);
            te::ctl::Canvas::SetTop(hint, subTop + 5.0);
            m_canvas.Children().Append(hint);
        }
    }

    // -----------------------------------------------------------------------
    // v0.12 visual lanes: privacy rows (blur + spotlight) and visual rows
    // (B-Roll overlay + sticker). One row per layer track in use.
    // -----------------------------------------------------------------------

    inline void TimelineEditorTimelineControl::BuildVisualLanes(const EditTimeline& tl, double width)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        const int privacyRows = m_visualPrivacyRows;
        const int visualRows = m_visualRows;
        if (privacyRows == 0 && visualRows == 0) return;
        const auto& v = tl.visual;
        const double h = te::kTeMotionLaneHeight - 2.0;
        const double y0 = 1.0;
        const te::wui::Color privacyAccent = te::TeArgb(255, 167, 139, 250);
        const te::wui::Color visualAccent = te::TeArgb(255, 244, 114, 182);

        const auto laneBg = [&](double top)
        {
            s::Rectangle bg{};
            bg.Width(width);
            bg.Height(te::kTeMotionLaneHeight);
            bg.Fill(te::TeBrush(te::TeWithAlpha(m_theme.trackBackdrop, 255)));
            te::ctl::Canvas::SetTop(bg, top);
            AddDecorative(bg);
        };
        for (int t = 0; t < privacyRows; ++t) laneBg(VisualLaneRowTop(VisualLaneFamily::Privacy, t));
        for (int t = 0; t < visualRows; ++t) laneBg(VisualLaneRowTop(VisualLaneFamily::Visual, t));
        {
            s::Line close{};
            const double bottom = LanesBottom();
            close.X1(0); close.Y1(bottom); close.X2(width); close.Y2(bottom);
            close.Stroke(te::TeBrush(m_theme.rulerLine));
            close.StrokeThickness(1);
            AddDecorative(close);
        }

        int privacyDrawn = 0, visualDrawn = 0;
        const auto drawClip = [&](VisualLaneFamily family, int track, const std::string& id, int64_t start, int64_t dur,
                                  const std::wstring& label, bool automatic)
        {
            const double x0 = TimeToX(start);
            const double x1 = TimeToX(start + dur);
            if (x1 < 0 || x0 > width) return;
            const double top = VisualLaneRowTop(family, std::clamp(track, 0, kVisualMaxTracks - 1));
            VisualHitRect hr{};
            hr.family = family;
            hr.track = track;
            hr.id = id;
            hr.start100ns = start;
            hr.duration100ns = dur;
            hr.x0 = x0; hr.x1 = x1; hr.y0 = top + y0; hr.y1 = top + y0 + h;
            m_visualHitRects.push_back(hr);
            m_canvas.Children().Append(BuildMotionClipVisual(MotionClipKind::Zoom, false, false, id, label, automatic,
                IsVisualSelected(id), x0, x1, top + y0, h, static_cast<int>(family)));
            if (family == VisualLaneFamily::Privacy) ++privacyDrawn; else ++visualDrawn;
        };
        for (const BlurRegionClip& b : v.blurRegions)
            drawClip(VisualLaneFamily::Privacy, b.track, b.id, b.start100ns, b.duration100ns,
                TrSource(L"\u6A21\u7CCA ") + (b.label.empty() ? std::to_wstring(static_cast<int>(b.blurStrength * 100.0 + 0.5)) + L"%" : mortalsc::Utf8ToWide(b.label)), false);
        for (const SpotlightClip& sp : v.spotlights)
            drawClip(VisualLaneFamily::Privacy, sp.track, sp.id, sp.start100ns, sp.duration100ns,
                TrSource(L"\u805A\u5149 ") + (sp.label.empty() ? std::to_wstring(static_cast<int>(sp.dimming * 100.0 + 0.5)) + L"%" : mortalsc::Utf8ToWide(sp.label)), false);
        for (const OverlayVideoClip& ov : v.overlays)
        {
            const EditMediaSource* src = tl.FindSource(ov.sourceId);
            std::wstring name = src && !src->displayName.empty() ? mortalsc::Utf8ToWide(src->displayName)
                : (!ov.label.empty() ? mortalsc::Utf8ToWide(ov.label) : TrSource(L"\u753B\u4E2D\u753B"));
            drawClip(VisualLaneFamily::Visual, ov.track, ov.id, ov.start100ns, ov.duration100ns, L"B-Roll " + name, false);
        }
        for (const StickerClip& st : v.stickers)
        {
            std::wstring name = st.label.empty() ? mortalsc::Utf8ToWide(st.imagePath) : mortalsc::Utf8ToWide(st.label);
            const size_t slash = name.find_last_of(L"/\\");
            if (slash != std::wstring::npos) name = name.substr(slash + 1);
            drawClip(VisualLaneFamily::Visual, st.track, st.id, st.start100ns, st.duration100ns, TrSource(L"\u8D34\u7EB8 ") + name, false);
        }

        const auto chip = [&](const std::wstring& text, double top, const te::med::Brush& accent)
        {
            c::Border b{};
            b.Background(m_theme.card);
            b.BorderBrush(accent);
            b.BorderThickness(x::Thickness{ 1, 1, 1, 1 });
            b.CornerRadius(x::CornerRadius{ 4, 4, 4, 4 });
            b.Padding(x::Thickness{ 6, 0, 6, 0 });
            auto t = te::TeText(m_theme, text, 10, true, false);
            t.Foreground(m_theme.textPrimary);
            b.Child(t);
            b.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(b, 6);
            te::ctl::Canvas::SetTop(b, top + (te::kTeMotionLaneHeight - 18.0) * 0.5);
            te::ctl::Canvas::SetZIndex(b, 30);
            m_canvas.Children().Append(b);
        };
        const auto hint = [&](const std::wstring& text, double top, double left)
        {
            if (width <= 220.0) return;
            auto t = te::TeText(m_theme, text, 10, false, false);
            t.Foreground(m_theme.textMuted);
            t.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(t, left);
            te::ctl::Canvas::SetTop(t, top + 5.0);
            m_canvas.Children().Append(t);
        };
        if (privacyRows > 0)
        {
            const double top = PrivacyLaneTop();
            chip(TrSource(L"\u9690\u79C1"), top, te::TeBrush(privacyAccent));   // privacy (blur / spotlight)
            if (privacyDrawn == 0) hint(TrSource(L"\u70B9\u51FB\u6216\u62D6\u62FD\u7A7A\u767D\u5904\u65B0\u5EFA\u6A21\u7CCA\u906E\u7F69\uFF08\u5C5E\u6027\u533A\u53EF\u5207\u6362\u4E3A\u805A\u5149\uFF09"), top, 58);
        }
        if (visualRows > 0)
        {
            const double top = VisualLaneTop();
            chip(TrSource(L"\u89C6\u89C9"), top, te::TeBrush(visualAccent));   // visual (B-Roll / sticker)
            if (visualDrawn == 0) hint(TrSource(L"\u5728\u5C5E\u6027\u533A\u300C\u89C6\u89C9\u56FE\u5C42\u300D\u6DFB\u52A0 B-Roll \u89C6\u9891\u6216\u8D34\u7EB8\uFF1B\u62D6\u62FD\u7247\u6BB5\u53EF\u79FB\u52A8 / \u4FEE\u526A"), top, 58);
        }
    }

    // v0.14: HTML motion overlay rows under the visual rows (one row per overlay
    // track in use). Main-track chapter transitions are Motion clips and are
    // drawn by BuildClipVisual on the main track.
    inline void TimelineEditorTimelineControl::BuildHtmlLanes(const EditTimeline& tl, double width)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        const int rows = m_htmlRows;
        if (rows <= 0) return;
        const auto& hm = tl.htmlMotion;
        const double h = te::kTeMotionLaneHeight - 2.0;
        const double y0 = 1.0;
        const te::wui::Color htmlAccent = te::TeArgb(255, 45, 212, 191);

        const auto laneBg = [&](double top)
        {
            s::Rectangle bg{};
            bg.Width(width);
            bg.Height(te::kTeMotionLaneHeight);
            bg.Fill(te::TeBrush(te::TeWithAlpha(m_theme.trackBackdrop, 255)));
            te::ctl::Canvas::SetTop(bg, top);
            AddDecorative(bg);
        };
        for (int t = 0; t < rows; ++t) laneBg(HtmlLaneRowTop(t));
        {
            s::Line close{};
            const double bottom = LanesBottom();
            close.X1(0); close.Y1(bottom); close.X2(width); close.Y2(bottom);
            close.Stroke(te::TeBrush(m_theme.rulerLine));
            close.StrokeThickness(1);
            AddDecorative(close);
        }

        int drawn = 0;
        for (const HtmlMotionClip& clip : hm.overlays)
        {
            const double x0 = TimeToX(clip.start100ns);
            const double x1 = TimeToX(clip.End100ns());
            if (x1 < 0 || x0 > width) continue;
            const double top = HtmlLaneRowTop(std::clamp(clip.track, 0, kHtmlMotionMaxOverlayTracks - 1));
            HtmlHitRect hr{};
            hr.track = clip.track;
            hr.id = clip.id;
            hr.start100ns = clip.start100ns;
            hr.duration100ns = clip.duration100ns;
            hr.x0 = x0; hr.x1 = x1; hr.y0 = top + y0; hr.y1 = top + y0 + h;
            m_htmlHitRects.push_back(hr);
            std::wstring label = clip.label.empty()
                ? mortalsc::Utf8ToWide(mortalsc::HtmlMotionTemplateDisplayName(clip.data.templateId))
                : mortalsc::Utf8ToWide(clip.label);
            if (clip.data.audioMuted) label += L" (静音)";
            m_canvas.Children().Append(BuildMotionClipVisual(MotionClipKind::Zoom, false, false, clip.id, label, false,
                IsHtmlSelected(clip.id), x0, x1, top + y0, h, 2));
            ++drawn;
        }

        const double top = HtmlLaneTop();
        c::Border chipBg{};
        chipBg.Background(m_theme.card);
        chipBg.BorderBrush(te::TeBrush(htmlAccent));
        chipBg.BorderThickness(x::Thickness{ 1, 1, 1, 1 });
        chipBg.CornerRadius(x::CornerRadius{ 4, 4, 4, 4 });
        chipBg.Padding(x::Thickness{ 6, 0, 6, 0 });
        auto chipText = te::TeText(m_theme, L"\u52A8\u6548", 10, true, false);   // 动效
        chipText.Foreground(m_theme.textPrimary);
        chipBg.Child(chipText);
        chipBg.IsHitTestVisible(false);
        te::ctl::Canvas::SetLeft(chipBg, 6);
        te::ctl::Canvas::SetTop(chipBg, top + (te::kTeMotionLaneHeight - 18.0) * 0.5);
        te::ctl::Canvas::SetZIndex(chipBg, 30);
        m_canvas.Children().Append(chipBg);
        if (drawn == 0 && width > 220.0)
        {
            auto hint = te::TeText(m_theme, L"\u70B9\u51FB\u6216\u62D6\u62FD\u7A7A\u767D\u5904\u65B0\u5EFA HTML \u52A8\u6548\uFF08\u6A21\u677F\u89C1\u5C5E\u6027\u533A\u300CHTML \u52A8\u6548\u300D\uFF09\uFF1B\u62D6\u62FD\u7247\u6BB5\u53EF\u79FB\u52A8 / \u4FEE\u526A", 10, false, false);
            hint.Foreground(m_theme.textMuted);
            hint.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(hint, 58);
            te::ctl::Canvas::SetTop(hint, top + 5.0);
            m_canvas.Children().Append(hint);
        }
    }

    // v0.11: audio rows under the motion lanes. Row 1 holds the music / sfx
    // clips, row 2 the voice-over clips; overlapping clips of one row (different
    // model lanes) are stacked into sub-rows. The sound synth is a whole-timeline
    // property, so it only shows as a status chip on the voice-over row.
    inline void TimelineEditorTimelineControl::BuildAudioLanes(const EditTimeline& tl, double width)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        const double musicTop = AudioMusicTop();
        const double voiceTop = AudioVoiceTop();
        const double bottom = AudioLaneBottom();

        const auto laneBg = [&](double top)
        {
            s::Rectangle bg{};
            bg.Width(width);
            bg.Height(te::kTeAudioLaneHeight);
            bg.Fill(te::TeBrush(te::TeWithAlpha(m_theme.trackBackdrop, 255)));
            te::ctl::Canvas::SetTop(bg, top);
            AddDecorative(bg);
        };
        laneBg(musicTop);
        laneBg(voiceTop);
        s::Line close{};
        close.X1(0); close.Y1(bottom); close.X2(width); close.Y2(bottom);
        close.Stroke(te::TeBrush(m_theme.rulerLine));
        close.StrokeThickness(1);
        AddDecorative(close);

        const AudioTrack& audio = tl.audio;
        // Sub-row layout per row: the model lane (0..7) of a clip is stacked
        // when clips overlap; at most three sub-rows are drawn.
        int musicLanes = 0;
        int voiceLanes = 0;
        int musicCount = 0;
        int voiceCount = 0;
        for (const AudioClip& cl : audio.clips)
        {
            const bool voice = cl.kind == AudioClipKind::Voiceover;
            if (voice) { voiceLanes = (std::max)(voiceLanes, cl.lane + 1); ++voiceCount; }
            else { musicLanes = (std::max)(musicLanes, cl.lane + 1); ++musicCount; }
        }
        musicLanes = (std::min)(musicLanes, 3);
        voiceLanes = (std::min)(voiceLanes, 3);

        for (const AudioClip& cl : audio.clips)
        {
            const double x0 = TimeToX(cl.start100ns);
            const double x1 = TimeToX(cl.End100ns());
            if (x1 < 0 || x0 > width) continue;
            const bool voice = cl.kind == AudioClipKind::Voiceover;
            const int lanes = (std::max)(1, voice ? voiceLanes : musicLanes);
            const int sub = (std::min)(cl.lane, lanes - 1);
            const double inner = te::kTeAudioLaneHeight - 2.0;
            const double subH = inner / static_cast<double>(lanes);
            const double top = voice ? voiceTop : musicTop;
            const double y0 = top + 1.0 + static_cast<double>(sub) * subH;
            const double h = (std::max)(3.0, subH - 1.0);
            AudioHitRect hr{};
            hr.id = cl.id;
            hr.voiceover = voice;
            hr.start100ns = cl.start100ns;
            hr.duration100ns = cl.duration100ns;
            hr.x0 = x0; hr.x1 = x1; hr.y0 = y0; hr.y1 = y0 + h;
            m_audioHitRects.push_back(hr);

            std::wstring label;
            const AudioFileSource* src = audio.FindSource(cl.sourceId);
            std::string name = !cl.label.empty() ? cl.label : (src && !src->displayName.empty() ? src->displayName : cl.id);
            {
                const size_t slash = name.find_last_of("/\\");
                if (slash != std::string::npos) name = name.substr(slash + 1);
            }
            label = mortalsc::Utf8ToWide(name);
            if (label.size() > 4 && label.substr(label.size() - 4) == L".wav") label.resize(label.size() - 4);
            if (cl.muted) label += TrSource(L" (静音)");
            if (cl.locked) label += TrSource(L" [锁]");
            const te::wui::Color accentColor = voice ? m_theme.emeraldColor : (cl.kind == AudioClipKind::Sfx ? m_theme.amberColor : m_theme.cyanColor);
            m_canvas.Children().Append(BuildAudioClipVisual(cl, label, IsAudioSelected(cl.id), x0, x1, y0, h, accentColor));
        }

        const auto chip = [&](const std::wstring& text, double top, const te::med::Brush& accent, double left)
        {
            c::Border b{};
            b.Background(m_theme.card);
            b.BorderBrush(accent);
            b.BorderThickness(x::Thickness{ 1, 1, 1, 1 });
            b.CornerRadius(x::CornerRadius{ 4, 4, 4, 4 });
            b.Padding(x::Thickness{ 6, 0, 6, 0 });
            auto t = te::TeText(m_theme, text, 10, true, false);
            t.Foreground(m_theme.textPrimary);
            b.Child(t);
            b.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(b, left);
            te::ctl::Canvas::SetTop(b, top + (te::kTeAudioLaneHeight - 18.0) * 0.5);
            te::ctl::Canvas::SetZIndex(b, 30);
            m_canvas.Children().Append(b);
        };
        chip(TrSource(L"音乐/音效"), musicTop, m_theme.cyan, 6);
        chip(TrSource(L"旁白"), voiceTop, m_theme.emerald, 6);
        if (audio.synth.enabled)
        {
            chip(TrSource(L"合成音效 开"), voiceTop, m_theme.amber, 58);
        }
        if (musicCount == 0 && width > 260)
        {
            auto hint = te::TeText(m_theme, L"「属性 › 音频混音 › 导入音频」添加背景音乐 / 音效", 10, false, false);
            hint.Foreground(m_theme.textMuted);
            hint.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(hint, 78);
            te::ctl::Canvas::SetTop(hint, musicTop + 3.0);
            m_canvas.Children().Append(hint);
        }
        if (voiceCount == 0 && width > 260)
        {
            auto hint = te::TeText(m_theme, L"工具栏「旁白」在播放头补录解说（空格落轨，Esc 放弃）", 10, false, false);
            hint.Foreground(m_theme.textMuted);
            hint.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(hint, audio.synth.enabled ? 130.0 : 48.0);
            te::ctl::Canvas::SetTop(hint, voiceTop + 3.0);
            m_canvas.Children().Append(hint);
        }
    }

    inline te::xaml::UIElement TimelineEditorTimelineControl::BuildAudioClipVisual(
        const AudioClip& clip, const std::wstring& label, bool selected, double x0, double x1, double y0, double h,
        const te::wui::Color& accentColor)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        const double w = std::max(1.0, x1 - x0);
        c::Canvas card{};
        card.Width(w);
        card.Height(h);
        card.IsHitTestVisible(false);
        {
            te::med::RectangleGeometry geom{};
            geom.Rect(te::wf::Rect{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) });
            card.Clip(geom);
        }
        const te::med::SolidColorBrush accent = te::TeBrush(accentColor);
        s::Rectangle bg{};
        bg.Width(w);
        bg.Height(h);
        bg.RadiusX(3);
        bg.RadiusY(3);
        bg.Fill(te::TeBrush(te::TeWithAlpha(accentColor, clip.muted ? 28 : (selected ? 110 : 70))));
        bg.Stroke(accent);
        bg.StrokeThickness(selected ? 1.5 : 1);
        card.Children().Append(bg);
        // Fade handles: thin triangles are overkill; draw a lighter wedge bar.
        if (clip.fadeIn100ns > 0 || clip.fadeOut100ns > 0)
        {
            const double pxPer100 = w / static_cast<double>((std::max)(clip.duration100ns, 1LL));
            if (clip.fadeIn100ns > 0)
            {
                s::Rectangle fi{};
                fi.Width((std::min)(w, static_cast<double>(clip.fadeIn100ns) * pxPer100));
                fi.Height(2);
                fi.Fill(te::TeBrush(te::TeWithAlpha(accentColor, 200)));
                te::ctl::Canvas::SetTop(fi, h - 2.0);
                card.Children().Append(fi);
            }
            if (clip.fadeOut100ns > 0)
            {
                const double fw = (std::min)(w, static_cast<double>(clip.fadeOut100ns) * pxPer100);
                s::Rectangle fo{};
                fo.Width(fw);
                fo.Height(2);
                fo.Fill(te::TeBrush(te::TeWithAlpha(accentColor, 200)));
                te::ctl::Canvas::SetLeft(fo, w - fw);
                te::ctl::Canvas::SetTop(fo, h - 2.0);
                card.Children().Append(fo);
            }
        }
        if (w > 28 && h >= 9.0)
        {
            auto t = te::TeText(m_theme, label, 9.5, clip.muted, false);
            if (clip.muted) t.Foreground(m_theme.textMuted);
            t.IsHitTestVisible(false);
            t.Margin(x::Thickness{ 4, 0, 4, 0 });
            t.VerticalAlignment(x::VerticalAlignment::Center);
            t.TextTrimming(x::TextTrimming::CharacterEllipsis);
            t.Width(w - 2);
            card.Children().Append(t);
        }
        te::ctl::Canvas::SetLeft(card, x0);
        te::ctl::Canvas::SetTop(card, y0);
        return card;
    }

    inline te::xaml::UIElement TimelineEditorTimelineControl::BuildMotionClipVisual(
        MotionClipKind kind, bool isCamera, bool isSubtitle, const std::string& id, const std::wstring& label, bool automatic,
        bool selected, double x0, double x1, double y0, double h, int visualFamily)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        (void)id;
        const double w = std::max(1.0, x1 - x0);
        const bool zoomKind = !isCamera && !isSubtitle && kind == MotionClipKind::Zoom;
        c::Canvas card{};
        card.Width(w);
        card.Height(h);
        card.IsHitTestVisible(false);
        {
            te::med::RectangleGeometry geom{};
            geom.Rect(te::wf::Rect{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) });
            card.Clip(geom);
        }
        s::Rectangle bg{};
        bg.Width(w);
        bg.Height(h);
        bg.RadiusX(4);
        bg.RadiusY(4);
        // v0.12 visual lanes: privacy = violet, visual (B-Roll / sticker) = rose; v0.13 subtitle = blue.
        // v0.14 HTML motion overlays = teal.
        te::wui::Color accent;
        te::med::Brush strokeBrush{ nullptr };
        if (visualFamily == 0) { accent = te::TeArgb(255, 167, 139, 250); strokeBrush = te::TeBrush(accent); }
        else if (visualFamily == 1) { accent = te::TeArgb(255, 244, 114, 182); strokeBrush = te::TeBrush(accent); }
        else if (isSubtitle) { accent = te::TeArgb(255, 59, 130, 246); strokeBrush = te::TeBrush(accent); }
        else if (visualFamily == 2) { accent = te::TeArgb(255, 45, 212, 191); strokeBrush = te::TeBrush(accent); }
        else if (isCamera) { accent = te::TeArgb(255, 16, 185, 129); strokeBrush = m_theme.emerald; }
        else if (zoomKind) { accent = m_theme.cyanColor; strokeBrush = m_theme.cyan; }
        else { accent = m_theme.amberColor; strokeBrush = m_theme.amber; }
        bg.Fill(te::TeBrush(te::TeWithAlpha(accent, isSubtitle ? 132 : (automatic ? 64 : 112))));
        bg.Stroke(selected ? te::TeBrush(m_theme.playhead) : strokeBrush);
        bg.StrokeThickness(selected ? 1.6 : 1.0);
        card.Children().Append(bg);
        if (w > 36.0)
        {
            auto tb = te::TeText(m_theme, label, 10.5, false, false);
            tb.Foreground(m_theme.textPrimary);
            tb.MaxWidth(std::max(20.0, w - 10.0));
            tb.TextTrimming(x::TextTrimming::CharacterEllipsis);
            tb.IsHitTestVisible(false);
            te::ctl::Canvas::SetLeft(tb, 5);
            te::ctl::Canvas::SetTop(tb, std::max(0.0, (h - 14.0) * 0.5));
            card.Children().Append(tb);
        }
        // Edge handles (visual affordance for trim).
        if (w > 16.0)
        {
            const auto handle = [&](double left)
            {
                s::Rectangle hd{};
                hd.Width(2);
                hd.Height(std::max(4.0, h - 10.0));
                hd.RadiusX(1);
                hd.RadiusY(1);
                hd.Fill(selected ? te::TeBrush(m_theme.playhead) : strokeBrush);
                hd.IsHitTestVisible(false);
                te::ctl::Canvas::SetLeft(hd, left);
                te::ctl::Canvas::SetTop(hd, 5.0);
                card.Children().Append(hd);
            };
            handle(2.0);
            handle(w - 4.0);
        }
        te::ctl::Canvas::SetLeft(card, x0);
        te::ctl::Canvas::SetTop(card, y0);
        return card;
    }

    // -----------------------------------------------------------------------
    // v0.9 + v0.10 motion drag (move / trim / create). The live values are
    // reported through onMotionClipDrag/onCameraMotionDrag(false); final (true).
    // -----------------------------------------------------------------------

    inline void TimelineEditorTimelineControl::BeginMotionDrag(DragMode mode, int hitIndex, double x, bool visual, bool html)
    {
        if (html)
        {
            if (hitIndex < 0 || hitIndex >= static_cast<int>(m_htmlHitRects.size())) return;
            const HtmlHitRect& hr = m_htmlHitRects[static_cast<size_t>(hitIndex)];
            m_dragHtmlLane = true;
            m_dragHtmlTrack = hr.track;
            m_dragVisualLane = false;
            m_dragCameraLane = false;
            m_dragMotionId = hr.id;
            m_dragOrigStart = hr.start100ns;
            m_dragOrigDur = hr.duration100ns;
            m_dragLastStart = hr.start100ns;
            m_dragLastDur = hr.duration100ns;
            m_dragStartX = x;
            m_dragMoved = false;
            m_drag = mode;
            return;
        }
        if (visual)
        {
            if (hitIndex < 0 || hitIndex >= static_cast<int>(m_visualHitRects.size())) return;
            const VisualHitRect& hr = m_visualHitRects[static_cast<size_t>(hitIndex)];
            m_dragVisualLane = true;
            m_dragHtmlLane = false;
            m_dragCameraLane = false;
            m_dragSubtitleLane = false;
            m_dragVisualFamily = hr.family;
            m_dragVisualTrack = hr.track;
            m_dragMotionId = hr.id;
            m_dragOrigStart = hr.start100ns;
            m_dragOrigDur = hr.duration100ns;
            m_dragLastStart = hr.start100ns;
            m_dragLastDur = hr.duration100ns;
            m_dragStartX = x;
            m_dragMoved = false;
            m_drag = mode;
            return;
        }
        if (hitIndex < 0 || hitIndex >= static_cast<int>(m_motionHitRects.size())) return;
        const MotionHitRect& hr = m_motionHitRects[static_cast<size_t>(hitIndex)];
        m_dragVisualLane = false;
        m_dragHtmlLane = false;
        m_dragMotionKind = hr.kind;
        m_dragCameraLane = hr.isCamera;
        m_dragSubtitleLane = hr.isSubtitle;
        m_dragMotionId = hr.id;
        m_dragOrigStart = hr.start100ns;
        m_dragOrigDur = hr.duration100ns;
        m_dragLastStart = hr.start100ns;
        m_dragLastDur = hr.duration100ns;
        m_dragStartX = x;
        m_dragMoved = false;
        m_drag = mode;
    }

    inline void TimelineEditorTimelineControl::UpdateMotionDrag(double x)
    {
        if (!m_timeline) return;
        const int64_t total = m_timeline->Duration100ns();
        if (m_drag == DragMode::MotionCreate)
        {
            const int64_t t = Snap(SecTo100(te::TeClamp(XToSec(x), 0.0, std::max(0.0, DurationSec()))));
            if (std::abs(x - m_dragStartX) >= te::kTeMotionCreateDragPx) m_dragMoved = true;
            m_motionGhostB = m_dragMoved ? t : m_motionGhostA;
            UpdateMotionGhostVisual();
            return;
        }
        if (m_dragMotionId.empty() || m_dragOrigDur <= 0) return;
        const int64_t dt = SecTo100((x - m_dragStartX) / m_zoom);
        if (dt == 0 && !m_dragMoved) return;
        // Neighbour bounds of the same kind (sorted, non-overlapping).
        int64_t prevEnd = 0;
        int64_t nextStart = total > 0 ? total : INT64_MAX;
        bool passed = false;
        if (m_dragHtmlLane)
        {
            // v0.14: overlays on different tracks may overlap; only clips of
            // the same track bound the move / trim.
            for (const HtmlMotionClip& c : m_timeline->htmlMotion.overlays)
            {
                if (c.track != m_dragHtmlTrack) continue;
                if (c.id == m_dragMotionId) { passed = true; continue; }
                if (passed) { nextStart = std::min(nextStart, c.start100ns); break; }
                prevEnd = std::max(prevEnd, c.End100ns());
            }
        }
        else if (m_dragVisualLane)
        {
            // Visual clips may overlap across tracks, so only clips of the same
            // family on the same track bound the move / trim.
            const auto& v = m_timeline->visual;
            const auto scan = [&](const auto& clips, auto endOf)
            {
                for (const auto& c : clips)
                {
                    if (c.track != m_dragVisualTrack) continue;
                    if (c.id == m_dragMotionId) { passed = true; continue; }
                    if (passed) { nextStart = std::min(nextStart, c.start100ns); break; }
                    prevEnd = std::max(prevEnd, endOf(c));
                }
            };
            if (m_dragVisualFamily == VisualLaneFamily::Privacy)
            {
                if (v.FindBlurRegion(m_dragMotionId) != nullptr) scan(v.blurRegions, [](const BlurRegionClip& c) { return c.End100ns(); });
                else scan(v.spotlights, [](const SpotlightClip& c) { return c.End100ns(); });
            }
            else
            {
                if (v.FindOverlay(m_dragMotionId) != nullptr) scan(v.overlays, [](const OverlayVideoClip& c) { return c.End100ns(); });
                else scan(v.stickers, [](const StickerClip& c) { return c.End100ns(); });
            }
        }
        else if (m_dragSubtitleLane)
        {
            for (const auto& cue : m_timeline->subtitles.cues)
            {
                if (cue.id == m_dragMotionId) { passed = true; continue; }
                if (passed) { nextStart = std::min(nextStart, cue.start100ns); break; }
                prevEnd = std::max(prevEnd, cue.end100ns);
            }
        }
        else if (m_dragCameraLane)
        {
            for (const auto& cm : m_timeline->scene.cameraMotions)
            {
                if (cm.id == m_dragMotionId) { passed = true; continue; }
                if (passed) { nextStart = std::min(nextStart, cm.start100ns); break; }
                prevEnd = std::max(prevEnd, cm.End100ns());
            }
        }
        else if (m_dragMotionKind == MotionClipKind::Zoom)
        {
            for (const auto& z : m_timeline->motion.zooms)
            {
                if (z.id == m_dragMotionId) { passed = true; continue; }
                if (passed) { nextStart = std::min(nextStart, z.start100ns); break; }
                prevEnd = std::max(prevEnd, z.End100ns());
            }
        }
        else
        {
            for (const auto& c : m_timeline->motion.clips3d)
            {
                if (c.id == m_dragMotionId) { passed = true; continue; }
                if (passed) { nextStart = std::min(nextStart, c.start100ns); break; }
                prevEnd = std::max(prevEnd, c.End100ns());
            }
        }
        const int64_t minDur = (m_dragVisualLane || m_dragHtmlLane) ? te::TeSecTo100(te::kTeVisualMinClipSec)
            : (m_dragSubtitleLane ? kSubtitleMinCueDuration100ns
            : (m_dragCameraLane ? kCameraMotionMinDuration100ns : kMotionMinClipDuration100ns));
        const int64_t origEnd = m_dragOrigStart + m_dragOrigDur;
        int64_t start = m_dragOrigStart;
        int64_t dur = m_dragOrigDur;
        if (m_drag == DragMode::MotionMove)
        {
            start = Snap(m_dragOrigStart + dt);
            const int64_t maxStart = std::max(prevEnd, std::min(nextStart, total) - dur);
            start = std::clamp(start, prevEnd, maxStart);
        }
        else if (m_drag == DragMode::MotionTrimStart)
        {
            start = std::clamp(Snap(m_dragOrigStart + dt), prevEnd, std::max(prevEnd, origEnd - minDur));
            dur = origEnd - start;
        }
        else if (m_drag == DragMode::MotionTrimEnd)
        {
            const int64_t end = std::clamp(Snap(origEnd + dt), m_dragOrigStart + minDur, std::max(m_dragOrigStart + minDur, std::min(nextStart, total)));
            dur = end - m_dragOrigStart;
        }
        if (start == m_dragLastStart && dur == m_dragLastDur) return;
        m_dragMoved = true;
        m_dragLastStart = start;
        m_dragLastDur = dur;
        if (m_dragHtmlLane)
        {
            if (callbacks.onHtmlClipDrag) callbacks.onHtmlClipDrag(m_dragMotionId, start, dur, false);
        }
        else if (m_dragVisualLane)
        {
            if (callbacks.onVisualClipDrag) callbacks.onVisualClipDrag(m_dragVisualFamily, m_dragMotionId, start, dur, false);
        }
        else if (m_dragSubtitleLane)
        {
            if (callbacks.onSubtitleDrag) callbacks.onSubtitleDrag(m_dragMotionId, start, dur, false);
        }
        else if (m_dragCameraLane)
        {
            if (callbacks.onCameraMotionDrag) callbacks.onCameraMotionDrag(m_dragMotionId, start, dur, false);
        }
        else
        {
            if (callbacks.onMotionClipDrag) callbacks.onMotionClipDrag(m_dragMotionKind, m_dragMotionId, start, dur, false);
        }
    }

    inline void TimelineEditorTimelineControl::FinishMotionDrag(bool commit)
    {
        const DragMode mode = m_drag;
        m_drag = DragMode::None;
        if (mode == DragMode::MotionCreate)
        {
            m_motionGhostRect.Visibility(te::xaml::Visibility::Collapsed);
            const int64_t a = std::min(m_motionGhostA, m_motionGhostB);
            const int64_t b = std::max(m_motionGhostA, m_motionGhostB);
            const bool moved = m_dragMoved;
            const MotionClipKind kind = m_dragMotionKind;
            const bool isCam = m_dragCameraLane;
            const bool isVisual = m_dragVisualLane;
            const bool isHtml = m_dragHtmlLane;
            const int htmlTrack = m_dragHtmlTrack;
            const VisualLaneFamily vFamily = m_dragVisualFamily;
            const bool isSub = m_dragSubtitleLane;
            m_motionGhostA = m_motionGhostB = -1;
            m_dragMotionId.clear();
            m_dragCameraLane = false;
            m_dragVisualLane = false;
            m_dragSubtitleLane = false;
            m_dragHtmlLane = false;
            if (commit)
            {
                if (isHtml)
                {
                    if (callbacks.onHtmlLaneCreate)
                        callbacks.onHtmlLaneCreate(htmlTrack, std::max<int64_t>(0, a), moved ? std::max<int64_t>(0, b - a) : 0);
                }
                else if (isVisual)
                {
                    if (callbacks.onVisualLaneCreate)
                        callbacks.onVisualLaneCreate(vFamily, std::max<int64_t>(0, a), moved ? std::max<int64_t>(0, b - a) : 0);
                }
                else if (isSub)
                {
                    if (callbacks.onSubtitleLaneCreate)
                        callbacks.onSubtitleLaneCreate(std::max<int64_t>(0, a), moved ? std::max<int64_t>(0, b - a) : 0);
                }
                else if (isCam)
                {
                    if (callbacks.onCameraMotionLaneCreate)
                        callbacks.onCameraMotionLaneCreate(std::max<int64_t>(0, a), moved ? std::max<int64_t>(0, b - a) : 0);
                }
                else if (callbacks.onMotionLaneCreate)
                {
                    callbacks.onMotionLaneCreate(kind, std::max<int64_t>(0, a), moved ? std::max<int64_t>(0, b - a) : 0);
                }
            }
            return;
        }
        if (mode == DragMode::MotionMove || mode == DragMode::MotionTrimStart || mode == DragMode::MotionTrimEnd)
        {
            const MotionClipKind kind = m_dragMotionKind;
            const bool isCam = m_dragCameraLane;
            const bool isVisual = m_dragVisualLane;
            const bool isHtml = m_dragHtmlLane;
            const VisualLaneFamily vFamily = m_dragVisualFamily;
            const bool isSub = m_dragSubtitleLane;
            const std::string id = m_dragMotionId;
            const int64_t start = m_dragLastStart;
            const int64_t dur = m_dragLastDur;
            const bool moved = m_dragMoved;
            m_dragMotionId.clear();
            m_dragCameraLane = false;
            m_dragVisualLane = false;
            m_dragSubtitleLane = false;
            m_dragHtmlLane = false;
            if (commit && moved && !id.empty())
            {
                if (isHtml)
                {
                    if (callbacks.onHtmlClipDrag) callbacks.onHtmlClipDrag(id, start, dur, true);
                }
                else if (isVisual)
                {
                    if (callbacks.onVisualClipDrag) callbacks.onVisualClipDrag(vFamily, id, start, dur, true);
                }
                else if (isSub)
                {
                    if (callbacks.onSubtitleDrag) callbacks.onSubtitleDrag(id, start, dur, true);
                }
                else if (isCam)
                {
                    if (callbacks.onCameraMotionDrag) callbacks.onCameraMotionDrag(id, start, dur, true);
                }
                else
                {
                    if (callbacks.onMotionClipDrag) callbacks.onMotionClipDrag(kind, id, start, dur, true);
                }
            }
        }
    }

    inline void TimelineEditorTimelineControl::UpdateMotionGhostVisual()
    {
        if (!m_canvas || !m_motionGhostRect) return;
        if (m_drag != DragMode::MotionCreate || m_motionGhostA < 0 || m_motionGhostB < 0)
        {
            m_motionGhostRect.Visibility(te::xaml::Visibility::Collapsed);
            return;
        }
        const double top = m_dragHtmlLane
            ? HtmlLaneRowTop(m_dragHtmlTrack)
            : m_dragVisualLane
                ? VisualLaneRowTop(m_dragVisualFamily, m_dragVisualTrack)
                : m_dragSubtitleLane
                    ? MotionSubtitleLaneTop()
                : m_dragCameraLane
                    ? MotionCameraLaneTop()
                    : (m_dragMotionKind == MotionClipKind::Zoom ? MotionZoomLaneTop() : Motion3dLaneTop());
        const double xa = TimeToX(std::min(m_motionGhostA, m_motionGhostB));
        const double xb = TimeToX(std::max(m_motionGhostA, m_motionGhostB));
        m_motionGhostRect.Width(std::max(3.0, xb - xa));
        m_motionGhostRect.Height(te::kTeMotionLaneHeight - 2.0);
        te::ctl::Canvas::SetLeft(m_motionGhostRect, xa);
        te::ctl::Canvas::SetTop(m_motionGhostRect, top + 1.0);
        te::ctl::Canvas::SetZIndex(m_motionGhostRect, 46);
        m_motionGhostRect.Visibility(te::xaml::Visibility::Visible);
    }

    inline void TimelineEditorTimelineControl::UpdatePlayheadVisual()
    {
        if (!m_canvas) return;
        const double x = TimeToX(m_playhead100ns);
        m_playhead.Height(FullHeight() - 8.0);
        te::ctl::Canvas::SetLeft(m_playhead, x - 1.0);
        te::ctl::Canvas::SetTop(m_playhead, 8.0);
        te::ctl::Canvas::SetLeft(m_playheadHead, x);
        te::ctl::Canvas::SetTop(m_playheadHead, 0.0);
        te::ctl::Canvas::SetZIndex(m_playhead, 40);
        te::ctl::Canvas::SetZIndex(m_playheadHead, 41);
    }

    inline void TimelineEditorTimelineControl::UpdateHoverVisual(int64_t time100ns)
    {
        if (!m_canvas || !m_hoverLine || !m_hoverTag) return;
        if (time100ns < 0)
        {
            m_hoverLine.Visibility(te::xaml::Visibility::Collapsed);
            m_hoverTag.Visibility(te::xaml::Visibility::Collapsed);
            return;
        }
        const double x = TimeToX(time100ns);
        m_hoverLine.Height(FullHeight());
        te::ctl::Canvas::SetLeft(m_hoverLine, x);
        te::ctl::Canvas::SetTop(m_hoverLine, 0.0);
        te::ctl::Canvas::SetZIndex(m_hoverLine, 35);
        m_hoverLine.Visibility(te::xaml::Visibility::Visible);
        m_hoverTagText.Text(te::TeFormatTimecode(time100ns));
        m_hoverTag.Visibility(te::xaml::Visibility::Visible);
        double tagX = x + 8;
        if (tagX > m_width - 110) tagX = x - 108;
        te::ctl::Canvas::SetLeft(m_hoverTag, std::max(0.0, tagX));
        te::ctl::Canvas::SetTop(m_hoverTag, te::kTeRulerHeight - 20.0);
        te::ctl::Canvas::SetZIndex(m_hoverTag, 60);
    }

    inline void TimelineEditorTimelineControl::UpdateInspectionVisual()
    {
        if (!m_canvas || !m_inspectBand) return;
        if (m_inspectStart100ns < 0)
        {
            m_inspectBand.Visibility(te::xaml::Visibility::Collapsed);
            m_inspectStartLine.Visibility(te::xaml::Visibility::Collapsed);
            m_inspectEndLine.Visibility(te::xaml::Visibility::Collapsed);
            return;
        }
        const double h = FullHeight();
        const double x0 = TimeToX(m_inspectStart100ns);
        const double x1 = TimeToX(std::max(m_inspectEnd100ns, m_inspectStart100ns));
        const double w = std::max(2.0, x1 - x0);
        m_inspectBand.Height(h);
        te::ctl::Canvas::SetLeft(m_inspectBand, x0);
        te::ctl::Canvas::SetTop(m_inspectBand, 0.0);
        te::ctl::Canvas::SetZIndex(m_inspectBand, 33);
        te::ctl::Canvas::SetLeft(m_inspectStartLine, x0 - 1.0);
        te::ctl::Canvas::SetTop(m_inspectStartLine, 0.0);
        m_inspectStartLine.Height(h);
        te::ctl::Canvas::SetZIndex(m_inspectStartLine, 34);
        te::ctl::Canvas::SetLeft(m_inspectEndLine, x0 + w - 1.0);
        te::ctl::Canvas::SetTop(m_inspectEndLine, 0.0);
        m_inspectEndLine.Height(h);
        te::ctl::Canvas::SetZIndex(m_inspectEndLine, 34);
        m_inspectBand.Width(w);
        m_inspectBand.Visibility(te::xaml::Visibility::Visible);
        m_inspectStartLine.Visibility(te::xaml::Visibility::Visible);
        m_inspectEndLine.Visibility(te::xaml::Visibility::Visible);
    }

    inline void TimelineEditorTimelineControl::SetInspectionRange(int64_t start100ns, int64_t end100ns)
    {
        if (start100ns < 0) { ClearInspectionRange(); return; }
        if (end100ns < start100ns) std::swap(start100ns, end100ns);
        m_inspectStart100ns = start100ns;
        m_inspectEnd100ns = end100ns;
        UpdateInspectionVisual();
    }

    inline void TimelineEditorTimelineControl::ClearInspectionRange()
    {
        m_inspectStart100ns = -1;
        m_inspectEnd100ns = -1;
        UpdateInspectionVisual();
    }

    inline void TimelineEditorTimelineControl::UpdateGhostVisual()
    {
        if (!m_canvas) return;
        if (m_ghost100ns < 0)
        {
            m_ghostLine.Visibility(te::xaml::Visibility::Collapsed);
            m_ghostRect.Visibility(te::xaml::Visibility::Collapsed);
            return;
        }
        const double x = TimeToX(m_ghost100ns);
        const double durSec = static_cast<double>(m_ghostDur100ns) / static_cast<double>(te::kTeSec);
        const double w = std::max(3.0, durSec * m_zoom);
        m_ghostLine.X1(x); m_ghostLine.Y1(te::kTeRulerHeight - 4.0); m_ghostLine.X2(x); m_ghostLine.Y2(LanesBottom());
        m_ghostLine.Visibility(te::xaml::Visibility::Visible);
        te::ctl::Canvas::SetZIndex(m_ghostLine, 45);
        m_ghostRect.Width(std::min(w, std::max(1.0, m_width - x)));
        m_ghostRect.Height(m_trackHeight - 10.0);
        te::ctl::Canvas::SetLeft(m_ghostRect, x);
        te::ctl::Canvas::SetTop(m_ghostRect, te::kTeTrackTop + 5.0);
        te::ctl::Canvas::SetZIndex(m_ghostRect, 44);
        m_ghostRect.Visibility(te::xaml::Visibility::Visible);
    }

    inline void TimelineEditorTimelineControl::UpdateMergeBadge(double pointerX)
    {
        if (!m_mergeBadge) return;
        if (!m_canvas || pointerX < 0 || m_merges.empty() || !m_timeline)
        {
            m_mergeHoverIndex = -1;
            m_mergeBadge.Visibility(te::xaml::Visibility::Collapsed);
            return;
        }
        int found = -1;
        double best = te::kTeMergePx + 4.0;
        for (size_t i = 0; i < m_merges.size(); ++i)
        {
            const double x = TimeToX(m_merges[i].time100ns);
            if (x < 0 || x > m_width) continue;
            const double d = std::abs(x - pointerX);
            if (d < best)
            {
                best = d;
                found = static_cast<int>(i);
            }
        }
        m_mergeHoverIndex = found;
        if (found < 0)
        {
            m_mergeBadge.Visibility(te::xaml::Visibility::Collapsed);
            return;
        }
        const double x = TimeToX(m_merges[static_cast<size_t>(found)].time100ns);
        te::ctl::Canvas::SetLeft(m_mergeBadge, x - 13.0);
        te::ctl::Canvas::SetTop(m_mergeBadge, te::kTeTrackTop + m_trackHeight * 0.5 - 9.0);
        m_mergeBadge.Visibility(te::xaml::Visibility::Visible);
    }

    inline void TimelineEditorTimelineControl::UpdateScrollBar()
    {
        if (!m_scroll) return;
        m_updatingScroll = true;
        const double span = m_width / m_zoom;
        const double minScroll = -std::min(0.5, span * 0.1);
        const double maxScroll = std::max(minScroll, DurationSec() - span * 0.5);
        m_scroll.Minimum(0);
        m_scroll.Maximum(std::max(1.0, (maxScroll - minScroll) * m_zoom));
        m_scroll.ViewportSize(std::max(1.0, m_width));
        m_scroll.LargeChange(std::max(1.0, m_width * 0.8));
        m_scroll.Value(std::clamp((m_scrollSec - minScroll) * m_zoom, 0.0, m_scroll.Maximum()));
        m_updatingScroll = false;
    }
} // namespace mortalsc::ui
