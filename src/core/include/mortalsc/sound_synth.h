#pragma once

// Pure C++ procedural sound synthesis for the v0.11 Sound Synth track.
// Every sound is generated from deterministic oscillators, filtered
// pseudo-random noise and envelopes; no audio samples are loaded from disk.
// The same (kind, variant, pitch) always renders bit-identical PCM.

#include "mortalsc/json_lite.h"
#include "mortalsc/recording_events.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace mortalsc {

struct ScenePreset;

// ---------------------------------------------------------------------------
// Settings (value object; persisted inside the optional `audio` block of
// edit_timeline.json and inside scene presets)
// ---------------------------------------------------------------------------

enum class SynthTypingSound : int { Mechanical = 0, Membrane = 1, Soft = 2, Typewriter = 3 };
enum class SynthClickSound : int { Crisp = 0, Soft = 1, Deep = 2 };
enum class SynthWhooshSound : int { Airy = 0, Cinematic = 1 };

constexpr int kSynthTypingSoundCount = 4;
constexpr int kSynthClickSoundCount = 3;
constexpr int kSynthWhooshSoundCount = 2;
constexpr double kSynthGainMinDb = -60.0;
constexpr double kSynthGainMaxDb = 6.0;
constexpr double kSynthPitchMin = 0.5;
constexpr double kSynthPitchMax = 2.0;
constexpr double kSynthTypingGapMinMs = 0.0;
constexpr double kSynthTypingGapMaxMs = 1000.0;

const char* ToString(SynthTypingSound v) noexcept;
const char* ToString(SynthClickSound v) noexcept;
const char* ToString(SynthWhooshSound v) noexcept;
bool ParseSynthTypingSound(const std::string& text, SynthTypingSound& out) noexcept;
bool ParseSynthClickSound(const std::string& text, SynthClickSound& out) noexcept;
bool ParseSynthWhooshSound(const std::string& text, SynthWhooshSound& out) noexcept;

struct SoundSynthSettings {
    bool enabled = false;
    // Category switches: typing (keyboard), click (mouse), whoosh (zoom).
    bool typingEnabled = true;
    bool clickEnabled = true;
    bool whooshEnabled = false;
    SynthTypingSound typingSound = SynthTypingSound::Mechanical;
    SynthClickSound clickSound = SynthClickSound::Crisp;
    SynthWhooshSound whooshSound = SynthWhooshSound::Airy;
    double typingGainDb = -14.0;  // [kSynthGainMinDb, kSynthGainMaxDb]
    double clickGainDb = -12.0;
    double whooshGainDb = -16.0;
    double pitch = 1.0;           // [kSynthPitchMin, kSynthPitchMax]
    // Minimum spacing between two typing sounds (ms): faster key events are
    // throttled so bursts never turn into a machine gun.
    double typingMinGapMs = 60.0; // [kSynthTypingGapMinMs, kSynthTypingGapMaxMs]
};

bool operator==(const SoundSynthSettings& a, const SoundSynthSettings& b) noexcept;
bool operator!=(const SoundSynthSettings& a, const SoundSynthSettings& b) noexcept;

// True for the neutral default (synth disabled): such a track is omitted
// from edit_timeline.json so existing projects stay byte-identical.
bool IsSoundSynthIdentity(const SoundSynthSettings& s) noexcept;

// Range checks (Ok() when every field is within its documented range).
ErrorInfo ValidateSoundSynthSettings(const SoundSynthSettings& s);

JsonValue SoundSynthSettingsToJson(const SoundSynthSettings& s);
// Strict parse: present keys must have the expected type; unknown enum
// strings are rejected; absent keys keep their defaults.
ErrorInfo ParseSoundSynthSettingsJson(const JsonValue& obj, SoundSynthSettings& out);

// Scene preset bridge: the synth settings travel with a scene preset inside
// its forward-compatible `extensions` object under the "soundSynth" key.
void ApplySoundSynthToPreset(ScenePreset& preset, const SoundSynthSettings& s);
// Returns true when the preset carries sound synth settings (copied to `out`).
bool SoundSynthFromPreset(const ScenePreset& preset, SoundSynthSettings& out);

// ---------------------------------------------------------------------------
// Sound rendering (pure functions)
// ---------------------------------------------------------------------------

enum class SynthSoundKind : int { Typing = 0, Click = 1, Whoosh = 2 };
const char* ToString(SynthSoundKind v) noexcept;
bool ParseSynthSoundKind(const std::string& text, SynthSoundKind& out) noexcept;
int SynthVariantCount(SynthSoundKind kind) noexcept;
// Name of variant `index` of a kind (out-of-range indices name the first).
const char* SynthVariantName(SynthSoundKind kind, int index) noexcept;
// Duration of one rendered sound in milliseconds (independent of pitch).
double SynthSoundDurationMs(SynthSoundKind kind, int variant) noexcept;

struct SynthSound {
    std::vector<int16_t> pcm; // interleaved 48 kHz stereo
    uint32_t frames = 0;
    int64_t Duration100ns() const noexcept;
};

// Renders one sound. Deterministic: identical arguments produce identical
// PCM. `pitch` scales every oscillator / filter frequency ([0.5, 2.0]).
SynthSound RenderSynthSound(
    SynthSoundKind kind,
    int variant,
    double pitch = 1.0,
    uint32_t sampleRate = 48000);

// ---------------------------------------------------------------------------
// Event alignment: sound onsets on the output clock
// ---------------------------------------------------------------------------

struct SynthEvent {
    int64_t time100ns = 0;    // output clock onset
    SynthSoundKind kind = SynthSoundKind::Typing;
    int variant = 0;
    double gainDb = 0.0;      // category gain at render time
    double pitch = 1.0;       // pitch with the per-event variation applied
    int64_t duration100ns = 0;
};

struct SynthEventInputs {
    // Output-clock key events (ms) -> typing sounds; already remapped by the
    // caller (RemapKeyEventsToOutputClock) so removed content is silent.
    const std::vector<KeyEventRecord>* keyEvents = nullptr;
    // Output-clock mouse events (ms); every button "down" is a click.
    const std::vector<MouseEventRecord>* mouseEvents = nullptr;
    // Output-clock [start, end) of every zoom segment (motion track zooms).
    const std::vector<std::pair<int64_t, int64_t>>* zoomIntervals = nullptr;
    int64_t timelineDuration100ns = 0; // events at/after this are dropped (0 = unlimited)
};

// Builds the sorted list of sound onsets for a timeline. Pauses without
// events produce nothing (silence). Typing events closer than
// typingMinGapMs are throttled to one sound.
std::vector<SynthEvent> BuildSynthEvents(
    const SoundSynthSettings& settings,
    const SynthEventInputs& inputs);

// Renders a whole event list into a stereo PCM buffer covering
// [0, duration100ns) on the output clock (bit-identical to rendering the
// events one by one through RenderSynthSound and summing).
SynthSound RenderSynthEventTrack(
    const std::vector<SynthEvent>& events,
    int64_t duration100ns,
    uint32_t sampleRate = 48000);

} // namespace mortalsc
