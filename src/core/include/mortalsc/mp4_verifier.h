#pragma once

#include "mortalsc/types.h"

#include <string>

namespace mortalsc {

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
