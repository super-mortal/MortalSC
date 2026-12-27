#pragma once

#include "mortalsc/types.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

namespace mortalsc {

// Result of inspecting a RIFF/WAVE file's chunk structure. Supports arbitrary
// leading chunks (e.g. LIST/bext) before "fmt " and "data"; dataSize reflects
// the size declared in the data chunk header while effectiveDataSize is the
// aligned byte count actually present in the file (used to recover WAV tracks
// whose data size field was never finalized after a crash).
struct WavInfo {
    bool valid = false;
    uint16_t formatTag = 0;
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint32_t byteRate = 0;
    uint16_t blockAlign = 0;
    uint16_t bitsPerSample = 0;
    uint64_t fileSize = 0;
    uint64_t riffSizeField = 0;
    uint64_t dataOffset = 0;
    uint64_t dataSize = 0;
    uint64_t effectiveDataSize = 0;
    bool hasFmt = false;
    bool hasData = false;
    bool dataSizeWasZero = false;
    bool dataSizeInconsistent = false;
    bool riffSizeInconsistent = false;
    // True when the source fmt chunk used WAVE_FORMAT_EXTENSIBLE (0xFFFE);
    // formatTag is then normalized to the PCM/float subformat tag.
    bool formatExtensible = false;
    std::string error;
};

// Parses RIFF/WAVE chunk metadata without modifying the file.
WavInfo ParseWavFileInfo(const std::string& pathUtf8);

// Repairs an unfinalized/truncated PCM WAV: fills dataSize and RIFF size from
// the actual payload bytes. Returns success when the file is already coherent
// or was patched in place; failure for non-RIFF/unsupported files.
ErrorInfo RepairWavFile(const std::string& pathUtf8, WavInfo* outInfo = nullptr);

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
