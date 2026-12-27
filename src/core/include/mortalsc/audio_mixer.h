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

enum class ProcessLoopbackFailureStage {
    InvalidTargetPid,
    UnsupportedBuild,
    TargetExitedBeforeStart,
    ActivationFailed,
    InitializeFailed,
    StartFailed,
    TargetExitedDuringCapture
};

// Policy result for a per-process loopback failure. Unsupported builds,
// invalid targets and activation/init/start failures automatically fall back
// to the full system loopback (with an explicit status + warning); a target
// process that already exited does not fall back because the user selected a
// single app whose audio is no longer available.
struct ProcessLoopbackFailureDecision {
    bool fallbackToSystem = false;
    bool targetExited = false;
    std::string loopbackStatus;
    std::string fallbackReason;
    std::string warning;
};

// Pure policy helper shared by the mixer and unit tests.
ProcessLoopbackFailureDecision DecideProcessLoopbackFailure(
    ProcessLoopbackFailureStage stage,
    uint32_t targetPid,
    const std::string& detail = {},
    const std::string& targetName = {});

struct AudioMixerConfig {
    bool enableLoopback = true;
    bool enableMic = false;
    AudioSourceMode audioSource = AudioSourceMode::System;
    uint32_t appProcessId = 0;      // target PID when audioSource == SelectedApp
    std::string micDeviceId;        // empty = system default capture endpoint
    std::string micDeviceNameQuery; // optional substring match when micDeviceId is empty
    float loopbackGain = 1.0f;
    float micGain = 0.85f;
    // Injectable test seams for unsupported-build / activation failure fallback.
    std::function<bool()> processLoopbackSupportedHook;
    // HRESULT is `long` on Windows; avoid pulling windows.h into this header.
    std::function<long(uint32_t)> processLoopbackActivateResultHook;
    // Project mode optional pre-mix source tap: receives independent system
    // (isLoopback=true) or microphone (isLoopback=false) PCM chunks aligned to
    // the same drain timeline as the mixed output. Used for separate .wav tracks.
    // Note: gains are applied so system+mic approximate the mixed output.
    std::function<void(
        bool isLoopback,
        const int16_t* pcmStereo,
        uint32_t frameCount,
        int64_t timestamp100ns,
        int64_t duration100ns)> sourceTapCallback;
};

struct AudioStreamClock {
    bool valid = false;
    int64_t firstPacketQpc100ns = 0;
    int64_t lastPacketEndQpc100ns = 0;
    uint64_t deviceFrames = 0;
    uint32_t deviceSampleRate = 0;
    uint64_t packets = 0;
};

struct AudioMixerStats {
    bool loopbackOk = false;
    std::string loopbackDevice;
    std::string loopbackFormat;
    std::string loopbackStatus;
    bool loopbackIsProcessScoped = false;
    uint32_t loopbackTargetPid = 0;
    bool loopbackTargetExited = false;
    std::string loopbackFallbackReason;
    uint64_t loopbackPackets = 0;
    uint64_t loopbackFrames = 0;
    uint64_t loopbackNonSilentFrames = 0;
    AudioStreamClock loopbackClock{};

    bool micOk = false;
    std::string micDevice;
    std::string micFormat;
    std::string micStatus;
    uint64_t micPackets = 0;
    uint64_t micFrames = 0;
    AudioStreamClock micClock{};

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
    // Returns the first ring frame index that was actually placed for the given
    // source (loopback or mic). Used by the recorder to identify the first
    // written sample of each separated track. Returns false when none yet.
    bool GetFirstPlacedFrame(bool loopback, int64_t& outFrame) const;

private:
    static constexpr int64_t kRingFrames = kOutSampleRate * 6; // 6-second ring buffer

    void CaptureLoop(bool isLoopback, std::atomic<bool>* initReady);
    void DrainLoop();
    void MixResampled(
        const std::vector<float>& stereo48k,
        int64_t packetQpc100ns,
        float gain,
        int64_t& expectedFrame,
        bool& hasExpected,
        bool isLoopback);

    const RecordingTimeline* timeline_ = nullptr;
    AudioMixerConfig config_{};
    ChunkCallback onChunk_;
    WarningCallback onWarning_;
    MicDisconnectedCallback onMicDisconnected_;
    std::atomic<bool> running_{false};

    mutable std::mutex mixMutex_;
    std::vector<float> accumRing_;
    std::vector<float> systemTapRing_;
    std::vector<float> micTapRing_;
    int64_t nextDrainFrame_ = 0;
    int64_t firstPlacedSystemFrame_ = -1;
    int64_t firstPlacedMicFrame_ = -1;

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
