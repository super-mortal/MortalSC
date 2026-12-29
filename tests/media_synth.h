#pragma once

// Test-only synthetic media helpers for the v0.8 NLE core tests (not part of
// the mortalsc library). Provides luma-coded H.264 MP4 generation with an
// optional AAC tone track, full sequential decoders (video frame luma /
// chroma readout and audio PCM) and small audio analysis helpers so the
// timeline exporter can be verified frame-accurately and sample-accurately.

#include "mortalsc/types.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mortalsc_test {

// Frame code embedded in synthetic frames so the frame index can be read back
// from a decoded frame: Y = 16 + (f % 40) * 5, Cb = 64 + ((f / 40) % 4) * 16,
// Cr = 128 (flat limited-range NV12). Indices are unique for f < 160.
inline double LumaCodeY(int frameIndex) { return 16.0 + (frameIndex % 40) * 5.0; }
inline double LumaCodeCb(int frameIndex) { return 64.0 + ((frameIndex / 40) % 4) * 16.0; }
// Inverse of the code above for a decoded frame's mean luma / Cb (or -1 when
// the values do not sit on the code grid within `tolerance`).
int LumaDecodeFrameIndex(double meanY, double meanCb, double tolerance = 3.0);
// Neutral frame code (Cb = Cr = 128): Y = 24 + (f % 60) * 3, unique for f < 60.
// Unlike LumaCodeY it carries no chroma, so it survives the camera
// picture-in-picture blend (an RGB round trip that clips saturated dark
// colours) and the BGRA conversion unchanged; decoded from luma alone.
inline double GreyCodeY(int frameIndex) { return 24.0 + (frameIndex % 60) * 3.0; }
// Inverse of GreyCodeY for a decoded luma mean (or -1 off the code grid).
int GreyDecodeFrameIndex(double meanY, double tolerance = 1.2);

struct SynthToneWindow {
    double startSec = 0.0;
    double endSec = 0.0; // exclusive
    double hz = 0.0;     // 0 = silence
};

struct SynthMp4Spec {
    uint32_t width = 320;
    uint32_t height = 180;
    uint32_t fps = 30;
    uint32_t frameCount = 60;
    bool lumaCoded = true; // false: flat picture Y = flatLuma / Cb = Cr = 128
    // true: flat neutral picture Y = GreyCodeY(f + codeOffset), Cb = Cr = 128
    // (for pictures that only survive as luma, e.g. inside a camera PiP).
    bool greyCoded = false;
    // Frame f encodes code (f + codeOffset): lets tests tell apart frames of
    // different clips (codes are unique below 160).
    uint32_t codeOffset = 0;
    // Luma of non-coded (flat) frames. 128 makes Cb differences show up as
    // large B-channel differences after BGRA conversion (chroma layout checks).
    uint8_t flatLuma = 32;
    // Optional horizontal chroma split (chroma verification): UV rows above
    // `chromaSplitRow` (in luma rows) carry chromaTopCb, below chromaBottomCb.
    int chromaSplitRow = -1;
    uint8_t chromaTopCb = 64;
    uint8_t chromaBottomCb = 200;
    double toneHz = 0.0;   // 0 = no audio stream; otherwise a stereo sine
    double toneAmplitude = 0.25;
    uint32_t toneSampleRate = 48000;
    // Optional per-time schedule (overrides toneHz inside each window).
    std::vector<SynthToneWindow> toneWindows;
    // true: fragmented MP4 with ~1 s fragments and moov before mdat, the
    // container layout the recorder writes (default: plain MP4).
    bool fragmentedMp4 = false;
};

// Creates an H.264 MP4 (+ AAC when a tone is requested). Tries hardware
// transforms first and falls back to the software encoder like the recorder.
bool CreateSynthMp4(
    const std::filesystem::path& outPath,
    const SynthMp4Spec& spec,
    std::string* error = nullptr);

struct DecodedFrame {
    int64_t ts100ns = 0;
    double meanY = 0.0;     // luma of the central 50% region
    double meanCb = 0.0;    // Cb of the central 50% region
    double bandMeanY = 0.0; // luma of the top / bottom 6% rows (letterbox bands)
    double edgeMeanY = 0.0; // luma of the left / right 6% columns (pillarbox bands)
    int encodedFrameIndex = -1;
    // Mean Cb per chroma row (height/2 entries, sampled around the centre
    // column); lets tests locate horizontal colour boundaries.
    std::vector<uint8_t> cbRows;
    // Optional probe region (see DecodeMp4Frames): mean luma / Cb of the
    // region plus its mean BGRA colour (through ConvertNv12FrameToBgra, the
    // timeline preview's converter, so exported and preview pictures compare
    // pixel-for-pixel). Zero without a probe.
    double probeMeanY = 0.0;
    double probeMeanCb = 0.0;
    double probeMeanR = 0.0;
    double probeMeanG = 0.0;
    double probeMeanB = 0.0;
};

// Pixel region (luma coordinates, x1 / y1 exclusive) measured per frame by
// DecodeMp4Frames, e.g. the interior of a camera picture-in-picture.
struct LumaProbeRect {
    int32_t x0 = 0;
    int32_t y0 = 0;
    int32_t x1 = 0;
    int32_t y1 = 0;
};

struct DecodedVideo {
    bool valid = false;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<DecodedFrame> frames;
    std::string error;
};

// Sequentially decodes every video frame (NV12) of an MP4. maxFrames == 0
// decodes the whole file; otherwise decoding stops after that many frames.
// `probe` (optional) additionally measures the mean luma / Cb and the mean
// BGRA colour of a pixel region per frame.
bool DecodeMp4Frames(
    const std::filesystem::path& mp4Path,
    DecodedVideo& out,
    uint32_t maxFrames = 0,
    const LumaProbeRect* probe = nullptr);

struct DecodedAudio {
    bool valid = false;
    uint32_t sampleRate = 48000;
    uint32_t channels = 2;
    std::vector<int16_t> pcm; // interleaved stereo 16-bit
    std::string error;
    uint64_t Frames() const { return static_cast<uint64_t>(channels == 0 ? 0 : pcm.size() / channels); }
};

// Decodes the first audio stream of an MP4 to 48 kHz stereo 16-bit PCM.
bool DecodeMp4Audio(const std::filesystem::path& mp4Path, DecodedAudio& out);

struct AudioWindow {
    int64_t startFrame = 0;
    int64_t endFrame = 0;
    double rms = 0.0;        // linear RMS over both channels
    double dominantHz = 0.0; // strongest frequency in [minHz, maxHz] (0 when silent)
};

// Splits the audio into windows of windowSec and measures RMS / dominant
// frequency per window (windows shorter than 20 ms are dropped).
std::vector<AudioWindow> AnalyzeAudioWindows(
    const DecodedAudio& audio,
    double windowSec,
    double minHz = 100.0,
    double maxHz = 4000.0);

// Peak frequency of a stereo window via Goertzel sweeps (coarse then fine).
double GoertzelDominantHz(
    const int16_t* stereo,
    size_t frames,
    uint32_t sampleRate,
    double minHz,
    double maxHz);

double RmsLinear(const int16_t* stereo, size_t frames);

// First / last sample frame whose short-term RMS exceeds threshold (linear,
// over 2 ms blocks); -1 when no such block exists.
int64_t FirstLoudFrame(const DecodedAudio& audio, double threshold);
int64_t LastLoudFrame(const DecodedAudio& audio, double threshold);

// Writes a 48 kHz stereo 16-bit WAV carrying a sine (hz <= 0: silence).
bool WriteToneWav(
    const std::filesystem::path& path,
    double seconds,
    double hz,
    double amplitude = 0.25,
    uint32_t sampleRate = 48000,
    uint16_t channels = 2);

// Writes a WAV whose tone follows a per-time schedule (windows sorted by
// startSec; outside every window the signal is silence).
bool WriteToneWavSchedule(
    const std::filesystem::path& path,
    double seconds,
    const std::vector<SynthToneWindow>& windows,
    double amplitude = 0.25,
    uint32_t sampleRate = 48000);

// Reads a whole file into bytes (false when missing / unreadable).
bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& out);

} // namespace mortalsc_test
