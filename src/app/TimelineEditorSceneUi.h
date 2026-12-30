#pragma once

// ---------------------------------------------------------------------------
// v0.10 视觉场景 WinUI 3 UI definitions for TimelineEditorWindow.
// Included at the bottom of TimelineEditorWindow.h (header-only; keeps
// MortalSC.vcxproj untouched).
// ---------------------------------------------------------------------------

namespace mortalsc::ui
{
    // -----------------------------------------------------------------------
    // Helper: pick local image / video wallpaper file via Win32 IFileOpenDialog
    // -----------------------------------------------------------------------
    namespace te_scene_ui
    {
        inline std::string PickMediaFileUtf8(HWND owner, bool isVideo)
        {
            std::string chosen;
            winrt::com_ptr<IFileOpenDialog> dlg;
            HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.put()));
            if (FAILED(hr) || !dlg) return chosen;
            DWORD opts = 0;
            if (SUCCEEDED(dlg->GetOptions(&opts)))
            {
                dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
            }
            if (isVideo)
            {
                const std::wstring specLabel0 = TrSource(L"视频文件 (*.mp4;*.mov;*.mkv)");
                const std::wstring specLabel1 = TrSource(L"所有文件 (*.*)");
                const COMDLG_FILTERSPEC spec[] = {
                    { specLabel0.c_str(), L"*.mp4;*.mov;*.mkv" },
                    { specLabel1.c_str(), L"*.*" },
                };
                dlg->SetFileTypes(2, spec);
                dlg->SetTitle(TrSource(L"选择循环视频壁纸").c_str());
            }
            else
            {
                const std::wstring specLabel0 = TrSource(L"图片文件 (*.png;*.jpg;*.jpeg;*.bmp;*.webp)");
                const std::wstring specLabel1 = TrSource(L"所有文件 (*.*)");
                const COMDLG_FILTERSPEC spec[] = {
                    { specLabel0.c_str(), L"*.png;*.jpg;*.jpeg;*.bmp;*.webp" },
                    { specLabel1.c_str(), L"*.*" },
                };
                dlg->SetFileTypes(2, spec);
                dlg->SetTitle(TrSource(L"选择图片壁纸").c_str());
            }
            if (SUCCEEDED(dlg->Show(owner)))
            {
                winrt::com_ptr<IShellItem> item;
                if (SUCCEEDED(dlg->GetResult(item.put())) && item)
                {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path)
                    {
                        chosen = mortalsc::WideToUtf8(path);
                        CoTaskMemFree(path);
                    }
                }
            }
            return chosen;
        }

        inline std::string ActiveClipIdForScope(const std::vector<std::string>& sel, const EditTimeline* tl, int64_t playhead)
        {
            if (!sel.empty()) return sel.front();
            if (!tl) return {};
            for (const auto& c : tl->clips)
            {
                if (playhead >= c.timelineStart100ns && playhead < c.TimelineEnd100ns()) return c.id;
            }
            return tl->clips.empty() ? std::string() : tl->clips.front().id;
        }
    } // namespace te_scene_ui

    // -----------------------------------------------------------------------
    // Debounced live scene editing (one undo entry per drag / slider gesture)
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::ApplySceneLive(EditTimeline next, const std::string& status)
    {
        auto shared = std::make_shared<EditTimeline>(std::move(next));
        if (!m_sceneLive)
        {
            m_sceneLive = true;
            m_sceneLiveBase = m_timeline;
        }
        if (!status.empty()) m_sceneLiveStatus = status;
        m_timeline = shared;
        m_dirty = true;
        ComputePreviewSize();
        m_timelineCtl.SetTimeline(m_timeline);
        UpdateSceneOverlays();
        UpdateFocusBoard();
        UpdateExportPanelUi();
        RequestPreviewFrame(m_hover100ns >= 0 ? m_hover100ns : m_playhead100ns, false);
        if (m_sceneCommitTimer)
        {
            m_sceneCommitTimer.Stop();
            m_sceneCommitTimer.Start();
        }
    }

    inline void TimelineEditorWindow::CommitSceneLive()
    {
        if (m_sceneCommitTimer) m_sceneCommitTimer.Stop();
        if (!m_sceneLive) return;
        m_sceneLive = false;
        const std::string status = m_sceneLiveStatus;
        m_sceneLiveStatus.clear();
        if (m_timeline && m_sceneLiveBase && m_timeline != m_sceneLiveBase)
        {
            m_history.Push(m_timeline);
            m_dirty = true;
            ScheduleSave();
            SetStatus(status.empty() ? std::string(TrS("已更新画布场景")) : status);
        }
        m_sceneLiveBase.reset();
        // v0.11: a committed audio slider gesture is bound by the preview
        // session while idle (or at the next play when it is running).
        if (m_audioLive) AudioPreviewReopen();
        m_audioLive = false;
        UpdateToolbarState();
        UpdateInspector();
    }

    // -----------------------------------------------------------------------
    // Monitor overlays: strictly clipped lossless crop & camera drag/resize
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::SetCanvasRectClip(te::ctl::Canvas const& canvas, double w, double h)
    {
        if (!canvas || !(w > 0.5) || !(h > 0.5)) return;
        namespace m = te::med;
        const m::RectangleGeometry cur = canvas.Clip();
        if (cur)
        {
            const te::wf::Rect r = cur.Rect();
            if (std::abs(r.X) < 0.01 && std::abs(r.Y) < 0.01 &&
                std::abs(static_cast<double>(r.Width) - w) < 0.5 &&
                std::abs(static_cast<double>(r.Height) - h) < 0.5) return;
        }
        m::RectangleGeometry geom{};
        geom.Rect(te::wf::Rect{ 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) });
        canvas.Clip(geom);
    }

    inline void TimelineEditorWindow::BuildSceneOverlays()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        namespace s = te::shp;
        namespace m = te::med;
        namespace inp = te::inp;
        auto weak = weak_from_this();
        auto alive = m_alive;

        // ---- 1. Lossless crop overlay (rule-of-thirds + 8 handles) ----
        auto& co = m_cropOverlay;
        co.canvas = c::Canvas{};
        co.canvas.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        co.canvas.VerticalAlignment(x::VerticalAlignment::Stretch);
        co.canvas.Background(te::TeBrush(te::TeArgb(1, 0, 0, 0))); // transparent hit target
        co.canvas.Visibility(x::Visibility::Collapsed);
        co.canvas.IsHitTestVisible(false);
        co.canvas.SizeChanged([weak, alive](te::wf::IInspectable const&, x::SizeChangedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->SetCanvasRectClip(self->m_cropOverlay.canvas, e.NewSize().Width, e.NewSize().Height);
            self->UpdateSceneOverlays();
        });

        for (int i = 0; i < 4; ++i)
        {
            co.masks[i] = s::Rectangle{};
            co.masks[i].Fill(te::TeBrush(te::TeArgb(128, 8, 10, 16)));
            co.masks[i].IsHitTestVisible(false);
            co.canvas.Children().Append(co.masks[i]);
        }

        co.box = s::Rectangle{};
        co.box.Fill(te::TeBrush(te::TeArgb(0, 0, 0, 0)));
        co.box.Stroke(m_theme.cyan);
        co.box.StrokeThickness(1.8);
        co.box.IsHitTestVisible(false);
        co.canvas.Children().Append(co.box);

        for (int i = 0; i < 4; ++i)
        {
            co.thirds[i] = s::Line{};
            co.thirds[i].Stroke(te::TeBrush(te::TeArgb(165, 255, 255, 255)));
            co.thirds[i].StrokeThickness(1.0);
            co.thirds[i].IsHitTestVisible(false);
            co.canvas.Children().Append(co.thirds[i]);
        }

        for (int i = 0; i < 8; ++i)
        {
            co.handles[i] = s::Rectangle{};
            co.handles[i].Width(9.0);
            co.handles[i].Height(9.0);
            co.handles[i].RadiusX(2.0);
            co.handles[i].RadiusY(2.0);
            co.handles[i].Fill(te::TeBrush(te::TeArgb(255, 255, 255, 255)));
            co.handles[i].Stroke(m_theme.cyan);
            co.handles[i].StrokeThickness(1.5);
            co.handles[i].IsHitTestVisible(false);
            co.canvas.Children().Append(co.handles[i]);
        }

        co.canvas.PointerPressed([weak, alive](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (!self->m_cropOverlayActive || !self->m_timeline || self->m_exportState == ExportState::Running) return;
            const auto pt = e.GetCurrentPoint(self->m_cropOverlay.canvas);
            if (!pt.Properties().IsLeftButtonPressed()) return;
            const double bw = self->m_monitorFrameW;
            const double bh = self->m_monitorFrameH;
            if (!(bw > 4.0) || !(bh > 4.0)) return;
            const std::string clipId = self->m_cropScopeClip
                ? te_scene_ui::ActiveClipIdForScope(self->m_selection, self->m_timeline.get(), self->m_playhead100ns)
                : std::string();
            const NormalizedRect2D curCrop = (!clipId.empty() && self->m_cropScopeClip)
                ? self->m_timeline->scene.EffectiveCropForClip(clipId)
                : self->m_timeline->scene.canvas.crop.rect;
            const NormalizedRect2D screenArea = te_scene::ComputeScreenAreaNorm(
                *self->m_timeline, self->m_previewW, self->m_previewH, self->m_primaryW, self->m_primaryH);
            const te_scene::OverlayRectDip boxDip = te_scene::NormToBoardDip(
                te_scene::CropRectToCanvasNorm(curCrop, screenArea), bw, bh);
            const CropDragHandle h = te_scene::HitTestCropHandle(pt.Position().X, pt.Position().Y, boxDip, 12.0);
            if (h == CropDragHandle::None) return;
            self->m_cropDragging = true;
            self->m_cropDragHandle = h;
            self->m_cropDragStartRect = curCrop;
            self->m_cropDragStartX = pt.Position().X;
            self->m_cropDragStartY = pt.Position().Y;
            try { self->m_cropOverlay.canvas.CapturePointer(e.Pointer()); } catch (...) {}
            e.Handled(true);
        });
        co.canvas.PointerMoved([weak, alive](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (!self->m_cropDragging || !self->m_timeline) return;
            const double bw = self->m_monitorFrameW;
            const double bh = self->m_monitorFrameH;
            if (!(bw > 4.0) || !(bh > 4.0)) return;
            const NormalizedRect2D screenArea = te_scene::ComputeScreenAreaNorm(
                *self->m_timeline, self->m_previewW, self->m_previewH, self->m_primaryW, self->m_primaryH);
            const double areaW = (std::max)(1.0, screenArea.width * bw);
            const double areaH = (std::max)(1.0, screenArea.height * bh);
            const auto pos = e.GetCurrentPoint(self->m_cropOverlay.canvas).Position();
            const double dx = (pos.X - self->m_cropDragStartX) / areaW;
            const double dy = (pos.Y - self->m_cropDragStartY) / areaH;
            const NormalizedRect2D nextRect = DragCropRect(
                self->m_cropDragStartRect, self->m_cropDragHandle, dx, dy, kMinCropNormalizedSize, kMinCropNormalizedSize);
            const std::string clipId = self->m_cropScopeClip
                ? te_scene_ui::ActiveClipIdForScope(self->m_selection, self->m_timeline.get(), self->m_playhead100ns)
                : std::string();
            Result<EditTimeline> r = (!clipId.empty() && self->m_cropScopeClip)
                ? SetTimelineClipCrop(*self->m_timeline, clipId, nextRect)
                : SetTimelineSourceCrop(*self->m_timeline, nextRect);
            if (r.Ok())
            {
                self->ApplySceneLive(std::move(r.value), self->m_cropScopeClip ? TrS("已调整片段裁切") : TrS("已调整源裁切"));
            }
            e.Handled(true);
        });
        auto endCropDrag = [weak, alive](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (!self->m_cropDragging) return;
            self->m_cropDragging = false;
            self->m_cropDragHandle = CropDragHandle::None;
            try { self->m_cropOverlay.canvas.ReleasePointerCapture(e.Pointer()); } catch (...) {}
            self->CommitSceneLive();
            e.Handled(true);
        };
        co.canvas.PointerReleased(endCropDrag);
        co.canvas.PointerCanceled(endCropDrag);
        co.canvas.PointerCaptureLost([weak, alive](te::wf::IInspectable const&, te::wf::IInspectable const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (self->m_cropDragging)
            {
                self->m_cropDragging = false;
                self->m_cropDragHandle = CropDragHandle::None;
                self->CommitSceneLive();
            }
        });

        // ---- 2. Camera drag & resize overlay ----
        auto& camO = m_cameraOverlay;
        camO.canvas = c::Canvas{};
        camO.canvas.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        camO.canvas.VerticalAlignment(x::VerticalAlignment::Stretch);
        camO.canvas.Background(te::TeBrush(te::TeArgb(1, 0, 0, 0)));
        camO.canvas.Visibility(x::Visibility::Collapsed);
        camO.canvas.IsHitTestVisible(false);
        camO.canvas.SizeChanged([weak, alive](te::wf::IInspectable const&, x::SizeChangedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            self->SetCanvasRectClip(self->m_cameraOverlay.canvas, e.NewSize().Width, e.NewSize().Height);
            self->UpdateSceneOverlays();
        });

        camO.box = s::Rectangle{};
        camO.box.Fill(te::TeBrush(te::TeArgb(32, 16, 185, 129)));
        camO.box.Stroke(m_theme.emerald);
        camO.box.StrokeThickness(2.0);
        camO.box.IsHitTestVisible(false);
        camO.canvas.Children().Append(camO.box);

        camO.resizeHandle = s::Rectangle{};
        camO.resizeHandle.Width(11.0);
        camO.resizeHandle.Height(11.0);
        camO.resizeHandle.RadiusX(3.0);
        camO.resizeHandle.RadiusY(3.0);
        camO.resizeHandle.Fill(te::TeBrush(te::TeArgb(255, 255, 255, 255)));
        camO.resizeHandle.Stroke(m_theme.emerald);
        camO.resizeHandle.StrokeThickness(1.8);
        camO.resizeHandle.IsHitTestVisible(false);
        camO.canvas.Children().Append(camO.resizeHandle);

        camO.canvas.PointerPressed([weak, alive](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (!self->m_cameraOverlayActive || !self->m_timeline || self->m_exportState == ExportState::Running) return;
            const auto pt = e.GetCurrentPoint(self->m_cameraOverlay.canvas);
            if (!pt.Properties().IsLeftButtonPressed()) return;
            const double bw = self->m_monitorFrameW;
            const double bh = self->m_monitorFrameH;
            if (!(bw > 4.0) || !(bh > 4.0)) return;
            const uint32_t cw = self->m_previewW > 0 ? self->m_previewW : (self->m_primaryW > 0 ? self->m_primaryW : 1920u);
            const uint32_t ch = self->m_previewH > 0 ? self->m_previewH : (self->m_primaryH > 0 ? self->m_primaryH : 1080u);
            const EvaluatedCameraGeometry cg = EvaluateCameraGeometry(
                self->m_timeline->scene.cameraPost, cw, ch, 160u, 120u,
                self->m_timeline->scene.cameraPost.avoidance.safeMarginNorm);
            const te_scene::OverlayRectDip dip = te_scene::NormToBoardDip(cg.rectNorm, bw, bh);
            if (!dip.valid) return;
            const double px = pt.Position().X;
            const double py = pt.Position().Y;
            const bool onHandle = std::abs(px - dip.Right()) <= 12.0 && std::abs(py - dip.Bottom()) <= 12.0;
            const bool inside = px >= dip.left && px <= dip.Right() && py >= dip.top && py <= dip.Bottom();
            if (!onHandle && !inside) return;
            self->m_cameraDragging = !onHandle;
            self->m_cameraResizing = onHandle;
            self->m_cameraDragStartLayout = self->m_timeline->scene.cameraPost;
            self->m_cameraDragStartX = px;
            self->m_cameraDragStartY = py;
            try { self->m_cameraOverlay.canvas.CapturePointer(e.Pointer()); } catch (...) {}
            e.Handled(true);
        });
        camO.canvas.PointerMoved([weak, alive](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if ((!self->m_cameraDragging && !self->m_cameraResizing) || !self->m_timeline) return;
            const double bw = self->m_monitorFrameW;
            const double bh = self->m_monitorFrameH;
            if (!(bw > 4.0) || !(bh > 4.0)) return;
            const auto pos = e.GetCurrentPoint(self->m_cameraOverlay.canvas).Position();
            CameraPostLayout nextCam = self->m_cameraDragStartLayout;
            if (self->m_cameraDragging)
            {
                nextCam.centerX = te::TeClamp(self->m_cameraDragStartLayout.centerX + (pos.X - self->m_cameraDragStartX) / bw, 0.05, 0.95);
                nextCam.centerY = te::TeClamp(self->m_cameraDragStartLayout.centerY + (pos.Y - self->m_cameraDragStartY) / bh, 0.05, 0.95);
            }
            else if (self->m_cameraResizing)
            {
                const double delta = ((pos.X - self->m_cameraDragStartX) / bw + (pos.Y - self->m_cameraDragStartY) / bh);
                nextCam.sizeRatio = te::TeClamp(self->m_cameraDragStartLayout.sizeRatio + delta, 0.08, 0.85);
            }
            auto r = SetTimelineCameraPost(*self->m_timeline, nextCam, true);
            if (r.Ok())
            {
                self->ApplySceneLive(std::move(r.value), self->m_cameraResizing ? TrS("已调整摄像头大小") : TrS("已拖动摄像头位置"));
            }
            e.Handled(true);
        });
        auto endCamDrag = [weak, alive](te::wf::IInspectable const&, inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (!self->m_cameraDragging && !self->m_cameraResizing) return;
            self->m_cameraDragging = false;
            self->m_cameraResizing = false;
            try { self->m_cameraOverlay.canvas.ReleasePointerCapture(e.Pointer()); } catch (...) {}
            self->CommitSceneLive();
            e.Handled(true);
        };
        camO.canvas.PointerReleased(endCamDrag);
        camO.canvas.PointerCanceled(endCamDrag);
        camO.canvas.PointerCaptureLost([weak, alive](te::wf::IInspectable const&, te::wf::IInspectable const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            if (self->m_cameraDragging || self->m_cameraResizing)
            {
                self->m_cameraDragging = false;
                self->m_cameraResizing = false;
                self->CommitSceneLive();
            }
        });
    }

    inline void TimelineEditorWindow::UpdateSceneOverlays()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        const double bw = m_monitorFrameW;
        const double bh = m_monitorFrameH;
        const uint32_t cw = m_previewW > 0 ? m_previewW : (m_primaryW > 0 ? m_primaryW : 1920u);
        const uint32_t ch = m_previewH > 0 ? m_previewH : (m_primaryH > 0 ? m_primaryH : 1080u);

        // ---- Crop overlay ----
        if (m_cropOverlay.canvas)
        {
            const double aw = m_cropOverlay.canvas.ActualWidth();
            const double ah = m_cropOverlay.canvas.ActualHeight();
            SetCanvasRectClip(m_cropOverlay.canvas, aw > 0.5 ? aw : bw, ah > 0.5 ? ah : bh);
            const bool showCrop = m_cropOverlayActive && m_timeline && bw > 4.0 && bh > 4.0;
            m_cropOverlay.canvas.Visibility(showCrop ? x::Visibility::Visible : x::Visibility::Collapsed);
            m_cropOverlay.canvas.IsHitTestVisible(showCrop);
            if (showCrop)
            {
                const std::string clipId = m_cropScopeClip
                    ? te_scene_ui::ActiveClipIdForScope(m_selection, m_timeline.get(), m_playhead100ns)
                    : std::string();
                const NormalizedRect2D cropRect = (!clipId.empty() && m_cropScopeClip)
                    ? m_timeline->scene.EffectiveCropForClip(clipId)
                    : m_timeline->scene.canvas.crop.rect;
                const NormalizedRect2D screenArea = te_scene::ComputeScreenAreaNorm(
                    *m_timeline, cw, ch, m_primaryW, m_primaryH);
                const te_scene::OverlayRectDip box = te_scene::NormToBoardDip(
                    te_scene::CropRectToCanvasNorm(cropRect, screenArea), bw, bh);
                const double l = te::TeClamp(box.left, 0.0, bw);
                const double t = te::TeClamp(box.top, 0.0, bh);
                const double r = te::TeClamp(box.Right(), l, bw);
                const double b = te::TeClamp(box.Bottom(), t, bh);
                const double w = (std::max)(1.0, r - l);
                const double h = (std::max)(1.0, b - t);

                auto setRect = [](te::shp::Rectangle const& sh, double rx, double ry, double rw, double rh)
                {
                    c::Canvas::SetLeft(sh, rx);
                    c::Canvas::SetTop(sh, ry);
                    sh.Width((std::max)(0.0, rw));
                    sh.Height((std::max)(0.0, rh));
                };
                // Top / Bottom / Left / Right exterior scrims
                setRect(m_cropOverlay.masks[0], 0.0, 0.0, bw, t);
                setRect(m_cropOverlay.masks[1], 0.0, b, bw, bh - b);
                setRect(m_cropOverlay.masks[2], 0.0, t, l, h);
                setRect(m_cropOverlay.masks[3], r, t, bw - r, h);
                setRect(m_cropOverlay.box, l, t, w, h);

                // Rule-of-thirds guides
                const double x1 = l + w / 3.0;
                const double x2 = l + w * 2.0 / 3.0;
                const double y1 = t + h / 3.0;
                const double y2 = t + h * 2.0 / 3.0;
                m_cropOverlay.thirds[0].X1(x1); m_cropOverlay.thirds[0].Y1(t); m_cropOverlay.thirds[0].X2(x1); m_cropOverlay.thirds[0].Y2(b);
                m_cropOverlay.thirds[1].X1(x2); m_cropOverlay.thirds[1].Y1(t); m_cropOverlay.thirds[1].X2(x2); m_cropOverlay.thirds[1].Y2(b);
                m_cropOverlay.thirds[2].X1(l);  m_cropOverlay.thirds[2].Y1(y1); m_cropOverlay.thirds[2].X2(r); m_cropOverlay.thirds[2].Y2(y1);
                m_cropOverlay.thirds[3].X1(l);  m_cropOverlay.thirds[3].Y1(y2); m_cropOverlay.thirds[3].X2(r); m_cropOverlay.thirds[3].Y2(y2);

                const double hx[8] = { l, (l + r) * 0.5, r, r, r, (l + r) * 0.5, l, l };
                const double hy[8] = { t, t, t, (t + b) * 0.5, b, b, b, (t + b) * 0.5 };
                for (int i = 0; i < 8; ++i)
                {
                    c::Canvas::SetLeft(m_cropOverlay.handles[i], hx[i] - 4.5);
                    c::Canvas::SetTop(m_cropOverlay.handles[i], hy[i] - 4.5);
                }
            }
        }

        // ---- Camera drag/resize overlay ----
        if (m_cameraOverlay.canvas)
        {
            const double aw = m_cameraOverlay.canvas.ActualWidth();
            const double ah = m_cameraOverlay.canvas.ActualHeight();
            SetCanvasRectClip(m_cameraOverlay.canvas, aw > 0.5 ? aw : bw, ah > 0.5 ? ah : bh);
            const bool showCam = m_cameraOverlayActive && !m_cropOverlayActive && m_timeline && bw > 4.0 && bh > 4.0;
            m_cameraOverlay.canvas.Visibility(showCam ? x::Visibility::Visible : x::Visibility::Collapsed);
            m_cameraOverlay.canvas.IsHitTestVisible(showCam);
            if (showCam)
            {
                const EvaluatedSceneFrameState ev = EvaluateSceneFrame(
                    *m_timeline, m_playhead100ns, cw, ch, 160u, 120u, nullptr, nullptr);
                const EvaluatedCameraGeometry cg = ev.cameraPostActive
                    ? ev.cameraGeometry
                    : EvaluateCameraGeometry(m_timeline->scene.cameraPost, cw, ch, 160u, 120u,
                        m_timeline->scene.cameraPost.avoidance.safeMarginNorm);
                const te_scene::OverlayRectDip dip = te_scene::NormToBoardDip(cg.rectNorm, bw, bh);
                if (dip.valid)
                {
                    const double l = te::TeClamp(dip.left, 0.0, bw);
                    const double t = te::TeClamp(dip.top, 0.0, bh);
                    const double w = (std::max)(8.0, (std::min)(dip.width, bw - l));
                    const double h = (std::max)(8.0, (std::min)(dip.height, bh - t));
                    const double rad = (std::min)(w, h) * cg.effectiveCornerRadiusRatio;
                    c::Canvas::SetLeft(m_cameraOverlay.box, l);
                    c::Canvas::SetTop(m_cameraOverlay.box, t);
                    m_cameraOverlay.box.Width(w);
                    m_cameraOverlay.box.Height(h);
                    m_cameraOverlay.box.RadiusX(rad);
                    m_cameraOverlay.box.RadiusY(rad);
                    c::Canvas::SetLeft(m_cameraOverlay.resizeHandle, l + w - 5.5);
                    c::Canvas::SetTop(m_cameraOverlay.resizeHandle, t + h - 5.5);
                }
            }
        }
        // v0.12 visual clip overlay follows the same geometry sources.
        UpdateVisualOverlays();
        // v0.14 HTML motion element overlay likewise.
        UpdateHtmlOverlays();
    }

    // -----------------------------------------------------------------------
    // Right Inspector: v0.10 Visual Scene section
    // -----------------------------------------------------------------------

    inline te::xaml::UIElement TimelineEditorWindow::MakeSceneSliderRow(
        const std::wstring& caption, MotionSlider& out, double min, double max, double step,
        int decimals, std::function<void(double)> onChanged)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto row = c::Grid{};
        row.ColumnDefinitions().Append(te::TeColumn(68.0));
        row.ColumnDefinitions().Append(te::TeColumnStar());
        row.ColumnDefinitions().Append(te::TeColumn(46.0));
        auto cap = te::TeText(m_theme, caption, 11.0, true);
        cap.VerticalAlignment(x::VerticalAlignment::Center);
        row.Children().Append(cap);
        out.slider = c::Slider{};
        out.slider.Minimum(min);
        out.slider.Maximum(max);
        out.slider.StepFrequency(step);
        out.slider.VerticalAlignment(x::VerticalAlignment::Center);
        c::Grid::SetColumn(out.slider, 1);
        row.Children().Append(out.slider);
        out.value = te::TeText(m_theme, L"", 10.5, true, true);
        out.value.HorizontalAlignment(x::HorizontalAlignment::Right);
        out.value.VerticalAlignment(x::VerticalAlignment::Center);
        c::Grid::SetColumn(out.value, 2);
        row.Children().Append(out.value);
        out.decimals = decimals;
        auto weak = weak_from_this();
        auto alive = m_alive;
        auto valBlock = out.value;
        out.slider.ValueChanged([weak, alive, valBlock, decimals, cb = std::move(onChanged)](
            te::wf::IInspectable const&, te::prim::RangeBaseValueChangedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            const double v = e.NewValue();
            if (valBlock)
            {
                wchar_t buf[32]{};
                swprintf_s(buf, decimals == 0 ? L"%.0f" : (decimals == 1 ? L"%.1f" : L"%.2f"), v);
                valBlock.Text(winrt::hstring(buf));
            }
            if (!self->m_updatingUi && cb) cb(v);
        });
        return row;
    }

    inline void TimelineEditorWindow::BuildSceneInspector(te::ctl::StackPanel& body)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto& ui = m_sceneUi;

        ui.section = te::TeStack(c::Orientation::Vertical, 6);
        ui.section.Children().Append(MakeSectionTitle(TrSource(L"画布与视觉场景 (v0.10)")));

        auto makeCombo = [&](const std::wstring& label, const std::vector<std::wstring>& items, c::ComboBox& out) -> c::Grid
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumn(68.0));
            row.ColumnDefinitions().Append(te::TeColumnStar());
            auto cap = te::TeText(m_theme, label, 11.0, true);
            cap.VerticalAlignment(x::VerticalAlignment::Center);
            row.Children().Append(cap);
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
            c::Grid::SetColumn(out, 1);
            row.Children().Append(out);
            return row;
        };

        // ---- 1. Canvas Aspect & Lossless Crop ----
        auto canvasCard = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
        auto canvasBody = te::TeStack(c::Orientation::Vertical, 6);
        canvasBody.Children().Append(te::TeText(m_theme, L"画布比例与无损裁切", 11.5, false));
        canvasBody.Children().Append(makeCombo(TrSource(L"画布比例"), {
            TrSource(L"自适应源比例"), TrSource(L"16:9 横屏"), TrSource(L"9:16 竖屏"), TrSource(L"4:3 传统"), TrSource(L"3:4 竖版"),
            TrSource(L"1:1 方形"), TrSource(L"2.39:1 宽银幕"), TrSource(L"1:2.39 竖银幕"), TrSource(L"自定义宽高")
        }, ui.aspectCombo));

        auto customRow = c::Grid{};
        customRow.ColumnDefinitions().Append(te::TeColumn(68.0));
        customRow.ColumnDefinitions().Append(te::TeColumnStar());
        customRow.ColumnDefinitions().Append(te::TeColumn(14.0));
        customRow.ColumnDefinitions().Append(te::TeColumnStar());
        customRow.ColumnDefinitions().Append(te::TeColumnAuto());
        auto customCap = te::TeText(m_theme, L"自定义", 11.0, true);
        customCap.VerticalAlignment(x::VerticalAlignment::Center);
        customRow.Children().Append(customCap);
        ui.customWidthBox = c::TextBox{};
        ui.customWidthBox.FontSize(11.5);
        ui.customWidthBox.PlaceholderText(TrSource(L"宽"));
        c::Grid::SetColumn(ui.customWidthBox, 1);
        customRow.Children().Append(ui.customWidthBox);
        auto xLbl = te::TeText(m_theme, L"×", 11.0, true);
        xLbl.HorizontalAlignment(x::HorizontalAlignment::Center);
        xLbl.VerticalAlignment(x::VerticalAlignment::Center);
        c::Grid::SetColumn(xLbl, 2);
        customRow.Children().Append(xLbl);
        ui.customHeightBox = c::TextBox{};
        ui.customHeightBox.FontSize(11.5);
        ui.customHeightBox.PlaceholderText(TrSource(L"高"));
        c::Grid::SetColumn(ui.customHeightBox, 3);
        customRow.Children().Append(ui.customHeightBox);
        ui.applyCustomBtn = te::TeButton(m_theme, L"应用", m_theme.secondaryStyle, 11.0);
        ui.applyCustomBtn.Margin(x::Thickness{ 4, 0, 0, 0 });
        ui.applyCustomBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
        c::Grid::SetColumn(ui.applyCustomBtn, 4);
        customRow.Children().Append(ui.applyCustomBtn);
        ui.customSizeRow = customRow;
        canvasBody.Children().Append(customRow);

        auto cropBtns = te::TeStack(c::Orientation::Horizontal, 6);
        ui.cropOverlayCheck = c::CheckBox{};
        ui.cropOverlayCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"裁切叠加层"))));
        ui.cropOverlayCheck.FontSize(11.5);
        ui.cropClipScopeCheck = c::CheckBox{};
        ui.cropClipScopeCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"仅当前片段"))));
        ui.cropClipScopeCheck.FontSize(11.5);
        ui.cropResetBtn = te::TeButton(m_theme, L"重置裁切", m_theme.ghostStyle, 11.0);
        ui.cropResetBtn.Padding(x::Thickness{ 6, 3, 6, 3 });
        cropBtns.Children().Append(ui.cropOverlayCheck);
        cropBtns.Children().Append(ui.cropClipScopeCheck);
        cropBtns.Children().Append(ui.cropResetBtn);
        canvasBody.Children().Append(cropBtns);

        ui.cropReadoutText = te::TeText(m_theme, L"裁切：完整画面 (100% × 100%)", 10.5, true, true);
        canvasBody.Children().Append(ui.cropReadoutText);
        canvasCard.Child(canvasBody);
        ui.section.Children().Append(canvasCard);

        // ---- 2. Background & Card Layout ----
        auto bgCard = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
        auto bgBody = te::TeStack(c::Orientation::Vertical, 6);
        bgBody.Children().Append(te::TeText(m_theme, L"画布背景与卡片布局", 11.5, false));
        bgBody.Children().Append(makeCombo(TrSource(L"背景样式"), {
            TrSource(L"关闭（纯黑画布）"),
            TrSource(L"纯色背景"),
            TrSource(L"线性渐变"),
            TrSource(L"几何 · 浅色网格"),
            TrSource(L"几何 · 深色网格"),
            TrSource(L"几何 · 浅色点阵"),
            TrSource(L"几何 · 深色点阵"),
            TrSource(L"几何 · 等角网格"),
            TrSource(L"动态流光 · 流动网格"),
            TrSource(L"动态流光 · 流动点阵"),
            TrSource(L"动态流光 · 流体渐变"),
            TrSource(L"本地图片壁纸"),
            TrSource(L"循环视频壁纸"),
            TrSource(L"Windows 系统壁纸（只读）")
        }, ui.bgModeCombo));

        bgBody.Children().Append(MakeSceneSliderRow(TrSource(L"图案密度"), ui.bgDensitySlider, 0.25, 3.0, 0.05, 2, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CanvasBackgroundConfig bg = m_timeline->scene.background;
            bg.pattern.density = static_cast<float>(v);
            auto r = SetTimelineBackground(*m_timeline, bg, m_timeline->scene.backgroundEnabled);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整背景密度"));
        }));
        bgBody.Children().Append(MakeSceneSliderRow(TrSource(L"图案透明"), ui.bgOpacitySlider, 0.05, 1.0, 0.05, 2, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CanvasBackgroundConfig bg = m_timeline->scene.background;
            bg.pattern.opacity = static_cast<float>(v);
            auto r = SetTimelineBackground(*m_timeline, bg, m_timeline->scene.backgroundEnabled);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整背景透明度"));
        }));
        bgBody.Children().Append(MakeSceneSliderRow(TrSource(L"流光速度"), ui.bgSpeedSlider, 0.1, 4.0, 0.1, 1, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CanvasBackgroundConfig bg = m_timeline->scene.background;
            bg.dynamic.speed = static_cast<float>(v);
            auto r = SetTimelineBackground(*m_timeline, bg, m_timeline->scene.backgroundEnabled);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整流光速度"));
        }));

        auto mediaRow = te::TeStack(c::Orientation::Horizontal, 6);
        ui.bgPickFileBtn = te::TeButton(m_theme, L"选择本地图片/视频…", m_theme.secondaryStyle, 11.0);
        ui.bgPickFileBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
        mediaRow.Children().Append(ui.bgPickFileBtn);
        ui.bgFileText = te::TeText(m_theme, L"", 10.5, true);
        ui.bgFileText.VerticalAlignment(x::VerticalAlignment::Center);
        ui.bgFileText.TextTrimming(x::TextTrimming::CharacterEllipsis);
        ui.bgFileText.MaxWidth(150);
        mediaRow.Children().Append(ui.bgFileText);
        bgBody.Children().Append(mediaRow);

        bgBody.Children().Append(makeCombo(TrSource(L"系统壁纸"), {}, ui.winWallpaperCombo));

        bgBody.Children().Append(MakeSceneSliderRow(TrSource(L"内边距"), ui.cardPaddingSlider, 0.0, 0.30, 0.01, 2, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CardLayoutSettings c = m_timeline->scene.card;
            c.paddingRatio = v;
            auto r = SetTimelineCardLayout(*m_timeline, c);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整卡片内边距"));
        }));
        bgBody.Children().Append(MakeSceneSliderRow(TrSource(L"缩放"), ui.cardScaleSlider, 0.5, 1.5, 0.02, 2, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CardLayoutSettings c = m_timeline->scene.card;
            c.scale = v;
            auto r = SetTimelineCardLayout(*m_timeline, c);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整卡片缩放"));
        }));
        bgBody.Children().Append(MakeSceneSliderRow(TrSource(L"圆角"), ui.cardRadiusSlider, 0.0, 64.0, 1.0, 0, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CardLayoutSettings c = m_timeline->scene.card;
            c.cornerRadiusPx = v;
            auto r = SetTimelineCardLayout(*m_timeline, c);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整卡片圆角"));
        }));
        bgBody.Children().Append(MakeSceneSliderRow(TrSource(L"描边"), ui.cardBorderSlider, 0.0, 8.0, 0.5, 1, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CardLayoutSettings c = m_timeline->scene.card;
            c.borderWidthPx = v;
            if (v > 0.0 && (c.borderColorRgba & 0xFFu) == 0u) c.borderColorRgba = 0xFFFFFF55u;
            auto r = SetTimelineCardLayout(*m_timeline, c);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整卡片描边"));
        }));
        bgBody.Children().Append(MakeSceneSliderRow(TrSource(L"阴影"), ui.cardShadowSlider, 0.0, 1.0, 0.05, 2, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CardLayoutSettings c = m_timeline->scene.card;
            c.shadowIntensity = v;
            if (v > 0.0 && c.shadowBlurRadiusPx <= 0.0) c.shadowBlurRadiusPx = 28.0;
            auto r = SetTimelineCardLayout(*m_timeline, c);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整卡片阴影"));
        }));
        bgBody.Children().Append(MakeSceneSliderRow(TrSource(L"背景模糊"), ui.cardBlurSlider, 0.0, 40.0, 1.0, 0, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CardLayoutSettings c = m_timeline->scene.card;
            c.backgroundBlurRadiusPx = v;
            auto r = SetTimelineCardLayout(*m_timeline, c);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整背景模糊"));
        }));
        bgCard.Child(bgBody);
        ui.section.Children().Append(bgCard);

        // ---- 3. Vector Mockup Frame ----
        auto mkCard = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
        auto mkBody = te::TeStack(c::Orientation::Vertical, 6);
        mkBody.Children().Append(te::TeText(m_theme, L"矢量样机外框", 11.5, false));
        mkBody.Children().Append(makeCombo(TrSource(L"外框预设"), {
            TrSource(L"无边框"), TrSource(L"现代桌面窗口（浅色）"), TrSource(L"现代桌面窗口（深色）"),
            TrSource(L"现代浏览器（浅色）"), TrSource(L"现代浏览器（深色）"), TrSource(L"自适应手机外框"), TrSource(L"自适应平板外框")
        }, ui.mockupCombo));

        auto titleRow = c::Grid{};
        titleRow.ColumnDefinitions().Append(te::TeColumn(68.0));
        titleRow.ColumnDefinitions().Append(te::TeColumnStar());
        titleRow.Children().Append(te::TeText(m_theme, L"窗口标题", 11.0, true));
        ui.mockupTitleBox = c::TextBox{};
        ui.mockupTitleBox.FontSize(11.5);
        ui.mockupTitleBox.PlaceholderText(TrSource(L"可选自定义窗口标题"));
        c::Grid::SetColumn(ui.mockupTitleBox, 1);
        titleRow.Children().Append(ui.mockupTitleBox);
        mkBody.Children().Append(titleRow);

        auto urlRow = c::Grid{};
        urlRow.ColumnDefinitions().Append(te::TeColumn(68.0));
        urlRow.ColumnDefinitions().Append(te::TeColumnStar());
        urlRow.Children().Append(te::TeText(m_theme, L"网址栏", 11.0, true));
        ui.mockupUrlBox = c::TextBox{};
        ui.mockupUrlBox.FontSize(11.5);
        ui.mockupUrlBox.PlaceholderText(L"https://app.local");
        c::Grid::SetColumn(ui.mockupUrlBox, 1);
        urlRow.Children().Append(ui.mockupUrlBox);
        mkBody.Children().Append(urlRow);

        ui.mockupFollow3dCheck = c::CheckBox{};
        ui.mockupFollow3dCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"随 3D 运镜一起透视变形"))));
        ui.mockupFollow3dCheck.FontSize(11.5);
        mkBody.Children().Append(ui.mockupFollow3dCheck);
        mkCard.Child(mkBody);
        ui.section.Children().Append(mkCard);

        // ---- 4. Camera Post, Beauty, Sync & CameraMotionClip ----
        auto camCard = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
        auto camBody = te::TeStack(c::Orientation::Vertical, 6);
        camBody.Children().Append(te::TeText(m_theme, L"摄像头后期、美颜与运动轨", 11.5, false));
        camBody.Children().Append(makeCombo(TrSource(L"形状预设"), {
            TrSource(L"圆角方形"), TrSource(L"横向 16:9"), TrSource(L"纵向 9:16"), TrSource(L"原始比例"), TrSource(L"圆形"), TrSource(L"全屏口播")
        }, ui.camShapeCombo));

        auto camOverlayRow = te::TeStack(c::Orientation::Horizontal, 6);
        ui.camOverlayCheck = c::CheckBox{};
        ui.camOverlayCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"画布拖拽定位框"))));
        ui.camOverlayCheck.FontSize(11.5);
        ui.camAvoidCheck = c::CheckBox{};
        ui.camAvoidCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"放大自动缩小避让"))));
        ui.camAvoidCheck.FontSize(11.5);
        camOverlayRow.Children().Append(ui.camOverlayCheck);
        camOverlayRow.Children().Append(ui.camAvoidCheck);
        camBody.Children().Append(camOverlayRow);

        camBody.Children().Append(MakeSceneSliderRow(TrSource(L"连续圆角"), ui.camRadiusSlider, 0.0, 0.5, 0.02, 2, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CameraPostLayout cam = m_timeline->scene.cameraPost;
            cam.cornerRadiusRatio = v;
            auto r = SetTimelineCameraPost(*m_timeline, cam, true);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整摄像头圆角"));
        }));
        camBody.Children().Append(MakeSceneSliderRow(TrSource(L"大小比例"), ui.camSizeSlider, 0.08, 0.85, 0.02, 2, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CameraPostLayout cam = m_timeline->scene.cameraPost;
            cam.sizeRatio = v;
            auto r = SetTimelineCameraPost(*m_timeline, cam, true);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整摄像头大小"));
        }));
        camBody.Children().Append(MakeSceneSliderRow(TrSource(L"蒙版缩放"), ui.camZoomSlider, 1.0, 3.0, 0.05, 2, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CameraPostLayout cam = m_timeline->scene.cameraPost;
            cam.framing.zoom = v;
            auto r = SetTimelineCameraPost(*m_timeline, cam, true);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整蒙版内缩放"));
        }));

        // Beauty controls
        ui.beautyEnableCheck = c::CheckBox{};
        ui.beautyEnableCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"启用 HLSL 轻量保边磨皮与亮肤"))));
        ui.beautyEnableCheck.FontSize(11.5);
        camBody.Children().Append(ui.beautyEnableCheck);
        camBody.Children().Append(MakeSceneSliderRow(TrSource(L"磨皮强度"), ui.beautySmoothSlider, 0.0, 1.0, 0.05, 2, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CameraBeautySettings bt = m_timeline->scene.beauty;
            bt.smoothStrength = static_cast<float>(v);
            auto r = SetTimelineCameraBeauty(*m_timeline, bt);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整磨皮强度"));
        }));
        camBody.Children().Append(MakeSceneSliderRow(TrSource(L"柔和亮肤"), ui.beautyBrightenSlider, 0.0, 1.0, 0.05, 2, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            CameraBeautySettings bt = m_timeline->scene.beauty;
            bt.brightenStrength = static_cast<float>(v);
            auto r = SetTimelineCameraBeauty(*m_timeline, bt);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整亮肤强度"));
        }));

        // ±10s multi-anchor audio/video sync
        camBody.Children().Append(MakeSceneSliderRow(TrSource(L"音画偏移"), ui.camSyncSlider, -10.0, 10.0, 0.05, 2, [this](double) {}));
        auto syncRow = te::TeStack(c::Orientation::Horizontal, 6);
        ui.camSyncAddBtn = te::TeButton(m_theme, L"添加当前时间锚点", m_theme.secondaryStyle, 11.0);
        ui.camSyncAddBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
        ui.camSyncClearBtn = te::TeButton(m_theme, L"清空锚点", m_theme.ghostStyle, 11.0);
        ui.camSyncClearBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
        syncRow.Children().Append(ui.camSyncAddBtn);
        syncRow.Children().Append(ui.camSyncClearBtn);
        camBody.Children().Append(syncRow);
        ui.camSyncInfoText = te::TeText(m_theme, L"音画同步锚点：0 个", 10.5, true, true);
        camBody.Children().Append(ui.camSyncInfoText);

        // Camera motion clip controls
        auto cmRow = te::TeStack(c::Orientation::Horizontal, 6);
        ui.camMotionAddBtn = te::TeButton(m_theme, L"+ 全屏过渡段", m_theme.secondaryStyle, 11.0);
        ui.camMotionAddBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
        ui.camMotionDelBtn = te::TeButton(m_theme, L"删除选中段", m_theme.ghostStyle, 11.0);
        ui.camMotionDelBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
        cmRow.Children().Append(ui.camMotionAddBtn);
        cmRow.Children().Append(ui.camMotionDelBtn);
        camBody.Children().Append(cmRow);
        camBody.Children().Append(makeCombo(TrSource(L"段目标形态"), {
            TrSource(L"圆角方形"), TrSource(L"横向 16:9"), TrSource(L"纵向 9:16"), TrSource(L"原始比例"), TrSource(L"圆形"), TrSource(L"全屏口播")
        }, ui.camMotionShapeCombo));
        ui.camMotionInfoText = te::TeText(m_theme, L"在时间线「摄像头」轨道点击或拖拽新建姿态过渡段", 10.5, true);
        ui.camMotionInfoText.TextWrapping(x::TextWrapping::Wrap);
        camBody.Children().Append(ui.camMotionInfoText);
        camCard.Child(camBody);
        ui.section.Children().Append(camCard);

        // ---- 5. Scene Presets & Cross-Cut Transitions ----
        auto prCard = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
        auto prBody = te::TeStack(c::Orientation::Vertical, 6);
        prBody.Children().Append(te::TeText(m_theme, L"个人场景预设与切点过渡", 11.5, false));

        auto saveRow = c::Grid{};
        saveRow.ColumnDefinitions().Append(te::TeColumnStar());
        saveRow.ColumnDefinitions().Append(te::TeColumnAuto());
        ui.presetNameBox = c::TextBox{};
        ui.presetNameBox.FontSize(11.5);
        ui.presetNameBox.PlaceholderText(TrSource(L"新预设名称"));
        saveRow.Children().Append(ui.presetNameBox);
        ui.presetSaveBtn = te::TeButton(m_theme, L"保存预设", m_theme.secondaryStyle, 11.0);
        ui.presetSaveBtn.Margin(x::Thickness{ 4, 0, 0, 0 });
        ui.presetSaveBtn.Padding(x::Thickness{ 8, 3, 8, 3 });
        c::Grid::SetColumn(ui.presetSaveBtn, 1);
        saveRow.Children().Append(ui.presetSaveBtn);
        prBody.Children().Append(saveRow);

        prBody.Children().Append(makeCombo(TrSource(L"已存预设"), {}, ui.presetCombo));

        auto prBtns1 = te::TeStack(c::Orientation::Horizontal, 4);
        ui.presetApplyAllBtn = te::TeButton(m_theme, L"套用全片", m_theme.secondaryStyle, 10.5);
        ui.presetApplyClipBtn = te::TeButton(m_theme, L"套用选中段", m_theme.secondaryStyle, 10.5);
        ui.presetClearClipBtn = te::TeButton(m_theme, L"清除段样式", m_theme.ghostStyle, 10.5);
        for (auto& b : { ui.presetApplyAllBtn, ui.presetApplyClipBtn, ui.presetClearClipBtn })
        {
            b.Padding(x::Thickness{ 6, 3, 6, 3 });
            prBtns1.Children().Append(b);
        }
        prBody.Children().Append(prBtns1);

        auto prBtns2 = te::TeStack(c::Orientation::Horizontal, 4);
        ui.presetSetDefaultBtn = te::TeButton(m_theme, L"设为新录制默认", m_theme.ghostStyle, 10.5);
        ui.presetDeleteBtn = te::TeButton(m_theme, L"删除预设", m_theme.ghostStyle, 10.5);
        for (auto& b : { ui.presetSetDefaultBtn, ui.presetDeleteBtn })
        {
            b.Padding(x::Thickness{ 6, 3, 6, 3 });
            prBtns2.Children().Append(b);
        }
        prBody.Children().Append(prBtns2);

        prBody.Children().Append(MakeSceneSliderRow(TrSource(L"切点过渡"), ui.cutDurationSlider, 0.0, 2.0, 0.05, 2, [this](double v)
        {
            if (m_updatingUi || !m_timeline) return;
            PresetTransitionConfig cfg = m_timeline->scene.cutTransition;
            cfg.durationSec = v;
            auto r = SetTimelineCutTransition(*m_timeline, cfg);
            if (r.Ok()) ApplySceneLive(std::move(r.value), TrS("已调整切点过渡时长"));
        }));
        prBody.Children().Append(makeCombo(TrSource(L"过渡缓动"), { TrSource(L"线性"), TrSource(L"平滑 S 曲线"), TrSource(L"三次缓动") }, ui.cutEasingCombo));
        prCard.Child(prBody);
        ui.section.Children().Append(prCard);

        body.Children().Append(ui.section);

        // ---- Wire UI event handlers (weak_ptr + AliveToken guarded) ----
        auto weak = weak_from_this();
        auto alive = m_alive;
        auto guard = [weak, alive]() -> std::shared_ptr<TimelineEditorWindow>
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return nullptr;
            return self;
        };

        ui.aspectCombo.SelectionChanged([guard](te::wf::IInspectable const&, c::SelectionChangedEventArgs const&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            const CanvasAspectPreset preset = te_scene::AspectPresetFromIndex(self->m_sceneUi.aspectCombo.SelectedIndex());
            self->SetSceneCanvasAspect(preset, self->m_timeline->scene.canvas.customWidth, self->m_timeline->scene.canvas.customHeight);
        });
        ui.applyCustomBtn.Click([guard](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            auto self = guard();
            if (!self || !self->m_timeline) return;
            const uint32_t w = static_cast<uint32_t>(std::max<long>(64, std::wcstol(self->m_sceneUi.customWidthBox.Text().c_str(), nullptr, 10)));
            const uint32_t h = static_cast<uint32_t>(std::max<long>(64, std::wcstol(self->m_sceneUi.customHeightBox.Text().c_str(), nullptr, 10)));
            self->SetSceneCanvasAspect(CanvasAspectPreset::Custom, w, h);
        });
        ui.cropOverlayCheck.Checked([guard](auto&&, auto&&) { if (auto s = guard(); s && !s->m_updatingUi) s->SetCropOverlayActive(true); });
        ui.cropOverlayCheck.Unchecked([guard](auto&&, auto&&) { if (auto s = guard(); s && !s->m_updatingUi) s->SetCropOverlayActive(false); });
        ui.cropClipScopeCheck.Checked([guard](auto&&, auto&&) { if (auto s = guard(); s && !s->m_updatingUi) { s->m_cropScopeClip = true; s->UpdateSceneOverlays(); s->UpdateSceneInspector(); } });
        ui.cropClipScopeCheck.Unchecked([guard](auto&&, auto&&) { if (auto s = guard(); s && !s->m_updatingUi) { s->m_cropScopeClip = false; s->UpdateSceneOverlays(); s->UpdateSceneInspector(); } });
        ui.cropResetBtn.Click([guard](auto&&, auto&&) { if (auto s = guard()) s->ResetSceneCrop(s->m_cropScopeClip); });

        ui.bgModeCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            CanvasBackgroundConfig bg = self->m_timeline->scene.background;
            bool enabled = self->m_timeline->scene.backgroundEnabled;
            te_scene::ApplyUiIndexToBackground(self->m_sceneUi.bgModeCombo.SelectedIndex(), enabled, bg);
            if (bg.kind == BackgroundKind::WindowsWallpaper && bg.windowsWallpaperPathUtf8.empty() && !self->m_windowsWallpapers.empty())
            {
                bg.windowsWallpaperPathUtf8 = self->m_windowsWallpapers.front().pathUtf8;
            }
            self->SetSceneBackground(bg, enabled);
        });
        ui.bgPickFileBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || !self->m_timeline) return;
            const bool isVideo = (self->m_timeline->scene.background.kind == BackgroundKind::LoopVideo);
            const std::string path = te_scene_ui::PickMediaFileUtf8(self->m_hwnd, isVideo);
            if (path.empty()) return;
            CanvasBackgroundConfig bg = self->m_timeline->scene.background;
            if (!isVideo && bg.kind != BackgroundKind::ImageFile) bg.kind = BackgroundKind::ImageFile;
            bg.media.filePathUtf8 = path;
            self->SetSceneBackground(bg, true);
        });
        ui.winWallpaperCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            const int idx = self->m_sceneUi.winWallpaperCombo.SelectedIndex();
            if (idx < 0 || static_cast<size_t>(idx) >= self->m_windowsWallpapers.size()) return;
            CanvasBackgroundConfig bg = self->m_timeline->scene.background;
            bg.kind = BackgroundKind::WindowsWallpaper;
            bg.windowsWallpaperPathUtf8 = self->m_windowsWallpapers[static_cast<size_t>(idx)].pathUtf8;
            self->SetSceneBackground(bg, true);
        });

        ui.mockupCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            const int idx = self->m_sceneUi.mockupCombo.SelectedIndex();
            if (idx < 0 || idx > static_cast<int>(MockupPreset::TabletAuto)) return;
            MockupSettings mk = self->m_timeline->scene.mockup;
            mk.preset = static_cast<MockupPreset>(idx);
            self->SetSceneMockup(mk, self->m_timeline->scene.mockupFollow3dMotion);
        });
        auto applyMockupText = [guard]()
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            MockupSettings mk = self->m_timeline->scene.mockup;
            mk.windowTitle = mortalsc::WideToUtf8(self->m_sceneUi.mockupTitleBox.Text().c_str());
            mk.addressBarText = mortalsc::WideToUtf8(self->m_sceneUi.mockupUrlBox.Text().c_str());
            if (mk.windowTitle == self->m_timeline->scene.mockup.windowTitle &&
                mk.addressBarText == self->m_timeline->scene.mockup.addressBarText) return;
            self->SetSceneMockup(mk, self->m_timeline->scene.mockupFollow3dMotion);
        };
        ui.mockupTitleBox.LostFocus([applyMockupText](auto&&, auto&&) { applyMockupText(); });
        ui.mockupUrlBox.LostFocus([applyMockupText](auto&&, auto&&) { applyMockupText(); });
        ui.mockupFollow3dCheck.Checked([guard](auto&&, auto&&)
        {
            if (auto s = guard(); s && !s->m_updatingUi && s->m_timeline) s->SetSceneMockup(s->m_timeline->scene.mockup, true);
        });
        ui.mockupFollow3dCheck.Unchecked([guard](auto&&, auto&&)
        {
            if (auto s = guard(); s && !s->m_updatingUi && s->m_timeline) s->SetSceneMockup(s->m_timeline->scene.mockup, false);
        });

        ui.camShapeCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            const int idx = self->m_sceneUi.camShapeCombo.SelectedIndex();
            if (idx < 0 || idx > static_cast<int>(CameraShapePreset::FullScreen)) return;
            CameraPostLayout cam = self->m_timeline->scene.cameraPost;
            cam.shape = static_cast<CameraShapePreset>(idx);
            if (cam.shape == CameraShapePreset::Circle) cam.cornerRadiusRatio = 0.5;
            else if (cam.shape == CameraShapePreset::FullScreen) cam.cornerRadiusRatio = 0.0;
            self->SetSceneCameraPost(cam, true);
        });
        ui.camOverlayCheck.Checked([guard](auto&&, auto&&) { if (auto s = guard(); s && !s->m_updatingUi) s->SetCameraOverlayActive(true); });
        ui.camOverlayCheck.Unchecked([guard](auto&&, auto&&) { if (auto s = guard(); s && !s->m_updatingUi) s->SetCameraOverlayActive(false); });
        ui.camAvoidCheck.Checked([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            CameraPostLayout cam = self->m_timeline->scene.cameraPost;
            cam.avoidance.enabled = true;
            self->SetSceneCameraPost(cam, true);
        });
        ui.camAvoidCheck.Unchecked([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            CameraPostLayout cam = self->m_timeline->scene.cameraPost;
            cam.avoidance.enabled = false;
            self->SetSceneCameraPost(cam, true);
        });
        ui.beautyEnableCheck.Checked([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            CameraBeautySettings bt = self->m_timeline->scene.beauty;
            bt.enabled = true;
            self->SetSceneCameraBeauty(bt);
        });
        ui.beautyEnableCheck.Unchecked([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            CameraBeautySettings bt = self->m_timeline->scene.beauty;
            bt.enabled = false;
            self->SetSceneCameraBeauty(bt);
        });
        ui.camSyncAddBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || !self->m_timeline) return;
            CameraPostLayout cam = self->m_timeline->scene.cameraPost;
            const double tSec = te::Te100ToSec(self->m_playhead100ns);
            const double offSec = self->m_sceneUi.camSyncSlider.slider ? self->m_sceneUi.camSyncSlider.slider.Value() : 0.0;
            if (!UpsertCameraSyncAnchor(cam.syncCurve, CameraSyncAnchor{ tSec, offSec }).Ok()) return;
            self->SetSceneCameraPost(cam, true);
        });
        ui.camSyncClearBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || !self->m_timeline) return;
            CameraPostLayout cam = self->m_timeline->scene.cameraPost;
            cam.syncCurve.anchors.clear();
            self->SetSceneCameraPost(cam, true);
        });
        ui.camMotionAddBtn.Click([guard](auto&&, auto&&)
        {
            if (auto s = guard()) s->AddCameraMotionClipAt(s->m_playhead100ns, te_scene::kDefaultCameraMotionDurationSec, CameraShapePreset::FullScreen, nullptr);
        });
        ui.camMotionDelBtn.Click([guard](auto&&, auto&&) { if (auto s = guard()) s->RemoveCameraMotionClipSelected(); });
        ui.camMotionShapeCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline || self->m_camMotionSelId.empty()) return;
            const CameraMotionClip* cm = te_scene::FindCameraMotion(*self->m_timeline, self->m_camMotionSelId);
            if (!cm) return;
            const int idx = self->m_sceneUi.camMotionShapeCombo.SelectedIndex();
            if (idx < 0 || idx > static_cast<int>(CameraShapePreset::FullScreen)) return;
            CameraMotionClip next = *cm;
            next.targetLayout.shape = static_cast<CameraShapePreset>(idx);
            auto r = te_scene::UpdateCameraMotionClip(*self->m_timeline, next);
            if (r.Ok()) self->ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已更新摄像头段形态"));
        });

        ui.presetSaveBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || !self->m_timeline) return;
            std::string name = mortalsc::WideToUtf8(self->m_sceneUi.presetNameBox.Text().c_str());
            if (name.empty()) name = TrS("自定义场景预设");
            std::string id = "preset_" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
            self->SaveCurrentScenePreset(id, name, false, {});
        });
        ui.presetApplyAllBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self) return;
            const int idx = self->m_sceneUi.presetCombo.SelectedIndex();
            if (idx >= 0 && static_cast<size_t>(idx) < self->m_cachedScenePresets.size())
            {
                self->ApplyScenePreset(self->m_cachedScenePresets[static_cast<size_t>(idx)], false);
            }
        });
        ui.presetApplyClipBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self) return;
            const int idx = self->m_sceneUi.presetCombo.SelectedIndex();
            if (idx >= 0 && static_cast<size_t>(idx) < self->m_cachedScenePresets.size())
            {
                self->ApplyScenePreset(self->m_cachedScenePresets[static_cast<size_t>(idx)], true);
            }
        });
        ui.presetClearClipBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || !self->m_timeline) return;
            const std::string cid = te_scene_ui::ActiveClipIdForScope(self->m_selection, self->m_timeline.get(), self->m_playhead100ns);
            if (cid.empty()) return;
            auto r = ClearClipScenePreset(*self->m_timeline, cid);
            if (r.Ok()) self->ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已清除片段场景样式"));
        });
        ui.presetSetDefaultBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self) return;
            const int idx = self->m_sceneUi.presetCombo.SelectedIndex();
            if (idx < 0 || static_cast<size_t>(idx) >= self->m_cachedScenePresets.size()) return;
            const std::string dir = GetScenePresetsDirUtf8();
            if (te_scene::SetDefaultScenePresetInDir(self->m_cachedScenePresets[static_cast<size_t>(idx)].id, dir).Ok())
            {
                self->RefreshScenePresetsList({});
                self->SetStatus(TrS("已设为新录制默认场景预设"));
            }
        });
        ui.presetDeleteBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self) return;
            const int idx = self->m_sceneUi.presetCombo.SelectedIndex();
            if (idx < 0 || static_cast<size_t>(idx) >= self->m_cachedScenePresets.size()) return;
            const std::string dir = GetScenePresetsDirUtf8();
            if (DeleteScenePresetInDirectory(self->m_cachedScenePresets[static_cast<size_t>(idx)].id, dir).Ok())
            {
                self->RefreshScenePresetsList({});
                self->SetStatus(TrS("已删除场景预设"));
            }
        });
        ui.cutEasingCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            const int idx = self->m_sceneUi.cutEasingCombo.SelectedIndex();
            if (idx < 0 || idx > 2) return;
            self->SetSceneCutTransition(self->m_timeline->scene.cutTransition.durationSec, static_cast<PresetTransitionEasing>(idx));
        });

        RefreshWindowsWallpapersList();
        RefreshScenePresetsList({});
    }

    inline void TimelineEditorWindow::RefreshWindowsWallpapersList()
    {
        namespace c = te::ctl;
        if (!m_sceneUi.winWallpaperCombo) return;
        const bool prevGuard = m_updatingUi;
        m_updatingUi = true;
        auto provider = CreateSystemWindowsWallpaperProvider();
        m_windowsWallpapers = provider ? DiscoverWindowsWallpapers(*provider) : std::vector<WallpaperEntry>{};
        m_sceneUi.winWallpaperCombo.Items().Clear();
        for (const auto& w : m_windowsWallpapers)
        {
            c::ComboBoxItem ci;
            std::wstring lbl = mortalsc::Utf8ToWide(w.displayName.empty() ? w.pathUtf8 : w.displayName);
            if (w.isCurrentDesktop) lbl = TrSource(L"★ 当前桌面 · ") + lbl;
            ci.Content(winrt::box_value(winrt::hstring(lbl)));
            ci.FontSize(11.5);
            m_sceneUi.winWallpaperCombo.Items().Append(ci);
        }
        m_updatingUi = prevGuard;
    }

    inline void TimelineEditorWindow::RefreshScenePresetsList(const std::string& presetsDirOverride)
    {
        namespace c = te::ctl;
        if (!m_sceneUi.presetCombo) return;
        const bool prevGuard = m_updatingUi;
        m_updatingUi = true;
        const std::string dir = presetsDirOverride.empty() ? GetScenePresetsDirUtf8() : presetsDirOverride;
        auto listed = ListScenePresetsInDirectory(dir);
        m_cachedScenePresets = listed.Ok() ? std::move(listed.value) : std::vector<ScenePreset>{};
        m_sceneUi.presetCombo.Items().Clear();
        for (const auto& p : m_cachedScenePresets)
        {
            c::ComboBoxItem ci;
            std::wstring lbl = mortalsc::Utf8ToWide(p.name.empty() ? p.id : p.name);
            if (p.isDefaultForNewRecordings) lbl += TrSource(L"（默认）");
            ci.Content(winrt::box_value(winrt::hstring(lbl)));
            ci.FontSize(11.5);
            m_sceneUi.presetCombo.Items().Append(ci);
        }
        if (!m_cachedScenePresets.empty()) m_sceneUi.presetCombo.SelectedIndex(0);
        m_updatingUi = prevGuard;
    }

    inline void TimelineEditorWindow::UpdateSceneInspector()
    {
        if (!m_sceneUi.section || !m_timeline) return;
        const SceneTrack& sc = m_timeline->scene;
        auto& ui = m_sceneUi;
        const bool busy = (m_exportState == ExportState::Running);

        auto setSl = [](MotionSlider& s, double v)
        {
            if (s.slider) s.slider.Value(v);
            if (s.value)
            {
                wchar_t buf[32]{};
                swprintf_s(buf, L"%.2f", v);
                s.value.Text(winrt::hstring(buf));
            }
        };

        if (ui.aspectCombo)
        {
            ui.aspectCombo.SelectedIndex(te_scene::AspectPresetToIndex(sc.canvas.aspectPreset));
            ui.aspectCombo.IsEnabled(!busy);
        }
        if (ui.customSizeRow)
        {
            ui.customSizeRow.Visibility(sc.canvas.aspectPreset == CanvasAspectPreset::Custom
                ? te::xaml::Visibility::Visible : te::xaml::Visibility::Collapsed);
        }
        if (ui.customWidthBox) ui.customWidthBox.Text(winrt::hstring(std::to_wstring(sc.canvas.customWidth)));
        if (ui.customHeightBox) ui.customHeightBox.Text(winrt::hstring(std::to_wstring(sc.canvas.customHeight)));

        if (ui.cropOverlayCheck) te_detail::TeSetToggle(ui.cropOverlayCheck, m_cropOverlayActive);
        if (ui.cropClipScopeCheck) te_detail::TeSetToggle(ui.cropClipScopeCheck, m_cropScopeClip);
        if (ui.cropReadoutText)
        {
            const std::string cid = m_cropScopeClip
                ? te_scene_ui::ActiveClipIdForScope(m_selection, m_timeline.get(), m_playhead100ns)
                : std::string();
            const NormalizedRect2D cr = (!cid.empty() && m_cropScopeClip)
                ? sc.EffectiveCropForClip(cid) : sc.canvas.crop.rect;
            wchar_t buf[128]{};
            swprintf_s(buf, TrSource(L"裁切(%ls)：%.0f%%×%.0f%% @ (%.0f%%, %.0f%%)").c_str(),
                (m_cropScopeClip ? TrSource(L"当前片段") : TrSource(L"整段源")).c_str(),
                cr.width * 100.0, cr.height * 100.0, cr.left * 100.0, cr.top * 100.0);
            ui.cropReadoutText.Text(winrt::hstring(buf));
        }

        if (ui.bgModeCombo) ui.bgModeCombo.SelectedIndex(te_scene::BackgroundToUiIndex(sc.backgroundEnabled, sc.background));
        setSl(ui.bgDensitySlider, sc.background.pattern.density);
        setSl(ui.bgOpacitySlider, sc.background.pattern.opacity);
        setSl(ui.bgSpeedSlider, sc.background.dynamic.speed);
        if (ui.bgFileText) ui.bgFileText.Text(winrt::hstring(mortalsc::Utf8ToWide(te_detail::FileNameOf(sc.background.media.filePathUtf8))));

        setSl(ui.cardPaddingSlider, sc.card.paddingRatio);
        setSl(ui.cardScaleSlider, sc.card.scale);
        setSl(ui.cardRadiusSlider, sc.card.cornerRadiusPx);
        setSl(ui.cardBorderSlider, sc.card.borderWidthPx);
        setSl(ui.cardShadowSlider, sc.card.shadowIntensity);
        setSl(ui.cardBlurSlider, sc.card.backgroundBlurRadiusPx);

        if (ui.mockupCombo) ui.mockupCombo.SelectedIndex(static_cast<int>(sc.mockup.preset));
        if (ui.mockupTitleBox) ui.mockupTitleBox.Text(winrt::hstring(mortalsc::Utf8ToWide(sc.mockup.windowTitle)));
        if (ui.mockupUrlBox) ui.mockupUrlBox.Text(winrt::hstring(mortalsc::Utf8ToWide(sc.mockup.addressBarText)));
        if (ui.mockupFollow3dCheck) te_detail::TeSetToggle(ui.mockupFollow3dCheck, sc.mockupFollow3dMotion);

        if (ui.camShapeCombo) ui.camShapeCombo.SelectedIndex(static_cast<int>(sc.cameraPost.shape));
        if (ui.camOverlayCheck) te_detail::TeSetToggle(ui.camOverlayCheck, m_cameraOverlayActive);
        if (ui.camAvoidCheck) te_detail::TeSetToggle(ui.camAvoidCheck, sc.cameraPost.avoidance.enabled);
        setSl(ui.camRadiusSlider, sc.cameraPost.cornerRadiusRatio);
        setSl(ui.camSizeSlider, sc.cameraPost.sizeRatio);
        setSl(ui.camZoomSlider, sc.cameraPost.framing.zoom);

        if (ui.beautyEnableCheck) te_detail::TeSetToggle(ui.beautyEnableCheck, sc.beauty.enabled);
        setSl(ui.beautySmoothSlider, sc.beauty.smoothStrength);
        setSl(ui.beautyBrightenSlider, sc.beauty.brightenStrength);
        if (ui.camSyncInfoText)
        {
            const double curOff = EvaluateCameraSyncOffsetSec(sc.cameraPost.syncCurve, te::Te100ToSec(m_playhead100ns));
            wchar_t buf[96]{};
            swprintf_s(buf, TrSource(L"音画同步锚点：%zu 个 · 当前偏移 %+.2fs").c_str(), sc.cameraPost.syncCurve.anchors.size(), curOff);
            ui.camSyncInfoText.Text(winrt::hstring(buf));
        }

        const CameraMotionClip* selCm = m_camMotionSelId.empty() ? nullptr : te_scene::FindCameraMotion(*m_timeline, m_camMotionSelId);
        if (ui.camMotionDelBtn) ui.camMotionDelBtn.IsEnabled(selCm != nullptr && !busy);
        if (ui.camMotionShapeCombo)
        {
            ui.camMotionShapeCombo.IsEnabled(selCm != nullptr && !busy);
            if (selCm) ui.camMotionShapeCombo.SelectedIndex(static_cast<int>(selCm->targetLayout.shape));
        }
        if (ui.camMotionInfoText)
        {
            if (selCm)
            {
                ui.camMotionInfoText.Text(winrt::hstring(
                    TrSource(L"已选摄像头段：") + te_scene::CameraMotionClipLabel(*selCm) + L" (" +
                    te_detail::SpanText(selCm->start100ns, selCm->End100ns()) + L")"));
            }
            else
            {
                ui.camMotionInfoText.Text(winrt::hstring(
                    TrSource(L"摄像头运镜段：") + std::to_wstring(sc.cameraMotions.size()) + TrSource(L" 个（点击轨道新建或选中编辑）")));
            }
        }

        setSl(ui.cutDurationSlider, sc.cutTransition.durationSec);
        if (ui.cutEasingCombo) ui.cutEasingCombo.SelectedIndex(static_cast<int>(sc.cutTransition.easing));
    }

    // -----------------------------------------------------------------------
    // CameraMotionClip lane interaction & public v0.10 automation APIs
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::OnCameraMotionClicked(const std::string& id, bool ctrl)
    {
        if (ctrl && m_camMotionSelId == id)
        {
            ClearCameraMotionSelection();
        }
        else
        {
            SelectCameraMotionClip(id);
        }
    }

    inline void TimelineEditorWindow::OnCameraMotionLaneCreate(int64_t start100ns, int64_t duration100ns)
    {
        const double durSec = duration100ns > 0 ? te_motion::ToSec(duration100ns) : te_scene::kDefaultCameraMotionDurationSec;
        AddCameraMotionClipAt(start100ns, durSec, CameraShapePreset::FullScreen, nullptr);
    }

    inline void TimelineEditorWindow::OnCameraMotionDrag(const std::string& id, int64_t start100ns, int64_t duration100ns, bool final)
    {
        if (!m_timeline) return;
        auto r = te_scene::SetCameraMotionTiming(*m_timeline, id, start100ns, duration100ns);
        if (!r.Ok()) return;
        if (final)
        {
            ApplySceneLive(std::move(r.value), TrS("已调整摄像头运镜段时机"));
            CommitSceneLive();
        }
        else
        {
            ApplySceneLive(std::move(r.value), TrS("已调整摄像头运镜段时机"));
        }
    }

    inline bool TimelineEditorWindow::SelectCameraMotionClip(const std::string& id)
    {
        if (!m_timeline || !te_scene::FindCameraMotion(*m_timeline, id)) return false;
        m_camMotionSelId = id;
        m_motionSel.Clear();
        // v0.11: exclusive with the audio clip selection.
        if (!m_audioSelId.empty())
        {
            m_audioSelId.clear();
            m_timelineCtl.SetAudioSelection(std::string());
        }
        m_timelineCtl.SetCameraMotionSelection(id);
        const CameraMotionClip* cm = te_scene::FindCameraMotion(*m_timeline, id);
        if (cm && (m_playhead100ns < cm->start100ns || m_playhead100ns >= cm->End100ns()))
        {
            SetPlayhead100ns(cm->start100ns);
        }
        // v0.12: exclusive with the visual clip selection.
        if (!m_visualSelId.empty())
        {
            m_visualSelId.clear();
            m_timelineCtl.SetVisualSelection(std::string());
        }
        // v0.13: exclusive with the subtitle cue selection.
        if (!m_subSelId.empty()) ClearSubtitleSelection();
        // v0.14: exclusive with the HTML motion clip selection.
        if (!m_htmlSelId.empty() || !m_pendingHtmlSelId.empty())
        {
            m_htmlSelId.clear();
            m_pendingHtmlSelId.clear();
            m_htmlSelElementId.clear();
            m_timelineCtl.SetHtmlSelection(std::string());
        }
        UpdateInspector();
        UpdateToolbarState();
        UpdateSceneOverlays();
        UpdateVisualOverlays();
        return true;
    }

    inline void TimelineEditorWindow::ClearCameraMotionSelection()
    {
        if (m_camMotionSelId.empty()) return;
        m_camMotionSelId.clear();
        m_timelineCtl.SetCameraMotionSelection({});
        UpdateInspector();
        UpdateToolbarState();
    }

    inline bool TimelineEditorWindow::AddCameraMotionClipAt(
        int64_t start100ns, double durationSec, CameraShapePreset targetShape, std::string* outId)
    {
        if (!m_timeline) return false;
        std::string newId;
        auto r = te_scene::AddCameraMotionAtNextFreeSlot(
            *m_timeline, start100ns, te_motion::SecTo100(durationSec), targetShape, &newId);
        if (!r.Ok())
        {
            SetStatus(TrS("新建摄像头段失败：") + r.error.message);
            return false;
        }
        m_pendingCamMotionSelId = newId;
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已新建摄像头运镜段"));
        if (outId) *outId = newId;
        return true;
    }

    inline bool TimelineEditorWindow::RemoveCameraMotionClipSelected()
    {
        if (!m_timeline || m_camMotionSelId.empty()) return false;
        auto r = RemoveCameraMotionClip(*m_timeline, m_camMotionSelId);
        if (!r.Ok())
        {
            SetStatus(TrS("删除摄像头段失败：") + r.error.message);
            return false;
        }
        m_camMotionSelId.clear();
        m_timelineCtl.SetCameraMotionSelection({});
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已删除摄像头运镜段"));
        return true;
    }

    inline int TimelineEditorWindow::CameraMotionClipCount() const noexcept
    {
        return m_timeline ? static_cast<int>(m_timeline->scene.cameraMotions.size()) : 0;
    }

    inline bool TimelineEditorWindow::SetSceneCanvasAspect(CanvasAspectPreset preset, uint32_t customW, uint32_t customH)
    {
        if (!m_timeline) return false;
        CanvasLayoutConfig cfg = m_timeline->scene.canvas;
        cfg.aspectPreset = preset;
        if (preset == CanvasAspectPreset::Custom)
        {
            cfg.customWidth = customW >= 64u ? customW : 1920u;
            cfg.customHeight = customH >= 64u ? customH : 1080u;
        }
        auto r = SetTimelineCanvasLayout(*m_timeline, cfg);
        if (!r.Ok())
        {
            SetStatus(TrS("画布比例无效：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已更新画布比例"));
        ComputePreviewSize();
        UpdateMonitorOverlaySize();
        return true;
    }

    inline bool TimelineEditorWindow::SetSceneCrop(const NormalizedRect2D& rect, bool clipOverride)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = clipOverride
            ? SetTimelineClipCrop(*m_timeline, te_scene_ui::ActiveClipIdForScope(m_selection, m_timeline.get(), m_playhead100ns), rect)
            : SetTimelineSourceCrop(*m_timeline, rect);
        if (!r.Ok())
        {
            SetStatus(TrS("裁切参数无效：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, clipOverride ? TrS("已更新片段裁切") : TrS("已更新源裁切"));
        return true;
    }

    inline bool TimelineEditorWindow::ResetSceneCrop(bool clipOverride)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = clipOverride
            ? ClearTimelineClipCrop(*m_timeline, te_scene_ui::ActiveClipIdForScope(m_selection, m_timeline.get(), m_playhead100ns))
            : SetTimelineSourceCrop(*m_timeline, NormalizedRect2D{ 0.0, 0.0, 1.0, 1.0 });
        if (!r.Ok()) return false;
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已重置裁切"));
        return true;
    }

    inline void TimelineEditorWindow::SetCropOverlayActive(bool active)
    {
        m_cropOverlayActive = active;
        if (active) m_cameraOverlayActive = false;
        UpdateToolbarState();
        UpdateInspector();
        UpdateSceneOverlays();
    }

    inline void TimelineEditorWindow::SetCameraOverlayActive(bool active)
    {
        m_cameraOverlayActive = active;
        if (active) m_cropOverlayActive = false;
        UpdateToolbarState();
        UpdateInspector();
        UpdateSceneOverlays();
    }

    inline bool TimelineEditorWindow::SetSceneBackground(const CanvasBackgroundConfig& bg, bool enabled)
    {
        if (!m_timeline) return false;
        auto r = SetTimelineBackground(*m_timeline, bg, enabled);
        if (!r.Ok())
        {
            SetStatus(TrS("背景设置无效：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已更新画布背景"));
        return true;
    }

    inline bool TimelineEditorWindow::SetSceneCardLayout(const CardLayoutSettings& card)
    {
        if (!m_timeline) return false;
        auto r = SetTimelineCardLayout(*m_timeline, card);
        if (!r.Ok())
        {
            SetStatus(TrS("卡片布局无效：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已更新卡片布局"));
        ComputePreviewSize();
        UpdateMonitorOverlaySize();
        return true;
    }

    inline bool TimelineEditorWindow::SetSceneMockup(const MockupSettings& mockup, bool follow3dMotion)
    {
        if (!m_timeline) return false;
        auto r = SetTimelineMockup(*m_timeline, mockup, follow3dMotion);
        if (!r.Ok())
        {
            SetStatus(TrS("样机外框设置无效：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已更新矢量样机外框"));
        return true;
    }

    inline bool TimelineEditorWindow::SetSceneCameraPost(const CameraPostLayout& cam, bool customized)
    {
        if (!m_timeline) return false;
        auto r = SetTimelineCameraPost(*m_timeline, cam, customized);
        if (!r.Ok())
        {
            SetStatus(TrS("摄像头布局无效：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已更新摄像头后期布局"));
        return true;
    }

    inline bool TimelineEditorWindow::SetSceneCameraBeauty(const CameraBeautySettings& beauty)
    {
        if (!m_timeline) return false;
        auto r = SetTimelineCameraBeauty(*m_timeline, beauty);
        if (!r.Ok())
        {
            SetStatus(TrS("美颜参数无效：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已更新摄像头轻量美颜"));
        return true;
    }

    inline bool TimelineEditorWindow::SaveCurrentScenePreset(
        const std::string& id, const std::string& name, bool isDefault, const std::string& presetsDirOverride)
    {
        if (!m_timeline) return false;
        ScenePreset p = BuildScenePresetFromTimeline(*m_timeline, id, name);
        p.isDefaultForNewRecordings = isDefault;
        const std::string dir = presetsDirOverride.empty() ? GetScenePresetsDirUtf8() : presetsDirOverride;
        ErrorInfo err = SaveScenePresetToDirectory(p, dir);
        if (!err.Ok())
        {
            SetStatus(TrS("保存场景预设失败：") + err.message);
            return false;
        }
        if (isDefault) te_scene::SetDefaultScenePresetInDir(p.id, dir);
        RefreshScenePresetsList(presetsDirOverride);
        SetStatus(TrS("已保存场景预设：") + p.name);
        return true;
    }

    inline bool TimelineEditorWindow::ApplyScenePreset(const ScenePreset& preset, bool clipOnly)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = clipOnly
            ? ApplyScenePresetToClip(*m_timeline, te_scene_ui::ActiveClipIdForScope(m_selection, m_timeline.get(), m_playhead100ns), preset)
            : ApplyScenePresetToTimeline(*m_timeline, preset);
        if (!r.Ok())
        {
            SetStatus(TrS("套用场景预设失败：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, clipOnly ? TrS("已套用片段场景预设") : TrS("已套用全片场景预设"));
        ComputePreviewSize();
        UpdateMonitorOverlaySize();
        return true;
    }

    inline bool TimelineEditorWindow::SetSceneCutTransition(double durationSec, PresetTransitionEasing easing)
    {
        if (!m_timeline) return false;
        auto r = SetTimelineCutTransition(*m_timeline, PresetTransitionConfig{ durationSec, easing });
        if (!r.Ok())
        {
            SetStatus(TrS("切点过渡设置无效：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<EditTimeline>(std::move(r.value)), true, TrS("已更新切点过渡"));
        return true;
    }

    inline std::string TimelineEditorWindow::SceneSummaryUtf8() const
    {
        return m_timeline ? FormatSceneSummary(m_timeline->scene) : std::string();
    }

    inline TimelineEditorWindow::SceneOverlayClipState TimelineEditorWindow::SceneOverlayClips() const noexcept
    {
        SceneOverlayClipState s{};
        auto read = [](te::ctl::Canvas const& cv, double& cw, double& ch, double& rw, double& rh) noexcept
        {
            if (!cv) return;
            cw = cv.ActualWidth();
            ch = cv.ActualHeight();
            const te::med::RectangleGeometry clip = cv.Clip();
            if (!clip) return;
            const te::wf::Rect r = clip.Rect();
            rw = r.Width;
            rh = r.Height;
        };
        read(m_cropOverlay.canvas, s.cropCanvasW, s.cropCanvasH, s.cropClipW, s.cropClipH);
        read(m_cameraOverlay.canvas, s.camCanvasW, s.camCanvasH, s.camClipW, s.camClipH);
        return s;
    }

    inline bool TimelineEditorWindow::ProbeSceneOverlayCoords(SceneOverlayCoordProbe& out) const
    {
        out = SceneOverlayCoordProbe{};
        if (!m_timeline || !(m_monitorFrameW > 4.0) || !(m_monitorFrameH > 4.0)) return false;
        const uint32_t cw = m_previewW > 0 ? m_previewW : (m_primaryW > 0 ? m_primaryW : 1920u);
        const uint32_t ch = m_previewH > 0 ? m_previewH : (m_primaryH > 0 ? m_primaryH : 1080u);
        const NormalizedRect2D screenArea = te_scene::ComputeScreenAreaNorm(
            *m_timeline, cw, ch, m_primaryW, m_primaryH);
        const NormalizedRect2D cropCanvas = te_scene::CropRectToCanvasNorm(
            m_timeline->scene.canvas.crop.rect, screenArea);
        const EvaluatedCameraGeometry camGeom = EvaluateCameraGeometry(
            m_timeline->scene.cameraPost, cw, ch, 160u, 120u,
            m_timeline->scene.cameraPost.avoidance.safeMarginNorm);
        out.valid = true;
        out.lowRes = m_layout.lowResPreview;
        out.previewW = cw;
        out.previewH = ch;
        out.cropNorm = cropCanvas;
        out.cameraNorm = camGeom.rectNorm;
        return true;
    }

    inline bool TimelineEditorWindow::ProbeCodecExportEstimate(
        uint32_t srcW, uint32_t srcH, VideoCodec codec, TimelineExportResolution res,
        TimelineExportEstimate& outEst, std::wstring& outNotice) const
    {
        outEst = TimelineExportEstimate{};
        outNotice.clear();
        if (!m_timeline) return false;
        TimelineExportOptions opts{};
        opts.resolution = res;
        opts.codec = codec;
        opts.fps = 30;
        opts.quality = TimelineExportQuality::High;
        opts.estimateOnly = true;
        auto r = EstimateTimelineExport(*m_timeline, opts, srcW, srcH);
        if (!r.Ok()) return false;
        outEst = r.value;
        outNotice = te_scene::FormatCodecClampNotice(outEst);
        return true;
    }

} // namespace mortalsc::ui
