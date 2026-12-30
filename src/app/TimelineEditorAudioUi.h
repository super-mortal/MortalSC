#pragma once

// ---------------------------------------------------------------------------
// v0.11 音频混音 WinUI 3 UI definitions for TimelineEditorWindow.
// Included at the bottom of TimelineEditorWindow.h (header-only; keeps
// MortalSC.vcxproj untouched).
//
// Threading model
//   UI thread        inspector, selection, edits (ApplyTimeline / live funnel)
//   audio thread     TimelineAudioSession (the export mix engine) + the WASAPI
//                    PcmPlayer; renders the playhead and publishes the heard
//                    position as the playback master clock
//   analysis thread  AnalyzeTimelineAudioMix (ducking envelope + LUFS)
//   m4a thread       ExportEditTimelineToM4a (one per job)
//   mixer drain      voice-over WAV + per-chunk peaks (AudioCaptureMixer
//                    callbacks; they only touch the VoiceoverJob object)
//   Every worker marshals back through the DispatcherQueue with
//   weak_from_this() + AliveToken; nothing here touches XAML off-thread.
// ---------------------------------------------------------------------------

namespace mortalsc::ui
{
    // -----------------------------------------------------------------------
    // Constants / small helpers
    // -----------------------------------------------------------------------
    namespace te_audio_ui
    {
        constexpr uint32_t kSampleRate = 48000;
        constexpr uint32_t kRenderFrames = 2400;          // 50 ms blocks pushed to the player
        constexpr uint32_t kTargetBufferFrames = 24000;   // 500 ms of audio kept queued
        constexpr int64_t kChunk100ns = 200'000;          // mixer chunk (20 ms) in 100 ns
        constexpr int64_t kVoChunkFrames = 960;           // AudioCaptureMixer::kChunkFrames
        constexpr int64_t kVoKeepLead100ns = 800'000;     // 80 ms kept before the first voiced block
        constexpr float kVoVoicedPeak = 0.02f;
        constexpr size_t kVoWaveBlocks = 240;             // waveform window (20 ms blocks)
        constexpr int kValueColumnPx = 64;

        inline int64_t FramesTo100ns(int64_t frames) noexcept
        {
            return (frames * 10'000'000LL) / static_cast<int64_t>(kSampleRate);
        }
        inline int64_t Hun100nsToFrames(int64_t t100ns) noexcept
        {
            return (t100ns * static_cast<int64_t>(kSampleRate)) / 10'000'000LL;
        }
        inline double DbToLin(double db) noexcept
        {
            return std::pow(10.0, db / 20.0);
        }
        inline std::wstring PeakDbText(float peak)
        {
            if (!(peak > 1.0e-5f)) return L"-inf dB";
            wchar_t buf[32]{};
            swprintf_s(buf, L"%.0f dB", 20.0 * std::log10(static_cast<double>(peak)));
            return buf;
        }
        inline int DenoiseIndex(AudioDenoiseMode mode) noexcept
        {
            return std::clamp(static_cast<int>(mode), 0, static_cast<int>(AudioDenoiseMode::Strong));
        }
        inline AudioDenoiseMode DenoiseFromIndex(int index) noexcept
        {
            return static_cast<AudioDenoiseMode>(std::clamp(index, 0, static_cast<int>(AudioDenoiseMode::Strong)));
        }
        inline std::vector<std::wstring> DenoiseLabels()
        {
            return { TrSource(L"关闭"), TrSource(L"轻度"), TrSource(L"标准"), TrSource(L"强烈") };
        }
        inline int ClipKindIndex(AudioClipKind kind) noexcept
        {
            return std::clamp(static_cast<int>(kind), 0, static_cast<int>(AudioClipKind::Voiceover));
        }
        inline AudioClipKind ClipKindFromIndex(int index) noexcept
        {
            return static_cast<AudioClipKind>(std::clamp(index, 0, static_cast<int>(AudioClipKind::Voiceover)));
        }
        inline std::wstring ClipKindLabel(AudioClipKind kind)
        {
            switch (kind)
            {
            case AudioClipKind::Music: return TrSource(L"音乐");
            case AudioClipKind::Sfx: return TrSource(L"音效");
            case AudioClipKind::Voiceover: return TrSource(L"旁白");
            }
            return TrSource(L"音频");
        }
        inline std::vector<std::wstring> TypingSoundLabels()
        {
            return { TrSource(L"机械"), TrSource(L"薄膜"), TrSource(L"柔和"), TrSource(L"打字机") };
        }
        inline std::vector<std::wstring> ClickSoundLabels()
        {
            return { TrSource(L"清脆"), TrSource(L"轻柔"), TrSource(L"低沉") };
        }
        inline std::vector<std::wstring> WhooshSoundLabels()
        {
            return { TrSource(L"空气"), TrSource(L"电影感") };
        }

        // Picks a local audio file (WAV / MP3 / M4A / FLAC / OGG / WMA / MP4).
        inline std::string PickAudioFileUtf8(HWND owner)
        {
            std::string chosen;
            winrt::com_ptr<IFileOpenDialog> dlg;
            HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.put()));
            if (FAILED(hr) || !dlg) return chosen;
            DWORD opts = 0;
            if (SUCCEEDED(dlg->GetOptions(&opts)))
            {
                dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_FILEMUSTEXIST);
            }
            const std::wstring specLabel0 = TrSource(L"音频文件 (*.wav;*.mp3;*.m4a;*.aac;*.flac;*.ogg;*.wma)");
            const std::wstring specLabel1 = TrSource(L"视频文件 (*.mp4;*.mov;*.mkv)");
            const std::wstring specLabel2 = TrSource(L"所有文件 (*.*)");
            const COMDLG_FILTERSPEC spec[] = {
                { specLabel0.c_str(), L"*.wav;*.mp3;*.m4a;*.aac;*.flac;*.ogg;*.wma" },
                { specLabel1.c_str(), L"*.mp4;*.mov;*.mkv" },
                { specLabel2.c_str(), L"*.*" },
            };
            dlg->SetFileTypes(3, spec);
            dlg->SetTitle(TrSource(L"选择音乐 / 音效文件").c_str());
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

        inline std::string ToLowerAscii(std::string s)
        {
            for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            return s;
        }
        inline bool EndsWithNoCase(const std::string& text, const char* suffix)
        {
            const std::string tail = ToLowerAscii(suffix);
            const std::string s = ToLowerAscii(text);
            return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
        }
    } // namespace te_audio_ui

    // -----------------------------------------------------------------------
    // Slider row with a value suffix ("+3.0 dB", "20 ms", "1.00×")
    // -----------------------------------------------------------------------

    inline te::xaml::UIElement TimelineEditorWindow::MakeAudioSliderRow(
        const std::wstring& caption, MotionSlider& out, double min, double max, double step,
        int decimals, const std::wstring& suffix, std::function<void(double)> onChanged)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto row = c::Grid{};
        row.ColumnDefinitions().Append(te::TeColumn(68.0));
        row.ColumnDefinitions().Append(te::TeColumnStar());
        row.ColumnDefinitions().Append(te::TeColumn(static_cast<double>(te_audio_ui::kValueColumnPx)));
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
        out.min = min;
        out.max = max;
        out.suffix = suffix;
        auto weak = weak_from_this();
        auto alive = m_alive;
        auto valBlock = out.value;
        out.slider.ValueChanged([weak, alive, valBlock, decimals, suffix, cb = std::move(onChanged)](
            te::wf::IInspectable const&, te::prim::RangeBaseValueChangedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closed || self->m_closingStarted) return;
            const double v = e.NewValue();
            if (valBlock)
            {
                wchar_t buf[48]{};
                swprintf_s(buf, decimals == 0 ? L"%.0f%ls" : (decimals == 1 ? L"%.1f%ls" : L"%.2f%ls"),
                    v, suffix.c_str());
                valBlock.Text(winrt::hstring(buf));
            }
            if (!self->m_updatingUi && cb) cb(v);
        });
        return row;
    }

    // -----------------------------------------------------------------------
    // Live edits (one undo entry per gesture, committed by CommitSceneLive)
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::ApplyAudioLive(EditTimeline next, const std::string& status)
    {
        auto shared = std::make_shared<EditTimeline>(std::move(next));
        if (!m_sceneLive)
        {
            m_sceneLive = true;
            m_sceneLiveBase = m_timeline;
        }
        m_audioLive = true;
        if (!status.empty()) m_sceneLiveStatus = status;
        m_timeline = shared;
        m_dirty = true;
        // Clip gain / fades / mute are drawn on the lanes.
        m_timelineCtl.SetTimeline(m_timeline);
        // The preview session binds the committed snapshot (CommitSceneLive
        // reopens it while idle; the next play reopens it while running).
        if (m_sceneCommitTimer)
        {
            m_sceneCommitTimer.Stop();
            m_sceneCommitTimer.Start();
        }
    }

    // -----------------------------------------------------------------------
    // Settings setters (recorded edits)
    // -----------------------------------------------------------------------

    inline bool TimelineEditorWindow::SetAudioBusSettings(AudioBusRole role, const AudioBusSettings& settings)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = SetTimelineAudioBus(*m_timeline, role, settings);
        if (!r.Ok())
        {
            SetStatus(std::string(TrS("音频总线设置无效：")) + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, TrS("已更新音频总线"));
        return true;
    }

    inline bool TimelineEditorWindow::SetAudioDuckingSettings(const AudioDuckingSettings& settings)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = SetTimelineAudioDucking(*m_timeline, settings);
        if (!r.Ok())
        {
            SetStatus(std::string(TrS("闪避设置无效：")) + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, TrS("已更新人声闪避"));
        return true;
    }

    inline bool TimelineEditorWindow::SetAudioLoudnessSettings(const AudioLoudnessSettings& settings)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = SetTimelineAudioLoudness(*m_timeline, settings);
        if (!r.Ok())
        {
            SetStatus(std::string(TrS("响度设置无效：")) + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, TrS("已更新响度标准化"));
        return true;
    }

    inline bool TimelineEditorWindow::SetAudioLimiterSettings(const AudioLimiterSettings& settings)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = SetTimelineAudioLimiter(*m_timeline, settings);
        if (!r.Ok())
        {
            SetStatus(std::string(TrS("限幅设置无效：")) + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, TrS("已更新峰值限幅"));
        return true;
    }

    inline bool TimelineEditorWindow::SetSoundSynthSettings(const SoundSynthSettings& settings)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = SetTimelineSoundSynth(*m_timeline, settings);
        if (!r.Ok())
        {
            SetStatus(std::string(TrS("合成音效设置无效：")) + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, TrS("已更新合成音效"));
        return true;
    }

    inline bool TimelineEditorWindow::ToggleSoundSynth(bool enabled)
    {
        if (!m_timeline) return false;
        SoundSynthSettings settings = m_timeline->audio.synth;
        if (settings.enabled == enabled) return true;
        settings.enabled = enabled;
        Result<EditTimeline> r = SetTimelineSoundSynth(*m_timeline, settings);
        if (!r.Ok())
        {
            SetStatus(std::string(TrS("合成音效设置无效：")) + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true,
            enabled ? TrS("已开启程序化操作音效") : TrS("已关闭程序化操作音效"));
        return true;
    }

    // -----------------------------------------------------------------------
    // Selection / clip edits
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::ClearAudioSelection()
    {
        m_audioSelId.clear();
        m_pendingAudioSelId.clear();
        m_timelineCtl.SetAudioSelection(std::string());
    }

    inline void TimelineEditorWindow::OnAudioClipClicked(const std::string& id, bool ctrl)
    {
        if (!m_timeline) return;
        if (id.empty())
        {
            if (!m_audioSelId.empty())
            {
                ClearAudioSelection();
                UpdateSelectionUi();
            }
            return;
        }
        if (ctrl && m_audioSelId == id)
        {
            ClearAudioSelection();
            UpdateSelectionUi();
            return;
        }
        if (!m_timeline->audio.FindClip(id)) return;
        m_audioSelId = id;
        m_pendingAudioSelId.clear();
        // Exclusive with the main-track / motion / camera-motion selections.
        m_selection.clear();
        m_pendingSelection.clear();
        m_timelineCtl.SetSelection({});
        m_motionSel.Clear();
        m_timelineCtl.SetMotionSelection(MotionClipKind::Zoom, std::string());
        m_camMotionSelId.clear();
        m_pendingCamMotionSelId.clear();
        m_timelineCtl.SetCameraMotionSelection(std::string());
        // v0.12: exclusive with the visual clip selection as well.
        m_pendingVisualSelId.clear();
        if (!m_visualSelId.empty()) ClearVisualSelection();
        // v0.13: exclusive with the subtitle cue selection as well.
        if (!m_subSelId.empty()) ClearSubtitleSelection();
        // v0.14: exclusive with the HTML motion clip selection as well.
        m_pendingHtmlSelId.clear();
        if (!m_htmlSelId.empty()) ClearHtmlSelection();
        m_timelineCtl.SetAudioSelection(id);
        if (const AudioClip* clip = m_timeline->audio.FindClip(id))
        {
            if (m_playhead100ns < clip->start100ns || m_playhead100ns >= clip->End100ns())
            {
                m_playhead100ns = clip->start100ns;
                m_timelineCtl.SetPlayhead(m_playhead100ns);
                UpdateTimeDisplay();
                RequestPreviewFrame(m_playhead100ns, false);
            }
        }
        UpdateSelectionUi();
        FocusRoot();
    }

    inline bool TimelineEditorWindow::SelectAudioClip(const std::string& clipId)
    {
        if (!m_timeline || !m_timeline->audio.FindClip(clipId)) return false;
        OnAudioClipClicked(clipId, false);
        return true;
    }

    inline void TimelineEditorWindow::OnAudioSplitAt(int64_t time100ns, const std::string& clipId)
    {
        SplitAudioClipAt(clipId, time100ns);
    }

    inline bool TimelineEditorWindow::SplitAudioClipAt(const std::string& clipId, int64_t t100ns)
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = SplitAudioClip(*m_timeline, clipId, t100ns);
        if (!r.Ok())
        {
            SetStatus(TrS("无法分割音频片段：") + r.error.message);
            return false;
        }
        m_pendingAudioSelId = clipId;   // the head keeps the id
        ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, TrS("已分割音频片段"));
        return true;
    }

    inline bool TimelineEditorWindow::RemoveAudioClipSelected()
    {
        if (!m_timeline || m_audioSelId.empty()) return false;
        Result<EditTimeline> r = RemoveAudioClip(*m_timeline, m_audioSelId);
        if (!r.Ok())
        {
            SetStatus(TrS("无法删除音频片段：") + r.error.message);
            return false;
        }
        ClearAudioSelection();
        ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, TrS("已删除音频片段"));
        return true;
    }

    inline bool TimelineEditorWindow::CompactAudioLanes()
    {
        if (!m_timeline) return false;
        Result<EditTimeline> r = CompactTimelineAudioLanes(*m_timeline);
        if (!r.Ok())
        {
            SetStatus(TrS("无法整理音频轨道：") + r.error.message);
            return false;
        }
        ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, TrS("已整理音频轨道（压缩空轨）"));
        return true;
    }

    // -----------------------------------------------------------------------
    // Import / voice-over placement (background edits)
    // -----------------------------------------------------------------------

    inline bool TimelineEditorWindow::ImportAudioFile(const std::string& pathUtf8, AudioClipKind kind, int64_t at100ns)
    {
        if (pathUtf8.empty() || !m_timeline) return false;
        if (m_timeline->clips.empty())
        {
            SetStatus(TrS("时间线为空，无法导入音频"));
            return false;
        }
        if (m_bgRunning.load())
        {
            SetStatus(TrS("上一个后台任务尚未完成，请稍候"));
            return false;
        }
        if (m_voJob)
        {
            SetStatus(TrS("旁白录制中，无法导入音频"));
            return false;
        }
        auto job = std::make_shared<BgEditJob>();
        job->title = TrS("正在导入音频");
        job->successMessage = TrS("已导入音频并放置到时间线");
        job->failurePrefix = TrS("导入音频失败：");
        std::shared_ptr<const EditTimeline> base = m_timeline;
        const std::string packageDir = m_packageDirUtf8;
        const std::string mediaPath = pathUtf8;
        const int64_t at = at100ns < 0 ? m_playhead100ns : at100ns;
        job->work = [base, packageDir, mediaPath, kind, at](BgEditJob& j) -> bool
        {
            AudioImportRequest request;
            request.packageDirUtf8 = packageDir;
            request.mediaPathUtf8 = mediaPath;
            request.mode = ImportMediaMode::Copy;
            request.atTimeline100ns = at;
            request.kind = kind;
            request.lane = -1;
            request.displayName = te_detail::FileNameOf(mediaPath);
            Result<AudioImportOutcome> r = mortalsc::ImportAudioFile(*base, request, &j.cancel);
            if (!r.Ok())
            {
                j.error = r.error.message;
                return false;
            }
            j.audioClipIdToSelect = r.value.clipId;
            j.copied = r.value.copied;
            j.storedPathUtf8 = r.value.storedPathUtf8;
            j.timeline = std::make_shared<EditTimeline>(std::move(r.value.timeline));
            return true;
        };
        RunBackgroundEdit(job);
        return m_bgRunning.load();
    }

    inline void TimelineEditorWindow::StartAudioImportDialog(AudioClipKind kind)
    {
        if (m_host.automation) return;
        const std::string path = te_audio_ui::PickAudioFileUtf8(m_hwnd);
        if (path.empty()) return;
        ImportAudioFile(path, kind);
    }

    inline bool TimelineEditorWindow::PlaceVoiceover(const std::string& wavPathUtf8, int64_t at100ns)
    {
        if (wavPathUtf8.empty() || !m_timeline || m_timeline->clips.empty()) return false;
        if (m_bgRunning.load())
        {
            SetStatus(TrS("上一个后台任务尚未完成，请稍候"));
            return false;
        }
        auto job = std::make_shared<BgEditJob>();
        job->title = TrS("正在放置旁白");
        job->successMessage = TrS("旁白已落到时间线");
        job->failurePrefix = TrS("旁白放置失败：");
        std::shared_ptr<const EditTimeline> base = m_timeline;
        const std::string packageDir = m_packageDirUtf8;
        const std::string wav = wavPathUtf8;
        const int64_t at = at100ns;
        job->work = [base, packageDir, wav, at](BgEditJob& j) -> bool
        {
            Result<AudioImportOutcome> r = PlaceVoiceoverClip(*base, packageDir, wav, at, TrS("旁白"), &j.cancel);
            if (!r.Ok())
            {
                j.error = r.error.message;
                return false;
            }
            j.audioClipIdToSelect = r.value.clipId;
            j.copied = r.value.copied;
            j.timeline = std::make_shared<EditTimeline>(std::move(r.value.timeline));
            return true;
        };
        RunBackgroundEdit(job);
        return m_bgRunning.load();
    }

    // -----------------------------------------------------------------------
    // Right Inspector: v0.11 Audio Mix section
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::BuildAudioInspector(te::ctl::StackPanel& body)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto& ui = m_audioUi;

        ui.section = te::TeStack(c::Orientation::Vertical, 6);
        ui.section.Children().Append(MakeSectionTitle(TrSource(L"音频混音 (v0.11)")));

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
        auto compactButton = [&](const std::wstring& text, x::Style style, c::Button& out, const std::wstring& tooltip)
        {
            out = te::TeButton(m_theme, text, style, 11.0);
            out.Padding(x::Thickness{ 8, 3, 8, 3 });
            out.VerticalAlignment(x::VerticalAlignment::Center);
            c::ToolTipService::SetToolTip(out, winrt::box_value(winrt::hstring(tooltip)));
        };
        auto checkRow = [&](const std::wstring& caption, c::CheckBox& out, const std::wstring& tooltip) -> c::CheckBox
        {
            out = c::CheckBox{};
            out.Content(winrt::box_value(winrt::hstring(caption)));
            out.FontSize(11.5);
            out.FontFamily(m_theme.appFont);
            out.VerticalAlignment(x::VerticalAlignment::Center);
            c::ToolTipService::SetToolTip(out, winrt::box_value(winrt::hstring(tooltip)));
            return out;
        };

        // ---- 1. Track summary + actions ----
        auto trackCard = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
        auto trackBody = te::TeStack(c::Orientation::Vertical, 6);
        ui.trackInfoText = te::TeText(m_theme, L"音频轨道：暂无片段", 11.0, true);
        ui.trackInfoText.TextWrapping(x::TextWrapping::Wrap);
        trackBody.Children().Append(ui.trackInfoText);
        {
            auto row = te::TeStack(c::Orientation::Horizontal, 6);
            compactButton(TrSource(L"导入音频…"), m_theme.secondaryStyle, ui.importBtn, TrSource(L"导入本地音乐 / 音效文件（复制进项目），放置到播放头；导入后可在下方修改类型"));
            compactButton(TrSource(L"整理轨道"), m_theme.ghostStyle, ui.compactBtn, TrSource(L"一键整理：把所有音频片段重新排到最低可用轨道，压缩空轨"));
            compactButton(TrSource(L"录制旁白"), m_theme.secondaryStyle, ui.voiceoverBtn, TrSource(L"在播放头处用麦克风录制旁白（录制期间原片静音播放；空格落轨，Esc 放弃）"));
            compactButton(TrSource(L"导出纯音频 .m4a"), m_theme.primaryStyle, ui.exportM4aBtn, TrSource(L"按与预览 / MP4 导出相同的混音管线导出 AAC 48 kHz 立体声 .m4a"));
            row.Children().Append(ui.importBtn);
            row.Children().Append(ui.compactBtn);
            row.Children().Append(ui.voiceoverBtn);
            row.Children().Append(ui.exportM4aBtn);
            trackBody.Children().Append(row);
        }
        trackCard.Child(trackBody);
        ui.section.Children().Append(trackCard);

        // ---- 2. Buses: system / microphone ----
        ui.busCard = te::TeStack(c::Orientation::Vertical, 6);
        ui.busCard.Children().Append(te::TeText(m_theme, L"系统声 / 麦克风", 11.5, false));
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumnStar());
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            auto sliderRow = MakeAudioSliderRow(TrSource(L"系统声"), ui.systemGainSlider, kAudioBusGainMinDb, kAudioBusGainMaxDb, 0.5, 1, L" dB",
                [this](double v)
                {
                    if (m_updatingUi || !m_timeline) return;
                    AudioBusSettings s = m_timeline->audio.system;
                    s.gainDb = v;
                    Result<EditTimeline> r = SetTimelineAudioBus(*m_timeline, AudioBusRole::System, s);
                    if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整系统声音量"));
                });
            ui.systemMuteCheck = c::CheckBox{};
            ui.systemMuteCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"静音"))));
            ui.systemMuteCheck.FontSize(11.5);
            ui.systemMuteCheck.FontFamily(m_theme.appFont);
            ui.systemMuteCheck.VerticalAlignment(x::VerticalAlignment::Center);
            ui.systemMuteCheck.Margin(x::Thickness{ 8, 0, 0, 0 });
            c::Grid::SetColumn(ui.systemMuteCheck, 1);
            row.Children().Append(sliderRow);
            row.Children().Append(ui.systemMuteCheck);
            ui.busCard.Children().Append(row);
        }
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumnStar());
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            auto sliderRow = MakeAudioSliderRow(TrSource(L"麦克风"), ui.micGainSlider, kAudioBusGainMinDb, kAudioBusGainMaxDb, 0.5, 1, L" dB",
                [this](double v)
                {
                    if (m_updatingUi || !m_timeline) return;
                    AudioBusSettings s = m_timeline->audio.microphone;
                    s.gainDb = v;
                    Result<EditTimeline> r = SetTimelineAudioBus(*m_timeline, AudioBusRole::Microphone, s);
                    if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整麦克风音量"));
                });
            ui.micMuteCheck = c::CheckBox{};
            ui.micMuteCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"静音"))));
            ui.micMuteCheck.FontSize(11.5);
            ui.micMuteCheck.FontFamily(m_theme.appFont);
            ui.micMuteCheck.VerticalAlignment(x::VerticalAlignment::Center);
            ui.micMuteCheck.Margin(x::Thickness{ 8, 0, 0, 0 });
            c::Grid::SetColumn(ui.micMuteCheck, 1);
            row.Children().Append(sliderRow);
            row.Children().Append(ui.micMuteCheck);
            ui.busCard.Children().Append(row);
        }
        ui.busCard.Children().Append(makeCombo(TrSource(L"麦克风降噪"), te_audio_ui::DenoiseLabels(), ui.denoiseCombo));
        {
            auto card = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
            card.Child(ui.busCard);
            ui.section.Children().Append(card);
        }

        // ---- 3. Ducking ----
        c::StackPanel duckCard = te::TeStack(c::Orientation::Vertical, 6);
        (void)checkRow(TrSource(L"人声闪避（旁白出现时自动压低音乐 / 音效）"), ui.duckEnableCheck, TrSource(L"Audio Ducking：以麦克风 / 旁白轨为侧链，按攻击 / 释放曲线压低音乐、音效与合成音效"));
        duckCard.Children().Append(ui.duckEnableCheck);
        ui.duckBody = te::TeStack(c::Orientation::Vertical, 6);
        ui.duckBody.Children().Append(MakeAudioSliderRow(TrSource(L"攻击"), ui.duckAttackSlider, kAudioDuckingAttackMinMs, kAudioDuckingAttackMaxMs, 1.0, 0, L" ms",
            [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                AudioDuckingSettings s = m_timeline->audio.ducking;
                s.attackMs = v;
                Result<EditTimeline> r = SetTimelineAudioDucking(*m_timeline, s);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整闪避攻击时间"));
            }));
        ui.duckBody.Children().Append(MakeAudioSliderRow(TrSource(L"释放"), ui.duckReleaseSlider, kAudioDuckingReleaseMinMs, kAudioDuckingReleaseMaxMs, 10.0, 0, L" ms",
            [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                AudioDuckingSettings s = m_timeline->audio.ducking;
                s.releaseMs = v;
                Result<EditTimeline> r = SetTimelineAudioDucking(*m_timeline, s);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整闪避释放时间"));
            }));
        ui.duckBody.Children().Append(MakeAudioSliderRow(TrSource(L"压低量"), ui.duckDepthSlider, kAudioDuckingDepthMinDb, kAudioDuckingDepthMaxDb, 0.5, 1, L" dB",
            [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                AudioDuckingSettings s = m_timeline->audio.ducking;
                s.depthDb = v;
                Result<EditTimeline> r = SetTimelineAudioDucking(*m_timeline, s);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整闪避压低量"));
            }));
        ui.duckBody.Children().Append(MakeAudioSliderRow(TrSource(L"阈值"), ui.duckThresholdSlider, kAudioDuckingThresholdMinDb, kAudioDuckingThresholdMaxDb, 1.0, 0, L" dB",
            [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                AudioDuckingSettings s = m_timeline->audio.ducking;
                s.thresholdDb = v;
                Result<EditTimeline> r = SetTimelineAudioDucking(*m_timeline, s);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整闪避阈值"));
            }));
        duckCard.Children().Append(ui.duckBody);
        {
            auto card = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
            card.Child(duckCard);
            ui.section.Children().Append(card);
        }

        // ---- 4. Loudness + limiter ----
        c::StackPanel loudCard = te::TeStack(c::Orientation::Vertical, 6);
        (void)checkRow(TrSource(L"全片响度标准化（LUFS）"), ui.loudEnableCheck, TrSource(L"整片 EBU R128 综合响度归一到目标值；分析在后台进行并缓存，不阻塞编辑"));
        loudCard.Children().Append(ui.loudEnableCheck);
        loudCard.Children().Append(MakeAudioSliderRow(TrSource(L"目标响度"), ui.loudTargetSlider, kAudioLoudnessTargetMinLufs, kAudioLoudnessTargetMaxLufs, 0.5, 1, L" LUFS",
            [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                AudioLoudnessSettings s = m_timeline->audio.loudness;
                s.targetLufs = v;
                Result<EditTimeline> r = SetTimelineAudioLoudness(*m_timeline, s);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整目标响度"));
            }));
        ui.loudInfoText = te::TeText(m_theme, L"", 10.5, true);
        ui.loudInfoText.TextWrapping(x::TextWrapping::Wrap);
        loudCard.Children().Append(ui.loudInfoText);
        (void)checkRow(TrSource(L"峰值软限幅（master 输出）"), ui.limiterEnableCheck, TrSource(L"软限幅器把样本峰值平滑压到上限以下，不产生硬削波"));
        loudCard.Children().Append(ui.limiterEnableCheck);
        loudCard.Children().Append(MakeAudioSliderRow(TrSource(L"上限"), ui.limiterCeilingSlider, kAudioLimiterCeilingMinDb, kAudioLimiterCeilingMaxDb, 0.5, 1, L" dB",
            [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                AudioLimiterSettings s = m_timeline->audio.limiter;
                s.ceilingDb = v;
                Result<EditTimeline> r = SetTimelineAudioLimiter(*m_timeline, s);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整限幅上限"));
            }));
        {
            auto card = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
            card.Child(loudCard);
            ui.section.Children().Append(card);
        }

        // ---- 5. Sound synth ----
        c::StackPanel synthCard = te::TeStack(c::Orientation::Vertical, 6);
        (void)checkRow(TrSource(L"程序化操作音效（打字 / 鼠标点击 / 缩放呼啸）"), ui.synthEnableCheck, TrSource(L"纯数学合成的操作音效，自动对齐真实按键、点击与缩放时间点；停顿处保持安静；设置随场景预设保存"));
        synthCard.Children().Append(ui.synthEnableCheck);
        ui.synthBody = te::TeStack(c::Orientation::Vertical, 6);
        {
            auto row = te::TeStack(c::Orientation::Horizontal, 12);
            (void)checkRow(TrSource(L"打字"), ui.synthTypingCheck, TrSource(L"按键事件 → 打字音（按最小间隔节流）"));
            (void)checkRow(TrSource(L"鼠标点击"), ui.synthClickCheck, TrSource(L"鼠标按下事件 → 点击音"));
            (void)checkRow(TrSource(L"缩放呼啸"), ui.synthWhooshCheck, TrSource(L"缩放段 → 呼啸音"));
            row.Children().Append(ui.synthTypingCheck);
            row.Children().Append(ui.synthClickCheck);
            row.Children().Append(ui.synthWhooshCheck);
            ui.synthBody.Children().Append(row);
        }
        ui.synthBody.Children().Append(makeCombo(TrSource(L"打字音色"), te_audio_ui::TypingSoundLabels(), ui.synthTypingCombo));
        ui.synthBody.Children().Append(MakeAudioSliderRow(TrSource(L"打字音量"), ui.synthTypingGainSlider, kSynthGainMinDb, kSynthGainMaxDb, 0.5, 1, L" dB",
            [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                SoundSynthSettings s = m_timeline->audio.synth;
                s.typingGainDb = v;
                Result<EditTimeline> r = SetTimelineSoundSynth(*m_timeline, s);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整打字音量"));
            }));
        ui.synthBody.Children().Append(makeCombo(TrSource(L"点击音色"), te_audio_ui::ClickSoundLabels(), ui.synthClickCombo));
        ui.synthBody.Children().Append(MakeAudioSliderRow(TrSource(L"点击音量"), ui.synthClickGainSlider, kSynthGainMinDb, kSynthGainMaxDb, 0.5, 1, L" dB",
            [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                SoundSynthSettings s = m_timeline->audio.synth;
                s.clickGainDb = v;
                Result<EditTimeline> r = SetTimelineSoundSynth(*m_timeline, s);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整点击音量"));
            }));
        ui.synthBody.Children().Append(makeCombo(TrSource(L"呼啸音色"), te_audio_ui::WhooshSoundLabels(), ui.synthWhooshCombo));
        ui.synthBody.Children().Append(MakeAudioSliderRow(TrSource(L"呼啸音量"), ui.synthWhooshGainSlider, kSynthGainMinDb, kSynthGainMaxDb, 0.5, 1, L" dB",
            [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                SoundSynthSettings s = m_timeline->audio.synth;
                s.whooshGainDb = v;
                Result<EditTimeline> r = SetTimelineSoundSynth(*m_timeline, s);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整呼啸音量"));
            }));
        ui.synthBody.Children().Append(MakeAudioSliderRow(TrSource(L"音高"), ui.synthPitchSlider, kSynthPitchMin, kSynthPitchMax, 0.05, 2, L"\u00D7",
            [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                SoundSynthSettings s = m_timeline->audio.synth;
                s.pitch = v;
                Result<EditTimeline> r = SetTimelineSoundSynth(*m_timeline, s);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整合成音效音高"));
            }));
        ui.synthBody.Children().Append(MakeAudioSliderRow(TrSource(L"打字间隔"), ui.synthGapSlider, kSynthTypingGapMinMs, kSynthTypingGapMaxMs, 10.0, 0, L" ms",
            [this](double v)
            {
                if (m_updatingUi || !m_timeline) return;
                SoundSynthSettings s = m_timeline->audio.synth;
                s.typingMinGapMs = v;
                Result<EditTimeline> r = SetTimelineSoundSynth(*m_timeline, s);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整打字音最小间隔"));
            }));
        {
            auto row = te::TeStack(c::Orientation::Horizontal, 6);
            compactButton(TrSource(L"试听打字"), m_theme.ghostStyle, ui.synthAuditionTypingBtn, TrSource(L"通过预览设备试听当前打字音色"));
            compactButton(TrSource(L"试听点击"), m_theme.ghostStyle, ui.synthAuditionClickBtn, TrSource(L"通过预览设备试听当前点击音色"));
            compactButton(TrSource(L"试听呼啸"), m_theme.ghostStyle, ui.synthAuditionWhooshBtn, TrSource(L"通过预览设备试听当前呼啸音色"));
            row.Children().Append(ui.synthAuditionTypingBtn);
            row.Children().Append(ui.synthAuditionClickBtn);
            row.Children().Append(ui.synthAuditionWhooshBtn);
            ui.synthBody.Children().Append(row);
        }
        ui.synthInfoText = te::TeText(m_theme,
            TrSource(L"对齐规则：打字音对齐按键、点击音对齐鼠标按下、呼啸对齐缩放段；预览与导出使用同一合成结果。"), 10.5, true);
        ui.synthInfoText.TextWrapping(x::TextWrapping::Wrap);
        ui.synthBody.Children().Append(ui.synthInfoText);
        synthCard.Children().Append(ui.synthBody);
        {
            auto card = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
            card.Child(synthCard);
            ui.section.Children().Append(card);
        }

        // ---- 6. Selected clip ----
        ui.clipCard = te::TeStack(c::Orientation::Vertical, 6);
        ui.clipInfoText = te::TeText(m_theme, L"", 11.0, false);
        ui.clipInfoText.TextWrapping(x::TextWrapping::Wrap);
        ui.clipCard.Children().Append(ui.clipInfoText);
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumn(68.0));
            row.ColumnDefinitions().Append(te::TeColumnStar());
            auto cap = te::TeText(m_theme, L"标签", 11.0, true);
            cap.VerticalAlignment(x::VerticalAlignment::Center);
            row.Children().Append(cap);
            ui.clipLabelBox = c::TextBox{};
            ui.clipLabelBox.FontSize(11.5);
            ui.clipLabelBox.PlaceholderText(TrSource(L"片段标签（回车应用）"));
            c::Grid::SetColumn(ui.clipLabelBox, 1);
            row.Children().Append(ui.clipLabelBox);
            ui.clipCard.Children().Append(row);
        }
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumnStar());
            row.ColumnDefinitions().Append(te::TeColumn(8.0));
            row.ColumnDefinitions().Append(te::TeColumnStar());
            auto kindGrid = makeCombo(TrSource(L"类型"), { TrSource(L"音乐"), TrSource(L"音效"), TrSource(L"旁白") }, ui.clipKindCombo);
            c::Grid::SetColumn(kindGrid, 0);
            row.Children().Append(kindGrid);
            std::vector<std::wstring> lanes;
            for (int i = 0; i < kAudioMaxLanes; ++i) lanes.push_back(TrSource(L"轨 ") + std::to_wstring(i + 1));
            auto laneGrid = makeCombo(TrSource(L"轨道"), lanes, ui.clipLaneCombo);
            c::Grid::SetColumn(laneGrid, 2);
            row.Children().Append(laneGrid);
            ui.clipCard.Children().Append(row);
        }
        ui.clipCard.Children().Append(MakeAudioSliderRow(TrSource(L"增益"), ui.clipGainSlider, kAudioClipGainMinDb, kAudioClipGainMaxDb, 0.5, 1, L" dB",
            [this](double v)
            {
                if (m_updatingUi || m_timeline == nullptr || m_audioSelId.empty()) return;
                Result<EditTimeline> r = SetAudioClipGain(*m_timeline, m_audioSelId, v);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整音频片段增益"));
            }));
        ui.clipCard.Children().Append(MakeAudioSliderRow(TrSource(L"淡入"), ui.clipFadeInSlider, 0.0, 5000.0, 50.0, 0, L" ms",
            [this](double v)
            {
                if (m_updatingUi || m_timeline == nullptr || m_audioSelId.empty()) return;
                const AudioClip* clip = m_timeline->audio.FindClip(m_audioSelId);
                if (!clip) return;
                Result<EditTimeline> r = SetAudioClipFades(*m_timeline, m_audioSelId, te::TeSecTo100(v / 1000.0), clip->fadeOut100ns);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整音频片段淡入"));
            }));
        ui.clipCard.Children().Append(MakeAudioSliderRow(TrSource(L"淡出"), ui.clipFadeOutSlider, 0.0, 5000.0, 50.0, 0, L" ms",
            [this](double v)
            {
                if (m_updatingUi || m_timeline == nullptr || m_audioSelId.empty()) return;
                const AudioClip* clip = m_timeline->audio.FindClip(m_audioSelId);
                if (!clip) return;
                Result<EditTimeline> r = SetAudioClipFades(*m_timeline, m_audioSelId, clip->fadeIn100ns, te::TeSecTo100(v / 1000.0));
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整音频片段淡出"));
            }));
        ui.clipCard.Children().Append(MakeAudioSliderRow(TrSource(L"倍速"), ui.clipSpeedSlider, kAudioClipSpeedMin, kAudioClipSpeedMax, 0.05, 2, L"\u00D7",
            [this](double v)
            {
                if (m_updatingUi || m_timeline == nullptr || m_audioSelId.empty()) return;
                Result<EditTimeline> r = SetAudioClipSpeed(*m_timeline, m_audioSelId, v);
                if (r.Ok()) ApplyAudioLive(std::move(r.value), TrS("已调整音频片段倍速"));
            }));
        {
            auto row = te::TeStack(c::Orientation::Horizontal, 8);
            (void)checkRow(TrSource(L"静音"), ui.clipMuteCheck, TrSource(L"静音该片段"));
            (void)checkRow(TrSource(L"锁定"), ui.clipLockCheck, TrSource(L"锁定的片段不参与涟漪重映射，也不能被分割 / 删除 / 修剪"));
            compactButton(TrSource(L"在播放头分割"), m_theme.ghostStyle, ui.clipSplitBtn, TrSource(L"Alt+点击片段也可在点击处分割"));
            compactButton(TrSource(L"删除"), m_theme.dangerStyle, ui.clipDeleteBtn, TrSource(L"删除所选音频片段（D / Delete）"));
            row.Children().Append(ui.clipMuteCheck);
            row.Children().Append(ui.clipLockCheck);
            row.Children().Append(ui.clipSplitBtn);
            row.Children().Append(ui.clipDeleteBtn);
            ui.clipCard.Children().Append(row);
        }
        {
            auto card = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
            card.Child(ui.clipCard);
            ui.clipCardBorder = card;
            ui.section.Children().Append(card);
        }

        // ---- 7. Voice-over live card ----
        ui.voCard = te::TeStack(c::Orientation::Vertical, 6);
        ui.voStatusText = te::TeText(m_theme, L"", 11.0, false);
        ui.voStatusText.Foreground(m_theme.emerald);
        ui.voCard.Children().Append(ui.voStatusText);
        ui.voCanvas = c::Canvas{};
        ui.voCanvas.Width(260.0);
        ui.voCanvas.Height(48.0);
        ui.voCanvas.Background(m_theme.cardAlt);
        ui.voWave = te::shp::Polyline{};
        ui.voWave.Stroke(m_theme.emerald);
        ui.voWave.StrokeThickness(1.5);
        ui.voCanvas.Children().Append(ui.voWave);
        ui.voCard.Children().Append(ui.voCanvas);
        {
            auto card = te::TeCard(m_theme, 8.0, x::Thickness{ 8, 8, 8, 8 });
            card.Child(ui.voCard);
            ui.voCardBorder = card;
            ui.section.Children().Append(card);
        }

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
        auto applyBus = [guard](AudioBusRole role, bool muted)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            AudioBusSettings s = role == AudioBusRole::System ? self->m_timeline->audio.system : self->m_timeline->audio.microphone;
            s.muted = muted;
            self->SetAudioBusSettings(role, s);
        };

        ui.importBtn.Click([guard](auto&&, auto&&) { if (auto s = guard()) { s->StartAudioImportDialog(AudioClipKind::Music); s->FocusRoot(); } });
        ui.compactBtn.Click([guard](auto&&, auto&&) { if (auto s = guard()) { s->CompactAudioLanes(); s->FocusRoot(); } });
        ui.voiceoverBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self) return;
            if (self->IsVoiceoverRecording()) self->FinishVoiceover(true);
            else self->StartVoiceoverRecording();
            self->FocusRoot();
        });
        ui.exportM4aBtn.Click([guard](auto&&, auto&&) { if (auto s = guard()) { s->StartAudioExport(); s->FocusRoot(); } });

        ui.systemMuteCheck.Checked([guard, applyBus](auto&&, auto&&) { applyBus(AudioBusRole::System, true); });
        ui.systemMuteCheck.Unchecked([guard, applyBus](auto&&, auto&&) { applyBus(AudioBusRole::System, false); });
        ui.micMuteCheck.Checked([guard, applyBus](auto&&, auto&&) { applyBus(AudioBusRole::Microphone, true); });
        ui.micMuteCheck.Unchecked([guard, applyBus](auto&&, auto&&) { applyBus(AudioBusRole::Microphone, false); });
        ui.denoiseCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            AudioBusSettings s = self->m_timeline->audio.microphone;
            s.denoise = te_audio_ui::DenoiseFromIndex(self->m_audioUi.denoiseCombo.SelectedIndex());
            self->SetAudioBusSettings(AudioBusRole::Microphone, s);
        });
        ui.duckEnableCheck.Checked([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            AudioDuckingSettings s = self->m_timeline->audio.ducking;
            s.enabled = true;
            self->SetAudioDuckingSettings(s);
        });
        ui.duckEnableCheck.Unchecked([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            AudioDuckingSettings s = self->m_timeline->audio.ducking;
            s.enabled = false;
            self->SetAudioDuckingSettings(s);
        });
        ui.loudEnableCheck.Checked([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            AudioLoudnessSettings s = self->m_timeline->audio.loudness;
            s.enabled = true;
            self->SetAudioLoudnessSettings(s);
        });
        ui.loudEnableCheck.Unchecked([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            AudioLoudnessSettings s = self->m_timeline->audio.loudness;
            s.enabled = false;
            self->SetAudioLoudnessSettings(s);
        });
        ui.limiterEnableCheck.Checked([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            AudioLimiterSettings s = self->m_timeline->audio.limiter;
            s.enabled = true;
            self->SetAudioLimiterSettings(s);
        });
        ui.limiterEnableCheck.Unchecked([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            AudioLimiterSettings s = self->m_timeline->audio.limiter;
            s.enabled = false;
            self->SetAudioLimiterSettings(s);
        });

        ui.synthEnableCheck.Checked([guard](auto&&, auto&&) { if (auto s = guard(); s && !s->m_updatingUi) s->ToggleSoundSynth(true); });
        ui.synthEnableCheck.Unchecked([guard](auto&&, auto&&) { if (auto s = guard(); s && !s->m_updatingUi) s->ToggleSoundSynth(false); });
        auto setSynthFlag = [guard](bool SoundSynthSettings::* member, bool value)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            SoundSynthSettings s = self->m_timeline->audio.synth;
            s.*member = value;
            self->SetSoundSynthSettings(s);
        };
        ui.synthTypingCheck.Checked([guard, setSynthFlag](auto&&, auto&&) { setSynthFlag(&SoundSynthSettings::typingEnabled, true); });
        ui.synthTypingCheck.Unchecked([guard, setSynthFlag](auto&&, auto&&) { setSynthFlag(&SoundSynthSettings::typingEnabled, false); });
        ui.synthClickCheck.Checked([guard, setSynthFlag](auto&&, auto&&) { setSynthFlag(&SoundSynthSettings::clickEnabled, true); });
        ui.synthClickCheck.Unchecked([guard, setSynthFlag](auto&&, auto&&) { setSynthFlag(&SoundSynthSettings::clickEnabled, false); });
        ui.synthWhooshCheck.Checked([guard, setSynthFlag](auto&&, auto&&) { setSynthFlag(&SoundSynthSettings::whooshEnabled, true); });
        ui.synthWhooshCheck.Unchecked([guard, setSynthFlag](auto&&, auto&&) { setSynthFlag(&SoundSynthSettings::whooshEnabled, false); });
        ui.synthTypingCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            SoundSynthSettings s = self->m_timeline->audio.synth;
            s.typingSound = static_cast<SynthTypingSound>(std::clamp(self->m_audioUi.synthTypingCombo.SelectedIndex(), 0, kSynthTypingSoundCount - 1));
            self->SetSoundSynthSettings(s);
        });
        ui.synthClickCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            SoundSynthSettings s = self->m_timeline->audio.synth;
            s.clickSound = static_cast<SynthClickSound>(std::clamp(self->m_audioUi.synthClickCombo.SelectedIndex(), 0, kSynthClickSoundCount - 1));
            self->SetSoundSynthSettings(s);
        });
        ui.synthWhooshCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline) return;
            SoundSynthSettings s = self->m_timeline->audio.synth;
            s.whooshSound = static_cast<SynthWhooshSound>(std::clamp(self->m_audioUi.synthWhooshCombo.SelectedIndex(), 0, kSynthWhooshSoundCount - 1));
            self->SetSoundSynthSettings(s);
        });
        ui.synthAuditionTypingBtn.Click([guard](auto&&, auto&&) { if (auto s = guard()) s->AuditionSynth(SynthSoundKind::Typing); });
        ui.synthAuditionClickBtn.Click([guard](auto&&, auto&&) { if (auto s = guard()) s->AuditionSynth(SynthSoundKind::Click); });
        ui.synthAuditionWhooshBtn.Click([guard](auto&&, auto&&) { if (auto s = guard()) s->AuditionSynth(SynthSoundKind::Whoosh); });

        // Selected clip handlers.
        auto applyClipLabel = [guard]()
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline || self->m_audioSelId.empty()) return;
            const std::string label = WideToUtf8(self->m_audioUi.clipLabelBox.Text().c_str());
            const AudioClip* clip = self->m_timeline->audio.FindClip(self->m_audioSelId);
            if (!clip || clip->label == label) return;
            Result<EditTimeline> r = SetAudioClipLabel(*self->m_timeline, self->m_audioSelId, label);
            if (r.Ok()) self->ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, TrS("已修改音频片段标签"));
        };
        ui.clipLabelBox.LostFocus([applyClipLabel](auto&&, auto&&) { applyClipLabel(); });
        ui.clipLabelBox.KeyDown([guard, applyClipLabel](auto&&, te::inp::KeyRoutedEventArgs const& e)
        {
            if (e.Key() == te::ws::VirtualKey::Enter)
            {
                applyClipLabel();
                if (auto s = guard()) s->FocusRoot();
                e.Handled(true);
            }
        });
        ui.clipKindCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline || self->m_audioSelId.empty()) return;
            Result<EditTimeline> r = SetAudioClipKind(*self->m_timeline, self->m_audioSelId,
                te_audio_ui::ClipKindFromIndex(self->m_audioUi.clipKindCombo.SelectedIndex()));
            if (r.Ok()) self->ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, TrS("已修改音频片段类型"));
            else self->SetStatus(TrS("无法修改片段类型：") + r.error.message);
        });
        ui.clipLaneCombo.SelectionChanged([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline || self->m_audioSelId.empty()) return;
            const int lane = std::clamp(self->m_audioUi.clipLaneCombo.SelectedIndex(), 0, kAudioMaxLanes - 1);
            if (self->m_timeline->audio.FindClip(self->m_audioSelId) && self->m_timeline->audio.FindClip(self->m_audioSelId)->lane == lane) return;
            Result<EditTimeline> r = SetAudioClipLane(*self->m_timeline, self->m_audioSelId, lane);
            if (r.Ok()) self->ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, TrS("已移动音频片段到其他轨道"));
            else self->SetStatus(TrS("无法移动片段：") + r.error.message);
        });
        auto setClipFlag = [guard](bool AudioClip::* member, bool value, const std::string& status)
        {
            auto self = guard();
            if (!self || self->m_updatingUi || !self->m_timeline || self->m_audioSelId.empty()) return;
            const AudioClip* clip = self->m_timeline->audio.FindClip(self->m_audioSelId);
            if (!clip || clip->*member == value) return;
            Result<EditTimeline> r = member == &AudioClip::muted
                ? SetAudioClipMuted(*self->m_timeline, self->m_audioSelId, value)
                : SetAudioClipLocked(*self->m_timeline, self->m_audioSelId, value);
            if (r.Ok()) self->ApplyTimeline(std::make_shared<const EditTimeline>(std::move(r.value)), true, status);
            else self->SetStatus(std::string(TrS("无法修改片段：")) + r.error.message);
        };
        ui.clipMuteCheck.Checked([guard, setClipFlag](auto&&, auto&&) { setClipFlag(&AudioClip::muted, true, TrS("已静音音频片段")); });
        ui.clipMuteCheck.Unchecked([guard, setClipFlag](auto&&, auto&&) { setClipFlag(&AudioClip::muted, false, TrS("已取消静音音频片段")); });
        ui.clipLockCheck.Checked([guard, setClipFlag](auto&&, auto&&) { setClipFlag(&AudioClip::locked, true, TrS("已锁定音频片段")); });
        ui.clipLockCheck.Unchecked([guard, setClipFlag](auto&&, auto&&) { setClipFlag(&AudioClip::locked, false, TrS("已解锁音频片段")); });
        ui.clipSplitBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self) return;
            self->SplitAudioClipAt(self->m_audioSelId, self->m_playhead100ns);
            self->FocusRoot();
        });
        ui.clipDeleteBtn.Click([guard](auto&&, auto&&)
        {
            auto self = guard();
            if (!self) return;
            self->RemoveAudioClipSelected();
            self->FocusRoot();
        });
    }

    // -----------------------------------------------------------------------
    // Inspector refresh
    // -----------------------------------------------------------------------

    inline std::wstring TimelineEditorWindow::AudioAnalysisText()
    {
        std::wstring text;
        switch (AudioAnalysisState())
        {
        case 1:
            text = TrSource(L"响度：后台分析中…（不阻塞编辑）");
            break;
        case 2:
        {
            const TimelineAudioAnalysis& an = *m_audioAnalysis;
            wchar_t buf[160]{};
            if (an.loudnessApplied)
            {
                swprintf_s(buf, TrSource(L"实测 %.1f LUFS → 增益 %+.1f dB%ls").c_str(), an.integratedLufs, an.loudnessGainDb,
                    an.loudnessFromCache ? TrSource(L"（命中缓存）") : L"");
            }
            else
            {
                swprintf_s(buf, TrSource(L"实测 %.1f LUFS · 峰值 %.1f dBFS%ls").c_str(), an.integratedLufs, an.samplePeakDbfs,
                    an.loudnessFromCache ? TrSource(L"（命中缓存）") : L"");
            }
            text = buf;
            if (m_timeline && !m_timeline->audio.loudness.enabled) text += TrSource(L" · 标准化未启用");
            if (an.duckingApplied) text += TrSource(L" · 闪避包络已就绪");
            break;
        }
        case 3:
            text = TrSource(L"响度分析失败：") + Utf8ToWide(m_audioAnalysis ? m_audioAnalysis->error.message : std::string());
            break;
        default:
            text = TrSource(L"响度：编辑停止后自动在后台分析并缓存（%USERPROFILE%\\.mortalsc\\cache\\loudness）");
            break;
        }
        // Preview device state (copied under the audio mutex).
        {
            std::lock_guard<std::mutex> lock(m_audioMutex);
            m_audioErrorForUi = m_audioLastError;
        }
        if (!m_audioErrorForUi.empty())
        {
            text += TrSource(L"\n音频预览不可用：") + Utf8ToWide(m_audioErrorForUi) + TrSource(L"（播放改用系统时钟）");
        }
        return text;
    }

    inline int TimelineEditorWindow::AudioAnalysisState() const noexcept
    {
        const int s = m_audioAnalysisState.load();
        if (s == 1) return 1;
        if (!m_timeline || !m_audioAnalysis || m_audioAnalysisTimeline != m_timeline) return 0;
        return m_audioAnalysis->success ? 2 : 3;
    }

    inline bool TimelineEditorWindow::AudioAnalysisValues(double& integratedLufs, double& gainDb, bool& fromCache) const noexcept
    {
        if (AudioAnalysisState() != 2 || !m_audioAnalysis) return false;
        integratedLufs = m_audioAnalysis->integratedLufs;
        gainDb = m_audioAnalysis->loudnessGainDb;
        fromCache = m_audioAnalysis->loudnessFromCache;
        return true;
    }

    inline void TimelineEditorWindow::UpdateAudioInspector()
    {
        if (!m_audioUi.section || !m_timeline) return;
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto& ui = m_audioUi;
        const AudioTrack& a = m_timeline->audio;
        const bool busy = (m_exportState == ExportState::Running) || (m_audioExportState == ExportState::Running);
        const bool vo = m_voJob != nullptr;

        auto setSl = [](MotionSlider& s, double v)
        {
            if (!s.slider) return;
            if (std::abs(s.slider.Value() - v) > 1e-9) s.slider.Value(v);
            if (s.value)
            {
                wchar_t buf[48]{};
                swprintf_s(buf, s.decimals == 0 ? L"%.0f%ls" : (s.decimals == 1 ? L"%.1f%ls" : L"%.2f%ls"), v, s.suffix.c_str());
                s.value.Text(winrt::hstring(buf));
            }
        };
        auto setCombo = [](c::ComboBox& cb, int index)
        {
            if (!cb || index < 0) return;
            if (cb.SelectedIndex() != index) cb.SelectedIndex(index);
        };
        auto setEnabled = [](MotionSlider& s, bool enabled) { if (s.slider) s.slider.IsEnabled(enabled); };

        // Track summary
        if (ui.trackInfoText)
        {
            std::wstring line = Utf8ToWide(FormatAudioSummary(a));
            if (!m_audioSelId.empty())
            {
                if (const AudioClip* clip = a.FindClip(m_audioSelId))
                {
                    line += TrSource(L"\n所选：") + Utf8ToWide(FormatAudioClipLine(a, *clip, 0));
                }
            }
            ui.trackInfoText.Text(winrt::hstring(line));
        }

        // Buses
        setSl(ui.systemGainSlider, a.system.gainDb);
        setSl(ui.micGainSlider, a.microphone.gainDb);
        if (ui.systemMuteCheck) te_detail::TeSetToggle(ui.systemMuteCheck, a.system.muted);
        if (ui.micMuteCheck) te_detail::TeSetToggle(ui.micMuteCheck, a.microphone.muted);
        setCombo(ui.denoiseCombo, te_audio_ui::DenoiseIndex(a.microphone.denoise));

        // Ducking
        if (ui.duckEnableCheck) te_detail::TeSetToggle(ui.duckEnableCheck, a.ducking.enabled);
        if (ui.duckBody) ui.duckBody.Visibility(a.ducking.enabled ? x::Visibility::Visible : x::Visibility::Collapsed);
        setEnabled(ui.duckAttackSlider, !vo && !busy);
        setEnabled(ui.duckReleaseSlider, !vo && !busy);
        setEnabled(ui.duckDepthSlider, !vo && !busy);
        setEnabled(ui.duckThresholdSlider, !vo && !busy);
        setSl(ui.duckAttackSlider, a.ducking.attackMs);
        setSl(ui.duckReleaseSlider, a.ducking.releaseMs);
        setSl(ui.duckDepthSlider, a.ducking.depthDb);
        setSl(ui.duckThresholdSlider, a.ducking.thresholdDb);

        // Loudness + limiter
        if (ui.loudEnableCheck)
        {
            te_detail::TeSetToggle(ui.loudEnableCheck, a.loudness.enabled);
            ui.loudEnableCheck.IsEnabled(!vo);
        }
        setEnabled(ui.loudTargetSlider, !vo && !busy);
        setSl(ui.loudTargetSlider, a.loudness.targetLufs);
        if (ui.loudInfoText) ui.loudInfoText.Text(winrt::hstring(AudioAnalysisText()));
        if (ui.limiterEnableCheck)
        {
            te_detail::TeSetToggle(ui.limiterEnableCheck, a.limiter.enabled);
            ui.limiterEnableCheck.IsEnabled(!vo);
        }
        setEnabled(ui.limiterCeilingSlider, !vo && !busy);
        setSl(ui.limiterCeilingSlider, a.limiter.ceilingDb);

        // Sound synth
        const SoundSynthSettings& sy = a.synth;
        if (ui.synthEnableCheck)
        {
            te_detail::TeSetToggle(ui.synthEnableCheck, sy.enabled);
            ui.synthEnableCheck.IsEnabled(!vo);
        }
        if (ui.synthBody) ui.synthBody.Visibility(sy.enabled ? x::Visibility::Visible : x::Visibility::Collapsed);
        if (ui.synthTypingCheck) te_detail::TeSetToggle(ui.synthTypingCheck, sy.typingEnabled);
        if (ui.synthClickCheck) te_detail::TeSetToggle(ui.synthClickCheck, sy.clickEnabled);
        if (ui.synthWhooshCheck) te_detail::TeSetToggle(ui.synthWhooshCheck, sy.whooshEnabled);
        setCombo(ui.synthTypingCombo, static_cast<int>(sy.typingSound));
        setCombo(ui.synthClickCombo, static_cast<int>(sy.clickSound));
        setCombo(ui.synthWhooshCombo, static_cast<int>(sy.whooshSound));
        setSl(ui.synthTypingGainSlider, sy.typingGainDb);
        setSl(ui.synthClickGainSlider, sy.clickGainDb);
        setSl(ui.synthWhooshGainSlider, sy.whooshGainDb);
        setSl(ui.synthPitchSlider, sy.pitch);
        setSl(ui.synthGapSlider, sy.typingMinGapMs);

        // Selected clip
        const AudioClip* clip = m_audioSelId.empty() ? nullptr : a.FindClip(m_audioSelId);
        const x::Visibility clipVis = clip ? x::Visibility::Visible : x::Visibility::Collapsed;
        if (ui.clipCardBorder) ui.clipCardBorder.Visibility(clipVis);
        if (ui.clipCard) ui.clipCard.Visibility(clipVis);
        if (clip)
        {
            const AudioFileSource* source = a.FindSource(clip->sourceId);
            std::wstring name = source ? Utf8ToWide(source->displayName.empty() ? te_detail::FileNameOf(source->path) : source->displayName) : L"?";
            wchar_t buf[256]{};
            swprintf_s(buf, TrSource(L"%ls · 轨 %d · %ls · %ls").c_str(), te_audio_ui::ClipKindLabel(clip->kind).c_str(), clip->lane + 1,
                te_detail::SpanText(clip->start100ns, clip->End100ns()).c_str(), name.c_str());
            if (ui.clipInfoText) ui.clipInfoText.Text(winrt::hstring(std::wstring(buf) + (clip->locked ? TrSource(L" · 已锁定") : L"")));
            if (ui.clipLabelBox && ui.clipLabelBox.Text() != winrt::hstring(Utf8ToWide(clip->label)))
            {
                ui.clipLabelBox.Text(winrt::hstring(Utf8ToWide(clip->label)));
            }
            setCombo(ui.clipKindCombo, te_audio_ui::ClipKindIndex(clip->kind));
            setCombo(ui.clipLaneCombo, std::clamp(clip->lane, 0, kAudioMaxLanes - 1));
            setSl(ui.clipGainSlider, clip->gainDb);
            setSl(ui.clipFadeInSlider, te::Te100ToSec(clip->fadeIn100ns) * 1000.0);
            setSl(ui.clipFadeOutSlider, te::Te100ToSec(clip->fadeOut100ns) * 1000.0);
            setSl(ui.clipSpeedSlider, clip->speed);
            if (ui.clipMuteCheck) te_detail::TeSetToggle(ui.clipMuteCheck, clip->muted);
            if (ui.clipLockCheck) te_detail::TeSetToggle(ui.clipLockCheck, clip->locked);
            const bool inside = m_playhead100ns > clip->start100ns && m_playhead100ns < clip->End100ns();
            if (ui.clipSplitBtn) ui.clipSplitBtn.IsEnabled(!clip->locked && inside && !vo && !busy);
            if (ui.clipDeleteBtn) ui.clipDeleteBtn.IsEnabled(!clip->locked && !vo && !busy);
            if (ui.clipKindCombo) ui.clipKindCombo.IsEnabled(!clip->locked && !vo && !busy);
            if (ui.clipLaneCombo) ui.clipLaneCombo.IsEnabled(!clip->locked && !vo && !busy);
            if (ui.clipLabelBox) ui.clipLabelBox.IsEnabled(!clip->locked && !vo && !busy);
            // Gain is refused for locked clips by SetAudioClipGain: keep the
            // slider consistent with the other locked-protected controls.
            setEnabled(ui.clipGainSlider, !clip->locked && !vo && !busy);
            setEnabled(ui.clipFadeInSlider, !clip->locked && !vo && !busy);
            setEnabled(ui.clipFadeOutSlider, !clip->locked && !vo && !busy);
            setEnabled(ui.clipSpeedSlider, !clip->locked && !vo && !busy);
            if (ui.clipMuteCheck) ui.clipMuteCheck.IsEnabled(!vo && !busy);
            if (ui.clipLockCheck) ui.clipLockCheck.IsEnabled(!vo && !busy);
        }

        // Voice-over live card
        const x::Visibility voVis = vo ? x::Visibility::Visible : x::Visibility::Collapsed;
        if (ui.voCardBorder) ui.voCardBorder.Visibility(voVis);
        if (ui.voCard) ui.voCard.Visibility(voVis);
        if (vo && ui.voStatusText) ui.voStatusText.Text(winrt::hstring(TrSource(L"旁白录制中…")));
    }

    // -----------------------------------------------------------------------
    // Audio preview thread (export mix engine + WASAPI push renderer)
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::StartAudioThread()
    {
        if (m_audioThreadRunning.load() || m_closed || m_closingStarted) return;
        if (m_audioThread.joinable() && m_audioThread.get_id() != std::this_thread::get_id()) m_audioThread.join();
        m_audioStop.store(false);
        m_audioThreadRunning.store(true);
        m_audioThread = std::thread([this]() { AudioThreadMain(); });
    }

    inline void TimelineEditorWindow::StopAudioThread()
    {
        if (!m_audioStop.load())
        {
            m_audioStop.store(true);
            m_audioCv.notify_all();
        }
        if (m_audioThread.joinable() && m_audioThread.get_id() != std::this_thread::get_id()) m_audioThread.join();
        m_audioThreadRunning.store(false);
        m_audioPlaying.store(false);
        m_audioPlayed100ns.store(-1);
    }

    inline void TimelineEditorWindow::AudioThreadMain()
    {
        const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool comInited = SUCCEEDED(hrCo);
        const bool comUsable = comInited || hrCo == RPC_E_CHANGED_MODE;
        HRESULT hrMf = E_FAIL;
        if (comUsable) hrMf = MFStartup(MF_VERSION);
        const bool mfStarted = SUCCEEDED(hrMf);
        {
            TimelineAudioSession session;
            PcmPlayer player;
            std::shared_ptr<const EditTimeline> openedTimeline;
            std::string openedPackage;
            bool muted = false;

            auto setError = [this](const std::string& msg)
            {
                std::lock_guard<std::mutex> lock(m_audioMutex);
                m_audioLastError = msg;
            };
            auto clearError = [this]()
            {
                std::lock_guard<std::mutex> lock(m_audioMutex);
                if (!m_audioLastError.empty()) m_audioLastError.clear();
            };
            auto anyCommand = [this]() -> bool
            {
                std::lock_guard<std::mutex> lock(m_audioMutex);
                return m_audioCmdPlay || m_audioCmdReopen || m_audioCmdAudition || m_audioCmdStop;
            };
            auto ensureDevice = [&]() -> bool
            {
                if (player.IsRunning()) return true;
                ErrorInfo started = player.Start(te_audio_ui::kSampleRate, 2, te_audio_ui::kTargetBufferFrames);
                if (!started.Ok())
                {
                    setError(TrS("无法打开音频输出设备：") + started.message);
                    return false;
                }
                player.SetMuted(muted);
                clearError();
                return true;
            };
            auto openSession = [&](const std::shared_ptr<const EditTimeline>& tl, const std::string& pkg) -> bool
            {
                session.Close();
                openedTimeline.reset();
                openedPackage.clear();
                if (!tl) return false;
                std::vector<std::string> warnings;
                const ErrorInfo opened = session.OpenPackage(pkg, *tl, &warnings);
                for (const std::string& w : warnings) LogWarn("[timeline-editor] audio preview: " + w);
                if (!opened.Ok())
                {
                    setError(TrS("无法打开音频混音会话：") + opened.message);
                    return false;
                }
                openedTimeline = tl;
                openedPackage = pkg;
                std::shared_ptr<TimelineAudioAnalysis> analysis;
                std::shared_ptr<const EditTimeline> analysisTimeline;
                {
                    std::lock_guard<std::mutex> lock(m_audioMutex);
                    analysis = m_audioCmdAnalysis;
                    analysisTimeline = m_audioCmdAnalysisTimeline;
                }
                if (analysis && analysisTimeline == tl) session.ApplyAnalysis(*analysis);
                return true;
            };
            auto applyFreshAnalysis = [&](const std::shared_ptr<const EditTimeline>& tl)
            {
                std::shared_ptr<TimelineAudioAnalysis> analysis;
                std::shared_ptr<const EditTimeline> analysisTimeline;
                {
                    std::lock_guard<std::mutex> lock(m_audioMutex);
                    analysis = m_audioCmdAnalysis;
                    analysisTimeline = m_audioCmdAnalysisTimeline;
                }
                if (analysis && analysisTimeline == tl) session.ApplyAnalysis(*analysis);
            };
            auto takeMute = [&]()
            {
                std::lock_guard<std::mutex> lock(m_audioMutex);
                if (m_audioCmdMute)
                {
                    m_audioCmdMute = false;
                    muted = m_audioCmdMutedValue;
                }
                if (player.IsRunning()) player.SetMuted(muted);
            };
            // Aborts the current output when the user asked for anything else.
            auto aborted = [&]() -> bool
            {
                if (m_audioStop.load()) return true;
                std::lock_guard<std::mutex> lock(m_audioMutex);
                return m_audioCmdPlay || m_audioCmdReopen || m_audioCmdAudition || m_audioCmdStop;
            };

            auto doPlay = [&](uint32_t gen, int64_t start100ns)
            {
                m_audioPlaying.store(true);
                m_audioPlayed100ns.store(-1);
                if (!openedTimeline || !ensureDevice())
                {
                    m_audioPlaying.store(false);
                    return;
                }
                const int64_t total = session.TotalFrames();
                const int64_t dur100ns = session.Duration100ns();
                if (total <= 0)
                {
                    m_audioPlaying.store(false);
                    return;
                }
                int64_t startFrame = te_audio_ui::Hun100nsToFrames(start100ns);
                if (startFrame < 0) startFrame = 0;
                if (startFrame >= total) startFrame = std::max<int64_t>(0, total - 480);
                const int64_t toRender = total - startFrame;
                player.Flush();
                takeMute();
                const int64_t playedBase = player.PlayedFrames();
                int64_t written = 0;
                bool finished = false;
                bool stop = false;
                std::vector<int16_t> buf(static_cast<size_t>(te_audio_ui::kRenderFrames) * 2);
                while (!stop)
                {
                    if (aborted()) { stop = true; break; }
                    if (written < toRender)
                    {
                        const int64_t f = startFrame + written;
                        const uint32_t n = static_cast<uint32_t>(std::min<int64_t>(te_audio_ui::kRenderFrames, toRender - written));
                        if (!session.Render(f, n, buf.data()))
                        {
                            std::fill(buf.begin(), buf.begin() + static_cast<size_t>(n) * 2, static_cast<int16_t>(0));
                        }
                        uint32_t done = 0;
                        while (done < n)
                        {
                            if (aborted()) { stop = true; break; }
                            takeMute();
                            const uint32_t accepted = player.Write(buf.data() + static_cast<size_t>(done) * 2, n - done, 40);
                            if (accepted == 0 && !player.IsRunning())
                            {
                                setError(TrS("音频输出设备已停止：") + player.LastError());
                                stop = true;
                                break;
                            }
                            done += accepted;
                        }
                        if (stop) break;
                        written += n;
                    }
                    else
                    {
                        // Everything rendered: let the device drain the queue.
                        if (player.BufferedFrames() == 0)
                        {
                            finished = true;
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                    int64_t played = player.PlayedFrames() - playedBase;
                    played = std::clamp<int64_t>(played, 0, toRender);
                    m_audioPlayed100ns.store(start100ns + te_audio_ui::FramesTo100ns(played));
                    m_audioPlayedGen.store(gen);
                    m_audioUnderruns.store(player.Underruns());
                }
                if (finished)
                {
                    // Natural end: keep publishing the end position until the
                    // UI stops (its OnPlaybackTick sees t >= duration).
                    m_audioPlayed100ns.store(dur100ns > 0 ? dur100ns : start100ns + te_audio_ui::FramesTo100ns(toRender));
                    m_audioPlayedGen.store(gen);
                }
                else
                {
                    player.Flush();
                    m_audioPlayed100ns.store(-1);
                }
                m_audioUnderruns.store(player.Underruns());
                m_audioPlaying.store(false);
            };

            auto doAudition = [&](SynthSoundKind kind, int variant, double gainDb, double pitch)
            {
                if (!ensureDevice()) return;
                SynthSound snd = RenderSynthSound(kind, variant, pitch);
                if (snd.frames == 0 || snd.pcm.empty()) return;
                const double g = te_audio_ui::DbToLin(gainDb);
                std::vector<int16_t> pcm(snd.pcm.size());
                for (size_t i = 0; i < pcm.size(); ++i)
                {
                    const double v = std::lround(static_cast<double>(snd.pcm[i]) * g);
                    pcm[i] = static_cast<int16_t>(std::clamp<double>(v, -32768.0, 32767.0));
                }
                player.Flush();
                uint32_t done = 0;
                while (done < snd.frames && !m_audioStop.load())
                {
                    if (anyCommand()) { player.Flush(); return; }
                    const uint32_t accepted = player.Write(pcm.data() + static_cast<size_t>(done) * 2, snd.frames - done, 40);
                    if (accepted == 0 && !player.IsRunning()) return;
                    done += accepted;
                }
                while (!m_audioStop.load() && player.BufferedFrames() > 0)
                {
                    if (anyCommand()) { player.Flush(); return; }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            };

            while (true)
            {
                bool reopen = false, play = false, audition = false;
                uint32_t gen = 0;
                int64_t start = 0;
                SynthSoundKind kind = SynthSoundKind::Typing;
                int variant = 0;
                double gainDb = 0.0;
                double pitch = 1.0;
                std::shared_ptr<const EditTimeline> tl;
                std::string pkg;
                {
                    std::unique_lock<std::mutex> lock(m_audioMutex);
                    m_audioCv.wait(lock, [this]()
                    {
                        return m_audioStop.load() || m_audioCmdReopen || m_audioCmdPlay || m_audioCmdAudition || m_audioCmdMute;
                    });
                    if (m_audioStop.load()) break;
                    m_audioCmdStop = false;   // nothing is playing: a stale stop is dropped
                    if (m_audioCmdMute)
                    {
                        m_audioCmdMute = false;
                        muted = m_audioCmdMutedValue;
                        if (player.IsRunning()) player.SetMuted(muted);
                    }
                    reopen = m_audioCmdReopen;
                    m_audioCmdReopen = false;
                    play = m_audioCmdPlay;
                    m_audioCmdPlay = false;
                    audition = m_audioCmdAudition;
                    m_audioCmdAudition = false;
                    kind = m_audioCmdAuditionKind;
                    variant = m_audioCmdAuditionVariant;
                    gainDb = m_audioCmdAuditionGainDb;
                    pitch = m_audioCmdAuditionPitch;
                    gen = m_audioCmdPlayGen;
                    start = m_audioCmdPlayStart100ns;
                    tl = m_audioCmdTimeline;
                    pkg = m_audioCmdPackageUtf8;
                }
                if (m_audioStop.load()) break;
                if (audition) doAudition(kind, variant, gainDb, pitch);
                if (play || reopen)
                {
                    if (!tl) continue;
                    if (!session.IsOpen() || openedTimeline != tl || openedPackage != pkg)
                    {
                        if (!openSession(tl, pkg))
                        {
                            if (play) m_audioPlaying.store(false);
                            continue;
                        }
                    }
                    else
                    {
                        applyFreshAnalysis(tl);
                    }
                    if (play) doPlay(gen, start);
                }
            }
            player.Stop();
            session.Close();
        }
        if (mfStarted) MFShutdown();
        if (comInited) CoUninitialize();
    }

    inline void TimelineEditorWindow::AudioPreviewPlay()
    {
        m_audioPlayed100ns.store(-1);
        const uint32_t gen = m_audioPlayGen.fetch_add(1) + 1;
        if (!m_audioThreadRunning.load() || m_host.automation) return;
        {
            std::lock_guard<std::mutex> lock(m_audioMutex);
            m_audioCmdPlay = true;
            m_audioCmdStop = false;
            m_audioCmdTimeline = m_timeline;
            m_audioCmdPackageUtf8 = m_packageDirUtf8;
            m_audioCmdPlayGen = gen;
            m_audioCmdPlayStart100ns = m_playhead100ns;
        }
        m_audioCv.notify_all();
    }

    inline void TimelineEditorWindow::AudioPreviewStop()
    {
        m_audioPlayGen.fetch_add(1);   // positions of the stopped generation are ignored
        m_audioPlayed100ns.store(-1);
        if (!m_audioThreadRunning.load()) return;
        {
            std::lock_guard<std::mutex> lock(m_audioMutex);
            m_audioCmdStop = true;
            m_audioCmdPlay = false;
        }
        m_audioCv.notify_all();
    }

    inline void TimelineEditorWindow::AudioPreviewSetMuted(bool muted)
    {
        if (!m_audioThreadRunning.load()) return;
        {
            std::lock_guard<std::mutex> lock(m_audioMutex);
            m_audioCmdMute = true;
            m_audioCmdMutedValue = muted;
        }
        m_audioCv.notify_all();
    }

    inline void TimelineEditorWindow::AudioPreviewReopen()
    {
        if (!m_audioThreadRunning.load() || m_host.automation || !m_timeline) return;
        {
            std::lock_guard<std::mutex> lock(m_audioMutex);
            m_audioCmdReopen = true;
            m_audioCmdTimeline = m_timeline;
            m_audioCmdPackageUtf8 = m_packageDirUtf8;
        }
        m_audioCv.notify_all();
    }

    inline void TimelineEditorWindow::AuditionSynth(SynthSoundKind kind)
    {
        if (!m_timeline || !m_audioThreadRunning.load() || m_host.automation || m_voJob) return;
        const SoundSynthSettings& sy = m_timeline->audio.synth;
        int variant = 0;
        double gainDb = 0.0;
        switch (kind)
        {
        case SynthSoundKind::Typing:
            variant = static_cast<int>(sy.typingSound);
            gainDb = sy.typingGainDb;
            break;
        case SynthSoundKind::Click:
            variant = static_cast<int>(sy.clickSound);
            gainDb = sy.clickGainDb;
            break;
        case SynthSoundKind::Whoosh:
            variant = static_cast<int>(sy.whooshSound);
            gainDb = sy.whooshGainDb;
            break;
        }
        {
            std::lock_guard<std::mutex> lock(m_audioMutex);
            m_audioCmdAudition = true;
            m_audioCmdAuditionKind = kind;
            m_audioCmdAuditionVariant = variant;
            m_audioCmdAuditionGainDb = gainDb;
            m_audioCmdAuditionPitch = sy.pitch;
            // An audition replaces a running preview; the UI clock takes over.
            m_audioCmdStop = m_audioCmdStop || m_audioPlaying.load();
        }
        m_audioCv.notify_all();
    }

    // -----------------------------------------------------------------------
    // Background loudness / ducking analysis
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::ScheduleAudioAnalysis()
    {
        if (m_closingStarted || m_closed || !m_audioAnalysisTimer) return;
        m_audioAnalysisTimer.Stop();
        m_audioAnalysisTimer.Start();
    }

    // -----------------------------------------------------------------------
    // Background loudness / ducking analysis worker
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::StartAudioAnalysisThread()
    {
        if (m_audioAnalysisThreadRunning.load() || m_closed || m_closingStarted) return;
        if (m_audioAnalysisThread.joinable() && m_audioAnalysisThread.get_id() != std::this_thread::get_id()) m_audioAnalysisThread.join();
        m_audioAnalysisStop.store(false);
        m_audioAnalysisThreadRunning.store(true);
        // WinRT / shared state is captured here, on the UI thread.
        auto weak = weak_from_this();
        auto alive = m_alive;
        auto dq = m_dq;
        m_audioAnalysisThread = std::thread([this, weak, alive, dq]() { AudioAnalysisThreadMain(weak, alive, dq); });
    }

    inline void TimelineEditorWindow::StopAudioAnalysisThread()
    {
        {
            std::lock_guard<std::mutex> lock(m_audioAnalysisMutex);
            CancelAudioAnalysisJobs();
            m_audioAnalysisJob.reset();
            m_audioAnalysisStop.store(true);
        }
        m_audioAnalysisCv.notify_all();
        if (m_audioAnalysisThread.joinable() && m_audioAnalysisThread.get_id() != std::this_thread::get_id()) m_audioAnalysisThread.join();
        m_audioAnalysisThreadRunning.store(false);
    }

    // Caller holds m_audioAnalysisMutex.
    inline void TimelineEditorWindow::CancelAudioAnalysisJobs()
    {
        for (const std::shared_ptr<AudioAnalysisJob>& j : { m_audioAnalysisJob, m_audioAnalysisRunning })
        {
            if (j && j->cancel) j->cancel->store(true);
        }
    }

    inline void TimelineEditorWindow::AudioAnalysisThreadMain(const std::weak_ptr<TimelineEditorWindow>& weak,
        const std::shared_ptr<te_detail::AliveToken>& alive, const te::dqns::DispatcherQueue& dq)
    {
        for (;;)
        {
            std::shared_ptr<AudioAnalysisJob> job;
            {
                std::unique_lock<std::mutex> lock(m_audioAnalysisMutex);
                m_audioAnalysisRunning.reset();
                m_audioAnalysisCv.wait(lock, [this]() {
                    return m_audioAnalysisStop.load() || m_audioAnalysisJob != nullptr;
                });
                if (m_audioAnalysisStop.load()) break;
                job = std::move(m_audioAnalysisJob);
                m_audioAnalysisJob.reset();
                m_audioAnalysisRunning = job;
            }
            // Superseded while queued: its result would be discarded anyway.
            if (job->cancel->load()) continue;
            TimelineAudioAnalysis result = AnalyzeTimelineAudioMix(
                job->packageDirUtf8, *job->timeline, job->cancel.get(), /*measureLoudness*/ true);
            if (!dq || !alive->alive.load()) continue;
            auto shared = std::make_shared<TimelineAudioAnalysis>(std::move(result));
            const uint64_t gen = job->generation;
            std::shared_ptr<const EditTimeline> timeline = job->timeline;
            dq.TryEnqueue([weak, alive, gen, shared, timeline]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed) return;
                self->OnAudioAnalysisFinished(gen, shared, timeline);
            });
        }
        std::lock_guard<std::mutex> lock(m_audioAnalysisMutex);
        m_audioAnalysisRunning.reset();
    }

    inline void TimelineEditorWindow::RunAudioAnalysis()
    {
        if (m_closingStarted || m_closed || !m_timeline) return;
        if (m_audioAnalysis && m_audioAnalysisTimeline == m_timeline)
        {
            m_audioAnalysisState.store(m_audioAnalysis->success ? 2 : 3);
            UpdateAudioInspector();
            UpdateStatusBar();
            return;
        }
        // Latest-job slot: cancel the pass in flight / queued and publish the
        // new snapshot. Nothing is joined here, so edits keep the UI responsive
        // while a slow previous pass winds down.
        auto job = std::make_shared<AudioAnalysisJob>();
        job->timeline = m_timeline;
        job->packageDirUtf8 = m_packageDirUtf8;
        job->generation = m_audioAnalysisGen.fetch_add(1) + 1;
        job->cancel = std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard<std::mutex> lock(m_audioAnalysisMutex);
            CancelAudioAnalysisJobs();
            m_audioAnalysisJob = std::move(job);
        }
        m_audioAnalysisCv.notify_all();
        m_audioAnalysisState.store(1);
        UpdateStatusBar();
        UpdateAudioInspector();
    }

    inline void TimelineEditorWindow::OnAudioAnalysisFinished(uint64_t generation, std::shared_ptr<TimelineAudioAnalysis> result,
        std::shared_ptr<const EditTimeline> timeline)
    {
        if (generation != m_audioAnalysisGen.load()) return;
        if (m_closingStarted || m_closed || !result) return;
        if (!timeline || timeline != m_timeline)
        {
            // The snapshot was edited meanwhile; ScheduleSave already queued a new pass.
            return;
        }
        m_audioAnalysis = result;
        m_audioAnalysisTimeline = timeline;
        m_audioAnalysisState.store(result->success ? 2 : 3);
        if (!result->success)
        {
            LogWarn("[timeline-editor] audio analysis failed: " + result->error.message);
        }
        else
        {
            LogInfo("[timeline-editor] audio analysis: lufs=" + std::to_string(result->integratedLufs) +
                " gainDb=" + std::to_string(result->loudnessGainDb) +
                " ducking=" + std::to_string(result->duckingApplied ? 1 : 0) +
                " cache=" + std::to_string(result->loudnessFromCache ? 1 : 0) +
                " frames=" + std::to_string(result->totalFrames));
        }
        for (const std::string& warning : result->warnings)
        {
            LogWarn("[timeline-editor] audio analysis: " + warning);
        }
        // The preview session applies it at its next play / reopen.
        {
            std::lock_guard<std::mutex> lock(m_audioMutex);
            m_audioCmdAnalysis = result;
            m_audioCmdAnalysisTimeline = timeline;
        }
        UpdateAudioInspector();
        UpdateStatusBar();
    }

    // -----------------------------------------------------------------------
    // Voice-over recording (microphone only; the original audio stays muted)
    // -----------------------------------------------------------------------

    inline bool TimelineEditorWindow::StartVoiceoverRecording()
    {
        if (m_voJob) return true;
        if (m_host.automation)
        {
            SetStatus(TrS("自动化模式没有麦克风，无法录制旁白"));
            return false;
        }
        if (!m_timeline || m_timeline->clips.empty())
        {
            SetStatus(TrS("时间线为空，无法录制旁白"));
            return false;
        }
        if (m_bgRunning.load())
        {
            SetStatus(TrS("后台任务进行中，请稍候再录制旁白"));
            return false;
        }
        if (m_audioExportState == ExportState::Running)
        {
            SetStatus(TrS(".m4a 导出进行中，请稍候再录制旁白"));
            return false;
        }
        if (m_playing) StopPlayback();
        CommitLiveSpeed();
        CommitMotionLive();
        CommitSceneLive();
        if (m_playhead100ns >= Duration100ns()) SetPlayhead100ns(0);

        const std::string audioDir = m_packageDirUtf8 + "/audio";
        ErrorInfo made = EnsureDirectoryExists(audioDir);
        if (!made.Ok())
        {
            SetStatus(TrS("无法创建旁白目录：") + made.message);
            return false;
        }
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t stamp[32]{};
        swprintf_s(stamp, L"%04u%02u%02u_%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        std::string wavPath = audioDir + "/voiceover_" + WideToUtf8(stamp) + ".wav";
        for (int n = 2; n < 1000; ++n)
        {
            std::error_code ec;
            if (!std::filesystem::exists(PathFromUtf8(wavPath), ec)) break;
            wavPath = audioDir + "/voiceover_" + WideToUtf8(stamp) + "_" + std::to_string(n) + ".wav";
        }

        auto job = std::make_shared<VoiceoverJob>();
        job->wavPathUtf8 = wavPath;
        job->start100ns = m_playhead100ns;
        ErrorInfo opened = job->writer.Open(wavPath);
        if (!opened.Ok())
        {
            SetStatus(TrS("无法创建旁白文件：") + opened.message);
            return false;
        }
        const std::shared_ptr<VoiceoverJob> j = job;
        auto onChunk = [j](const int16_t* pcmStereo, uint32_t frameCount, int64_t, int64_t)
        {
            if (!pcmStereo || frameCount == 0 || j->cancel.load()) return;
            const ErrorInfo w = j->writer.WritePcm16(pcmStereo, frameCount);
            if (!w.Ok())
            {
                std::lock_guard<std::mutex> lock(j->mutex);
                j->micStatus = TrS("旁白文件写入失败：") + w.message;
                j->micOk.store(false);
                return;
            }
            float peak = 0.0f;
            const size_t n = static_cast<size_t>(frameCount) * 2u;
            for (size_t i = 0; i < n; ++i)
            {
                const float v = std::fabs(static_cast<float>(pcmStereo[i]) * (1.0f / 32768.0f));
                if (v > peak) peak = v;
            }
            j->frames.fetch_add(frameCount);
            j->lastPeak.store(peak);
            std::lock_guard<std::mutex> lock(j->mutex);
            j->peaks.push_back(peak);
        };
        auto onWarning = [j](const std::string& warning)
        {
            LogWarn("[timeline-editor] voiceover: " + warning);
            std::lock_guard<std::mutex> lock(j->mutex);
            j->warnings.push_back(warning);
        };
        auto onMicDisconnected = [j]()
        {
            std::lock_guard<std::mutex> lock(j->mutex);
            j->micStatus = TrS("麦克风已断开");
            j->micOk.store(false);
        };

        m_voTimeline.Reset();
        m_voTimeline.Start(NowQpc100ns(), 0);
        m_voMixer = std::make_unique<AudioCaptureMixer>();
        AudioMixerConfig cfg;
        cfg.enableLoopback = false;
        cfg.enableMic = true;
        cfg.micGain = 1.0f;
        SetStatus(TrS("正在打开麦克风…"));
        const bool started = m_voMixer->Start(&m_voTimeline, cfg, onChunk, onWarning, onMicDisconnected);
        AudioMixerStats stats = started ? m_voMixer->GetStats() : AudioMixerStats{};
        if (!started || !stats.micOk)
        {
            const std::string why = started ? stats.micStatus : std::string(TrS("录音混音器启动失败"));
            if (m_voMixer)
            {
                m_voMixer->Stop();
                m_voMixer.reset();
            }
            job->writer.Finalize();
            std::error_code ec;
            std::filesystem::remove(PathFromUtf8(wavPath), ec);
            SetStatus(TrS("麦克风不可用：") + why + TrS("（请检查系统默认录音设备）"));
            LogWarn("[timeline-editor] voiceover start failed: " + why);
            return false;
        }
        job->micOk.store(true);
        {
            std::lock_guard<std::mutex> lock(job->mutex);
            job->micStatus = stats.micDevice.empty() ? std::string("active") : stats.micDevice;
        }
        m_voJob = job;
        m_voPlaybackStarted = true;
        m_voTicks = 0;
        // The original audio keeps playing (master clock) but silently.
        AudioPreviewSetMuted(true);
        StartPlayback();
        if (m_voTimer) m_voTimer.Start();
        SetStatus(TrS("旁白录制中：对着麦克风说话，空格落轨，Esc 放弃"));
        LogInfo("[timeline-editor] voiceover start: " + wavPath + " at=" + std::to_string(m_playhead100ns));
        UpdateToolbarState();
        UpdateStatusBar();
        UpdateAudioInspector();
        FocusRoot();
        return true;
    }

    inline void TimelineEditorWindow::FinishVoiceover(bool placeClip)
    {
        const std::shared_ptr<VoiceoverJob> job = m_voJob;
        if (!job) return;
        if (m_voTimer) m_voTimer.Stop();
        if (m_playing) StopPlayback();
        AudioPreviewSetMuted(false);
        // Stop the capture first (joins the drain thread: no more onChunk
        // calls), then finalize the WAV header.
        if (m_voMixer)
        {
            m_voMixer->Stop();
            m_voMixer.reset();
        }
        job->writer.Finalize();
        const uint64_t frames = job->frames.load();
        const bool micLost = !job->micOk.load();
        std::string micStatus;
        std::vector<std::string> warnings;
        int64_t leadTrim100ns = 0;
        {
            std::lock_guard<std::mutex> lock(job->mutex);
            micStatus = job->micStatus;
            warnings = job->warnings;
            leadTrim100ns = VoiceoverLeadTrim100ns(
                job->peaks, te_audio_ui::kChunk100ns, te_audio_ui::kVoKeepLead100ns, te_audio_ui::kVoVoicedPeak);
        }
        for (const std::string& warning : warnings)
        {
            LogWarn("[timeline-editor] voiceover: " + warning);
        }
        const bool shuttingDown = m_closingStarted || m_closed;
        const int64_t start = job->start100ns;
        const std::string wav = job->wavPathUtf8;
        m_voJob.reset();
        m_voPlaybackStarted = false;
        m_voTicks = 0;
        const bool place = placeClip && !shuttingDown && !micLost && frames > 0 && m_timeline && !m_timeline->clips.empty() && !m_bgRunning.load();
        if (!place)
        {
            std::error_code ec;
            std::filesystem::remove(PathFromUtf8(wav), ec);
            if (!shuttingDown)
            {
                if (placeClip && micLost) SetStatus(TrS("麦克风不可用：") + micStatus + TrS("，旁白录制已放弃"));
                else if (placeClip && frames == 0) SetStatus(TrS("旁白录制为空，已放弃"));
                else SetStatus(TrS("已放弃旁白录制"));
            }
            LogInfo("[timeline-editor] voiceover discarded: frames=" + std::to_string(frames) + " micLost=" + std::to_string(micLost ? 1 : 0));
        }
        else
        {
            auto bg = std::make_shared<BgEditJob>();
            bg->title = TrS("正在放置旁白");
            bg->successMessage = TrS("旁白已落到播放头处");
            bg->failurePrefix = TrS("旁白放置失败：");
            std::shared_ptr<const EditTimeline> base = m_timeline;
            const std::string packageDir = m_packageDirUtf8;
            bg->work = [base, packageDir, wav, start, leadTrim100ns](BgEditJob& b) -> bool
            {
                Result<AudioImportOutcome> r = PlaceVoiceoverClip(*base, packageDir, wav, start, TrS("旁白"), &b.cancel);
                if (!r.Ok())
                {
                    b.error = r.error.message;
                    std::error_code ec;
                    std::filesystem::remove(PathFromUtf8(wav), ec);   // never referenced: do not leave an orphan
                    return false;
                }
                EditTimeline next = std::move(r.value.timeline);
                b.audioClipIdToSelect = r.value.clipId;
                b.copied = r.value.copied;
                b.storedPathUtf8 = r.value.storedPathUtf8;
                if (leadTrim100ns > 0)
                {
                    if (Result<EditTimeline> t = TrimAudioClip(next, r.value.clipId, EditTrimSide::Before, start + leadTrim100ns); t.Ok())
                    {
                        next = std::move(t.value);
                    }
                }
                b.timeline = std::make_shared<EditTimeline>(std::move(next));
                return true;
            };
            RunBackgroundEdit(bg);
            if (!m_bgRunning.load())
            {
                std::error_code ec;
                std::filesystem::remove(PathFromUtf8(wav), ec);
            }
        }
        UpdateVoiceoverWave();
        if (!shuttingDown)
        {
            UpdateToolbarState();
            UpdateStatusBar();
            UpdateInspector();
        }
    }

    inline void TimelineEditorWindow::OnVoiceoverTick()
    {
        const std::shared_ptr<VoiceoverJob> job = m_voJob;
        if (!job)
        {
            if (m_voTimer) m_voTimer.Stop();
            return;
        }
        bool micLost = !job->micOk.load();
        std::string micStatus;
        {
            std::lock_guard<std::mutex> lock(job->mutex);
            micStatus = job->micStatus;
        }
        if (micLost)
        {
            SetStatus(TrS("麦克风不可用：") + micStatus + TrS("，旁白录制已放弃"));
            FinishVoiceover(false);
            return;
        }
        if (!m_playing)
        {
            // Playback stopped by other means (end of timeline handled in
            // OnPlaybackTick): place the take where the playhead stopped.
            FinishVoiceover(true);
            return;
        }
        UpdateVoiceoverWave();
        if (m_audioUi.voStatusText)
        {
            const int64_t recorded100ns = te_audio_ui::FramesTo100ns(static_cast<int64_t>(job->frames.load()));
            wchar_t buf[200]{};
            swprintf_s(buf, TrSource(L"录制中 %ls · 峰值 %ls · 麦克风 %ls").c_str(), te::TeFormatTimecode(recorded100ns).c_str(),
                te_audio_ui::PeakDbText(job->lastPeak.load()).c_str(), Utf8ToWide(micStatus).c_str());
            m_audioUi.voStatusText.Text(winrt::hstring(buf));
        }
        ++m_voTicks;
        if ((m_voTicks % 10) == 0) UpdateStatusBar();
    }

    inline void TimelineEditorWindow::UpdateVoiceoverWave()
    {
        if (!m_audioUi.voWave || !m_audioUi.voCanvas) return;
        te::med::PointCollection pts{};
        const std::shared_ptr<VoiceoverJob> job = m_voJob;
        if (job)
        {
            std::vector<float> peaks;
            {
                std::lock_guard<std::mutex> lock(job->mutex);
                const size_t take = std::min(te_audio_ui::kVoWaveBlocks, job->peaks.size());
                peaks.assign(job->peaks.end() - static_cast<std::ptrdiff_t>(take), job->peaks.end());
            }
            const float w = static_cast<float>(m_audioUi.voCanvas.Width());
            const float h = static_cast<float>(m_audioUi.voCanvas.Height());
            const float mid = h * 0.5f;
            const float amp = mid - 2.0f;
            const float step = w / static_cast<float>(te_audio_ui::kVoWaveBlocks);
            const float x0 = w - static_cast<float>(peaks.size()) * step;
            for (size_t i = 0; i < peaks.size(); ++i)
            {
                const float x = x0 + static_cast<float>(i) * step + step * 0.5f;
                const float p = std::min(1.0f, peaks[i]) * amp;
                pts.Append(te::wf::Point{ x, mid - p });
                pts.Append(te::wf::Point{ x, mid + p });
                if (i + 1 < peaks.size())
                {
                    pts.Append(te::wf::Point{ x, mid });
                }
            }
            if (peaks.empty())
            {
                pts.Append(te::wf::Point{ 0.0f, mid });
                pts.Append(te::wf::Point{ w, mid });
            }
        }
        m_audioUi.voWave.Points(pts);
    }

    // -----------------------------------------------------------------------
    // .m4a export (same lifetime rules as the MP4 export)
    // -----------------------------------------------------------------------

    inline bool TimelineEditorWindow::AudioExportThreadRunning() const noexcept
    {
        return m_audioExportJob && !m_audioExportJob->threadDone.load();
    }

    inline bool TimelineEditorWindow::StartAudioExport(std::string pathUtf8)
    {
        if (m_audioExportState == ExportState::Running)
        {
            SetStatus(TrS("已有 .m4a 导出任务在运行"));
            return false;
        }
        if (!m_timeline || m_timeline->clips.empty())
        {
            SetStatus(TrS("时间线为空，无法导出纯音频"));
            return false;
        }
        if (m_voJob)
        {
            SetStatus(TrS("旁白录制中，无法导出纯音频"));
            return false;
        }
        CommitLiveSpeed();
        CommitMotionLive();
        CommitSceneLive();
        if (m_dirty) FlushSave();

        std::string out = pathUtf8;
        if (out.empty())
        {
            const std::string dir = m_host.exportDirUtf8.empty() ? GetDefaultVideosDirUtf8() : m_host.exportDirUtf8;
            ErrorInfo made = EnsureDirectoryExists(dir);
            if (made.Ok()) made = CheckDirectoryWritable(dir);
            if (!made.Ok())
            {
                SetStatus(TrS("导出目录不可用"));
                ShowMessage(TrSource(L"无法导出"), TrSource(L"导出目录不可用：\n") + Utf8ToWide(dir) + L"\n" + Utf8ToWide(made.message));
                return false;
            }
            std::string base = BuildUniqueRecordingFilePath(dir);
            if (te_audio_ui::EndsWithNoCase(base, ".mp4")) base.erase(base.size() - 4);
            out = base + ".m4a";
            for (int n = 2; n < 1000; ++n)
            {
                std::error_code ec;
                if (!std::filesystem::exists(PathFromUtf8(out), ec)) break;
                out = base + "_" + std::to_string(n) + ".m4a";
            }
        }

        auto job = std::make_shared<AudioExportJob>();
        job->generation = m_audioExportGen.fetch_add(1) + 1;
        job->packageDirUtf8 = m_packageDirUtf8;
        job->timeline = m_timeline;
        job->outputPathUtf8 = out;
        {
            std::error_code ec;
            job->outputExistedBefore = std::filesystem::exists(PathFromUtf8(out), ec);
        }
        if (m_audioExportThread.joinable() && m_audioExportThread.get_id() != std::this_thread::get_id()) m_audioExportThread.join();
        m_audioExportJob = job;
        m_audioExportState = ExportState::Running;
        m_audioExportLastError.clear();
        m_audioExportLastPath.clear();
        m_audioExportPercent = -1;
        SetExportPanelVisible(false);
        SetShortcutSheetVisible(false);
        SetStatus(TrS("正在导出纯音频 .m4a…"));
        UpdateToolbarState();
        UpdateStatusBar();
        UpdateAudioInspector();
        LogInfo("[timeline-editor] audio export start -> " + out);
        m_audioExportThread = std::thread([job, weak = weak_from_this(), alive = m_alive, dq = m_dq]()
        {
            TimelineEditorWindow::RunAudioExportJob(job, weak, alive, dq);
        });
        return true;
    }

    inline void TimelineEditorWindow::RunAudioExportJob(std::shared_ptr<AudioExportJob> job, std::weak_ptr<TimelineEditorWindow> weak,
        std::shared_ptr<te_detail::AliveToken> alive, te::dqns::DispatcherQueue dq)
    {
        if (!job || !job->timeline) return;
        TimelineExportOptions options{};
        options.cancelFlag = &job->cancel;
        options.progressCallback = [job, weak, alive, dq](double progress)
        {
            const int pct = std::clamp(static_cast<int>(std::lround(progress * 100.0)), 0, 100);
            const int prev = job->lastPercent.load();
            if (pct <= prev) return;
            job->lastPercent.store(pct);
            if (!dq || !alive->alive.load()) return;
            const uint64_t generation = job->generation;
            dq.TryEnqueue([weak, alive, generation, pct]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed) return;
                self->OnAudioExportProgress(generation, pct);
            });
        };
        TimelineAudioExportResult result{};
        try
        {
            result = ExportEditTimelineToM4a(job->packageDirUtf8, *job->timeline, job->outputPathUtf8, &options);
        }
        catch (const std::exception& ex)
        {
            result = TimelineAudioExportResult{};
            result.error = ErrorInfo::Make(ErrorCode::RuntimeError, std::string(TrS("音频导出线程异常：")) + ex.what());
        }
        catch (...)
        {
            result = TimelineAudioExportResult{};
            result.error = ErrorInfo::Make(ErrorCode::RuntimeError, TrS("音频导出线程异常"));
        }
        if (job->cancel.load()) result.cancelled = true;
        if (result.cancelled || !result.success)
        {
            // Only this job's staging temp and its own (never pre-existing) target.
            std::error_code ec;
            std::filesystem::remove(PathFromUtf8(job->outputPathUtf8 + ".partial.m4a"), ec);
            if (!job->outputExistedBefore) std::filesystem::remove(PathFromUtf8(job->outputPathUtf8), ec);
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
            self->OnAudioExportFinished(generation);
        });
    }

    inline void TimelineEditorWindow::OnAudioExportProgress(uint64_t generation, int percent)
    {
        if (!m_audioExportJob || m_audioExportJob->generation != generation) return;
        if (m_audioExportState != ExportState::Running) return;
        m_audioExportPercent = percent;
        UpdateToolbarState();
    }

    inline void TimelineEditorWindow::OnAudioExportFinished(uint64_t generation)
    {
        const std::shared_ptr<AudioExportJob> job = m_audioExportJob;
        if (!job || job->generation != generation || job->generation != m_audioExportGen.load()) return;
        if (m_audioExportState != ExportState::Running) return;   // already delivered (e.g. by CancelAudioExportInternal)
        const bool shuttingDown = m_closed || m_closingStarted;
        if (job->threadDone.load() && m_audioExportThread.joinable() && m_audioExportThread.get_id() != std::this_thread::get_id())
        {
            m_audioExportThread.join();
        }
        const TimelineAudioExportResult& result = job->result;
        if (result.cancelled || job->cancel.load())
        {
            m_audioExportState = ExportState::Cancelled;
            m_audioExportLastError.clear();
            m_audioExportLastPath.clear();
            m_audioExportPercent = -1;
            SetStatus(TrS("已取消 .m4a 导出，未完成的文件已清理"));
            LogInfo("[timeline-editor] audio export cancelled: " + job->outputPathUtf8);
        }
        else if (result.success)
        {
            m_audioExportState = ExportState::Completed;
            m_audioExportLastPath = result.outputPath.empty() ? job->outputPathUtf8 : result.outputPath;
            m_audioExportLastError.clear();
            m_audioExportPercent = 100;
            wchar_t buf[160]{};
            swprintf_s(buf, TrSource(L"（%.0f kb/s，实测 %.1f LUFS，增益 %+.1f dB，%.1f 秒）").c_str(), static_cast<double>(result.audioKbps),
                result.audioIntegratedLufs, result.audioLoudnessGainDb, static_cast<double>(result.duration100ns) / 1e7);
            SetStatus(TrS("纯音频导出完成：") + te_detail::FileNameOf(m_audioExportLastPath) + TrS("（") +
                FormatFileSizeHuman(result.fileSizeBytes) + TrS("）") + WideToUtf8(buf));
            LogInfo("[timeline-editor] audio export finished: " + m_audioExportLastPath +
                " bytes=" + std::to_string(result.fileSizeBytes) +
                " frames=" + std::to_string(result.audioFramesWritten) +
                " kbps=" + std::to_string(result.audioKbps) +
                " ducking=" + std::to_string(result.audioDuckingApplied ? 1 : 0) +
                " loudness=" + std::to_string(result.audioLoudnessApplied ? 1 : 0) +
                " gainDb=" + std::to_string(result.audioLoudnessGainDb) +
                " lufs=" + std::to_string(result.audioIntegratedLufs) +
                " cache=" + std::to_string(result.audioLoudnessFromCache ? 1 : 0));
            if (!m_host.automation && !shuttingDown)
            {
                PlaySoundW(L"SystemNotification", nullptr, SND_ALIAS | SND_ASYNC | SND_NODEFAULT);
            }
        }
        else
        {
            m_audioExportState = ExportState::Failed;
            m_audioExportLastError = result.error.message;
            m_audioExportLastPath.clear();
            m_audioExportPercent = -1;
            SetStatus(TrS("纯音频导出失败：") + result.error.message);
            LogError("[timeline-editor] audio export failed: " + result.error.message);
        }
        for (const std::string& warning : result.warnings)
        {
            LogWarn("[timeline-editor] audio export: " + warning);
        }
        UpdateToolbarState();
        UpdateStatusBar();
        UpdateInspector();
        if (m_audioExportState == ExportState::Failed && !m_host.automation && !shuttingDown)
        {
            ShowMessage(TrSource(L"纯音频导出失败"),
                TrSource(L"导出失败：\n") + Utf8ToWide(result.error.message) + TrSource(L"\n\n输出：") + Utf8ToWide(job->outputPathUtf8));
        }
    }

    inline void TimelineEditorWindow::CancelAudioExport()
    {
        const std::shared_ptr<AudioExportJob> job = m_audioExportJob;
        if (m_audioExportState != ExportState::Running || !job) return;
        job->cancel.store(true);
        SetStatus(TrS("正在取消 .m4a 导出…"));
        UpdateToolbarState();
    }

    inline void TimelineEditorWindow::CancelAudioExportInternal(bool waitForThread)
    {
        const std::shared_ptr<AudioExportJob> job = m_audioExportJob;
        if (job && !job->finished.load())
        {
            job->cancel.store(true);
            if (waitForThread)
            {
                // Bounded wait: the encoder checks the flag between blocks.
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (!job->finished.load() && std::chrono::steady_clock::now() < deadline)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            }
        }
        if (job && job->finished.load() && m_audioExportState == ExportState::Running && !m_closed && !m_closingStarted)
        {
            OnAudioExportFinished(job->generation);
        }
        const bool done = !job || job->finished.load();
        if (m_audioExportThread.joinable() && m_audioExportThread.get_id() != std::this_thread::get_id())
        {
            if (done) m_audioExportThread.join();
            else m_audioExportThread.detach();   // static body: it never touches the window
        }
        if (m_audioExportState == ExportState::Running)
        {
            m_audioExportState = ExportState::Cancelled;
            m_audioExportLastError.clear();
            m_audioExportLastPath.clear();
            m_audioExportPercent = -1;
            if (!job || !job->finished.load()) m_audioExportJob.reset();
        }
    }

    // -----------------------------------------------------------------------
    // Project switch / shutdown teardown
    // -----------------------------------------------------------------------

    inline void TimelineEditorWindow::ResetAudioForProjectChange()
    {
        if (m_playing) StopPlayback();
        AudioPreviewSetMuted(false);
        if (m_voJob) FinishVoiceover(false);
        // The worker keeps running (it only waits on its slot); the pass in
        // flight is cancelled and its result discarded by the generation.
        {
            std::lock_guard<std::mutex> lock(m_audioAnalysisMutex);
            CancelAudioAnalysisJobs();
            m_audioAnalysisJob.reset();
        }
        ++m_audioAnalysisGen;
        m_audioAnalysis.reset();
        m_audioAnalysisTimeline.reset();
        m_audioAnalysisState.store(0);
        {
            std::lock_guard<std::mutex> lock(m_audioMutex);
            m_audioCmdAnalysis.reset();
            m_audioCmdAnalysisTimeline.reset();
            m_audioCmdTimeline.reset();
        }
        ++m_audioExportGen;
        CancelAudioExportInternal(true);
        m_audioExportState = ExportState::Idle;
        m_audioExportLastError.clear();
        m_audioExportLastPath.clear();
        m_audioExportPercent = -1;
    }

    inline void TimelineEditorWindow::ShutdownAudio()
    {
        if (m_playing) StopPlayback();
        AudioPreviewSetMuted(false);
        if (m_voJob) FinishVoiceover(false);
        StopAudioAnalysisThread();
        CancelAudioExportInternal(true);
        StopAudioThread();
    }
} // namespace mortalsc::ui
