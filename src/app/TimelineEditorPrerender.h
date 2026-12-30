// TimelineEditorPrerender.h
// ---------------------------------------------------------------------------
// v0.14 idle pre-render cache — scheduler of the timeline editor.
//
// Every 5 s the editor asks the core scheduler state (AC power, user idle for
// >= 8 s, editor not busy). When a chunk may start, the first uncached chunk
// of the current plan (media clips >= 10 s, cut into <= 30 s frame-aligned
// pieces) is rendered on an IDLE-priority / very-low-memory-priority thread
// with exactly the key inputs `ExportEditTimelineToMp4` hashes, so a later
// export (including an audio-only tweak) decodes the chunk from the cache
// instead of re-rendering it. One job at a time; the job is cancelled and
// joined on project switch and on shutdown; the thread never touches UI state
// (results arrive through the editor's DispatcherQueue like the export).
// ---------------------------------------------------------------------------
#pragma once

namespace mortalsc::ui
{
    inline bool TimelineEditorWindow::PrerenderBusy() const noexcept
    {
        return m_playing || m_exportState == ExportState::Running || m_audioExportState == ExportState::Running ||
            m_bgRunning.load() || m_voJob != nullptr || m_audioAnalysisState.load() == 1 || m_audioPlaying.load() ||
            m_cropDragging || m_cameraDragging || m_visualDragging || m_htmlDragging || m_focusDragging ||
            m_timelineCtl.DragActive() || m_speedLive || m_motionLive || m_sceneLive;
    }

    inline void TimelineEditorWindow::StartPrerenderScheduler()
    {
        if (!m_prerenderTimer) return;
        // Automation runs (smoke modes) never schedule background renders.
        if (m_host.automation) return;
        if (!m_layout.prerenderCacheEnabled) return;   // toolbar toggle off
        m_prerenderTimer.Start();
    }

    inline void TimelineEditorWindow::StopPrerenderScheduler(bool joinWorker)
    {
        if (m_prerenderTimer) m_prerenderTimer.Stop();
        std::shared_ptr<PrerenderJob> job = m_prerenderJob;
        if (job)
        {
            job->cancel.store(true);
            // Cooperative cancel: the render checks the flag per frame.
            for (int i = 0; i < 150 && !job->done.load(); ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        if (joinWorker && m_prerenderThread.joinable() && m_prerenderThread.get_id() != std::this_thread::get_id())
        {
            if (!job || job->done.load()) m_prerenderThread.join();
            else m_prerenderThread.detach();
        }
        m_prerenderRunning.store(false);
        m_prerenderJob.reset();
        ++m_prerenderGen;   // stale completion callbacks are ignored
        m_prerenderPlannedCount = 0;
        m_prerenderCachedCount = 0;
        m_prerenderLastStatus.clear();
    }

    inline void TimelineEditorWindow::PrerenderTick()
    {
        if (m_host.automation || m_closed || m_closingStarted) return;
        if (!m_layout.prerenderCacheEnabled) { if (m_prerenderTimer) m_prerenderTimer.Stop(); return; }
        if (m_prerenderRunning.load()) return;
        // A cancelled worker that did not finish within the bounded wait keeps
        // draining in the background; never start a second one.
        if (m_prerenderJob && !m_prerenderJob->done.load()) return;
        m_prerenderJob.reset();
        if (!m_timeline || m_timeline->clips.empty() || m_packageDirUtf8.empty()) return;
        if (!m_previewOpened && m_framesRendered.load() == 0) return;   // let the editor warm up first
        const PrerenderScheduleState state = QueryPrerenderScheduleState(PrerenderBusy());
        if (!state.CanStart()) return;
        LaunchPrerenderJob();
    }

    inline void TimelineEditorWindow::LaunchPrerenderJob()
    {
        auto job = std::make_shared<PrerenderJob>();
        job->generation = m_prerenderGen.load();
        job->packageDirUtf8 = m_packageDirUtf8;
        job->timeline = m_timeline;   // immutable snapshot (shared_ptr<const EditTimeline>)
        if (!job->timeline) return;
        // Exactly the inputs the export hashes (prerender_cache.h): the current
        // export settings of the editor, the estimate they resolve to, the
        // package manifest and the effective compositor settings.
        TimelineExportOptions options = BuildExportOptions(false, "", true);
        // A project that can take the lossless v0.7 stream-copy fast path never
        // reads the cache (the fast path wins over reuse), so do not spend
        // background time on chunks nobody would use. The real eligibility
        // compares the probed source frame rate; assuming the source runs at
        // the export rate leaves only that one check approximated.
        {
            TimelineExportOptions probe = options;
            probe.estimateOnly = false;
            if (IsTimelineExportFastPathEligible(*job->timeline, probe, probe.fps, 1)) return;
        }
        const Result<TimelineExportEstimate> est = EstimateTimelineExport(*job->timeline, options, m_primaryW, m_primaryH);
        if (!est.Ok()) return;
        const Result<ProjectManifest> man = ReadProjectManifest(m_packageDirUtf8);
        if (!man.Ok()) return;
        const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(
            man.value, options.useCompositorOverride ? &options.compositorOverride : nullptr);
        job->inputs = BuildPrerenderKeyInputs(
            man.value, m_packageDirUtf8, options, est.value, resolved.settings, resolved.legacyCaptureMetadataMissing);

        std::vector<PrerenderSegment> plan = PlanPrerenderSegments(*job->timeline, options.fps);
        size_t cached = 0;
        bool found = false;
        for (PrerenderSegment& ps : plan)
        {
            ps.key = ComputePrerenderSegmentKey(*job->timeline, job->inputs, ps.start100ns, ps.duration100ns);
            if (LookupPrerenderSegment(ps))
            {
                ++cached;
                continue;
            }
            if (!found)
            {
                job->segment = ps;
                found = true;
            }
        }
        job->plannedCount = plan.size();
        job->cachedCount = cached;
        m_prerenderPlannedCount = plan.size();
        m_prerenderCachedCount = cached;
        if (!found) return;   // nothing to plan, or every chunk already cached
        m_prerenderJob = job;
        m_prerenderRunning.store(true);
        UpdateStatusBar();
        LogInfo("[timeline-editor] prerender start: chunk " + std::to_string(cached + 1) + "/" + std::to_string(plan.size()) +
            " at " + std::to_string(static_cast<double>(job->segment.start100ns) / 1e7) + " s, idle " +
            std::to_string(UserIdleMilliseconds()) + " ms");

        auto weak = weak_from_this();
        auto alive = m_alive;
        te::dqns::DispatcherQueue dq = m_dq;
        m_prerenderThread = std::thread([job, weak, alive, dq]()
        {
            // Lowest scheduling and memory priority: the pre-render must never
            // get in the way of the UI thread, playback or a real export.
            (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
            MEMORY_PRIORITY_INFORMATION memPriority{};
            memPriority.MemoryPriority = 1;   // very low
            (void)SetThreadInformation(GetCurrentThread(), ThreadMemoryPriority, &memPriority, sizeof(memPriority));
            PrerenderJobResult result{};
            try
            {
                result = RenderPrerenderSegment(job->packageDirUtf8, *job->timeline, job->inputs, job->segment, &job->cancel, nullptr);
            }
            catch (const std::exception& ex)
            {
                result = PrerenderJobResult{};
                result.error = ErrorInfo::Make(ErrorCode::RuntimeError, std::string(TrS("\u9884\u6E32\u67D3\u7EBF\u7A0B\u5F02\u5E38\uFF1A")) + ex.what());
            }
            catch (...)
            {
                result = PrerenderJobResult{};
                result.error = ErrorInfo::Make(ErrorCode::RuntimeError, TrS("\u9884\u6E32\u67D3\u7EBF\u7A0B\u5F02\u5E38"));
            }
            if (job->cancel.load()) result.cancelled = true;
            job->result = std::move(result);
            job->done.store(true);
            if (!dq || !alive->alive.load()) return;
            dq.TryEnqueue([weak, alive, job]()
            {
                auto self = weak.lock();
                if (!self || !alive->alive.load() || self->m_closed) return;
                self->OnPrerenderFinished(job->generation, job->result.success, job->result.cancelled, job->result.bytes,
                    job->result.error.message);
            });
        });
    }

    inline void TimelineEditorWindow::OnPrerenderFinished(uint64_t generation, bool ok, bool cancelled, uint64_t bytes, const std::string& error)
    {
        if (m_prerenderThread.joinable()) m_prerenderThread.join();   // the worker is done
        m_prerenderRunning.store(false);
        m_prerenderJob.reset();
        if (generation != m_prerenderGen.load()) return;   // project switched: the chunk is still valid in the cache
        if (ok)
        {
            if (m_prerenderCachedCount < m_prerenderPlannedCount) ++m_prerenderCachedCount;
            m_prerenderLastStatus = TrS("\u5DF2\u7F13\u5B58\u9884\u6E32\u67D3\u7247\u6BB5 ") + std::to_string(m_prerenderCachedCount) + "/" +
                std::to_string(m_prerenderPlannedCount) + " (" + FormatPrerenderBytes(bytes) + ")";   // 已缓存预渲染片段 n/m (x MB)
            LogInfo("[timeline-editor] prerender cached: " + std::to_string(m_prerenderCachedCount) + "/" +
                std::to_string(m_prerenderPlannedCount) + " bytes=" + std::to_string(bytes));
        }
        else if (!cancelled)
        {
            LogWarn("[timeline-editor] prerender chunk failed: " + error);
        }
        UpdateStatusBar();
    }
} // namespace mortalsc::ui
