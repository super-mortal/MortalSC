#pragma once

// ---------------------------------------------------------------------------
// v0.15 智能助手 (editing assistant) — logic half, header-only, included at the
// bottom of TimelineEditorWindow.h before TimelineEditorAssistantUi.h.
//
// Threading
//   UI thread     owns EditHistory, the round tracker, the pane and the bridge
//                 lifecycle. CommitAssistantWriteOnUi is the ONLY place where an
//                 assistant write enters the history.
//   round thread  one per assistant round (AssistantRoundWorker); it never
//                 dereferences `this`. It reads the mutex-guarded
//                 AssistantSharedState and posts every UI apply through the
//                 DispatcherQueue, waiting on a promise (bounded, cancellable).
//   pipe thread   McpBridgeServer's connection thread (CLI provider) only
//                 reads frames and hands each request to the bridge worker
//                 (AssistantBridgeWorkerLoop), which runs the very same
//                 CallAssistantToolOnWorker path.
//
// Transaction
//   Every write tool call is validated against the published revision
//   (EditHistory::Generation()) AND the snapshot identity (the m_timeline
//   pointer, which catches live gestures). A stale write is rejected with
//   REVISION_CONFLICT and never reaches the history; a round's writes coalesce
//   into ONE history snapshot (AssistantRoundTracker) so「撤销本轮」or a single
//   Ctrl+Z restores it. A manual edit between two assistant writes breaks the
//   coalescing (the round stays step-by-step undoable through Ctrl+Z).
//
// Zero background cost
//   Nothing is started while the assistant is disabled; the named-pipe bridge is
//   only created for the CLI provider while a project is open.
// ---------------------------------------------------------------------------

namespace mortalsc::ui
{
    namespace ai_detail
    {
        inline std::string TrimCopy(const std::string& s)
        {
            size_t a = 0;
            size_t b = s.size();
            while (a < b && static_cast<unsigned char>(s[a]) <= ' ') ++a;
            while (b > a && static_cast<unsigned char>(s[b - 1]) <= ' ') --b;
            return s.substr(a, b - a);
        }

        inline std::string LowerCopy(const std::string& s)
        {
            std::string out(s);
            for (char& ch : out)
            {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            return out;
        }

        inline bool ContainsAny(const std::string& hay, std::initializer_list<const char*> needles)
        {
            for (const char* n : needles)
            {
                if (n && hay.find(n) != std::string::npos) return true;
            }
            return false;
        }

        inline std::string TruncateUtf8(const std::string& s, size_t maxBytes)
        {
            if (s.size() <= maxBytes) return s;
            // Do not cut inside a multi-byte sequence.
            size_t cut = maxBytes;
            while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
            return s.substr(0, cut) + "\xE2\x80\xA6";   // "…"
        }

        inline int64_t SecTo100(double s) { return static_cast<int64_t>(std::llround(s * 1.0e7)); }

        inline bool ArgSec(const JsonValue& args, const char* key, double& out)
        {
            const JsonValue* v = args.Find(key);
            if (!v || !v->IsNumber() || !std::isfinite(v->numberVal)) return false;
            out = v->numberVal;
            return true;
        }

        inline std::string ReplaceAllCopy(std::string text, const std::string& from, const std::string& to)
        {
            if (from.empty()) return text;
            size_t pos = 0;
            while ((pos = text.find(from, pos)) != std::string::npos)
            {
                text.replace(pos, from.size(), to);
                pos += to.size();
            }
            return text;
        }

        // True while `state` still belongs to the project session a worker
        // started against (the generation changes whenever a project is
        // opened); false for a null state, which is treated as "no session".
        template <typename State>
        inline bool SessionMatches(const std::shared_ptr<State>& state, uint64_t sessionGen)
        {
            if (!state) return false;
            std::lock_guard<std::mutex> lk(state->mutex);
            return state->sessionGen == sessionGen;
        }

        // Derives the time range the UI inspection pointer should highlight for
        // a tool call (from its arguments); -1 = leave the pointer alone.
        inline void DeriveInspectionRange(const std::string& name, const JsonValue& args, int64_t duration100ns,
            AssistantStepRecord& step)
        {
            double start = -1.0;
            double end = -1.0;
            const JsonValue* cue = args.Find("cue");
            const JsonValue* cueSrc = (cue && cue->IsObject()) ? cue : nullptr;
            double at = 0.0;
            const bool hasAt = ArgSec(args, "atSec", at);
            const std::string op = args.GetString("op");
            if (name == mcp::kToolTimelineCut)
            {
                if (op == "delete_range")
                {
                    ArgSec(args, "startSec", start);
                    ArgSec(args, "endSec", end);
                }
                else if (hasAt)
                {
                    double dur = -1.0;
                    ArgSec(args, "durationSec", dur);
                    if (op == "insert_black" || op == "insert_freeze")
                    {
                        start = at;
                        end = at + (dur > 0.0 ? dur : 1.0);
                    }
                    else
                    {
                        start = at - 0.5;
                        end = at + 0.5;
                    }
                }
            }
            else if (name == mcp::kToolSubtitleWrite)
            {
                if (cueSrc)
                {
                    ArgSec(*cueSrc, "startSec", start);
                    ArgSec(*cueSrc, "endSec", end);
                }
            }
            else if (name == mcp::kToolSubtitleAlign)
            {
                ArgSec(args, "startSec", start);
                ArgSec(args, "endSec", end);
                if (start < 0.0 && end < 0.0) return;
                if (start < 0.0) start = 0.0;
                if (end <= start) end = static_cast<double>(duration100ns) / 1.0e7;
            }
            else if (name == mcp::kToolEditMotion || name == mcp::kToolEditPrivacy)
            {
                double dur = -1.0;
                ArgSec(args, "durationSec", dur);
                if (hasAt)
                {
                    start = at;
                    end = at + (dur > 0.0 ? dur : 1.0);
                }
                else
                {
                    return;   // remove / update ops without a time: keep the pointer
                }
            }
            else if (name == mcp::kToolSynthSfx)
            {
                if (!hasAt) return;
                start = at;
                end = at + 1.0;
            }
            else if (name == mcp::kToolCanvasSnapshot)
            {
                if (!hasAt) return;
                start = at - 0.25;
                end = at + 0.25;
            }
            else
            {
                return;
            }
            if (end <= start) return;
            if (start < 0.0) start = 0.0;
            const double durSec = static_cast<double>(duration100ns) / 1.0e7;
            if (durSec > 0.0 && end > durSec) end = durSec;
            if (end <= start) return;
            step.inspectStart100ns = SecTo100(start);
            step.inspectEnd100ns = SecTo100(end);
        }

        inline const char* kAssistantSystemPrompt =
            "You are the editing assistant embedded in MortalSC, a Windows screen-recording video editor. "
            "You change the user's project ONLY through the provided tools. Rules: (1) call get_project_summary "
            "first and echo its `revision` in every write tool; (2) after a persisted write use the new `revision` "
            "returned in the result for the next write; (3) prefer few, precise tool calls, never more than 12 "
            "turns; (4) when a tool answers REVISION_CONFLICT re-read the project and retry once; (5) finish with "
            "a short plain-text summary in Simplified Chinese of what you changed and what the user can undo with "
            "one Ctrl+Z. Never invent tool names.";
    } // namespace ai_detail

    // =======================================================================
    // Configuration / snapshot
    // =======================================================================

    inline void TimelineEditorWindow::RefreshAssistantEnvironment()
    {
        if (!m_aiState) return;
        AppConfig cfg = MakeDefaultAppConfig();
        if (auto r = LoadAppConfig(); r.Ok()) cfg = r.value;
        SpeechTranscribeOptions speech{};
        speech.languageTag = cfg.speechLanguage.empty() ? std::string("zh-CN") : cfg.speechLanguage;
        speech.filterFillers = true;
        bool speechConfigured = false;
        std::string hint;
        if (cfg.speechChannel == "api" && cfg.speechApiEnabled)
        {
            speech.channel = SpeechRecognitionChannel::ExternalCompatibleApi;
            speech.apiConfig.enabled = true;
            speech.apiConfig.endpointUrl = cfg.speechApiEndpoint;
            speech.apiConfig.model = cfg.speechApiModel.empty() ? std::string("whisper-1") : cfg.speechApiModel;
            speech.apiConfig.apiKey = cfg.speechApiKey;
            const ErrorInfo err = ValidateSpeechApiConfig(speech.apiConfig);
            speechConfigured = err.Ok();
            hint = err.Ok() ? "compatible speech API configured (v0.13 speech settings)"
                            : "speech API settings incomplete: " + err.message;
        }
        else
        {
            speech.channel = SpeechRecognitionChannel::WindowsOffline;
            const WindowsSpeechPackReport report = ProbeWindowsSpeechLanguagePacks();
            speechConfigured = HasWindowsSpeechLanguagePack(report, speech.languageTag);
            hint = speechConfigured
                ? ("Windows offline speech language pack installed for " + speech.languageTag)
                : ("Windows offline speech language pack missing for " + speech.languageTag +
                   "; install it in the Windows speech settings or switch the v0.13 speech channel to the compatible API");
        }
        std::lock_guard<std::mutex> lk(m_aiState->mutex);
        m_aiState->speech = speech;
        m_aiState->speechConfigured = speechConfigured;
        m_aiState->speechStatusHint = hint;
    }

    inline void TimelineEditorWindow::PublishAssistantSnapshot()
    {
        if (!m_aiState) return;
        std::lock_guard<std::mutex> lk(m_aiState->mutex);
        m_aiState->timeline = m_timeline;
        m_aiState->revision = m_history.HasState() ? m_history.Generation() : 0;
        m_aiState->packageDirUtf8 = m_packageDirUtf8;
        m_aiState->projectName = m_projectName;
        m_aiState->projectOpen = !m_packageDirUtf8.empty();
    }

    inline TimelineEditorWindow::AssistantRoundConfig TimelineEditorWindow::LoadAssistantConfig() const
    {
        AssistantRoundConfig cfg;
        AppConfig c = MakeDefaultAppConfig();
        if (auto r = LoadAppConfig(); r.Ok()) c = r.value;
        cfg.provider = m_aiAutomationOverride && !m_aiAutomationProvider.empty() ? m_aiAutomationProvider : c.assistantProvider;
        if (cfg.provider != "cli" && cfg.provider != "api") cfg.provider = "local";
        cfg.cliCommand = c.assistantCliCommand;
        cfg.apiBaseUrl = c.assistantApiBaseUrl;
        cfg.apiModel = c.assistantApiModel;
        cfg.apiKey = c.assistantApiKey;
        cfg.timeoutMs = std::min(std::max(c.assistantTimeoutMs, kAssistantTimeoutMinMs), kAssistantTimeoutMaxMs);
        return cfg;
    }

    inline bool TimelineEditorWindow::AssistantEnabled() const
    {
        if (m_aiAutomationOverride) return m_aiAutomationEnabled;
        auto r = LoadAppConfig();
        return r.Ok() && r.value.assistantEnabled;
    }

    inline void TimelineEditorWindow::SetAssistantEnabledForTest(bool enabled)
    {
        m_aiAutomationOverride = true;
        m_aiAutomationEnabled = enabled;
        UpdateAssistantBridge();
        UpdateAssistantPane();
    }

    inline void TimelineEditorWindow::SetAssistantProviderForTest(const std::string& provider)
    {
        m_aiAutomationOverride = true;
        m_aiAutomationProvider = (provider == "cli" || provider == "api") ? provider : std::string("local");
        RefreshAssistantEnvironment();
        UpdateAssistantBridge();
        UpdateAssistantPane();
    }

    inline bool TimelineEditorWindow::AssistantUnconfiguredForTest() const noexcept
    {
        return !AssistantEnabled() && !m_aiBridge.Running() && !m_aiRoundRunning.load();
    }

    // =======================================================================
    // Transaction: the UI-thread apply
    // =======================================================================

    inline Result<EditTimeline> TimelineEditorWindow::CommitAssistantWriteOnUi(
        const std::shared_ptr<const EditTimeline>& snapshot, uint64_t revision, EditTimeline next, const std::string& toolName)
    {
        if (m_closed || m_closingStarted || !m_history.HasState() || !m_timeline)
        {
            return Result<EditTimeline>::Failure(ErrorCode::Cancelled,
                "CANCELLED: the editor is closing; nothing was persisted");
        }
        if (!snapshot || revision != m_history.Generation())
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidState,
                "REVISION_CONFLICT: the timeline changed since it was read (revision " + std::to_string(revision) +
                " vs current " + std::to_string(m_history.Generation()) + "); call get_project_summary again. Nothing was persisted.");
        }
        if (m_timeline != snapshot)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidState,
                "REVISION_CONFLICT: a manual edit is pending (live gesture not committed yet); nothing was persisted.");
        }
        // Close live gestures that started on the same state (no-op unless one
        // is open), then re-check so the assistant write is the single new entry.
        if (m_speedCommitTimer) m_speedCommitTimer.Stop();
        CommitLiveSpeed();
        CommitMotionLive();
        CommitSceneLive();
        CommitSubtitleLive();
        if (revision != m_history.Generation() || m_timeline != snapshot)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidState,
                "REVISION_CONFLICT: the timeline changed while committing; nothing was persisted.");
        }
        auto nextPtr = std::make_shared<const EditTimeline>(std::move(next));
        m_aiRound.OnAssistantCommit(m_history, nextPtr);
        m_timeline = nextPtr;
        m_dirty = true;
        AfterTimelineChanged(true);
        ScheduleSave();
        UpdateToolbarState();
        LogInfo("[assistant] " + toolName + " persisted (revision " + std::to_string(m_history.Generation()) +
                ", round writes " + std::to_string(m_aiRound.WriteCount()) + ")");
        return Result<EditTimeline>::Success(*nextPtr);
    }

    // =======================================================================
    // Worker-side tool path (round thread / bridge pipe thread)
    // =======================================================================

    inline McpToolResult TimelineEditorWindow::CallAssistantToolOnWorker(
        const std::shared_ptr<AssistantSharedState>& state, const te::dqns::DispatcherQueue& dq,
        const std::weak_ptr<TimelineEditorWindow>& weak, const std::shared_ptr<te_detail::AliveToken>& alive,
        const std::shared_ptr<std::atomic<bool>>& cancel, const std::string& name, const JsonValue& args,
        std::chrono::steady_clock::time_point deadline, bool inlineOnUiThread, AssistantStepRecord& stepOut)
    {
        namespace chr = std::chrono;
        stepOut = AssistantStepRecord{};
        stepOut.tool = name;
        stepOut.argsSummary = McpSummarizeArguments(args);
        const auto t0 = chr::steady_clock::now();
        auto finish = [&](McpToolResult r) {
            stepOut.ok = r.ok;
            stepOut.code = r.errorCode;
            stepOut.summary = ai_detail::TruncateUtf8(r.text, 600);
            stepOut.durationMs = chr::duration<double, std::milli>(chr::steady_clock::now() - t0).count();
            stepOut.persisted = r.ok && r.structured.IsObject() && r.structured.GetBool("persisted", false);
            stepOut.conflicted = !r.ok && r.errorCode == mcp::kErrRevisionConflict;
            return r;
        };
        if (!state) return finish(McpToolResult::Fail(mcp::kErrInternal, "assistant state is unavailable"));
        if (cancel && cancel->load()) return finish(McpToolResult::Fail(mcp::kErrCancelled, "cancelled before the tool call started"));

        std::shared_ptr<const EditTimeline> snapshot;
        McpToolContext ctx;
        uint64_t sessionGen = 0;
        {
            std::lock_guard<std::mutex> lk(state->mutex);
            if (state->shuttingDown) return finish(McpToolResult::Fail(mcp::kErrCancelled, "CANCELLED: the editor is shutting down"));
            snapshot = state->timeline;
            ctx.revision = state->revision;
            ctx.packageDirUtf8 = state->packageDirUtf8;
            ctx.speech = state->speech;
            ctx.speechConfigured = state->speechConfigured;
            ctx.speechStatusHint = state->speechStatusHint;
            sessionGen = state->sessionGen;
            if (cancel) state->inFlight.push_back(cancel);
        }
        struct Unregister
        {
            std::shared_ptr<AssistantSharedState> state;
            std::shared_ptr<std::atomic<bool>> cancel;
            ~Unregister()
            {
                if (!cancel || !state) return;
                std::lock_guard<std::mutex> lk(state->mutex);
                auto& v = state->inFlight;
                for (auto it = v.begin(); it != v.end(); ++it)
                {
                    if (it->get() == cancel.get()) { v.erase(it); break; }
                }
            }
        } unregister{ state, cancel };
        // The project session generation changes whenever another project is
        // opened: a call that started against the previous project must never
        // commit into the new one, whatever revision numbers it carries.
        auto sessionChanged = [&]() {
            std::lock_guard<std::mutex> lk(state->mutex);
            return state->sessionGen != sessionGen;
        };

        ctx.timeline = snapshot ? *snapshot : EditTimeline{};
        ctx.profileDirUtf8 = GetConfigDirUtf8();
        ctx.renderSnapshot = MakeMcpSnapshotRenderer(ctx.packageDirUtf8, ctx.profileDirUtf8);
        ctx.cancelFlag = cancel.get();
        ctx.deadline = deadline;
        const int64_t duration100ns = ctx.timeline.Duration100ns();
        const uint64_t revision = ctx.revision;

        McpApplyFn apply = [&](EditTimeline nextIn, const std::string& toolName) -> Result<EditTimeline> {
            if (cancel && cancel->load())
            {
                return Result<EditTimeline>::Failure(ErrorCode::Cancelled, "CANCELLED: the round was cancelled; nothing was persisted");
            }
            if (sessionChanged())
            {
                return Result<EditTimeline>::Failure(ErrorCode::Cancelled, "CANCELLED: another project was opened; nothing was persisted");
            }
            if (inlineOnUiThread)
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load())
                {
                    return Result<EditTimeline>::Failure(ErrorCode::Cancelled, "CANCELLED: the editor closed; nothing was persisted");
                }
                return self->CommitAssistantWriteOnUi(snapshot, revision, std::move(nextIn), toolName);
            }
            auto payload = std::make_shared<EditTimeline>(std::move(nextIn));
            auto promise = std::make_shared<std::promise<Result<EditTimeline>>>();
            // Set when the worker stops waiting (cancel / shutdown / timeout):
            // the queued apply then refuses so a reported "nothing was
            // persisted" is always true.
            auto abandoned = std::make_shared<std::atomic<bool>>(false);
            auto fut = promise->get_future();
            bool posted = false;
            try
            {
                posted = dq.TryEnqueue([weak, alive, promise, payload, snapshot, revision, toolName, cancel, abandoned, state, sessionGen]() {
                    Result<EditTimeline> r = Result<EditTimeline>::Failure(ErrorCode::Cancelled,
                        "CANCELLED: the editor closed; nothing was persisted");
                    bool otherProject = false;
                    {
                        std::lock_guard<std::mutex> lk(state->mutex);
                        otherProject = state->sessionGen != sessionGen;
                    }
                    if (abandoned->load() || (cancel && cancel->load()))
                    {
                        r = Result<EditTimeline>::Failure(ErrorCode::Cancelled,
                            "CANCELLED: the round was cancelled; nothing was persisted");
                    }
                    else if (otherProject)
                    {
                        r = Result<EditTimeline>::Failure(ErrorCode::Cancelled,
                            "CANCELLED: another project was opened; nothing was persisted");
                    }
                    else if (auto self = weak.lock(); self && alive->alive.load())
                    {
                        r = self->CommitAssistantWriteOnUi(snapshot, revision, std::move(*payload), toolName);
                    }
                    promise->set_value(std::move(r));
                });
            }
            catch (...)
            {
                posted = false;
            }
            if (!posted)
            {
                abandoned->store(true);
                return Result<EditTimeline>::Failure(ErrorCode::Cancelled,
                    "CANCELLED: the editor is shutting down; nothing was persisted");
            }
            // Bounded wait: the cancel flag and the shutdown flag cut it short.
            const auto waitUntil = chr::steady_clock::now() + chr::seconds(10);
            while (fut.wait_for(chr::milliseconds(50)) != std::future_status::ready)
            {
                bool stopping = false;
                {
                    std::lock_guard<std::mutex> lk(state->mutex);
                    stopping = state->shuttingDown;
                }
                if ((cancel && cancel->load()) || stopping || chr::steady_clock::now() > waitUntil)
                {
                    abandoned->store(true);
                    return Result<EditTimeline>::Failure(ErrorCode::Cancelled,
                        "CANCELLED: the editor did not apply the write in time; nothing was persisted");
                }
            }
            return fut.get();
        };

        McpToolRegistry registry = McpToolRegistry::Builtin();
        McpToolResult r = ExecuteMcpToolCall(registry, name, args, ctx, apply);
        if (r.ok && r.structured.IsObject() && r.structured.GetBool("persisted", false))
        {
            // The apply has returned, so the UI thread has already published the
            // new revision: hand it to the agent without a second read.
            uint64_t newRevision = 0;
            {
                std::lock_guard<std::mutex> lk(state->mutex);
                newRevision = state->revision;
            }
            McpAnnotateCommittedRevision(r, newRevision);
        }
        ai_detail::DeriveInspectionRange(name, args, duration100ns, stepOut);
        return finish(r);
    }

    inline McpToolResult TimelineEditorWindow::AssistantCallWithStep(
        const std::shared_ptr<AssistantSharedState>& state, const te::dqns::DispatcherQueue& dq,
        const std::weak_ptr<TimelineEditorWindow>& weak, const std::shared_ptr<te_detail::AliveToken>& alive,
        const std::shared_ptr<std::atomic<bool>>& cancel, const AssistantRoundConfig& /*cfg*/, const std::string& name,
        const JsonValue& args, AssistantStepRecord& stepOut, std::chrono::steady_clock::time_point deadline, bool inlineOnUiThread)
    {
        McpToolResult r = CallAssistantToolOnWorker(state, dq, weak, alive, cancel, name, args, deadline, inlineOnUiThread, stepOut);
        LogInfo(std::string("[assistant] tool ") + name + (r.ok ? " ok" : (" failed " + r.errorCode)) +
                " (" + std::to_string(static_cast<long long>(stepOut.durationMs)) + " ms)" +
                (stepOut.persisted ? " persisted" : "") + " args=" + stepOut.argsSummary);
        return r;
    }

    // =======================================================================
    // Rounds
    // =======================================================================

    inline void TimelineEditorWindow::ClearAssistantSteps()
    {
        m_aiRound.ClearSteps();
        m_aiStepDetails.clear();
        m_aiStepsKey.clear();
        UpdateAssistantSteps();
    }

    inline void TimelineEditorWindow::AppendAssistantStep(AssistantStepRecord step)
    {
        if (step.inspectStart100ns >= 0 && step.inspectEnd100ns >= step.inspectStart100ns)
        {
            m_timelineCtl.SetInspectionRange(step.inspectStart100ns, step.inspectEnd100ns);
        }
        m_aiRound.AddStep(std::move(step));
        UpdateAssistantPane();
    }

    inline void TimelineEditorWindow::StartAssistantRound(const std::string& promptUtf8)
    {
        StartAssistantRoundInternal(promptUtf8, false);
    }

    inline void TimelineEditorWindow::StartAssistantRoundInternal(const std::string& promptUtf8, bool inlineOnUiThread)
    {
        if (m_aiRoundRunning.load() || m_closingStarted || m_closed || !m_timeline) return;
        const std::string prompt = ai_detail::TrimCopy(promptUtf8);
        if (prompt.empty())
        {
            SetStatus("请输入本轮指令");
            return;
        }
        if (!AssistantEnabled())
        {
            SetStatus("智能助手未启用：请在左侧「智能助手」页勾选启用并保存本机配置");
            if (!inlineOnUiThread) SwitchLeftPaneTab(2);
            return;
        }
        AssistantRoundConfig cfg = LoadAssistantConfig();
        if (cfg.provider == "cli" && ai_detail::TrimCopy(cfg.cliCommand).empty())
        {
            SetStatus("请先在本机配置中填写 CLI 代理命令（例如 mortalsc-mcp.exe serve --bridge）");
            if (!inlineOnUiThread) SwitchLeftPaneTab(2);
            return;
        }
        if (cfg.provider == "api")
        {
            // Same security rules as the saved configuration (https only,
            // loopback http, no userinfo / control characters): a stale or
            // hand-edited config never sends the key to an invalid endpoint.
            const ErrorInfo apiErr = ValidateAssistantApiConfig(cfg.apiBaseUrl, cfg.apiModel, cfg.apiKey);
            if (!apiErr.Ok())
            {
                SetStatus("API 配置无效：" + apiErr.message + "（请在左侧「智能助手」页修正并保存本机配置）");
                if (!inlineOnUiThread) SwitchLeftPaneTab(2);
                return;
            }
        }
        RefreshAssistantEnvironment();
        m_aiRound.Begin();
        ClearAssistantSteps();
        m_aiFinalText.clear();
        m_aiLastError.clear();
        m_aiLastOk = false;
        m_aiLastCancelled = false;
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        auto done = std::make_shared<std::atomic<bool>>(false);
        m_aiRoundCancel = cancel;
        m_aiRoundDone = done;
        m_aiRoundRunning.store(true);
        if (m_aiThread.joinable() && m_aiThread.get_id() != std::this_thread::get_id()) m_aiThread.join();
        const std::string playheadLabel = WideToUtf8(te::TeFormatTimecode(m_playhead100ns));
        UpdateAssistantPane();
        SetStatus("智能助手：正在处理本轮指令…（期间可手动编辑；手动编辑后本轮需逐步 Ctrl+Z 撤销）");
        LogInfo("[assistant] round start provider=" + cfg.provider + " prompt=" + ai_detail::TruncateUtf8(prompt, 160));
        if (inlineOnUiThread)
        {
            AssistantRoundWorker(weak_from_this(), m_alive, m_aiState, m_dq, cancel, cfg, prompt, playheadLabel, true);
            return;
        }
        m_aiThread = std::thread([weak = weak_from_this(), alive = m_alive, state = m_aiState, dq = m_dq, cancel, done, cfg, prompt, playheadLabel]()
        {
            AssistantRoundWorker(weak, alive, state, dq, cancel, cfg, prompt, playheadLabel, false);
            done->store(true);
        });
    }

    inline void TimelineEditorWindow::CancelAssistantRound()
    {
        if (!m_aiRoundRunning.load()) return;
        if (m_aiRoundCancel) m_aiRoundCancel->store(true);
        if (m_aiState)
        {
            std::lock_guard<std::mutex> lk(m_aiState->mutex);
            for (const auto& flag : m_aiState->inFlight)
            {
                if (flag) flag->store(true);
            }
        }
        SetStatus("正在取消智能助手本轮…");
        LogInfo("[assistant] cancel requested");
        UpdateAssistantPane();
    }

    inline void TimelineEditorWindow::FinishAssistantRound(bool ok, bool cancelled, const std::string& text,
        const std::string& lastErrorCode)
    {
        if (!m_aiRoundRunning.load()) return;
        m_aiRoundRunning.store(false);
        // Close the coalescing window: a later bridge write is its own history
        // entry. CanUndoRound keeps working until the timeline moves on.
        m_aiRound.End();
        m_aiLastOk = ok;
        m_aiLastCancelled = cancelled;
        m_aiLastError = lastErrorCode;
        if (!text.empty()) m_aiFinalText = text;
        else if (m_aiFinalText.empty()) m_aiFinalText = cancelled ? "本轮已取消。" : (ok ? "本轮完成。" : "本轮失败。");
        if (m_aiThread.joinable() && m_aiThread.get_id() != std::this_thread::get_id()) m_aiThread.join();
        m_aiRoundCancel.reset();
        const std::string summary = "步骤 " + std::to_string(m_aiRound.StepCount()) + " · 写入 " + std::to_string(m_aiRound.WriteCount());
        if (cancelled) SetStatus("已取消智能助手本轮（" + summary + "）");
        else if (!ok) SetStatus("智能助手本轮失败（" + summary + "）：" + ai_detail::TruncateUtf8(m_aiFinalText, 160));
        else SetStatus("智能助手本轮完成（" + summary + (m_aiRound.CanUndoRound(m_history) ? "，可撤销本轮" : "") + "）");
        LogInfo("[assistant] round finished ok=" + std::string(ok ? "true" : "false") + " cancelled=" +
                std::string(cancelled ? "true" : "false") + " " + summary);
        UpdateAssistantPane();
    }

    inline void TimelineEditorWindow::UndoAssistantRound()
    {
        if (m_aiRoundRunning.load()) return;
        CommitLiveSpeed();
        CommitMotionLive();
        CommitSceneLive();
        CommitSubtitleLive();
        if (!m_aiRound.CanUndoRound(m_history))
        {
            SetStatus("本轮无法整体撤销（期间有手动编辑或已被撤销），可用 Ctrl+Z 逐步撤销");
            UpdateAssistantPane();
            return;
        }
        if (!m_history.Undo())
        {
            SetStatus("没有可撤销的操作");
            return;
        }
        m_timeline = m_history.Current();
        m_dirty = true;
        m_timelineCtl.ClearInspectionRange();
        AfterTimelineChanged(true);
        ScheduleSave();
        SetStatus("已撤销本轮助手修改（一次 Ctrl+Z 还原为一个历史快照）");
        LogInfo("[assistant] round undone");
        UpdateAssistantPane();
    }

    inline TimelineEditorWindow::AssistantRoundOutcome TimelineEditorWindow::RunAssistantRoundForTest(const std::string& promptUtf8)
    {
        StartAssistantRoundInternal(promptUtf8, true);
        return AssistantRoundOutcomeForTest();
    }

    inline void TimelineEditorWindow::StartAssistantRoundForTest(const std::string& promptUtf8)
    {
        StartAssistantRoundInternal(promptUtf8, false);
    }

    inline TimelineEditorWindow::AssistantRoundOutcome TimelineEditorWindow::AssistantRoundOutcomeForTest() const
    {
        AssistantRoundOutcome out;
        out.ok = m_aiLastOk && !m_aiLastCancelled;
        out.cancelled = m_aiLastCancelled;
        out.steps = m_aiRound.StepCount();
        out.writes = m_aiRound.WriteCount();
        out.undoRoundAvailable = m_aiRound.CanUndoRound(m_history);
        out.finalText = m_aiFinalText;
        out.lastErrorCode = m_aiLastError;
        return out;
    }

    inline bool TimelineEditorWindow::UndoAssistantRoundForTest()
    {
        UndoAssistantRound();
        return true;
    }

    inline std::string TimelineEditorWindow::CallAssistantToolForTest(const std::string& toolName, const std::string& argsJsonUtf8,
        bool* persistedOut, std::string* textOut)
    {
        JsonValue args = JsonValue::MakeObject();
        if (!argsJsonUtf8.empty())
        {
            std::string err;
            if (!ParseJson(argsJsonUtf8, args, &err)) return std::string("INVALID_PARAMS: ") + err;
            if (!args.IsObject()) return "INVALID_PARAMS: arguments must be a JSON object";
        }
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        AssistantStepRecord step;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kAssistantTimeoutDefaultMs);
        McpToolResult r = CallAssistantToolOnWorker(m_aiState, m_dq, weak_from_this(), m_alive, cancel, toolName, args, deadline, true, step);
        AppendAssistantStep(step);
        if (!r.ok) m_aiLastError = r.errorCode;
        if (persistedOut) *persistedOut = step.persisted;
        if (textOut) *textOut = r.text;
        return r.ok ? std::string() : r.errorCode;
    }

    // =======================================================================
    // The round worker (static: never touches `this`)
    // =======================================================================

    inline void TimelineEditorWindow::AssistantRoundWorker(
        std::weak_ptr<TimelineEditorWindow> weak, std::shared_ptr<te_detail::AliveToken> alive,
        std::shared_ptr<AssistantSharedState> state, te::dqns::DispatcherQueue dq, std::shared_ptr<std::atomic<bool>> cancel,
        AssistantRoundConfig cfg, std::string promptUtf8, std::string playheadLabelUtf8, bool inlineOnUiThread)
    {
        namespace chr = std::chrono;
        const auto start = chr::steady_clock::now();
        const auto deadline = start + chr::milliseconds(cfg.timeoutMs);
        std::string finalText;
        std::string lastError;
        bool ok = true;
        size_t writes = 0;
        // Project session generation at round start: every UI callback posted
        // by this worker is dropped once another project has been opened, so
        // no step / status / finish of the old round reaches the new project.
        uint64_t sessionGen = 0;
        if (state) {
            std::lock_guard<std::mutex> lk(state->mutex);
            sessionGen = state->sessionGen;
        }
        auto staleSession = [&]() { return !ai_detail::SessionMatches(state, sessionGen); };
        // Every text that may echo the API's own words goes through the same
        // redaction as the v0.13 speech API before it reaches the UI / log.
        auto redact = [&](const std::string& s) { return RedactSecretsInText(s, cfg.apiKey); };

        auto post = [&](std::function<void(TimelineEditorWindow&)> fn)
        {
            if (inlineOnUiThread)
            {
                if (auto self = weak.lock(); self && alive->alive.load() && !staleSession()) fn(*self);
                return;
            }
            dq.TryEnqueue([weak, alive, fn, state, sessionGen]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load()) return;
                if (!ai_detail::SessionMatches(state, sessionGen)) return;
                fn(*self);
            });
        };
        auto readRevision = [&]() {
            std::lock_guard<std::mutex> lk(state->mutex);
            return state->revision;
        };
        auto stopping = [&]() {
            bool s = false;
            {
                std::lock_guard<std::mutex> lk(state->mutex);
                s = state->shuttingDown;
            }
            return s;
        };
        auto call = [&](const std::string& name, const JsonValue& args) -> McpToolResult {
            AssistantStepRecord step;
            McpToolResult r = AssistantCallWithStep(state, dq, weak, alive, cancel, cfg, name, args, step, deadline, inlineOnUiThread);
            if (step.persisted) ++writes;
            if (!r.ok) lastError = r.errorCode;
            post([step](TimelineEditorWindow& w) { w.AppendAssistantStep(step); });
            return r;
        };
        auto cancelled = [&]() {
            return (cancel && cancel->load()) || !alive->alive.load() || stopping() || chr::steady_clock::now() > deadline;
        };
        auto timedOut = [&]() { return chr::steady_clock::now() > deadline; };

        try
        {
            if (cfg.provider == "local")
            {
                // ------------------------------------------------------------------
                // Built-in demo script: the same tool path the real providers use,
                // no process / no network. Keyword-selective so the prompt matters.
                // ------------------------------------------------------------------
                const std::string key = ai_detail::LowerCopy(promptUtf8);
                const bool wantSplit = key.empty() || ai_detail::ContainsAny(key, { "分割", "切开", "切割", "split", "cut", "剪" });
                const bool wantSubtitle = key.empty() || ai_detail::ContainsAny(key, { "字幕", "subtitle", "caption", "文案", "标题" });
                const bool wantSnapshot = key.empty() || ai_detail::ContainsAny(key, { "快照", "截图", "snapshot", "画面", "看看" });
                JsonValue a = JsonValue::MakeObject();
                a["includeSources"] = JsonValue::MakeBool(false);
                a["includeMarkers"] = JsonValue::MakeBool(false);
                McpToolResult summary = call(mcp::kToolGetProjectSummary, a);
                if (!summary.ok)
                {
                    ok = false;
                    finalText = "读取项目摘要失败：" + summary.text;
                }
                else
                {
                    std::ostringstream out;
                    out << "【内置演示脚本】" << ai_detail::TruncateUtf8(summary.text, 220) << "\n";
                    const double durationSec = summary.structured.GetNumber("durationSec", 0.0);
                    const JsonValue* clips = summary.structured.Find("clips");
                    if (wantSplit && clips && clips->IsArray() && !clips->arrayVal.empty() && !cancelled())
                    {
                        const JsonValue& first = clips->arrayVal.front();
                        const std::string clipId = first.GetString("id");
                        const double cs = first.GetNumber("startSec", 0.0);
                        const double ce = first.GetNumber("endSec", 0.0);
                        if (!clipId.empty() && ce - cs >= 1.0)
                        {
                            JsonValue s = JsonValue::MakeObject();
                            s["revision"] = JsonValue::MakeNumber(static_cast<double>(readRevision()));
                            s["op"] = JsonValue::MakeString("split");
                            s["clipId"] = JsonValue::MakeString(clipId);
                            s["atSec"] = JsonValue::MakeNumber(std::round((cs + (ce - cs) * 0.5) * 100.0) / 100.0);
                            McpToolResult r = call(mcp::kToolTimelineCut, s);
                            out << (r.ok ? "· 已在首个片段中点分割（一次历史快照）\n" : "· 分割未执行：" + r.text + "\n");
                            if (!r.ok) ok = false;
                        }
                        else
                        {
                            out << "· 首个片段过短（< 1 s），跳过分割\n";
                        }
                    }
                    if (wantSubtitle && durationSec >= 1.0 && !cancelled())
                    {
                        JsonValue s = JsonValue::MakeObject();
                        s["revision"] = JsonValue::MakeNumber(static_cast<double>(readRevision()));
                        s["op"] = JsonValue::MakeString("add");
                        JsonValue cue = JsonValue::MakeObject();
                        cue["startSec"] = JsonValue::MakeNumber(std::round(durationSec * 0.2 * 100.0) / 100.0);
                        cue["endSec"] = JsonValue::MakeNumber(std::round(durationSec * 0.8 * 100.0) / 100.0);
                        cue["primary"] = JsonValue::MakeString("智能助手演示字幕（可撤销本轮）");
                        cue["secondary"] = JsonValue::MakeString("Demo cue added by the assistant (undo the round with one Ctrl+Z)");
                        s["cue"] = std::move(cue);
                        McpToolResult r = call(mcp::kToolSubtitleWrite, s);
                        out << (r.ok ? "· 已添加一条双语演示字幕\n" : "· 字幕未添加：" + r.text + "\n");
                        if (!r.ok) ok = false;
                    }
                    if (wantSnapshot && durationSec > 0.05 && !cancelled())
                    {
                        JsonValue s = JsonValue::MakeObject();
                        s["atSec"] = JsonValue::MakeNumber(std::round(durationSec * 0.5 * 100.0) / 100.0);
                        s["maxWidth"] = JsonValue::MakeNumber(640.0);
                        McpToolResult r = call(mcp::kToolCanvasSnapshot, s);
                        out << (r.ok ? "· 已输出画面快照：" + r.structured.GetString("path") + "\n" : "· 快照未生成：" + r.text + "\n");
                    }
                    finalText = out.str();
                    if (lastError == mcp::kErrRevisionConflict)
                    {
                        finalText += "注意：检测到时间线在本轮期间被手动修改，冲突的写入未生效。";
                    }
                }
            }
            else if (cfg.provider == "cli")
            {
                // ------------------------------------------------------------------
                // Local CLI agent: the command talks to this editor through the
                // authenticated named-pipe bridge (mortalsc-mcp.exe serve --bridge);
                // every tool call it makes is logged as a step by the bridge handler.
                // ------------------------------------------------------------------
                std::string err;
                bool cliTimedOut = false;
                std::string out = AssistantCliRun(cfg, promptUtf8, *cancel, err, cliTimedOut);
                if (cliTimedOut)
                {
                    ok = false;
                    finalText = "CLI 代理超过单轮超时（" + std::to_string(cfg.timeoutMs / 1000) + " s），已终止；已完成的步骤保留在本轮记录中。";
                }
                else if (!err.empty())
                {
                    ok = false;
                    finalText = "CLI 代理运行失败：" + err;
                }
                else
                {
                    finalText = ai_detail::TrimCopy(out).empty()
                        ? "CLI 代理已结束（无文本输出）。它发起的工具调用通过本机 MCP 桥接执行，见上方步骤记录。"
                        : ai_detail::TruncateUtf8(ai_detail::TrimCopy(out), 2000);
                }
            }
            else
            {
                // ------------------------------------------------------------------
                // Compatible Tool-Calling API: in-process WinHTTP loop (<= 12 turns).
                // ------------------------------------------------------------------
                constexpr int kMaxTurns = 12;
                JsonValue messages = JsonValue::MakeArray();
                JsonValue sys = JsonValue::MakeObject();
                sys["role"] = JsonValue::MakeString("system");
                sys["content"] = JsonValue::MakeString(ai_detail::kAssistantSystemPrompt);
                messages.Push(std::move(sys));
                JsonValue usr = JsonValue::MakeObject();
                usr["role"] = JsonValue::MakeString("user");
                usr["content"] = JsonValue::MakeString(promptUtf8 + "\n\n[context] playhead " + playheadLabelUtf8 +
                    "; the project is edited only through the MortalSC tools below.");
                messages.Push(std::move(usr));
                JsonValue tools = JsonValue::MakeArray();
                for (const McpToolDefinition& def : McpServerHandler::BuiltinDefinitions())
                {
                    JsonValue t = JsonValue::MakeObject();
                    t["type"] = JsonValue::MakeString("function");
                    JsonValue f = JsonValue::MakeObject();
                    f["name"] = JsonValue::MakeString(def.name);
                    f["description"] = JsonValue::MakeString(def.description);
                    f["parameters"] = def.inputSchema;
                    t["function"] = std::move(f);
                    tools.Push(std::move(t));
                }
                bool haveFinal = false;
                for (int turn = 0; turn < kMaxTurns && !cancelled(); ++turn)
                {
                    JsonValue body = JsonValue::MakeObject();
                    body["model"] = JsonValue::MakeString(cfg.apiModel);
                    body["messages"] = messages;
                    body["tools"] = tools;
                    body["tool_choice"] = JsonValue::MakeString("auto");
                    body["stream"] = JsonValue::MakeBool(false);
                    body["temperature"] = JsonValue::MakeNumber(0.2);
                    std::string err;
                    std::string resp = AssistantApiChatTurn(cfg, SerializeJson(body, 0), *cancel, err);
                    if (resp.empty())
                    {
                        ok = false;
                        finalText = "API 请求失败：" + err;
                        break;
                    }
                    JsonValue j;
                    std::string perr;
                    if (!ParseJson(resp, j, &perr))
                    {
                        ok = false;
                        finalText = "API 返回的不是合法 JSON：" + perr;
                        break;
                    }
                    const JsonValue* choices = j.Find("choices");
                    const JsonValue* msg = (choices && choices->IsArray() && !choices->arrayVal.empty())
                        ? choices->arrayVal.front().Find("message") : nullptr;
                    if (!msg || !msg->IsObject())
                    {
                        ok = false;
                        finalText = "API 返回缺少 choices[0].message：" + ai_detail::TruncateUtf8(redact(resp), 300);
                        break;
                    }
                    const JsonValue* tcs = msg->Find("tool_calls");
                    if (tcs && tcs->IsArray() && !tcs->arrayVal.empty())
                    {
                        JsonValue assistant = *msg;
                        assistant["role"] = JsonValue::MakeString("assistant");
                        messages.Push(std::move(assistant));
                        for (const JsonValue& tc : tcs->arrayVal)
                        {
                            if (cancelled()) break;
                            const std::string id = tc.GetString("id");
                            const JsonValue* fn = tc.Find("function");
                            const std::string name = fn ? fn->GetString("name") : std::string();
                            const std::string rawArgs = fn ? fn->GetString("arguments") : std::string();
                            JsonValue reply = JsonValue::MakeObject();
                            reply["role"] = JsonValue::MakeString("tool");
                            reply["tool_call_id"] = JsonValue::MakeString(id);
                            JsonValue args = JsonValue::MakeObject();
                            std::string aerr;
                            if (!rawArgs.empty() && !ParseJson(rawArgs, args, &aerr))
                            {
                                lastError = "INVALID_PARAMS";
                                reply["content"] = JsonValue::MakeString("ERROR INVALID_PARAMS: arguments are not valid JSON: " + aerr);
                                messages.Push(std::move(reply));
                                continue;
                            }
                            McpToolResult r = call(name, args);
                            reply["content"] = JsonValue::MakeString(r.ok ? r.text : ("ERROR " + r.errorCode + ": " + r.text));
                            messages.Push(std::move(reply));
                        }
                        continue;
                    }
                    // Final answer
                    const JsonValue* content = msg->Find("content");
                    if (content && content->IsString()) finalText = content->stringVal;
                    else if (content && content->IsArray())
                    {
                        for (const JsonValue& part : content->arrayVal)
                        {
                            if (part.GetString("type") == "text") finalText += part.GetString("text");
                        }
                    }
                    haveFinal = true;
                    break;
                }
                if (!haveFinal)
                {
                    ok = false;
                    if (timedOut() && !(cancel && cancel->load())) finalText = "API 本轮超过单轮超时，已停止。";
                    else if (!finalText.empty()) { /* keep the API error text */ }
                    else finalText = "达到最大工具轮数（12），本轮停止。";
                }
            }
        }
        catch (const std::exception& e)
        {
            ok = false;
            finalText = std::string("本轮异常：") + e.what();
        }
        catch (...)
        {
            ok = false;
            finalText = "本轮发生未知异常";
        }
        const bool wasCancelled = (cancel && cancel->load()) || !alive->alive.load() || stopping() || staleSession();
        if (wasCancelled) ok = false;
        // Redact first, then truncate: a key cut in half would defeat redaction.
        if (!finalText.empty()) finalText = ai_detail::TruncateUtf8(redact(finalText), 4000);
        post([ok, wasCancelled, finalText, lastError](TimelineEditorWindow& w)
        {
            w.FinishAssistantRound(ok, wasCancelled, finalText, lastError);
        });
    }

    // =======================================================================
    // Compatible Tool-Calling API transport (WinHTTP, in-process)
    // =======================================================================

    inline std::string TimelineEditorWindow::AssistantApiChatTurn(const AssistantRoundConfig& cfg, const std::string& bodyJson,
        const std::atomic<bool>& cancel, std::string& errorOut)
    {
        errorOut.clear();
        // The v0.13 speech-API rules (https only, loopback http, no userinfo,
        // no whitespace / control characters in URL or key) are enforced here
        // as well as in the config dialog: a hand-edited config file never
        // sends the key to an endpoint that fails them.
        const ErrorInfo cfgErr = ValidateAssistantApiConfig(cfg.apiBaseUrl, cfg.apiModel, cfg.apiKey);
        if (!cfgErr.Ok())
        {
            errorOut = cfgErr.message;
            return {};
        }
        // Every error text may quote the server's response: scrub the key first.
        auto redact = [&](const std::string& s) { return RedactSecretsInText(s, cfg.apiKey); };
        std::string url = ai_detail::TrimCopy(cfg.apiBaseUrl);
        while (url.size() > 1 && url.back() == '/') url.pop_back();
        if (url.empty())
        {
            errorOut = "API Base URL 为空";
            return {};
        }
        static const std::string kSuffix = "/chat/completions";
        if (url.size() < kSuffix.size() || url.compare(url.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) url += kSuffix;
        const std::wstring wUrl = Utf8ToWide(url);
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t scheme[16]{};
        wchar_t host[256]{};
        wchar_t path[2048]{};
        uc.lpszScheme = scheme;
        uc.dwSchemeLength = 16;
        uc.lpszHostName = host;
        uc.dwHostNameLength = 256;
        uc.lpszUrlPath = path;
        uc.dwUrlPathLength = 2048;
        if (!WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.size()), 0, &uc) || uc.dwHostNameLength == 0)
        {
            errorOut = "无法解析 API 地址（需为 http(s)://host/path 形式）：" + SanitizeEndpointForDisplay(url);
            return {};
        }
        struct HInternet
        {
            HINTERNET h{ nullptr };
            ~HInternet() { if (h) WinHttpCloseHandle(h); }
        };
        HInternet session{ WinHttpOpen(L"MortalSC/0.15", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0) };
        if (!session.h)
        {
            errorOut = "WinHttpOpen 失败 (" + std::to_string(GetLastError()) + ")";
            return {};
        }
        const int timeoutMs = static_cast<int>(std::min<uint32_t>(cfg.timeoutMs, 120'000u));
        WinHttpSetTimeouts(session.h, 5000, 5000, std::min(timeoutMs, 30000), timeoutMs);
        HInternet connect{ WinHttpConnect(session.h, std::wstring(uc.lpszHostName, uc.dwHostNameLength).c_str(), uc.nPort, 0) };
        if (!connect.h)
        {
            errorOut = "WinHttpConnect 失败 (" + std::to_string(GetLastError()) + ")";
            return {};
        }
        const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        const std::wstring pathAndQuery(uc.lpszUrlPath, uc.dwUrlPathLength);
        HInternet request{ WinHttpOpenRequest(connect.h, L"POST", pathAndQuery.c_str(), nullptr, WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES, flags) };
        if (!request.h)
        {
            errorOut = "WinHttpOpenRequest 失败 (" + std::to_string(GetLastError()) + ")";
            return {};
        }
        std::string headers = "Content-Type: application/json\r\n";
        if (!cfg.apiKey.empty()) headers += "Authorization: Bearer " + cfg.apiKey + "\r\n";
        if (cancel.load())
        {
            errorOut = "已取消";
            return {};
        }
        std::string body = bodyJson;
        const std::wstring wHeaders = Utf8ToWide(headers);
        if (!WinHttpSendRequest(request.h, wHeaders.c_str(), static_cast<DWORD>(-1L), body.empty() ? nullptr : static_cast<LPVOID>(body.data()),
                static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0))
        {
            errorOut = "WinHttpSendRequest 失败 (" + std::to_string(GetLastError()) + ")";
            return {};
        }
        if (!WinHttpReceiveResponse(request.h, nullptr))
        {
            errorOut = "WinHttpReceiveResponse 失败 (" + std::to_string(GetLastError()) + ")";
            return {};
        }
        if (cancel.load())
        {
            errorOut = "已取消";
            return {};
        }
        DWORD status = 0;
        DWORD statusSize = sizeof(status);
        WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
            &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
        std::string resp;
        for (;;)
        {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(request.h, &avail))
            {
                errorOut = "WinHttpQueryDataAvailable 失败 (" + std::to_string(GetLastError()) + ")";
                return {};
            }
            if (avail == 0) break;
            std::string chunk(avail, '\0');
            DWORD read = 0;
            if (!WinHttpReadData(request.h, chunk.data(), avail, &read))
            {
                errorOut = "WinHttpReadData 失败 (" + std::to_string(GetLastError()) + ")";
                return {};
            }
            resp.append(chunk.data(), read);
            if (cancel.load())
            {
                errorOut = "已取消";
                return {};
            }
            if (resp.size() > 16u * 1024u * 1024u)
            {
                errorOut = "API 响应过大（> 16 MB）";
                return {};
            }
        }
        if (status != 200)
        {
            // Some gateways echo the request's Authorization header in error bodies.
            // Redact before truncating so a secret cut across the boundary is never leaked.
            errorOut = "HTTP " + std::to_string(status) + "：" + ai_detail::TruncateUtf8(redact(resp), 300);
            return {};
        }
        return resp;
    }

    // =======================================================================
    // Local CLI agent transport (CreateProcess, UTF-8 pipes, bounded)
    // =======================================================================

    inline std::string TimelineEditorWindow::AssistantCliRun(const AssistantRoundConfig& cfg, const std::string& promptUtf8,
        const std::atomic<bool>& cancel, std::string& errorOut, bool& timedOut)
    {
        namespace chr = std::chrono;
        errorOut.clear();
        timedOut = false;
        std::string cmd = ai_detail::TrimCopy(cfg.cliCommand);
        if (cmd.empty())
        {
            errorOut = "CLI 代理命令为空";
            return {};
        }
        // `{prompt}` in the template becomes ONE safely quoted command-line
        // argument (CommandLineToArgvW rules), so quotes / backslashes in the
        // prompt can neither split nor inject arguments; without the
        // placeholder the prompt travels on stdin and no shell ever sees it.
        std::string substituted;
        const bool promptOnStdin = !SubstitutePromptTemplateArg(cmd, promptUtf8, substituted);
        if (!promptOnStdin) cmd = substituted;
        struct Handle
        {
            HANDLE h{ nullptr };
            void Close()
            {
                if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
                h = nullptr;
            }
            ~Handle() { Close(); }
        };
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        Handle outR, outW, errR, errW, inR, inW;
        if (!CreatePipe(&outR.h, &outW.h, &sa, 0) || !CreatePipe(&errR.h, &errW.h, &sa, 0))
        {
            errorOut = "CreatePipe 失败 (" + std::to_string(GetLastError()) + ")";
            return {};
        }
        SetHandleInformation(outR.h, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(errR.h, HANDLE_FLAG_INHERIT, 0);
        if (promptOnStdin)
        {
            if (!CreatePipe(&inR.h, &inW.h, &sa, 0))
            {
                errorOut = "CreatePipe(stdin) 失败 (" + std::to_string(GetLastError()) + ")";
                return {};
            }
            SetHandleInformation(inW.h, HANDLE_FLAG_INHERIT, 0);
        }
        else
        {
            inR.h = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
        }
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdInput = inR.h;
        si.hStdOutput = outW.h;
        si.hStdError = errW.h;
        PROCESS_INFORMATION pi{};
        // UTF-8 -> UTF-16 (never a byte-wise char copy, which would turn every
        // non-ASCII character of a Chinese install / project path into U+FFxx).
        std::wstring cmdText = Utf8ToWide(cmd);
        std::vector<wchar_t> cmdBuf(cmdText.begin(), cmdText.end());
        cmdBuf.push_back(L'\0');
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const std::wstring workDir = std::filesystem::path(exePath).parent_path().wstring();
        const BOOL created = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
            workDir.c_str(), &si, &pi);
        // The child owns its copies now; drop ours so the pipes close with the child.
        outW.Close();
        errW.Close();
        inR.Close();
        if (!created)
        {
            errorOut = "CreateProcess 失败 (" + std::to_string(GetLastError()) + ")：" + cmd;
            return {};
        }
        Handle proc{ pi.hProcess };
        Handle thread{ pi.hThread };
        std::string outBuf;
        std::string errBuf;
        std::atomic<int> readersDone{ 0 };
        auto reader = [](HANDLE h, std::string* buf, std::atomic<int>* done)
        {
            char tmp[4096];
            DWORD n = 0;
            constexpr size_t kCap = 8u * 1024u * 1024u;
            bool full = false;
            for (;;)
            {
                if (!ReadFile(h, tmp, sizeof(tmp), &n, nullptr) || n == 0) break;
                if (!full)
                {
                    buf->append(tmp, n);
                    if (buf->size() > kCap)
                    {
                        full = true;
                        buf->resize(kCap);
                    }
                }
                // Past the cap the pipe is still drained so the child never
                // blocks on a full anonymous pipe (it ends by itself / timeout).
            }
            done->fetch_add(1);
        };
        std::thread tOut(reader, outR.h, &outBuf, &readersDone);
        std::thread tErr(reader, errR.h, &errBuf, &readersDone);
        if (promptOnStdin)
        {
            const std::string data = promptUtf8 + "\n";
            DWORD written = 0;
            WriteFile(inW.h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
            FlushFileBuffers(inW.h);
            inW.Close();   // EOF for the child
        }
        const auto deadline = chr::steady_clock::now() + chr::milliseconds(cfg.timeoutMs);
        bool killed = false;
        for (;;)
        {
            const DWORD w = WaitForSingleObject(proc.h, 50);
            if (w == WAIT_OBJECT_0) break;
            if (cancel.load())
            {
                TerminateProcess(proc.h, 1);
                killed = true;
                break;
            }
            if (chr::steady_clock::now() > deadline)
            {
                TerminateProcess(proc.h, 1);
                killed = true;
                timedOut = true;
                break;
            }
        }
        // Readers finish when the child's write ends close; bound the wait in
        // case a grandchild inherited the handles.
        for (int i = 0; i < 150 && readersDone.load() < 2; ++i) std::this_thread::sleep_for(chr::milliseconds(20));
        if (readersDone.load() < 2)
        {
            CancelSynchronousIo(tOut.native_handle());
            CancelSynchronousIo(tErr.native_handle());
        }
        if (tOut.joinable()) tOut.join();
        if (tErr.joinable()) tErr.join();
        if (!errBuf.empty()) LogInfo("[assistant] cli stderr: " + ai_detail::TruncateUtf8(errBuf, 500));
        if (killed && !timedOut) errorOut = "已取消";
        return outBuf;
    }

    // =======================================================================
    // Local MCP bridge (named pipe, CLI provider only)
    // =======================================================================

    inline void TimelineEditorWindow::UpdateAssistantBridge()
    {
        const AssistantRoundConfig cfg = LoadAssistantConfig();
        const bool want = AssistantEnabled() && cfg.provider == "cli" && !m_packageDirUtf8.empty() && !m_closingStarted && !m_closed;
        if (want && !m_aiBridge.Running()) StartAssistantBridge();
        else if (!want && m_aiBridge.Running()) StopAssistantBridge();
    }

    inline void TimelineEditorWindow::StartAssistantBridge()
    {
        if (m_aiBridge.Running() || m_closingStarted || m_closed) return;
        if (!McpBridgeShouldRun(!m_packageDirUtf8.empty(), true)) return;
        auto weak = weak_from_this();
        auto alive = m_alive;
        auto state = m_aiState;
        auto dq = m_dq;
        const AssistantRoundConfig cfg = LoadAssistantConfig();
        auto handler = std::make_shared<McpServerHandler>(
            []() { return McpServerHandler::BuiltinDefinitions(); },
            [weak, alive, state, dq, cfg](const std::string& name, const JsonValue& args,
                const std::shared_ptr<std::atomic<bool>>& cancelFlag) -> McpToolResult
            {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(cfg.timeoutMs);
                // Capture the project session generation BEFORE running the tool
                // so a project switch during the call drops the stale step card.
                uint64_t sessionGen = 0;
                if (state) { std::lock_guard<std::mutex> lk(state->mutex); sessionGen = state->sessionGen; }
                AssistantStepRecord step;
                McpToolResult r = CallAssistantToolOnWorker(state, dq, weak, alive, cancelFlag, name, args, deadline, false, step);
                dq.TryEnqueue([weak, alive, state, sessionGen, step]()
                {
                    auto self = weak.lock();
                    if (!self || !alive->alive.load() || !ai_detail::SessionMatches(state, sessionGen)) return;
                    self->AppendAssistantStep(step);
                });
                return r;
            });
        m_aiBridgeHandler = handler;
        // Requests are executed on a dedicated worker thread, never on the
        // pipe thread: the pipe keeps reading while a tool call runs, so
        // notifications/cancelled reaches the in-flight call immediately and
        // Stop() never waits on a handler that itself waits for the UI thread.
        auto queue = std::make_shared<AssistantBridgeQueue>();
        m_aiBridgeQueue = queue;
        auto bridgeHandler = [queue](const JsonValue& message, const std::shared_ptr<std::atomic<bool>>& cancel,
            const McpBridgeServer::Reply& reply)
        {
            bool stopped = false;
            {
                std::lock_guard<std::mutex> lk(queue->mutex);
                if (queue->stop)
                {
                    stopped = true;
                }
                else
                {
                    queue->items.push_back(AssistantBridgeQueue::Item{ message, cancel, reply });
                }
            }
            if (stopped)
            {
                // Always call reply("") OUTSIDE queue->mutex: reply("") calls
                // McpBridgeServer::Impl::DispatchNext(), which can synchronously
                // re-enter bridgeHandler when additional requests are queued.
                reply("");
                return;
            }
            queue->cv.notify_one();
        };
        ErrorInfo err = m_aiBridge.Start(bridgeHandler, m_projectName);
        if (!err.Ok())
        {
            LogError("[assistant] MCP bridge failed to start: " + err.message);
            StopAssistantBridge();
            return;
        }
        m_aiBridgeThread = std::thread([queue, handler]()
        {
            AssistantBridgeWorkerLoop(queue, handler);
        });
        LogInfo("[assistant] MCP bridge listening on " + m_aiBridge.Endpoint().pipeName + " (current user only, project " +
                m_projectName + ")");
        auto dacl = m_aiBridge.DescribeDacl();
        if (dacl.Ok()) LogInfo("[assistant] bridge pipe DACL: " + dacl.value);
        UpdateAssistantPane();
    }

    // Static (touches no member of the window): executes the queued bridge
    // requests one at a time and ALWAYS answers each one, so the server's
    // bookkeeping (one in-flight request per connection) can never jam on a
    // message that produced no response (e.g. a notification carrying an id).
    inline void TimelineEditorWindow::AssistantBridgeWorkerLoop(const std::shared_ptr<AssistantBridgeQueue>& queue,
        const std::shared_ptr<McpServerHandler>& handler)
    {
        struct DoneGuard
        {
            std::shared_ptr<AssistantBridgeQueue> queue;
            ~DoneGuard() { queue->done.store(true); }
        } doneGuard{ queue };
        for (;;)
        {
            AssistantBridgeQueue::Item item;
            bool stopping = false;
            {
                std::unique_lock<std::mutex> lk(queue->mutex);
                queue->cv.wait(lk, [&] { return queue->stop || !queue->items.empty(); });
                stopping = queue->stop;
                if (!stopping)
                {
                    item = std::move(queue->items.front());
                    queue->items.pop_front();
                    queue->current = item.cancel;
                }
            }
            if (stopping)
            {
                // Every request still waiting gets its (empty) reply so the
                // server releases its in-flight slot and the connection
                // retires cleanly; nothing new is executed.
                std::deque<AssistantBridgeQueue::Item> dropped;
                {
                    std::lock_guard<std::mutex> lk(queue->mutex);
                    dropped.swap(queue->items);
                    queue->current.reset();
                }
                for (auto& d : dropped) d.reply("");
                return;
            }
            McpServerHandler::Outcome out;
            try
            {
                out = handler->HandleMessage(item.message, item.cancel);
            }
            catch (const std::exception& e)
            {
                LogError(std::string("[assistant] MCP bridge handler exception: ") + e.what());
            }
            catch (...)
            {
                LogError("[assistant] MCP bridge handler exception: unknown");
            }
            {
                std::lock_guard<std::mutex> lk(queue->mutex);
                queue->current.reset();
            }
            // Always answered: "" when the message produced no response.
            item.reply(out.kind == McpServerHandler::Outcome::Kind::Response ? McpSerializeRpcMessage(out.response) : std::string());
        }
    }

    inline void TimelineEditorWindow::StopAssistantBridge()
    {
        if (m_aiBridgeQueue)
        {
            // 1. Cancel the request the bridge worker is executing right now
            //    (tool calls poll their flag every 50 ms) so the join is short.
            {
                std::lock_guard<std::mutex> lk(m_aiBridgeQueue->mutex);
                m_aiBridgeQueue->stop = true;
                if (m_aiBridgeQueue->current) m_aiBridgeQueue->current->store(true);
            }
            m_aiBridgeQueue->cv.notify_all();
            // 2. Bounded join. The loop holds only shared_ptr state (handler,
            //    queue, the server's Impl via the reply closure), so a detach
            //    after the bound is safe: it answers into a retired connection
            //    and exits without touching the window.
            if (m_aiBridgeThread.joinable() && m_aiBridgeThread.get_id() != std::this_thread::get_id())
            {
                for (int i = 0; i < 150 && !m_aiBridgeQueue->done.load(); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                if (m_aiBridgeQueue->done.load()) m_aiBridgeThread.join();
                else
                {
                    m_aiBridgeThread.detach();
                    LogWarn("[assistant] MCP bridge worker did not stop in time; detached");
                }
            }
            m_aiBridgeQueue.reset();
        }
        if (m_aiBridge.Running())
        {
            m_aiBridge.Stop();
            LogInfo("[assistant] MCP bridge stopped");
        }
        m_aiBridgeHandler.reset();
        if (m_constructed) UpdateAssistantPane();
    }

    inline void TimelineEditorWindow::ShutdownAssistant()
    {
        if (!m_aiState) return;
        {
            std::lock_guard<std::mutex> lk(m_aiState->mutex);
            m_aiState->shuttingDown = true;
            for (const auto& flag : m_aiState->inFlight)
            {
                if (flag) flag->store(true);
            }
        }
        if (m_aiRoundCancel) m_aiRoundCancel->store(true);
        StopAssistantBridge();
        if (m_aiThread.joinable() && m_aiThread.get_id() != std::this_thread::get_id())
        {
            bool done = m_aiRoundDone && m_aiRoundDone->load();
            for (int i = 0; i < 250 && !done; ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                done = m_aiRoundDone && m_aiRoundDone->load();
            }
            if (done) m_aiThread.join();
            else m_aiThread.detach();   // the worker never touches `this` (weak_ptr + shared state only)
        }
    }
} // namespace mortalsc::ui
