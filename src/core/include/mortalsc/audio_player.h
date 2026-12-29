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
    void* event_ = nullptr;            // HANDLE
};

} // namespace mortalsc
