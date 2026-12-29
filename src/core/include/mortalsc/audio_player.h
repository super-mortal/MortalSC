#pragma once

// v0.11 WASAPI push renderer for the editor preview: 48 kHz stereo s16 PCM
// in, shared-mode event-driven render loop out. The producer (preview
// thread) renders audio through the same AudioMixEngine as the export and
// pushes frames; the loop converts to the endpoint mix format (float32 or
// 16-bit PCM, linear interpolation when the mix rate differs) and plays
// silence on underruns. No COM object ever crosses threads.

#include "mortalsc/types.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mortalsc {

// Linear-interpolating source-rate -> endpoint-rate resampler state for the
// player's render loop. Pure logic (no device) so the idle / flush behaviour
// is unit-tested: `step` is source frames per output frame.
//
// Invariants: the position never accumulates across idle periods. When the
// queue is drained the state resets, so the first frame queued later is
// emitted as-is and nothing is swallowed to "pay back" a position debt.
class PcmResampler {
public:
    explicit PcmResampler(double step = 1.0) noexcept { SetStep(step); }

    void SetStep(double step) noexcept {
        step_ = (step > 0.0 && step < 1e6) ? step : 1.0;
        Reset();
    }
    double Step() const noexcept { return step_; }

    // Forgets the interpolation state: the next queued frame is emitted as-is.
    void Reset() noexcept {
        srcPos_ = 1.0;
        prevL_ = 0.0;
        prevR_ = 0.0;
    }

    // True while no frame is being interpolated (idle / freshly reset).
    bool Idle() const noexcept { return srcPos_ >= 1.0; }

    // Produces one output frame. `pop` takes the next queued frame (returns
    // false when the queue is empty), `peek` exposes the queued frame without
    // taking it (returns false when empty). Returns the number of source
    // frames consumed. A drained queue yields silence and resets the state.
    template <class Pop, class Peek>
    int Next(Pop&& pop, Peek&& peek, double& l, double& r) {
        int used = 0;
        while (srcPos_ >= 1.0 && pop(prevL_, prevR_)) {
            ++used;
            srcPos_ -= 1.0;
        }
        if (used == 0 && srcPos_ >= 1.0) {
            // Nothing queued and nothing in progress: silence, no debt.
            Reset();
            l = 0.0;
            r = 0.0;
            return 0;
        }
        double nl = prevL_;
        double nr = prevR_;
        peek(nl, nr); // frame being interpolated toward (held once the queue ran dry)
        const double f = srcPos_ < 1.0 ? srcPos_ : 0.0;
        l = prevL_ + (nl - prevL_) * f;
        r = prevR_ + (nr - prevR_) * f;
        srcPos_ += step_;
        if (srcPos_ >= 1.0 && !peek(nl, nr)) {
            // The current frame is exhausted and nothing follows: do not
            // carry a partial position into the next burst.
            Reset();
        }
        return used;
    }

private:
    double step_ = 1.0;
    double srcPos_ = 1.0;
    double prevL_ = 0.0;
    double prevR_ = 0.0;
};

class PcmPlayer {
public:
    PcmPlayer();
    ~PcmPlayer();
    PcmPlayer(const PcmPlayer&) = delete;
    PcmPlayer& operator=(const PcmPlayer&) = delete;

    // Opens the default render endpoint and starts the render thread.
    // `bufferFrames` is the internal 48 kHz push buffer size (>= 4800).
    ErrorInfo Start(uint32_t sampleRate = 48000, uint16_t channels = 2, uint32_t bufferFrames = 48000);
    // Stops the device and joins the thread (safe to call when not running).
    void Stop();
    bool IsRunning() const noexcept;

    // Writes interleaved frames, blocking up to `timeoutMs` while the buffer
    // is full. Returns the number of frames accepted (0 when stopped).
    uint32_t Write(const int16_t* interleaved, uint32_t frames, int timeoutMs = 2000);
    // Drops everything not yet played (seek).
    void Flush();
    // Frames written but not yet consumed by the device.
    uint32_t BufferedFrames() const noexcept;
    // Approximate source frames already presented (consumed minus endpoint latency).
    int64_t PlayedFrames() const noexcept;
    uint64_t Underruns() const noexcept;

    void SetVolume(double linear) noexcept;
    double Volume() const noexcept;
    void SetMuted(bool muted) noexcept;
    bool Muted() const noexcept;
    const std::string& LastError() const noexcept;

private:
    void RenderLoop();
    void SetErrorLocked(const std::string& msg);

    mutable std::mutex mutex_;
    std::condition_variable spaceCv_;
    std::condition_variable initCv_;
    std::vector<int16_t> ring_;        // interleaved stereo, size = capacity * 2
    uint32_t capacity_ = 0;            // frames
    uint32_t head_ = 0;                // next write (frames)
    uint32_t tail_ = 0;                // next read (frames)
    uint32_t buffered_ = 0;            // frames in ring
    uint32_t sampleRate_ = 48000;
    uint16_t channels_ = 2;
    bool initDone_ = false;
    ErrorInfo initResult_{};
    std::string lastError_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopFlag_{false};
    std::atomic<int64_t> consumed_{0};
    std::atomic<int64_t> latencyFrames_{0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<double> volume_{1.0};
    std::atomic<bool> muted_{false};
    // Bumped by Flush() so the render loop drops its interpolation state.
    std::atomic<uint64_t> flushGen_{0};
    void* event_ = nullptr;            // HANDLE
};

} // namespace mortalsc
