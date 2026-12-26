#pragma once

#include "mortalsc/timeline.h"
#include "mortalsc/types.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mortalsc {

struct AudioMixerConfig {
    bool enableLoopback = true;
    bool enableMic = false;
    AudioSourceMode audioSource = AudioSourceMode::System;
    uint32_t appProcessId = 0;      // target PID when audioSource == SelectedApp
    std::string micDeviceId;        // empty = system default capture endpoint
    std::string micDeviceNameQuery; // optional substring match when micDeviceId is empty
    float loopbackGain = 1.0f;
    float micGain = 0.85f;
};

struct AudioMixerStats {
    bool loopbackOk = false;
    std::string loopbackDevice;
    std::string loopbackFormat;
    std::string loopbackStatus;
    bool loopbackIsProcessScoped = false;
    uint32_t loopbackTargetPid = 0;
    bool loopbackTargetExited = false;
    uint64_t loopbackPackets = 0;
    uint64_t loopbackFrames = 0;
    uint64_t loopbackNonSilentFrames = 0;

    bool micOk = false;
    std::string micDevice;
    std::string micFormat;
    std::string micStatus;
    uint64_t micPackets = 0;
    uint64_t micFrames = 0;

    uint64_t mixedChunksEmitted = 0;
    uint64_t mixedFramesEmitted = 0;
};

class AudioCaptureMixer {
public:
    using ChunkCallback = std::function<void(
        const int16_t* pcmStereo,
        uint32_t frameCount,
        int64_t timestamp100ns,
        int64_t duration100ns)>;
    using WarningCallback = std::function<void(const std::string&)>;
    using MicDisconnectedCallback = std::function<void()>;

    static constexpr uint32_t kOutSampleRate = 48000;
    static constexpr uint32_t kOutChannels = 2;
    static constexpr uint32_t kChunkFrames = 960; // 20ms @ 48kHz

    AudioCaptureMixer();
    ~AudioCaptureMixer();

    AudioCaptureMixer(const AudioCaptureMixer&) = delete;
    AudioCaptureMixer& operator=(const AudioCaptureMixer&) = delete;

    // Starts WASAPI capture & mixing threads. Waits briefly for endpoint initialization
    // so initial device availability & warnings are immediately observable.
    bool Start(
        const RecordingTimeline* timeline,
        const AudioMixerConfig& config,
        ChunkCallback onChunk,
        WarningCallback onWarning = nullptr,
        MicDisconnectedCallback onMicDisconnected = nullptr);

    void Stop();

    AudioMixerStats GetStats() const;
    AudioLevels GetLevels() const noexcept;

private:
    static constexpr int64_t kRingFrames = kOutSampleRate * 6; // 6-second ring buffer

    void CaptureLoop(bool isLoopback, std::atomic<bool>* initReady);
    void DrainLoop();
    void MixResampled(
        const std::vector<float>& stereo48k,
        int64_t packetQpc100ns,
        float gain,
        int64_t& expectedFrame,
        bool& hasExpected);

    const RecordingTimeline* timeline_ = nullptr;
    AudioMixerConfig config_{};
    ChunkCallback onChunk_;
    WarningCallback onWarning_;
    MicDisconnectedCallback onMicDisconnected_;
    std::atomic<bool> running_{false};

    mutable std::mutex mixMutex_;
    std::vector<float> accumRing_;
    int64_t nextDrainFrame_ = 0;

    mutable std::mutex statsMutex_;
    AudioMixerStats stats_{};

    std::atomic<float> systemPeak_{0.0f};
    std::atomic<float> micPeak_{0.0f};
    std::atomic<bool> systemActive_{false};
    std::atomic<bool> micActive_{false};

    std::thread loopbackThread_;
    std::thread micThread_;
    std::thread drainThread_;
};

} // namespace mortalsc
