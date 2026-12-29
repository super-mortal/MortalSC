#pragma once

// v0.11 shared audio file readers. The package WAV track reader and the
// Media Foundation PCM reader used to live inside timeline_export.cpp; they
// are shared by the export, the editor preview and the audio mix engine so
// every path decodes the exact same 48 kHz stereo s16 frames.

#include "mortalsc/clip_exporter.h"
#include "mortalsc/timeline.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

constexpr uint32_t kPcmSourceSampleRate = 48000;
constexpr uint32_t kPcmSourceChannels = 2;

// Random-access 48 kHz stereo s16 PCM source. Positions are fractional
// 48 kHz frame indexes; Sample() interpolates linearly between frames.
class IPcmSource {
public:
    virtual ~IPcmSource() = default;
    virtual bool Valid() const noexcept = 0;
    // Total 48 kHz frames when known (0 = unknown).
    virtual int64_t FrameCount() const noexcept { return 0; }
    // Linear-interpolated stereo sample at a fractional 48 kHz frame
    // position. Returns false outside the source.
    virtual bool Sample(double pos, int16_t& outL, int16_t& outR) = 0;
    // Whole frames [startFrame, startFrame + count) without interpolation
    // (integer positions); returns the number of frames actually read.
    virtual uint32_t ReadFrames(int64_t startFrame, uint32_t count, int16_t* outStereo);
};

// Opens any Media Foundation audio source (WAV / MP3 / M4A / MP4 ...) as a
// 48 kHz stereo s16 random-access source; `totalFrames100ns` (optional)
// only feeds FrameCount(). Returns nullptr when the file has no decodable
// audio stream (`error` receives the reason).
std::unique_ptr<IPcmSource> OpenMediaPcmSourceUtf8(
    const std::string& pathUtf8,
    int64_t duration100ns = 0,
    std::string* error = nullptr);

// ---------------------------------------------------------------------------
// Package WAV track reader (random access, native sample rate stereo s16
// with linear interpolation at fractional source positions). The caller
// maps project time -> track time (TrackClockModel) -> source frame.
// ---------------------------------------------------------------------------

struct WavTrackReader {
    std::ifstream ifs;
    uint16_t formatTag = 0;
    uint16_t channels = 0;
    uint16_t bitsPerSample = 0;
    uint16_t blockAlign = 0;
    uint32_t sampleRate = 0;
    uint64_t dataOffset = 0;
    uint64_t srcFrames = 0;
    TrackClockModel clock{};
    std::string relPath;
    std::vector<int16_t> cache; // interleaved stereo frames starting at cacheBaseFrame
    uint64_t cacheBaseFrame = 0;

    bool Open(const std::filesystem::path& p, double scale, int64_t offset, std::string& error);
    void ConvertFrame(const uint8_t* p, int16_t* outL, int16_t* outR) const;
    bool EnsureRange(uint64_t first, uint64_t needFrames);
    // Linear-interpolated stereo sample at fractional source frame `pos`
    // (source frames). Returns false when pos lies outside the track.
    bool Sample(double pos, int16_t& outL, int16_t& outR);
};

// ---------------------------------------------------------------------------
// Media Foundation audio reader: decodes the first audio stream to 48 kHz
// stereo s16 either through Media Foundation's own converter chain
// (preferred) or via the software PcmStereoResampler fallback, exposed as a
// seekable 48 kHz frame buffer with linear interpolation at fractional
// positions.
// ---------------------------------------------------------------------------

struct Mp4PcmReader : IPcmSource {
    bool valid = false;
    bool eos = false;
    bool needsSeek = true;
    bool mfConverted = false;      // MF delivers 48k stereo s16 directly
    uint32_t inRate = 0;
    uint32_t inChannels = 0;
    uint32_t inBits = 0;
    bool inFloat = false;
    PcmStereoResampler resampler;
    std::vector<int16_t> buf;      // interleaved stereo frames
    int64_t bufStartFrame = 0;     // 48k frame index of buf[0]
    bool anchored = false;
    int64_t requestedFrame = 0;
    int64_t totalFrames = 0;       // 0 = unknown (only used by FrameCount())
    std::string error;

    Mp4PcmReader();
    ~Mp4PcmReader() override;
    Mp4PcmReader(Mp4PcmReader&&) noexcept;
    Mp4PcmReader& operator=(Mp4PcmReader&&) noexcept;

    int64_t BufferedFrames() const { return static_cast<int64_t>(buf.size() / kPcmSourceChannels); }

    bool Open(const std::filesystem::path& p);
    void Seek(int64_t frame);
    bool PullOneSample();
    // Makes [startFrame, startFrame + count) available (or everything up to EOS).
    bool EnsureRange(int64_t startFrame, int64_t count);
    void Close();

    bool Valid() const noexcept override { return valid; }
    int64_t FrameCount() const noexcept override;
    // Linear-interpolated stereo sample at fractional 48 kHz frame position.
    bool Sample(double pos, int16_t& outL, int16_t& outR) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mortalsc
