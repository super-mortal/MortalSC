#pragma once

#include "mortalsc/project.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace mortalsc {

enum class RecoveryJournalState {
    Recording,
    Finalized,
    Recovering,
    Recovered,
    Failed
};

const char* ToString(RecoveryJournalState state) noexcept;
bool ParseRecoveryJournalState(const std::string& text, RecoveryJournalState& out) noexcept;

struct FrameIntervalSummary {
    uint64_t sampleCount = 0;
    double p50Ms = 0.0;
    double p90Ms = 0.0;
    double p95Ms = 0.0;
    double p99Ms = 0.0;
    double maxMs = 0.0;
    double avgMs = 0.0;
};

// Bounded-memory reservoir (16k samples) for frame interval P50/P90/P95/P99 diagnostics.
class FrameIntervalHistogram {
public:
    static constexpr size_t kMaxSamples = 16384;

    void Reset();
    void AddIntervalMs(double intervalMs);
    uint64_t TotalSamples() const noexcept { return totalSamples_; }
    FrameIntervalSummary Summarize() const;

private:
    std::vector<double> samples_;
    uint64_t totalSamples_ = 0;
};

// Computes nearest-rank style percentiles over a finite sample list.
FrameIntervalSummary SummarizeFrameIntervalsMs(std::vector<double> samplesMs);

struct RecoveryJournal {
    int schemaVersion = 1;
    std::string sessionId;
    RecoveryJournalState state = RecoveryJournalState::Recording;
    bool projectMode = false;
    bool minimalMode = false;
    std::string outputPath;  // Final .mp4 or .mortalsc directory
    std::string stagingPath; // .mp4.partial file or .mortalsc.partial directory
    int64_t startedUnixSec = 0;
    int64_t updatedUnixSec = 0;
    int64_t heartbeatUnixSec = 0;
    int64_t activeDuration100ns = 0;
    uint64_t framesArrived = 0;
    uint64_t framesEncoded = 0;
    uint64_t framesDropped = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    std::string codec;
    FrameIntervalSummary frameIntervals{};
};

std::string MakeRecoveryJournalPath(const std::string& recoveryDirUtf8, const std::string& sessionId);
bool IsUnfinishedRecoveryJournal(const RecoveryJournal& journal) noexcept;
std::string SerializeRecoveryJournalJson(const RecoveryJournal& journal);
Result<RecoveryJournal> ParseRecoveryJournalJson(const std::string& jsonText);
ErrorInfo WriteRecoveryJournal(const std::string& recoveryDirUtf8, const RecoveryJournal& journal);
Result<RecoveryJournal> ReadRecoveryJournal(const std::string& pathUtf8);

// Scans <profile>\.mortalsc\recovery for journals in Recording/Recovering state.
Result<std::vector<RecoveryJournal>> ScanUnfinishedSessions(const std::string& recoveryDirUtf8);

// Removes a journal after a clean stop (or explicit dismissal).
ErrorInfo RemoveRecoveryJournal(const std::string& recoveryDirUtf8, const std::string& sessionId);

struct Fmp4ScanResult {
    uint64_t fileSizeBytes = 0;
    uint64_t validEndBytes = 0;
    uint32_t completeFragments = 0;
    uint32_t moofCount = 0;
    bool needsTruncation = false;
    bool parseError = false;
};

// Pure ISO BMFF top-level box scan: finds the end of the last complete
// moof+mdat fragment pair. Incomplete trailing moof/mdat data is discarded.
Fmp4ScanResult ScanFmp4CompleteFragmentsBuffer(const uint8_t* data, size_t size);
Result<Fmp4ScanResult> ScanFmp4CompleteFragments(const std::string& filePathUtf8);

// Truncates a fragmented MP4 staging file to its last complete fragment boundary.
Result<Fmp4ScanResult> TruncateFmp4ToLastCompleteFragment(const std::string& filePathUtf8);

struct RecoverSessionResult {
    bool success = false;
    bool alreadyFinalized = false;
    ErrorInfo error{};
    RecoveryJournal journal{};
    std::string finalPath;
    uint64_t truncatedBytes = 0;
    uint64_t keptBytes = 0;
    uint32_t completeFragments = 0;
};

// Recovers an unfinished recording into a playable/editable final output.
// Project mode: truncates the fragmented screen track, marks project.json
// recovered=true, and moves the staging package to its final .mortalsc path.
// Minimal/legacy MP4: truncates the fMP4 staging file and moves it to .mp4.
RecoverSessionResult RecoverUnfinishedSession(
    const std::string& recoveryDirUtf8,
    const RecoveryJournal& journal);

} // namespace mortalsc
