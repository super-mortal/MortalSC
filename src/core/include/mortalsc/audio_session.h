#pragma once

// v0.11 editor preview audio: the export mix engine (AudioMixEngine) bound
// to one timeline snapshot of a package. The editor's audio thread renders
// the playhead through this session, so what the user hears is the chain the
// MP4 / .m4a export renders: bus gains -> microphone denoise -> music / sfx /
// synth with voice ducking -> static loudness gain -> soft limiter.
//
// Threading: Open / Close / Render belong to one thread (the audio thread,
// which must have Media Foundation running). ApplyAnalysis() only transfers
// numbers (duck envelope, gain) and is serialized against Render().

#include "mortalsc/audio_mix_engine.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/timeline_export.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

class TimelineAudioSession {
public:
    TimelineAudioSession();
    ~TimelineAudioSession();
    TimelineAudioSession(const TimelineAudioSession&) = delete;
    TimelineAudioSession& operator=(const TimelineAudioSession&) = delete;

    // Binds a copy of `timeline` of the package: opens every imported audio
    // source and the package bus source (system / microphone tracks). Any
    // analysis result of a previous snapshot is dropped -- hand over a fresh
    // AnalyzeTimelineAudioMix() result with ApplyAnalysis(). Until then the
    // mix plays without ducking and with 0 dB loudness gain.
    ErrorInfo Open(
        const std::string& packageDirUtf8,
        const EditTimeline& timeline,
        std::vector<KeyEventRecord> keyEvents,
        std::vector<MouseEventRecord> mouseEvents,
        std::vector<std::string>* warnings);
    // Open() for the editor: also loads the package's keyboard / mouse event
    // tracks for the sound synth (LoadTimelineSynthEventTracks, the rules the
    // exports follow), so the preview hears what the export renders.
    ErrorInfo OpenPackage(
        const std::string& packageDirUtf8,
        const EditTimeline& timeline,
        std::vector<std::string>* warnings);
    void Close();
    bool IsOpen() const noexcept;
    int64_t TotalFrames() const noexcept;
    int64_t Duration100ns() const noexcept;

    // Applies a finished whole-timeline analysis (ducking envelope + loudness
    // gain). Returns false (nothing applied) when it was not produced for
    // the bound timeline's duration.
    bool ApplyAnalysis(const TimelineAudioAnalysis& analysis);
    bool HasDuckEnvelope() const noexcept;
    double LoudnessGainDb() const noexcept;

    // Renders [startFrame, startFrame + frames) of the output clock.
    // Returns false when cancelled.
    bool Render(
        int64_t startFrame,
        uint32_t frames,
        int16_t* outStereo,
        const std::atomic<bool>* cancelFlag = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mortalsc
