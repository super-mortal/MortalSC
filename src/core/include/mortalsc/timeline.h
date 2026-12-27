#pragma once

#include <cstdint>
#include <mutex>

namespace mortalsc {

// Manages unified QPC-based continuous media timestamps across pause/resume cycles
// and fixed audio offset compensation (e.g. AAC encoder priming delay).
class RecordingTimeline {
public:
    RecordingTimeline() = default;

    void Start(int64_t startQpc100ns, int32_t audioOffsetMs = -21);
    void Pause(int64_t nowQpc100ns);
    void Resume(int64_t nowQpc100ns);
    void Reset();

    bool IsStarted() const noexcept;
    bool IsPaused() const noexcept;
    int64_t StartQpc100ns() const noexcept;
    int64_t AccumulatedPause100ns() const noexcept;
    int64_t AudioOffset100ns() const noexcept;

    // Returns continuous media timestamp in 100ns units (excluding paused intervals).
    // Returns -1 if not started or currently paused.
    int64_t MapVideoTimestamp100ns(int64_t sampleQpc100ns);

    // Maps an audio packet QPC timestamp to continuous 48kHz frame index, applying
    // pause exclusion and fixed audio latency compensation.
    // Returns false if timeline is not active (not started or paused).
    bool MapAudioFrameIndex(int64_t packetQpc100ns, uint32_t sampleRate, int64_t& outFrameIndex) const;

    // Returns current active recording duration in 100ns units at nowQpc100ns.
    int64_t ActiveDuration100ns(int64_t nowQpc100ns) const;

    // Returns current wall-clock duration since Start() in 100ns units.
    int64_t WallDuration100ns(int64_t nowQpc100ns) const;

private:
    mutable std::mutex mutex_;
    bool started_ = false;
    bool paused_ = false;
    int64_t startQpc100ns_ = 0;
    int64_t pauseStartQpc100ns_ = 0;
    int64_t accumulatedPause100ns_ = 0;
    int64_t audioOffset100ns_ = 0;
    int64_t lastVideoTs100ns_ = -1;
};

struct TrackClockModel {
    // sourceTimeScale maps a track's native media duration to reference time:
    // referenceDuration = sourceDuration * sourceTimeScale.
    double sourceTimeScale = 1.0;
    int64_t offset100ns = 0;

    // Maps track-local media time (100ns) to reference timeline time (100ns).
    int64_t MapTrackTime100ns(int64_t trackMediaTime100ns) const noexcept;
    // Maps reference timeline time back into the track's native media time.
    int64_t InverseMapTrackTime100ns(int64_t referenceTime100ns) const noexcept;
    // Applies only the device offset (for tracks already in reference timebase).
    int64_t ApplyOffset(int64_t referenceTime100ns) const noexcept { return referenceTime100ns + offset100ns; }
};

// Computes sourceTimeScale = referenceDuration / sourceDuration (1.0 when invalid).
double ComputeSourceTimeScale(int64_t sourceDuration100ns, int64_t referenceDuration100ns) noexcept;

// Bounded variant used when persisting recorder-measured per-track clocks:
// returns ComputeSourceTimeScale(...) clamped to [minScale, maxScale] and
// falls back to 1.0 when either duration is short/invalid (< minDuration100ns).
double ComputeBoundedTrackTimeScale(
    int64_t sourceDuration100ns,
    int64_t referenceDuration100ns,
    double minScale = 0.98,
    double maxScale = 1.02,
    int64_t minDuration100ns = 10'000'000LL) noexcept;

// QPC calibration helpers for long recordings (>1h): compares the audio
// endpoint clock elapsed time against the reference QPC elapsed time.
double ComputeQpcCalibrationRatio(int64_t referenceQpcElapsed100ns, int64_t sourceElapsed100ns) noexcept;
int64_t ApplyQpcCalibration(int64_t sourceElapsed100ns, double calibrationRatio) noexcept;
// Device offset to align a track to the reference clock, accounting for drift.
int64_t ComputeTrackDriftOffset100ns(
    int64_t trackStartQpc100ns,
    int64_t referenceStartQpc100ns,
    double calibrationRatio) noexcept;

} // namespace mortalsc
