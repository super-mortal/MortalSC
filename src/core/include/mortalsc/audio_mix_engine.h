#pragma once

// v0.11 audio mix engine: the single DSP chain shared by the editor preview,
// the MP4 export and the audio-only (.m4a) export, so all three produce
// sample-identical output for the same timeline.
//
// Chain (per 48 kHz output frame, addressed by absolute frame index so any
// render start yields the same samples):
//   system bus gain/mute ─┐
//   mic bus gain/mute ────┴─> mic denoise (STFT spectral subtraction) ─┐
//   voiceover clips ────────────────────────────────────────────────────┤ dry
//                                                                         ├─> sum
//   music / sfx clips + sound synth ─> x ducking envelope ───────────────┘ wet
//   sum ─> x static loudness gain (EBU R128, pre-analyzed) ─> soft-knee
//   peak limiter ─> int16
// Random access: the denoise noise floor is a sliding median over the
// past 64 blocks and the WOLA overlap needs the past 3 blocks, so Render()
// pre-rolls 67 hop blocks of the microphone bus before the requested range.
// The ducking envelope and the loudness gain come from one sequential
// analysis pass (AnalyzeLoudness) over the whole timeline.

#include "mortalsc/audio_file_reader.h"
#include "mortalsc/audio_mix.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/project.h"
#include "mortalsc/sound_synth.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mortalsc {

// Output-clock time of 48 kHz frame `frame` (round half up, exact rational).
inline int64_t AudioFrameTime100ns(int64_t frame) noexcept {
    return (frame * 10'000'000LL + 24'000LL) / 48'000LL;
}
// Frame containing time t (floor).
inline int64_t AudioTimeToFrame(int64_t t100ns) noexcept {
    if (t100ns <= 0) return 0;
    return (t100ns * 48'000LL) / 10'000'000LL;
}

// System / microphone bus input of the mix engine. Fetch() fills `frames`
// interleaved stereo frames of both buses starting at absolute 48 kHz frame
// `startFrame`; frames before 0 / past the end are silent. `system` may be
// null when the caller only needs the microphone bus (the denoiser pre-roll),
// in which case the implementation skips the system decode. Returns a bitmask
// (1 = system bus available, 2 = microphone bus available).
class IBusSource {
public:
    virtual ~IBusSource() = default;
    virtual uint32_t Fetch(int64_t startFrame, uint32_t frames, int16_t* system, int16_t* microphone) = 0;
};

// Resolves audio clip sources (AudioFileSource id) to PCM readers; called
// once per source at Open(). May return nullptr (clip renders silent).
using AudioSourceResolver = std::function<IPcmSource*(const std::string& sourceId)>;

struct AudioMixLoudness {
    bool analyzed = false;            // an analysis pass ran to completion
    bool gainFromCache = false;       // SetLoudnessGainDb() supplied the gain
    double integratedLufs = -70.0;    // measured before the static gain
    double momentaryMaxLufs = -70.0;
    double shortTermMaxLufs = -70.0;
    double samplePeakDbfs = -120.0;   // pre-gain mix peak
    double gainDb = 0.0;              // applied static loudness gain
    bool gated = false;               // false = only silence below -70 LUFS
    int64_t analyzedFrames = 0;
    bool cancelled = false;
};

class AudioMixEngine {
public:
    AudioMixEngine();
    ~AudioMixEngine();
    AudioMixEngine(const AudioMixEngine&) = delete;
    AudioMixEngine& operator=(const AudioMixEngine&) = delete;

    // Prepares the engine for `track` over [0, duration100ns). Clip sources
    // are opened through `resolver` (missing sources render silent and are
    // reported by warnings()); `synthEvents` are the sound-synth onsets
    // (BuildTimelineSynthEvents).
    ErrorInfo Open(
        const AudioTrack& track,
        int64_t duration100ns,
        const AudioSourceResolver& resolver,
        const std::vector<SynthEvent>& synthEvents);
    void Close();
    bool IsOpen() const noexcept;
    int64_t Duration100ns() const noexcept;
    int64_t TotalFrames() const noexcept;
    const std::vector<std::string>& warnings() const noexcept;

    // Sequential pass over the whole timeline: computes the ducking envelope
    // (when ducking is enabled) and, when `measureLoudness` is true, the EBU
    // R128 integrated loudness + the static gain for the configured target.
    // Must run before Render() whenever ducking or loudness is enabled.
    AudioMixLoudness AnalyzeLoudness(
        IBusSource& buses,
        bool measureLoudness,
        const std::atomic<bool>* cancelFlag = nullptr);

    // Uses a cached gain (loudness cache) instead of measuring. The cached
    // momentary / short-term maxima, pre-gain sample peak and gating flag are
    // carried along so a cache hit reports the same numbers as the measuring
    // pass that produced the entry.
    void SetLoudnessGainDb(
        double gainDb,
        double integratedLufs,
        double momentaryMaxLufs = -70.0,
        double shortTermMaxLufs = -70.0,
        double samplePeakDbfs = -120.0,
        bool gated = true);
    const AudioMixLoudness& Loudness() const noexcept;

    // Ducking envelope transfer between two engines opened for the same
    // timeline (background analysis engine -> playback engine).
    std::vector<float> DuckEnvelope() const;
    void SetDuckEnvelope(std::vector<float> envelope);
    bool HasDuckEnvelope() const noexcept;
    // Duck gain (1 = no attenuation, 0 = full depth) at a frame.
    double DuckGainAt(int64_t frame) const noexcept;

    // Renders [startFrame, startFrame + frames) through the export chain.
    // Returns false when cancelled.
    bool Render(
        int64_t startFrame,
        uint32_t frames,
        int16_t* outStereo,
        IBusSource& buses,
        const std::atomic<bool>* cancelFlag = nullptr);

    // Renders [startFrame, endFrame) into `outStereo` (interleaved).
    ErrorInfo RenderRange(
        int64_t startFrame,
        int64_t endFrame,
        std::vector<int16_t>& outStereo,
        IBusSource& buses,
        const std::atomic<bool>* cancelFlag = nullptr,
        const std::function<void(double)>& progress = nullptr);

    // Exposed for deterministic unit tests.
    static constexpr uint32_t kSampleRate = kPcmSourceSampleRate;
    static constexpr int kFftSize = 2048;
    static constexpr int kHopFrames = 512;
    static constexpr int kDenoiseHistoryBlocks = 64;
    static constexpr int kWolaLagBlocks = 3;
    static double SoftLimit(double x, double ceilingLinear) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Minimum linear gain the ducking applies to the system bus over a whole
// envelope. The envelope holds the attenuation amount d in [0, 1] per block
// (0 = no attenuation, 1 = the full depthDb), so the lowest gain is reached
// at max(d): 10^(-depthDb * max(d) / 20). 1.0 when ducking is off or the
// envelope never ducks.
double DuckMinLinearGain(const std::vector<float>& duckEnvelope, bool duckingOn, double depthDb);

// ---------------------------------------------------------------------------
// Package bus source: system = package system_audio tracks + external media
// audio + v0.12 B-Roll overlay audio (each layer at its own speed / volume /
// fades), microphone = package microphone tracks, mapped exactly like the
// export (output time -> clip -> source clock -> track clock -> frame).
// Freeze / Black segments are silent, like the picture.
// ---------------------------------------------------------------------------

class PackageAudioBusSource : public IBusSource {
public:
    PackageAudioBusSource();
    ~PackageAudioBusSource() override;
    PackageAudioBusSource(const PackageAudioBusSource&) = delete;
    PackageAudioBusSource& operator=(const PackageAudioBusSource&) = delete;
    PackageAudioBusSource(PackageAudioBusSource&&) noexcept;
    PackageAudioBusSource& operator=(PackageAudioBusSource&&) noexcept;

    // Binds every media source of `timeline`. Problems (missing track files,
    // undecodable external audio) are appended to `warnings` and render
    // silent; a timeline without any audio simply yields silence.
    void Open(
        const EditTimeline& timeline,
        const ProjectManifest& manifest,
        const std::string& packageDirUtf8,
        std::vector<std::string>* warnings);
    uint32_t Fetch(int64_t startFrame, uint32_t frames, int16_t* system, int16_t* microphone) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Opens every audio clip source of `track` relative to `packageDirUtf8`
// (kept alive by the returned shared_ptr holder). Each decoder is opened on
// the calling thread; the flag is checked before every open so a cancelled
// analysis does not keep opening the remaining sources (`cancelled` is set
// on the returned set, whose resolver then only covers what was opened).
struct AudioSourceSet {
    std::vector<std::string> warnings;
    AudioSourceResolver resolver; // valid while the set is alive
    bool cancelled = false;
};
std::shared_ptr<AudioSourceSet> OpenTimelineAudioSources(
    const AudioTrack& track,
    const std::string& packageDirUtf8,
    const std::atomic<bool>* cancelFlag = nullptr);

// Sound-synth onsets of a timeline on the output clock: key events (already
// on the source clock) are remapped like the overlays, mouse clicks follow
// the remapped mouse track, whooshes follow the motion track's zoom clips.
// Empty when the synth is disabled.
std::vector<SynthEvent> BuildTimelineSynthEvents(
    const EditTimeline& timeline,
    const std::vector<KeyEventRecord>& keyEvents,
    const std::vector<MouseEventRecord>& mouseEvents);

} // namespace mortalsc
