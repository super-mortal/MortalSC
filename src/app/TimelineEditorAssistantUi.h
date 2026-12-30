#pragma once

// ---------------------------------------------------------------------------
// v0.15 智能助手 (editing assistant) — UI half: the third left-pane tab
// (configuration card / prompt card / per-step log) and the Ctrl+K
// quick-command bar. Included at the bottom of TimelineEditorWindow.h after
// TimelineEditorAssistant.h (logic). Header-only, UI thread only.
// ---------------------------------------------------------------------------

namespace mortalsc::ui
{
    namespace ai_ui
    {
        inline te::ctl::TextBlock WrapText(const te::TeTheme& th, const std::wstring& text, double size, bool muted, bool mono = false)
        {
            auto tb = te::TeText(th, text, size, muted, mono);
            tb.TextWrapping(te::xaml::TextWrapping::Wrap);
            tb.TextTrimming(te::xaml::TextTrimming::None);
            tb.VerticalAlignment(te::xaml::VerticalAlignment::Top);
            return tb;
        }

        inline te::ctl::TextBox Box(const std::wstring& placeholder, double size = 11.0)
        {
            te::ctl::TextBox tb;
            tb.PlaceholderText(winrt::hstring(placeholder));
            tb.FontSize(size);
            tb.AcceptsReturn(false);
            return tb;
        }

        inline winrt::Windows::Foundation::IInspectable Boxed(const std::wstring& text)
        {
            return winrt::box_value(winrt::hstring(text));
        }

        // Combo entries are ComboBoxItem containers (not boxed strings) so the
        // v0.16 language re-walk can re-translate them through the ComboBoxItem branch.
        inline te::ctl::ComboBoxItem ComboItem(const std::wstring& text)
        {
            te::ctl::ComboBoxItem item;
            item.Content(winrt::box_value(winrt::hstring(text)));
            return item;
        }

        inline te::ctl::Grid LabelRow(const te::TeTheme& th, const std::wstring& label, te::xaml::FrameworkElement control)
        {
            namespace c = te::ctl;
            c::Grid row;
            row.ColumnDefinitions().Append(te::TeColumnStar());
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            row.Children().Append(te::TeText(th, label, 11.0, true));
            c::Grid::SetColumn(control, 1);
            row.Children().Append(control);
            return row;
        }
    } // namespace ai_ui

    // =======================================================================
    // Third left-pane tab
    // =======================================================================

    inline void TimelineEditorWindow::BuildAssistantPane(te::ctl::Grid const& binLayout)
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto weak = weak_from_this();
        auto alive = m_alive;

        m_ai.scroll = c::ScrollViewer{};
        m_ai.scroll.VerticalScrollBarVisibility(c::ScrollBarVisibility::Auto);
        m_ai.scroll.HorizontalScrollBarVisibility(c::ScrollBarVisibility::Disabled);
        m_ai.scroll.Visibility(x::Visibility::Collapsed);
        c::Grid::SetRow(m_ai.scroll, 2);
        binLayout.Children().Append(m_ai.scroll);

        auto panel = te::TeStack(c::Orientation::Vertical, 8);
        panel.Margin(x::Thickness{ 10, 6, 10, 12 });

        // ---- Card 1: configuration + zero-cost guidance ------------------
        auto configCard = te::TeCard(m_theme, 6.0, x::Thickness{ 8, 8, 8, 8 });
        auto configStack = te::TeStack(c::Orientation::Vertical, 6);
        configStack.Children().Append(MakeSectionTitle(TrSource(L"智能助手 (v0.15)")));
        m_ai.statusText = ai_ui::WrapText(m_theme, L"", 11.0, false);
        configStack.Children().Append(m_ai.statusText);

        m_ai.enabledCheck = c::CheckBox{};
        m_ai.enabledCheck.Content(ai_ui::Boxed(TrSource(L"启用智能助手（未启用时不启动任何后台进程 / 命名管道 / 网络连接）")));
        m_ai.enabledCheck.FontSize(11.0);
        m_ai.enabledCheck.FontFamily(m_theme.appFont);
        configStack.Children().Append(m_ai.enabledCheck);

        m_ai.providerCombo = c::ComboBox{};
        m_ai.providerCombo.FontSize(11.5);
        m_ai.providerCombo.MinWidth(250);
        m_ai.providerCombo.Items().Append(ai_ui::ComboItem(TrSource(L"内置演示脚本（无进程、无网络）")));
        m_ai.providerCombo.Items().Append(ai_ui::ComboItem(TrSource(L"本机 CLI 代理（经 mortalsc-mcp 本机桥接）")));
        m_ai.providerCombo.Items().Append(ai_ui::ComboItem(TrSource(L"兼容 Tool-Calling API（自备地址 / 模型 / 密钥）")));
        m_ai.providerCombo.SelectedIndex(0);
        configStack.Children().Append(ai_ui::LabelRow(m_theme, TrSource(L"提供方"), m_ai.providerCombo));

        m_ai.cliBox = te::TeStack(c::Orientation::Vertical, 4);
        m_ai.cliBox.Children().Append(ai_ui::WrapText(m_theme,
            TrSource(L"CLI 代理命令（建议省略 {prompt} 通过 stdin 传入指令以避免 shell 解释；若使用 {prompt} 将按 Windows 命令行规则安全转义）："), 10.5, true));
        m_ai.cliBoxEdit = ai_ui::Box(TrSource(L"例如：\"C:\\Program Files\\MortalSC\\mortalsc-mcp.exe\" serve --bridge"));
        m_ai.cliBox.Children().Append(m_ai.cliBoxEdit);
        m_ai.cliHint = ai_ui::WrapText(m_theme,
            TrSource(L"仅当提供方为本机 CLI 代理、已启用且工程已打开时，才启动本机命名管道桥接（DACL 仅当前用户、拒绝远程连接、客户端 PID→SID 校验、每会话随机令牌；端点文件 %USERPROFILE%\\.mortalsc\\mcp-bridge.json）。"), 10.5, true);
        m_ai.cliBox.Children().Append(m_ai.cliHint);
        configStack.Children().Append(m_ai.cliBox);

        m_ai.apiBox = te::TeStack(c::Orientation::Vertical, 4);
        m_ai.apiUrlBox = ai_ui::Box(TrSource(L"Base URL，例如 https://api.example.com/v1（自动追加 /chat/completions）"));
        m_ai.apiModelBox = ai_ui::Box(TrSource(L"模型名（由你的服务提供）"));
        m_ai.apiKeyBox = c::PasswordBox{};
        m_ai.apiKeyBox.PlaceholderText(winrt::hstring(TrSource(L"API 密钥（仅以当前用户 Windows DPAPI 加密保存到本机配置，不写入工程 / 日志）")));
        m_ai.apiKeyBox.FontSize(11.0);
        m_ai.apiBox.Children().Append(m_ai.apiUrlBox);
        m_ai.apiBox.Children().Append(m_ai.apiModelBox);
        m_ai.apiBox.Children().Append(m_ai.apiKeyBox);
        configStack.Children().Append(m_ai.apiBox);

        m_ai.timeoutCombo = c::ComboBox{};
        m_ai.timeoutCombo.FontSize(11.5);
        m_ai.timeoutCombo.Items().Append(ai_ui::ComboItem(TrSource(L"30 秒")));
        m_ai.timeoutCombo.Items().Append(ai_ui::ComboItem(TrSource(L"60 秒")));
        m_ai.timeoutCombo.Items().Append(ai_ui::ComboItem(TrSource(L"2 分钟")));
        m_ai.timeoutCombo.Items().Append(ai_ui::ComboItem(TrSource(L"5 分钟")));
        m_ai.timeoutCombo.Items().Append(ai_ui::ComboItem(TrSource(L"10 分钟")));
        m_ai.timeoutCombo.SelectedIndex(2);
        configStack.Children().Append(ai_ui::LabelRow(m_theme, TrSource(L"单轮超时"), m_ai.timeoutCombo));

        auto saveRow = te::TeStack(c::Orientation::Horizontal, 8);
        m_ai.saveConfigBtn = te::TeButton(m_theme, TrSource(L"保存本机配置"), m_theme.secondaryStyle, 11.0);
        m_ai.saveStatusText = ai_ui::WrapText(m_theme, L"", 10.5, true);
        m_ai.saveStatusText.VerticalAlignment(x::VerticalAlignment::Center);
        saveRow.Children().Append(m_ai.saveConfigBtn);
        saveRow.Children().Append(m_ai.saveStatusText);
        configStack.Children().Append(saveRow);
        configCard.Child(configStack);
        panel.Children().Append(configCard);

        // ---- Card 2: the prompt of this round ----------------------------
        auto promptCard = te::TeCard(m_theme, 6.0, x::Thickness{ 8, 8, 8, 8 });
        auto promptStack = te::TeStack(c::Orientation::Vertical, 6);
        promptStack.Children().Append(MakeSectionTitle(TrSource(L"本轮指令")));
        m_ai.promptBox = c::TextBox{};
        m_ai.promptBox.FontSize(11.5);
        m_ai.promptBox.FontFamily(m_theme.appFont);
        m_ai.promptBox.AcceptsReturn(true);
        m_ai.promptBox.TextWrapping(x::TextWrapping::Wrap);
        m_ai.promptBox.MinHeight(64);
        m_ai.promptBox.PlaceholderText(winrt::hstring(
            TrSource(L"例如：在播放头分割片段并添加字幕 / 为 0-3 秒添加隐私模糊 / 截取 2 秒处的画面快照")));
        promptStack.Children().Append(m_ai.promptBox);
        promptStack.Children().Append(ai_ui::WrapText(m_theme,
            TrSource(L"一次回合约等于一个历史快照：「撤销本轮」或一次 Ctrl+Z 即可整体还原；期间的手动编辑保持逐步撤销语义，冲突的写入不会进入历史。时间线上的蓝色指针只用于指示助手关注的区间，不会移动播放头。Ctrl+K 可在任意位置呼出快捷指令栏。"),
            10.5, true));

        auto actionRow = te::TeStack(c::Orientation::Horizontal, 6);
        m_ai.runBtn = te::TeButton(m_theme, TrSource(L"执行本轮"), m_theme.primaryStyle, 11.5);
        m_ai.cancelBtn = te::TeButton(m_theme, TrSource(L"取消本轮"), m_theme.dangerStyle, 11.0);
        m_ai.undoRoundBtn = te::TeButton(m_theme, TrSource(L"撤销本轮"), m_theme.secondaryStyle, 11.0);
        m_ai.clearInspectionBtn = te::TeButton(m_theme, TrSource(L"清除指针"), m_theme.ghostStyle, 11.0);
        actionRow.Children().Append(m_ai.runBtn);
        actionRow.Children().Append(m_ai.cancelBtn);
        actionRow.Children().Append(m_ai.undoRoundBtn);
        actionRow.Children().Append(m_ai.clearInspectionBtn);
        promptStack.Children().Append(actionRow);
        m_ai.progress = c::ProgressBar{};
        m_ai.progress.IsIndeterminate(true);
        m_ai.progress.Height(3);
        m_ai.progress.Visibility(x::Visibility::Collapsed);
        promptStack.Children().Append(m_ai.progress);
        m_ai.roundText = ai_ui::WrapText(m_theme, L"", 10.5, true);
        promptStack.Children().Append(m_ai.roundText);
        promptCard.Child(promptStack);
        panel.Children().Append(promptCard);

        // ---- Card 3: per-step log + reply --------------------------------
        auto logCard = te::TeCard(m_theme, 6.0, x::Thickness{ 8, 8, 8, 8 });
        auto logStack = te::TeStack(c::Orientation::Vertical, 6);
        auto logHead = c::Grid{};
        logHead.ColumnDefinitions().Append(te::TeColumnStar());
        logHead.ColumnDefinitions().Append(te::TeColumnAuto());
        logHead.Children().Append(MakeSectionTitle(TrSource(L"本轮步骤记录")));
        m_ai.toggleStepsBtn = te::TeButton(m_theme, TrSource(L"展开详情"), m_theme.ghostStyle, 10.5);
        c::Grid::SetColumn(m_ai.toggleStepsBtn, 1);
        logHead.Children().Append(m_ai.toggleStepsBtn);
        logStack.Children().Append(logHead);
        m_ai.stepsPanel = te::TeStack(c::Orientation::Vertical, 6);
        logStack.Children().Append(m_ai.stepsPanel);
        logStack.Children().Append(te::TeText(m_theme, TrSource(L"回复"), 11.0, true));
        m_ai.resultText = ai_ui::WrapText(m_theme, L"", 11.0, false);
        logStack.Children().Append(m_ai.resultText);
        logCard.Child(logStack);
        panel.Children().Append(logCard);

        m_ai.scroll.Content(panel);

        // ---- wiring --------------------------------------------------------
        m_ai.providerCombo.SelectionChanged([weak, alive](te::wf::IInspectable const&, c::SelectionChangedEventArgs const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load()) return;
            // Selecting only changes the UI; "保存本机配置" applies it (and starts / stops the bridge).
            self->m_ai.saveStatus = AssistantPaneUi::SaveStatus::Dirty;
            self->UpdateAssistantSaveStatusText();
            self->UpdateAssistantPane();
        });
        m_ai.enabledCheck.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load()) return;
            // Toggling only changes the UI; "保存本机配置" applies it (and starts / stops the bridge).
            self->m_ai.saveStatus = AssistantPaneUi::SaveStatus::Dirty;
            self->UpdateAssistantSaveStatusText();
        });
        m_ai.saveConfigBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            auto self = weak.lock();
            if (self && alive->alive.load()) self->SaveAssistantConfigFromUi();
        });
        m_ai.runBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load() || self->m_closingStarted) return;
            self->StartAssistantRound(mortalsc::WideToUtf8(self->m_ai.promptBox.Text()));
            self->FocusRoot();
        });
        m_ai.cancelBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            auto self = weak.lock();
            if (self && alive->alive.load()) self->CancelAssistantRound();
        });
        m_ai.undoRoundBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load()) return;
            self->UndoAssistantRound();
            self->FocusRoot();
        });
        m_ai.clearInspectionBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load()) return;
            self->m_timelineCtl.ClearInspectionRange();
            self->UpdateAssistantPane();
        });
        m_ai.toggleStepsBtn.Click([weak, alive](te::wf::IInspectable const&, x::RoutedEventArgs const&)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load()) return;
            self->m_ai.stepsExpanded = !self->m_ai.stepsExpanded;
            self->UpdateAssistantSteps();
        });
        LoadAssistantConfigIntoUi();
    }

    // =======================================================================
    // Ctrl+K quick-command bar
    // =======================================================================

    inline void TimelineEditorWindow::BuildAssistantQuickBar()
    {
        namespace x = te::xaml;
        namespace c = te::ctl;
        auto weak = weak_from_this();
        auto alive = m_alive;
        m_aiQuickBar = c::Border{};
        m_aiQuickBar.Background(m_theme.overlayScrim);
        m_aiQuickBar.Visibility(x::Visibility::Collapsed);
        m_aiQuickBar.PointerPressed([weak, alive](te::wf::IInspectable const&, te::inp::PointerRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load()) return;
            if (e.OriginalSource().try_as<c::Border>() == self->m_aiQuickBar) self->SetAssistantQuickBarVisible(false);
            e.Handled(true);
        });
        auto host = c::Grid{};
        auto card = te::TeCard(m_theme, 10.0, x::Thickness{ 14, 10, 14, 12 });
        card.Width(760);
        card.VerticalAlignment(x::VerticalAlignment::Top);
        card.HorizontalAlignment(x::HorizontalAlignment::Center);
        card.Margin(x::Thickness{ 0, 110, 0, 0 });
        card.Background(m_theme.card);
        card.BorderBrush(m_theme.cyan);
        card.BorderThickness(x::Thickness{ 1, 1, 1, 1 });
        auto stack = te::TeStack(c::Orientation::Vertical, 6);
        m_aiQuickBox = c::TextBox{};
        m_aiQuickBox.FontSize(13.0);
        m_aiQuickBox.FontFamily(m_theme.appFont);
        m_aiQuickBox.AcceptsReturn(false);
        m_aiQuickBox.PlaceholderText(winrt::hstring(TrSource(L"输入指令后回车，例如：在播放头分割片段并添加字幕（Esc 关闭）")));
        m_aiQuickBox.KeyDown([weak, alive](te::wf::IInspectable const&, te::inp::KeyRoutedEventArgs const& e)
        {
            auto self = weak.lock();
            if (!self || !alive->alive.load()) return;
            const int vk = static_cast<int>(e.Key());
            if (vk == static_cast<int>(te::ws::VirtualKey::Enter))
            {
                const std::string text = mortalsc::WideToUtf8(self->m_aiQuickBox.Text());
                self->SetAssistantQuickBarVisible(false);
                if (!ai_detail::TrimCopy(text).empty()) self->StartAssistantRound(text);
                e.Handled(true);
            }
            else if (vk == static_cast<int>(te::ws::VirtualKey::Escape))
            {
                self->SetAssistantQuickBarVisible(false);
                e.Handled(true);
            }
        });
        m_aiQuickHint = ai_ui::WrapText(m_theme,
            TrSource(L"智能助手 (v0.15) · 一次回合约等于一个历史快照，「撤销本轮」或一次 Ctrl+Z 整体还原 · 未启用时请在左侧「智能助手」页配置（不启用则零后台开销）"), 10.5, true);
        stack.Children().Append(m_aiQuickBox);
        stack.Children().Append(m_aiQuickHint);
        card.Child(stack);
        host.Children().Append(card);
        m_aiQuickBar.Child(host);
    }

    inline void TimelineEditorWindow::SetAssistantQuickBarVisible(bool visible)
    {
        if (m_aiQuickBarVisible == visible) return;
        if (visible)
        {
            m_exportPanelVisible = false;
            m_shortcutSheetVisible = false;
        }
        m_aiQuickBarVisible = visible;
        ShowOverlays();
        if (visible)
        {
            if (m_aiQuickBox)
            {
                m_aiQuickBox.Text(winrt::hstring(L""));
                m_aiQuickBox.Focus(te::xaml::FocusState::Programmatic);
            }
        }
        else
        {
            FocusRoot();
        }
    }

    // =======================================================================
    // Refresh
    // =======================================================================

    inline void TimelineEditorWindow::UpdateAssistantPane()
    {
        if (!m_ai.scroll || !m_ai.statusText) return;
        namespace x = te::xaml;
        const bool running = m_aiRoundRunning.load();
        const bool enabled = AssistantEnabled();
        const AssistantRoundConfig cfg = LoadAssistantConfig();

        std::wstring status;
        if (!enabled)
        {
            status = TrSource(L"未启用。启用并保存后可选三种提供方；未启用时不启动任何后台进程、命名管道或网络连接。\n") +
                     TrSource(L"· 内置演示脚本：无进程、无网络，走与真实提供方完全相同的工具事务路径；\n") +
                     TrSource(L"· 本机 CLI 代理：例如 mortalsc-mcp.exe serve --bridge，经仅限当前用户的命名管道桥接；\n") +
                     TrSource(L"· 兼容 Tool-Calling API：自备 Base URL / 模型 / 密钥（密钥仅以 DPAPI 密文保存）。");
        }
        else if (cfg.provider == "local")
        {
            status = TrSource(L"已启用 · 提供方：内置演示脚本（无进程 / 无网络 / 无桥接）。");
        }
        else if (cfg.provider == "cli")
        {
            if (m_aiBridge.Running())
            {
                status = TrSource(L"已启用 · 提供方：本机 CLI 代理 · 桥接管道：") + mortalsc::Utf8ToWide(m_aiBridge.Endpoint().pipeName) +
                         TrSource(L"（仅当前用户可连接；端点文件 %USERPROFILE%\\.mortalsc\\mcp-bridge.json）");
            }
            else
            {
                status = TrSource(L"已启用 · 提供方：本机 CLI 代理 · 桥接未运行（需要已打开的工程，且编辑器不在关闭流程中）。");
            }
        }
        else
        {
            status = TrSource(L"已启用 · 提供方：兼容 Tool-Calling API（") + mortalsc::Utf8ToWide(mortalsc::SanitizeEndpointForDisplay(cfg.apiBaseUrl)) +
                     L" / " + mortalsc::Utf8ToWide(cfg.apiModel) + TrSource(L"）。密钥仅以 DPAPI 密文保存在本机配置。");
        }
        m_ai.statusText.Text(winrt::hstring(status));

        // The provider boxes follow the combo selection (pending or saved):
        // a selection the user changed but did not save yet must reveal the
        // matching input box, otherwise "api" cannot be configured from the
        // "local" selection because no API fields are visible.
        int providerIndex = 0;
        if (m_ai.providerCombo) providerIndex = m_ai.providerCombo.SelectedIndex();
        const bool isCli = providerIndex == 1;
        const bool isApi = providerIndex == 2;
        if (m_ai.cliBox) m_ai.cliBox.Visibility(isCli ? x::Visibility::Visible : x::Visibility::Collapsed);
        if (m_ai.apiBox) m_ai.apiBox.Visibility(isApi ? x::Visibility::Visible : x::Visibility::Collapsed);

        if (m_ai.runBtn) m_ai.runBtn.IsEnabled(!running && m_timeline != nullptr);
        if (m_ai.cancelBtn)
        {
            m_ai.cancelBtn.Visibility(running ? x::Visibility::Visible : x::Visibility::Collapsed);
            m_ai.cancelBtn.IsEnabled(running);
        }
        if (m_ai.progress)
        {
            m_ai.progress.Visibility(running ? x::Visibility::Visible : x::Visibility::Collapsed);
            m_ai.progress.IsIndeterminate(running);
        }
        if (m_ai.undoRoundBtn) m_ai.undoRoundBtn.IsEnabled(!running && m_aiRound.CanUndoRound(m_history));
        if (m_ai.clearInspectionBtn) m_ai.clearInspectionBtn.IsEnabled(m_timelineCtl.HasInspectionRange());

        if (m_ai.roundText)
        {
            std::wstring round;
            const size_t steps = m_aiRound.StepCount();
            const size_t writes = m_aiRound.WriteCount();
            if (running)
            {
                round = TrSource(L"本轮进行中… 已记录 ") + std::to_wstring(steps) + TrSource(L" 步 · ") + std::to_wstring(writes) + TrSource(L" 次写入");
            }
            else if (steps == 0)
            {
                round = TrSource(L"尚无记录。执行一轮后，这里逐步列出工具、参数摘要、结果 / 耗时 / 冲突。");
            }
            else if (m_aiRound.Broken())
            {
                round = TrSource(L"最近一轮：") + std::to_wstring(steps) + TrSource(L" 步 · ") + std::to_wstring(writes) +
                        TrSource(L" 次写入 · 期间有手动编辑：本轮需逐步 Ctrl+Z 撤销");
            }
            else if (m_aiRound.CanUndoRound(m_history))
            {
                round = TrSource(L"最近一轮：") + std::to_wstring(steps) + TrSource(L" 步 · ") + std::to_wstring(writes) + TrSource(L" 次写入 · 可整体撤销（一次 Ctrl+Z）");
            }
            else
            {
                round = TrSource(L"最近一轮：") + std::to_wstring(steps) + TrSource(L" 步 · ") + std::to_wstring(writes) +
                        TrSource(L" 次写入 · 已不是最新历史状态（无法整体撤销，可逐步 Ctrl+Z）");
            }
            m_ai.roundText.Text(winrt::hstring(round));
        }
        if (m_ai.resultText)
        {
            m_ai.resultText.Text(winrt::hstring(mortalsc::Utf8ToWide(m_aiFinalText)));
            m_ai.resultText.Foreground(m_aiLastOk && !m_aiLastCancelled ? m_theme.textPrimary : m_theme.amber);
        }
        UpdateAssistantSteps();
    }

    inline void TimelineEditorWindow::UpdateAssistantSteps()
    {
        if (!m_ai.stepsPanel) return;
        namespace x = te::xaml;
        namespace c = te::ctl;
        if (m_ai.toggleStepsBtn)
        {
            m_ai.toggleStepsBtn.Content(ai_ui::Boxed(m_ai.stepsExpanded ? TrSource(L"收起详情") : TrSource(L"展开详情")));
        }
        const auto& steps = m_aiRound.Steps();
        std::string key = std::to_string(steps.size()) + (m_ai.stepsExpanded ? "|1" : "|0") + (m_aiRoundRunning.load() ? "|r" : "|i");
        if (!steps.empty()) key += "|" + steps.back().summary + "|" + std::to_string(static_cast<long long>(steps.back().durationMs));
        if (key == m_aiStepsKey) return;
        m_aiStepsKey = key;
        m_ai.stepsPanel.Children().Clear();
        m_aiStepDetails.clear();
        int index = 0;
        for (const AssistantStepRecord& s : steps)
        {
            auto row = c::Grid{};
            row.ColumnDefinitions().Append(te::TeColumnAuto());
            row.ColumnDefinitions().Append(te::TeColumnStar());

            const te::med::Brush glyphBrush = s.ok ? m_theme.emerald : (s.conflicted ? m_theme.amber : m_theme.red);
            auto glyph = te::TeTextBrush(m_theme, s.ok ? L"\u2713" : (s.conflicted ? L"!" : L"\u00D7"), 12.0, glyphBrush, true);
            glyph.Margin(x::Thickness{ 0, 0, 8, 0 });
            row.Children().Append(glyph);

            auto body = te::TeStack(c::Orientation::Vertical, 2);
            auto head = c::Grid{};
            head.ColumnDefinitions().Append(te::TeColumnStar());
            head.ColumnDefinitions().Append(te::TeColumnAuto());
            auto title = te::TeText(m_theme, L"#" + std::to_wstring(index + 1) + L" " + mortalsc::Utf8ToWide(s.tool), 11.0, false, true);
            head.Children().Append(title);
            std::wstring tag = std::to_wstring(static_cast<long long>(s.durationMs)) + L" ms";
            if (s.persisted) tag += TrSource(L" · 已写入历史");
            if (s.conflicted) tag += TrSource(L" · 版本冲突（未写入）");
            else if (!s.ok) tag += TrSource(L" · 失败 ") + mortalsc::Utf8ToWide(s.code);
            auto tagText = te::TeText(m_theme, tag, 10.0, true);
            tagText.Foreground(s.ok ? m_theme.textMuted : (s.conflicted ? m_theme.amber : m_theme.red));
            c::Grid::SetColumn(tagText, 1);
            head.Children().Append(tagText);
            body.Children().Append(head);
            body.Children().Append(te::TeText(m_theme, mortalsc::Utf8ToWide(s.argsSummary), 10.5, true, true));
            if (m_ai.stepsExpanded || !s.ok)
            {
                auto detail = ai_ui::WrapText(m_theme, mortalsc::Utf8ToWide(s.summary), 10.5, s.ok);
                body.Children().Append(detail);
                m_aiStepDetails.push_back(detail);
            }
            c::Grid::SetColumn(body, 1);
            row.Children().Append(body);

            auto card = te::TeCard(m_theme, 4.0, x::Thickness{ 8, 6, 8, 6 });
            card.Background(m_theme.cardAlt);
            card.BorderBrush(s.ok ? m_theme.border : (s.conflicted ? m_theme.amber : m_theme.red));
            card.Child(row);
            m_ai.stepsPanel.Children().Append(card);
            ++index;
        }
    }

    // =======================================================================
    // Config card <-> AppConfig
    // =======================================================================

    inline void TimelineEditorWindow::LoadAssistantConfigIntoUi()
    {
        if (!m_ai.enabledCheck || !m_ai.providerCombo) return;
        AppConfig cfg = MakeDefaultAppConfig();
        if (auto r = LoadAppConfig(); r.Ok()) cfg = r.value;
        m_ai.enabledCheck.IsChecked(cfg.assistantEnabled);
        const int idx = cfg.assistantProvider == "cli" ? 1 : (cfg.assistantProvider == "api" ? 2 : 0);
        m_ai.providerCombo.SelectedIndex(idx);
        m_ai.cliBoxEdit.Text(winrt::hstring(mortalsc::Utf8ToWide(cfg.assistantCliCommand)));
        m_ai.apiUrlBox.Text(winrt::hstring(mortalsc::Utf8ToWide(cfg.assistantApiBaseUrl)));
        m_ai.apiModelBox.Text(winrt::hstring(mortalsc::Utf8ToWide(cfg.assistantApiModel)));
        m_ai.apiKeyBox.Password(winrt::hstring(mortalsc::Utf8ToWide(cfg.assistantApiKey)));
        static const uint32_t kTimeouts[] = { 30'000u, 60'000u, 120'000u, 300'000u, 600'000u };
        int ti = 2;
        for (int i = 0; i < 5; ++i)
        {
            if (cfg.assistantTimeoutMs == kTimeouts[i]) { ti = i; break; }
        }
        m_ai.timeoutCombo.SelectedIndex(ti);
        m_ai.saveStatus = AssistantPaneUi::SaveStatus::Clean;
        UpdateAssistantSaveStatusText();
    }

    inline void TimelineEditorWindow::UpdateAssistantSaveStatusText()
    {
        // The sentence is rebuilt from the card state (clean / dirty / saved) so a
        // hot language switch covers it like every other derived text.
        if (!m_ai.saveStatusText) return;
        switch (m_ai.saveStatus)
        {
        case AssistantPaneUi::SaveStatus::Dirty:
            m_ai.saveStatusText.Text(winrt::hstring(TrSource(L"有未保存的更改：点击「保存本机配置」后生效")));
            break;
        case AssistantPaneUi::SaveStatus::SavedEnabled:
            m_ai.saveStatusText.Text(winrt::hstring(TrSource(L"已保存到本机配置并生效（密钥以 DPAPI 密文保存）")));
            break;
        case AssistantPaneUi::SaveStatus::SavedDisabled:
            m_ai.saveStatusText.Text(winrt::hstring(TrSource(L"已保存到本机配置；智能助手处于关闭状态（零后台开销）")));
            break;
        default:
            m_ai.saveStatusText.Text(winrt::hstring(L""));
            break;
        }
    }

    inline void TimelineEditorWindow::SaveAssistantConfigFromUi()
    {
        if (!m_ai.enabledCheck || !m_ai.providerCombo) return;
        AppConfig cfg = MakeDefaultAppConfig();
        if (auto r = LoadAppConfig(); r.Ok()) cfg = r.value;
        cfg.assistantEnabled = m_ai.enabledCheck.IsChecked().Value();
        switch (m_ai.providerCombo.SelectedIndex())
        {
        case 1: cfg.assistantProvider = "cli"; break;
        case 2: cfg.assistantProvider = "api"; break;
        default: cfg.assistantProvider = "local"; break;
        }
        cfg.assistantCliCommand = mortalsc::WideToUtf8(m_ai.cliBoxEdit.Text());
        cfg.assistantApiBaseUrl = ai_detail::TrimCopy(mortalsc::WideToUtf8(m_ai.apiUrlBox.Text()));
        cfg.assistantApiModel = ai_detail::TrimCopy(mortalsc::WideToUtf8(m_ai.apiModelBox.Text()));
        cfg.assistantApiKey = mortalsc::WideToUtf8(m_ai.apiKeyBox.Password());
        static const uint32_t kTimeouts[] = { 30'000u, 60'000u, 120'000u, 300'000u, 600'000u };
        const int ti = m_ai.timeoutCombo.SelectedIndex();
        cfg.assistantTimeoutMs = (ti >= 0 && ti < 5) ? kTimeouts[ti] : kAssistantTimeoutDefaultMs;

        auto say = [&](const std::wstring& text)
        {
            if (m_ai.saveStatusText) m_ai.saveStatusText.Text(winrt::hstring(text));
        };
        if (cfg.assistantProvider == "cli" && ai_detail::TrimCopy(cfg.assistantCliCommand).empty())
        {
            say(TrSource(L"请填写 CLI 代理命令（例如 mortalsc-mcp.exe serve --bridge）"));
            return;
        }
        if (cfg.assistantProvider == "api")
        {
            // Same rules as the v0.13 speech API (https only, loopback http,
            // no userinfo / whitespace): reject before anything is written so
            // an invalid endpoint never reaches the saved configuration.
            const ErrorInfo apiErr = ValidateAssistantApiConfig(cfg.assistantApiBaseUrl, cfg.assistantApiModel, cfg.assistantApiKey);
            if (!apiErr.Ok())
            {
                say(TrSource(L"API 配置无效：") + mortalsc::Utf8ToWide(apiErr.message));
                return;
            }
        }
        if (m_host.automation)
        {
            // Smoke mode never rewrites the user's configuration file.
            say(TrSource(L"自动化模式：配置未写入磁盘"));
            UpdateAssistantPane();
            return;
        }
        const ErrorInfo err = SaveAppConfig(cfg);
        if (!err.Ok())
        {
            say(TrSource(L"保存失败：") + mortalsc::Utf8ToWide(err.message));
            LogError("[assistant] config save failed: " + err.message);
            return;
        }
        m_ai.saveStatus = cfg.assistantEnabled ? AssistantPaneUi::SaveStatus::SavedEnabled : AssistantPaneUi::SaveStatus::SavedDisabled;
        UpdateAssistantSaveStatusText();
        LogInfo(std::string("[assistant] config saved provider=") + cfg.assistantProvider + " enabled=" +
                (cfg.assistantEnabled ? "true" : "false"));
        RefreshAssistantEnvironment();
        UpdateAssistantBridge();
        UpdateAssistantPane();
    }

    inline void TimelineEditorWindow::ReloadAssistantConfigFromDisk()
    {
        if (m_closed || !m_constructed) return;
        // Saved values become the truth: pending (unsaved) edits of the config
        // card are replaced by what the main window wrote.
        LoadAssistantConfigIntoUi();
        RefreshAssistantEnvironment();
        UpdateAssistantBridge();
        UpdateAssistantPane();
    }

    inline bool TimelineEditorWindow::VerifyAssistantProviderUiForTest(std::string& detailOut)
    {
        namespace x = te::xaml;
        if (!m_ai.providerCombo || !m_ai.cliBox || !m_ai.apiBox || !m_ai.cliBoxEdit ||
            !m_ai.apiUrlBox || !m_ai.apiModelBox || !m_ai.apiKeyBox || !m_ai.saveStatusText)
        {
            detailOut = "missing_controls";
            return false;
        }
        auto vis = [](x::UIElement const& el) { return el.Visibility() == x::Visibility::Visible; };

        // Start from default (local): both provider-specific boxes hidden.
        m_ai.providerCombo.SelectedIndex(0);
        UpdateAssistantPane();
        const bool localOk = !vis(m_ai.cliBox) && !vis(m_ai.apiBox);

        // Switching to CLI (without saving yet) reveals cliBox and hides apiBox.
        m_ai.providerCombo.SelectedIndex(1);
        UpdateAssistantPane();
        const bool cliVisOk = vis(m_ai.cliBox) && !vis(m_ai.apiBox);
        m_ai.cliBoxEdit.Text(winrt::hstring(L""));
        SaveAssistantConfigFromUi();
        const std::string cliEmptyMsg = mortalsc::WideToUtf8(m_ai.saveStatusText.Text());
        const bool cliEmptyRejected = cliEmptyMsg.find("CLI") != std::string::npos;
        m_ai.cliBoxEdit.Text(winrt::hstring(L"mortalsc-mcp.exe serve --bridge"));
        SaveAssistantConfigFromUi();
        const std::string cliSaveMsg = mortalsc::WideToUtf8(m_ai.saveStatusText.Text());
        // zh "自动化模式" / en "Automation mode" (smoke runs force zh, the check stays language-agnostic)
        const bool cliValidAccepted = cliSaveMsg.find("\xE8\x87\xAA\xE5\x8A\xA8\xE5\x8C\x96\xE6\xA8\xA1\xE5\xBC\x8F") != std::string::npos ||
                                      cliSaveMsg.find("Automation mode") != std::string::npos;

        // Switching to API (without saving yet) reveals apiBox and hides cliBox.
        m_ai.providerCombo.SelectedIndex(2);
        UpdateAssistantPane();
        const bool apiVisOk = !vis(m_ai.cliBox) && vis(m_ai.apiBox);
        // Plain HTTP remote endpoint must be rejected by UI validation.
        m_ai.apiUrlBox.Text(winrt::hstring(L"http://api.example.com/v1"));
        m_ai.apiModelBox.Text(winrt::hstring(L"demo-model"));
        m_ai.apiKeyBox.Password(winrt::hstring(L"sk-smoke-test"));
        SaveAssistantConfigFromUi();
        const std::string apiBadMsg = mortalsc::WideToUtf8(m_ai.saveStatusText.Text());
        const bool apiBadRejected = apiBadMsg.find("https://") != std::string::npos;
        // Valid HTTPS endpoint passes validation (automation mode skips disk write).
        m_ai.apiUrlBox.Text(winrt::hstring(L"https://api.example.com/v1"));
        SaveAssistantConfigFromUi();
        const std::string apiGoodMsg = mortalsc::WideToUtf8(m_ai.saveStatusText.Text());
        const bool apiGoodAccepted = apiGoodMsg.find("\xE8\x87\xAA\xE5\x8A\xA8\xE5\x8C\x96\xE6\xA8\xA1\xE5\xBC\x8F") != std::string::npos ||
                                     apiGoodMsg.find("Automation mode") != std::string::npos;

        // Restore UI controls to saved config state.
        LoadAssistantConfigIntoUi();
        UpdateAssistantPane();

        const bool ok = localOk && cliVisOk && cliEmptyRejected && cliValidAccepted &&
                        apiVisOk && apiBadRejected && apiGoodAccepted;
        detailOut = std::string("local=") + (localOk ? "1" : "0") +
                    " cli_vis=" + (cliVisOk ? "1" : "0") +
                    " cli_empty_rej=" + (cliEmptyRejected ? "1" : "0") +
                    " cli_ok=" + (cliValidAccepted ? "1" : "0") +
                    " api_vis=" + (apiVisOk ? "1" : "0") +
                    " api_bad_rej=" + (apiBadRejected ? "1" : "0") +
                    " api_ok=" + (apiGoodAccepted ? "1" : "0");
        return ok;
    }
} // namespace mortalsc::ui
