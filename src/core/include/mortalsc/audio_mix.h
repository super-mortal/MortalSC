#pragma once

// v0.11 multi-track audio mix: value model, validation, JSON persistence and
// ripple remapping helpers for the optional `audio` block of
// edit_timeline.json (schema 4 since v0.11; saved under the current schema 5 since v0.12). The module is pure logic: no Media
// Foundation, no device access. The DSP engine (audio_mix_engine.h) and the
// editor UI consume this model; every edit operation lives in
// edit_timeline.h because it operates on a whole EditTimeline snapshot.
//
// Layout of the block:
//   system / microphone   bus gain + mute (+ denoise for the microphone)
//   ducking               voice ducking of music / sfx / synth buses
//   loudness              whole-timeline loudness normalization (LUFS)
//   limiter               peak soft limiter on the master bus
//   sources               imported audio files (music, sfx, voiceover WAV)
//   clips                 audio clips on up to kAudioMaxLanes lanes
//   soundSynth            procedural operation sound effects
// Identity sub-objects are omitted when serialized, so a project that never
// touched audio keeps its byte-identical v0.10 layout.

#include "mortalsc/json_lite.h"
#include "mortalsc/sound_synth.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// Settings ranges
// ---------------------------------------------------------------------------

constexpr double kAudioBusGainMinDb = -60.0;
constexpr double kAudioBusGainMaxDb = 12.0;
constexpr double kAudioClipGainMinDb = -60.0;
constexpr double kAudioClipGainMaxDb = 12.0;
constexpr double kAudioDuckingAttackMinMs = 1.0;
constexpr double kAudioDuckingAttackMaxMs = 500.0;
constexpr double kAudioDuckingReleaseMinMs = 10.0;
constexpr double kAudioDuckingReleaseMaxMs = 5000.0;
constexpr double kAudioDuckingDepthMinDb = 0.0;
constexpr double kAudioDuckingDepthMaxDb = 24.0;
constexpr double kAudioDuckingThresholdMinDb = -80.0;
constexpr double kAudioDuckingThresholdMaxDb = 0.0;
constexpr double kAudioLoudnessTargetMinLufs = -30.0;
constexpr double kAudioLoudnessTargetMaxLufs = -6.0;
constexpr double kAudioLimiterCeilingMinDb = -24.0;
constexpr double kAudioLimiterCeilingMaxDb = 0.0;
constexpr double kAudioClipSpeedMin = 0.5;
constexpr double kAudioClipSpeedMax = 2.0;
constexpr int kAudioMaxLanes = 8;
// Shortest / longest audio clip the model accepts (1 ms .. 12 h).
constexpr int64_t kAudioMinClipDuration100ns = 10'000LL;
constexpr int64_t kAudioMaxClipDuration100ns = 12LL * 3600LL * 10'000'000LL;
// Probed durations of compressed audio may differ from the decodable span
// by a few frames; clip out-points may exceed the probe by this much.
constexpr int64_t kAudioSourceDurationTolerance100ns = 1'000'000LL;

// ---------------------------------------------------------------------------
// Enums
// ---------------------------------------------------------------------------

enum class AudioDenoiseMode : int { Off = 0, Light = 1, Standard = 2, Strong = 3 };
enum class AudioBusRole : int { System = 0, Microphone = 1 };
enum class AudioClipKind : int { Music = 0, Sfx = 1, Voiceover = 2 };

const char* ToString(AudioDenoiseMode v) noexcept;
const char* ToString(AudioBusRole v) noexcept;
const char* ToString(AudioClipKind v) noexcept;
bool ParseAudioDenoiseMode(const std::string& text, AudioDenoiseMode& out) noexcept;
bool ParseAudioBusRole(const std::string& text, AudioBusRole& out) noexcept;
bool ParseAudioClipKind(const std::string& text, AudioClipKind& out) noexcept;

// ---------------------------------------------------------------------------
// Settings (value objects)
// ---------------------------------------------------------------------------

struct AudioBusSettings {
    double gainDb = 0.0;                       // [kAudioBusGainMinDb, kAudioBusGainMaxDb]
    bool muted = false;
    AudioDenoiseMode denoise = AudioDenoiseMode::Off; // microphone only

    bool operator==(const AudioBusSettings& o) const noexcept {
        return gainDb == o.gainDb && muted == o.muted && denoise == o.denoise;
    }
    bool operator!=(const AudioBusSettings& o) const noexcept { return !(*this == o); }
};

struct AudioDuckingSettings {
    bool enabled = false;
    double attackMs = 20.0;      // [1, 500]
    double releaseMs = 300.0;    // [10, 5000]
    double depthDb = 12.0;       // [0, 24] attenuation while a voice is present
    double thresholdDb = -40.0;  // [-80, 0] side-chain level that counts as voice

    bool operator==(const AudioDuckingSettings& o) const noexcept {
        return enabled == o.enabled && attackMs == o.attackMs && releaseMs == o.releaseMs &&
               depthDb == o.depthDb && thresholdDb == o.thresholdDb;
    }
    bool operator!=(const AudioDuckingSettings& o) const noexcept { return !(*this == o); }
};

struct AudioLoudnessSettings {
    bool enabled = false;
    double targetLufs = -16.0;   // [kAudioLoudnessTargetMinLufs, kAudioLoudnessTargetMaxLufs]

    bool operator==(const AudioLoudnessSettings& o) const noexcept {
        return enabled == o.enabled && targetLufs == o.targetLufs;
    }
    bool operator!=(const AudioLoudnessSettings& o) const noexcept { return !(*this == o); }
};

struct AudioLimiterSettings {
    bool enabled = false;
    double ceilingDb = -1.0;     // [kAudioLimiterCeilingMinDb, kAudioLimiterCeilingMaxDb]

    bool operator==(const AudioLimiterSettings& o) const noexcept {
        return enabled == o.enabled && ceilingDb == o.ceilingDb;
    }
    bool operator!=(const AudioLimiterSettings& o) const noexcept { return !(*this == o); }
};

ErrorInfo ValidateAudioBusSettings(const AudioBusSettings& s, AudioBusRole role);
ErrorInfo ValidateAudioDuckingSettings(const AudioDuckingSettings& s);
ErrorInfo ValidateAudioLoudnessSettings(const AudioLoudnessSettings& s);
ErrorInfo ValidateAudioLimiterSettings(const AudioLimiterSettings& s);

// ---------------------------------------------------------------------------
// Sources & clips
// ---------------------------------------------------------------------------

struct AudioFileSource {
    std::string id;                 // unique, non-empty
    // Package-relative path ("media/bgm.mp3", "audio/voiceover_1.wav") when
    // external == false; otherwise the referenced file path.
    std::string path;
    bool external = false;
    std::string displayName;
    std::string originalPath;       // import-time absolute path (relink hint)
    // Probed metadata (informational cache, refreshed by Import/Probe).
    int64_t duration100ns = 0;      // 0 = unknown
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    std::string codec;
};

struct AudioClip {
    std::string id;                 // unique, non-empty
    std::string sourceId;           // must resolve to an AudioFileSource
    AudioClipKind kind = AudioClipKind::Music;
    int64_t start100ns = 0;         // output clock
    int64_t sourceIn100ns = 0;      // in-point (inclusive)
    int64_t sourceOut100ns = 0;     // out-point (exclusive)
    double speed = 1.0;             // [kAudioClipSpeedMin, kAudioClipSpeedMax]
    int64_t duration100ns = 0;      // round((out - in) / speed), recomputed by Sort()
    double gainDb = 0.0;            // [kAudioClipGainMinDb, kAudioClipGainMaxDb]
    int64_t fadeIn100ns = 0;        // linear fade-in from the clip start
    int64_t fadeOut100ns = 0;       // linear fade-out towards the clip end
    bool muted = false;
    bool locked = false;            // exempt from ripple remapping
    int lane = 0;                   // [0, kAudioMaxLanes); clips in a lane never overlap
    std::string label;

    int64_t End100ns() const noexcept { return start100ns + duration100ns; }
};

// Output duration of an audio clip: round((out - in) / speed).
int64_t AudioClipDuration100ns(const AudioClip& clip) noexcept;
bool IsAudioClipSpeedValid(double speed) noexcept;
bool IsAudioLaneValid(int lane) noexcept;

struct AudioTrack {
    AudioBusSettings system;
    AudioBusSettings microphone;
    AudioDuckingSettings ducking;
    AudioLoudnessSettings loudness;
    AudioLimiterSettings limiter;
    std::vector<AudioFileSource> sources;  // insertion order
    std::vector<AudioClip> clips;          // sorted by (start, id)
    SoundSynthSettings synth;

    bool operator==(const AudioTrack& o) const;
    bool operator!=(const AudioTrack& o) const;

    const AudioClip* FindClip(const std::string& id) const noexcept;
    const AudioFileSource* FindSource(const std::string& id) const noexcept;
    // Stable-sorts clips by (start, id) and recomputes every duration from
    // its source range and speed.
    void Sort();
    // First lane in [0, kAudioMaxLanes) with no clip overlapping
    // [start100ns, end100ns), or -1 when every lane is taken.
    int FirstFreeLane(int64_t start100ns, int64_t end100ns, const AudioClip* ignore = nullptr) const noexcept;
    // Number of lanes that hold at least one clip (0 when there are no clips).
    int UsedLaneCount() const noexcept;
};

// True for the neutral default: the whole `audio` key is omitted from
// edit_timeline.json so untouched projects stay byte-identical.
bool IsAudioIdentity(const AudioTrack& a) noexcept;

// Absolute UTF-8 path of an audio source's file (same rules as
// ResolveEditSourcePathUtf8).
Result<std::string> ResolveAudioSourcePathUtf8(
    const AudioFileSource& source,
    const std::string& packageDirUtf8);

// ---------------------------------------------------------------------------
// Validation / persistence
// ---------------------------------------------------------------------------

// Structural validation: settings in range, unique ids (also against
// `reservedIds` = every other id of the timeline), resolvable references,
// sorted non-overlapping lanes, clips inside [0, timelineDuration100ns).
// Returns every problem found (empty when valid).
std::vector<ErrorInfo> ValidateAudioTrack(
    const AudioTrack& audio,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& reservedIds);

// Strict parse (present keys must have the expected type, unknown enum
// strings are rejected, absent keys keep their defaults). Identity
// sub-objects that are absent stay identity.
Result<AudioTrack> ParseAudioTrackJson(const JsonValue& obj);
// Deterministic serialization; identity sub-objects are omitted.
JsonValue AudioTrackToJson(const AudioTrack& audio);

std::string FormatAudioSummary(const AudioTrack& audio);
std::string FormatAudioClipLine(const AudioTrack& audio, const AudioClip& clip, int index);

// ---------------------------------------------------------------------------
// Ripple remapping of audio clips (used by edit_timeline.cpp). Locked clips
// are never touched. Unlocked clips follow the content:
//   Removed  - clips inside the removed range vanish, later clips shift left,
//              a clip straddling the range is split into its head and tail.
//   Inserted - clips at/after the position shift right; a clip straddling the
//              position keeps playing (sourceOut grows, limited by the
//              source's probed duration).
//   Rescaled - a clip inside the re-timed range is re-timed with it (speed
//              changes), later clips shift by the duration difference, a clip
//              straddling it keeps its speed and grows/shrinks at its tail.
// Remnants shorter than 1 ms disappear with the removed content.
// ---------------------------------------------------------------------------

void RemapAudioTrackRemoved(AudioTrack& audio, int64_t a100ns, int64_t b100ns, const std::function<std::string()>& newClipId);
void RemapAudioTrackInserted(AudioTrack& audio, int64_t pos100ns, int64_t dur100ns);
void RemapAudioTrackRescaled(AudioTrack& audio, int64_t a100ns, int64_t oldDur100ns, int64_t newDur100ns);
// Clips reaching past the timeline end are trimmed to it (clips starting at /
// after the end are dropped).
void ClampAudioTrackToDuration(AudioTrack& audio, int64_t timelineDuration100ns);

// Re-bins every clip into the lowest free lane (clips sorted by start, then
// id). Deterministic: the same clip set always yields the same layout.
// Returns the number of lanes used after compaction.
int CompactAudioLanes(AudioTrack& audio);

// Sets sourceIn/sourceOut so the clip spans exactly [start100ns, end100ns)
// at its current speed. Returns false when the remaining range is empty.
bool SetAudioClipRange(AudioClip& clip, int64_t start100ns, int64_t end100ns);

// Probed audio file information (Media Foundation).
struct AudioFileInfo {
    bool valid = false;
    int64_t duration100ns = 0;
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    std::string codec;
    std::string error;
};

// Probes any Media Foundation audio source (WAV / MP3 / M4A / MP4 ...):
// duration, sample rate, channel count and codec name.
AudioFileInfo ProbeAudioFileInfo(
    const std::string& pathUtf8,
    const std::atomic<bool>* cancelFlag = nullptr);

// Fills the probed metadata of `source` from a file (no-op on failure, the
// error is returned).
ErrorInfo ProbeAudioFileSource(AudioFileSource& source, const std::string& resolvedPathUtf8);

} // namespace mortalsc
