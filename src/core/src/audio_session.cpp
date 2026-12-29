#include "mortalsc/audio_session.h"

#include "mortalsc/project.h"

#include <cstring>
#include <mutex>
#include <utility>

namespace mortalsc {

struct TimelineAudioSession::Impl {
    std::mutex mutex;
    AudioMixEngine engine;
    PackageAudioBusSource buses;
    std::shared_ptr<AudioSourceSet> sources;
    EditTimeline timeline;
    int64_t totalFrames = 0;
    bool open = false;
};

TimelineAudioSession::TimelineAudioSession() : impl_(std::make_unique<Impl>()) {}
TimelineAudioSession::~TimelineAudioSession() = default;

ErrorInfo TimelineAudioSession::Open(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    std::vector<KeyEventRecord> keyEvents,
    std::vector<MouseEventRecord> mouseEvents,
    std::vector<std::string>* warnings) {
    Impl& im = *impl_;
    std::lock_guard<std::mutex> lk(im.mutex);
    im.open = false;
    im.sources.reset();
    im.buses = PackageAudioBusSource{};
    im.engine.Close();
    im.timeline = timeline;
    im.totalFrames = 0;

    // Media Foundation must be running on this thread: the source readers
    // (imported music / sfx / voiceover) are created here and used here.
    auto manifestRes = ReadProjectManifest(packageDirUtf8);
    if (!manifestRes.Ok()) return manifestRes.error;

    im.sources = OpenTimelineAudioSources(timeline.audio, packageDirUtf8);
    if (warnings) {
        for (auto& w : im.sources->warnings) warnings->push_back(w);
    }
    ErrorInfo err = im.engine.Open(
        timeline.audio, timeline.Duration100ns(), im.sources->resolver,
        BuildTimelineSynthEvents(timeline, keyEvents, mouseEvents));
    if (!err.Ok()) return err;
    if (warnings) {
        for (auto& w : im.engine.warnings()) warnings->push_back(w);
    }
    im.buses = PackageAudioBusSource{};
    im.buses.Open(timeline, manifestRes.value, packageDirUtf8, warnings);
    im.totalFrames = im.engine.TotalFrames();
    im.open = true;
    return ErrorInfo::Success();
}

void TimelineAudioSession::Close() {
    Impl& im = *impl_;
    std::lock_guard<std::mutex> lk(im.mutex);
    im.open = false;
    im.buses = PackageAudioBusSource{};
    im.sources.reset();
    im.engine.Close();
    im.totalFrames = 0;
}

ErrorInfo TimelineAudioSession::OpenPackage(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    std::vector<std::string>* warnings) {
    auto manifestRes = ReadProjectManifest(packageDirUtf8);
    if (!manifestRes.Ok()) return manifestRes.error;
    std::vector<KeyEventRecord> keyEvents;
    std::vector<MouseEventRecord> mouseEvents;
    LoadTimelineSynthEventTracks(manifestRes.value, packageDirUtf8, nullptr, keyEvents, mouseEvents);
    return Open(packageDirUtf8, timeline, std::move(keyEvents), std::move(mouseEvents), warnings);
}

bool TimelineAudioSession::IsOpen() const noexcept {
    return impl_->open;
}

int64_t TimelineAudioSession::TotalFrames() const noexcept {
    return impl_->totalFrames;
}

int64_t TimelineAudioSession::Duration100ns() const noexcept {
    return impl_->timeline.Duration100ns();
}

bool TimelineAudioSession::ApplyAnalysis(const TimelineAudioAnalysis& analysis) {
    Impl& im = *impl_;
    std::lock_guard<std::mutex> lk(im.mutex);
    if (!im.open || !analysis.success || analysis.totalFrames != im.totalFrames) return false;
    if (analysis.duckingApplied) {
        im.engine.SetDuckEnvelope(analysis.duckEnvelope);
    }
    if (analysis.loudnessApplied) {
        im.engine.SetLoudnessGainDb(
            analysis.loudnessGainDb,
            analysis.integratedLufs,
            analysis.momentaryMaxLufs,
            analysis.shortTermMaxLufs,
            analysis.samplePeakDbfs,
            analysis.gated);
    }
    return true;
}

bool TimelineAudioSession::HasDuckEnvelope() const noexcept {
    return impl_->engine.HasDuckEnvelope();
}

double TimelineAudioSession::LoudnessGainDb() const noexcept {
    return impl_->engine.Loudness().gainDb;
}

bool TimelineAudioSession::Render(
    int64_t startFrame,
    uint32_t frames,
    int16_t* outStereo,
    const std::atomic<bool>* cancelFlag) {
    Impl& im = *impl_;
    std::lock_guard<std::mutex> lk(im.mutex);
    if (!im.open) {
        if (frames > 0 && outStereo) std::memset(outStereo, 0, static_cast<size_t>(frames) * 2 * sizeof(int16_t));
        return true;
    }
    return im.engine.Render(startFrame, frames, outStereo, im.buses, cancelFlag);
}

} // namespace mortalsc
