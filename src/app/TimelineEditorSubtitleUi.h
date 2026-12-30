#pragma once

// ---------------------------------------------------------------------------
// v0.13 字幕与气口剪辑工作台 WinUI 3 UI definitions for TimelineEditorWindow.
// Included at the bottom of TimelineEditorWindow.h (header-only).
// ---------------------------------------------------------------------------

namespace mortalsc::ui
{
    inline void TimelineEditorWindow::ApplySubtitleLive(EditTimeline next, const std::string& status)
    {
        auto shared = std::make_shared<EditTimeline>(std::move(next));
        if (!m_subLive)
        {
            m_subLive = true;
            m_subLiveBase = m_timeline;
        }
        if (!status.empty()) m_subLiveStatus = status;
        m_timeline = shared;
        m_dirty = true;
        m_timelineCtl.SetTimeline(m_timeline);
        RequestPreviewFrame(m_hover100ns >= 0 ? m_hover100ns : m_playhead100ns, false);
        if (m_subCommitTimer)
        {
            m_subCommitTimer.Stop();
            m_subCommitTimer.Start();
        }
    }

    inline void TimelineEditorWindow::CommitSubtitleLive()
    {
        if (m_subCommitTimer) m_subCommitTimer.Stop();
        if (!m_subLive) return;
        m_subLive = false;
        const std::string status = m_subLiveStatus;
        m_subLiveStatus.clear();
        if (m_timeline && m_subLiveBase && m_timeline != m_subLiveBase)
        {
            m_history.Push(m_timeline);
            m_dirty = true;
            ScheduleSave();
            SetStatus(status.empty() ? std::string(TrS("已更新字幕")) : status);
        }
        m_subLiveBase.reset();
        UpdateToolbarState();
        UpdateSubtitleWorkbench();
        UpdateSubtitleInspector();
    }

    inline void TimelineEditorWindow::SwitchLeftPaneTab(int tabIndex)
    {
        // v0.15: 0 = 媒体区, 1 = 字幕校对, 2 = 智能助手
        m_leftPaneTab = (tabIndex == 1 || tabIndex == 2) ? tabIndex : 0;
        if (!m_subWorkbench.mediaScroll || !m_subWorkbench.subScroll) return;
        const bool showSub = (m_leftPaneTab == 1);
        const bool showAi = (m_leftPaneTab == 2);
        m_subWorkbench.mediaScroll.Visibility(showSub || showAi ? te::xaml::Visibility::Collapsed : te::xaml::Visibility::Visible);
        m_subWorkbench.subScroll.Visibility(showSub ? te::xaml::Visibility::Visible : te::xaml::Visibility::Collapsed);
        if (m_ai.scroll)
        {
            m_ai.scroll.Visibility(showAi ? te::xaml::Visibility::Visible : te::xaml::Visibility::Collapsed);
        }
        if (m_binHeader)
        {
            m_binHeader.Visibility(showSub || showAi ? te::xaml::Visibility::Collapsed : te::xaml::Visibility::Visible);
        }
        if (m_subWorkbench.tabMediaBtn && m_subWorkbench.tabSubBtn && m_subWorkbench.tabAiBtn)
        {
            if (m_theme.secondaryStyle && m_theme.ghostStyle)
            {
                m_subWorkbench.tabMediaBtn.Style(!showSub && !showAi ? m_theme.secondaryStyle : m_theme.ghostStyle);
                m_subWorkbench.tabSubBtn.Style(showSub ? m_theme.secondaryStyle : m_theme.ghostStyle);
                m_subWorkbench.tabAiBtn.Style(showAi ? m_theme.secondaryStyle : m_theme.ghostStyle);
            }
        }
        if (showSub)
        {
            UpdateSubtitleWorkbench();
            UpdateSubtitleInspector();
        }
        if (showAi) UpdateAssistantPane();
    }

    inline void TimelineEditorWindow::BuildSubtitleWorkbench(te::ctl::Grid const& binLayout, te::ctl::ScrollViewer const& mediaScroll)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto weak = weak_from_this();
        auto alive = m_alive;

        m_subWorkbench.mediaScroll = mediaScroll;

        // Top segmented tab switcher ("媒体区" | "字幕校对" | "智能助手") inserted into row 0
        auto tabBar = c::Grid{};
        tabBar.ColumnDefinitions().Append(te::TeColumnStar());
        tabBar.ColumnDefinitions().Append(te::TeColumnStar());
        tabBar.ColumnDefinitions().Append(te::TeColumnStar());
        tabBar.Padding(x::Thickness{ 8, 6, 8, 4 });
        tabBar.ColumnSpacing(6);

        m_subWorkbench.tabMediaBtn = te::TeButton(m_theme, L"媒体区", m_theme.secondaryStyle, 11.5);
        m_subWorkbench.tabMediaBtn.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        m_subWorkbench.tabSubBtn = te::TeButton(m_theme, L"字幕校对", m_theme.ghostStyle, 11.5);
        m_subWorkbench.tabSubBtn.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        m_subWorkbench.tabAiBtn = te::TeButton(m_theme, L"智能助手", m_theme.ghostStyle, 11.5);
        m_subWorkbench.tabAiBtn.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        c::Grid::SetColumn(m_subWorkbench.tabMediaBtn, 0);
        c::Grid::SetColumn(m_subWorkbench.tabSubBtn, 1);
        c::Grid::SetColumn(m_subWorkbench.tabAiBtn, 2);
        tabBar.Children().Append(m_subWorkbench.tabMediaBtn);
        tabBar.Children().Append(m_subWorkbench.tabSubBtn);
        tabBar.Children().Append(m_subWorkbench.tabAiBtn);

        // Shift existing binHeader (row 0 -> 1) and mediaScroll (row 1 -> 2)
        binLayout.RowDefinitions().Clear();
        binLayout.RowDefinitions().Append(te::TeRowAuto());  // row 0: tab switcher
        binLayout.RowDefinitions().Append(te::TeRowAuto());  // row 1: media bin header
        binLayout.RowDefinitions().Append(te::TeRowStar());  // row 2: active content
        c::Grid::SetRow(tabBar, 0);
        c::Grid::SetRow(m_binHeader, 1);
        c::Grid::SetRow(mediaScroll, 2);
        binLayout.Children().Append(tabBar);

        auto panel = te::TeStack(c::Orientation::Vertical, 8);
        panel.Margin(x::Thickness{ 10, 6, 10, 12 });

        // Workflow guidance card ("先定剪再生成字幕")
        auto guideCard = te::TeCard(m_theme, 6.0, x::Thickness{ 8, 6, 8, 6 });
        guideCard.Background(m_theme.cyanSubtle);
        guideCard.BorderBrush(m_theme.cyan);
        m_subWorkbench.guideText = te::TeText(m_theme,
            TrSource(L"工作流建议：请先完成主时间线剪辑定稿与气口收紧，再识别生成字幕，可减少反复校对。"),
            11.0, false);
        m_subWorkbench.guideText.TextWrapping(x::TextWrapping::Wrap);
        guideCard.Child(m_subWorkbench.guideText);
        panel.Children().Append(guideCard);

        // Section 1: Acoustic pause tightening
        auto pauseCard = te::TeCard(m_theme, 6.0, x::Thickness{ 8, 8, 8, 8 });
        auto pauseStack = te::TeStack(c::Orientation::Vertical, 6);
        pauseStack.Children().Append(MakeSectionTitle(TrSource(L"声学气口与停顿收紧")));

        auto scopeRow = c::Grid{};
        scopeRow.ColumnDefinitions().Append(te::TeColumnStar());
        scopeRow.ColumnDefinitions().Append(te::TeColumnAuto());
        scopeRow.Children().Append(te::TeText(m_theme, L"分析/识别音轨", 11.0, true));
        m_subWorkbench.audioScopeCombo = c::ComboBox{};
        m_subWorkbench.audioScopeCombo.FontSize(11.5);
        m_subWorkbench.audioScopeCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"自动（优先麦克风）"))));
        m_subWorkbench.audioScopeCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"仅麦克风"))));
        m_subWorkbench.audioScopeCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"仅系统声音"))));
        m_subWorkbench.audioScopeCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"混合轨道"))));
        m_subWorkbench.audioScopeCombo.SelectedIndex(0);
        c::Grid::SetColumn(m_subWorkbench.audioScopeCombo, 1);
        scopeRow.Children().Append(m_subWorkbench.audioScopeCombo);
        pauseStack.Children().Append(scopeRow);

        auto padRow = c::Grid{};
        padRow.ColumnDefinitions().Append(te::TeColumnStar());
        padRow.ColumnDefinitions().Append(te::TeColumnAuto());
        padRow.Children().Append(te::TeText(m_theme, L"两侧对称换气留白", 11.0, true));
        m_subWorkbench.padFramesCombo = c::ComboBox{};
        m_subWorkbench.padFramesCombo.FontSize(11.5);
        m_subWorkbench.padFramesCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"2 帧（紧凑）"))));
        m_subWorkbench.padFramesCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"3 帧（推荐）"))));
        m_subWorkbench.padFramesCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"4 帧（舒缓）"))));
        m_subWorkbench.padFramesCombo.SelectedIndex(1);
        c::Grid::SetColumn(m_subWorkbench.padFramesCombo, 1);
        padRow.Children().Append(m_subWorkbench.padFramesCombo);
        pauseStack.Children().Append(padRow);

        auto pauseBtnRow = te::TeStack(c::Orientation::Horizontal, 6);
        m_subWorkbench.analyzePausesBtn = te::TeButton(m_theme, L"分析停顿", m_theme.secondaryStyle, 11.5);
        m_subWorkbench.tightenPausesBtn = te::TeButton(m_theme, L"一键收紧停顿", m_theme.primaryStyle, 11.5);
        m_subWorkbench.tightenPausesBtn.IsEnabled(false);
        pauseBtnRow.Children().Append(m_subWorkbench.analyzePausesBtn);
        pauseBtnRow.Children().Append(m_subWorkbench.tightenPausesBtn);
        pauseStack.Children().Append(pauseBtnRow);

        m_subWorkbench.pauseStatusText = te::TeText(m_theme,
            TrSource(L"10 ms 帧能量与自适应底噪分析（≥0.35 s 停顿，跨 ≤20 ms 轻微杂音），收紧支持一键撤销。"), 10.5, true);
        m_subWorkbench.pauseStatusText.TextWrapping(x::TextWrapping::Wrap);
        pauseStack.Children().Append(m_subWorkbench.pauseStatusText);
        pauseCard.Child(pauseStack);
        panel.Children().Append(pauseCard);

        // Section 2: Compliant tiered speech recognition
        auto speechCard = te::TeCard(m_theme, 6.0, x::Thickness{ 8, 8, 8, 8 });
        auto speechStack = te::TeStack(c::Orientation::Vertical, 6);
        speechStack.Children().Append(MakeSectionTitle(TrSource(L"本机识别建轴")));

        m_subWorkbench.channelCombo = c::ComboBox{};
        m_subWorkbench.channelCombo.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        m_subWorkbench.channelCombo.FontSize(11.5);
        m_subWorkbench.channelCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"Windows 内置离线识别（零捆绑模型）"))));
        m_subWorkbench.channelCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"用户自配兼容转写 API（词级时间戳）"))));
        m_subWorkbench.channelCombo.SelectedIndex(0);
        speechStack.Children().Append(m_subWorkbench.channelCombo);

        auto langRow = c::Grid{};
        langRow.ColumnDefinitions().Append(te::TeColumnStar());
        langRow.ColumnDefinitions().Append(te::TeColumnAuto());
        langRow.ColumnSpacing(6);
        m_subWorkbench.langCombo = c::ComboBox{};
        m_subWorkbench.langCombo.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        m_subWorkbench.langCombo.FontSize(11.5);
        m_subWorkbench.langCombo.Items().Append(winrt::box_value(winrt::hstring(L"zh-CN")));
        m_subWorkbench.langCombo.Items().Append(winrt::box_value(winrt::hstring(L"en-US")));
        m_subWorkbench.langCombo.Items().Append(winrt::box_value(winrt::hstring(L"zh-TW")));
        m_subWorkbench.langCombo.Items().Append(winrt::box_value(winrt::hstring(L"ja-JP")));
        m_subWorkbench.langCombo.SelectedIndex(0);
        m_subWorkbench.transcribeBtn = te::TeButton(m_theme, L"识别生成字幕", m_theme.primaryStyle, 11.5);
        c::Grid::SetColumn(m_subWorkbench.langCombo, 0);
        c::Grid::SetColumn(m_subWorkbench.transcribeBtn, 1);
        langRow.Children().Append(m_subWorkbench.langCombo);
        langRow.Children().Append(m_subWorkbench.transcribeBtn);
        speechStack.Children().Append(langRow);

        m_subWorkbench.filterFillersCheck = c::CheckBox{};
        m_subWorkbench.filterFillersCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"过滤纯填充音（嗯/啊/uh/um），保留数字与版本号"))));
        m_subWorkbench.filterFillersCheck.IsChecked(true);
        m_subWorkbench.filterFillersCheck.FontSize(11.0);
        speechStack.Children().Append(m_subWorkbench.filterFillersCheck);

        // Optional local-only API config box (shown only when API channel is chosen)
        m_subWorkbench.apiConfigBox = te::TeStack(c::Orientation::Vertical, 4);
        m_subWorkbench.apiConfigBox.Visibility(x::Visibility::Collapsed);
        m_subWorkbench.apiUrlBox = c::TextBox{};
        m_subWorkbench.apiUrlBox.PlaceholderText(winrt::hstring(L"https://.../v1/audio/transcriptions"));
        m_subWorkbench.apiUrlBox.FontSize(11.0);
        m_subWorkbench.apiModelBox = c::TextBox{};
        m_subWorkbench.apiModelBox.PlaceholderText(winrt::hstring(TrSource(L"模型名（如 whisper-1）")));
        m_subWorkbench.apiModelBox.FontSize(11.0);
        m_subWorkbench.apiKeyBox = c::PasswordBox{};
        m_subWorkbench.apiKeyBox.PlaceholderText(winrt::hstring(TrSource(L"API 密钥（仅存本机配置，不写入日志/工程）")));
        m_subWorkbench.apiKeyBox.FontSize(11.0);
        m_subWorkbench.saveApiConfigBtn = te::TeButton(m_theme, L"保存本机 API 配置", m_theme.secondaryStyle, 11.0);
        m_subWorkbench.apiConfigBox.Children().Append(m_subWorkbench.apiUrlBox);
        m_subWorkbench.apiConfigBox.Children().Append(m_subWorkbench.apiModelBox);
        m_subWorkbench.apiConfigBox.Children().Append(m_subWorkbench.apiKeyBox);
        m_subWorkbench.apiConfigBox.Children().Append(m_subWorkbench.saveApiConfigBtn);
        speechStack.Children().Append(m_subWorkbench.apiConfigBox);

        m_subWorkbench.openSpeechSettingsBtn = te::TeButton(m_theme, L"打开 Windows 系统语音语言设置", m_theme.ghostStyle, 11.0);
        m_subWorkbench.openSpeechSettingsBtn.Visibility(x::Visibility::Collapsed);
        speechStack.Children().Append(m_subWorkbench.openSpeechSettingsBtn);

        m_subWorkbench.speechStatusText = te::TeText(m_theme,
            TrSource(L"仅使用本机 Windows 语音语言包或用户自配 API，安装包不捆绑第三方语音大模型。"), 10.5, true);
        m_subWorkbench.speechStatusText.TextWrapping(x::TextWrapping::Wrap);
        speechStack.Children().Append(m_subWorkbench.speechStatusText);

        // Background task progress & cancel bar (shown while acoustic analysis or transcription runs)
        m_subWorkbench.subJobBox = te::TeStack(c::Orientation::Vertical, 4);
        m_subWorkbench.subJobBox.Visibility(x::Visibility::Collapsed);
        auto jobHeader = c::Grid{};
        jobHeader.ColumnDefinitions().Append(te::TeColumnStar());
        jobHeader.ColumnDefinitions().Append(te::TeColumnAuto());
        m_subWorkbench.subJobText = te::TeText(m_theme, L"后台处理中...", 10.5, true);
        m_subWorkbench.cancelSubJobBtn = te::TeButton(m_theme, L"取消任务", m_theme.ghostStyle, 10.5);
        c::Grid::SetColumn(m_subWorkbench.subJobText, 0);
        c::Grid::SetColumn(m_subWorkbench.cancelSubJobBtn, 1);
        jobHeader.Children().Append(m_subWorkbench.subJobText);
        jobHeader.Children().Append(m_subWorkbench.cancelSubJobBtn);
        m_subWorkbench.subJobProgress = c::ProgressBar{};
        m_subWorkbench.subJobProgress.IsIndeterminate(true);
        m_subWorkbench.subJobBox.Children().Append(jobHeader);
        m_subWorkbench.subJobBox.Children().Append(m_subWorkbench.subJobProgress);
        speechStack.Children().Append(m_subWorkbench.subJobBox);

        speechCard.Child(speechStack);
        panel.Children().Append(speechCard);

        // Load saved local speech API config into UI (never logged).
        {
            auto cfgRes = LoadAppConfig();
            if (cfgRes.Ok())
            {
                if (cfgRes.value.speechChannel == "api") m_subWorkbench.channelCombo.SelectedIndex(1);
                m_subWorkbench.apiUrlBox.Text(winrt::hstring(mortalsc::Utf8ToWide(cfgRes.value.speechApiEndpoint)));
                m_subWorkbench.apiModelBox.Text(winrt::hstring(mortalsc::Utf8ToWide(
                    cfgRes.value.speechApiModel.empty() ? std::string("whisper-1") : cfgRes.value.speechApiModel)));
                m_subWorkbench.apiKeyBox.Password(winrt::hstring(mortalsc::Utf8ToWide(cfgRes.value.speechApiKey)));
                m_subWorkbench.apiConfigBox.Visibility(
                    m_subWorkbench.channelCombo.SelectedIndex() == 1 ? x::Visibility::Visible : x::Visibility::Collapsed);
            }
        }

        // Section 3: SRT import/export + sentence-by-sentence proofreading list
        auto srtCard = te::TeCard(m_theme, 6.0, x::Thickness{ 8, 8, 8, 8 });
        auto srtStack = te::TeStack(c::Orientation::Vertical, 6);
        srtStack.Children().Append(MakeSectionTitle(TrSource(L"逐句双语校对与 SRT")));

        auto srtRow = te::TeStack(c::Orientation::Horizontal, 4);
        m_subWorkbench.srtSlotCombo = c::ComboBox{};
        m_subWorkbench.srtSlotCombo.FontSize(11.0);
        m_subWorkbench.srtSlotCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"双语"))));
        m_subWorkbench.srtSlotCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"主语"))));
        m_subWorkbench.srtSlotCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"副语"))));
        m_subWorkbench.srtSlotCombo.SelectedIndex(0);
        m_subWorkbench.importSrtBtn = te::TeButton(m_theme, L"导入 SRT", m_theme.secondaryStyle, 11.0);
        m_subWorkbench.exportSrtBtn = te::TeButton(m_theme, L"导出 SRT", m_theme.ghostStyle, 11.0);
        srtRow.Children().Append(m_subWorkbench.srtSlotCombo);
        srtRow.Children().Append(m_subWorkbench.importSrtBtn);
        srtRow.Children().Append(m_subWorkbench.exportSrtBtn);
        srtStack.Children().Append(srtRow);

        auto cueHeader = c::Grid{};
        cueHeader.ColumnDefinitions().Append(te::TeColumnStar());
        cueHeader.ColumnDefinitions().Append(te::TeColumnAuto());
        m_subWorkbench.cueCountText = te::TeText(m_theme, L"共 0 条字幕", 11.0, true);
        m_subWorkbench.addCueBtn = te::TeButton(m_theme, L"+ 新增字幕", m_theme.secondaryStyle, 11.0);
        c::Grid::SetColumn(m_subWorkbench.cueCountText, 0);
        c::Grid::SetColumn(m_subWorkbench.addCueBtn, 1);
        cueHeader.Children().Append(m_subWorkbench.cueCountText);
        cueHeader.Children().Append(m_subWorkbench.addCueBtn);
        srtStack.Children().Append(cueHeader);

        m_subWorkbench.cueList = te::TeStack(c::Orientation::Vertical, 6);
        srtStack.Children().Append(m_subWorkbench.cueList);
        srtCard.Child(srtStack);
        panel.Children().Append(srtCard);

        m_subWorkbench.subScroll = c::ScrollViewer{};
        m_subWorkbench.subScroll.Content(panel);
        m_subWorkbench.subScroll.VerticalScrollBarVisibility(c::ScrollBarVisibility::Auto);
        m_subWorkbench.subScroll.HorizontalScrollBarVisibility(c::ScrollBarVisibility::Disabled);
        m_subWorkbench.subScroll.Visibility(x::Visibility::Collapsed);
        c::Grid::SetRow(m_subWorkbench.subScroll, 2);
        binLayout.Children().Append(m_subWorkbench.subScroll);
        // v0.15: third tab content (智能助手), collapsed until selected.
        BuildAssistantPane(binLayout);

        // Event wiring
        m_subWorkbench.tabMediaBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            if (auto self = weak.lock(); self && alive->alive.load()) self->SwitchLeftPaneTab(0);
        });
        m_subWorkbench.tabSubBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            if (auto self = weak.lock(); self && alive->alive.load()) self->SwitchLeftPaneTab(1);
        });
        m_subWorkbench.tabAiBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            if (auto self = weak.lock(); self && alive->alive.load()) self->SwitchLeftPaneTab(2);
        });
        m_subWorkbench.analyzePausesBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            if (auto self = weak.lock(); self && alive->alive.load()) self->AnalyzeTimelinePausesUi();
        });
        m_subWorkbench.tightenPausesBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            if (auto self = weak.lock(); self && alive->alive.load()) self->TightenTimelinePausesUi();
        });
        m_subWorkbench.channelCombo.SelectionChanged([weak, alive](te::wf::IInspectable const&, c::SelectionChangedEventArgs const&) {
            auto self = weak.lock();
            if (!self || !alive->alive.load()) return;
            const bool isApi = (self->m_subWorkbench.channelCombo.SelectedIndex() == 1);
            self->m_subWorkbench.apiConfigBox.Visibility(isApi ? x::Visibility::Visible : x::Visibility::Collapsed);
        });
        m_subWorkbench.saveApiConfigBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            auto self = weak.lock();
            if (!self || !alive->alive.load()) return;
            auto cfgRes = LoadAppConfig();
            AppConfig cfg = cfgRes.Ok() ? cfgRes.value : MakeDefaultAppConfig();
            cfg.speechChannel = (self->m_subWorkbench.channelCombo.SelectedIndex() == 1) ? "api" : "windows";
            cfg.speechApiEnabled = (cfg.speechChannel == "api");
            cfg.speechApiEndpoint = mortalsc::WideToUtf8(self->m_subWorkbench.apiUrlBox.Text());
            cfg.speechApiModel = mortalsc::WideToUtf8(self->m_subWorkbench.apiModelBox.Text());
            if (cfg.speechApiModel.empty()) cfg.speechApiModel = "whisper-1";
            cfg.speechApiKey = mortalsc::WideToUtf8(self->m_subWorkbench.apiKeyBox.Password());
            ErrorInfo err = SaveAppConfig(cfg);
            const std::wstring okMsg = cfg.speechApiKey.empty()
                ? TrSource(L"已更新本机配置并清除已保存的 API 密钥。")
                : TrSource(L"已通过当前用户 Windows DPAPI 加密保存 API 配置（不明文落盘，不写入工程或日志）。");
            self->m_subWorkbench.speechStatusText.Text(winrt::hstring(
                err.Ok() ? okMsg : (TrSource(L"保存配置失败：") + mortalsc::Utf8ToWide(err.message))));
        });
        m_subWorkbench.cancelSubJobBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            if (auto self = weak.lock(); self && alive->alive.load())
            {
                self->CancelSubtitleBackgroundJob(false);
                self->SetStatus(TrS("正在取消后台分析/识别任务..."));
            }
        });
        m_subWorkbench.openSpeechSettingsBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            (void)weak; (void)alive;
            OpenWindowsSpeechLanguageSettings();
        });
        m_subWorkbench.transcribeBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            if (auto self = weak.lock(); self && alive->alive.load()) self->RunSpeechTranscribeUi();
        });
        m_subWorkbench.importSrtBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || !self->m_timeline) return;
            std::string path;
            if (!te_sub::PickSrtOpenFileUtf8(self->m_hwnd, path)) return;
            const int slotIdx = self->m_subWorkbench.srtSlotCombo.SelectedIndex();
            const SrtLanguageSlot slot = (slotIdx == 1) ? SrtLanguageSlot::Primary
                                       : (slotIdx == 2) ? SrtLanguageSlot::Secondary
                                                        : SrtLanguageSlot::Bilingual;
            auto res = ImportSrtIntoTimeline(*self->m_timeline, path, slot);
            if (!res.Ok()) { self->SetStatus(TrS("导入 SRT 失败：") + res.error.message); return; }
            self->CommitTimelineEdit(std::move(res.value), TrS("已导入 SRT 字幕"));
        });
        m_subWorkbench.exportSrtBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || !self->m_timeline) return;
            std::string path;
            if (!te_sub::PickSrtSaveFileUtf8(self->m_hwnd, L"subtitles.srt", path)) return;
            const int slotIdx = self->m_subWorkbench.srtSlotCombo.SelectedIndex();
            SrtSerializeOptions opts{};
            opts.slot = (slotIdx == 1) ? SrtLanguageSlot::Primary
                      : (slotIdx == 2) ? SrtLanguageSlot::Secondary
                                       : SrtLanguageSlot::Bilingual;
            ErrorInfo err = ExportSrtFile(self->m_timeline->subtitles.cues, path, opts);
            self->SetStatus(err.Ok() ? (TrS("已导出 SRT：") + path) : (TrS("导出 SRT 失败：") + err.message));
        });
        m_subWorkbench.addCueBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || !self->m_timeline) return;
            const int64_t total = self->m_timeline->Duration100ns();
            if (total < kSubtitleMinCueDuration100ns) return;
            int64_t start = std::clamp<int64_t>(self->m_playhead100ns, 0, std::max<int64_t>(0, total - kSubtitleMinCueDuration100ns));
            // Find first non-overlapping slot from playhead onward.
            for (const auto& c : self->m_timeline->subtitles.cues)
            {
                if (start < c.end100ns && start + 2 * te::kTeSec > c.start100ns)
                {
                    start = c.end100ns;
                }
            }
            const int64_t end = std::min(total, start + 2 * te::kTeSec);
            if (end - start < kSubtitleMinCueDuration100ns)
            {
                self->SetStatus(TrS("当前时间位置无足够空位插入新字幕"));
                return;
            }
            SubtitleCue cue{};
            cue.start100ns = start;
            cue.end100ns = end;
            cue.primaryText = TrS("新字幕内容");
            auto res = AddTimelineSubtitleCue(*self->m_timeline, std::move(cue));
            if (!res.Ok()) { self->SetStatus(TrS("新增字幕失败：") + res.error.message); return; }
            std::string createdId;
            if (!res.value.subtitles.cues.empty())
            {
                for (const auto& c : res.value.subtitles.cues)
                {
                    if (c.start100ns == start) { createdId = c.id; break; }
                }
            }
            self->CommitTimelineEdit(std::move(res.value), TrS("已新增字幕"));
            if (!createdId.empty()) self->SelectSubtitleCue(createdId, false);
        });
    }

    inline void TimelineEditorWindow::SetSubtitleJobBusy(bool busy, const std::wstring& label)
    {
        if (m_subWorkbench.analyzePausesBtn) m_subWorkbench.analyzePausesBtn.IsEnabled(!busy);
        if (m_subWorkbench.transcribeBtn) m_subWorkbench.transcribeBtn.IsEnabled(!busy);
        if (m_subWorkbench.tightenPausesBtn)
        {
            m_subWorkbench.tightenPausesBtn.IsEnabled(!busy && !m_lastPausePlan.cuts.empty());
        }
        if (m_subWorkbench.subJobBox)
        {
            m_subWorkbench.subJobBox.Visibility(busy ? te::xaml::Visibility::Visible : te::xaml::Visibility::Collapsed);
        }
        if (m_subWorkbench.subJobText && !label.empty())
        {
            m_subWorkbench.subJobText.Text(winrt::hstring(label));
        }
    }

    inline void TimelineEditorWindow::CancelSubtitleBackgroundJob(bool waitBounded)
    {
        if (m_subBgJob)
        {
            m_subBgJob->cancel.store(true);
            if (waitBounded)
            {
                for (int i = 0; i < 150 && !m_subBgJob->done.load(); ++i)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            }
        }
        if (waitBounded && m_subBgThread.joinable() && m_subBgThread.get_id() != std::this_thread::get_id())
        {
            if (!m_subBgJob || m_subBgJob->done.load()) m_subBgThread.join();
            else m_subBgThread.detach();
            m_subBgRunning.store(false);
            m_subBgJob.reset();
        }
    }

    inline AudioExtractTrackScope TimelineEditorWindow::SelectedSubtitleAudioScope() const
    {
        if (!m_subWorkbench.audioScopeCombo) return AudioExtractTrackScope::AutoPreferMic;
        switch (m_subWorkbench.audioScopeCombo.SelectedIndex())
        {
            case 1: return AudioExtractTrackScope::MicrophoneOnly;
            case 2: return AudioExtractTrackScope::SystemAudioOnly;
            case 3: return AudioExtractTrackScope::MixedTimeline;
            default: return AudioExtractTrackScope::AutoPreferMic;
        }
    }

    inline void TimelineEditorWindow::InvalidateStalePausePlanIfNeeded()
    {
        if (!m_timeline) return;
        const uint64_t curFp = ComputeTimelineAudioTopologyFingerprint(*m_timeline);
        const bool reportStale = (m_lastPauseReport.timelineFingerprint != 0 && m_lastPauseReport.timelineFingerprint != curFp);
        const bool planStale = (m_lastPausePlan.timelineFingerprint != 0 && m_lastPausePlan.timelineFingerprint != curFp);
        if (!reportStale && !planStale) return;

        m_lastPauseReport = AcousticPauseReport{};
        m_lastPausePlan = PauseTightenPlan{};
        m_timelineCtl.SetDetectedPauses({});
        if (m_subWorkbench.tightenPausesBtn) m_subWorkbench.tightenPausesBtn.IsEnabled(false);
        if (m_subWorkbench.pauseStatusText)
        {
            m_subWorkbench.pauseStatusText.Text(TrSource(L"时间线已修改，之前的停顿分析结果已失效，请重新点击「分析停顿」。"));
        }
    }

    inline void TimelineEditorWindow::AnalyzeTimelinePausesUi()
    {
        if (!m_timeline || m_subBgRunning.load()) return;
        CommitSubtitleLive();
        if (m_subBgThread.joinable()) m_subBgThread.join();

        AcousticPauseConfig cfg{};
        const int padIdx = m_subWorkbench.padFramesCombo ? m_subWorkbench.padFramesCombo.SelectedIndex() : 1;
        cfg.keepFramesPerSide = static_cast<uint32_t>(std::clamp(padIdx + 2, 2, 4));
        if (const EditMediaSource* p = m_timeline->PrimaryScreenSource(); p && p->fps >= 1.0 && p->fps <= 240.0)
        {
            cfg.referenceFps = p->fps;
        }
        const AudioExtractTrackScope scope = SelectedSubtitleAudioScope();

        auto job = std::make_shared<SubtitleBgJobState>();
        m_subBgJob = job;
        m_subBgRunning.store(true);
        SetSubtitleJobBusy(true, TrSource(L"正在后台分析 10 ms 声学停顿..."));
        if (m_subWorkbench.pauseStatusText)
        {
            m_subWorkbench.pauseStatusText.Text(TrSource(L"正在后台提取音频并分析声学停顿，可随时点击「取消任务」..."));
        }

        auto tlCopy = m_timeline;
        const uint64_t analyzedFp = ComputeTimelineAudioTopologyFingerprint(*tlCopy);
        const std::string pkgDir = m_packageDirUtf8;
        auto weak = weak_from_this();
        auto alive = m_alive;
        auto dq = m_dq;

        m_subBgThread = std::thread([weak, alive, dq, job, tlCopy, analyzedFp, pkgDir, scope, cfg]()
        {
            auto repRes = AnalyzeTimelineAcousticPauses(
                pkgDir, *tlCopy, scope, cfg, nullptr, &job->cancel);
            PauseTightenPlan plan{};
            if (repRes.Ok())
            {
                auto planRes = PlanPauseTightenCuts(repRes.value, cfg);
                if (planRes.Ok()) plan = std::move(planRes.value);
            }
            job->done.store(true);

            auto sharedRep = std::make_shared<Result<AcousticPauseReport>>(std::move(repRes));
            auto sharedPlan = std::make_shared<PauseTightenPlan>(std::move(plan));
            dq.TryEnqueue([weak, alive, job, analyzedFp, sharedRep, sharedPlan]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closingStarted) return;
                self->m_subBgRunning.store(false);
                if (job->cancel.load() || (!sharedRep->Ok() && sharedRep->error.code == ErrorCode::Cancelled))
                {
                    self->SetSubtitleJobBusy(false);
                    if (self->m_subWorkbench.pauseStatusText)
                    {
                        self->m_subWorkbench.pauseStatusText.Text(TrSource(L"已取消声学停顿分析。"));
                    }
                    self->SetStatus(TrS("已取消声学停顿分析"));
                    return;
                }
                if (!sharedRep->Ok())
                {
                    self->SetSubtitleJobBusy(false);
                    if (self->m_subWorkbench.pauseStatusText)
                    {
                        self->m_subWorkbench.pauseStatusText.Text(winrt::hstring(
                            TrSource(L"停顿分析失败：") + mortalsc::Utf8ToWide(sharedRep->error.message)));
                    }
                    self->SetStatus(TrS("停顿分析失败"));
                    return;
                }
                // Discard stale pause plan if the main timeline changed while analysis ran in background (P2-1).
                if (!self->m_timeline || ComputeTimelineAudioTopologyFingerprint(*self->m_timeline) != analyzedFp)
                {
                    self->m_lastPauseReport = AcousticPauseReport{};
                    self->m_lastPausePlan = PauseTightenPlan{};
                    self->m_timelineCtl.SetDetectedPauses({});
                    self->SetSubtitleJobBusy(false);
                    if (self->m_subWorkbench.pauseStatusText)
                    {
                        self->m_subWorkbench.pauseStatusText.Text(TrSource(L"后台分析期间时间线已变更，旧停顿计划已丢弃，请重新点击「分析停顿」。"));
                    }
                    self->SetStatus(TrS("停顿分析结果已过期，请重新分析"));
                    return;
                }
                self->m_lastPauseReport = std::move(sharedRep->value);
                self->m_lastPausePlan = std::move(*sharedPlan);
                self->m_timelineCtl.SetDetectedPauses(self->m_lastPauseReport.pauses);
                if (self->m_subWorkbench.pauseStatusText)
                {
                    self->m_subWorkbench.pauseStatusText.Text(winrt::hstring(
                        te_sub::FormatPauseSummaryText(self->m_lastPauseReport, self->m_lastPausePlan)));
                }
                self->SetSubtitleJobBusy(false);
                self->SetStatus(TrS("已完成声学停顿分析"));
            });
        });
    }

    inline void TimelineEditorWindow::TightenTimelinePausesUi()
    {
        if (!m_timeline || m_lastPausePlan.cuts.empty() || m_subBgRunning.load()) return;
        if (m_lastPausePlan.timelineFingerprint != 0 &&
            ComputeTimelineAudioTopologyFingerprint(*m_timeline) != m_lastPausePlan.timelineFingerprint)
        {
            InvalidateStalePausePlanIfNeeded();
            SetStatus(TrS("时间线已变更，请重新分析停顿后再收紧"));
            return;
        }
        auto res = ApplyPauseTightenToTimelineDetailed(*m_timeline, m_lastPausePlan);
        if (!res.Ok())
        {
            if (m_subWorkbench.pauseStatusText)
            {
                m_subWorkbench.pauseStatusText.Text(winrt::hstring(TrSource(L"收紧停顿失败：") + mortalsc::Utf8ToWide(res.error.message)));
            }
            SetStatus(TrS("收紧停顿失败：") + res.error.message);
            return;
        }
        const size_t appliedCuts = res.value.appliedCuts;
        const size_t skippedCuts = res.value.skippedCuts + m_lastPausePlan.skippedFullSpanCount;
        const double savedSec = static_cast<double>(res.value.actualRemoved100ns) / 1e7;
        m_lastPausePlan = PauseTightenPlan{};
        m_lastPauseReport = AcousticPauseReport{};
        m_timelineCtl.SetDetectedPauses({});
        if (m_subWorkbench.tightenPausesBtn) m_subWorkbench.tightenPausesBtn.IsEnabled(false);

        if (appliedCuts == 0)
        {
            const std::wstring msg = TrSource(L"未删除任何停顿（全部停顿因最短时长保护被跳过，时间线未更改）。");
            if (m_subWorkbench.pauseStatusText) m_subWorkbench.pauseStatusText.Text(msg);
            SetStatus(TrS("停顿收紧已跳过（无有效可删区间）"));
            return;
        }
        char msg[200]{};
        if (skippedCuts > 0)
        {
            std::snprintf(msg, sizeof(msg), TrS("已一键收紧 %zu 处停顿（跳过 %zu 处，实际节省 %.2f s，可 Ctrl+Z 撤销）").c_str(),
                appliedCuts, skippedCuts, savedSec);
        }
        else
        {
            std::snprintf(msg, sizeof(msg), TrS("已一键收紧 %zu 处停顿（实际节省 %.2f s，可 Ctrl+Z 撤销）").c_str(),
                appliedCuts, savedSec);
        }
        if (m_subWorkbench.pauseStatusText)
        {
            m_subWorkbench.pauseStatusText.Text(winrt::hstring(mortalsc::Utf8ToWide(msg)));
        }
        CommitTimelineEdit(std::move(res.value.timeline), msg);
    }

    inline void TimelineEditorWindow::StartSpeechTranscribeWorker(SpeechTranscribeOptions opts, bool appendMode)
    {
        if (!m_timeline || m_subBgRunning.load()) return;
        CommitSubtitleLive();
        if (m_subBgThread.joinable()) m_subBgThread.join();

        auto job = std::make_shared<SubtitleBgJobState>();
        m_subBgJob = job;
        m_subBgRunning.store(true);
        SetSubtitleJobBusy(true,
            opts.channel == SpeechRecognitionChannel::ExternalCompatibleApi
                ? TrSource(L"正在后台调用兼容 API 转写...")
                : TrSource(L"正在后台运行 Windows 离线语音识别..."));
        if (m_subWorkbench.speechStatusText)
        {
            m_subWorkbench.speechStatusText.Text(TrSource(L"正在后台提取音频并识别字幕，可随时点击「取消任务」..."));
        }

        auto tlCopy = m_timeline;
        const std::string pkgDir = m_packageDirUtf8;
        auto weak = weak_from_this();
        auto alive = m_alive;
        auto dq = m_dq;

        m_subBgThread = std::thread([weak, alive, dq, job, tlCopy, pkgDir, opts, appendMode]()
        {
            SpeechTranscribeResult tr = TranscribeTimelineToSubtitles(
                pkgDir, *tlCopy, opts, nullptr, nullptr, &job->cancel);
            job->done.store(true);

            auto sharedTr = std::make_shared<SpeechTranscribeResult>(std::move(tr));
            dq.TryEnqueue([weak, alive, job, sharedTr, appendMode]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closingStarted) return;
                self->m_subBgRunning.store(false);
                self->SetSubtitleJobBusy(false);

                if (job->cancel.load() || (!sharedTr->success && sharedTr->error.code == ErrorCode::Cancelled))
                {
                    if (self->m_subWorkbench.speechStatusText)
                    {
                        self->m_subWorkbench.speechStatusText.Text(TrSource(L"已取消语音识别任务。"));
                    }
                    self->SetStatus(TrS("已取消语音识别"));
                    return;
                }
                if (!sharedTr->success)
                {
                    if (self->m_subWorkbench.openSpeechSettingsBtn)
                    {
                        self->m_subWorkbench.openSpeechSettingsBtn.Visibility(
                            sharedTr->missingLanguagePack ? te::xaml::Visibility::Visible : te::xaml::Visibility::Collapsed);
                    }
                    if (self->m_subWorkbench.speechStatusText)
                    {
                        self->m_subWorkbench.speechStatusText.Text(winrt::hstring(
                            mortalsc::Utf8ToWide(sharedTr->error.message)));
                    }
                    self->SetStatus(TrS("语音识别未完成"));
                    return;
                }
                if (self->m_subWorkbench.openSpeechSettingsBtn)
                {
                    self->m_subWorkbench.openSpeechSettingsBtn.Visibility(te::xaml::Visibility::Collapsed);
                }
                if (!self->m_timeline) return;

                Result<EditTimeline> updated = Result<EditTimeline>::Success(*self->m_timeline);
                if (appendMode && !self->m_timeline->subtitles.cues.empty())
                {
                    EditTimeline merged = *self->m_timeline;
                    for (const auto& c : sharedTr->cues)
                    {
                        auto r = AddTimelineSubtitleCue(merged, c);
                        if (r.Ok()) merged = std::move(r.value);
                    }
                    updated = Result<EditTimeline>::Success(std::move(merged));
                }
                else
                {
                    updated = ReplaceTimelineSubtitleCues(*self->m_timeline, sharedTr->cues);
                }
                if (!updated.Ok())
                {
                    self->SetStatus(TrS("写入识别字幕失败：") + updated.error.message);
                    return;
                }
                char msg[192]{};
                std::snprintf(msg, sizeof(msg), TrS("识别完成：%s后共 %zu 条字幕（已过滤 %zu 处填充音，可 Ctrl+Z 撤销）").c_str(),
                    (appendMode ? TrS("追加") : TrS("更新")).c_str(),
                    updated.value.subtitles.cues.size(),
                    sharedTr->removedFillerCount);
                if (self->m_subWorkbench.speechStatusText)
                {
                    self->m_subWorkbench.speechStatusText.Text(winrt::hstring(mortalsc::Utf8ToWide(msg)));
                }
                self->CommitTimelineEdit(std::move(updated.value), msg);
            });
        });
    }

    inline void TimelineEditorWindow::RunSpeechTranscribeUi()
    {
        if (!m_timeline || m_subBgRunning.load()) return;
        SpeechTranscribeOptions opts{};
        const bool isApi = m_subWorkbench.channelCombo && (m_subWorkbench.channelCombo.SelectedIndex() == 1);
        opts.channel = isApi ? SpeechRecognitionChannel::ExternalCompatibleApi : SpeechRecognitionChannel::WindowsOffline;
        if (m_subWorkbench.langCombo && m_subWorkbench.langCombo.SelectedItem())
        {
            opts.languageTag = mortalsc::WideToUtf8(winrt::unbox_value<winrt::hstring>(m_subWorkbench.langCombo.SelectedItem()));
        }
        opts.filterFillers = !m_subWorkbench.filterFillersCheck || (m_subWorkbench.filterFillersCheck.IsChecked() && m_subWorkbench.filterFillersCheck.IsChecked().Value());
        opts.audioScope = SelectedSubtitleAudioScope();
        if (isApi)
        {
            opts.apiConfig.enabled = true;
            opts.apiConfig.endpointUrl = mortalsc::WideToUtf8(m_subWorkbench.apiUrlBox.Text());
            opts.apiConfig.model = mortalsc::WideToUtf8(m_subWorkbench.apiModelBox.Text());
            if (opts.apiConfig.model.empty()) opts.apiConfig.model = "whisper-1";
            opts.apiConfig.apiKey = mortalsc::WideToUtf8(m_subWorkbench.apiKeyBox.Password());
            ErrorInfo apiErr = ValidateSpeechApiConfig(opts.apiConfig);
            if (!apiErr.Ok())
            {
                m_subWorkbench.speechStatusText.Text(winrt::hstring(mortalsc::Utf8ToWide(
                    RedactSecretsInText(apiErr.message, opts.apiConfig.apiKey))));
                return;
            }
            // Explicit user confirmation before uploading extracted audio to a third-party endpoint.
            const std::wstring safeTarget = mortalsc::Utf8ToWide(SanitizeEndpointForDisplay(opts.apiConfig.endpointUrl));
            const std::wstring prompt =
                TrSource(L"即将从当前工程提取人声音频并上传至外部转写服务：\n\n") + safeTarget +
                TrSource(L"\n\n音频数据将发送至上述服务端点（密钥不会写入工程或日志）。是否确认继续？");
            if (MessageBoxW(m_hwnd, prompt.c_str(), TrSource(L"确认上传音频至外部转写 API").c_str(), MB_YESNO | MB_ICONWARNING) != IDYES)
            {
                SetStatus(TrS("已取消外部 API 语音识别"));
                return;
            }
        }

        bool appendMode = false;
        if (!m_timeline->subtitles.cues.empty())
        {
            wchar_t confirmBuf[256]{};
            const std::wstring confirmMsg = TrSource(L"当前时间线已有 %zu 条字幕。\n\n") + TrSource(L"• 点击「是」：替换现有字幕（支持 Ctrl+Z 撤销）\n") +
                TrSource(L"• 点击「否」：保留现有字幕并追加不重叠的新字幕\n") + TrSource(L"• 点击「取消」：中止本次识别");
            swprintf_s(confirmBuf, confirmMsg.c_str(), m_timeline->subtitles.cues.size());
            const int choice = MessageBoxW(m_hwnd, confirmBuf, TrSource(L"覆盖或追加字幕").c_str(), MB_YESNOCANCEL | MB_ICONQUESTION);
            if (choice == IDCANCEL)
            {
                SetStatus(TrS("已取消语音识别"));
                return;
            }
            appendMode = (choice == IDNO);
        }

        StartSpeechTranscribeWorker(std::move(opts), appendMode);
    }

    inline void TimelineEditorWindow::UpdateSubtitleWorkbench()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        if (!m_subWorkbench.cueList || !m_timeline) return;
        const auto& cues = m_timeline->subtitles.cues;
        if (m_subWorkbench.cueCountText)
        {
            wchar_t buf[64]{};
            swprintf_s(buf, TrSource(L"共 %zu 条字幕").c_str(), cues.size());
            m_subWorkbench.cueCountText.Text(winrt::hstring(buf));
        }

        m_subWorkbench.cueList.Children().Clear();
        auto weak = weak_from_this();
        auto alive = m_alive;

        for (size_t i = 0; i < cues.size(); ++i)
        {
            const SubtitleCue& cue = cues[i];
            const SubtitleCueDiagnostic diag = AnalyzeSubtitleCueDiagnostic(cue);
            const bool selected = (cue.id == m_subSelId);

            auto card = te::TeCard(m_theme, 6.0, x::Thickness{ 8, 6, 8, 6 });
            if (selected) card.BorderBrush(m_theme.cyan);

            auto stack = te::TeStack(c::Orientation::Vertical, 4);

            auto topRow = c::Grid{};
            topRow.ColumnDefinitions().Append(te::TeColumnStar());
            topRow.ColumnDefinitions().Append(te::TeColumnAuto());
            auto timeBtn = te::TeButton(m_theme,
                (cue.locked ? L"🔒 #" : L"#") + std::to_wstring(i + 1) + L" " + te_detail::SpanText(cue.start100ns, cue.end100ns),
                m_theme.ghostStyle, 10.5);
            timeBtn.Padding(x::Thickness{ 4, 1, 4, 1 });
            c::Grid::SetColumn(timeBtn, 0);
            topRow.Children().Append(timeBtn);

            auto actRow = te::TeStack(c::Orientation::Horizontal, 3);
            {
                auto lockBtn = te::TeButton(m_theme, cue.locked ? L"解锁" : L"锁", m_theme.ghostStyle, 10.0);
                lockBtn.Padding(x::Thickness{ 5, 1, 5, 1 });
                c::ToolTipService::SetToolTip(lockBtn, winrt::box_value(winrt::hstring(
                    cue.locked ? TrSource(L"点击解锁该字幕以允许编辑或删除") : TrSource(L"锁定该字幕以防止误编辑、删除或批量覆盖"))));
                std::string cid = cue.id;
                bool nextLocked = !cue.locked;
                lockBtn.Click([weak, alive, cid, nextLocked](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
                    auto self = weak.lock();
                    if (!self || !alive->alive.load() || !self->m_timeline) return;
                    auto r = SetTimelineSubtitleCueLocked(*self->m_timeline, cid, nextLocked);
                    if (r.Ok()) self->CommitTimelineEdit(std::move(r.value), nextLocked ? TrS("已锁定字幕") : TrS("已解锁字幕"));
                    else self->SetStatus(r.error.message);
                });
                actRow.Children().Append(lockBtn);
            }
            if (diag.canSemanticSplit)
            {
                auto splitBtn = te::TeButton(m_theme, L"拆分", m_theme.ghostStyle, 10.0);
                splitBtn.Padding(x::Thickness{ 5, 1, 5, 1 });
                std::string cid = cue.id;
                splitBtn.Click([weak, alive, cid](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
                    auto self = weak.lock();
                    if (!self || !alive->alive.load() || !self->m_timeline) return;
                    auto r = SplitTimelineSubtitleCue(*self->m_timeline, cid);
                    if (r.Ok()) self->CommitTimelineEdit(std::move(r.value), TrS("已语义拆分字幕"));
                    else self->SetStatus(TrS("拆分字幕失败：") + r.error.message);
                });
                actRow.Children().Append(splitBtn);
            }
            {
                auto snapBtn = te::TeButton(m_theme, L"贴边", m_theme.ghostStyle, 10.0);
                snapBtn.Padding(x::Thickness{ 5, 1, 5, 1 });
                c::ToolTipService::SetToolTip(snapBtn, winrt::box_value(winrt::hstring(TrSource(L"对齐到最近静音边缘"))));
                std::string cid = cue.id;
                snapBtn.Click([weak, alive, cid](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
                    auto self = weak.lock();
                    if (!self || !alive->alive.load() || !self->m_timeline) return;
                    if (self->m_lastPauseReport.pauses.empty())
                    {
                        self->AnalyzeTimelinePausesUi();
                        self->SetStatus(TrS("正在后台分析停顿，分析完成后请再次点击「贴边」"));
                        return;
                    }
                    auto r = SnapTimelineSubtitleCueToSilence(*self->m_timeline, cid, self->m_lastPauseReport.pauses,
                        self->m_lastPauseReport.padEachSide100ns > 0 ? self->m_lastPauseReport.padEachSide100ns : 100LL * 10'000LL);
                    if (r.Ok()) self->CommitTimelineEdit(std::move(r.value), TrS("已贴齐静音边缘"));
                    else self->SetStatus(TrS("贴齐静音失败：") + r.error.message);
                });
                actRow.Children().Append(snapBtn);
            }
            {
                auto delBtn = te::TeButton(m_theme, L"删", m_theme.ghostStyle, 10.0);
                delBtn.Padding(x::Thickness{ 5, 1, 5, 1 });
                std::string cid = cue.id;
                delBtn.Click([weak, alive, cid](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
                    auto self = weak.lock();
                    if (!self || !alive->alive.load() || !self->m_timeline) return;
                    auto r = RemoveTimelineSubtitleCue(*self->m_timeline, cid);
                    if (r.Ok())
                    {
                        if (self->m_subSelId == cid) self->m_subSelId.clear();
                        self->CommitTimelineEdit(std::move(r.value), TrS("已删除字幕"));
                    }
                    else
                    {
                        self->SetStatus(TrS("删除字幕失败：") + r.error.message);
                    }
                });
                actRow.Children().Append(delBtn);
            }
            c::Grid::SetColumn(actRow, 1);
            topRow.Children().Append(actRow);
            stack.Children().Append(topRow);

            std::string cidClick = cue.id;
            timeBtn.Click([weak, alive, cidClick](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
                auto self = weak.lock();
                if (!self || !alive->alive.load()) return;
                self->SelectSubtitleCue(cidClick, true);
            });

            if (diag.overlongPrimary || diag.overlongSecondary || diag.abnormalPunctuation)
            {
                auto warnText = te::TeTextBrush(m_theme, L"⚠ " + mortalsc::Utf8ToWide(diag.message), 10.0, m_theme.amber);
                warnText.TextWrapping(x::TextWrapping::Wrap);
                stack.Children().Append(warnText);
            }

            auto pBox = c::TextBox{};
            pBox.FontSize(11.5);
            pBox.PlaceholderText(winrt::hstring(TrSource(L"主字幕")));
            pBox.Text(winrt::hstring(mortalsc::Utf8ToWide(cue.primaryText)));
            pBox.IsReadOnly(cue.locked);
            auto sBox = c::TextBox{};
            sBox.FontSize(11.0);
            sBox.PlaceholderText(winrt::hstring(TrSource(L"第二语言副字幕（可选）")));
            sBox.Text(winrt::hstring(mortalsc::Utf8ToWide(cue.secondaryText)));
            sBox.IsReadOnly(cue.locked);

            std::string cidEdit = cue.id;
            auto commitCueText = [weak, alive, cidEdit, pBox, sBox]() {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || !self->m_timeline) return;
                const SubtitleCue* cur = self->m_timeline->subtitles.FindCue(cidEdit);
                if (!cur) return;
                SubtitleCue updated = *cur;
                updated.primaryText = mortalsc::WideToUtf8(pBox.Text());
                updated.secondaryText = mortalsc::WideToUtf8(sBox.Text());
                if (updated.primaryText == cur->primaryText && updated.secondaryText == cur->secondaryText) return;
                auto r = UpdateTimelineSubtitleCue(*self->m_timeline, updated);
                if (r.Ok()) self->CommitTimelineEdit(std::move(r.value), TrS("已校对字幕文本"));
                else self->SetStatus(TrS("更新字幕失败：") + r.error.message);
            };
            pBox.LostFocus([commitCueText](te::wf::IInspectable const&, x::RoutedEventArgs const&) { commitCueText(); });
            sBox.LostFocus([commitCueText](te::wf::IInspectable const&, x::RoutedEventArgs const&) { commitCueText(); });

            stack.Children().Append(pBox);
            stack.Children().Append(sBox);
            card.Child(stack);
            m_subWorkbench.cueList.Children().Append(card);
        }
    }

    inline void TimelineEditorWindow::BuildSubtitleInspector(te::ctl::StackPanel const& body)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto weak = weak_from_this();
        auto alive = m_alive;

        m_subUi.section = te::TeStack(c::Orientation::Vertical, 6);
        m_subUi.section.Children().Append(MakeSectionTitle(TrSource(L"字幕样式 (v0.13)")));

        m_subUi.enabledCheck = c::CheckBox{};
        m_subUi.enabledCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"显示字幕轨道"))));
        m_subUi.enabledCheck.FontSize(11.5);
        m_subUi.section.Children().Append(m_subUi.enabledCheck);

        m_subUi.bilingualCombo = c::ComboBox{};
        m_subUi.bilingualCombo.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        m_subUi.bilingualCombo.FontSize(11.5);
        m_subUi.bilingualCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"仅主字幕"))));
        m_subUi.bilingualCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"仅副字幕"))));
        m_subUi.bilingualCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"中英双语上下排版"))));
        m_subUi.section.Children().Append(m_subUi.bilingualCombo);

        auto visRow = te::TeStack(c::Orientation::Horizontal, 8);
        m_subUi.showPrimaryCheck = c::CheckBox{};
        m_subUi.showPrimaryCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"主语"))));
        m_subUi.showPrimaryCheck.FontSize(11.0);
        m_subUi.showSecondaryCheck = c::CheckBox{};
        m_subUi.showSecondaryCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"副语"))));
        m_subUi.showSecondaryCheck.FontSize(11.0);
        m_subUi.boldCheck = c::CheckBox{};
        m_subUi.boldCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"粗体"))));
        m_subUi.boldCheck.FontSize(11.0);
        visRow.Children().Append(m_subUi.showPrimaryCheck);
        visRow.Children().Append(m_subUi.showSecondaryCheck);
        visRow.Children().Append(m_subUi.boldCheck);
        m_subUi.section.Children().Append(visRow);

        // Local system fonts via DirectWrite (zero bundled fonts)
        m_systemFontFamilies = EnumerateSystemFontFamilies();
        m_subUi.fontCombo = c::ComboBox{};
        m_subUi.fontCombo.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        m_subUi.fontCombo.FontSize(11.5);
        for (const auto& f : m_systemFontFamilies)
        {
            m_subUi.fontCombo.Items().Append(winrt::box_value(winrt::hstring(mortalsc::Utf8ToWide(f))));
        }
        m_subUi.section.Children().Append(m_subUi.fontCombo);

        auto addSlider = [&](const std::wstring& label, double mn, double mx, double step, te::ctl::Slider& sl, te::ctl::TextBlock& valTb)
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumn(68.0));
            row.ColumnDefinitions().Append(te::TeColumnStar());
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            auto cap = te::TeText(m_theme, label, 11.0, true);
            sl = c::Slider{};
            sl.Minimum(mn); sl.Maximum(mx); sl.StepFrequency(step);
            valTb = te::TeText(m_theme, L"", 11.0, false, true);
            valTb.MinWidth(44);
            valTb.Margin(x::Thickness{ 6, 0, 0, 0 });
            c::Grid::SetColumn(cap, 0);
            c::Grid::SetColumn(sl, 1);
            c::Grid::SetColumn(valTb, 2);
            row.Children().Append(cap);
            row.Children().Append(sl);
            row.Children().Append(valTb);
            m_subUi.section.Children().Append(row);
        };

        addSlider(TrSource(L"字号比例"), 0.5, 2.5, 0.05, m_subUi.fontScaleSlider, m_subUi.fontScaleText);
        addSlider(TrSource(L"底边距"), 0.01, 0.45, 0.01, m_subUi.bottomMarginSlider, m_subUi.bottomMarginText);
        addSlider(TrSource(L"底板透明"), 0.0, 1.0, 0.02, m_subUi.backdropOpacitySlider, m_subUi.backdropOpacityText);

        auto colorRow = c::Grid{};
        colorRow.ColumnDefinitions().Append(te::TeColumnStar());
        colorRow.ColumnDefinitions().Append(te::TeColumnStar());
        colorRow.ColumnSpacing(6);
        m_subUi.primaryColorBox = c::TextBox{};
        m_subUi.primaryColorBox.PlaceholderText(winrt::hstring(L"#FFFFFF"));
        m_subUi.primaryColorBox.FontSize(11.0);
        m_subUi.secondaryColorBox = c::TextBox{};
        m_subUi.secondaryColorBox.PlaceholderText(winrt::hstring(L"#E2E8F0"));
        m_subUi.secondaryColorBox.FontSize(11.0);
        c::Grid::SetColumn(m_subUi.primaryColorBox, 0);
        c::Grid::SetColumn(m_subUi.secondaryColorBox, 1);
        colorRow.Children().Append(m_subUi.primaryColorBox);
        colorRow.Children().Append(m_subUi.secondaryColorBox);
        m_subUi.section.Children().Append(colorRow);

        m_subUi.animCombo = c::ComboBox{};
        m_subUi.animCombo.HorizontalAlignment(x::HorizontalAlignment::Stretch);
        m_subUi.animCombo.FontSize(11.5);
        m_subUi.animCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"动画：无"))));
        m_subUi.animCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"动画：淡入"))));
        m_subUi.animCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"动画：上浮"))));
        m_subUi.animCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"动画：弹出"))));
        m_subUi.animCombo.Items().Append(winrt::box_value(winrt::hstring(TrSource(L"动画：打字机"))));
        m_subUi.section.Children().Append(m_subUi.animCombo);

        addSlider(TrSource(L"入场时长"), 0.0, 1500.0, 20.0, m_subUi.animMsSlider, m_subUi.animMsText);

        m_subUi.holdToNextCheck = c::CheckBox{};
        m_subUi.holdToNextCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"保持至下一句（holdToNext）"))));
        m_subUi.holdToNextCheck.FontSize(11.0);
        m_subUi.section.Children().Append(m_subUi.holdToNextCheck);

        m_subUi.selectedCueText = te::TeText(m_theme, L"未选中字幕块", 10.5, true);
        m_subUi.selectedCueText.TextWrapping(x::TextWrapping::Wrap);
        m_subUi.section.Children().Append(m_subUi.selectedCueText);

        m_subUi.lockCueCheck = c::CheckBox{};
        m_subUi.lockCueCheck.Content(winrt::box_value(winrt::hstring(TrSource(L"锁定选中字幕（防误编辑/删除/批量覆盖）"))));
        m_subUi.lockCueCheck.FontSize(11.0);
        m_subUi.section.Children().Append(m_subUi.lockCueCheck);

        auto cueBtnRow = te::TeStack(c::Orientation::Horizontal, 4);
        m_subUi.snapSilenceBtn = te::TeButton(m_theme, L"贴齐静音边", m_theme.secondaryStyle, 11.0);
        m_subUi.splitCueBtn = te::TeButton(m_theme, L"语义拆分", m_theme.secondaryStyle, 11.0);
        m_subUi.deleteCueBtn = te::TeButton(m_theme, L"删除", m_theme.dangerStyle, 11.0);
        cueBtnRow.Children().Append(m_subUi.snapSilenceBtn);
        cueBtnRow.Children().Append(m_subUi.splitCueBtn);
        cueBtnRow.Children().Append(m_subUi.deleteCueBtn);
        m_subUi.section.Children().Append(cueBtnRow);

        body.Children().Append(m_subUi.section);

        auto applyStyleChange = [weak, alive](bool live) {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_updatingUi || !self->m_timeline) return;
            SubtitleStyle st = self->m_timeline->subtitles.style;
            const int bm = self->m_subUi.bilingualCombo.SelectedIndex();
            if (bm == 0) st.bilingualMode = SubtitleBilingualMode::PrimaryOnly;
            else if (bm == 1) st.bilingualMode = SubtitleBilingualMode::SecondaryOnly;
            else st.bilingualMode = SubtitleBilingualMode::BilingualStack;
            st.showPrimary = self->m_subUi.showPrimaryCheck.IsChecked() && self->m_subUi.showPrimaryCheck.IsChecked().Value();
            st.showSecondary = self->m_subUi.showSecondaryCheck.IsChecked() && self->m_subUi.showSecondaryCheck.IsChecked().Value();
            st.bold = self->m_subUi.boldCheck.IsChecked() && self->m_subUi.boldCheck.IsChecked().Value();
            if (const int fi = self->m_subUi.fontCombo.SelectedIndex();
                fi >= 0 && static_cast<size_t>(fi) < self->m_systemFontFamilies.size())
            {
                st.fontFamily = self->m_systemFontFamilies[static_cast<size_t>(fi)];
            }
            st.fontSizeScale = std::clamp(self->m_subUi.fontScaleSlider.Value(), 0.5, 2.5);
            st.bottomMarginRatio = std::clamp(self->m_subUi.bottomMarginSlider.Value(), 0.01, 0.45);
            st.backdropOpacity = std::clamp(self->m_subUi.backdropOpacitySlider.Value(), 0.0, 1.0);
            const std::string pHex = mortalsc::WideToUtf8(self->m_subUi.primaryColorBox.Text());
            const std::string sHex = mortalsc::WideToUtf8(self->m_subUi.secondaryColorBox.Text());
            if (IsValidHexColor(pHex)) st.primaryColorHex = pHex;
            if (IsValidHexColor(sHex)) st.secondaryColorHex = sHex;
            const int an = self->m_subUi.animCombo.SelectedIndex();
            if (an >= 0 && an <= 4) st.animation = static_cast<SubtitleAnimationStyle>(an);
            st.animationIn100ns = static_cast<int64_t>(std::llround(std::clamp(self->m_subUi.animMsSlider.Value(), 0.0, 1500.0))) * 10'000LL;
            st.holdToNext = self->m_subUi.holdToNextCheck.IsChecked() && self->m_subUi.holdToNextCheck.IsChecked().Value();

            auto r = SetTimelineSubtitleStyle(*self->m_timeline, st);
            if (!r.Ok()) return;
            if (live) self->ApplySubtitleLive(std::move(r.value), TrS("已调整字幕样式"));
            else self->CommitTimelineEdit(std::move(r.value), TrS("已更新字幕样式"));
        };

        m_subUi.enabledCheck.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_updatingUi || !self->m_timeline) return;
            const bool en = self->m_subUi.enabledCheck.IsChecked() && self->m_subUi.enabledCheck.IsChecked().Value();
            auto r = SetTimelineSubtitleEnabled(*self->m_timeline, en);
            if (r.Ok()) self->CommitTimelineEdit(std::move(r.value), en ? TrS("已显示字幕轨道") : TrS("已隐藏字幕轨道"));
        });
        m_subUi.bilingualCombo.SelectionChanged([applyStyleChange](te::wf::IInspectable const&, c::SelectionChangedEventArgs const&) { applyStyleChange(false); });
        m_subUi.showPrimaryCheck.Click([applyStyleChange](te::wf::IInspectable const&, x::RoutedEventArgs const&) { applyStyleChange(false); });
        m_subUi.showSecondaryCheck.Click([applyStyleChange](te::wf::IInspectable const&, x::RoutedEventArgs const&) { applyStyleChange(false); });
        m_subUi.boldCheck.Click([applyStyleChange](te::wf::IInspectable const&, x::RoutedEventArgs const&) { applyStyleChange(false); });
        m_subUi.fontCombo.SelectionChanged([applyStyleChange](te::wf::IInspectable const&, c::SelectionChangedEventArgs const&) { applyStyleChange(false); });
        m_subUi.animCombo.SelectionChanged([applyStyleChange](te::wf::IInspectable const&, c::SelectionChangedEventArgs const&) { applyStyleChange(false); });
        m_subUi.holdToNextCheck.Click([applyStyleChange](te::wf::IInspectable const&, x::RoutedEventArgs const&) { applyStyleChange(false); });
        m_subUi.primaryColorBox.LostFocus([applyStyleChange](te::wf::IInspectable const&, x::RoutedEventArgs const&) { applyStyleChange(false); });
        m_subUi.secondaryColorBox.LostFocus([applyStyleChange](te::wf::IInspectable const&, x::RoutedEventArgs const&) { applyStyleChange(false); });
        m_subUi.fontScaleSlider.ValueChanged([applyStyleChange](te::wf::IInspectable const&, te::prim::RangeBaseValueChangedEventArgs const&) { applyStyleChange(true); });
        m_subUi.bottomMarginSlider.ValueChanged([applyStyleChange](te::wf::IInspectable const&, te::prim::RangeBaseValueChangedEventArgs const&) { applyStyleChange(true); });
        m_subUi.backdropOpacitySlider.ValueChanged([applyStyleChange](te::wf::IInspectable const&, te::prim::RangeBaseValueChangedEventArgs const&) { applyStyleChange(true); });
        m_subUi.animMsSlider.ValueChanged([applyStyleChange](te::wf::IInspectable const&, te::prim::RangeBaseValueChangedEventArgs const&) { applyStyleChange(true); });

        m_subUi.lockCueCheck.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_updatingUi || !self->m_timeline || self->m_subSelId.empty()) return;
            const bool lk = self->m_subUi.lockCueCheck.IsChecked() && self->m_subUi.lockCueCheck.IsChecked().Value();
            auto r = SetTimelineSubtitleCueLocked(*self->m_timeline, self->m_subSelId, lk);
            if (r.Ok()) self->CommitTimelineEdit(std::move(r.value), lk ? TrS("已锁定字幕") : TrS("已解锁字幕"));
            else self->SetStatus(TrS("锁定状态更新失败：") + r.error.message);
        });
        m_subUi.snapSilenceBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || !self->m_timeline || self->m_subSelId.empty()) return;
            if (self->m_lastPauseReport.pauses.empty())
            {
                self->AnalyzeTimelinePausesUi();
                self->SetStatus(TrS("正在后台分析停顿，分析完成后请再次点击「贴齐静音边」"));
                return;
            }
            auto r = SnapTimelineSubtitleCueToSilence(*self->m_timeline, self->m_subSelId, self->m_lastPauseReport.pauses,
                self->m_lastPauseReport.padEachSide100ns > 0 ? self->m_lastPauseReport.padEachSide100ns : 100LL * 10'000LL);
            if (r.Ok()) self->CommitTimelineEdit(std::move(r.value), TrS("已贴齐静音边缘"));
            else self->SetStatus(TrS("贴齐静音失败：") + r.error.message);
        });
        m_subUi.splitCueBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || !self->m_timeline || self->m_subSelId.empty()) return;
            auto r = SplitTimelineSubtitleCue(*self->m_timeline, self->m_subSelId);
            if (r.Ok()) self->CommitTimelineEdit(std::move(r.value), TrS("已语义拆分字幕"));
            else self->SetStatus(TrS("拆分字幕失败：") + r.error.message);
        });
        m_subUi.deleteCueBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&) {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_updatingUi) return;
            // Same path as the Delete / D key route (one place for the status
            // line, the lane highlight and the recorded edit).
            self->RemoveSubtitleCueSelected();
        });
    }

    inline void TimelineEditorWindow::UpdateSubtitleInspector()
    {
        if (!m_subUi.section || !m_timeline) return;
        const bool prevUpdating = m_updatingUi;
        m_updatingUi = true;
        const SubtitleTrack& st = m_timeline->subtitles;
        m_subUi.enabledCheck.IsChecked(st.enabled);
        m_subUi.bilingualCombo.SelectedIndex(static_cast<int>(st.style.bilingualMode));
        m_subUi.showPrimaryCheck.IsChecked(st.style.showPrimary);
        m_subUi.showSecondaryCheck.IsChecked(st.style.showSecondary);
        m_subUi.boldCheck.IsChecked(st.style.bold);
        m_subUi.fontScaleSlider.Value(st.style.fontSizeScale);
        m_subUi.bottomMarginSlider.Value(st.style.bottomMarginRatio);
        m_subUi.backdropOpacitySlider.Value(st.style.backdropOpacity);
        m_subUi.animCombo.SelectedIndex(static_cast<int>(st.style.animation));
        m_subUi.animMsSlider.Value(static_cast<double>(st.style.animationIn100ns / 10'000LL));
        m_subUi.holdToNextCheck.IsChecked(st.style.holdToNext);
        m_subUi.primaryColorBox.Text(winrt::hstring(mortalsc::Utf8ToWide(st.style.primaryColorHex)));
        m_subUi.secondaryColorBox.Text(winrt::hstring(mortalsc::Utf8ToWide(st.style.secondaryColorHex)));

        int fontIdx = -1;
        for (size_t i = 0; i < m_systemFontFamilies.size(); ++i)
        {
            if (m_systemFontFamilies[i] == st.style.fontFamily) { fontIdx = static_cast<int>(i); break; }
        }
        if (fontIdx >= 0) m_subUi.fontCombo.SelectedIndex(fontIdx);

        wchar_t buf[32]{};
        swprintf_s(buf, L"%.2fx", st.style.fontSizeScale);
        m_subUi.fontScaleText.Text(winrt::hstring(buf));
        swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(st.style.bottomMarginRatio * 100.0)));
        m_subUi.bottomMarginText.Text(winrt::hstring(buf));
        swprintf_s(buf, L"%d%%", static_cast<int>(std::lround(st.style.backdropOpacity * 100.0)));
        m_subUi.backdropOpacityText.Text(winrt::hstring(buf));
        swprintf_s(buf, L"%lld ms", static_cast<long long>(st.style.animationIn100ns / 10'000LL));
        m_subUi.animMsText.Text(winrt::hstring(buf));

        const SubtitleCue* sel = !m_subSelId.empty() ? st.FindCue(m_subSelId) : nullptr;
        const bool hasSel = (sel != nullptr);
        if (!hasSel && !m_subSelId.empty()) m_subSelId.clear();
        if (m_subUi.lockCueCheck)
        {
            m_subUi.lockCueCheck.IsEnabled(hasSel);
            m_subUi.lockCueCheck.IsChecked(hasSel && sel->locked);
        }
        m_subUi.snapSilenceBtn.IsEnabled(hasSel);
        m_subUi.splitCueBtn.IsEnabled(hasSel && SuggestSemanticSplit(*sel).valid);
        m_subUi.deleteCueBtn.IsEnabled(hasSel);
        if (hasSel)
        {
            m_subUi.selectedCueText.Text(winrt::hstring(
                (sel->locked ? TrSource(L"已选（🔒 已锁定）：") : TrSource(L"已选：")) +
                te_detail::SpanText(sel->start100ns, sel->end100ns) + L" · " + te_sub::CueLabel(*sel)));
        }
        else
        {
            m_subUi.selectedCueText.Text(winrt::hstring(TrSource(L"点击时间线蓝色字幕块或左栏列表以编辑")));
        }
        m_timelineCtl.SetSubtitleSelection(hasSel ? m_subSelId : std::string());
        m_updatingUi = prevUpdating;
    }

    inline void TimelineEditorWindow::ClearSubtitleSelection()
    {
        if (m_subSelId.empty()) return;
        m_subSelId.clear();
        m_timelineCtl.SetSubtitleSelection(std::string());
        UpdateSubtitleWorkbench();
        UpdateSubtitleInspector();
    }

    inline void TimelineEditorWindow::SelectSubtitleCue(const std::string& id, bool seekPlayhead)
    {
        if (id.empty())
        {
            ClearSubtitleSelection();
            return;
        }
        m_subSelId = id;
        // Exclusive with main-track, motion, camera-motion, visual and audio selections
        // so Delete/D never mis-routes and lanes never show stale double highlights.
        m_pendingSelection.clear();
        if (!m_selection.empty())
        {
            m_selection.clear();
            m_timelineCtl.SetSelection({});
        }
        if (!m_motionSel.Empty())
        {
            m_motionSel.Clear();
            m_3dKeyframeIndex = 0;
            m_timelineCtl.SetMotionSelection(MotionClipKind::Zoom, std::string());
        }
        if (!m_camMotionSelId.empty())
        {
            m_camMotionSelId.clear();
            m_timelineCtl.SetCameraMotionSelection(std::string());
        }
        if (!m_visualSelId.empty()) ClearVisualSelection();
        if (!m_audioSelId.empty()) ClearAudioSelection();
        // v0.14: ... and with the HTML motion clip selection (a pending one
        // included), so one lane highlights and the inspector shows one of them.
        if (!m_htmlSelId.empty() || !m_pendingHtmlSelId.empty())
        {
            m_htmlSelId.clear();
            m_pendingHtmlSelId.clear();
            m_htmlSelElementId.clear();
            m_htmlDragging = false;
            m_htmlDragHandle = CropDragHandle::None;
            m_timelineCtl.SetHtmlSelection(std::string());
        }
        m_timelineCtl.SetSubtitleSelection(id);
        if (seekPlayhead && m_timeline)
        {
            if (const SubtitleCue* cue = m_timeline->subtitles.FindCue(id))
            {
                SetPlayhead100ns(cue->start100ns);
            }
        }
        UpdateSelectionUi();
        UpdateSubtitleWorkbench();
        UpdateSubtitleInspector();
        UpdateInspector();
        UpdateToolbarState();
        UpdateSceneOverlays();
        UpdateFocusBoard();
    }

    inline bool TimelineEditorWindow::RemoveSubtitleCueSelected()
    {
        if (!m_timeline || m_subSelId.empty()) return false;
        const std::string cid = m_subSelId;
        auto r = RemoveTimelineSubtitleCue(*m_timeline, cid);
        if (!r.Ok())
        {
            SetStatus(TrS("删除字幕失败：") + r.error.message);
            return false;
        }
        m_subSelId.clear();
        m_timelineCtl.SetSubtitleSelection(std::string());
        CommitTimelineEdit(std::move(r.value), TrS("已删除字幕"));
        return true;
    }

    inline void TimelineEditorWindow::HandleSubtitleTimelineDrag(
        const std::string& cueId, int64_t start100ns, int64_t duration100ns, bool finalCommit)
    {
        if (!m_timeline) return;
        auto r = MoveOrTrimTimelineSubtitleCue(*m_timeline, cueId, start100ns, start100ns + duration100ns);
        if (!r.Ok())
        {
            if (finalCommit) SetStatus(TrS("微调字幕失败：") + r.error.message);
            return;
        }
        if (finalCommit)
        {
            if (m_subLive)
            {
                m_timeline = std::make_shared<EditTimeline>(std::move(r.value));
                m_subLiveStatus = TrS("已微调字幕时间轴");
                CommitSubtitleLive();
            }
            else
            {
                CommitTimelineEdit(std::move(r.value), TrS("已微调字幕时间轴"));
            }
        }
        else
        {
            ApplySubtitleLive(std::move(r.value), TrS("已微调字幕时间轴"));
        }
    }

} // namespace mortalsc::ui
