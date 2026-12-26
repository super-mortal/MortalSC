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

} // namespace mortalsc
