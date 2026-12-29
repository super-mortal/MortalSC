#include "mortalsc/acoustic_pause.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace mortalsc {

namespace {

constexpr int64_t kHnsPerSec = 10'000'000LL;
constexpr int64_t kHnsPerMs = 10'000LL;
constexpr double kDbfsFloor = -120.0;

double RmsToDbfs(double rms) noexcept {
    if (!(rms > 1e-6)) return kDbfsFloor;
    const double db = 20.0 * std::log10(rms);
    return std::max(kDbfsFloor, db);
}

} // namespace

ErrorInfo ValidateAcousticPauseConfig(const AcousticPauseConfig& config) {
    if (config.frameMs < 5 || config.frameMs > 50) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "声学分析帧长必须在 5~50 ms 之间（默认 10 ms）。");
    }
    if (!std::isfinite(config.noiseFloorMarginDb) || config.noiseFloorMarginDb < 0.0 || config.noiseFloorMarginDb > 30.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "自适应底噪裕度必须在 0~30 dB 之间。");
    }
    if (!std::isfinite(config.fixedThresholdDbfs) || config.fixedThresholdDbfs < -90.0 || config.fixedThresholdDbfs > -5.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "固定静音阈值必须在 -90~-5 dBFS 之间。");
    }
    if (!std::isfinite(config.minAdaptiveThresholdDbfs) || !std::isfinite(config.maxAdaptiveThresholdDbfs) ||
        config.minAdaptiveThresholdDbfs > config.maxAdaptiveThresholdDbfs) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "自适应静音阈值上下限无效。");
    }
    if (config.minPauseDurationMs < 150 || config.minPauseDurationMs > 10000) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "最短停顿时长必须在 150~10000 ms 之间（默认 350 ms）。");
    }
    if (config.maxTransientNoiseMs > 100) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "跨杂音容忍时长必须在 0~100 ms 之间（默认 20 ms）。");
    }
    if (config.keepFramesPerSide < kAcousticMinKeepFramesPerSide || config.keepFramesPerSide > kAcousticMaxKeepFramesPerSide) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "两侧对称换气留白必须在 2~4 帧之间。");
    }
    if (!std::isfinite(config.referenceFps) || config.referenceFps < 1.0 || config.referenceFps > 240.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "参考帧率必须在 1~240 fps 之间。");
    }
    if (config.minCutDurationMs > 5000) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "最小裁剪时长参数越界。");
    }
    return ErrorInfo::Success();
}

int64_t ComputeBreathPadding100ns(uint32_t keepFramesPerSide, double referenceFps) noexcept {
    if (keepFramesPerSide == 0 || !(referenceFps > 0.0)) return 0;
    return static_cast<int64_t>(std::llround(
        (static_cast<double>(keepFramesPerSide) / referenceFps) * static_cast<double>(kHnsPerSec)));
}

std::vector<AcousticFrameEnergy> Compute10msFrameEnergies(
    const std::vector<float>& samples,
    uint32_t sampleRate,
    uint32_t frameMs)
{
    std::vector<AcousticFrameEnergy> out;
    if (samples.empty() || sampleRate == 0 || frameMs == 0) return out;

    const size_t frameSamples = std::max<size_t>(
        1, static_cast<size_t>(std::llround(static_cast<double>(sampleRate) * static_cast<double>(frameMs) / 1000.0)));
    const size_t frameCount = (samples.size() + frameSamples - 1) / frameSamples;
    out.reserve(frameCount);

    for (size_t i = 0; i < frameCount; ++i) {
        const size_t s0 = i * frameSamples;
        const size_t s1 = std::min<size_t>(samples.size(), s0 + frameSamples);
        double sumSq = 0.0;
        for (size_t s = s0; s < s1; ++s) {
            const double v = static_cast<double>(samples[s]);
            sumSq += v * v;
        }
        const size_t count = std::max<size_t>(1, s1 - s0);
        const double rms = std::sqrt(sumSq / static_cast<double>(count));

        AcousticFrameEnergy f{};
        f.start100ns = static_cast<int64_t>((static_cast<uint64_t>(s0) * static_cast<uint64_t>(kHnsPerSec)) / sampleRate);
        f.end100ns = static_cast<int64_t>((static_cast<uint64_t>(s1) * static_cast<uint64_t>(kHnsPerSec)) / sampleRate);
        f.rms = rms;
        f.dbfs = RmsToDbfs(rms);
        out.push_back(f);
    }
    return out;
}

uint64_t ComputeTimelineAudioTopologyFingerprint(const EditTimeline& timeline) noexcept {
    // 64-bit FNV-1a over duration, sources, and clips (excludes subtitle/visual-only metadata).
    uint64_t h = 14695981039346656037ULL;
    auto mixBytes = [&](const void* data, size_t len) noexcept {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            h ^= static_cast<uint64_t>(p[i]);
            h *= 1099511628211ULL;
        }
    };
    auto mixI64 = [&](int64_t v) noexcept { mixBytes(&v, sizeof(v)); };
    auto mixStr = [&](const std::string& s) noexcept {
        const uint64_t n = static_cast<uint64_t>(s.size());
        mixBytes(&n, sizeof(n));
        if (!s.empty()) mixBytes(s.data(), s.size());
    };

    mixI64(timeline.Duration100ns());
    mixI64(static_cast<int64_t>(timeline.sources.size()));
    for (const auto& s : timeline.sources) {
        mixStr(s.id);
        mixI64(static_cast<int64_t>(s.kind));
        mixStr(s.path);
        mixI64(s.duration100ns);
    }
    mixI64(static_cast<int64_t>(timeline.clips.size()));
    for (const auto& c : timeline.clips) {
        mixStr(c.id);
        mixI64(static_cast<int64_t>(c.kind));
        mixStr(c.sourceId);
        mixI64(c.sourceIn100ns);
        mixI64(c.sourceOut100ns);
        mixI64(c.timelineStart100ns);
        mixI64(c.duration100ns);
        const int64_t speedScaled = static_cast<int64_t>(std::llround(c.speed * 10000.0));
        mixI64(speedScaled);
    }
    return h == 0 ? 1ULL : h;
}

Result<AcousticPauseReport> AnalyzeAcousticPauses(
    const ExtractedMonoAudio& audio,
    const AcousticPauseConfig& config,
    const EditTimeline* timeline)
{
    ErrorInfo cfgErr = ValidateAcousticPauseConfig(config);
    if (!cfgErr.Ok()) return Result<AcousticPauseReport>::Failure(cfgErr);
    if (audio.sampleRate == 0) {
        return Result<AcousticPauseReport>::Failure(ErrorCode::InvalidArgument, "音频采样率为 0，无法分析。");
    }

    AcousticPauseReport report{};
    report.sampleRate = audio.sampleRate;
    report.frameMs = config.frameMs;
    report.totalDuration100ns = audio.duration100ns > 0
        ? audio.duration100ns
        : static_cast<int64_t>((static_cast<uint64_t>(audio.samples.size()) * static_cast<uint64_t>(kHnsPerSec)) / audio.sampleRate);
    report.padEachSide100ns = ComputeBreathPadding100ns(config.keepFramesPerSide, config.referenceFps);
    if (timeline) {
        report.timelineFingerprint = ComputeTimelineAudioTopologyFingerprint(*timeline);
    }

    report.frames = Compute10msFrameEnergies(audio.samples, audio.sampleRate, config.frameMs);
    if (report.frames.empty()) {
        report.noiseFloorDbfs = kDbfsFloor;
        report.effectiveThresholdDbfs = config.fixedThresholdDbfs;
        return Result<AcousticPauseReport>::Success(std::move(report));
    }

    // Estimate adaptive noise floor from lower energy percentile (15th percentile),
    // and ensure threshold stays meaningfully below speech peak energy when audio has speech.
    std::vector<double> sortedDb;
    sortedDb.reserve(report.frames.size());
    for (const auto& f : report.frames) sortedDb.push_back(f.dbfs);
    std::sort(sortedDb.begin(), sortedDb.end());

    const size_t p15Idx = std::min(sortedDb.size() - 1, (sortedDb.size() * 15) / 100);
    const size_t p90Idx = std::min(sortedDb.size() - 1, (sortedDb.size() * 90) / 100);
    const double rawFloor = sortedDb[p15Idx];
    const double speechLevel = sortedDb[p90Idx];
    report.noiseFloorDbfs = rawFloor;

    if (config.adaptiveThreshold) {
        double thresh = rawFloor + config.noiseFloorMarginDb;
        thresh = std::clamp(thresh, config.minAdaptiveThresholdDbfs, config.maxAdaptiveThresholdDbfs);
        // Guard against raising threshold into quiet speech:
        // - For normal dynamic range (> 12 dB), keep threshold at least 6 dB below p90 speech.
        // - For low-dynamic-range quiet recordings (speech above -90 dBFS digital silence),
        //   still guarantee threshold stays below speechLevel - 3 dB so speech is never
        //   misclassified as whole-timeline silence.
        if (speechLevel > rawFloor + 12.0) {
            thresh = std::min(thresh, speechLevel - 6.0);
        } else if (speechLevel > -90.0) {
            thresh = std::min(thresh, speechLevel - 3.0);
        }
        report.effectiveThresholdDbfs = std::clamp(thresh, -90.0, -5.0);
    } else {
        report.effectiveThresholdDbfs = config.fixedThresholdDbfs;
    }

    // Initial frame classification.
    for (auto& f : report.frames) {
        f.silent = (f.dbfs <= report.effectiveThresholdDbfs);
    }

    // Bridge transient non-silent noise spikes <= maxTransientNoiseMs surrounded by silent frames.
    const size_t maxBridgeFrames = config.maxTransientNoiseMs / config.frameMs;
    if (maxBridgeFrames > 0 && report.frames.size() >= 3) {
        size_t i = 0;
        while (i < report.frames.size()) {
            if (!report.frames[i].silent) {
                ++i;
                continue;
            }
            // Walk to end of current silent run.
            size_t silEnd = i;
            while (silEnd < report.frames.size() && report.frames[silEnd].silent) ++silEnd;
            // Measure following non-silent run.
            size_t noiseEnd = silEnd;
            while (noiseEnd < report.frames.size() && !report.frames[noiseEnd].silent) ++noiseEnd;
            const size_t noiseFrames = noiseEnd - silEnd;
            const int64_t noiseDurMs = (silEnd < noiseEnd && noiseEnd < report.frames.size())
                ? ((report.frames[noiseEnd - 1].end100ns - report.frames[silEnd].start100ns) / kHnsPerMs)
                : 0;
            // Bridge only if bounded on the right by another silent frame AND within maxTransientNoiseMs.
            if (noiseFrames > 0 &&
                noiseEnd < report.frames.size() &&
                report.frames[noiseEnd].silent &&
                noiseFrames <= maxBridgeFrames &&
                noiseDurMs <= static_cast<int64_t>(config.maxTransientNoiseMs))
            {
                for (size_t k = silEnd; k < noiseEnd; ++k) {
                    report.frames[k].silent = true;
                }
                // Continue scanning from current silent run start so multiple adjacent spikes bridge cleanly.
                continue;
            }
            i = noiseEnd;
        }
    }

    // Group contiguous silent frames into pauses >= minPauseDurationMs.
    const int64_t minPause100ns = static_cast<int64_t>(config.minPauseDurationMs) * kHnsPerMs;
    const int64_t minCut100ns = std::max<int64_t>(
        kEditMinClipDuration100ns, static_cast<int64_t>(config.minCutDurationMs) * kHnsPerMs);

    int pauseIndex = 1;
    std::map<std::string, SourcePauseSummary> perSourceMap;
    size_t idx = 0;
    while (idx < report.frames.size()) {
        if (!report.frames[idx].silent) {
            ++idx;
            continue;
        }
        size_t endIdx = idx;
        double sumDb = 0.0;
        double minDb = 0.0;
        while (endIdx < report.frames.size() && report.frames[endIdx].silent) {
            sumDb += report.frames[endIdx].dbfs;
            if (endIdx == idx || report.frames[endIdx].dbfs < minDb) {
                minDb = report.frames[endIdx].dbfs;
            }
            ++endIdx;
        }
        const int64_t start100ns = report.frames[idx].start100ns;
        const int64_t end100ns = report.frames[endIdx - 1].end100ns;
        const int64_t dur100ns = end100ns - start100ns;
        if (dur100ns >= minPause100ns) {
            DetectedPause p{};
            p.id = "pause-" + std::to_string(pauseIndex++);
            p.start100ns = start100ns;
            p.end100ns = end100ns;
            p.duration100ns = dur100ns;
            p.avgDbfs = sumDb / static_cast<double>(endIdx - idx);
            p.minDbfs = minDb;

            const int64_t innerStart = start100ns + report.padEachSide100ns;
            const int64_t innerEnd = end100ns - report.padEachSide100ns;
            if (innerEnd - innerStart >= minCut100ns) {
                p.trimStart100ns = innerStart;
                p.trimEnd100ns = innerEnd;
                p.reducibleDuration100ns = innerEnd - innerStart;
            } else {
                p.trimStart100ns = start100ns;
                p.trimEnd100ns = start100ns;
                p.reducibleDuration100ns = 0;
            }

            std::string srcName = audio.sourceLabel.empty() ? "default" : audio.sourceLabel;
            if (timeline) {
                const int64_t mid = start100ns + dur100ns / 2;
                const EditClip* clip = timeline->ClipAt(mid);
                if (clip) {
                    p.clipId = clip->id;
                    p.sourceId = clip->sourceId.empty() ? ToString(clip->kind) : clip->sourceId;
                    if (const EditMediaSource* src = timeline->FindSource(clip->sourceId)) {
                        srcName = src->displayName.empty() ? src->path : src->displayName;
                    } else if (clip->kind == EditClipKind::Black) {
                        srcName = "黑场";
                    }
                }
            }
            if (p.sourceId.empty()) p.sourceId = "default";

            auto& sum = perSourceMap[p.sourceId];
            if (sum.sourceId.empty()) {
                sum.sourceId = p.sourceId;
                sum.sourceName = srcName;
            }
            sum.pauseCount += 1;
            sum.totalPauseDuration100ns += p.duration100ns;
            sum.reducibleDuration100ns += p.reducibleDuration100ns;

            report.totalPauseDuration100ns += p.duration100ns;
            report.totalReducibleDuration100ns += p.reducibleDuration100ns;
            report.pauses.push_back(std::move(p));
        }
        idx = endIdx;
    }

    for (auto& kv : perSourceMap) {
        report.perSource.push_back(std::move(kv.second));
    }

    return Result<AcousticPauseReport>::Success(std::move(report));
}

Result<PauseTightenPlan> PlanPauseTightenCuts(
    const AcousticPauseReport& report,
    const AcousticPauseConfig& config,
    const std::vector<std::string>* selectedPauseIds)
{
    ErrorInfo cfgErr = ValidateAcousticPauseConfig(config);
    if (!cfgErr.Ok()) return Result<PauseTightenPlan>::Failure(cfgErr);

    std::set<std::string> filterIds;
    const bool useFilter = (selectedPauseIds != nullptr);
    if (useFilter) {
        for (const auto& id : *selectedPauseIds) filterIds.insert(id);
    }

    const int64_t pad = ComputeBreathPadding100ns(config.keepFramesPerSide, config.referenceFps);
    const int64_t minCut = std::max<int64_t>(
        kEditMinClipDuration100ns, static_cast<int64_t>(config.minCutDurationMs) * kHnsPerMs);

    PauseTightenPlan plan{};
    plan.padEachSide100ns = pad;
    plan.timelineFingerprint = report.timelineFingerprint;

    for (const auto& p : report.pauses) {
        if (useFilter) {
            if (filterIds.find(p.id) == filterIds.end()) continue;
        } else if (!p.selected) {
            continue;
        }
        const int64_t cutStart = p.start100ns + pad;
        const int64_t cutEnd = p.end100ns - pad;
        if (cutEnd - cutStart < minCut) continue;

        PauseTightenCut cut{};
        cut.pauseId = p.id;
        cut.start100ns = cutStart;
        cut.end100ns = cutEnd;
        cut.removedDuration100ns = cutEnd - cutStart;
        cut.padEachSide100ns = pad;
        plan.cuts.push_back(std::move(cut));
    }

    std::sort(plan.cuts.begin(), plan.cuts.end(), [](const PauseTightenCut& a, const PauseTightenCut& b) {
        return a.start100ns < b.start100ns;
    });

    // Merge any accidentally overlapping planned cuts defensively.
    std::vector<PauseTightenCut> merged;
    merged.reserve(plan.cuts.size());
    for (const auto& c : plan.cuts) {
        if (!merged.empty() && c.start100ns <= merged.back().end100ns) {
            if (c.end100ns > merged.back().end100ns) {
                merged.back().end100ns = c.end100ns;
                merged.back().removedDuration100ns = merged.back().end100ns - merged.back().start100ns;
            }
        } else {
            merged.push_back(c);
        }
    }
    plan.cuts = std::move(merged);

    // Ensure planned cuts never attempt to reduce the entire timeline below kEditMinClipDuration100ns.
    const int64_t totalDur = report.totalDuration100ns;
    if (totalDur > 0 && !plan.cuts.empty()) {
        std::vector<PauseTightenCut> feasible;
        feasible.reserve(plan.cuts.size());
        int64_t remainingDur = totalDur;
        for (const auto& c : plan.cuts) {
            if (c.removedDuration100ns >= remainingDur - kEditMinClipDuration100ns) {
                ++plan.skippedFullSpanCount;
                continue;
            }
            remainingDur -= c.removedDuration100ns;
            feasible.push_back(c);
        }
        plan.cuts = std::move(feasible);
    }

    plan.affectedPauseCount = plan.cuts.size();
    plan.totalRemoved100ns = 0;
    for (const auto& c : plan.cuts) plan.totalRemoved100ns += c.removedDuration100ns;

    return Result<PauseTightenPlan>::Success(std::move(plan));
}

Result<PauseTightenApplyResult> ApplyPauseTightenToTimelineDetailed(
    const EditTimeline& timeline,
    const PauseTightenPlan& plan)
{
    if (plan.timelineFingerprint != 0 &&
        ComputeTimelineAudioTopologyFingerprint(timeline) != plan.timelineFingerprint) {
        return Result<PauseTightenApplyResult>::Failure(
            ErrorCode::InvalidArgument,
            "时间线在停顿分析后已发生改动，旧停顿计划已失效，请重新分析停顿。");
    }
    PauseTightenApplyResult out{};
    out.timeline = timeline;
    if (plan.cuts.empty()) {
        return Result<PauseTightenApplyResult>::Success(std::move(out));
    }
    const int64_t totalBefore = timeline.Duration100ns();
    if (totalBefore <= 0) {
        return Result<PauseTightenApplyResult>::Failure(ErrorCode::InvalidArgument, "时间线为空，无法收紧停顿。");
    }

    // Apply from right to left so earlier cut coordinates stay valid.
    EditTimeline current = timeline;
    for (auto it = plan.cuts.rbegin(); it != plan.cuts.rend(); ++it) {
        const int64_t curDur = current.Duration100ns();
        const int64_t a = std::clamp<int64_t>(it->start100ns, 0, curDur);
        const int64_t b = std::clamp<int64_t>(it->end100ns, 0, curDur);
        if (b - a < kEditMinClipDuration100ns || b - a >= curDur - kEditMinClipDuration100ns) {
            ++out.skippedCuts;
            continue;
        }
        auto res = RippleDeleteRange(current, a, b);
        if (!res.Ok()) {
            return Result<PauseTightenApplyResult>::Failure(res.error);
        }
        current = std::move(res.value);
        ++out.appliedCuts;
    }
    out.actualRemoved100ns = std::max<int64_t>(0, totalBefore - current.Duration100ns());
    out.timeline = std::move(current);
    return Result<PauseTightenApplyResult>::Success(std::move(out));
}

Result<EditTimeline> ApplyPauseTightenToTimeline(
    const EditTimeline& timeline,
    const PauseTightenPlan& plan)
{
    auto detailed = ApplyPauseTightenToTimelineDetailed(timeline, plan);
    if (!detailed.Ok()) return Result<EditTimeline>::Failure(detailed.error);
    return Result<EditTimeline>::Success(std::move(detailed.value.timeline));
}

Result<AcousticPauseReport> AnalyzeTimelineAcousticPauses(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    AudioExtractTrackScope scope,
    const AcousticPauseConfig& config,
    ITranscriptAudioSource* customAudioSource,
    const std::atomic<bool>* cancelFlag)
{
    ErrorInfo cfgErr = ValidateAcousticPauseConfig(config);
    if (!cfgErr.Ok()) return Result<AcousticPauseReport>::Failure(cfgErr);

    AudioExtractRequest req{};
    req.packageDirUtf8 = packageDirUtf8;
    req.timeline = &timeline;
    req.targetSampleRate = 16000;
    req.scope = scope;
    req.cancelFlag = cancelFlag;

    auto audioRes = ExtractTimelineAudioForAnalysis(req, customAudioSource);
    if (!audioRes.Ok()) return Result<AcousticPauseReport>::Failure(audioRes.error);

    return AnalyzeAcousticPauses(audioRes.value, config, &timeline);
}

} // namespace mortalsc
