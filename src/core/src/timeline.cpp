#include "mortalsc/timeline.h"

#include <algorithm>
#include <cmath>

namespace mortalsc {

void RecordingTimeline::Start(int64_t startQpc100ns, int32_t audioOffsetMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = true;
    paused_ = false;
    startQpc100ns_ = startQpc100ns;
    pauseStartQpc100ns_ = 0;
    accumulatedPause100ns_ = 0;
    audioOffset100ns_ = static_cast<int64_t>(audioOffsetMs) * 10'000LL;
    lastVideoTs100ns_ = -1;
}

void RecordingTimeline::Pause(int64_t nowQpc100ns) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || paused_) {
        return;
    }
    paused_ = true;
    pauseStartQpc100ns_ = nowQpc100ns;
}

void RecordingTimeline::Resume(int64_t nowQpc100ns) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || !paused_) {
        return;
    }
    if (nowQpc100ns > pauseStartQpc100ns_) {
        accumulatedPause100ns_ += (nowQpc100ns - pauseStartQpc100ns_);
    }
    paused_ = false;
    pauseStartQpc100ns_ = 0;
}

void RecordingTimeline::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    started_ = false;
    paused_ = false;
    startQpc100ns_ = 0;
    pauseStartQpc100ns_ = 0;
    accumulatedPause100ns_ = 0;
    audioOffset100ns_ = 0;
    lastVideoTs100ns_ = -1;
}

bool RecordingTimeline::IsStarted() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return started_;
}

bool RecordingTimeline::IsPaused() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return paused_;
}

int64_t RecordingTimeline::StartQpc100ns() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return startQpc100ns_;
}

int64_t RecordingTimeline::AccumulatedPause100ns() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return accumulatedPause100ns_;
}

int64_t RecordingTimeline::AudioOffset100ns() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return audioOffset100ns_;
}

int64_t RecordingTimeline::MapVideoTimestamp100ns(int64_t sampleQpc100ns) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || paused_) {
        return -1;
    }
    int64_t ts = (sampleQpc100ns - startQpc100ns_) - accumulatedPause100ns_;
    if (ts < 0) {
        ts = 0;
    }
    if (lastVideoTs100ns_ >= 0 && ts <= lastVideoTs100ns_) {
        ts = lastVideoTs100ns_ + 10'000LL; // +1ms monotonic guard
    }
    lastVideoTs100ns_ = ts;
    return ts;
}

bool RecordingTimeline::MapAudioFrameIndex(int64_t packetQpc100ns, uint32_t sampleRate, int64_t& outFrameIndex) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_ || paused_ || sampleRate == 0) {
        return false;
    }
    const int64_t active100ns = (packetQpc100ns - startQpc100ns_) - accumulatedPause100ns_ + audioOffset100ns_;
    outFrameIndex = static_cast<int64_t>(
        std::llround(static_cast<double>(active100ns) * static_cast<double>(sampleRate) / 1e7));
    return true;
}

int64_t RecordingTimeline::ActiveDuration100ns(int64_t nowQpc100ns) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_) {
        return 0;
    }
    int64_t effectiveNow = paused_ ? pauseStartQpc100ns_ : nowQpc100ns;
    int64_t active = (effectiveNow - startQpc100ns_) - accumulatedPause100ns_;
    return std::max<int64_t>(0, active);
}

int64_t RecordingTimeline::WallDuration100ns(int64_t nowQpc100ns) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!started_) {
        return 0;
    }
    return std::max<int64_t>(0, nowQpc100ns - startQpc100ns_);
}

int64_t TrackClockModel::MapTrackTime100ns(int64_t trackMediaTime100ns) const noexcept {
    const double scale = (sourceTimeScale > 0.0 && std::isfinite(sourceTimeScale)) ? sourceTimeScale : 1.0;
    return static_cast<int64_t>(std::llround(static_cast<double>(trackMediaTime100ns) * scale)) + offset100ns;
}

int64_t TrackClockModel::InverseMapTrackTime100ns(int64_t referenceTime100ns) const noexcept {
    const double scale = (sourceTimeScale > 0.0 && std::isfinite(sourceTimeScale)) ? sourceTimeScale : 1.0;
    return static_cast<int64_t>(std::llround(static_cast<double>(referenceTime100ns - offset100ns) / scale));
}

double ComputeSourceTimeScale(int64_t sourceDuration100ns, int64_t referenceDuration100ns) noexcept {
    if (sourceDuration100ns <= 0 || referenceDuration100ns <= 0) {
        return 1.0;
    }
    const double scale = static_cast<double>(referenceDuration100ns) / static_cast<double>(sourceDuration100ns);
    return (scale > 0.0 && std::isfinite(scale)) ? scale : 1.0;
}

double ComputeBoundedTrackTimeScale(
    int64_t sourceDuration100ns,
    int64_t referenceDuration100ns,
    double minScale,
    double maxScale,
    int64_t minDuration100ns) noexcept
{
    if (sourceDuration100ns < minDuration100ns || referenceDuration100ns < minDuration100ns) {
        return 1.0;
    }
    double lo = minScale;
    double hi = maxScale;
    if (!(lo > 0.0) || !std::isfinite(lo)) lo = 0.98;
    if (!(hi > 0.0) || !std::isfinite(hi) || hi < lo) hi = std::max(lo, 1.02);
    const double scale = ComputeSourceTimeScale(sourceDuration100ns, referenceDuration100ns);
    if (!(scale > 0.0) || !std::isfinite(scale)) return 1.0;
    return std::clamp(scale, lo, hi);
}

double ComputeQpcCalibrationRatio(int64_t referenceQpcElapsed100ns, int64_t sourceElapsed100ns) noexcept {
    if (referenceQpcElapsed100ns <= 0 || sourceElapsed100ns <= 0) {
        return 1.0;
    }
    // Ratio converts source-clock elapsed time back to reference-clock time:
    // referenceDuration = sourceDuration * ratio.
    const double ratio = static_cast<double>(referenceQpcElapsed100ns) / static_cast<double>(sourceElapsed100ns);
    return (ratio > 0.0 && std::isfinite(ratio)) ? ratio : 1.0;
}

int64_t ApplyQpcCalibration(int64_t sourceElapsed100ns, double calibrationRatio) noexcept {
    const double ratio = (calibrationRatio > 0.0 && std::isfinite(calibrationRatio)) ? calibrationRatio : 1.0;
    return static_cast<int64_t>(std::llround(static_cast<double>(sourceElapsed100ns) * ratio));
}

int64_t ComputeTrackDriftOffset100ns(
    int64_t trackStartQpc100ns,
    int64_t referenceStartQpc100ns,
    double calibrationRatio) noexcept
{
    // A track that started later than the reference must be shifted earlier on
    // the reference timeline (TrackClockModel adds offset100ns to track time).
    return -ApplyQpcCalibration(trackStartQpc100ns - referenceStartQpc100ns, calibrationRatio);
}

} // namespace mortalsc
