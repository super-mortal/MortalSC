#pragma once

#include "mortalsc/types.h"

#include <string>

namespace mortalsc {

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
