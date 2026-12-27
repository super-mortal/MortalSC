#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mortalsc {

struct Mp4TrackDurationInfo {
    bool hasTkhd = false;
    uint64_t tkhdDurationTicks = 0;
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

struct Mp4DurationFinalizeResult {
    bool success = false;
    bool patched = false;
    Mp4DurationInfo info{};
    std::string error;
};

// Reads mvhd/tkhd/mdhd/mehd durations from the moov box without modifying the file.
Mp4DurationInfo InspectMp4Durations(const std::string& mp4PathUtf8);

// Unified ISO BMFF duration finalizer. Patches mvhd (v0/v1), every trak's
// tkhd/mdhd and optional mvex/mehd in place.
// - durationSec > 0: write a coherent duration (movie ticks from mvhd timescale,
//   media ticks per track from mdhd timescale).
// - durationSec <= 0: derive missing mvhd duration from an existing tkhd value.
// - onlyIfZero == true: only fill fields that are currently zero (used by
//   crash recovery); false: overwrite with the known duration (used by Recorder
//   Stop and export).
Mp4DurationFinalizeResult FinalizeMp4ContainerDurations(
    const std::string& mp4PathUtf8,
    double durationSec,
    bool onlyIfZero);

} // namespace mortalsc
