#pragma once

#include "mortalsc/cursor_motion.h"
#include "mortalsc/types.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace mortalsc {

constexpr int kCurrentProjectSchemaVersion = 1;
constexpr const char* kProjectManifestFileName = "project.json";

enum class ProjectTrackType {
    Screen,
    Camera,
    SystemAudio,
    Microphone,
    MouseEvents,
    KeyEvents,
    Markers
};

const char* ToString(ProjectTrackType type) noexcept;
bool ParseProjectTrackType(const std::string& text, ProjectTrackType& out) noexcept;

struct ProjectTrack {
    std::string id;
    ProjectTrackType type = ProjectTrackType::Screen;
    // Relative path inside the .mortalsc package (e.g. "tracks/screen.mp4").
    std::string path;
    std::string codec;
    uint32_t width = 0;
    uint32_t height = 0;
    double fps = 0.0;
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    // Per-device clock alignment relative to the project reference clock.
    double sourceTimeScale = 1.0;
    int64_t offset100ns = 0;
    // Screen track cursor policy: "none" (pure screen, WGC cursor disabled)
    // or "baked" (legacy single MP4 with captured cursor).
    std::string cursorMode;
    // Optional capture coordinate origin & source dimensions (virtual desktop
    // physical pixels) for accurate v0.7 cursor-to-canvas coordinate mapping.
    int32_t captureOriginX = 0;
    int32_t captureOriginY = 0;
    uint32_t captureWidth = 0;
    uint32_t captureHeight = 0;
    bool hasCaptureMetadata = false;
    // Camera track PiP layout hints consumed by one-click MP4 export:
    // pipPosition: "bottom_right" | "bottom_left" | "top_right" | "top_left";
    // pipSize: "small" | "medium" | "large"; pipMirror mirrors horizontally.
    std::string pipPosition;
    std::string pipSize;
    bool pipMirror = false;
    bool enabled = true;
};

struct ProjectMarker {
    int64_t timeMs = 0;
    std::string label;
};

struct ProjectManifest {
    int schemaVersion = kCurrentProjectSchemaVersion;
    std::string projectId;
    std::string name;
    std::string createdAtUtc;
    int64_t createdAtUnixSec = 0;
    double durationSec = 0.0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    std::string videoCodec;
    bool recovered = false;
    bool minimalMode = false;
    bool keyHintsEnabled = false;
    bool recordKeysAndHints = false;
    bool mouseTrackEnabled = true;
    std::string sourceClientVersion = "0.7.0";
    // v0.7 post-production compositor settings (optional in v1 schema; defaults
    // applied automatically when reading older v0.6 project manifests).
    // hasCompositorSettings is true only when the manifest contained a compositor
    // block (or a client explicitly saved one); SerializeProjectManifestJson omits
    // the block while it is false so legacy projects never get the enabled
    // defaults written back by rename/recovery/derived-project saves.
    CompositorSettings compositor{};
    bool hasCompositorSettings = false;
    std::vector<ProjectTrack> tracks;
    std::vector<ProjectMarker> markers;
};

// Strict schema guard:
// - missing/unknown schemaVersion -> invalid argument
// - schemaVersion > kCurrentProjectSchemaVersion -> ErrorCode::SchemaUnsupported
// - schemaVersion < 1 -> invalid argument
// - schemaVersion == 1: optional fields are filled with defaults for backwards compatibility.
Result<ProjectManifest> ParseProjectManifestJson(const std::string& jsonText);

std::string SerializeProjectManifestJson(const ProjectManifest& manifest);

// Reads project.json from either a .mortalsc package directory or a direct
// project.json path.
Result<ProjectManifest> ReadProjectManifest(const std::string& projectDirOrManifestPathUtf8);

// Rejects overwriting a project.json whose schema is newer than this client.
ErrorInfo SaveProjectManifest(
    const std::string& projectDirUtf8,
    const ProjectManifest& manifest,
    bool allowOverwrite = true);

// Creates tracks/ and events/ inside a new project staging directory.
ErrorInfo CreateProjectLayout(const std::string& projectDirUtf8);

// Validates that a finalized .mortalsc package has a readable project.json and
// that every enabled track path exists inside the package.
Result<ProjectManifest> OpenProjectPackage(const std::string& projectDirUtf8);

// Renames a staging package directory to its final .mortalsc path.
ErrorInfo PackProjectPackage(const std::string& stagingDirUtf8, const std::string& finalDirUtf8);

// Renames a project package and updates project.json "name" when possible.
ErrorInfo RenameProjectPackage(const std::string& projectDirUtf8, const std::string& newNameUtf8);

// Adds a track if no track with the same id exists.
void UpsertProjectTrack(ProjectManifest& manifest, const ProjectTrack& track);

// Returns a track matching the given type, or nullptr.
const ProjectTrack* FindProjectTrack(const ProjectManifest& manifest, ProjectTrackType type);

// Returns true when the project's screen track carries explicit v0.7 capture
// origin/dimensions metadata so mouse coordinates can be mapped reliably.
bool ScreenTrackHasCaptureMetadata(const ProjectManifest& manifest) noexcept;

struct ResolvedProjectCompositor {
    CompositorSettings settings{};
    bool legacyCaptureMetadataMissing = false;
    std::string notice;
};

// Single source of truth for resolving effective compositor settings across
// preview, export, CLI, and UI. For legacy v0.6 projects missing capture
// metadata (and without explicit saved compositor settings or user override),
// cursor and click overlays default OFF with an explanatory notice to prevent
// offset/out-of-bounds rendering on region/window/multi-monitor/scaled clips.
ResolvedProjectCompositor ResolveEffectiveProjectCompositor(
    const ProjectManifest& manifest,
    const CompositorSettings* explicitOverride = nullptr,
    const CompositorSettings* appDefaults = nullptr);

// Builds a .mortalsc path from a requested path (accepts .mortalsc, directories,
// and .mp4 paths which have their extension replaced).
std::string ResolveProjectOutputDirectory(
    const std::string& requestedPathUtf8,
    const std::string& defaultDirUtf8);

// One-click direct export of a .mortalsc package to a standard MP4.
struct ProjectExportOptions {
    // Optional cooperative cancellation flag checked between frames / audio
    // chunks / copy blocks. When observed set, export stops, removes its own
    // temp file and returns cancelled=true with ErrorCode::Cancelled.
    const std::atomic<bool>* cancelFlag = nullptr;
    // Optional progress callback (monotonic 0.0 .. 1.0) invoked from the
    // exporting thread. May be called from any thread.
    std::function<void(double)> progressCallback;
    // Optional job identifier embedded into the staging temp filename
    // (`<output>.<tempFileTag>.partial.mp4` when non-empty; `<output>.partial.mp4`
    // otherwise) so a previously detached worker cannot collide with a new job.
    std::string tempFileTag;
    // Optional v0.7 compositor override (when useCompositorOverride is true,
    // replaces the manifest's saved compositor settings for this export).
    bool useCompositorOverride = false;
    CompositorSettings compositorOverride{};
};

struct ProjectExportResult {
    bool success = false;
    bool cancelled = false;
    ErrorInfo error{};
    std::string outputPath;
    uint64_t fileSizeBytes = 0;
    bool videoCopiedOnly = false;
    bool compositorApplied = false;
    std::vector<std::string> warnings;
};

ProjectExportResult ExportProjectToMp4(
    const std::string& projectDirUtf8,
    const std::string& outputPathUtf8,
    const ProjectExportOptions* options = nullptr);

} // namespace mortalsc
