#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mortalsc {

struct Mp4TrackDurationInfo {
    bool hasTkhd = false;
    uint64_t tkhdDurationTicks = 0;
    uint32_t trackId = 0;
    std::string handlerType;
    bool hasMdhd = false;
    uint32_t mdhdTimescale = 0;
    uint64_t mdhdDurationTicks = 0;
};

struct Mp4DurationInfo {
    bool foundMoov = false;
    bool hasMvhd = false;
    uint32_t movieTimescale = 0;
    uint64_t movieDurationTicks = 0;
    bool hasMehd = false;
    uint64_t mehdDurationTicks = 0;
    std::vector<Mp4TrackDurationInfo> tracks;
};

enum class Mp4MfraStatus {
    NotPresent,
    Valid,
    InvalidStructure,
    StaleIndex
};

struct Mp4MfraAnalysis {
    Mp4MfraStatus status = Mp4MfraStatus::NotPresent;
    bool present = false;
    uint64_t offset = 0;
    uint64_t size = 0;
    bool indexValid = false;
    bool durationConsistent = false;
    double lastIndexTimeSec = 0.0;
    std::string reason;
};

struct Mp4DurationFinalizeResult {
    bool success = false;
    bool patched = false;
    Mp4DurationInfo info{};
    std::string error;
    bool mfraPresent = false;
    bool mfraStripped = false;
    Mp4MfraAnalysis mfra{};
};

// Maximum allowed discrepancy (seconds) between a trailing `mfra` random-access
// index's final timestamp and the finalized container duration before the
// index is classified as stale and stripped (~3-4 video frames at 24-30 fps).
constexpr double kMfraDurationToleranceSec = 0.15;

// Reads mvhd/tkhd/mdhd/mehd durations from the moov box without modifying the file.
Mp4DurationInfo InspectMp4Durations(const std::string& mp4PathUtf8);

// Classifies a trailing top-level `mfra` index box. expectedDurationSec < 0
// skips the duration-consistency check (status can then only be Valid or
// InvalidStructure).
Mp4MfraAnalysis AnalyzeMp4TrailingMfra(
    const std::string& mp4PathUtf8,
    double expectedDurationSec = -1.0);

// Unified ISO BMFF duration finalizer (legacy single-duration API). Patches
// mvhd (v0/v1), every trak's tkhd/mdhd and optional mvex/mehd in place.
// - durationSec > 0: write a coherent duration (movie ticks from mvhd timescale,
//   media ticks per track from mdhd timescale).
// - durationSec <= 0: derive missing mvhd duration from existing tkhd values.
// - onlyIfZero == true: only fill fields that are currently zero (used by
//   crash recovery); false: overwrite with the known duration (used by Recorder
//   Stop).
// Audio tracks ("soun") with an existing nonzero durations are preserved and
// the movie duration is the maximum of the video duration and the preserved
// audio track duration.
Mp4DurationFinalizeResult FinalizeMp4ContainerDurations(
    const std::string& mp4PathUtf8,
    double durationSec,
    bool onlyIfZero);

// Per-track-aware duration finalizer used by project export. Non-audio tracks
// receive videoDurationSec; audio ("soun") tracks receive audioDurationSec (or
// keep their existing duration when audioDurationSec <= 0). Movie/mehd
// duration is max(videoDurationSec, audioDurationSec) (or includes preserved
// audio tracks when audioDurationSec <= 0).
Mp4DurationFinalizeResult FinalizeMp4TrackDurations(
    const std::string& mp4PathUtf8,
    double videoDurationSec,
    double audioDurationSec,
    bool onlyIfZero);

} // namespace mortalsc
