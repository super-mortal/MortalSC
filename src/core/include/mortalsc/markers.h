#pragma once

#include "mortalsc/types.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace mortalsc {

struct RecordingMarker {
    uint32_t index = 0;
    double timestampSec = 0.0;
    int64_t timestampMs = 0;
    std::string createdAtIso;
    std::string label;
};

// Returns the sidecar JSON path for a given MP4 recording path:
// e.g. "C:\Videos\MortalSC_2026-12-26_17-30-05.mp4" -> "C:\Videos\MortalSC_2026-12-26_17-30-05.markers.json"
std::string BuildMarkersSidecarPath(const std::string& mp4PathUtf8);

// Thread-safe session tracker for timeline markers during an active recording.
class MarkerSession {
public:
    MarkerSession() = default;

    void Reset(const std::string& recordingFileUtf8 = {});
    RecordingMarker AddMarker(double activeTimestampSec, const std::string& label = {});

    std::vector<RecordingMarker> GetMarkers() const;
    size_t Count() const;
    std::string RecordingFile() const;

    // Writes sidecar JSON to BuildMarkersSidecarPath(mp4PathUtf8).
    // If no markers were added and writeWhenEmpty is false, succeeds without creating a file.
    ErrorInfo SaveSidecar(const std::string& mp4PathUtf8, bool writeWhenEmpty = false) const;

    // Loads markers from a sidecar JSON file.
    static Result<std::vector<RecordingMarker>> LoadSidecar(const std::string& markersPathUtf8);

private:
    mutable std::mutex mutex_;
    std::string recordingFileUtf8_;
    std::string sessionCreatedIso_;
    std::vector<RecordingMarker> markers_;
};

} // namespace mortalsc
