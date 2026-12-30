#pragma once

// ---------------------------------------------------------------------------
// v0.14 HTML motion editor UI (header-only, included at the bottom of
// TimelineEditorWindow.h like TimelineEditorVisualUi.h).
//
//   * Monitor overlay: click-to-select a template element (text / shape /
//     image slot / camera slot) of the selected clip, drag to move, corner
//     handles to scale, a stem handle to rotate. Every gesture is stored as a
//     MotionElementEdit on the clip (template untouched) through the live
//     edit funnel (ApplySceneLive / CommitSceneLive).
//   * Right inspector "HTML 动效 (v0.14)": template picker + add overlay /
//     insert transition, declared parameters as a form, element editing
//     (hide / colour / weight / image replacement / reset), camera slot,
//     audio, overlay timing, label.
//   * Timeline lane callbacks and the public automation API used by
//     --smoke-v14.
// ---------------------------------------------------------------------------

namespace mortalsc::ui
{
    // -----------------------------------------------------------------------
    // Monitor overlay for the selected HTML motion clip / element
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::BuildHtmlOverlays()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        namespace inp = te::inp;
        auto weak = weak_from_this();
        auto alive = m_alive;
        auto& ho = m_htmlOverlay;
        const te::wui::Color accent = te::TeArgb(255, 45, 212, 191);

        ho.canvas = c::Canvas{};
        ho.canvas.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        ho.canvas.VerticalAlignment(x::VerticalAlignment::Stretch);
        ho.canvas.Background(te::TeBrush(te::TeArgb(1, 0, 0, 0))); // transparent hit target
        ho.canvas.Visibility(x::Visibility::Collapsed);
        ho.canvas.IsHitTestVisible(false);
        ho.canvas.SizeChanged([weak, alive](te::wf::IInspectable const&, x::SizeChangedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->SetCanvasRectClip(self->m_htmlOverlay.canvas, e.NewSize().Width, e.NewSize().Height);
            self->UpdateHtmlOverlays();
        });

        // Faint outlines of every selectable element of the selected layer.
        ho.outlines = c::Canvas{};
        ho.outlines.IsHitTestVisible(false);
        ho.canvas.Children().Append(ho.outlines);

        ho.box = s::Rectangle{};
        ho.box.Fill(te::TeBrush(te::TeWithAlpha(accent, 40)));
        ho.box.Stroke(te::TeBrush(accent));
        ho.box.StrokeThickness(2.0);
        ho.box.IsHitTestVisible(false);
        ho.canvas.Children().Append(ho.box);

        for (int i = 0; i < 8; ++i)
        {
            ho.handles[i] = s::Rectangle{};
            ho.handles[i].Width(9.0);
            ho.handles[i].Height(9.0);
            ho.handles[i].RadiusX(2.0);
            ho.handles[i].RadiusY(2.0);
            ho.handles[i].Fill(te::TeBrush(te::TeArgb(255, 255, 255, 255)));
            ho.handles[i].Stroke(te::TeBrush(accent));
            ho.handles[i].StrokeThickness(1.5);
            ho.handles[i].IsHitTestVisible(false);
            ho.canvas.Children().Append(ho.handles[i]);
        }

        ho.rotStem = s::Line{};
        ho.rotStem.Stroke(te::TeBrush(accent));
        ho.rotStem.StrokeThickness(1.5);
        ho.rotStem.IsHitTestVisible(false);
        ho.canvas.Children().Append(ho.rotStem);
        ho.rotHandle = s::Rectangle{};
        ho.rotHandle.Width(12.0);
        ho.rotHandle.Height(12.0);
        ho.rotHandle.RadiusX(6.0);
        ho.rotHandle.RadiusY(6.0);
        ho.rotHandle.Fill(te::TeBrush(te::TeArgb(255, 255, 255, 255)));
        ho.rotHandle.Stroke(te::TeBrush(accent));
        ho.rotHandle.StrokeThickness(1.5);
        ho.rotHandle.IsHitTestVisible(false);
        ho.canvas.Children().Append(ho.rotHandle);

        ho.tagBg = c::Border{};
        ho.tagBg.Background(m_theme.card);
        ho.tagBg.BorderBrush(te::TeBrush(accent));
        ho.tagBg.BorderThickness(x::Thickness{ 1, 1, 1, 1 });
        ho.tagBg.CornerRadius(x::CornerRadius{ 4, 4, 4, 4 });
        ho.tagBg.Padding(x::Thickness{ 6, 1, 6, 1 });
        ho.tag = te::TeText(m_theme, L"", 10.0, false, false);
        ho.tag.Foreground(m_theme.textPrimary);
        ho.tagBg.Child(ho.tag);
        ho.tagBg.IsHitTestVisible(false);
        c::Canvas::SetZIndex(ho.tagBg, 40);
        ho.canvas.Children().Append(ho.tagBg);

        // The selected clip's layer of the latest rendered frame.
        const auto layerOf = [this]() -> const HtmlMotionLayerLayout*
        {
            if (!m_timeline || m_htmlSelId.empty()) return nullptr;
            for (const HtmlMotionLayerLayout& l : m_lastFrameHtmlLayers)
            {
                if (l.clipId == m_htmlSelId) return &l;
            }
            return nullptr;
        };
        // Canvas-normalized element box -> overlay DIPs (false when hidden / off-screen).
        const auto elementDip = [this, layerOf](const std::string& elementId, te_scene::OverlayRectDip& out) -> bool
        {
            const HtmlMotionLayerLayout* layer = layerOf();
            if (!layer) return false;
            const double bw = m_monitorFrameW;
            const double bh = m_monitorFrameH;
            if (!(bw > 4.0) || !(bh > 4.0)) return false;
            for (const HtmlMotionElementBox& e : layer->elements)
            {
                if (e.id != elementId || e.hidden) continue;
                out = te_scene::NormToBoardDip(NormalizedRect2D{ e.x, e.y, e.w, e.h }, bw, bh);
                return out.valid && out.width >= 1.0 && out.height >= 1.0;
            }
            return false;
        };

        ho.canvas.PointerPressed([weak, alive, layerOf, elementDip](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (self->m_exportState == ExportState::Running) return;
            if (!self->m_timeline || self->m_htmlSelId.empty()) return;
            const HtmlMotionClipData* data = te_html_ui::DataOf(*self->m_timeline, self->m_htmlSelId);
            const HtmlMotionLayerLayout* layer = layerOf();
            if (!data || !layer) return;
            const auto pt = e.GetCurrentPoint(self->m_htmlOverlay.canvas);
            if (!pt.Properties().IsLeftButtonPressed()) return;
            const double px = pt.Position().X;
            const double py = pt.Position().Y;

            // 1. Rotate stem / corner handles of the selected element.
            te_scene::OverlayRectDip box{};
            if (!self->m_htmlSelElementId.empty() && elementDip(self->m_htmlSelElementId, box))
            {
                const double cx = (box.left + box.Right()) * 0.5;
                const double cy = (box.top + box.Bottom()) * 0.5;
                const double stemTop = box.top - 22.0;
                if (std::abs(px - cx) <= 9.0 && std::abs(py - stemTop) <= 9.0)
                {
                    self->BeginHtmlElementDrag(CropDragHandle::None, self->m_htmlSelElementId, *data, box, px, py);
                    try { self->m_htmlOverlay.canvas.CapturePointer(e.Pointer()); } catch (...) {}
                    e.Handled(true);
                    return;
                }
                const CropDragHandle h = te_scene::HitTestCropHandle(px, py, box, 12.0);
                if (h != CropDragHandle::None)
                {
                    self->BeginHtmlElementDrag(h, self->m_htmlSelElementId, *data, box, px, py);
                    try { self->m_htmlOverlay.canvas.CapturePointer(e.Pointer()); } catch (...) {}
                    e.Handled(true);
                    return;
                }
            }
            // 2. Click on an element: top-most (last in document order) first.
            for (size_t i = layer->elements.size(); i-- > 0;)
            {
                const HtmlMotionElementBox& el = layer->elements[i];
                if (el.hidden || el.w <= 0.0 || el.h <= 0.0) continue;
                te_scene::OverlayRectDip eb{};
                if (!elementDip(el.id, eb)) continue;
                if (px >= eb.left && px <= eb.Right() && py >= eb.top && py <= eb.Bottom())
                {
                    self->SelectHtmlElement(el.id);
                    if (self->m_htmlSelElementId == el.id)
                    {
                        self->BeginHtmlElementDrag(CropDragHandle::Move, el.id, *data, eb, px, py);
                        try { self->m_htmlOverlay.canvas.CapturePointer(e.Pointer()); } catch (...) {}
                    }
                    e.Handled(true);
                    return;
                }
            }
            // 3. Empty layer area: keep the clip selected, drop the element selection.
            if (!self->m_htmlSelElementId.empty()) self->SelectHtmlElement(std::string());
            e.Handled(true);
        });

        ho.canvas.PointerMoved([weak, alive](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (!self->m_htmlDragging || !self->m_timeline || self->m_htmlSelId.empty() || self->m_htmlSelElementId.empty()) return;
            const double bw = self->m_monitorFrameW;
            const double bh = self->m_monitorFrameH;
            if (!(bw > 4.0) || !(bh > 4.0)) return;
            const auto pos = e.GetCurrentPoint(self->m_htmlOverlay.canvas).Position();
            const MotionElementEdit& start = self->m_htmlDragStartEdit;
            MotionElementEdit edit = start;
            switch (self->m_htmlDragHandle)
            {
            case CropDragHandle::None:
            {
                // Rotate around the start box centre.
                const double a = te_html_ui::PointAngleDeg(self->m_htmlDragCentreX, self->m_htmlDragCentreY, pos.X, pos.Y);
                edit = te_html_ui::RotateElement(start, te_html_ui::AngleDeltaDeg(self->m_htmlDragAngleDeg, a));
                break;
            }
            case CropDragHandle::Move:
                edit = te_html_ui::MoveElement(start, (pos.X - self->m_htmlDragStartX) / bw, (pos.Y - self->m_htmlDragStartY) / bh);
                break;
            default:
            {
                // Scale: pointer distance to the opposite edge / centre over the start distance.
                const te_scene::OverlayRectDip& b = self->m_htmlDragBox;
                const bool left = self->m_htmlDragHandle == CropDragHandle::Left || self->m_htmlDragHandle == CropDragHandle::TopLeft
                    || self->m_htmlDragHandle == CropDragHandle::BottomLeft;
                const bool right = self->m_htmlDragHandle == CropDragHandle::Right || self->m_htmlDragHandle == CropDragHandle::TopRight
                    || self->m_htmlDragHandle == CropDragHandle::BottomRight;
                const bool top = self->m_htmlDragHandle == CropDragHandle::Top || self->m_htmlDragHandle == CropDragHandle::TopLeft
                    || self->m_htmlDragHandle == CropDragHandle::TopRight;
                const bool bottom = self->m_htmlDragHandle == CropDragHandle::Bottom || self->m_htmlDragHandle == CropDragHandle::BottomLeft
                    || self->m_htmlDragHandle == CropDragHandle::BottomRight;
                double ratio = 1.0;
                if ((left || right) && (top || bottom))
                {
                    const double cx = (b.left + b.Right()) * 0.5;
                    const double cy = (b.top + b.Bottom()) * 0.5;
                    const double d0 = std::hypot(self->m_htmlDragStartX - cx, self->m_htmlDragStartY - cy);
                    const double d1 = std::hypot(pos.X - cx, pos.Y - cy);
                    ratio = d0 > 1.0 ? d1 / d0 : 1.0;
                }
                else if (left || right)
                {
                    const double opp = left ? b.Right() : b.left;
                    const double d0 = std::abs(self->m_htmlDragStartX - opp);
                    const double d1 = std::abs(pos.X - opp);
                    ratio = d0 > 1.0 ? d1 / d0 : 1.0;
                }
                else
                {
                    const double opp = top ? b.Bottom() : b.top;
                    const double d0 = std::abs(self->m_htmlDragStartY - opp);
                    const double d1 = std::abs(pos.Y - opp);
                    ratio = d0 > 1.0 ? d1 / d0 : 1.0;
                }
                edit = te_html_ui::ScaleElement(start, ratio);
                break;
            }
            }
            self->SetHtmlElementEditLive(self->m_htmlSelElementId, edit, TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u5143\u7D20"));   // 已调整动效元素
            e.Handled(true);
        });

        auto endDrag = [weak, alive](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (!self->m_htmlDragging) return;
            self->m_htmlDragging = false;
            self->m_htmlDragHandle = CropDragHandle::None;
            try { self->m_htmlOverlay.canvas.ReleasePointerCapture(e.Pointer()); } catch (...) {}
            self->CommitHtmlLive();
            e.Handled(true);
        };
        ho.canvas.PointerReleased(endDrag);
        ho.canvas.PointerCanceled(endDrag);
        ho.canvas.PointerCaptureLost([weak, alive](te::wf::IInspectable const&, te::wf::IInspectable const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (self->m_htmlDragging)
            {
                self->m_htmlDragging = false;
                self->m_htmlDragHandle = CropDragHandle::None;
                self->CommitHtmlLive();
            }
        });
    }

    inline void TimelineEditorWindow::BeginHtmlElementDrag(
        CropDragHandle handle, const std::string& elementId, const HtmlMotionClipData& data,
        const te_scene::OverlayRectDip& box, double px, double py) noexcept
    {
        m_htmlDragging = true;
        m_htmlDragHandle = handle;
        m_htmlDragElementId = elementId;
        m_htmlDragStartEdit = te_html_ui::EditOf(data, elementId);
        m_htmlDragBox = box;
        m_htmlDragStartX = px;
        m_htmlDragStartY = py;
        m_htmlDragCentreX = (box.left + box.Right()) * 0.5;
        m_htmlDragCentreY = (box.top + box.Bottom()) * 0.5;
        m_htmlDragAngleDeg = te_html_ui::PointAngleDeg(m_htmlDragCentreX, m_htmlDragCentreY, px, py);
    }

    inline void TimelineEditorWindow::UpdateHtmlOverlays()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        auto& ho = m_htmlOverlay;
        if (!ho.canvas || m_closed || m_closingStarted) return;
        const double bw = m_monitorFrameW;
        const double bh = m_monitorFrameH;
        const HtmlMotionLayerLayout* layer = nullptr;
        if (m_timeline && !m_htmlSelId.empty() && bw > 4.0 && bh > 4.0 && m_exportState != ExportState::Running
            && te_html_ui::ClipExists(*m_timeline, m_htmlSelId))
        {
            for (const HtmlMotionLayerLayout& l : m_lastFrameHtmlLayers)
            {
                if (l.clipId == m_htmlSelId) { layer = &l; break; }
            }
        }
        const bool show = layer != nullptr;
        ho.canvas.Visibility(show ? x::Visibility::Visible : x::Visibility::Collapsed);
        ho.canvas.IsHitTestVisible(show);
        if (!show)
        {
            if (m_htmlDragging)
            {
                m_htmlDragging = false;
                m_htmlDragHandle = CropDragHandle::None;
            }
            if (ho.outlines && m_htmlOutlineEpoch != 0)
            {
                ho.outlines.Children().Clear();
                m_htmlOutlineEpoch = 0;
            }
            return;
        }
        {
            const double aw = ho.canvas.ActualWidth();
            const double ah = ho.canvas.ActualHeight();
            SetCanvasRectClip(ho.canvas, aw > 0.5 ? aw : bw, ah > 0.5 ? ah : bh);
        }
        const te::wui::Color accent = te::TeArgb(255, 45, 212, 191);
        const te::wui::Color soft = te::TeArgb(140, 45, 212, 191);

        // Element outlines follow the rendered frame; rebuilt when the frame /
        // selection changed (the preview frame carries the transformed boxes).
        const uint64_t epoch = m_shownEpoch;
        if (ho.outlines && (epoch != m_htmlOutlineEpoch || layer->clipId != m_htmlOutlineClip || m_htmlSelElementId != m_htmlOutlineSel))
        {
            m_htmlOutlineEpoch = epoch;
            m_htmlOutlineClip = layer->clipId;
            m_htmlOutlineSel = m_htmlSelElementId;
            ho.outlines.Children().Clear();
            for (const HtmlMotionElementBox& el : layer->elements)
            {
                if (el.hidden || el.id == m_htmlSelElementId || el.w <= 0.0 || el.h <= 0.0) continue;
                s::Rectangle r{};
                r.Width(std::max(1.0, el.w * bw));
                r.Height(std::max(1.0, el.h * bh));
                r.Fill(te::TeBrush(te::TeWithAlpha(soft, m_htmlDragging ? 0 : 18)));
                r.Stroke(te::TeBrush(te::TeWithAlpha(soft, m_htmlDragging ? 60 : 150)));
                r.StrokeThickness(1.0);
                r.RadiusX(2.0);
                r.RadiusY(2.0);
                r.IsHitTestVisible(false);
                c::Canvas::SetLeft(r, el.x * bw);
                c::Canvas::SetTop(r, el.y * bh);
                ho.outlines.Children().Append(r);
            }
        }

        // Selected element box + handles + rotate stem + tag.
        te_scene::OverlayRectDip box{};
        bool has = false;
        if (!m_htmlSelElementId.empty())
        {
            for (const HtmlMotionElementBox& el : layer->elements)
            {
                if (el.id != m_htmlSelElementId || el.hidden) continue;
                box = te_scene::NormToBoardDip(NormalizedRect2D{ el.x, el.y, el.w, el.h }, bw, bh);
                has = box.valid && box.width >= 1.0 && box.height >= 1.0;
                break;
            }
        }
        const auto setVis = [](const x::UIElement& el, bool on)
        {
            if (el) el.Visibility(on ? x::Visibility::Visible : x::Visibility::Collapsed);
        };
        if (!has)
        {
            setVis(ho.box, false);
            for (int i = 0; i < 8; ++i) setVis(ho.handles[i], false);
            setVis(ho.rotStem, false);
            setVis(ho.rotHandle, false);
            setVis(ho.tagBg, false);
            return;
        }
        const double l = box.left;
        const double t = box.top;
        const double r = box.Right();
        const double b = box.Bottom();
        ho.box.Width(std::max(1.0, box.width));
        ho.box.Height(std::max(1.0, box.height));
        c::Canvas::SetLeft(ho.box, l);
        c::Canvas::SetTop(ho.box, t);
        setVis(ho.box, true);
        const double hx[8] = { l, r, l, r, (l + r) * 0.5, (l + r) * 0.5, l, r };
        const double hy[8] = { t, t, b, b, t, b, (t + b) * 0.5, (t + b) * 0.5 };
        for (int i = 0; i < 8; ++i)
        {
            c::Canvas::SetLeft(ho.handles[i], hx[i] - 4.5);
            c::Canvas::SetTop(ho.handles[i], hy[i] - 4.5);
            setVis(ho.handles[i], true);
        }
        const double cx = (l + r) * 0.5;
        ho.rotStem.X1(cx); ho.rotStem.Y1(t); ho.rotStem.X2(cx); ho.rotStem.Y2(t - 16.0);
        setVis(ho.rotStem, true);
        c::Canvas::SetLeft(ho.rotHandle, cx - 6.0);
        c::Canvas::SetTop(ho.rotHandle, t - 28.0);
        setVis(ho.rotHandle, true);
        if (ho.tag)
        {
            const HtmlMotionTemplateInfo* tpl = te_html_ui::TemplateInfoOf(*m_timeline, m_htmlSelId);
            std::wstring text = tpl ? te_html_ui::ElementLabel(*tpl, m_htmlSelElementId) : mortalsc::Utf8ToWide(m_htmlSelElementId);
            ho.tag.Text(winrt::hstring(text));
            const double tagH = 20.0;
            double tagTop = t + 4.0;
            double tagLeft = r + 6.0;
            if (tagLeft + 120.0 > bw) tagLeft = std::max(0.0, l - 120.0);
            if (tagLeft < l && t - tagH - 2.0 >= 0.0) tagTop = t - tagH - 2.0;
            c::Canvas::SetLeft(ho.tagBg, tagLeft);
            c::Canvas::SetTop(ho.tagBg, tagTop);
            setVis(ho.tagBg, true);
        }
    }

    inline void TimelineEditorWindow::SelectHtmlElement(const std::string& elementId)
    {
        if (m_htmlSelElementId == elementId) return;
        m_htmlSelElementId = elementId;
        UpdateInspector();
        UpdateHtmlOverlays();
    }

    // -----------------------------------------------------------------------
    // Live edits (debounced through the same timer as the v0.10 scene edits)
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::ApplyHtmlLive(Result<EditTimeline> next, const std::string& status)
    {
        if (!next.Ok())
        {
            if (!status.empty() && !next.error.message.empty()) SetStatus(status + TrS("\u5931\u8D25\uFF1A") + next.error.message);   // 失败：
            return;
        }
        ApplySceneLive(std::move(next.value), status);
        UpdateHtmlOverlays();
    }

    inline void TimelineEditorWindow::CommitHtmlLive()
    {
        CommitSceneLive();
        UpdateHtmlInspector();
    }

    inline void TimelineEditorWindow::SetHtmlElementEditLive(const std::string& elementId, const MotionElementEdit& edit, const std::string& status)
    {
        if (!m_timeline || m_htmlSelId.empty()) return;
        ApplyHtmlLive(te_html_ui::WithElementEdit(*m_timeline, m_htmlSelId, elementId, edit), status);
    }

    // -----------------------------------------------------------------------
    // Timeline lane callbacks
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::OnHtmlClipClicked(const std::string& id, bool ctrl)
    {
        if (ctrl && m_htmlSelId == id)
        {
            ClearHtmlSelection();
        }
        else
        {
            SelectHtmlClip(id);
        }
    }

    inline void TimelineEditorWindow::OnHtmlLaneCreate(int track, int64_t start100ns, int64_t duration100ns)
    {
        (void)track;
        const std::string templateId = SelectedTemplateIdForAdd();
        const HtmlMotionTemplateInfo* info = FindHtmlMotionTemplate(templateId);
        const double templateSec = info ? info->defaultDurationSec : kHtmlMotionDefaultDurationSec;
        const double durSec = duration100ns > 0 ? te::Te100ToSec(duration100ns) : te_html_ui::DefaultDurationSec(Duration100ns(), start100ns, templateSec);
        AddHtmlOverlayAt(start100ns, durSec, templateId, nullptr, track);
    }

    inline void TimelineEditorWindow::OnHtmlClipDrag(const std::string& id, int64_t start100ns, int64_t duration100ns, bool final)
    {
        if (!m_timeline) return;
        Result<EditTimeline> r = te_html_ui::WithTiming(*m_timeline, id, start100ns, duration100ns);
        if (!r.Ok()) return;
        if (final)
        {
            ApplyHtmlLive(std::move(r), TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u65F6\u673A"));   // 已调整动效时机
            CommitHtmlLive();
        }
        else
        {
            ApplyHtmlLive(std::move(r), TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u65F6\u673A"));
        }
    }

    // -----------------------------------------------------------------------
    // Selection
    // -----------------------------------------------------------------------

    inline bool TimelineEditorWindow::SelectHtmlClip(const std::string& id)
    {
        if (!m_timeline || !te_html_ui::ClipExists(*m_timeline, id)) return false;
        m_htmlSelId = id;
        m_pendingHtmlSelId.clear();
        // A newly selected clip starts with no element selected.
        m_htmlSelElementId.clear();
        m_htmlDragging = false;
        m_htmlDragHandle = CropDragHandle::None;
        m_motionSel.Clear();
        m_3dKeyframeIndex = 0;
        m_camMotionSelId.clear();
        m_pendingSelection.clear();
        if (!m_selection.empty())
        {
            m_selection.clear();
            m_timelineCtl.SetSelection({});
        }
        m_timelineCtl.SetMotionSelection(MotionClipKind::Zoom, std::string());
        m_timelineCtl.SetCameraMotionSelection(std::string());
        if (!m_audioSelId.empty()) ClearAudioSelection();
        if (!m_visualSelId.empty()) ClearVisualSelection();
        // v0.13: exclusive with the subtitle cue selection as well.
        if (!m_subSelId.empty()) ClearSubtitleSelection();
        m_timelineCtl.SetHtmlSelection(id);
        const int64_t start = te_html_ui::StartOf(*m_timeline, id);
        const int64_t end = start + te_html_ui::DurationOf(*m_timeline, id);
        if (m_playhead100ns < start || m_playhead100ns >= end) SetPlayhead100ns(start);
        UpdateInspector();
        UpdateToolbarState();
        UpdateSceneOverlays();
        return true;
    }

    inline void TimelineEditorWindow::ClearHtmlSelection()
    {
        if (m_htmlSelId.empty()) return;
        m_htmlSelId.clear();
        m_htmlSelElementId.clear();
        m_htmlDragging = false;
        m_htmlDragHandle = CropDragHandle::None;
        m_timelineCtl.SetHtmlSelection(std::string());
        UpdateInspector();
        UpdateToolbarState();
        UpdateSceneOverlays();
    }

    // -----------------------------------------------------------------------
    // Add / remove / track
    // -----------------------------------------------------------------------

    // Timing for a new overlay at `start`: inside the timeline, at most
    // `maxSec` (template cap), at least kTeVisualMinClipSec.
    inline bool TimelineEditorWindow::AddHtmlOverlayTiming(int64_t start100ns, double durationSec, double maxSec, int64_t* outStart, int64_t* outDur) const noexcept
    {
        const int64_t total = Duration100ns();
        const int64_t minDur = te::TeSecTo100(te::kTeVisualMinClipSec);
        const int64_t maxDur = te_motion::SecTo100(maxSec > 0.0 ? maxSec : 60.0);
        int64_t dur = te_motion::SecTo100(durationSec);
        if (dur < minDur) dur = minDur;
        if (dur > maxDur) dur = maxDur;
        int64_t start = (std::max)(int64_t{ 0 }, start100ns);
        if (total > 0)
        {
            if (total < minDur) return false;
            if (start > total - minDur) start = total - minDur;
            if (start + dur > total) dur = total - start;
        }
        if (outStart) *outStart = start;
        if (outDur) *outDur = dur;
        return true;
    }

    inline int TimelineEditorWindow::FreeHtmlTrackFor(int64_t start100ns, int64_t end100ns, const std::string& excludeId) const noexcept
    {
        std::vector<std::vector<std::pair<int64_t, int64_t>>> placed(static_cast<size_t>(kHtmlMotionMaxOverlayTracks));
        if (m_timeline)
        {
            for (const HtmlMotionClip& c : m_timeline->htmlMotion.overlays)
            {
                if (c.id == excludeId) continue;
                placed[static_cast<size_t>(std::clamp(c.track, 0, kHtmlMotionMaxOverlayTracks - 1))].emplace_back(c.start100ns, c.End100ns());
            }
        }
        return AssignLowestFreeTrack(start100ns, end100ns, placed);
    }

    inline std::string TimelineEditorWindow::SelectedTemplateIdForAdd() const
    {
        int index = 0;
        if (m_htmlUi.templateCombo)
        {
            index = m_htmlUi.templateCombo.SelectedIndex();
            if (index < 0) index = 0;
        }
        const auto& list = HtmlMotionTemplates();
        if (static_cast<size_t>(index) >= list.size()) index = 0;
        return ToString(list[static_cast<size_t>(index)].id);
    }

    inline bool TimelineEditorWindow::AddHtmlOverlayAt(int64_t start100ns, double durationSec, const std::string& templateId, std::string* outId, int track)
    {
        if (!m_timeline) return false;
        const HtmlMotionTemplateInfo* info = FindHtmlMotionTemplate(templateId);
        if (!info)
        {
            SetStatus(TrS("\u672A\u77E5\u7684 HTML \u52A8\u6548\u6A21\u677F\uFF1A") + templateId);   // 未知的 HTML 动效模板：
            return false;
        }
        int64_t start = 0;
        int64_t dur = 0;
        if (!AddHtmlOverlayTiming(start100ns, durationSec, info->maxDurationSec, &start, &dur))
        {
            SetStatus(TrS("\u65F6\u95F4\u7EBF\u592A\u77ED\uFF0C\u65E0\u6CD5\u65B0\u5EFA HTML \u52A8\u6548\u53E0\u52A0"));   // 时间线太短，无法新建 HTML 动效叠加
            return false;
        }
        HtmlMotionClip c{};
        c.id = MakeUniqueHtmlMotionClipId(*m_timeline);
        c.start100ns = start;
        c.duration100ns = dur;
        c.track = track >= 0 ? std::clamp(track, 0, kHtmlMotionMaxOverlayTracks - 1) : FreeHtmlTrackFor(start, start + dur, std::string());
        c.data = MakeHtmlMotionClipData(info->id);
        c.label = info->name;
        const std::string id = c.id;
        auto r = AddHtmlMotionOverlay(*m_timeline, std::move(c));
        if (!r.Ok())
        {
            SetStatus(TrS("\u65B0\u5EFA HTML \u52A8\u6548\u53E0\u52A0\u5931\u8D25\uFF1A") + r.error.message);   // 新建 HTML 动效叠加失败：
            return false;
        }
        m_pendingHtmlSelId = id;
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("\u5DF2\u65B0\u5EFA HTML \u52A8\u6548\u53E0\u52A0"));   // 已新建 HTML 动效叠加
        if (outId) *outId = id;
        return true;
    }

    inline bool TimelineEditorWindow::InsertHtmlTransitionAt(int64_t at100ns, double durationSec, const std::string& templateId, std::string* outId)
    {
        if (!m_timeline) return false;
        const HtmlMotionTemplateInfo* info = FindHtmlMotionTemplate(templateId);
        if (!info)
        {
            SetStatus(TrS("\u672A\u77E5\u7684 HTML \u52A8\u6548\u6A21\u677F\uFF1A") + templateId);
            return false;
        }
        const int64_t total = Duration100ns();
        int64_t at = std::clamp<int64_t>(at100ns, 0, std::max<int64_t>(0, total));
        // Snap to a clip boundary when within 6 px of one (same feel as drops).
        const double px6 = static_cast<double>(te::TeSecTo100(6.0 / std::max(1.0, m_timelineCtl.Zoom())));
        for (const EditClip& c : m_timeline->clips)
        {
            const int64_t boundary = c.timelineStart100ns;
            if (std::abs(boundary - at) <= px6) { at = boundary; break; }
        }
        int64_t dur = te_motion::SecTo100(durationSec > 0.0 ? durationSec : info->defaultDurationSec);
        dur = std::clamp<int64_t>(dur, te::TeSecTo100(te::kTeVisualMinClipSec), te_motion::SecTo100(info->maxDurationSec));
        HtmlMotionClipData data = MakeHtmlMotionClipData(info->id);
        auto r = InsertHtmlMotionTransition(*m_timeline, info->id, at, dur, data);
        if (!r.Ok())
        {
            SetStatus(TrS("\u63D2\u5165\u7AE0\u8282\u8F6C\u573A\u5931\u8D25\uFF1A") + r.error.message);   // 插入章节转场失败：
            return false;
        }
        const EditClip* inserted = te_html_ui::FindTransitionAt(r.value, at);
        const std::string id = inserted ? inserted->id : std::string();
        m_pendingHtmlSelId = id;
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("\u5DF2\u63D2\u5165\u7AE0\u8282\u8F6C\u573A\uFF08\u540E\u7EED\u7247\u6BB5\u5DF2\u987A\u5EF6\uFF09"));   // 已插入章节转场（后续片段已顺延）
        if (outId) *outId = id;
        return !id.empty();
    }

    inline bool TimelineEditorWindow::RemoveHtmlClipSelected()
    {
        if (!m_timeline || m_htmlSelId.empty()) return false;
        const std::string id = m_htmlSelId;
        Result<EditTimeline> r = te_html_ui::IsTransition(*m_timeline, id)
            ? RippleDeleteClip(*m_timeline, id)
            : RemoveHtmlMotionOverlay(*m_timeline, id);
        if (!r.Ok())
        {
            SetStatus(TrS("\u5220\u9664 HTML \u52A8\u6548\u5931\u8D25\uFF1A") + r.error.message);   // 删除 HTML 动效失败：
            return false;
        }
        m_htmlSelId.clear();
        m_htmlSelElementId.clear();
        m_htmlDragging = false;
        m_htmlDragHandle = CropDragHandle::None;
        m_timelineCtl.SetHtmlSelection(std::string());
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("\u5DF2\u5220\u9664 HTML \u52A8\u6548\u7247\u6BB5"));   // 已删除 HTML 动效片段
        return true;
    }

    inline bool TimelineEditorWindow::SetHtmlTrack(const std::string& id, int track)
    {
        if (!m_timeline || !te_html_ui::ClipExists(*m_timeline, id)) return false;
        Result<EditTimeline> r = te_html_ui::WithTrack(*m_timeline, id, track);
        if (!r.Ok())
        {
            SetStatus(TrS("\u52A8\u6548\u56FE\u5C42\u65E0\u6548\uFF1A") + r.error.message);   // 动效图层无效：
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u56FE\u5C42"));   // 已调整动效图层
        UpdateHtmlInspector();
        return true;
    }

    inline bool TimelineEditorWindow::SetHtmlTrackSelected(int newTrack)
    {
        if (!m_timeline || m_htmlSelId.empty() || te_html_ui::IsTransition(*m_timeline, m_htmlSelId)) return false;
        const int track = std::clamp(newTrack, 0, kHtmlMotionMaxOverlayTracks - 1);
        auto r = te_html_ui::WithTrack(*m_timeline, m_htmlSelId, track);
        if (!r.Ok()) return false;
        ApplyHtmlLive(std::move(r), TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u56FE\u5C42"));
        CommitHtmlLive();
        return true;
    }

    // Discrete (history-recorded) parameter / element edits of the selected clip.
    inline bool TimelineEditorWindow::SetHtmlParamSelected(const std::string& name, const std::string& value)
    {
        if (!m_timeline || m_htmlSelId.empty()) return false;
        auto r = te_html_ui::WithParam(*m_timeline, m_htmlSelId, name, value);
        if (!r.Ok())
        {
            SetStatus(TrS("\u52A8\u6548\u53C2\u6570\u65E0\u6548\uFF1A") + r.error.message);   // 动效参数无效：
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("\u5DF2\u66F4\u65B0\u52A8\u6548\u53C2\u6570"));   // 已更新动效参数
        return true;
    }

    inline bool TimelineEditorWindow::SetHtmlElementEditSelected(const std::string& elementId, const MotionElementEdit& edit)
    {
        if (!m_timeline || m_htmlSelId.empty()) return false;
        auto r = te_html_ui::WithElementEdit(*m_timeline, m_htmlSelId, elementId, edit);
        if (!r.Ok())
        {
            SetStatus(TrS("\u52A8\u6548\u5143\u7D20\u7F16\u8F91\u65E0\u6548\uFF1A") + r.error.message);   // 动效元素编辑无效：
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("\u5DF2\u66F4\u65B0\u52A8\u6548\u5143\u7D20"));   // 已更新动效元素
        return true;
    }

    inline bool TimelineEditorWindow::SetHtmlElementHiddenSelected(const std::string& elementId, bool hidden)
    {
        if (!m_timeline || m_htmlSelId.empty()) return false;
        auto r = te_html_ui::WithElementHidden(*m_timeline, m_htmlSelId, elementId, hidden);
        if (!r.Ok())
        {
            SetStatus(TrS("\u52A8\u6548\u5143\u7D20\u9690\u85CF\u5931\u8D25\uFF1A") + r.error.message);   // 动效元素隐藏失败：
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, hidden ? TrS("\u5DF2\u9690\u85CF\u52A8\u6548\u5143\u7D20\uFF08Delete \u6062\u590D\uFF09") : TrS("\u5DF2\u663E\u793A\u52A8\u6548\u5143\u7D20"));   // 已隐藏动效元素（Delete 恢复） / 已显示动效元素
        return true;
    }

    inline int TimelineEditorWindow::HtmlClipCount() const noexcept
    {
        return m_timeline ? static_cast<int>(m_timeline->htmlMotion.overlays.size()) : 0;
    }

    inline int TimelineEditorWindow::HtmlTransitionCount() const noexcept
    {
        return m_timeline ? static_cast<int>(HtmlMotionTransitionCount(*m_timeline)) : 0;
    }

    inline std::string TimelineEditorWindow::HtmlSummaryUtf8() const
    {
        if (!m_timeline) return "html:none";
        std::ostringstream oss;
        oss << "ovl=" << m_timeline->htmlMotion.overlays.size()
            << " trans=" << HtmlMotionTransitionCount(*m_timeline)
            << " sel=" << (m_htmlSelId.empty() ? "-" : m_htmlSelId)
            << " elem=" << (m_htmlSelElementId.empty() ? "-" : m_htmlSelElementId)
            << " rows=" << m_timelineCtl.HtmlRows();
        return oss.str();
    }

    inline bool TimelineEditorWindow::ProbeHtmlGainSlider(double& outValue) const noexcept
    {
        outValue = 0.0;
        if (!m_timeline || m_htmlSelId.empty() || !m_htmlUi.gainSlider.slider) return false;
        if (!m_htmlUi.audioRows || m_htmlUi.audioRows.Visibility() != te::xaml::Visibility::Visible) return false;
        outValue = m_htmlUi.gainSlider.slider.Value();
        return true;
    }

    inline bool TimelineEditorWindow::HtmlRuntimeAvailable() const noexcept
    {
        return HtmlMotionEngine::Shared().Probe() == HtmlMotionEngine::Availability::Available;
    }

    inline std::string TimelineEditorWindow::HtmlRuntimeStateUtf8() const
    {
        HtmlMotionEngine& engine = HtmlMotionEngine::Shared();
        switch (engine.Probe())
        {
        case HtmlMotionEngine::Availability::Available: return "available " + engine.runtimeVersion();
        case HtmlMotionEngine::Availability::RuntimeMissing: return "runtime-missing";
        case HtmlMotionEngine::Availability::Unavailable: return "unavailable";
        default: return "unknown";
        }
    }

    // -----------------------------------------------------------------------
    // Right Inspector: v0.14 HTML motion section
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::BuildHtmlInspector(te::ctl::StackPanel& body)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto& ui = m_htmlUi;
        auto weak = weak_from_this();
        auto alive = m_alive;
        auto guard = [weak, alive]() -> std::shared_ptr<TimelineEditorWindow>
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return nullptr;
            return self;
        };
        const auto hookBtn = [&](c::Button& btn, const std::function<void()>& apply)
        {
            btn.Click([weak, alive, apply](te::wf::IInspectable const&, x::RoutedEventArgs const&)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (self->m_exportState == ExportState::Running) return;
                apply();
                self->FocusRoot();
            });
        };
        const auto hookCheck = [&](c::CheckBox& box, const std::function<void(bool)>& apply)
        {
            box.Checked([guard, apply](te::wf::IInspectable const&, x::RoutedEventArgs const&) { if (auto s = guard(); s && !s->m_updatingUi) apply(true); });
            box.Unchecked([guard, apply](te::wf::IInspectable const&, x::RoutedEventArgs const&) { if (auto s = guard(); s && !s->m_updatingUi) apply(false); });
        };
        const auto hookCombo = [&](c::ComboBox& comboRef, const std::function<void(int)>& apply)
        {
            const c::ComboBox combo = comboRef;
            combo.SelectionChanged([guard, combo, apply](te::wf::IInspectable const&, c::SelectionChangedEventArgs const&)
            {
                auto self = guard();
                if (!self || self->m_updatingUi) return;
                const int index = combo ? combo.SelectedIndex() : -1;
                if (index < 0) return;
                apply(index);
            });
        };
        const auto makeCombo = [&](const std::vector<std::wstring>& items, c::ComboBox& out)
        {
            out = c::ComboBox{};
            out.HorizontalAlignment(x::HorizontalAlignment::Stretch);
            out.FontSize(11.5);
            for (const auto& s : items)
            {
                c::ComboBoxItem ci;
                ci.Content(winrt::box_value(winrt::hstring(s)));
                ci.FontSize(11.5);
                out.Items().Append(ci);
            }
            return out;
        };
        const auto comboRow = [&](const std::wstring& label, c::ComboBox& combo) -> c::Grid
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumn(68.0));
            row.ColumnDefinitions().Append(te::TeColumnStar());
            auto cap = te::TeText(m_theme, label, 11.0, true);
            cap.VerticalAlignment(x::VerticalAlignment::Center);
            row.Children().Append(cap);
            c::Grid::SetColumn(combo, 1);
            row.Children().Append(combo);
            return row;
        };
        const auto sliderRow = [&](const std::wstring& caption, MotionSlider& s, double min, double max, double step, int decimals,
                                    const std::function<void(double)>& onChanged) {
            return MakeSceneSliderRow(caption, s, min, max, step, decimals, onChanged);
        };
        const auto makeText = [&](bool multiLine)
        {
            c::TextBox tb{};
            tb.FontSize(11.5);
            tb.HorizontalAlignment(x::HorizontalAlignment::Stretch);
            tb.MaxLength(400);
            if (multiLine)
            {
                tb.AcceptsReturn(true);
                tb.TextWrapping(x::TextWrapping::NoWrap);
                tb.Height(60.0);
            }
            return tb;
        };
        // Enter commits (multi-line: Ctrl+Enter, Enter adds a line); focus loss commits.
        const auto hookText = [weak, alive](const c::TextBox& box, bool multiLine, const std::function<bool(const std::wstring&)>& apply)
        {
            auto commit = [weak, alive, box, apply]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (self->m_updatingUi) return;
                const std::wstring text(box.Text().c_str());
                if (!apply(text)) self->UpdateInspector();
            };
            box.KeyDown([weak, alive, multiLine, commit](te::wf::IInspectable const&, te::inp::KeyRoutedEventArgs const& e)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (e.Key() != te::ws::VirtualKey::Enter) return;
                if (multiLine && !te_detail::IsKeyDown(VK_CONTROL)) return;
                if (!multiLine && te_detail::IsKeyDown(VK_SHIFT)) return;
                commit();
                self->FocusRoot();
                e.Handled(true);
            });
            box.LostFocus([commit](te::wf::IInspectable const&, x::RoutedEventArgs const&) { commit(); });
        };
        const auto textRow = [&](const std::wstring& label, c::TextBox& out, bool multiLine) -> c::Grid
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumn(96.0));
            row.ColumnDefinitions().Append(te::TeColumnStar());
            auto cap = te::TeText(m_theme, label, 11.0, true);
            cap.VerticalAlignment(x::VerticalAlignment::Top);
            cap.Margin(x::Thickness{ 0, 4, 0, 0 });
            row.Children().Append(cap);
            out = makeText(multiLine);
            c::Grid::SetColumn(out, 1);
            row.Children().Append(out);
            return row;
        };

        ui.section = te::TeStack(c::Orientation::Vertical, 6);
        ui.section.Children().Append(MakeSectionTitle(TrSource(L"HTML \u52A8\u6548 (v0.14)")));   // HTML 动效 (v0.14)

        // ---- 1. Add card ----
        ui.addCard = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
        {
            auto addBody = te::TeStack(c::Orientation::Vertical, 6);
            addBody.Children().Append(te::TeText(m_theme, TrSource(L"\u79BB\u7EBF HTML \u52A8\u6548\u6A21\u677F\uFF08\u9884\u89C8\u4E0E\u5BFC\u51FA\u9010\u5E27\u4E00\u81F4\uFF09"), 11.5, false));   // 离线 HTML 动效模板（预览与导出逐帧一致）
            auto intro = te::TeText(m_theme,
                TrSource(L"\u52A8\u6548\u53E0\u52A0\u653E\u5728\u300C\u52A8\u6548\u300D\u8F68\u9053\u4E0A\uFF0C\u7AE0\u8282\u8F6C\u573A\u63D2\u5165\u4E3B\u8F68\u9053\u5E76\u81EA\u52A8\u987A\u5EF6\u540E\u7EED\u7247\u6BB5\u3002\u5728\u9884\u89C8\u533A\u70B9\u51FB\u6A21\u677F\u5143\u7D20\u53EF\u9009\u4E2D\uFF0C\u62D6\u62FD\u79FB\u52A8 / \u7F29\u653E / \u65CB\u8F6C\uFF0C\u989C\u8272\u4E0E\u5B57\u91CD\u5728\u4E0B\u65B9\u4FEE\u6539\uFF0CDelete \u9690\u85CF\u3002"),
                10.5, true);   // 动效叠加放在「动效」轨道上，章节转场插入主轨道并自动顺延后续片段。在预览区点击模板元素可选中，拖拽移动 / 缩放 / 旋转，颜色与字重在下方修改，Delete 隐藏。
            intro.TextWrapping(x::TextWrapping::Wrap);
            addBody.Children().Append(intro);

            makeCombo(te_html_ui::TemplateNames(), ui.templateCombo);
            addBody.Children().Append(comboRow(TrSource(L"\u6A21\u677F"), ui.templateCombo));   // 模板

            auto row1 = te::TeStack(c::Orientation::Horizontal, 6);
            ui.addOverlayBtn = te::TeButton(m_theme, TrSource(L"\u65B0\u5EFA\u52A8\u6548\u53E0\u52A0"), m_theme.secondaryStyle, 11.0);   // 新建动效叠加
            ui.addOverlayBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            ui.insertTransitionBtn = te::TeButton(m_theme, TrSource(L"\u5728\u64AD\u653E\u5934\u63D2\u5165\u8F6C\u573A"), m_theme.secondaryStyle, 11.0);   // 在播放头插入转场
            ui.insertTransitionBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            row1.Children().Append(ui.addOverlayBtn);
            row1.Children().Append(ui.insertTransitionBtn);
            addBody.Children().Append(row1);

            ui.runtimeText = te::TeText(m_theme, L"", 10.5, true);
            ui.runtimeText.TextWrapping(x::TextWrapping::Wrap);
            addBody.Children().Append(ui.runtimeText);
            ui.infoText = te::TeText(m_theme, L"", 10.5, true);
            ui.infoText.TextWrapping(x::TextWrapping::Wrap);
            addBody.Children().Append(ui.infoText);
            ui.addCard.Child(addBody);
        }
        ui.section.Children().Append(ui.addCard);

        hookBtn(ui.addOverlayBtn, [this]()
        {
            AddHtmlOverlayAt(m_playhead100ns, 0.0, SelectedTemplateIdForAdd(), nullptr);
        });
        hookBtn(ui.insertTransitionBtn, [this]()
        {
            InsertHtmlTransitionAt(m_playhead100ns, 0.0, SelectedTemplateIdForAdd(), nullptr);
        });
        hookCombo(ui.templateCombo, [guard](int) { if (auto s = guard()) s->UpdateHtmlInspector(); });

        // ---- 2. Selected clip card ----
        ui.clipCard = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
        ui.clipCard.Visibility(x::Visibility::Collapsed);
        {
            auto clipBody = te::TeStack(c::Orientation::Vertical, 6);

            auto header = c::Grid{};
            header.ColumnDefinitions().Append(te::TeColumnStar());
            header.ColumnDefinitions().Append(te::TeColumnAuto());
            ui.clipTitle = te::TeText(m_theme, L"", 11.5, false);
            ui.clipTitle.VerticalAlignment(x::VerticalAlignment::Center);
            header.Children().Append(ui.clipTitle);
            ui.deleteBtn = te::TeButton(m_theme, TrSource(L"\u5220\u9664"), m_theme.dangerStyle, 11.0);   // 删除
            ui.deleteBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            c::Grid::SetColumn(ui.deleteBtn, 1);
            header.Children().Append(ui.deleteBtn);
            clipBody.Children().Append(header);

            makeCombo(te_html_ui::TemplateNames(), ui.clipTemplateCombo);
            clipBody.Children().Append(comboRow(TrSource(L"\u6A21\u677F"), ui.clipTemplateCombo));
            ui.timingText = te::TeText(m_theme, L"", 10.5, true, true);
            clipBody.Children().Append(ui.timingText);

            // Overlay-only rows: layer + opacity / fades.
            ui.trackRow = te::TeStack(c::Orientation::Horizontal, 6);
            ui.trackUpBtn = te::TeButton(m_theme, TrSource(L"\u4E0A\u79FB\u56FE\u5C42"), m_theme.ghostStyle, 11.0);   // 上移图层
            ui.trackUpBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            ui.trackDownBtn = te::TeButton(m_theme, TrSource(L"\u4E0B\u79FB\u56FE\u5C42"), m_theme.ghostStyle, 11.0);   // 下移图层
            ui.trackDownBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            ui.trackText = te::TeText(m_theme, L"", 10.5, true);
            ui.trackText.VerticalAlignment(x::VerticalAlignment::Center);
            ui.trackRow.Children().Append(ui.trackUpBtn);
            ui.trackRow.Children().Append(ui.trackDownBtn);
            ui.trackRow.Children().Append(ui.trackText);
            clipBody.Children().Append(ui.trackRow);

            ui.overlayRows = te::TeStack(c::Orientation::Vertical, 6);
            ui.overlayRows.Children().Append(sliderRow(TrSource(L"\u4E0D\u900F\u660E\u5EA6"), ui.opacitySlider, 0.0, 1.0, 0.01, 2, [this](double v)   // 不透明度
            {
                if (m_updatingUi || !m_timeline || m_htmlSelId.empty()) return;
                ApplyHtmlLive(te_html_ui::WithOpacity(*m_timeline, m_htmlSelId, v), TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u4E0D\u900F\u660E\u5EA6"));
            }));
            ui.overlayRows.Children().Append(sliderRow(TrSource(L"\u6DE1\u5165"), ui.fadeInSlider, 0.0, 5.0, 0.05, 2, [this](double v)   // 淡入
            {
                if (m_updatingUi || !m_timeline || m_htmlSelId.empty()) return;
                ApplyHtmlLive(te_html_ui::WithFade(*m_timeline, m_htmlSelId, te_motion::SecTo100(v), -1), TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u6DE1\u5165"));
            }));
            ui.overlayRows.Children().Append(sliderRow(TrSource(L"\u6DE1\u51FA"), ui.fadeOutSlider, 0.0, 5.0, 0.05, 2, [this](double v)   // 淡出
            {
                if (m_updatingUi || !m_timeline || m_htmlSelId.empty()) return;
                ApplyHtmlLive(te_html_ui::WithFade(*m_timeline, m_htmlSelId, -1, te_motion::SecTo100(v)), TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u6DE1\u51FA"));
            }));
            clipBody.Children().Append(ui.overlayRows);

            // Declared template parameters (rows rebuilt per template).
            clipBody.Children().Append(te::TeText(m_theme, TrSource(L"\u6A21\u677F\u53C2\u6570\uFF08\u56DE\u8F66\u63D0\u4EA4\uFF09"), 11.0, true));   // 模板参数（回车提交）
            ui.paramsHost = te::TeStack(c::Orientation::Vertical, 4);
            clipBody.Children().Append(ui.paramsHost);

            // Element editing.
            makeCombo({}, ui.elementCombo);
            clipBody.Children().Append(comboRow(TrSource(L"\u5143\u7D20"), ui.elementCombo));   // 元素
            ui.elementRows = te::TeStack(c::Orientation::Vertical, 6);
            ui.hiddenCheck = c::CheckBox{};
            ui.hiddenCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"\u9690\u85CF\u8BE5\u5143\u7D20\uFF08Delete \u5207\u6362\uFF09"))));   // 隐藏该元素（Delete 切换）
            ui.hiddenCheck.FontSize(11.0);
            ui.elementRows.Children().Append(ui.hiddenCheck);
            ui.transformRows = te::TeStack(c::Orientation::Vertical, 6);
            ui.transformRows.Children().Append(sliderRow(TrSource(L"\u6C34\u5E73\u4F4D\u79FB"), ui.offXSlider, -kHtmlMotionEditMaxOffset, kHtmlMotionEditMaxOffset, 0.005, 3, [this](double v)   // 水平位移
            {
                if (m_updatingUi || !m_timeline || m_htmlSelId.empty() || m_htmlSelElementId.empty()) return;
                MotionElementEdit e = CurrentHtmlElementEdit();
                e.offsetX = v;
                SetHtmlElementEditLive(m_htmlSelElementId, e, TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u5143\u7D20"));
            }));
            ui.transformRows.Children().Append(sliderRow(TrSource(L"\u5782\u76F4\u4F4D\u79FB"), ui.offYSlider, -kHtmlMotionEditMaxOffset, kHtmlMotionEditMaxOffset, 0.005, 3, [this](double v)   // 垂直位移
            {
                if (m_updatingUi || !m_timeline || m_htmlSelId.empty() || m_htmlSelElementId.empty()) return;
                MotionElementEdit e = CurrentHtmlElementEdit();
                e.offsetY = v;
                SetHtmlElementEditLive(m_htmlSelElementId, e, TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u5143\u7D20"));
            }));
            ui.transformRows.Children().Append(sliderRow(TrSource(L"\u7F29\u653E"), ui.scaleSlider, kHtmlMotionEditMinScale, kHtmlMotionEditMaxScale, 0.01, 2, [this](double v)   // 缩放
            {
                if (m_updatingUi || !m_timeline || m_htmlSelId.empty() || m_htmlSelElementId.empty()) return;
                MotionElementEdit e = CurrentHtmlElementEdit();
                e.scale = v;
                SetHtmlElementEditLive(m_htmlSelElementId, e, TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u5143\u7D20"));
            }));
            ui.transformRows.Children().Append(sliderRow(TrSource(L"\u65CB\u8F6C"), ui.rotSlider, -kHtmlMotionEditMaxRotation, kHtmlMotionEditMaxRotation, 1.0, 0, [this](double v)   // 旋转
            {
                if (m_updatingUi || !m_timeline || m_htmlSelId.empty() || m_htmlSelElementId.empty()) return;
                MotionElementEdit e = CurrentHtmlElementEdit();
                e.rotationDeg = v;
                SetHtmlElementEditLive(m_htmlSelElementId, e, TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u5143\u7D20"));
            }));
            ui.elementRows.Children().Append(ui.transformRows);
            ui.colorRow = textRow(TrSource(L"\u989C\u8272 #RRGGBB"), ui.colorBox, false);   // 颜色 #RRGGBB
            ui.elementRows.Children().Append(ui.colorRow);
            makeCombo(te_html_ui::FontWeightNames(), ui.weightCombo);
            ui.weightRow = comboRow(TrSource(L"\u5B57\u91CD"), ui.weightCombo);   // 字重
            ui.elementRows.Children().Append(ui.weightRow);
            ui.imageRow = te::TeStack(c::Orientation::Horizontal, 6);
            ui.imageBtn = te::TeButton(m_theme, TrSource(L"\u66FF\u6362\u56FE\u7247\u2026"), m_theme.ghostStyle, 11.0);   // 替换图片…
            ui.imageBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            ui.imageText = te::TeText(m_theme, L"", 10.5, true);
            ui.imageText.VerticalAlignment(x::VerticalAlignment::Center);
            ui.imageRow.Children().Append(ui.imageBtn);
            ui.imageRow.Children().Append(ui.imageText);
            ui.elementRows.Children().Append(ui.imageRow);
            ui.resetElementBtn = te::TeButton(m_theme, TrSource(L"\u91CD\u7F6E\u8BE5\u5143\u7D20"), m_theme.ghostStyle, 11.0);   // 重置该元素
            ui.resetElementBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            ui.elementRows.Children().Append(ui.resetElementBtn);
            ui.elementRows.Visibility(x::Visibility::Collapsed);
            clipBody.Children().Append(ui.elementRows);

            // Camera slot.
            ui.cameraRows = te::TeStack(c::Orientation::Vertical, 6);
            ui.cameraCheck = c::CheckBox{};
            ui.cameraCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"\u663E\u793A\u6444\u50CF\u5934\u753B\u9762\u4F4D\uFF08\u753B\u4E2D\u753B\uFF09"))));   // 显示摄像头画面位（画中画）
            ui.cameraCheck.FontSize(11.0);
            ui.cameraRows.Children().Append(ui.cameraCheck);
            ui.cameraRows.Children().Append(sliderRow(TrSource(L"\u753B\u9762\u4F4D X"), ui.camXSlider, 0.0, 1.0, 0.005, 3, [this](double v) { ApplyHtmlCameraRectLive(0, v); }));   // 画面位 X
            ui.cameraRows.Children().Append(sliderRow(TrSource(L"\u753B\u9762\u4F4D Y"), ui.camYSlider, 0.0, 1.0, 0.005, 3, [this](double v) { ApplyHtmlCameraRectLive(1, v); }));   // 画面位 Y
            ui.cameraRows.Children().Append(sliderRow(TrSource(L"\u753B\u9762\u4F4D W"), ui.camWSlider, 0.02, 1.0, 0.005, 3, [this](double v) { ApplyHtmlCameraRectLive(2, v); }));   // 画面位 W
            ui.cameraRows.Children().Append(sliderRow(TrSource(L"\u753B\u9762\u4F4D H"), ui.camHSlider, 0.02, 1.0, 0.005, 3, [this](double v) { ApplyHtmlCameraRectLive(3, v); }));   // 画面位 H
            ui.cameraRows.Children().Append(sliderRow(TrSource(L"\u5706\u89D2"), ui.camRadiusSlider, 0.0, 1.0, 0.01, 2, [this](double v)   // 圆角
            {
                if (m_updatingUi || !m_timeline || m_htmlSelId.empty()) return;
                ApplyHtmlLive(te_html_ui::WithSlotRadius(*m_timeline, m_htmlSelId, v), TrS("\u5DF2\u8C03\u6574\u753B\u9762\u4F4D\u5706\u89D2"));
            }));
            clipBody.Children().Append(ui.cameraRows);

            // Audio.
            ui.audioRows = te::TeStack(c::Orientation::Vertical, 6);
            ui.audioMuteCheck = c::CheckBox{};
            ui.audioMuteCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"\u9759\u97F3\u52A8\u6548\u97F3\u9891\uFF08\u6A21\u677F\u5185\u7F6E\u8282\u62CD / \u97F3\u6548\uFF09"))));   // 静音动效音频（模板内置节拍 / 音效）
            ui.audioMuteCheck.FontSize(11.0);
            ui.audioRows.Children().Append(ui.audioMuteCheck);
            ui.audioRows.Children().Append(sliderRow(TrSource(L"\u97F3\u9891\u589E\u76CA"), ui.gainSlider, 0.0, kHtmlMotionMaxAudioGain, 0.01, 2, [this](double v)   // 音频增益
            {
                if (m_updatingUi || !m_timeline || m_htmlSelId.empty()) return;
                const HtmlMotionClipData* data = te_html_ui::DataOf(*m_timeline, m_htmlSelId);
                if (!data) return;
                ApplyHtmlLive(te_html_ui::WithAudio(*m_timeline, m_htmlSelId, data->audioMuted, v), TrS("\u5DF2\u8C03\u6574\u52A8\u6548\u97F3\u9891\u589E\u76CA"));
            }));
            clipBody.Children().Append(ui.audioRows);

            ui.labelRow = textRow(TrSource(L"\u7247\u6BB5\u540D\u79F0"), ui.labelBox, false);   // 片段名称
            clipBody.Children().Append(ui.labelRow);
            ui.clipCard.Child(clipBody);
        }
        ui.section.Children().Append(ui.clipCard);

        hookBtn(ui.deleteBtn, [this]() { RemoveHtmlClipSelected(); });
        hookBtn(ui.trackUpBtn, [this]()
        {
            if (!m_timeline || m_htmlSelId.empty()) return;
            SetHtmlTrackSelected(te_html_ui::TrackOf(*m_timeline, m_htmlSelId) + 1);
        });
        hookBtn(ui.trackDownBtn, [this]()
        {
            if (!m_timeline || m_htmlSelId.empty()) return;
            SetHtmlTrackSelected(te_html_ui::TrackOf(*m_timeline, m_htmlSelId) - 1);
        });
        hookBtn(ui.imageBtn, [this]()
        {
            ReplaceHtmlImageSlotSelected();
        });
        hookBtn(ui.resetElementBtn, [this]()
        {
            if (!m_timeline || m_htmlSelId.empty() || m_htmlSelElementId.empty()) return;
            SetHtmlElementEditSelected(m_htmlSelElementId, MotionElementEdit{});
        });
        hookCombo(ui.clipTemplateCombo, [this](int index)
        {
            if (!m_timeline || m_htmlSelId.empty()) return;
            const auto& list = HtmlMotionTemplates();
            if (index < 0 || static_cast<size_t>(index) >= list.size()) return;
            auto r = te_html_ui::WithTemplate(*m_timeline, m_htmlSelId, list[static_cast<size_t>(index)].id);
            if (!r.Ok())
            {
                SetStatus(TrS("\u5207\u6362\u52A8\u6548\u6A21\u677F\u5931\u8D25\uFF1A") + r.error.message);   // 切换动效模板失败：
                return;
            }
            m_htmlSelElementId.clear();
            ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("\u5DF2\u5207\u6362\u52A8\u6548\u6A21\u677F"));   // 已切换动效模板
        });
        hookCombo(ui.elementCombo, [this](int index)
        {
            if (!m_timeline || m_htmlSelId.empty()) return;
            const HtmlMotionTemplateInfo* tpl = te_html_ui::TemplateInfoOf(*m_timeline, m_htmlSelId);
            if (!tpl || index < 0 || static_cast<size_t>(index) >= tpl->elements.size()) return;
            SelectHtmlElement(tpl->elements[static_cast<size_t>(index)].id);
        });
        hookCombo(ui.weightCombo, [this](int index)
        {
            if (!m_timeline || m_htmlSelId.empty() || m_htmlSelElementId.empty()) return;
            MotionElementEdit e = CurrentHtmlElementEdit();
            e.fontWeight = te_html_ui::FontWeightFromIndex(index);
            SetHtmlElementEditSelected(m_htmlSelElementId, e);
        });
        hookCheck(ui.hiddenCheck, [this](bool on)
        {
            if (!m_timeline || m_htmlSelId.empty() || m_htmlSelElementId.empty()) return;
            SetHtmlElementHiddenSelected(m_htmlSelElementId, on);
        });
        hookCheck(ui.cameraCheck, [this](bool on)
        {
            if (!m_timeline || m_htmlSelId.empty()) return;
            const HtmlMotionClipData* data = te_html_ui::DataOf(*m_timeline, m_htmlSelId);
            if (!data) return;
            auto r = te_html_ui::WithCameraSlot(*m_timeline, m_htmlSelId, on, data->cameraSlotRect);
            if (r.Ok()) ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, on ? TrS("\u5DF2\u663E\u793A\u6444\u50CF\u5934\u753B\u9762\u4F4D") : TrS("\u5DF2\u9690\u85CF\u6444\u50CF\u5934\u753B\u9762\u4F4D"));   // 已显示/隐藏摄像头画面位
        });
        hookCheck(ui.audioMuteCheck, [this](bool on)
        {
            if (!m_timeline || m_htmlSelId.empty()) return;
            const HtmlMotionClipData* data = te_html_ui::DataOf(*m_timeline, m_htmlSelId);
            if (!data) return;
            auto r = te_html_ui::WithAudio(*m_timeline, m_htmlSelId, on, data->audioGain);
            if (r.Ok()) ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, on ? TrS("\u5DF2\u9759\u97F3\u52A8\u6548\u97F3\u9891") : TrS("\u5DF2\u6062\u590D\u52A8\u6548\u97F3\u9891"));   // 已静音/恢复动效音频
        });
        hookText(ui.colorBox, false, [this](const std::wstring& text) -> bool
        {
            if (!m_timeline || m_htmlSelId.empty() || m_htmlSelElementId.empty()) return true;
            MotionElementEdit e = CurrentHtmlElementEdit();
            std::string color = mortalsc::WideToUtf8(text);
            while (!color.empty() && (color.back() == ' ' || color.back() == '\r' || color.back() == '\n')) color.pop_back();
            if (!color.empty() && color.front() != '#') color = "#" + color;
            if (!color.empty() && color.size() == 4) color = {color[0], color[1], color[1], color[2], color[2], color[3], color[3]};
            if (!color.empty() && !te_html_ui::LooksLikeHexColor(color))
            {
                SetStatus(TrS("\u989C\u8272\u5FC5\u987B\u4E3A #RRGGBB \u683C\u5F0F\uFF0C\u7559\u7A7A\u6062\u590D\u6A21\u677F\u9ED8\u8BA4"));   // 颜色必须为 #RRGGBB 格式，留空恢复模板默认
                return false;
            }
            if (color == e.color) return true;
            e.color = color;
            return SetHtmlElementEditSelected(m_htmlSelElementId, e);
        });
        hookText(ui.labelBox, false, [this](const std::wstring& text) -> bool
        {
            if (!m_timeline || m_htmlSelId.empty()) return true;
            const std::string label = mortalsc::WideToUtf8(text);
            auto r = te_html_ui::WithLabel(*m_timeline, m_htmlSelId, label);
            if (!r.Ok())
            {
                SetStatus(TrS("\u7247\u6BB5\u540D\u79F0\u65E0\u6548\uFF1A") + r.error.message);   // 片段名称无效：
                return false;
            }
            ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("\u5DF2\u91CD\u547D\u540D\u52A8\u6548\u7247\u6BB5"));   // 已重命名动效片段
            return true;
        });
    }

    inline MotionElementEdit TimelineEditorWindow::CurrentHtmlElementEdit() const noexcept
    {
        if (!m_timeline || m_htmlSelId.empty() || m_htmlSelElementId.empty()) return MotionElementEdit{};
        const HtmlMotionClipData* data = te_html_ui::DataOf(*m_timeline, m_htmlSelId);
        return data ? te_html_ui::EditOf(*data, m_htmlSelElementId) : MotionElementEdit{};
    }

    inline void TimelineEditorWindow::ApplyHtmlCameraRectLive(int field, double value)
    {
        if (m_updatingUi || !m_timeline || m_htmlSelId.empty()) return;
        const HtmlMotionClipData* data = te_html_ui::DataOf(*m_timeline, m_htmlSelId);
        if (!data) return;
        NormalizedRect2D r = data->cameraSlotRect;
        switch (field)
        {
        case 0: r.left = te::TeClamp(value, 0.0, 1.0 - 0.02); break;
        case 1: r.top = te::TeClamp(value, 0.0, 1.0 - 0.02); break;
        case 2: r.width = te::TeClamp(value, 0.02, 1.0 - r.left); break;
        default: r.height = te::TeClamp(value, 0.02, 1.0 - r.top); break;
        }
        r.left = std::min(r.left, 1.0 - r.width);
        r.top = std::min(r.top, 1.0 - r.height);
        ApplyHtmlLive(te_html_ui::WithCameraSlot(*m_timeline, m_htmlSelId, data->showCameraSlot, r), TrS("\u5DF2\u8C03\u6574\u6444\u50CF\u5934\u753B\u9762\u4F4D"));   // 已调整摄像头画面位
    }

    inline bool TimelineEditorWindow::ReplaceHtmlImageSlotSelected()
    {
        if (!m_timeline || m_htmlSelId.empty() || m_htmlSelElementId.empty()) return false;
        const HtmlMotionTemplateInfo* tpl = te_html_ui::TemplateInfoOf(*m_timeline, m_htmlSelId);
        const MotionElementDecl* decl = tpl ? FindMotionElementDecl(*tpl, m_htmlSelElementId) : nullptr;
        if (!decl || decl->type != MotionElementType::Image)
        {
            SetStatus(TrS("\u8BE5\u5143\u7D20\u4E0D\u662F\u53EF\u66FF\u6362\u7684\u56FE\u7247\u4F4D"));   // 该元素不是可替换的图片位
            return false;
        }
        if (m_host.automation) return false;
        const std::string image = te_visual_ui::PickImageFileUtf8(m_hwnd);
        if (image.empty()) return false;
        bool createdNew = false;
        auto copy = CopyHtmlMotionImageIntoPackage(m_packageDirUtf8, image, &createdNew);
        if (!copy.Ok())
        {
            SetStatus(TrS("\u56FE\u7247\u5BFC\u5165\u5931\u8D25\uFF1A") + copy.error.message);   // 图片导入失败：
            return false;
        }
        MotionElementEdit e = CurrentHtmlElementEdit();
        e.imagePath = copy.value;
        if (!SetHtmlElementEditSelected(m_htmlSelElementId, e) && createdNew)
        {
            std::error_code ec;
            std::filesystem::remove(PathFromUtf8(m_packageDirUtf8) / PathFromUtf8(copy.value), ec);
            return false;
        }
        return true;
    }

    // Rebuilds the parameter rows for `tpl` (one text box per declared
    // parameter; multi-line for Lines / Code).
    inline void TimelineEditorWindow::RebuildHtmlParamRows(const HtmlMotionTemplateInfo& tpl, const std::string& clipId)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto& ui = m_htmlUi;
        ui.paramsHost.Children().Clear();
        ui.paramBoxes.clear();
        for (const MotionParamDecl& decl : tpl.params)
        {
            c::TextBox box{};
            const bool multiLine = decl.type == MotionParamType::Lines || decl.type == MotionParamType::Code;
            std::wstring label = TrSource(mortalsc::Utf8ToWide(decl.label));
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumn(96.0));
            row.ColumnDefinitions().Append(te::TeColumnStar());
            auto cap = te::TeText(m_theme, label, 11.0, true);
            cap.VerticalAlignment(x::VerticalAlignment::Top);
            cap.Margin(x::Thickness{ 0, 4, 0, 0 });
            cap.TextWrapping(x::TextWrapping::Wrap);
            auto typeTag = te::TeText(m_theme, te_html_ui::ParamTypeLabel(decl.type), 9.5, true);
            typeTag.VerticalAlignment(x::VerticalAlignment::Top);
            typeTag.Margin(x::Thickness{ 0, 18, 0, 0 });
            auto capHost = te::TeStack(c::Orientation::Vertical, 0);
            capHost.Children().Append(cap);
            capHost.Children().Append(typeTag);
            row.Children().Append(capHost);
            box.FontSize(11.5);
            box.HorizontalAlignment(x::HorizontalAlignment::Stretch);
            box.MaxLength(static_cast<int32_t>(kHtmlMotionMaxParamTextLength));
            if (multiLine)
            {
                box.AcceptsReturn(true);
                box.TextWrapping(x::TextWrapping::NoWrap);
                box.Height(60.0);
            }
            c::Grid::SetColumn(box, 1);
            row.Children().Append(box);
            ui.paramsHost.Children().Append(row);

            const std::string name = decl.name;
            const std::string typeLabel = mortalsc::WideToUtf8(te_html_ui::ParamTypeLabel(decl.type));
            auto weak = weak_from_this();
            auto alive = m_alive;
            auto commit = [weak, alive, box, clipId, name, typeLabel]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (self->m_updatingUi) return;
                if (self->m_htmlSelId != clipId) return;
                if (!self->m_timeline) return;
                std::string value = mortalsc::WideToUtf8(std::wstring(box.Text().c_str()));
                // Accept literal "\n" as a line break too (same as the CLI).
                std::string unescaped;
                unescaped.reserve(value.size());
                for (size_t i = 0; i < value.size(); ++i)
                {
                    if (value[i] == '\\' && i + 1 < value.size() && value[i + 1] == 'n') { unescaped += '\n'; ++i; continue; }
                    if (value[i] == '\\' && i + 1 < value.size() && value[i + 1] == '\\') { unescaped += '\\'; ++i; continue; }
                    unescaped += value[i];
                }
                const HtmlMotionClipData* data = te_html_ui::DataOf(*self->m_timeline, clipId);
                if (!data) return;
                const auto it = data->params.find(name);
                const std::string current = it == data->params.end() ? std::string() : it->second;
                const bool wasDefault = it == data->params.end();
                if (wasDefault)
                {
                    // Compare against the template default (resolved value) to skip no-op commits.
                    const HtmlMotionTemplateInfo* tplNow = FindHtmlMotionTemplate(data->templateId);
                    if (tplNow)
                    {
                        const auto resolved = ResolveHtmlMotionParams(*data, *tplNow);
                        const auto rit = resolved.find(name);
                        if (rit != resolved.end() && rit->second == unescaped) return;
                    }
                }
                else if (current == unescaped)
                {
                    return;
                }
                if (!self->SetHtmlParamSelected(name, unescaped))
                {
                    (void)typeLabel;
                    self->UpdateInspector();
                }
            };
            box.KeyDown([weak, alive, multiLine, commit](te::wf::IInspectable const&, te::inp::KeyRoutedEventArgs const& e)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
                if (e.Key() != te::ws::VirtualKey::Enter) return;
                if (multiLine && !te_detail::IsKeyDown(VK_CONTROL)) return;
                if (!multiLine && te_detail::IsKeyDown(VK_SHIFT)) return;
                commit();
                self->FocusRoot();
                e.Handled(true);
            });
            box.LostFocus([commit](te::wf::IInspectable const&, x::RoutedEventArgs const&) { commit(); });
            ui.paramBoxes.emplace_back(name, box);
        }
    }

    inline void TimelineEditorWindow::UpdateHtmlInspector()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto& ui = m_htmlUi;
        if (!ui.section || m_closed || m_closingStarted) return;
        struct UiGuard
        {
            bool& flag;
            bool previous;
            explicit UiGuard(bool& f) : flag(f), previous(f) { flag = true; }
            ~UiGuard() { flag = previous; }
        } guard(m_updatingUi);
        const bool busy = (m_exportState == ExportState::Running);
        const EditTimeline* tl = m_timeline.get();

        HtmlMotionEngine& engine = HtmlMotionEngine::Shared();
        switch (engine.Probe())
        {
        case HtmlMotionEngine::Availability::Available:
            if (ui.runtimeText) ui.runtimeText.Text(winrt::hstring(TrSource(L"WebView2 \u8FD0\u884C\u65F6 ") + mortalsc::Utf8ToWide(engine.runtimeVersion()) + TrSource(L"\uFF1A\u52A8\u6548\u5C42\u5B9E\u65F6\u6E32\u67D3\u3002")));   // WebView2 运行时 …：动效层实时渲染。
            break;
        case HtmlMotionEngine::Availability::RuntimeMissing:
            if (ui.runtimeText) ui.runtimeText.Text(winrt::hstring(mortalsc::Utf8ToWide(HtmlMotionEngine::MissingRuntimeGuidance())));
            break;
        default:
            if (ui.runtimeText) ui.runtimeText.Text(winrt::hstring(TrSource(L"HTML \u52A8\u6548\u5F15\u64CE\u672A\u80FD\u542F\u52A8\uFF0C\u52A8\u6548\u5C42\u4E0D\u6E32\u67D3\uFF08\u5176\u4F59\u529F\u80FD\u4E0D\u53D7\u5F71\u54CD\uFF09\u3002")));   // HTML 动效引擎未能启动，动效层不渲染（其余功能不受影响）。
            break;
        }
        if (ui.infoText)
        {
            const size_t ovl = tl ? tl->htmlMotion.overlays.size() : 0;
            const size_t trans = tl ? HtmlMotionTransitionCount(*tl) : 0;
            ui.infoText.Text(winrt::hstring(TrSource(L"\u52A8\u6548\u53E0\u52A0 ") + std::to_wstring(ovl) + TrSource(L" \u00B7 \u7AE0\u8282\u8F6C\u573A ") + std::to_wstring(trans)));   // 动效叠加 N · 章节转场 M
        }
        if (ui.addOverlayBtn) ui.addOverlayBtn.IsEnabled(!busy && tl != nullptr);
        if (ui.insertTransitionBtn) ui.insertTransitionBtn.IsEnabled(!busy && tl != nullptr);
        if (ui.templateCombo) ui.templateCombo.IsEnabled(!busy);

        auto setSl = [](MotionSlider& s, double val)
        {
            if (!s.slider) return;
            s.slider.Value(val);
            if (s.value)
            {
                wchar_t buf[32]{};
                swprintf_s(buf, s.decimals == 0 ? L"%.0f" : (s.decimals == 1 ? L"%.1f" : (s.decimals == 3 ? L"%.3f" : L"%.2f")), val);
                s.value.Text(winrt::hstring(buf));
            }
        };
        auto setCombo = [](c::ComboBox& combo, int index)
        {
            if (combo) combo.SelectedIndex(index);
        };
        auto setCheck = [](c::CheckBox& box, bool on)
        {
            if (box) te_detail::TeSetToggle(box, on);
        };
        const auto setVis = [](const x::UIElement& el, bool on)
        {
            if (el) el.Visibility(on ? x::Visibility::Visible : x::Visibility::Collapsed);
        };
        const auto setEnabled = [](const c::Control& el, bool on)
        {
            if (el) el.IsEnabled(on);
        };
        const auto setText = [](const c::TextBox& box, const std::wstring& text)
        {
            if (box && std::wstring(box.Text().c_str()) != text) box.Text(winrt::hstring(text));
        };

        const bool has = tl && !m_htmlSelId.empty() && te_html_ui::ClipExists(*tl, m_htmlSelId);
        setVis(ui.clipCard, has);
        if (!has)
        {
            setVis(ui.elementRows, false);
            setVis(ui.cameraRows, false);
            setVis(ui.overlayRows, false);
            ui.paramsKey.clear();
            ui.elementComboKey.clear();
            return;
        }
        const HtmlMotionClipData* data = te_html_ui::DataOf(*tl, m_htmlSelId);
        const HtmlMotionTemplateInfo* tpl = data ? FindHtmlMotionTemplate(data->templateId) : nullptr;
        if (!data || !tpl) return;
        const bool isTransition = te_html_ui::IsTransition(*tl, m_htmlSelId);
        const std::wstring name = TrSource(mortalsc::Utf8ToWide(tpl->name));   // localized display name (label in data stays zh)
        if (ui.clipTitle) ui.clipTitle.Text(winrt::hstring((isTransition ? TrSource(L"\u7AE0\u8282\u8F6C\u573A \u00B7 ") : TrSource(L"\u52A8\u6548\u53E0\u52A0 \u00B7 ")) + name));   // 章节转场 · / 动效叠加 ·
        if (ui.timingText)
        {
            wchar_t buf[96]{};
            swprintf_s(buf, TrSource(L"\u8D77\u70B9 %.2f s \u00B7 \u65F6\u957F %.2f s").c_str(),   // 起点 … s · 时长 … s
                te::Te100ToSec(te_html_ui::StartOf(*tl, m_htmlSelId)), te::Te100ToSec(te_html_ui::DurationOf(*tl, m_htmlSelId)));
            ui.timingText.Text(winrt::hstring(buf));
        }
        setCombo(ui.clipTemplateCombo, te_html_ui::TemplateIndex(data->templateId));
        setEnabled(ui.clipTemplateCombo, !busy);
        setEnabled(ui.deleteBtn, !busy);

        // Overlay rows.
        setVis(ui.trackRow, !isTransition);
        setVis(ui.overlayRows, !isTransition);
        if (!isTransition)
        {
            if (const HtmlMotionClip* o = tl->htmlMotion.Find(m_htmlSelId))
            {
                const int track = o->track;
                if (ui.trackText) ui.trackText.Text(winrt::hstring(TrSource(L"\u56FE\u5C42 ") + std::to_wstring(track + 1) + L" / " + std::to_wstring(kHtmlMotionMaxOverlayTracks)));   // 图层 N / 2
                setEnabled(ui.trackUpBtn, !busy && track < kHtmlMotionMaxOverlayTracks - 1);
                setEnabled(ui.trackDownBtn, !busy && track > 0);
                setSl(ui.opacitySlider, o->opacity);
                setSl(ui.fadeInSlider, te::Te100ToSec(o->fadeIn100ns));
                setSl(ui.fadeOutSlider, te::Te100ToSec(o->fadeOut100ns));
            }
        }

        // Parameter rows: rebuilt per clip + template; values refreshed every pass.
        const std::string key = m_htmlSelId + "|" + data->templateId;
        if (key != ui.paramsKey)
        {
            ui.paramsKey = key;
            RebuildHtmlParamRows(*tpl, m_htmlSelId);
        }
        {
            const auto resolved = ResolveHtmlMotionParams(*data, *tpl);
            for (const auto& [paramName, box] : ui.paramBoxes)
            {
                if (!box) continue;
                const auto it = resolved.find(paramName);
                if (it == resolved.end()) continue;
                std::wstring text = mortalsc::Utf8ToWide(it->second);
                setText(box, text);
            }
        }

        // Element combo: refilled per template; mirrors the monitor selection.
        if (ui.elementCombo)
        {
            if (ui.elementComboKey != key)
            {
                ui.elementComboKey = key;
                ui.elementCombo.Items().Clear();
                for (const MotionElementDecl& decl : tpl->elements)
                {
                    c::ComboBoxItem ci;
                    ci.Content(winrt::box_value(winrt::hstring(te_html_ui::ElementLabel(*tpl, decl.id))));
                    ci.FontSize(11.5);
                    ui.elementCombo.Items().Append(ci);
                }
            }
            int selected = -1;
            for (size_t i = 0; i < tpl->elements.size(); ++i)
            {
                if (tpl->elements[i].id == m_htmlSelElementId) selected = static_cast<int>(i);
            }
            setCombo(ui.elementCombo, selected);
            ui.elementCombo.IsEnabled(!busy);
        }
        const MotionElementDecl* decl = m_htmlSelElementId.empty() ? nullptr : FindMotionElementDecl(*tpl, m_htmlSelElementId);
        if (!decl) m_htmlSelElementId.clear();
        setVis(ui.elementRows, decl != nullptr);
        if (decl)
        {
            const MotionElementEdit edit = te_html_ui::EditOf(*data, decl->id);
            const bool isText = decl->type == MotionElementType::Text;
            const bool isImage = decl->type == MotionElementType::Image;
            setCheck(ui.hiddenCheck, edit.hidden);
            setVis(ui.transformRows, decl->type != MotionElementType::CameraSlot);
            setSl(ui.offXSlider, edit.offsetX);
            setSl(ui.offYSlider, edit.offsetY);
            setSl(ui.scaleSlider, edit.scale);
            setSl(ui.rotSlider, edit.rotationDeg);
            setVis(ui.colorRow, isText);
            setVis(ui.weightRow, isText);
            if (isText)
            {
                setText(ui.colorBox, mortalsc::Utf8ToWide(edit.color));
                setCombo(ui.weightCombo, te_html_ui::FontWeightIndex(edit.fontWeight));
            }
            setVis(ui.imageRow, isImage);
            if (isImage && ui.imageText)
            {
                std::wstring status = edit.imagePath.empty()
                    ? std::wstring(TrSource(L"\u6A21\u677F\u9ED8\u8BA4\u56FE\u7247"))   // 模板默认图片
                    : TrSource(L"\u5DF2\u66FF\u6362 \u00B7 ") + mortalsc::Utf8ToWide(edit.imagePath);   // 已替换 ·
                ui.imageText.Text(winrt::hstring(status));
            }
            setEnabled(ui.hiddenCheck, !busy);
            setEnabled(ui.imageBtn, !busy && !m_host.automation);
            setEnabled(ui.resetElementBtn, !busy && !edit.IsIdentity());
        }

        // Camera slot / audio.
        setVis(ui.cameraRows, tpl->hasCameraSlot);
        if (tpl->hasCameraSlot)
        {
            setCheck(ui.cameraCheck, data->showCameraSlot);
            setSl(ui.camXSlider, data->cameraSlotRect.left);
            setSl(ui.camYSlider, data->cameraSlotRect.top);
            setSl(ui.camWSlider, data->cameraSlotRect.width);
            setSl(ui.camHSlider, data->cameraSlotRect.height);
            setSl(ui.camRadiusSlider, data->slotCornerRadius);
        }
        setVis(ui.audioRows, tpl->hasAudio);
        if (tpl->hasAudio)
        {
            setCheck(ui.audioMuteCheck, data->audioMuted);
            setSl(ui.gainSlider, data->audioGain);
        }

        // Label.
        std::string label;
        if (const HtmlMotionClip* o = tl->htmlMotion.Find(m_htmlSelId)) label = o->label;
        else if (const EditClip* c = te_html_ui::FindTransition(*tl, m_htmlSelId)) label = c->label;
        setText(ui.labelBox, mortalsc::Utf8ToWide(label));
        setEnabled(ui.labelBox, !busy);
    }
} // namespace mortalsc::ui
