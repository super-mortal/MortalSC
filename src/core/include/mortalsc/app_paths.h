#pragma once

#include "mortalsc/types.h"

#include <ctime>
#include <string>

namespace mortalsc {

// Returns the current user's profile directory (%USERPROFILE%) in UTF-8.
// Uses Windows Known Folder API (FOLDERID_Profile) so Unicode/Chinese usernames work reliably.
// If MORTALSC_PROFILE_ROOT is set, that directory is used as the profile root for test isolation.
std::string GetUserProfileDirUtf8();

// Returns the MortalSC configuration directory: <UserProfile>\.mortalsc
std::string GetConfigDirUtf8();

// Returns the MortalSC configuration file path: <UserProfile>\.mortalsc\config.json
std::string GetConfigFilePathUtf8();

// Returns the MortalSC logs directory: <UserProfile>\.mortalsc\logs
std::string GetLogsDirUtf8();

// Returns the root of the v0.8 media analysis disk cache:
// <UserProfile>\.mortalsc\cache (subfolders waveform/ and thumbs/). Honors
// MORTALSC_PROFILE_ROOT like every other profile path.
std::string GetMediaCacheDirUtf8();

// Local-only note/prompt document paths inside <UserProfile>\.mortalsc (never uploaded/logged).
std::string GetMemoFilePathUtf8();      // <UserProfile>\.mortalsc\memo.txt
std::string GetPrompterFilePathUtf8();  // <UserProfile>\.mortalsc\prompter.txt

// Crash-recovery journal directory: <UserProfile>\.mortalscecovery
std::string GetRecoveryDirUtf8();

// Crash-recovery marker used by the desktop icon guard.
std::string GetDesktopGuardMarkerPathUtf8(); // <UserProfile>\.mortalsc\desktop_guard.json

// Reads a local UTF-8 text file. Returns empty string when missing/unreadable.
Result<std::string> ReadLocalTextFileUtf8(const std::string& pathUtf8);

// Atomically writes UTF-8 text to a local file, creating parent directories.
ErrorInfo WriteLocalTextFileUtf8(const std::string& pathUtf8, const std::string& contentUtf8);

// Returns the default recording/export directory: <KnownFolder Videos>\MortalSC
// Supports redirected Videos libraries and localized/Unicode display names; when
// MORTALSC_PROFILE_ROOT is set, uses <profile root>\Videos\MortalSC for isolation.
std::string GetDefaultVideosDirUtf8();

// Creates the directory (including parent directories) if it does not already exist.
ErrorInfo EnsureDirectoryExists(const std::string& dirUtf8);

// Ensures the directory exists and verifies write permission via a transient probe file.
ErrorInfo CheckDirectoryWritable(const std::string& dirUtf8);

// Builds a timestamped recording filename: MortalSC_YYYY-MM-DD_HH-mm-ss.mp4
std::string BuildTimestampedRecordingFilename(const std::tm& localTime);

// Resolves a unique MP4 file path inside dirUtf8 using MortalSC_YYYY-MM-DD_HH-mm-ss.mp4.
// If the target file already exists, appends _2, _3, ... to avoid overwriting.
std::string BuildUniqueRecordingFilePath(
    const std::string& dirUtf8,
    const std::tm* timeOverride = nullptr);

// Atomically replaces destPathUtf8 with tempPathUtf8 on the same volume.
// On failure the existing destination is preserved untouched.
ErrorInfo ReplaceFileAtomically(const std::string& tempPathUtf8, const std::string& destPathUtf8);

// Compares two directory paths on Windows (normalizes separators and ASCII case).
bool AreSameDirectory(const std::string& dirAUtf8, const std::string& dirBUtf8);

// Compares two file paths on Windows (checks filesystem equivalence when both exist,
// and falls back to separator- and case-normalized path comparison).
bool AreSameFilePath(const std::string& pathAUtf8, const std::string& pathBUtf8);

// Resolves a unique destination path inside exportDirUtf8 keeping the source filename
// and appending _2, _3, ... before the extension if a collision exists.
std::string BuildUniqueExportFilePath(
    const std::string& sourceFilePathUtf8,
    const std::string& exportDirUtf8);

struct ExportRecordingResult {
    std::string exportedPath;
    std::string exportedMarkersPath;
    bool alreadyInExportDir = false;
};

// Copies a completed recording MP4 (and optional sidecar .markers.json) into exportDirUtf8.
// Creates exportDirUtf8 if missing, resolves filename collisions with _2/_3 suffixes,
// and detects when the file already resides inside exportDirUtf8.
Result<ExportRecordingResult> ExportRecordingToDirectory(
    const std::string& sourceMp4Utf8,
    const std::string& exportDirUtf8,
    const std::string& sourceMarkersUtf8 = {});

} // namespace mortalsc
