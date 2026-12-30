#pragma once

// ---------------------------------------------------------------------------
// v0.12 visual layers editor UI (header-only, included at the bottom of
// TimelineEditorWindow.h like TimelineEditorSceneUi.h).
//
//   * Monitor overlay for the selected blur / spotlight / B-Roll / sticker
//     clip: drag inside = move, 8 handles = resize, canvas snapping to the
//     centre / edges and to the other clips of the same family (Alt skips).
//   * Right inspector section "视觉图层 (v0.12)": add buttons, one-click layer
//     organization, lane pinning, and the per-family property rows for the
//     selected clip (every change goes through the v0.8 history funnel; slider
//     gestures are debounced into one undo entry like the v0.10 scene edits).
//   * Timeline lane callbacks and the public automation API used by
//     --smoke-v12.
// ---------------------------------------------------------------------------

namespace mortalsc::ui
{
    namespace te_visual_ui
    {
        // Pick a sticker image (PNG / JPG / JPEG / WebP / GIF) via IFileOpenDialog.
        inline std::string PickImageFileUtf8(HWND owner)
        {
            std::string chosen;
            winrt::com_ptr<IFileOpenDialog> dlg;
            HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.put()));
            if (FAILED(hr) || !dlg) return chosen;
            DWORD opts = 0;
            if (SUCCEEDED(dlg->GetOptions(&opts)))
            {
                dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
            }
            const std::wstring specLabel0 = TrSource(L"图片 (PNG / JPG / WebP / GIF)");
            const std::wstring specLabel1 = TrSource(L"所有文件 (*.*)");
            const COMDLG_FILTERSPEC spec[] = {
                { specLabel0.c_str(), L"*.png;*.jpg;*.jpeg;*.webp;*.gif" },
                { specLabel1.c_str(), L"*.*" },
            };
            dlg->SetFileTypes(2, spec);
            dlg->SetTitle(TrSource(L"选择贴纸图片（将复制到工程包内）").c_str());
            if (owner) dlg->Show(owner);
            else dlg->Show(nullptr);
            PWSTR path = nullptr;
            winrt::com_ptr<IShellItem> item;
            hr = dlg->GetResult(item.put());
            if (SUCCEEDED(hr) && item)
            {
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path)
                {
                    chosen = mortalsc::WideToUtf8(path);
                    CoTaskMemFree(path);
                }
            }
            return chosen;
        }

        // Effective corner radius (DIPs) of a visual clip box for the overlay.
        // Same definitions as the compositor: privacy shapes use the
        // [0, 0.5) -> capsule scale (>= 0.5 = ellipse, approximated by a full
        // capsule), stickers and rounded PiPs use cornerRadius in [0, 1] of
        // half the shorter side (1 = full capsule).
        inline double OverlayCornerRadiusDip(VisualClipFamily family, const OverlayVideoClip* overlay,
            double cornerRadius, OverlayMaskShape mask, double w, double h) noexcept
        {
            if (family == VisualClipFamily::Overlay)
            {
                if (mask == OverlayMaskShape::Circle) return (std::min)(w, h) * 0.5;
                if (mask == OverlayMaskShape::Rounded) return LayerCornerRadiusPx(cornerRadius, w, h);
                return 0.0;
            }
            (void)overlay;
            if (family == VisualClipFamily::Sticker) return LayerCornerRadiusPx(cornerRadius, w, h);
            return PrivacyCornerRadiusPx(cornerRadius, w, h);
        }
    } // namespace te_visual_ui

    // -----------------------------------------------------------------------
    // Monitor overlay for the selected visual clip
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::BuildVisualOverlays()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        namespace inp = te::inp;
        auto weak = weak_from_this();
        auto alive = m_alive;
        auto& vo = m_visualOverlay;
        const te::wui::Color accent = te::TeArgb(255, 167, 139, 250);

        vo.canvas = c::Canvas{};
        vo.canvas.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        vo.canvas.VerticalAlignment(x::VerticalAlignment::Stretch);
        vo.canvas.Background(te::TeBrush(te::TeArgb(1, 0, 0, 0))); // transparent hit target
        vo.canvas.Visibility(x::Visibility::Collapsed);
        vo.canvas.IsHitTestVisible(false);
        vo.canvas.SizeChanged([weak, alive](te::wf::IInspectable const&, x::SizeChangedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->SetCanvasRectClip(self->m_visualOverlay.canvas, e.NewSize().Width, e.NewSize().Height);
            self->UpdateVisualOverlays();
        });

        for (int i = 0; i < 4; ++i)
        {
            vo.guides[i] = s::Line{};
            vo.guides[i].Stroke(te::TeBrush(te::TeArgb(220, 255, 255, 255)));
            vo.guides[i].StrokeThickness(1.0);
            vo.guides[i].IsHitTestVisible(false);
            vo.canvas.Children().Append(vo.guides[i]);
        }

        vo.box = s::Rectangle{};
        vo.box.Fill(te::TeBrush(te::TeWithAlpha(accent, 36)));
        vo.box.Stroke(te::TeBrush(accent));
        vo.box.StrokeThickness(2.0);
        vo.box.IsHitTestVisible(false);
        vo.canvas.Children().Append(vo.box);

        for (int i = 0; i < 8; ++i)
        {
            vo.handles[i] = s::Rectangle{};
            vo.handles[i].Width(9.0);
            vo.handles[i].Height(9.0);
            vo.handles[i].RadiusX(2.0);
            vo.handles[i].RadiusY(2.0);
            vo.handles[i].Fill(te::TeBrush(te::TeArgb(255, 255, 255, 255)));
            vo.handles[i].Stroke(te::TeBrush(accent));
            vo.handles[i].StrokeThickness(1.5);
            vo.handles[i].IsHitTestVisible(false);
            vo.canvas.Children().Append(vo.handles[i]);
        }

        vo.tagBg = c::Border{};
        vo.tagBg.Background(m_theme.card);
        vo.tagBg.BorderBrush(te::TeBrush(accent));
        vo.tagBg.BorderThickness(x::Thickness{ 1, 1, 1, 1 });
        vo.tagBg.CornerRadius(x::CornerRadius{ 4, 4, 4, 4 });
        vo.tagBg.Padding(x::Thickness{ 6, 1, 6, 1 });
        vo.tag = te::TeText(m_theme, L"", 10.0, false, false);
        vo.tag.Foreground(m_theme.textPrimary);
        vo.tagBg.Child(vo.tag);
        vo.tagBg.IsHitTestVisible(false);
        c::Canvas::SetZIndex(vo.tagBg, 40);
        vo.canvas.Children().Append(vo.tagBg);

        // Geometry of the selected clip in overlay DIPs (false when none).
        const auto selectedBox = [this](NormalizedRect2D& outRect, bool& outSourceSpace, VisualClipFamily& outFamily,
            te_visual_ui::VisualSourceMap& outMap, te::wf::Rect& outDip) -> bool
        {
            if (!m_timeline || m_visualSelId.empty() || !te_visual_ui::ClipExists(*m_timeline, m_visualSelId)) return false;
            const double bw = m_monitorFrameW;
            const double bh = m_monitorFrameH;
            if (!(bw > 4.0) || !(bh > 4.0)) return false;
            outFamily = te_visual_ui::FamilyOf(*m_timeline, m_visualSelId);
            outSourceSpace = outFamily == VisualClipFamily::Blur || outFamily == VisualClipFamily::Spotlight
                || te_visual_ui::FollowMotionOf(*m_timeline, m_visualSelId);
            const uint32_t cw = m_previewW > 0 ? m_previewW : (m_primaryW > 0 ? m_primaryW : 1920u);
            const uint32_t ch = m_previewH > 0 ? m_previewH : (m_primaryH > 0 ? m_primaryH : 1080u);
            outMap = te_visual_ui::VisualSourceMapAt(*m_timeline, m_playhead100ns, cw, ch, m_primaryW, m_primaryH);
            outRect = te_visual_ui::RectOf(*m_timeline, m_visualSelId);
            const te_scene::OverlayRectDip box = te_scene::NormToBoardDip(
                te_visual_ui::ToCanvasNorm(outRect, outSourceSpace, outMap), bw, bh);
            outDip = te::wf::Rect{ static_cast<float>(box.left), static_cast<float>(box.top),
                static_cast<float>(box.width), static_cast<float>(box.height) };
            return box.valid;
        };

        vo.canvas.PointerPressed([weak, alive, selectedBox](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (self->m_exportState == ExportState::Running) return;
            const auto pt = e.GetCurrentPoint(self->m_visualOverlay.canvas);
            if (!pt.Properties().IsLeftButtonPressed()) return;
            NormalizedRect2D rect{};
            bool sourceSpace = false;
            VisualClipFamily family = VisualClipFamily::Blur;
            te_visual_ui::VisualSourceMap map{};
            te::wf::Rect dip{};
            if (!selectedBox(rect, sourceSpace, family, map, dip)) return;
            const te_scene::OverlayRectDip box{ true, dip.X, dip.Y, dip.Width, dip.Height };
            const CropDragHandle h = te_scene::HitTestCropHandle(pt.Position().X, pt.Position().Y, box, 12.0);
            if (h == CropDragHandle::None) return;
            self->m_visualDragging = true;
            self->m_visualDragHandle = h;
            self->m_visualDragStartRect = rect;
            self->m_visualDragStartX = pt.Position().X;
            self->m_visualDragStartY = pt.Position().Y;
            self->m_visualSnap = CanvasSnapResult{};
            try { self->m_visualOverlay.canvas.CapturePointer(e.Pointer()); } catch (...) {}
            e.Handled(true);
        });

        vo.canvas.PointerMoved([weak, alive, selectedBox](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (!self->m_visualDragging || !self->m_timeline) return;
            NormalizedRect2D rect{};
            bool sourceSpace = false;
            VisualClipFamily family = VisualClipFamily::Blur;
            te_visual_ui::VisualSourceMap map{};
            te::wf::Rect dip{};
            if (!selectedBox(rect, sourceSpace, family, map, dip)) return;
            const double bw = self->m_monitorFrameW;
            const double bh = self->m_monitorFrameH;
            const auto pos = e.GetCurrentPoint(self->m_visualOverlay.canvas).Position();
            double dxN = (pos.X - self->m_visualDragStartX) / bw;
            double dyN = (pos.Y - self->m_visualDragStartY) / bh;
            te_visual_ui::CanvasDeltaToSource(dxN, dyN, sourceSpace, map);
            // Alt skips snapping (same rule as the canvas guides).
            const bool snap = self->m_layout.snapEnabled && !te_detail::IsKeyDown(VK_MENU);
            const te_visual_ui::VisualDragResult res = te_visual_ui::DragVisualRect(
                *self->m_timeline, family, self->m_visualSelId, self->m_visualDragStartRect, self->m_visualDragHandle,
                dxN, dyN, sourceSpace, snap);
            self->m_visualSnap = res.snap;
            self->SetVisualRectLive(self->m_visualSelId, res.rect, TrS("已调整视觉图层位置"));
            e.Handled(true);
        });

        auto endDrag = [weak, alive](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (!self->m_visualDragging) return;
            self->m_visualDragging = false;
            self->m_visualDragHandle = CropDragHandle::None;
            try { self->m_visualOverlay.canvas.ReleasePointerCapture(e.Pointer()); } catch (...) {}
            self->CommitVisualLive();
            e.Handled(true);
        };
        vo.canvas.PointerReleased(endDrag);
        vo.canvas.PointerCanceled(endDrag);
        vo.canvas.PointerCaptureLost([weak, alive](te::wf::IInspectable const&, te::wf::IInspectable const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (self->m_visualDragging)
            {
                self->m_visualDragging = false;
                self->m_visualDragHandle = CropDragHandle::None;
                self->CommitVisualLive();
            }
        });
    }

    inline void TimelineEditorWindow::UpdateVisualOverlays()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto& vo = m_visualOverlay;
        if (!vo.canvas || m_closed || m_closingStarted) return;
        const double bw = m_monitorFrameW;
        const double bh = m_monitorFrameH;
        const bool show = !m_visualSelId.empty() && m_timeline && bw > 4.0 && bh > 4.0
            && m_exportState != ExportState::Running && te_visual_ui::ClipExists(*m_timeline, m_visualSelId);
        vo.canvas.Visibility(show ? x::Visibility::Visible : x::Visibility::Collapsed);
        vo.canvas.IsHitTestVisible(show);
        if (!show)
        {
            if (m_visualDragging)
            {
                m_visualDragging = false;
                m_visualDragHandle = CropDragHandle::None;
            }
            return;
        }
        {
            const double aw = vo.canvas.ActualWidth();
            const double ah = vo.canvas.ActualHeight();
            SetCanvasRectClip(vo.canvas, aw > 0.5 ? aw : bw, ah > 0.5 ? ah : bh);
        }
        const VisualClipFamily family = te_visual_ui::FamilyOf(*m_timeline, m_visualSelId);
        const bool sourceSpace = family == VisualClipFamily::Blur || family == VisualClipFamily::Spotlight
            || te_visual_ui::FollowMotionOf(*m_timeline, m_visualSelId);
        const uint32_t cw = m_previewW > 0 ? m_previewW : (m_primaryW > 0 ? m_primaryW : 1920u);
        const uint32_t ch = m_previewH > 0 ? m_previewH : (m_primaryH > 0 ? m_primaryH : 1080u);
        const te_visual_ui::VisualSourceMap sourceMap =
            te_visual_ui::VisualSourceMapAt(*m_timeline, m_playhead100ns, cw, ch, m_primaryW, m_primaryH);
        const NormalizedRect2D canvasRect = te_visual_ui::ToCanvasNorm(
            te_visual_ui::RectOf(*m_timeline, m_visualSelId), sourceSpace, sourceMap);
        const double l = te::TeClamp(canvasRect.left * bw, 0.0, bw);
        const double t = te::TeClamp(canvasRect.top * bh, 0.0, bh);
        const double r = te::TeClamp(canvasRect.Right() * bw, l, bw);
        const double b = te::TeClamp(canvasRect.Bottom() * bh, t, bh);
        const double w = (std::max)(1.0, r - l);
        const double h = (std::max)(1.0, b - t);

        const OverlayVideoClip* overlay = m_timeline->visual.FindOverlay(m_visualSelId);
        double cornerRatio = 0.0;
        OverlayMaskShape mask = OverlayMaskShape::Rect;
        if (const BlurRegionClip* bl = m_timeline->visual.FindBlurRegion(m_visualSelId)) cornerRatio = bl->cornerRadius;
        else if (const SpotlightClip* sp = m_timeline->visual.FindSpotlight(m_visualSelId)) cornerRatio = sp->cornerRadius;
        else if (overlay) { cornerRatio = overlay->maskCornerRadius; mask = overlay->mask; }
        else if (const StickerClip* st = m_timeline->visual.FindSticker(m_visualSelId)) cornerRatio = st->cornerRadius;
        const double rad = te_visual_ui::OverlayCornerRadiusDip(family, overlay, cornerRatio, mask, w, h);

        c::Canvas::SetLeft(vo.box, l);
        c::Canvas::SetTop(vo.box, t);
        vo.box.Width(w);
        vo.box.Height(h);
        vo.box.RadiusX(rad);
        vo.box.RadiusY(rad);

        const double hx[8] = { l, r, l, r, (l + r) * 0.5, (l + r) * 0.5, l, r };
        const double hy[8] = { t, t, b, b, t, b, (t + b) * 0.5, (t + b) * 0.5 };
        for (int i = 0; i < 8; ++i)
        {
            c::Canvas::SetLeft(vo.handles[i], hx[i] - 4.5);
            c::Canvas::SetTop(vo.handles[i], hy[i] - 4.5);
        }

        // Snapped guide highlights (up to two vertical + two horizontal).
        int vCount = 0;
        int hCount = 0;
        const auto canvasX = [&](double norm) { return te::TeClamp(te_visual_ui::ToCanvasNorm(NormalizedRect2D{ norm, 0.0, 0.0, 0.0 }, sourceSpace, sourceMap).left, 0.0, 1.0) * bw; };
        const auto canvasY = [&](double norm) { return te::TeClamp(te_visual_ui::ToCanvasNorm(NormalizedRect2D{ 0.0, norm, 0.0, 0.0 }, sourceSpace, sourceMap).top, 0.0, 1.0) * bh; };
        if (m_visualDragging)
        {
            if (m_visualSnap.snappedX)
            {
                for (double gx : m_visualSnap.hitVertical)
                {
                    if (vCount >= 2) break;
                    const double x = canvasX(gx);
                    vo.guides[vCount].X1(x); vo.guides[vCount].Y1(0.0); vo.guides[vCount].X2(x); vo.guides[vCount].Y2(bh);
                    vo.guides[vCount].Visibility(x::Visibility::Visible);
                    ++vCount;
                }
            }
            if (m_visualSnap.snappedY)
            {
                for (double gy : m_visualSnap.hitHorizontal)
                {
                    if (hCount >= 2) break;
                    const double y = canvasY(gy);
                    vo.guides[2 + hCount].X1(0.0); vo.guides[2 + hCount].Y1(y); vo.guides[2 + hCount].X2(bw); vo.guides[2 + hCount].Y2(y);
                    vo.guides[2 + hCount].Visibility(x::Visibility::Visible);
                    ++hCount;
                }
            }
        }
        for (int i = vCount; i < 2; ++i) vo.guides[i].Visibility(x::Visibility::Collapsed);
        for (int i = hCount; i < 2; ++i) vo.guides[2 + i].Visibility(x::Visibility::Collapsed);

        if (vo.tag)
        {
            const int track = te_visual_ui::TrackOf(*m_timeline, m_visualSelId);
            std::wstring text = te_visual_ui::FamilyLabel(family) + TrSource(L" \u00B7 \u56FE\u5C42 ") + std::to_wstring(track + 1);
            if (sourceSpace) text += TrSource(L" \u00B7 \u6E90\u5750\u6807");
            vo.tag.Text(winrt::hstring(text));
            // Above the box when there is room, else inside at the top.
            const double tagH = 20.0;
            double tagTop = t - tagH - 2.0;
            if (tagTop < 0.0) tagTop = t + 4.0;
            c::Canvas::SetLeft(vo.tagBg, l);
            c::Canvas::SetTop(vo.tagBg, tagTop);
            c::Canvas::SetZIndex(vo.tagBg, 40);
        }
    }

    // -----------------------------------------------------------------------
    // Live edits (debounced through the same timer as the v0.10 scene edits)
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::ApplyVisualLive(Result<EditTimeline> next, const std::string& status)
    {
        if (!next.Ok())
        {
            if (!status.empty() && !next.error.message.empty()) SetStatus(status + TrS("失败：") + next.error.message);
            return;
        }
        ApplySceneLive(std::move(next.value), status);
        UpdateVisualOverlays();
        if (m_visualUi.rectText && m_timeline && !m_visualSelId.empty())
        {
            m_visualUi.rectText.Text(winrt::hstring(te_visual_ui::RectText(te_visual_ui::RectOf(*m_timeline, m_visualSelId))));
        }
    }

    inline void TimelineEditorWindow::CommitVisualLive()
    {
        CommitSceneLive();
        UpdateVisualInspector();
    }

    inline bool TimelineEditorWindow::SetVisualRect(const std::string& id, const NormalizedRect2D& rect)
    {
        if (!m_timeline || !te_visual_ui::ClipExists(*m_timeline, id)) return false;
        Result<EditTimeline> r = te_visual_ui::WithRect(*m_timeline, id, rect);
        if (!r.Ok())
        {
            SetStatus(TrS("视觉图层位置无效：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已调整视觉图层位置"));
        UpdateVisualInspector();
        return true;
    }

    inline void TimelineEditorWindow::SetVisualRectLive(const std::string& id, const NormalizedRect2D& rect, const std::string& status)
    {
        if (!m_timeline || !te_visual_ui::ClipExists(*m_timeline, id)) return;
        ApplyVisualLive(te_visual_ui::WithRect(*m_timeline, id, rect), status);
    }

    // -----------------------------------------------------------------------
    // Timeline lane callbacks
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::OnVisualClipClicked(VisualLaneFamily /*family*/, const std::string& id, bool ctrl)
    {
        if (ctrl && m_visualSelId == id)
        {
            ClearVisualSelection();
        }
        else
        {
            SelectVisualClip(id);
        }
    }

    inline void TimelineEditorWindow::OnVisualLaneCreate(VisualLaneFamily family, int64_t start100ns, int64_t duration100ns)
    {
        const double durSec = duration100ns > 0 ? te_motion::ToSec(duration100ns) : te_visual_ui::DefaultDurationSec(Duration100ns(), start100ns);
        if (family == VisualLaneFamily::Privacy)
        {
            AddBlurAt(start100ns, durSec, nullptr);
            return;
        }
        // Visual lane: a B-Roll from the first video source, else a sticker.
        std::string sourceId;
        if (m_timeline && !m_timeline->sources.empty()) sourceId = m_timeline->sources.front().id;
        if (!sourceId.empty())
        {
            AddOverlayFromSource(sourceId, start100ns, durSec, nullptr);
            return;
        }
        const std::string image = te_visual_ui::PickImageFileUtf8(m_hwnd);
        if (image.empty())
        {
            SetStatus(TrS("请先在媒体区导入视频源，或选择一张贴纸图片"));
            return;
        }
        AddStickerFromImage(image, start100ns, durSec, nullptr);
    }

    inline void TimelineEditorWindow::OnVisualClipDrag(VisualLaneFamily /*family*/, const std::string& id, int64_t start100ns, int64_t duration100ns, bool final)
    {
        if (!m_timeline) return;
        Result<EditTimeline> r = te_visual_ui::WithTiming(*m_timeline, id, start100ns, duration100ns);
        if (!r.Ok()) return;
        if (final)
        {
            ApplyVisualLive(std::move(r), TrS("已调整视觉图层时机"));
            CommitVisualLive();
        }
        else
        {
            ApplyVisualLive(std::move(r), TrS("已调整视觉图层时机"));
        }
    }

    // -----------------------------------------------------------------------
    // Selection
    // -----------------------------------------------------------------------

    inline bool TimelineEditorWindow::SelectVisualClip(const std::string& id)
    {
        if (!m_timeline || !te_visual_ui::ClipExists(*m_timeline, id)) return false;
        m_visualSelId = id;
        m_pendingVisualSelId.clear();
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
        // v0.11: exclusive with the audio clip selection as well.
        if (!m_audioSelId.empty()) ClearAudioSelection();
        // v0.13: exclusive with the subtitle cue selection as well.
        if (!m_subSelId.empty()) ClearSubtitleSelection();
        // v0.14: exclusive with the HTML motion clip selection as well.
        m_pendingHtmlSelId.clear();
        if (!m_htmlSelId.empty()) ClearHtmlSelection();
        m_timelineCtl.SetVisualSelection(id);
        const int64_t start = te_visual_ui::StartOf(*m_timeline, id);
        const int64_t end = start + te_visual_ui::DurationOf(*m_timeline, id);
        if (m_playhead100ns < start || m_playhead100ns >= end) SetPlayhead100ns(start);
        UpdateInspector();
        UpdateToolbarState();
        UpdateSceneOverlays();
        return true;
    }

    inline void TimelineEditorWindow::ClearVisualSelection()
    {
        if (m_visualSelId.empty()) return;
        m_visualSelId.clear();
        m_visualDragging = false;
        m_visualDragHandle = CropDragHandle::None;
        m_timelineCtl.SetVisualSelection(std::string());
        UpdateInspector();
        UpdateToolbarState();
        UpdateSceneOverlays();
    }

    // -----------------------------------------------------------------------
    // Add / remove / organize / layer order
    // -----------------------------------------------------------------------

    inline bool TimelineEditorWindow::AddVisualClipTiming(int64_t start100ns, double durationSec, int64_t* outStart, int64_t* outDur) const noexcept
    {
        const int64_t total = Duration100ns();
        const int64_t minDur = te::TeSecTo100(te::kTeVisualMinClipSec);
        int64_t dur = te_motion::SecTo100(durationSec);
        if (dur < minDur) dur = minDur;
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

    inline int TimelineEditorWindow::FreeTrackFor(VisualClipFamily family, int64_t start100ns, int64_t end100ns, const std::string& excludeId) const noexcept
    {
        std::vector<std::vector<std::pair<int64_t, int64_t>>> placed(static_cast<size_t>(kVisualMaxTracks));
        if (m_timeline)
        {
            const auto add = [&](const auto& clips)
            {
                for (const auto& c : clips)
                {
                    if (c.id == excludeId) continue;
                    placed[static_cast<size_t>(std::clamp(c.track, 0, kVisualMaxTracks - 1))].emplace_back(c.start100ns, c.End100ns());
                }
            };
            switch (family)
            {
            case VisualClipFamily::Blur: add(m_timeline->visual.blurRegions); break;
            case VisualClipFamily::Spotlight: add(m_timeline->visual.spotlights); break;
            case VisualClipFamily::Overlay: add(m_timeline->visual.overlays); break;
            default: add(m_timeline->visual.stickers); break;
            }
        }
        return AssignLowestFreeTrack(start100ns, end100ns, placed);
    }

    inline bool TimelineEditorWindow::AddBlurAt(int64_t start100ns, double durationSec, std::string* outId)
    {
        if (!m_timeline) return false;
        int64_t start = 0;
        int64_t dur = 0;
        if (!AddVisualClipTiming(start100ns, durationSec, &start, &dur))
        {
            SetStatus(TrS("时间线太短，无法新建模糊遮罩"));
            return false;
        }
        BlurRegionClip c{};
        c.id = MakeUniqueVisualClipId(*m_timeline, VisualClipFamily::Blur);
        c.start100ns = start;
        c.duration100ns = dur;
        c.track = FreeTrackFor(VisualClipFamily::Blur, start, start + dur, std::string());
        const std::string id = c.id;
        auto r = AddBlurRegionClip(*m_timeline, std::move(c));
        if (!r.Ok())
        {
            SetStatus(TrS("新建模糊遮罩失败：") + r.error.message);
            return false;
        }
        m_pendingVisualSelId = id;
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已新建模糊遮罩"));
        if (outId) *outId = id;
        return true;
    }

    inline bool TimelineEditorWindow::AddSpotlightAt(int64_t start100ns, double durationSec, std::string* outId)
    {
        if (!m_timeline) return false;
        int64_t start = 0;
        int64_t dur = 0;
        if (!AddVisualClipTiming(start100ns, durationSec, &start, &dur))
        {
            SetStatus(TrS("时间线太短，无法新建聚光"));
            return false;
        }
        SpotlightClip c{};
        c.id = MakeUniqueVisualClipId(*m_timeline, VisualClipFamily::Spotlight);
        c.start100ns = start;
        c.duration100ns = dur;
        c.track = FreeTrackFor(VisualClipFamily::Spotlight, start, start + dur, std::string());
        const std::string id = c.id;
        auto r = AddSpotlightClip(*m_timeline, std::move(c));
        if (!r.Ok())
        {
            SetStatus(TrS("新建聚光失败：") + r.error.message);
            return false;
        }
        m_pendingVisualSelId = id;
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已新建聚光"));
        if (outId) *outId = id;
        return true;
    }

    inline bool TimelineEditorWindow::AddOverlayFromSource(const std::string& sourceId, int64_t start100ns, double durationSec, std::string* outId)
    {
        if (!m_timeline) return false;
        std::string sid = sourceId;
        if (sid.empty() && !m_timeline->sources.empty()) sid = m_timeline->sources.front().id;
        if (sid.empty() || !m_timeline->FindSource(sid))
        {
            SetStatus(TrS("请先在媒体区导入一个视频源"));
            return false;
        }
        int64_t start = 0;
        int64_t dur = 0;
        if (!AddVisualClipTiming(start100ns, durationSec, &start, &dur))
        {
            SetStatus(TrS("时间线太短，无法添加 B-Roll 视频"));
            return false;
        }
        OverlayVideoClip c{};
        c.id = MakeUniqueVisualClipId(*m_timeline, VisualClipFamily::Overlay);
        c.start100ns = start;
        c.duration100ns = dur;
        c.track = FreeTrackFor(VisualClipFamily::Overlay, start, start + dur, std::string());
        c.sourceId = sid;
        const std::string id = c.id;
        auto r = AddOverlayVideoClip(*m_timeline, std::move(c));
        if (!r.Ok())
        {
            SetStatus(TrS("添加 B-Roll 视频失败：") + r.error.message);
            return false;
        }
        m_pendingVisualSelId = id;
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已添加 B-Roll 画中画视频"));
        if (outId) *outId = id;
        return true;
    }

    inline bool TimelineEditorWindow::AddStickerFromImage(const std::string& imagePathUtf8, int64_t start100ns, double durationSec, std::string* outId)
    {
        if (!m_timeline) return false;
        if (imagePathUtf8.empty())
        {
            SetStatus(TrS("贴纸图片路径为空"));
            return false;
        }
        // Validate the timing before touching the package so a rejected add
        // never leaves a copied image behind.
        int64_t start = 0;
        int64_t dur = 0;
        if (!AddVisualClipTiming(start100ns, durationSec, &start, &dur))
        {
            SetStatus(TrS("时间线太短，无法添加贴纸"));
            return false;
        }
        // Local project reference only: the image is copied into <pkg>/stickers.
        bool createdNew = false;
        auto copy = CopyStickerIntoPackage(m_packageDirUtf8, imagePathUtf8, &createdNew);
        if (!copy.Ok())
        {
            SetStatus(TrS("贴纸导入失败：") + copy.error.message);
            return false;
        }
        // If the clip is rejected below, remove the copy made just now (an
        // existing package image that was reused is left alone).
        auto removeFreshCopy = [&]() {
            if (!createdNew) return;
            std::error_code ec;
            std::filesystem::remove(PathFromUtf8(m_packageDirUtf8) / PathFromUtf8(copy.value), ec);
        };
        StickerClip c{};
        c.id = MakeUniqueVisualClipId(*m_timeline, VisualClipFamily::Sticker);
        c.start100ns = start;
        c.duration100ns = dur;
        c.track = FreeTrackFor(VisualClipFamily::Sticker, start, start + dur, std::string());
        c.imagePath = copy.value;
        // Remembered preference (last used sticker animation / hide-below).
        c.enterAnimation = static_cast<StickerAnimation>(std::clamp(m_layout.stickerEnterAnimation, 0, 11));
        c.exitAnimation = static_cast<StickerAnimation>(std::clamp(m_layout.stickerExitAnimation, 0, 11));
        c.hideLayersBelow = m_layout.stickerHideBelow;
        const std::string id = c.id;
        auto r = AddStickerClip(*m_timeline, std::move(c));
        if (!r.Ok())
        {
            removeFreshCopy();
            SetStatus(TrS("添加贴纸失败：") + r.error.message);
            return false;
        }
        m_pendingVisualSelId = id;
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已添加贴纸"));
        if (outId) *outId = id;
        return true;
    }

    inline bool TimelineEditorWindow::RemoveVisualClipSelected()
    {
        if (!m_timeline || m_visualSelId.empty()) return false;
        const std::string id = m_visualSelId;
        const VisualClipFamily f = te_visual_ui::FamilyOf(*m_timeline, id);
        Result<EditTimeline> r = Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("视觉图层中不存在 ID 为 \"") + id + TrS("\" 的片段。"));
        switch (f)
        {
        case VisualClipFamily::Blur: r = RemoveBlurRegionClip(*m_timeline, id); break;
        case VisualClipFamily::Spotlight: r = RemoveSpotlightClip(*m_timeline, id); break;
        case VisualClipFamily::Overlay: r = RemoveOverlayVideoClip(*m_timeline, id); break;
        default: r = RemoveStickerClip(*m_timeline, id); break;
        }
        if (!r.Ok())
        {
            SetStatus(TrS("删除视觉图层失败：") + r.error.message);
            return false;
        }
        m_visualSelId.clear();
        m_visualDragging = false;
        m_visualDragHandle = CropDragHandle::None;
        m_timelineCtl.SetVisualSelection(std::string());
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已删除视觉图层"));
        return true;
    }

    inline bool TimelineEditorWindow::OrganizeVisualLayersSelected()
    {
        if (!m_timeline) return false;
        size_t changed = 0;
        auto r = OrganizeVisualLayers(*m_timeline, &changed);
        if (!r.Ok())
        {
            SetStatus(TrS("整理图层失败：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true,
            changed == 0 ? TrS("图层已是整理后的顺序") : TrS("已整理视觉图层顺序"));
        return true;
    }

    inline bool TimelineEditorWindow::SetVisualTrack(const std::string& id, int track)
    {
        if (!m_timeline || !te_visual_ui::ClipExists(*m_timeline, id)) return false;
        Result<EditTimeline> r = te_visual_ui::WithTrack(*m_timeline, id, track);
        if (!r.Ok())
        {
            SetStatus(TrS("视觉图层轨道无效：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已调整图层顺序"));
        UpdateVisualInspector();
        return true;
    }

    inline bool TimelineEditorWindow::SetVisualTrackSelected(int newTrack)
    {
        if (!m_timeline || m_visualSelId.empty()) return false;
        const int track = std::clamp(newTrack, 0, kVisualMaxTracks - 1);
        auto r = te_visual_ui::WithTrack(*m_timeline, m_visualSelId, track);
        if (!r.Ok()) return false;
        ApplyVisualLive(std::move(r), TrS("已调整图层顺序"));
        CommitVisualLive();
        return true;
    }

    inline int TimelineEditorWindow::VisualClipCount() const noexcept
    {
        return m_timeline ? static_cast<int>(m_timeline->visual.ClipCount()) : 0;
    }

    inline std::string TimelineEditorWindow::VisualSummaryUtf8() const
    {
        if (!m_timeline) return "visual:none";
        const VisualTrack& v = m_timeline->visual;
        std::ostringstream oss;
        oss << "blur=" << v.blurRegions.size() << " spot=" << v.spotlights.size()
            << " ovl=" << v.overlays.size() << " stk=" << v.stickers.size()
            << " above=" << (v.overlaysAboveCamera ? 1 : 0)
            << " sel=" << (m_visualSelId.empty() ? "-" : m_visualSelId);
        return oss.str();
    }

    inline bool TimelineEditorWindow::ProbeVisualRadiusSlider(double& outValue) const noexcept
    {
        outValue = 0.0;
        if (!m_timeline || m_visualSelId.empty() || !m_visualUi.radiusRow || !m_visualUi.radiusSlider.slider) return false;
        if (m_visualUi.radiusRow.Visibility() != te::xaml::Visibility::Visible) return false;
        outValue = m_visualUi.radiusSlider.slider.Value();
        return true;
    }

    inline void TimelineEditorWindow::SetVisualLanesPinned(bool pinned)
    {
        m_layout.visualLanesPinned = pinned;
        m_timelineCtl.SetVisualLanesPinned(pinned);
        UpdateVisualInspector();
        SchedulePersistLayout();
    }

    // -----------------------------------------------------------------------
    // Right Inspector: v0.12 visual layers section
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::BuildVisualInspector(te::ctl::StackPanel& body)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto& ui = m_visualUi;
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

        ui.section = te::TeStack(c::Orientation::Vertical, 6);
        ui.section.Children().Append(MakeSectionTitle(TrSource(L"视觉图层 (v0.12)")));

        // ---- 1. Add / organize card ----
        ui.addCard = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
        {
            auto addBody = te::TeStack(c::Orientation::Vertical, 6);
            addBody.Children().Append(te::TeText(m_theme, L"隐私遮罩与视觉叠加", 11.5, false));
            auto intro = te::TeText(m_theme,
                TrSource(L"模糊 / 聚光在时间范围内遮住画面（源坐标，跟随自动缩放与 3D 运镜）；B-Roll 视频与图片贴纸作为独立图层叠加，预览与导出逐帧一致。"),
                10.5, true);
            intro.TextWrapping(x::TextWrapping::Wrap);
            addBody.Children().Append(intro);

            auto row1 = te::TeStack(c::Orientation::Horizontal, 6);
            ui.addBlurBtn = te::TeButton(m_theme, L"新建模糊遮罩", m_theme.secondaryStyle, 11.0);
            ui.addBlurBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            ui.addSpotlightBtn = te::TeButton(m_theme, L"新建聚光", m_theme.secondaryStyle, 11.0);
            ui.addSpotlightBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            row1.Children().Append(ui.addBlurBtn);
            row1.Children().Append(ui.addSpotlightBtn);
            addBody.Children().Append(row1);

            auto row2 = te::TeStack(c::Orientation::Horizontal, 6);
            ui.addOverlayBtn = te::TeButton(m_theme, L"添加 B-Roll 视频", m_theme.secondaryStyle, 11.0);
            ui.addOverlayBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            ui.addStickerBtn = te::TeButton(m_theme, L"添加贴纸图片…", m_theme.secondaryStyle, 11.0);
            ui.addStickerBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            row2.Children().Append(ui.addOverlayBtn);
            row2.Children().Append(ui.addStickerBtn);
            addBody.Children().Append(row2);

            auto row3 = te::TeStack(c::Orientation::Horizontal, 6);
            ui.organizeBtn = te::TeButton(m_theme, L"一键整理图层", m_theme.ghostStyle, 11.0);
            ui.organizeBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            ui.pinLanesBtn = te::TeButton(m_theme, L"固定显示图层轨道", m_theme.ghostStyle, 11.0);
            ui.pinLanesBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            row3.Children().Append(ui.organizeBtn);
            row3.Children().Append(ui.pinLanesBtn);
            addBody.Children().Append(row3);

            ui.aboveCameraCheck = c::CheckBox{};
            ui.aboveCameraCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"B-Roll / 贴纸显示在摄像头画面之上"))));
            ui.aboveCameraCheck.FontSize(11.0);
            addBody.Children().Append(ui.aboveCameraCheck);

            ui.infoText = te::TeText(m_theme, L"", 10.5, true);
            ui.infoText.TextWrapping(x::TextWrapping::Wrap);
            addBody.Children().Append(ui.infoText);
            ui.addCard.Child(addBody);
        }
        ui.section.Children().Append(ui.addCard);

        hookBtn(ui.addBlurBtn, [this]()
        {
            AddBlurAt(m_playhead100ns, te_visual_ui::DefaultDurationSec(Duration100ns(), m_playhead100ns), nullptr);
        });
        hookBtn(ui.addSpotlightBtn, [this]()
        {
            AddSpotlightAt(m_playhead100ns, te_visual_ui::DefaultDurationSec(Duration100ns(), m_playhead100ns), nullptr);
        });
        hookBtn(ui.addOverlayBtn, [this]()
        {
            AddOverlayFromSource(std::string(), m_playhead100ns, te_visual_ui::DefaultDurationSec(Duration100ns(), m_playhead100ns), nullptr);
        });
        hookBtn(ui.addStickerBtn, [this]()
        {
            const std::string image = te_visual_ui::PickImageFileUtf8(m_hwnd);
            if (image.empty()) return;
            AddStickerFromImage(image, m_playhead100ns, te_visual_ui::DefaultDurationSec(Duration100ns(), m_playhead100ns), nullptr);
        });
        hookBtn(ui.organizeBtn, [this]() { OrganizeVisualLayersSelected(); });
        hookBtn(ui.pinLanesBtn, [this]() { SetVisualLanesPinned(!m_timelineCtl.VisualLanesPinned()); });
        hookCheck(ui.aboveCameraCheck, [this](bool on)
        {
            if (!m_timeline) return;
            auto r = SetVisualOverlaysAboveCamera(*m_timeline, on);
            if (r.Ok()) ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, on ? TrS("叠加图层已置于摄像头之上") : TrS("叠加图层已置于摄像头之下"));
        });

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
            ui.deleteBtn = te::TeButton(m_theme, L"删除", m_theme.dangerStyle, 11.0);
            ui.deleteBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            c::Grid::SetColumn(ui.deleteBtn, 1);
            header.Children().Append(ui.deleteBtn);
            clipBody.Children().Append(header);

            auto layerRow = te::TeStack(c::Orientation::Horizontal, 6);
            ui.layerUpBtn = te::TeButton(m_theme, L"上移图层", m_theme.ghostStyle, 11.0);
            ui.layerUpBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            ui.layerDownBtn = te::TeButton(m_theme, L"下移图层", m_theme.ghostStyle, 11.0);
            ui.layerDownBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
            ui.layerText = te::TeText(m_theme, L"", 10.5, true);
            ui.layerText.VerticalAlignment(x::VerticalAlignment::Center);
            layerRow.Children().Append(ui.layerUpBtn);
            layerRow.Children().Append(ui.layerDownBtn);
            layerRow.Children().Append(ui.layerText);
            clipBody.Children().Append(layerRow);

            ui.rectText = te::TeText(m_theme, L"", 10.5, true, true);
            ui.rectText.TextWrapping(x::TextWrapping::Wrap);
            clipBody.Children().Append(ui.rectText);

            // Position / size (canvas- or source-normalized; the monitor box drags the same values).
            const auto rectChanged = [this]()
            {
                if (!m_timeline || m_visualSelId.empty()) return;
                NormalizedRect2D r = te_visual_ui::RectOf(*m_timeline, m_visualSelId);
                r.left = te::TeClamp(m_visualUi.xSlider.slider ? m_visualUi.xSlider.slider.Value() : r.left, 0.0, 1.0);
                r.top = te::TeClamp(m_visualUi.ySlider.slider ? m_visualUi.ySlider.slider.Value() : r.top, 0.0, 1.0);
                r.width = te::TeClamp(m_visualUi.wSlider.slider ? m_visualUi.wSlider.slider.Value() : r.width, te_visual_ui::kVisualMinNormalizedSize, 1.0);
                r.height = te::TeClamp(m_visualUi.hSlider.slider ? m_visualUi.hSlider.slider.Value() : r.height, te_visual_ui::kVisualMinNormalizedSize, 1.0);
                r.left = std::min(r.left, 1.0 - r.width);
                r.top = std::min(r.top, 1.0 - r.height);
                SetVisualRectLive(m_visualSelId, r, TrS("已调整视觉图层位置"));
            };
            clipBody.Children().Append(sliderRow(TrSource(L"左 X"), ui.xSlider, 0.0, 1.0, 0.005, 2, [rectChanged](double) { rectChanged(); }));
            clipBody.Children().Append(sliderRow(TrSource(L"上 Y"), ui.ySlider, 0.0, 1.0, 0.005, 2, [rectChanged](double) { rectChanged(); }));
            clipBody.Children().Append(sliderRow(TrSource(L"宽 W"), ui.wSlider, 0.02, 1.0, 0.005, 2, [rectChanged](double) { rectChanged(); }));
            clipBody.Children().Append(sliderRow(TrSource(L"高 H"), ui.hSlider, 0.02, 1.0, 0.005, 2, [rectChanged](double) { rectChanged(); }));

            // Shared radius row: ONE slider for all four families (blur /
            // spotlight / sticker cornerRadius, overlay maskCornerRadius), so
            // the value the user sees is always the one UpdateVisualInspector
            // refreshes. Placed above the family-specific rows.
            ui.radiusRow = sliderRow(TrSource(L"圆角"), ui.radiusSlider, 0.0, 1.0, 0.01, 2, [this](double v)
            {
                if (m_updatingUi || !m_timeline || m_visualSelId.empty()) return;
                const VisualClipFamily f = te_visual_ui::FamilyOf(*m_timeline, m_visualSelId);
                switch (f)
                {
                case VisualClipFamily::Blur:
                {
                    BlurRegionClip next = *m_timeline->visual.FindBlurRegion(m_visualSelId);
                    next.cornerRadius = v;
                    ApplyVisualLive(UpdateBlurRegionClip(*m_timeline, next), TrS("已调整圆角"));
                    break;
                }
                case VisualClipFamily::Spotlight:
                {
                    SpotlightClip next = *m_timeline->visual.FindSpotlight(m_visualSelId);
                    next.cornerRadius = v;
                    ApplyVisualLive(UpdateSpotlightClip(*m_timeline, next), TrS("已调整圆角"));
                    break;
                }
                case VisualClipFamily::Overlay:
                {
                    OverlayVideoClip next = *m_timeline->visual.FindOverlay(m_visualSelId);
                    next.maskCornerRadius = v;
                    ApplyVisualLive(UpdateOverlayVideoClip(*m_timeline, next), TrS("已调整圆角"));
                    break;
                }
                case VisualClipFamily::Sticker:
                {
                    StickerClip next = *m_timeline->visual.FindSticker(m_visualSelId);
                    next.cornerRadius = v;
                    ApplyVisualLive(UpdateStickerClip(*m_timeline, next), TrS("已调整圆角"));
                    break;
                }
                }
            });
            clipBody.Children().Append(ui.radiusRow);

            // Blur rows
            ui.blurRows = te::TeStack(c::Orientation::Vertical, 6);
            ui.blurRows.Children().Append(sliderRow(TrSource(L"模糊强度"), ui.strengthSlider, 0.0, 1.0, 0.01, 2, [this](double v)
            {
                if (m_updatingUi || !m_timeline || m_visualSelId.empty()) return;
                if (const BlurRegionClip* b = m_timeline->visual.FindBlurRegion(m_visualSelId))
                {
                    BlurRegionClip next = *b;
                    next.blurStrength = v;
                    ApplyVisualLive(UpdateBlurRegionClip(*m_timeline, next), TrS("已调整模糊强度"));
                }
            }));
            clipBody.Children().Append(ui.blurRows);

            // Spotlight rows
            ui.spotRows = te::TeStack(c::Orientation::Vertical, 6);
            ui.spotRows.Children().Append(sliderRow(TrSource(L"暗化"), ui.dimmingSlider, 0.0, 1.0, 0.01, 2, [this](double v)
            {
                if (m_updatingUi || !m_timeline || m_visualSelId.empty()) return;
                if (const SpotlightClip* s = m_timeline->visual.FindSpotlight(m_visualSelId))
                {
                    SpotlightClip next = *s;
                    next.dimming = v;
                    ApplyVisualLive(UpdateSpotlightClip(*m_timeline, next), TrS("已调整聚光暗化"));
                }
            }));
            ui.spotRows.Children().Append(sliderRow(TrSource(L"集中度"), ui.concentrationSlider, 0.0, 1.0, 0.01, 2, [this](double v)
            {
                if (m_updatingUi || !m_timeline || m_visualSelId.empty()) return;
                if (const SpotlightClip* s = m_timeline->visual.FindSpotlight(m_visualSelId))
                {
                    SpotlightClip next = *s;
                    next.concentration = v;
                    ApplyVisualLive(UpdateSpotlightClip(*m_timeline, next), TrS("已调整聚光集中度"));
                }
            }));
            clipBody.Children().Append(ui.spotRows);

            // Fade in / out (all families)
            const auto fadeChanged = [this](bool fadeIn)
            {
                if (m_updatingUi || !m_timeline || m_visualSelId.empty()) return;
                const int64_t v = te_motion::SecTo100(fadeIn ? (m_visualUi.fadeInSlider.slider ? m_visualUi.fadeInSlider.slider.Value() : 0.0)
                    : (m_visualUi.fadeOutSlider.slider ? m_visualUi.fadeOutSlider.slider.Value() : 0.0));
                ApplyVisualLive(te_visual_ui::WithFade(*m_timeline, m_visualSelId, fadeIn ? v : -1, fadeIn ? -1 : v), fadeIn ? TrS("已调整淡入") : TrS("已调整淡出"));
            };
            clipBody.Children().Append(sliderRow(TrSource(L"淡入"), ui.fadeInSlider, 0.0, 5.0, 0.05, 2, [fadeChanged](double) { fadeChanged(true); }));
            clipBody.Children().Append(sliderRow(TrSource(L"淡出"), ui.fadeOutSlider, 0.0, 5.0, 0.05, 2, [fadeChanged](double) { fadeChanged(false); }));

            // Overlay (B-Roll) rows
            ui.overlayRows = te::TeStack(c::Orientation::Vertical, 6);
            makeCombo({}, ui.sourceCombo);
            ui.overlayRows.Children().Append(comboRow(TrSource(L"视频源"), ui.sourceCombo));
            makeCombo(te_visual_ui::MaskShapeNames(), ui.maskCombo);
            ui.overlayRows.Children().Append(comboRow(TrSource(L"遮罩"), ui.maskCombo));
            ui.overlayRows.Children().Append(sliderRow(TrSource(L"不透明度"), ui.opacitySlider, 0.0, 1.0, 0.01, 2, [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                if (const OverlayVideoClip* o = m_timeline->visual.FindOverlay(m_visualSelId))
                {
                    OverlayVideoClip next = *o;
                    next.opacity = v;
                    ApplyVisualLive(UpdateOverlayVideoClip(*m_timeline, next), TrS("已调整 B-Roll 不透明度"));
                }
            }));
            ui.overlayRows.Children().Append(sliderRow(TrSource(L"音量"), ui.volumeSlider, 0.0, 1.0, 0.01, 2, [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                if (const OverlayVideoClip* o = m_timeline->visual.FindOverlay(m_visualSelId))
                {
                    OverlayVideoClip next = *o;
                    next.volume = v;
                    ApplyVisualLive(UpdateOverlayVideoClip(*m_timeline, next), TrS("已调整 B-Roll 音量"));
                }
            }));
            ui.overlayRows.Children().Append(sliderRow(TrSource(L"速度"), ui.speedSlider, kVisualMinOverlaySpeed, kVisualMaxOverlaySpeed, 0.05, 2, [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                if (const OverlayVideoClip* o = m_timeline->visual.FindOverlay(m_visualSelId))
                {
                    OverlayVideoClip next = *o;
                    next.speed = v;
                    ApplyVisualLive(UpdateOverlayVideoClip(*m_timeline, next), TrS("已调整 B-Roll 速度"));
                }
            }));
            ui.followMotionCheck = c::CheckBox{};
            ui.followMotionCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"跟随画面运动（源坐标，随自动缩放 / 3D 运镜）"))));
            ui.followMotionCheck.FontSize(11.0);
            ui.overlayRows.Children().Append(ui.followMotionCheck);
            clipBody.Children().Append(ui.overlayRows);

            // Sticker rows
            ui.stickerRows = te::TeStack(c::Orientation::Vertical, 6);
            ui.stickerRows.Children().Append(sliderRow(TrSource(L"不透明度"), ui.stkOpacitySlider, 0.0, 1.0, 0.01, 2, [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                if (const StickerClip* s = m_timeline->visual.FindSticker(m_visualSelId))
                {
                    StickerClip next = *s;
                    next.opacity = v;
                    ApplyVisualLive(UpdateStickerClip(*m_timeline, next), TrS("已调整贴纸不透明度"));
                }
            }));
            ui.stickerRows.Children().Append(sliderRow(TrSource(L"旋转"), ui.rotationSlider, -360.0, 360.0, 1.0, 0, [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                if (const StickerClip* s = m_timeline->visual.FindSticker(m_visualSelId))
                {
                    StickerClip next = *s;
                    next.rotationDeg = v;
                    ApplyVisualLive(UpdateStickerClip(*m_timeline, next), TrS("已调整贴纸旋转"));
                }
            }));
            ui.stickerRows.Children().Append(sliderRow(TrSource(L"描边"), ui.strokeSlider, 0.0, kVisualMaxStickerStrokePx, 1.0, 0, [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                if (const StickerClip* s = m_timeline->visual.FindSticker(m_visualSelId))
                {
                    StickerClip next = *s;
                    next.strokeWidth = v;
                    ApplyVisualLive(UpdateStickerClip(*m_timeline, next), TrS("已调整贴纸描边"));
                }
            }));
            ui.stickerRows.Children().Append(sliderRow(TrSource(L"阴影"), ui.shadowSlider, 0.0, 1.0, 0.01, 2, [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                if (const StickerClip* s = m_timeline->visual.FindSticker(m_visualSelId))
                {
                    StickerClip next = *s;
                    next.shadow = v;
                    ApplyVisualLive(UpdateStickerClip(*m_timeline, next), TrS("已调整贴纸阴影"));
                }
            }));
            ui.stickerRows.Children().Append(sliderRow(TrSource(L"背景模糊"), ui.backdropBlurSlider, 0.0, 1.0, 0.01, 2, [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                if (const StickerClip* s = m_timeline->visual.FindSticker(m_visualSelId))
                {
                    StickerClip next = *s;
                    next.backdropBlur = v;
                    ApplyVisualLive(UpdateStickerClip(*m_timeline, next), TrS("已调整贴纸背景模糊"));
                }
            }));
            makeCombo(te_visual_ui::AnimationNames(), ui.enterAnimCombo);
            ui.stickerRows.Children().Append(comboRow(TrSource(L"入场动画"), ui.enterAnimCombo));
            makeCombo(te_visual_ui::AnimationNames(), ui.exitAnimCombo);
            ui.stickerRows.Children().Append(comboRow(TrSource(L"退场动画"), ui.exitAnimCombo));
            ui.stkFollowMotionCheck = c::CheckBox{};
            ui.stkFollowMotionCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"跟随画面运动（源坐标）"))));
            ui.stkFollowMotionCheck.FontSize(11.0);
            ui.stickerRows.Children().Append(ui.stkFollowMotionCheck);
            ui.hideBelowCheck = c::CheckBox{};
            ui.hideBelowCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"显示期间遮住下方图层（含屏幕卡片）"))));
            ui.hideBelowCheck.FontSize(11.0);
            ui.stickerRows.Children().Append(ui.hideBelowCheck);
            clipBody.Children().Append(ui.stickerRows);

            ui.clipCard.Child(clipBody);
        }
        ui.section.Children().Append(ui.clipCard);
        body.Children().Append(ui.section);

        hookBtn(ui.deleteBtn, [this]() { RemoveVisualClipSelected(); });
        hookBtn(ui.layerUpBtn, [this]()
        {
            if (!m_timeline || m_visualSelId.empty()) return;
            SetVisualTrackSelected(te_visual_ui::TrackOf(*m_timeline, m_visualSelId) + 1);
        });
        hookBtn(ui.layerDownBtn, [this]()
        {
            if (!m_timeline || m_visualSelId.empty()) return;
            SetVisualTrackSelected(te_visual_ui::TrackOf(*m_timeline, m_visualSelId) - 1);
        });
        hookCombo(ui.sourceCombo, [this](int index)
        {
            if (!m_timeline || m_visualSelId.empty() || index < 0 || index >= static_cast<int>(m_timeline->sources.size())) return;
            if (const OverlayVideoClip* o = m_timeline->visual.FindOverlay(m_visualSelId))
            {
                OverlayVideoClip next = *o;
                next.sourceId = m_timeline->sources[static_cast<size_t>(index)].id;
                next.sourceIn100ns = 0;
                ApplyVisualLive(UpdateOverlayVideoClip(*m_timeline, next), TrS("已更换 B-Roll 视频源"));
                CommitVisualLive();
            }
        });
        hookCombo(ui.maskCombo, [this](int index)
        {
            if (!m_timeline) return;
            if (const OverlayVideoClip* o = m_timeline->visual.FindOverlay(m_visualSelId))
            {
                OverlayVideoClip next = *o;
                next.mask = te_visual_ui::MaskShapeFromIndex(index);
                ApplyVisualLive(UpdateOverlayVideoClip(*m_timeline, next), TrS("已调整 B-Roll 遮罩"));
                CommitVisualLive();
            }
        });
        hookCheck(ui.followMotionCheck, [this](bool on)
        {
            if (!m_timeline) return;
            if (const OverlayVideoClip* o = m_timeline->visual.FindOverlay(m_visualSelId))
            {
                OverlayVideoClip next = *o;
                const bool wasSource = o->followMotion;
                next.followMotion = on;
                if (wasSource != on)
                {
                    // Keep the box where it is on the monitor: convert between spaces.
                    const uint32_t cw = m_previewW > 0 ? m_previewW : (m_primaryW > 0 ? m_primaryW : 1920u);
                    const uint32_t ch = m_previewH > 0 ? m_previewH : (m_primaryH > 0 ? m_primaryH : 1080u);
                    const te_visual_ui::VisualSourceMap map =
                        te_visual_ui::VisualSourceMapAt(*m_timeline, m_playhead100ns, cw, ch, m_primaryW, m_primaryH);
                    next.rect = on ? te_visual_ui::ClampUnit(te_visual_ui::FromCanvasNorm(o->rect, true, map))
                                   : te_visual_ui::ClampUnit(te_visual_ui::ToCanvasNorm(o->rect, true, map));
                }
                ApplyVisualLive(UpdateOverlayVideoClip(*m_timeline, next), TrS("已切换 B-Roll 坐标空间"));
                CommitVisualLive();
            }
        });
        hookCheck(ui.stkFollowMotionCheck, [this](bool on)
        {
            if (!m_timeline) return;
            if (const StickerClip* s = m_timeline->visual.FindSticker(m_visualSelId))
            {
                StickerClip next = *s;
                const bool wasSource = s->followMotion;
                next.followMotion = on;
                if (on) next.hideLayersBelow = false;
                if (wasSource != on)
                {
                    const uint32_t cw = m_previewW > 0 ? m_previewW : (m_primaryW > 0 ? m_primaryW : 1920u);
                    const uint32_t ch = m_previewH > 0 ? m_previewH : (m_primaryH > 0 ? m_primaryH : 1080u);
                    const te_visual_ui::VisualSourceMap map =
                        te_visual_ui::VisualSourceMapAt(*m_timeline, m_playhead100ns, cw, ch, m_primaryW, m_primaryH);
                    next.rect = on ? te_visual_ui::ClampUnit(te_visual_ui::FromCanvasNorm(s->rect, true, map))
                                   : te_visual_ui::ClampUnit(te_visual_ui::ToCanvasNorm(s->rect, true, map));
                }
                ApplyVisualLive(UpdateStickerClip(*m_timeline, next), TrS("已切换贴纸坐标空间"));
                CommitVisualLive();
            }
        });
        hookCheck(ui.hideBelowCheck, [this](bool on)
        {
            if (!m_timeline) return;
            if (const StickerClip* s = m_timeline->visual.FindSticker(m_visualSelId))
            {
                StickerClip next = *s;
                next.hideLayersBelow = on && !next.followMotion;
                // Remember the preference for new stickers.
                m_layout.stickerHideBelow = next.hideLayersBelow;
                SchedulePersistLayout();
                ApplyVisualLive(UpdateStickerClip(*m_timeline, next), on ? TrS("贴纸将遮住下方图层") : TrS("贴纸不再遮住下方图层"));
                CommitVisualLive();
            }
        });
        const auto animChanged = [this](bool enter, int index)
        {
            if (!m_timeline || index < 0 || index > 11) return;
            if (const StickerClip* s = m_timeline->visual.FindSticker(m_visualSelId))
            {
                StickerClip next = *s;
                if (enter) next.enterAnimation = static_cast<StickerAnimation>(index);
                else next.exitAnimation = static_cast<StickerAnimation>(index);
                // Remember the preference for new stickers.
                if (enter) m_layout.stickerEnterAnimation = index;
                else m_layout.stickerExitAnimation = index;
                SchedulePersistLayout();
                ApplyVisualLive(UpdateStickerClip(*m_timeline, next), enter ? TrS("已调整入场动画") : TrS("已调整退场动画"));
                CommitVisualLive();
            }
        };
        hookCombo(ui.enterAnimCombo, [animChanged](int index) { animChanged(true, index); });
        hookCombo(ui.exitAnimCombo, [animChanged](int index) { animChanged(false, index); });
    }

    inline void TimelineEditorWindow::UpdateVisualInspector()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto& ui = m_visualUi;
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

        static const VisualTrack kEmpty{};
        const VisualTrack& v = tl ? tl->visual : kEmpty;
        if (ui.infoText)
        {
            std::wstring info = TrSource(L"模糊 ") + std::to_wstring(v.blurRegions.size()) +
                TrSource(L" \u00B7 聚光 ") + std::to_wstring(v.spotlights.size()) +
                L" \u00B7 B-Roll " + std::to_wstring(v.overlays.size()) +
                TrSource(L" \u00B7 贴纸 ") + std::to_wstring(v.stickers.size());
            if (v.overlaysAboveCamera) info += TrSource(L"\n叠加图层位于摄像头画面之上");
            ui.infoText.Text(winrt::hstring(info));
        }
        if (ui.addBlurBtn) ui.addBlurBtn.IsEnabled(!busy && tl != nullptr);
        if (ui.addSpotlightBtn) ui.addSpotlightBtn.IsEnabled(!busy && tl != nullptr);
        if (ui.addOverlayBtn) ui.addOverlayBtn.IsEnabled(!busy && tl != nullptr && tl && !tl->sources.empty());
        if (ui.addStickerBtn) ui.addStickerBtn.IsEnabled(!busy && tl != nullptr);
        if (ui.organizeBtn) ui.organizeBtn.IsEnabled(!busy && tl != nullptr && (v.blurRegions.size() + v.spotlights.size() + v.overlays.size() + v.stickers.size()) > 0);
        if (ui.pinLanesBtn)
        {
            ui.pinLanesBtn.Content(winrt::box_value(winrt::hstring(m_timelineCtl.VisualLanesPinned()
                ? TrSource(L"自动隐藏空轨道") : TrSource(L"固定显示图层轨道"))));
        }
        if (ui.aboveCameraCheck)
        {
            ui.aboveCameraCheck.IsEnabled(!busy && tl != nullptr);
            te_detail::TeSetToggle(ui.aboveCameraCheck, v.overlaysAboveCamera);
        }

        auto setSl = [](MotionSlider& s, double val)
        {
            if (!s.slider) return;
            s.slider.Value(val);
            if (s.value)
            {
                wchar_t buf[32]{};
                swprintf_s(buf, s.decimals == 0 ? L"%.0f" : (s.decimals == 1 ? L"%.1f" : L"%.2f"), val);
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
        const auto setVis = [](const te::xaml::UIElement& el, bool on)
        {
            if (el) el.Visibility(on ? x::Visibility::Visible : x::Visibility::Collapsed);
        };
        const auto setEnabled = [](const c::Control& el, bool on)
        {
            if (el) el.IsEnabled(on);
        };

        const bool has = tl && !m_visualSelId.empty() && te_visual_ui::ClipExists(*tl, m_visualSelId);
        setVis(ui.clipCard, has);
        if (!has)
        {
            setVis(ui.blurRows, false);
            setVis(ui.spotRows, false);
            setVis(ui.overlayRows, false);
            setVis(ui.stickerRows, false);
            setVis(ui.radiusRow, false);
            return;
        }
        const VisualClipFamily family = te_visual_ui::FamilyOf(*tl, m_visualSelId);
        const int track = te_visual_ui::TrackOf(*tl, m_visualSelId);
        const NormalizedRect2D rect = te_visual_ui::RectOf(*tl, m_visualSelId);
        if (ui.clipTitle)
        {
            ui.clipTitle.Text(winrt::hstring(te_visual_ui::FamilyLabel(family)));
        }
        if (ui.layerText) ui.layerText.Text(winrt::hstring(TrSource(L"图层 ") + std::to_wstring(track + 1) + L" / " + std::to_wstring(kVisualMaxTracks)));
        if (ui.rectText)
        {
            const bool srcSpace = family == VisualClipFamily::Blur || family == VisualClipFamily::Spotlight || te_visual_ui::FollowMotionOf(*tl, m_visualSelId);
            ui.rectText.Text(winrt::hstring(te_visual_ui::RectText(rect) + (srcSpace ? TrSource(L" \u00B7 源坐标") : TrSource(L" \u00B7 画布坐标"))));
        }
        setEnabled(ui.deleteBtn, !busy);
        setEnabled(ui.layerUpBtn, !busy && track < kVisualMaxTracks - 1);
        setEnabled(ui.layerDownBtn, !busy && track > 0);
        setSl(ui.xSlider, rect.left);
        setSl(ui.ySlider, rect.top);
        setSl(ui.wSlider, rect.width);
        setSl(ui.hSlider, rect.height);
        int64_t fadeIn = kVisualDefaultFade100ns;
        int64_t fadeOut = kVisualDefaultFade100ns;
        double corner = 0.0;
        bool showRadius = true;
        if (const BlurRegionClip* b = tl->visual.FindBlurRegion(m_visualSelId)) { fadeIn = b->fadeIn100ns; fadeOut = b->fadeOut100ns; corner = b->cornerRadius; }
        else if (const SpotlightClip* s = tl->visual.FindSpotlight(m_visualSelId)) { fadeIn = s->fadeIn100ns; fadeOut = s->fadeOut100ns; corner = s->cornerRadius; }
        else if (const OverlayVideoClip* o = tl->visual.FindOverlay(m_visualSelId))
        {
            fadeIn = o->fadeIn100ns; fadeOut = o->fadeOut100ns; corner = o->maskCornerRadius;
            showRadius = o->mask == OverlayMaskShape::Rounded;
        }
        else if (const StickerClip* st = tl->visual.FindSticker(m_visualSelId)) { fadeIn = st->fadeIn100ns; fadeOut = st->fadeOut100ns; corner = st->cornerRadius; }
        setSl(ui.fadeInSlider, te::Te100ToSec(fadeIn));
        setSl(ui.fadeOutSlider, te::Te100ToSec(fadeOut));
        setVis(ui.blurRows, family == VisualClipFamily::Blur);
        setVis(ui.spotRows, family == VisualClipFamily::Spotlight);
        setVis(ui.overlayRows, family == VisualClipFamily::Overlay);
        setVis(ui.stickerRows, family == VisualClipFamily::Sticker);
        // One shared radius row for every family (hidden for a plain-rect PiP).
        setVis(ui.radiusRow, showRadius);
        setSl(ui.radiusSlider, corner);
        if (family == VisualClipFamily::Blur)
        {
            const BlurRegionClip& b = *tl->visual.FindBlurRegion(m_visualSelId);
            setSl(ui.strengthSlider, b.blurStrength);
        }
        else if (family == VisualClipFamily::Spotlight)
        {
            const SpotlightClip& s = *tl->visual.FindSpotlight(m_visualSelId);
            setSl(ui.dimmingSlider, s.dimming);
            setSl(ui.concentrationSlider, s.concentration);
        }
        else if (family == VisualClipFamily::Overlay)
        {
            const OverlayVideoClip& o = *tl->visual.FindOverlay(m_visualSelId);
            // Refill the source combo only when the source set changed.
            const std::string key = te_detail::SourcesKeyOf(tl);
            if (ui.sourceCombo && key != ui.sourceComboKey)
            {
                ui.sourceComboKey = key;
                ui.sourceCombo.Items().Clear();
                int selected = 0;
                for (size_t i = 0; i < tl->sources.size(); ++i)
                {
                    const EditMediaSource& src = tl->sources[i];
                    te::ctl::ComboBoxItem ci;
                    ci.Content(winrt::box_value(winrt::hstring(mortalsc::Utf8ToWide(te_detail::SourceNameUtf8(src)))));
                    ci.FontSize(11.5);
                    ui.sourceCombo.Items().Append(ci);
                    if (src.id == o.sourceId) selected = static_cast<int>(i);
                }
                setCombo(ui.sourceCombo, selected);
            }
            else
            {
                int selected = -1;
                for (size_t i = 0; i < tl->sources.size(); ++i)
                {
                    if (tl->sources[i].id == o.sourceId) selected = static_cast<int>(i);
                }
                setCombo(ui.sourceCombo, selected);
            }
            setCombo(ui.maskCombo, te_visual_ui::MaskShapeIndex(o.mask));
            setSl(ui.opacitySlider, o.opacity);
            setSl(ui.volumeSlider, o.volume);
            setSl(ui.speedSlider, o.speed);
            setCheck(ui.followMotionCheck, o.followMotion);
        }
        else
        {
            const StickerClip& s = *tl->visual.FindSticker(m_visualSelId);
            setSl(ui.stkOpacitySlider, s.opacity);
            setSl(ui.rotationSlider, s.rotationDeg);
            setSl(ui.strokeSlider, s.strokeWidth);
            setSl(ui.shadowSlider, s.shadow);
            setSl(ui.backdropBlurSlider, s.backdropBlur);
            setCombo(ui.enterAnimCombo, static_cast<int>(s.enterAnimation));
            setCombo(ui.exitAnimCombo, static_cast<int>(s.exitAnimation));
            setCheck(ui.stkFollowMotionCheck, s.followMotion);
            setCheck(ui.hideBelowCheck, s.hideLayersBelow);
            setEnabled(ui.hideBelowCheck, !busy && !s.followMotion);
        }
    }
} // namespace mortalsc::ui
