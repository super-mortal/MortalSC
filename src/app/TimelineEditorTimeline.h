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
// ---------------------------------------------------------------------------

#include "TimelineEditorCommon.h"

#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Input.h>

#include <chrono>
#include <cstring>

namespace mortalsc::ui
{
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
    };

    class TimelineEditorTimelineControl
    {
    public:
        TimelineEditorTimelineControl() = default;
        TimelineEditorTimelineControl(const TimelineEditorTimelineControl&) = delete;
        TimelineEditorTimelineControl& operator=(const TimelineEditorTimelineControl&) = delete;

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
        void SetDragPayload(const TimelineEditorDragPayload* payload) noexcept { m_dragPayload = payload; }
        void Fit();
        void ZoomBy(double factor);
        void ScrollToPlayhead();
        void Refresh();

        double Zoom() const noexcept { return m_zoom; }
        double ScrollSec() const noexcept { return m_scrollSec; }
        int64_t Playhead() const noexcept { return m_playhead100ns; }
        double DurationSec() const noexcept;
        const std::vector<std::string>& Selection() const noexcept { return m_selection; }
        const std::vector<TimelineEditorMergeBoundary>& MergeBoundaries() const noexcept { return m_merges; }
        int64_t Snap(int64_t time100ns) const;
        double XToSec(double x) const noexcept { return m_scrollSec + x / m_zoom; }

        TimelineEditorTimelineCallbacks callbacks;

    private:
        enum class DragMode { None, Playhead, Pan };

        struct ClipHitRect
        {
            std::string clipId;
            int index = 0;
            double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
        };

        void Rebuild();
        void UpdatePlayheadVisual();
        void UpdateHoverVisual(int64_t time100ns);
        void UpdateGhostVisual();
        void UpdateMergeBadge(double pointerX);
        void UpdateScrollBar();
        void RaiseViewChanged();
        double SecToX(double sec) const noexcept { return (sec - m_scrollSec) * m_zoom; }
        double TimeToX(int64_t t) const noexcept { return SecToX(static_cast<double>(t) / static_cast<double>(te::kTeSec)); }
        int64_t SecTo100(double s) const noexcept { return static_cast<int64_t>(std::llround(s * static_cast<double>(te::kTeSec))); }
        int HitTestClip(double x, double y) const noexcept;
        bool IsSelected(const std::string& id) const;
        bool IsPointInTrack(double y) const noexcept;
        void ClampScroll();
        void AddDecorative(const te::xaml::UIElement& el);
        te::xaml::UIElement BuildClipVisual(const EditTimeline& tl, const EditClip& clip, int index,
            const EditMediaSource* source, double x0, double x1, double y0, double h);
        void BuildRuler(const EditTimeline& tl, double width);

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
        int m_mergeHoverIndex = -1;

        DragMode m_drag = DragMode::None;
        double m_lastPointerX = 0.0;
        bool m_captured = false;
        std::chrono::steady_clock::time_point m_lastRulerTap{};
        double m_lastRulerTapX = -1.0;
        bool m_lastTapValid = false;

        te::ctl::Grid m_root{ nullptr };
        te::ctl::Canvas m_canvas{ nullptr };
        te::shp::Rectangle m_hitBackdrop{ nullptr };
        te::shp::Rectangle m_playhead{ nullptr };
        te::shp::Polygon m_playheadHead{ nullptr };
        te::shp::Rectangle m_hoverLine{ nullptr };
        te::ctl::Border m_hoverTag{ nullptr };
        te::ctl::TextBlock m_hoverTagText{ nullptr };
        te::shp::Line m_ghostLine{ nullptr };
        te::shp::Rectangle m_ghostRect{ nullptr };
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
        m_canvas.Height(te::kTeTrackTop + m_trackHeight);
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
        c::ToolTipService::SetToolTip(m_mergeBadge, winrt::box_value(std::wstring(L"\u5408\u5E76\u6B64\u5904\u76F8\u90BB\u7684\u540C\u6E90\u7247\u6BB5")));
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

        m_canvas.SizeChanged([this](wf::IInspectable const&, x::SizeChangedEventArgs const& e)
        {
            m_width = std::max(1.0, static_cast<double>(e.NewSize().Width));
            m_hitBackdrop.Width(m_width);
            m_hitBackdrop.Height(te::kTeTrackTop + m_trackHeight);
            ClampScroll();
            Rebuild();
        });

        m_canvas.PointerPressed([this](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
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
            }
        });

        m_canvas.PointerMoved([this](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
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
            // Hover scrubbing: preview the hovered frame without moving the playhead.
            const bool inArea = pt.Position().Y < te::kTeRulerHeight || IsPointInTrack(pt.Position().Y);
            const int64_t hover = inArea ? SecTo100(te::TeClamp(XToSec(x), 0.0, std::max(0.0, DurationSec()))) : -1;
            if (hover != m_hover100ns)
            {
                m_hover100ns = hover;
                UpdateHoverVisual(hover);
                if (callbacks.onHoverTime) callbacks.onHoverTime(hover);
            }
            UpdateMergeBadge(hover >= 0 ? x : -1.0);
        });

        auto endDrag = [this](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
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
        m_canvas.PointerCaptureLost([this](wf::IInspectable const&, wf::IInspectable const&)
        {
            m_captured = false;
            m_drag = DragMode::None;
        });
        m_canvas.PointerExited([this](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            if (m_drag == DragMode::None && !m_captured)
            {
                m_hover100ns = -1;
                UpdateHoverVisual(-1);
                if (callbacks.onHoverTime) callbacks.onHoverTime(-1);
                UpdateMergeBadge(-1.0);
            }
        });

        m_canvas.PointerWheelChanged([this](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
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
        m_canvas.DragOver([this](wf::IInspectable const&, x::DragEventArgs const& e)
        {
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
        m_canvas.DragLeave([this](wf::IInspectable const&, x::DragEventArgs const& e)
        {
            SetInsertGhost(-1, 0);
            e.Handled(true);
        });
        m_canvas.Drop([this](wf::IInspectable const&, x::DragEventArgs const& e)
        {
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

        m_scroll.Scroll([this](wf::IInspectable const&, c::Primitives::ScrollEventArgs const&)
        {
            if (m_updatingScroll) return;
            const double span = m_width / m_zoom;
            const double minScroll = -std::min(0.5, span * 0.1);
            SetScrollSec(minScroll + m_scroll.Value() / m_zoom);
        });

        m_mergeBadge.PointerPressed([this](wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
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
        ClampScroll();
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
        m_mergeBadge.Visibility(te::xaml::Visibility::Collapsed);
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
        m_canvas.Height(te::kTeTrackTop + m_trackHeight);
        m_hitBackdrop.Height(te::kTeTrackTop + m_trackHeight);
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
            hair.X1(x); hair.Y1(te::kTeRulerHeight); hair.X2(x); hair.Y2(te::kTeTrackTop + m_trackHeight);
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
                std::wstring stateText = L"\u7F29\u7565\u56FE\u52A0\u8F7D\u4E2D\u2026";  // 缩略图加载中…
                if (vis && *vis)
                {
                    if ((*vis)->thumbState == te::TeCacheState::Failed) stateText = L"\u7F29\u7565\u56FE\u4E0D\u53EF\u7528";
                    else if ((*vis)->thumbState == te::TeCacheState::Cancelled) stateText = L"\u7F29\u7565\u56FE\u5DF2\u53D6\u6D88";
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
                std::wstring ws = (*vis)->waveState == te::TeCacheState::Failed ? L"\u97F3\u9891\u6CE2\u5F62\u4E0D\u53EF\u7528" : L"\u6CE2\u5F62\u52A0\u8F7D\u4E2D\u2026";
                if ((*vis)->waveState == te::TeCacheState::Cancelled) ws = L"\u6CE2\u5F62\u5DF2\u53D6\u6D88";
                auto wt = te::TeText(m_theme, ws, 9.5, true, false);
                wt.IsHitTestVisible(false);
                te::ctl::Canvas::SetLeft(wt, pad + 6);
                te::ctl::Canvas::SetTop(wt, waveTop + 1);
                card.Children().Append(wt);
            }
        }

        // Label row.
        std::wstring label;
        if (clip.kind == EditClipKind::Black) label = clip.label.empty() ? std::wstring(L"\u9ED1\u573A") : Utf8ToWide(clip.label);
        else if (clip.kind == EditClipKind::Freeze) label = clip.label.empty() ? std::wstring(L"\u5B9A\u683C") : Utf8ToWide(clip.label);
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
        m_canvas.Children().Clear();
        m_canvas.Children().Append(m_hitBackdrop);
        const double width = m_width;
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
        }
        // Overlay stack.
        m_canvas.Children().Append(m_hoverLine);
        m_canvas.Children().Append(m_ghostRect);
        m_canvas.Children().Append(m_ghostLine);
        m_canvas.Children().Append(m_playhead);
        m_canvas.Children().Append(m_playheadHead);
        m_canvas.Children().Append(m_mergeBadge);
        m_canvas.Children().Append(m_hoverTag);
        m_rebuilding = false;
        UpdatePlayheadVisual();
        UpdateHoverVisual(m_hover100ns);
        UpdateGhostVisual();
        UpdateScrollBar();
    }

    inline void TimelineEditorTimelineControl::UpdatePlayheadVisual()
    {
        if (!m_canvas) return;
        const double x = TimeToX(m_playhead100ns);
        m_playhead.Height(te::kTeTrackTop + m_trackHeight - 8.0);
        te::ctl::Canvas::SetLeft(m_playhead, x - 1.0);
        te::ctl::Canvas::SetTop(m_playhead, 8.0);
        te::ctl::Canvas::SetLeft(m_playheadHead, x);
        te::ctl::Canvas::SetTop(m_playheadHead, 0.0);
        te::ctl::Canvas::SetZIndex(m_playhead, 40);
        te::ctl::Canvas::SetZIndex(m_playheadHead, 41);
    }

    inline void TimelineEditorTimelineControl::UpdateHoverVisual(int64_t time100ns)
    {
        if (!m_canvas) return;
        if (time100ns < 0)
        {
            m_hoverLine.Visibility(te::xaml::Visibility::Collapsed);
            m_hoverTag.Visibility(te::xaml::Visibility::Collapsed);
            return;
        }
        const double x = TimeToX(time100ns);
        m_hoverLine.Height(te::kTeTrackTop + m_trackHeight);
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
        m_ghostLine.X1(x); m_ghostLine.Y1(te::kTeRulerHeight - 4.0); m_ghostLine.X2(x); m_ghostLine.Y2(te::kTeTrackTop + m_trackHeight);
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
