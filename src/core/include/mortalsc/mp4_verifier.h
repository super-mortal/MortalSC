#pragma once

#include "mortalsc/types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace mortalsc {

struct AudioWaveformDiagnostics {
    uint64_t decodedFrames = 0;
    double durationSec = 0.0;
    double peakAmplitude = 0.0;
    double rmsAmplitude = 0.0;
    double blockStdRatio = 0.0;
    double blockDcRatio = 0.0;
    uint64_t zeroCrossings = 0;
    double estimatedFrequencyHz = 0.0;
};

// Streaming PCM16 waveform and fundamental-frequency analyzer used by
// VerifyMp4File. Excludes leading/trailing silence and low-level AAC
// priming/padding noise via per-window RMS gating, applies Schmitt-trigger
// hysteresis around each window's mean to suppress 8-bit/MDCT zero-crossing
// ripple, and takes the median interpolated zero-crossing frequency across
// active windows while keeping staircase/DC-corruption sensitivity.
class AudioWaveformAnalyzer {
public:
    AudioWaveformAnalyzer(uint32_t sampleRate, uint32_t channels);

    void FeedPcm16(const int16_t* interleavedPcm, uint32_t frameCount);
    AudioWaveformDiagnostics Finish();

private:
    struct WindowSummary {
        double rms = 0.0;
        double freqHz = 0.0;
        uint64_t crossings = 0;
        uint32_t frameCount = 0;
        int firstArmedSign = 0;
        int lastArmedSign = 0;
    };

    void FinalizeStatsBlock();
    void FinalizeFreqWindow();

    uint32_t sampleRate_ = 0;
    uint32_t channels_ = 0;
    uint32_t freqWindowFrames_ = 2048;
    uint32_t minFreqWindowFrames_ = 1024;

    uint64_t decodedFrames_ = 0;
    double peakAmplitude_ = 0.0;
    double globalSumSq_ = 0.0;

    uint64_t blockCount_ = 0;
    double blockSum_ = 0.0;
    double blockSumSq_ = 0.0;
    uint64_t numBlocks_ = 0;
    double sumBlockStd_ = 0.0;
    double sumAbsBlockMean_ = 0.0;

    std::vector<double> freqWinBuf_;
    std::vector<WindowSummary> freqWindows_;
};

AudioWaveformDiagnostics AnalyzePcm16AudioWaveform(
    const int16_t* interleavedPcm,
    uint64_t frameCount,
    uint32_t sampleRate,
    uint32_t channels);

// Validates container and per-track duration metadata against decoded media
// timelines (video span ignoring isolated timestamp spikes, decoded audio
// duration). Sets res.audioDurationDeviationSec and returns a readable error on
// mismatch. Exposed separately so the consistency rules can be unit tested
// without a Media Foundation decode.
ErrorInfo ValidateMp4DurationConsistency(MediaVerificationResult& res, double robustVideoSpanSec);

// Verifies an MP4 file using native Windows Media Foundation IMFSourceReader.
// Checks container duration, video/audio stream metadata, decoded frame cadence, and audio peak.
MediaVerificationResult VerifyMp4File(const std::string& mp4PathUtf8);

// Decodes a single video frame at approximately timestampSec from an MP4 file and saves it as a PNG
// using native Media Foundation + Windows Imaging Component (WIC).
ErrorInfo ExtractMp4FrameToPng(
    const std::string& mp4PathUtf8,
    const std::string& outPngPathUtf8,
    double timestampSec = 1.0);

} // namespace mortalsc
