#pragma once

#include "mortalsc/edit_timeline.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.13 Audio Extraction Abstraction for Acoustic Pause Analysis & Speech
// Recognition (integrated with v0.11 AudioMixEngine & PackageAudioBusSource).
//
// Default provider: V011MixTimelineAudioSource renders through the exact v0.11
// AudioMixEngine DSP chain (PackageAudioBusSource including v0.6 system/mic
// tracks, v0.8 external clips, v0.12 B-Roll overlay audio, v0.11 mic denoise,
// voiceover/music/sfx clips, sound synth, ducking, EBU R128 loudness
// normalization, and soft peak limiter) before downmixing and resampling to
// mono float32 PCM for 10 ms acoustic analysis and speech recognition.
// LegacyTimelineAudioSource remains available for explicit legacy fallback/tests.
// ---------------------------------------------------------------------------

enum class AudioExtractTrackScope {
    AutoPreferMic = 0, // Prefer microphone / voiceover (best for speech), fallback to mixed system/external/B-Roll audio
    MicrophoneOnly = 1,
    SystemAudioOnly = 2,
    MixedTimeline = 3  // Full v0.11 AudioMixEngine mix output (bus gains, denoise, ducking, loudness, clips, B-Roll)
};

const char* ToString(AudioExtractTrackScope scope) noexcept;
bool ParseAudioExtractTrackScope(const std::string& text, AudioExtractTrackScope& out) noexcept;

// Phase of AudioExtractChunkHook inside the default provider's chunk loop.
enum class AudioExtractChunkPhase : uint8_t {
    BeforeRender, // after the between-chunks cancellation check, right before Render()
    AfterRender   // after the chunk has been rendered and resampled into the output
};
using AudioExtractChunkHook = std::function<void(AudioExtractChunkPhase phase, int64_t renderedFrames, int64_t totalFrames)>;

struct ExtractedMonoAudio {
    uint32_t sampleRate = 16000;
    std::vector<float> samples; // Mono float32 samples in [-1.0, 1.0]
    int64_t duration100ns = 0;
    std::string sourceLabel;
    // True when rendered through v0.11 AudioMixEngine (V011MixTimelineAudioSource).
    bool usedV011MixOutput = false;
    std::vector<std::string> warnings;

    bool Empty() const noexcept { return samples.empty() || sampleRate == 0; }
};

struct AudioExtractRequest {
    std::string packageDirUtf8;
    const EditTimeline* timeline = nullptr; // Required for timeline-aware extraction
    uint32_t targetSampleRate = 16000;      // 8000..96000 Hz (16000 recommended for speech/10ms analysis)
    AudioExtractTrackScope scope = AudioExtractTrackScope::AutoPreferMic;
    const std::atomic<bool>* cancelFlag = nullptr;
    // Optional per-chunk hook of the default provider's chunked render loop
    // (V011MixTimelineAudioSource renders one 1 s = 48000-frame chunk at a time).
    // Invoked on the calling thread twice per chunk: with BeforeRender right
    // after the between-chunks cancellation check, with AfterRender once the
    // chunk has been rendered and resampled into the output; renderedFrames is
    // the number of 48 kHz frames completed before that point. The hook may set
    // cancelFlag to stop inside the loop (both the between-chunks check and the
    // Render() abort map to ErrorCode::Cancelled) and must return promptly.
    AudioExtractChunkHook chunkHook;
};

class ITranscriptAudioSource {
public:
    virtual ~ITranscriptAudioSource() = default;
    virtual std::string ProviderName() const = 0;
    virtual Result<ExtractedMonoAudio> ExtractTimelineAudioForAnalysis(
        const AudioExtractRequest& request) = 0;
};

// Default v0.13 provider backed by v0.11 AudioMixEngine + PackageAudioBusSource.
class V011MixTimelineAudioSource final : public ITranscriptAudioSource {
public:
    std::string ProviderName() const override { return "v011-audio-mix-engine"; }
    Result<ExtractedMonoAudio> ExtractTimelineAudioForAnalysis(
        const AudioExtractRequest& request) override;
};

// Legacy provider backed directly by v0.6 WAV tracks + v0.8 timeline mapping.
class LegacyTimelineAudioSource final : public ITranscriptAudioSource {
public:
    std::string ProviderName() const override { return "legacy-v06-v08-timeline-audio"; }
    Result<ExtractedMonoAudio> ExtractTimelineAudioForAnalysis(
        const AudioExtractRequest& request) override;
};

// Optional global hook to override the default provider (nullptr = V011MixTimelineAudioSource).
void SetDefaultTranscriptAudioSource(std::shared_ptr<ITranscriptAudioSource> provider);
std::shared_ptr<ITranscriptAudioSource> GetDefaultTranscriptAudioSource();

// Lightweight pre-flight check (no PCM decoding, no network) used by CLI --dry-run
// to confirm the project/timeline has at least one usable audio source for `scope`.
ErrorInfo CheckTimelineAudioAvailableForAnalysis(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    AudioExtractTrackScope scope = AudioExtractTrackScope::AutoPreferMic);

// High-level helper used by acoustic pause analysis and speech transcription.
Result<ExtractedMonoAudio> ExtractTimelineAudioForAnalysis(
    const AudioExtractRequest& request,
    ITranscriptAudioSource* customSource = nullptr);

// Extracts a standalone WAV or MP4/M4A/MOV audio file to mono float32 PCM at targetSampleRate.
Result<ExtractedMonoAudio> ExtractAudioFileToMonoPcm(
    const std::string& audioOrVideoPathUtf8,
    uint32_t targetSampleRate = 16000,
    const std::atomic<bool>* cancelFlag = nullptr);

// Writes mono float32 samples into a standard 16-bit PCM mono RIFF/WAVE file
// (used as input to Windows offline SAPI or compatible transcription API).
ErrorInfo WriteMonoFloatToPcm16Wav(
    const ExtractedMonoAudio& audio,
    const std::string& wavPathUtf8);

} // namespace mortalsc
