#pragma once

#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace mortalsc {

struct RecordingLibraryEntry {
    std::string filePath;
    std::string fileName;
    std::string markersPath;
    uint64_t fileSizeBytes = 0;
    int64_t modifiedTimeUnixSec = 0;

    bool mediaInfoValid = false;
    double durationSeconds = 0.0;
    uint32_t videoWidth = 0;
    uint32_t videoHeight = 0;
    double fps = 0.0;
    std::string videoCodec;

    bool hasAudio = false;
    std::string audioCodec;
    uint32_t audioSampleRate = 0;
    uint32_t audioChannels = 0;
    uint32_t rotationDegrees = 0;

    size_t markerCount = 0;
    std::string probeError;

    // v0.6 .mortalsc project package cards
    bool isProject = false;
    std::string projectPath;
    uint32_t trackCount = 0;
    bool newerSchema = false;
    bool recovered = false;
    bool keyHintsEnabled = false;
};

struct RecordingLibraryScanOptions {
    // Optional UTF-8 file path to exclude (e.g. currently recording MP4 output).
    std::string excludePathUtf8;

    // When true (default), probes each MP4 for duration, resolution, FPS, and codec.
    bool probeMedia = true;

    // Optional cancellation flag checked between entries.
    const std::atomic<bool>* cancelFlag = nullptr;
};

struct RecordingLibraryScanResult {
    bool cancelled = false;
    // True when the target directory does not exist (distinct from an existing empty directory).
    bool directoryMissing = false;
    // Number of stale ".mortalsc_undo_*" staging entries from earlier runs that
    // were cleaned up during this scan.
    size_t cleanedStaleStagingCount = 0;
    std::vector<RecordingLibraryEntry> entries;
    uint64_t totalSizeBytes = 0;
    double totalDurationSeconds = 0.0;
};

// Returns true when pathUtf8 ends with a case-insensitive ".mp4" extension.
bool IsMp4FilePath(const std::string& pathUtf8) noexcept;

// Scans top-level .mp4 files inside directoryUtf8 (non-recursive).
// Missing directories return Success with directoryMissing = true and an empty list without creating directories.
// Subdirectories, non-MP4 files, and excludePathUtf8 are skipped.
// Unreadable or corrupted MP4 files are retained with mediaInfoValid = false.
// Entries are deterministically sorted by modifiedTimeUnixSec descending, then filePath ascending.
Result<RecordingLibraryScanResult> ScanRecordingLibrary(
    const std::string& directoryUtf8,
    const RecordingLibraryScanOptions& options = {});

// Collects the MP4 path and its existing sidecar .markers.json path (if present) for deletion.
// The MP4 path is always first; the sidecar path (when present) is second.
std::vector<std::string> CollectRecordingDeleteTargets(const std::string& mp4PathUtf8);

// Per-target outcomes aligned with CollectRecordingDeleteTargets ordering.
struct RecordingDeleteOutcome {
    bool mp4Moved = false;
    bool sidecarPresent = false;
    bool sidecarMoved = false;
    std::string sidecarPath;

    bool Complete() const noexcept { return mp4Moved && (!sidecarPresent || sidecarMoved); }
    bool PartialFailure() const noexcept { return mp4Moved && sidecarPresent && !sidecarMoved; }
};

// Summarizes recycle-bin deletion outcomes for the MP4 and optional sidecar targets.
RecordingDeleteOutcome EvaluateRecordingDeleteOutcome(
    const std::vector<std::string>& targets,
    const std::vector<bool>& targetResults) noexcept;

// Formats a Unix timestamp (seconds) as local "YYYY-MM-DD HH:MM" (or "--" if <= 0).
std::string FormatLibraryTimestamp(int64_t unixTimeSeconds);

// Formats a byte count into a human-readable string ("0 B", "1.5 KB", "12.4 MB", "1.25 GB").
std::string FormatFileSizeHuman(uint64_t bytes);

// Formats a duration in seconds as "MM:SS" / "H:MM:SS" (or "--:--" when invalid).
std::string FormatLibraryDuration(double seconds, bool valid = true);

// Shortens verbose codec descriptions for compact display ("H.264 (AVC)" -> "H.264").
std::string CompactVideoCodecLabel(const std::string& rawCodec);

// Formats resolution / FPS / codec summary, or "媒体信息不可用" when mediaInfoValid is false.
std::string FormatLibraryVideoSpec(const RecordingLibraryEntry& entry);

// Renames a library entry (.mp4 + sidecar markers, or a .mortalsc project package).
// newNameUtf8 is a plain file/project name; extensions are normalized. Returns
// the new UTF-8 path. Refuses overwriting existing files/packages.
Result<std::string> RenameRecordingLibraryEntry(
    const std::string& entryPathUtf8,
    const std::string& newNameUtf8);

// 5-second undo-delete staging. Moving to the staging name happens immediately;
// the UI presenters a 5s undo toast. After 5s ExpireStagedDelete removes the
// staging data (the UI may first send stagedPath to the Recycle Bin).
constexpr int64_t kLibraryUndoDeleteWindowMs = 5000;

struct StagedLibraryDelete {
    std::string originalPath;
    std::string stagedPath;
    std::string displayName;
    int64_t deletedAtUnixMs = 0;
    bool isProject = false;
    bool active = false;
    std::vector<std::pair<std::string, std::string>> movedPairs;
};

int64_t NowUnixMillis();

ErrorInfo StageLibraryDeleteForUndo(
    const std::string& entryPathUtf8,
    int64_t nowUnixMs,
    StagedLibraryDelete& out);

bool CanUndoStagedDelete(const StagedLibraryDelete& staged, int64_t nowUnixMs) noexcept;

ErrorInfo UndoStagedDelete(StagedLibraryDelete& staged);

// Removes staged temporary data without restoring it (call after the undo
// window expired; the UI may move staged paths to the Recycle Bin first).
ErrorInfo ExpireStagedDelete(StagedLibraryDelete& staged);

} // namespace mortalsc
