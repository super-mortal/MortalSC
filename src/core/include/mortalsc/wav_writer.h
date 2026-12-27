#pragma once

#include "mortalsc/types.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

namespace mortalsc {

// Streaming RIFF/WAVE PCM sidecar writer (48 kHz, stereo, 16-bit) used for
// independent system-audio and microphone tracks in .mortalsc projects.
class WavWriter {
public:
    WavWriter() = default;
    ~WavWriter();

    WavWriter(const WavWriter&) = delete;
    WavWriter& operator=(const WavWriter&) = delete;

    ErrorInfo Open(
        const std::string& pathUtf8,
        uint32_t sampleRate = 48000,
        uint16_t channels = 2,
        uint16_t bitsPerSample = 16);

    ErrorInfo WritePcm16(const int16_t* interleavedPcm, uint32_t frameCount);
    ErrorInfo Finalize();

    bool IsOpen() const noexcept;
    uint64_t FramesWritten() const noexcept;
    uint64_t FileSizeBytes() const noexcept;

private:
    mutable std::mutex mutex_;
    std::ofstream ofs_;
    std::filesystem::path path_;
    uint32_t sampleRate_ = 48000;
    uint16_t channels_ = 2;
    uint16_t bitsPerSample_ = 16;
    uint64_t framesWritten_ = 0;
    bool open_ = false;
    bool finalized_ = false;
};

} // namespace mortalsc
