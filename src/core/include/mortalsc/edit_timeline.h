#pragma once

#include "mortalsc/audio_mix.h"
#include "mortalsc/html_motion_timeline.h"
#include "mortalsc/motion_track.h"
#include "mortalsc/project.h"
#include "mortalsc/scene_timeline.h"
#include "mortalsc/visual_timeline.h"
#include "mortalsc/subtitle_track.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.8 NLE Core: immutable main-track multi-clip edit timeline.
//
// The edit timeline is a value object: every edit operation takes a const
// timeline and returns a brand-new normalized timeline, so undo/redo can hold
// plain immutable snapshots (see edit_history.h). All positions use 100 ns
// integer units on the respective clock (output timeline or source media),
// matching the Media Foundation / TrackClockModel conventions used elsewhere.
//
// Persistence: an optional `edit_timeline.json` inside the .mortalsc package.
// Packages without the file (every v0.6/v0.7 project) load as one whole
// primary-screen clip via BuildLegacyTimelineFromManifest(). project.json is
// never touched by this module, so v0.7 readers stay byte-compatible.
//
// Schema versions:
//   1 - v0.8 multi-clip timeline (sources / clips / markers)
//   2 - v0.9 adds the optional `motion` object (Auto-Zoom, 3D track,
//       opening, effects). v1 files load with an empty motion track; the key
//       is omitted when the track is empty, so motion-free projects stay
//       byte-identical apart from the version number.
//   3 - v0.10 adds the optional `scene` object (canvas aspect/crop, dynamic
//       backgrounds, card layout, vector mockup frame, post-production camera
//       layout/beauty/motion clips, scene presets & cross-cut transitions).
//       v1/v2 files load with an identity scene; the key is omitted when the
//       scene is identity.
//   4 - v0.11 adds the optional `audio` object (system/microphone bus gain,
//       mute and denoise, voice ducking, loudness normalization, peak
//       limiter, imported music/sfx/voiceover clips and procedural sound
//       effects). v1..v3 files load with an identity audio mix; the key is
//       omitted when the mix is identity, so untouched projects stay
//       byte-identical apart from the version number.
//   5 - v0.12 adds the optional `visual` object (privacy blur / spotlight
//       clips, multi-layer B-Roll overlay video, image stickers with
//       animations, camera/overlay order). v1..v4 files load with an empty
//       visual track; the key is omitted when the track is empty, so projects
//       without visual clips stay byte-identical apart from the version number.
//   6 - v0.13 adds the optional `subtitles` object (bilingual subtitle track,
//       style inspector settings, entrance animations, holdToNext). v1..v5
//       files load with an empty default subtitle track; the key is omitted
//       when the subtitle track is identity.
//   7 - v0.14 adds the optional `htmlMotion` object (HTML motion overlay
//       clips on two overlay lanes) and the main-track clip kind "motion"
//       (full-screen chapter transitions carrying an inline `htmlMotion`
//       object with template / parameter overrides / element edits). v1..v6
//       files load with an empty html motion track; both keys are omitted
//       while unused, so projects without v0.14 data stay byte-identical
//       apart from the version number.
// ---------------------------------------------------------------------------

constexpr int kCurrentEditTimelineSchemaVersion = 7;
constexpr const char* kEditTimelineFileName = "edit_timeline.json";

constexpr int64_t kEditTimeUnitsPerSecond = 10'000'000LL;
constexpr double kEditMinClipSpeed = 1.0;
constexpr double kEditMaxClipSpeed = 100.0;
// Shortest clip / black / freeze segment the model accepts (1 ms).
constexpr int64_t kEditMinClipDuration100ns = 10'000LL;
// Longest single clip allowed (12 h), guards against absurd persisted values.
constexpr int64_t kEditMaxClipDuration100ns = 12LL * 3600LL * kEditTimeUnitsPerSecond;

enum class EditClipKind {
    Media = 0,   // plays a source range [sourceIn, sourceOut) at `speed`
    Freeze = 1,  // holds the frame of `sourceId` at `sourceIn` for `duration`
    Black = 2,   // solid black for `duration`
    Motion = 3   // v0.14 full-screen HTML motion chapter transition (`htmlMotion`)
};

const char* ToString(EditClipKind kind) noexcept;
bool ParseEditClipKind(const std::string& text, EditClipKind& out) noexcept;

enum class EditSourceKind {
    // The package's primary screen track. This is the source's identity: it
    // carries the mouse/key event overlays, the camera picture-in-picture and
    // the package WAV audio (system / microphone), and it keeps all of that
    // when it is relinked to a file outside the package (only `external` and
    // `path` change; RelinkSource never turns it into External).
    Screen = 0,
    External = 1  // imported media (plain MP4 or another project's screen track)
};

const char* ToString(EditSourceKind kind) noexcept;
bool ParseEditSourceKind(const std::string& text, EditSourceKind& out) noexcept;

struct EditMediaSource {
    std::string id;                // unique, non-empty
    EditSourceKind kind = EditSourceKind::External;
    // Package-relative path ("tracks/screen.mp4", "media/clip.mp4") when
    // external == false; otherwise the referenced media path (absolute, or
    // relative to the package directory).
    std::string path;
    bool external = false;
    std::string displayName;
    // Import-time absolute path; only used as a relink hint, never required.
    std::string originalPath;
    // Probed metadata (informational cache, refreshed by RelinkSource/Import).
    uint32_t width = 0;
    uint32_t height = 0;
    double fps = 0.0;
    int64_t duration100ns = 0;     // 0 = unknown
    bool hasAudio = false;
    std::string videoCodec;
    std::string audioCodec;
};

struct EditClip {
    std::string id;                 // unique, non-empty
    EditClipKind kind = EditClipKind::Media;
    std::string sourceId;           // Media/Freeze: must resolve to a source
    int64_t sourceIn100ns = 0;      // Media: in-point (inclusive); Freeze: frozen frame time
    int64_t sourceOut100ns = 0;     // Media: out-point (exclusive); Freeze: == sourceIn
    double speed = 1.0;             // Media only, [kEditMinClipSpeed, kEditMaxClipSpeed]
    int64_t timelineStart100ns = 0; // output position; always recomputed by normalization
    int64_t duration100ns = 0;      // Media: round((out - in) / speed); Freeze/Black/Motion: explicit
    std::string label;
    // v0.14: template / params / element edits of a Motion clip (default for
    // every other kind). Ripple edits move the clip as a whole; its content
    // is driven by the clip-local time, so nothing inside needs remapping.
    HtmlMotionClipData htmlMotion;

    int64_t TimelineEnd100ns() const noexcept { return timelineStart100ns + duration100ns; }
};

struct EditMarker {
    std::string id;
    int64_t timeline100ns = 0;      // output clock
    std::string label;
    std::string color;              // optional "#RRGGBB"
};

struct EditTimeline {
    int schemaVersion = kCurrentEditTimelineSchemaVersion;
    std::vector<EditMediaSource> sources;  // insertion order
    std::vector<EditClip> clips;           // sorted by timelineStart, contiguous from 0
    std::vector<EditMarker> markers;       // sorted by timeline100ns
    // v0.9 camera motion (output clock). Empty/identity for every v0.8
    // project; ripple edit operations remap it together with the markers.
    MotionTrack motion;
    // v0.10 visual scene (canvas/crop/background/card/mockup/camera-post/presets).
    // Identity for v0.8/v0.9 projects; ripple edits remap camera motions & clip overrides.
    SceneTrack scene;
    // v0.11 audio mix (bus gains, ducking, loudness, limiter, imported audio
    // clips, sound synth). Identity for every v0.8..v0.10 project; ripple
    // edits remap unlocked audio clips together with the markers.
    AudioTrack audio;
    // v0.12 visual overlays (privacy blur/spotlight, B-Roll overlays, stickers).
    // Empty for v0.8-v0.10 projects; ripple edits remap every visual clip
    // together with the main track so overlays stay on their content.
    VisualTrack visual;
    // v0.13 bilingual subtitle track (output clock). Empty/default for older
    // projects; ripple edits remap subtitle cues together with markers/motion/scene/visual.
    SubtitleTrack subtitles;
    // v0.14 HTML motion overlay clips (two lanes, rendered by the WebView2
    // motion engine). Empty for every v0.8..v0.12 project; ripple edits remap
    // the overlays exactly like the visual clips.
    HtmlMotionTrack htmlMotion;
    // Runtime-only: true when synthesized from a package without edit_timeline.json.
    bool derivedFromLegacyProject = false;

    int64_t Duration100ns() const noexcept;
    const EditClip* FindClip(const std::string& id) const noexcept;
    const EditMediaSource* FindSource(const std::string& id) const noexcept;
    // Index of the clip containing timeline100ns (start inclusive, end
    // exclusive), or -1 when the position is outside every clip.
    int FindClipIndexAt(int64_t timeline100ns) const noexcept;
    const EditClip* ClipAt(int64_t timeline100ns) const noexcept;
    // The first source with kind == Screen (the primary screen identity, also
    // when it currently references a file outside the package), or nullptr.
    const EditMediaSource* PrimaryScreenSource() const noexcept;
};

// ---------------------------------------------------------------------------
// Validation / normalization
// ---------------------------------------------------------------------------

// Structural validation: unique non-empty ids, resolvable references, valid
// ranges/speeds/durations, clips sorted and gapless, markers sorted and in
// range. Returns every problem found (empty when valid).
std::vector<ErrorInfo> ValidateEditTimeline(const EditTimeline& timeline);

// Normalizes a timeline: trims/sorts clips by timelineStart, recomputes Media
// clip durations from (sourceOut - sourceIn) / speed, rebuilds the contiguous
// output layout, sorts markers. Fails (with the validation problems joined)
// when the input is structurally invalid.
Result<EditTimeline> NormalizeEditTimeline(EditTimeline timeline);

// Which parts of a timeline a source-file check covers. `All` checks every
// referenced file (MP4 export, --timeline-info). `AudioMix` only covers what the
// audio mix actually reads: main-track and B-Roll video sources (their audio
// tracks are mixed) — sticker images are never decoded for a .m4a export, so a
// missing PNG must not block it.
enum class EditSourceFileScope {
    All,
    AudioMix,
};

// Checks that every referenced source file exists within `scope`. Returns one
// error per missing/invalid source (empty when all resolve).
std::vector<ErrorInfo> ValidateEditSourceFiles(
    const EditTimeline& timeline,
    const std::string& packageDirUtf8,
    EditSourceFileScope scope = EditSourceFileScope::All);

// Absolute UTF-8 path of a source's media file.
Result<std::string> ResolveEditSourcePathUtf8(
    const EditMediaSource& source,
    const std::string& packageDirUtf8);

// ---------------------------------------------------------------------------
// Time mapping (output clock <-> source clock). Pure functions; no drift: every
// mapping is computed exactly from the clip start, never accumulated.
// ---------------------------------------------------------------------------

struct EditSourceTimeRef {
    int clipIndex = -1;
    const EditClip* clip = nullptr;         // nullptr when outside every clip
    const EditMediaSource* source = nullptr; // nullptr for Black/Motion clips / outside
    int64_t source100ns = 0;                 // valid when source != nullptr
    bool frozen = false;                     // Freeze clip: source time is held
};

// Maps an output-timeline position to its clip and source media time.
EditSourceTimeRef MapOutputTimeToSource(const EditTimeline& timeline, int64_t timeline100ns) noexcept;

// Maps an output-timeline position to the source media time inside `clip`.
int64_t MapOutputTimeToClipSource(const EditClip& clip, int64_t timeline100ns) noexcept;

// Maps a source media time to the output position inside `clip` (inverse of
// MapOutputTimeToClipSource).
int64_t MapClipSourceToOutputTime(const EditClip& clip, int64_t source100ns) noexcept;

// Remaps source-clock event tracks (primary screen source) onto the output
// clock. Only Media clips contribute; events falling outside every Media clip
// range (removed content) are dropped. Freeze/Black clips emit no events:
// their visual state is derived by evaluating the source-clock tracks at the
// mapped source time (MapOutputTimeToSource). Event payloads are untouched.
std::vector<MouseEventRecord> RemapMouseEventsToOutputClock(
    const EditTimeline& timeline,
    const std::vector<MouseEventRecord>& sourceEvents);
std::vector<KeyEventRecord> RemapKeyEventsToOutputClock(
    const EditTimeline& timeline,
    const std::vector<KeyEventRecord>& sourceEvents);

// ---------------------------------------------------------------------------
// Edit operations. All are pure: input untouched, result normalized or error.
// Ripple semantics: deleting/shortening shifts later clips left, inserting or
// slowing down shifts them right. Markers follow content (shifted with ripple,
// dropped when their position is removed, rescaled inside a re-timed clip).
// ---------------------------------------------------------------------------

Result<EditTimeline> SplitClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    int64_t timeline100ns);

enum class EditTrimSide { Before = 0, After = 1 };
const char* ToString(EditTrimSide side) noexcept;
bool ParseEditTrimSide(const std::string& text, EditTrimSide& out) noexcept;

// Ripple-trims the clip head (Before: [start, pos)) or tail (After: [pos, end)).
Result<EditTimeline> RippleTrimClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    EditTrimSide side,
    int64_t timeline100ns);

Result<EditTimeline> RippleDeleteClip(const EditTimeline& timeline, const std::string& clipId);

// Deletes [start, end) across clips (partially covered clips are trimmed).
Result<EditTimeline> RippleDeleteRange(
    const EditTimeline& timeline,
    int64_t start100ns,
    int64_t end100ns);

// Merges two adjacent Media clips of the same source whose source ranges are
// contiguous and whose speeds match.
Result<EditTimeline> MergeClips(
    const EditTimeline& timeline,
    const std::string& firstClipId,
    const std::string& secondClipId);

// Merges every mergeable neighbour pair; mergedCount receives the number of
// merges performed (may be 0).
Result<EditTimeline> MergeAllAdjacentClips(
    const EditTimeline& timeline,
    size_t* mergedCount = nullptr);

// Splits `clipId` at timeline100ns and inserts a Freeze clip of the frame at
// that position. Allowed at the clip end (freezes the last frame).
Result<EditTimeline> InsertFreezeFrame(
    const EditTimeline& timeline,
    const std::string& clipId,
    int64_t timeline100ns,
    int64_t duration100ns);

// Inserts a Black clip at timeline100ns (splits the covered clip; appends
// when timeline100ns == total duration). The v0.14 chapter transition is the
// analogous Motion clip: InsertHtmlMotionTransition (html_motion_timeline.h).
Result<EditTimeline> InsertBlack(
    const EditTimeline& timeline,
    int64_t timeline100ns,
    int64_t duration100ns);

// Inserts a Media clip of an EXISTING source (media bin -> timeline) at
// timeline100ns (splits the covered clip; appends at the end when
// timeline100ns == total duration or -1). The clip plays [sourceIn100ns,
// sourceOut100ns) of the source at `speed`; sourceOut100ns < 0 means "to the
// end of the source" (requires the probed source duration to be known).
Result<EditTimeline> InsertClipFromSource(
    const EditTimeline& timeline,
    const std::string& sourceId,
    int64_t atTimeline100ns,
    int64_t sourceIn100ns = 0,
    int64_t sourceOut100ns = -1,
    double speed = 1.0,
    const std::string& label = {});

Result<EditTimeline> SetClipSpeed(
    const EditTimeline& timeline,
    const std::string& clipId,
    double speed);

Result<EditTimeline> SetClipLabel(
    const EditTimeline& timeline,
    const std::string& clipId,
    const std::string& label);

Result<EditTimeline> AddMarker(
    const EditTimeline& timeline,
    int64_t timeline100ns,
    const std::string& label,
    const std::string& color = {});

Result<EditTimeline> RemoveMarker(const EditTimeline& timeline, const std::string& markerId);

// Drops sources no longer referenced by any clip.
Result<EditTimeline> RemoveUnusedSources(const EditTimeline& timeline);

// ---------------------------------------------------------------------------
// v0.11 audio mix operations (pure like every other edit operation; the
// result is normalized, so clips are kept inside the timeline end).
// ---------------------------------------------------------------------------

enum class ImportMediaMode { Copy = 0, Reference = 1 };
const char* ToString(ImportMediaMode mode) noexcept;
bool ParseImportMediaMode(const std::string& text, ImportMediaMode& out) noexcept;

Result<EditTimeline> SetTimelineAudioBus(
    const EditTimeline& timeline,
    AudioBusRole role,
    const AudioBusSettings& settings);
Result<EditTimeline> SetTimelineAudioDucking(const EditTimeline& timeline, const AudioDuckingSettings& settings);
Result<EditTimeline> SetTimelineAudioLoudness(const EditTimeline& timeline, const AudioLoudnessSettings& settings);
Result<EditTimeline> SetTimelineAudioLimiter(const EditTimeline& timeline, const AudioLimiterSettings& settings);
Result<EditTimeline> SetTimelineSoundSynth(const EditTimeline& timeline, const SoundSynthSettings& settings);

// Adds an audio file source (media bin); `source.id` is assigned when empty.
Result<EditTimeline> AddAudioSource(const EditTimeline& timeline, AudioFileSource source);
// Drops audio sources no longer referenced by any audio clip.
Result<EditTimeline> RemoveUnusedAudioSources(const EditTimeline& timeline);

// Adds an audio clip. `clip.id` is assigned when empty; `clip.lane` < 0 picks
// the first free lane at the clip position. Fails when the lane is taken or
// the source is unknown. The clip is trimmed to the timeline end.
Result<EditTimeline> AddAudioClip(const EditTimeline& timeline, AudioClip clip);
Result<EditTimeline> RemoveAudioClip(const EditTimeline& timeline, const std::string& clipId);
// Splits the clip at an interior position into two clips (same lane).
Result<EditTimeline> SplitAudioClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    int64_t timeline100ns);
// Non-ripple trim of a single audio clip (the timeline does not move).
Result<EditTimeline> TrimAudioClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    EditTrimSide side,
    int64_t timeline100ns);
// Moves a clip on the output clock (no ripple); newLane < 0 keeps the lane.
Result<EditTimeline> MoveAudioClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    int64_t newStart100ns,
    int newLane = -1);
Result<EditTimeline> SetAudioClipGain(const EditTimeline& timeline, const std::string& clipId, double gainDb);
Result<EditTimeline> SetAudioClipFades(
    const EditTimeline& timeline,
    const std::string& clipId,
    int64_t fadeIn100ns,
    int64_t fadeOut100ns);
// Changes the playback speed; the source range is kept, so the clip gets
// shorter or longer (no ripple).
Result<EditTimeline> SetAudioClipSpeed(const EditTimeline& timeline, const std::string& clipId, double speed);
Result<EditTimeline> SetAudioClipMuted(const EditTimeline& timeline, const std::string& clipId, bool muted);
Result<EditTimeline> SetAudioClipLocked(const EditTimeline& timeline, const std::string& clipId, bool locked);
Result<EditTimeline> SetAudioClipLane(const EditTimeline& timeline, const std::string& clipId, int lane);
Result<EditTimeline> SetAudioClipKind(const EditTimeline& timeline, const std::string& clipId, AudioClipKind kind);
Result<EditTimeline> SetAudioClipLabel(const EditTimeline& timeline, const std::string& clipId, const std::string& label);
// One-click tidy: re-bins every clip into the lowest free lane.
Result<EditTimeline> CompactTimelineAudioLanes(const EditTimeline& timeline);

struct AudioImportRequest {
    std::string packageDirUtf8;
    std::string mediaPathUtf8;          // audio file (WAV / MP3 / M4A / MP4 ...)
    ImportMediaMode mode = ImportMediaMode::Copy;
    int64_t atTimeline100ns = 0;        // clip start on the output clock
    int64_t sourceIn100ns = 0;          // source in-point
    int64_t duration100ns = -1;         // -1 = to the end of the source
    AudioClipKind kind = AudioClipKind::Music;
    int lane = -1;                      // -1 = first free lane
    std::string displayName;
    std::string label;
    bool dryRun = false;                // validate and report only: copies nothing
};

struct AudioImportOutcome {
    EditTimeline timeline;
    std::string storedPathUtf8;         // package-relative for copies, absolute otherwise
    bool copied = false;
    std::string sourceId;
    std::string clipId;
    AudioFileInfo probe;
};

// Probes an audio file via Media Foundation, copies it into the package's
// media/ folder (or references it in place) and adds it as a source plus a
// clip. A copy made by this call is removed again when the import fails.
// With request.dryRun the media file is probed and the resulting source /
// clip are reported, but nothing is copied.
Result<AudioImportOutcome> ImportAudioFile(
    const EditTimeline& timeline,
    const AudioImportRequest& request,
    const std::atomic<bool>* cancelFlag = nullptr);

// Leading-silence trim of a recorded voice-over take from its per-chunk peak
// envelope (one entry per mixer chunk of chunk100ns): the take is cut to
// keepLead100ns before the first chunk whose peak reaches voicedPeak. A take
// that never reaches the threshold (quiet throughout) is not trimmed at all
// rather than cut down to its last few chunks. Returns 0 when nothing is
// trimmed.
int64_t VoiceoverLeadTrim100ns(
    const std::vector<float>& peaks,
    int64_t chunk100ns,
    int64_t keepLead100ns,
    float voicedPeak);

// Adds a recorded voice-over WAV (normally written by the editor into
// <package>/audio/) as a source plus a Voiceover clip starting at
// start100ns (trimmed to the timeline end).
Result<AudioImportOutcome> PlaceVoiceoverClip(
    const EditTimeline& timeline,
    const std::string& packageDirUtf8,
    const std::string& wavPathUtf8,
    int64_t start100ns,
    const std::string& label = {},
    const std::atomic<bool>* cancelFlag = nullptr);

// Sound-synth onsets on the output clock for a timeline: the source-clock key
// and mouse events are remapped through the Media clips of the primary screen
// source, zoom intervals come from the motion track.
std::vector<SynthEvent> BuildTimelineSynthEvents(
    const EditTimeline& timeline,
    const std::vector<KeyEventRecord>& sourceKeyEvents,
    const std::vector<MouseEventRecord>& sourceMouseEvents);

// ---------------------------------------------------------------------------
// Multi-source import & relink
// ---------------------------------------------------------------------------

struct ImportMediaRequest {
    // Package that receives the import (copy destination / relative base).
    std::string packageDirUtf8;
    // External MP4 file or another .mortalsc package directory.
    std::string mediaPathUtf8;
    ImportMediaMode mode = ImportMediaMode::Copy;
    // Output position; -1 appends at the end. Inside a clip the clip is split.
    int64_t atTimeline100ns = -1;
    std::string displayName; // optional
};

struct ImportMediaOutcome {
    EditTimeline timeline;
    std::string storedPathUtf8;   // package-relative for copies, absolute otherwise
    bool copied = false;
    bool createdNew = false;      // this call copied a NEW file into the package (owned by the caller)
    std::string sourceId;
    std::string clipId;
};

// Imports media (copy into the package's media/ folder, or reference in
// place) and inserts it as a new Media clip. Probes the media via Media
// Foundation; fails with an actionable error for missing/invalid media.
// A copy made by this call is removed again when the import fails; a media
// file that already lived inside the package is referenced as-is and is
// never deleted on any failure path.
Result<ImportMediaOutcome> ImportMedia(
    const EditTimeline& timeline,
    const ImportMediaRequest& request,
    const std::atomic<bool>* cancelFlag = nullptr);

// Points `sourceId` at a new media file (re-probes metadata). Paths inside
// the package become package-relative; others are stored as absolute references.
// The source's kind (primary screen vs. imported) is an identity and never
// changes, so overlays, camera PiP and package audio of a relinked screen
// source stay intact and relinking it back into the package restores the
// original in-package state.
// Media clips reaching past the new media end are clamped to it; a Freeze
// clip whose frozen frame time lies past the new media end is moved to it.
Result<EditTimeline> RelinkSource(
    const EditTimeline& timeline,
    const std::string& sourceId,
    const std::string& newMediaPathUtf8,
    const std::string& packageDirUtf8,
    const std::atomic<bool>* cancelFlag = nullptr);

// Refreshes a single source's probed metadata in place (no-op for unknown ids).
Result<EditTimeline> ProbeEditSource(
    const EditTimeline& timeline,
    const std::string& sourceId,
    const std::string& packageDirUtf8,
    const std::atomic<bool>* cancelFlag = nullptr);

// Copies an external media file into <package>/media/ with a collision-free
// name; returns the package-relative path. Existing package files are never
// overwritten. A file already inside the package is returned as-is without
// copying; `outCreatedNew` (optional) then reports false and is true only
// when this call wrote a new file, so callers know which copies they own.
// With `dryRun` nothing is written: the destination a copy would use is
// reported and `outCreatedNew` stays false.
Result<std::string> CopyMediaIntoPackage(
    const std::string& packageDirUtf8,
    const std::string& mediaPathUtf8,
    const std::atomic<bool>* cancelFlag = nullptr,
    bool* outCreatedNew = nullptr,
    bool dryRun = false);

// ---------------------------------------------------------------------------
// Persistence (edit_timeline.json)
// ---------------------------------------------------------------------------

// Strict schema guard (mirrors ParseProjectManifestJson):
// - missing/unknown schemaVersion -> InvalidArgument
// - schemaVersion > kCurrentEditTimelineSchemaVersion -> SchemaUnsupported
// - schemaVersion < 1 -> InvalidArgument
// The result is normalized; inconsistent/invalid fields are rejected. The
// optional `motion`, `scene`, `audio`, `visual`, `subtitles` and `htmlMotion`
// objects are parsed strictly (present keys must have the expected type;
// absent keys keep their defaults) and validated. Schema 1..6 files are
// normalized to the current version.
Result<EditTimeline> ParseEditTimelineJson(const std::string& jsonText);

// Deterministic serialization (stable key order, stable number formatting).
// `motion`, `scene`, `audio`, `visual` and `htmlMotion` are omitted while
// they carry no data, so older projects stay byte-identical apart from the
// version number.
std::string SerializeEditTimelineJson(const EditTimeline& timeline, int indent = 2);

std::string EditTimelinePathUtf8(const std::string& packageDirUtf8);
bool HasEditTimelineFile(const std::string& packageDirUtf8);

// Loads edit_timeline.json; when absent, returns the legacy single-clip
// timeline derived from project.json (derivedFromLegacyProject = true).
Result<EditTimeline> LoadEditTimeline(const std::string& packageDirUtf8);

// Atomically writes edit_timeline.json (temp file + replace). Mirrors
// SaveProjectManifest: an existing file with a newer schemaVersion is never
// overwritten (SchemaUnsupported), and allowOverwrite == false refuses any
// existing file. An existing file that cannot be read back (sharing
// violation, I/O error) or does not parse is never overwritten either
// (IoError / InvalidArgument): the previous edit history is preserved.
ErrorInfo SaveEditTimeline(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    bool allowOverwrite = true);

// Builds the "one whole clip" timeline for a v0.6/v0.7 package from its
// manifest (primary screen track + recorded markers). When the manifest has
// no duration, the screen track inside packageDirUtf8 (when given) is probed.
EditTimeline BuildLegacyTimelineFromManifest(
    const ProjectManifest& manifest,
    const std::string& packageDirUtf8 = {});

// Human-readable one-line summary helpers (CLI / UI).
std::string FormatEditTimelineSummary(const EditTimeline& timeline);
std::string FormatEditClipLine(const EditTimeline& timeline, const EditClip& clip, int index);

} // namespace mortalsc
