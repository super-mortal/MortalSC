#pragma once

#include "mortalsc/cursor_motion.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

struct CompositorFrameState {
    EvaluatedCursorState cursor{};
    std::vector<ActiveKeyHint> keyHints;
};

// Shared GPU Frame Compositor (Direct3D 11 + Direct2D 1.1 + DirectWrite).
// Used identically by both real-time preview rendering and final MP4 export so
// enabled cursor, click effect, and key-hint overlays are pixel-identical.
class SharedFrameCompositor {
public:
    SharedFrameCompositor();
    ~SharedFrameCompositor();

    SharedFrameCompositor(const SharedFrameCompositor&) = delete;
    SharedFrameCompositor& operator=(const SharedFrameCompositor&) = delete;

    // Initializes D3D11 (hardware preferred, WARP fallback), Direct2D 1.1, and DirectWrite.
    ErrorInfo Initialize(uint32_t width, uint32_t height);
    bool IsInitialized() const noexcept;
    bool IsHardwareAccelerated() const noexcept;
    uint32_t Width() const noexcept;
    uint32_t Height() const noexcept;

    // Composites cursor, click effects, and key-hint capsules onto a tightly
    // packed BGRA32 (B8G8R8A8, stride = width * 4) frame on the GPU and writes
    // the composited BGRA pixels into outBgra (may alias inBgra).
    ErrorInfo CompositeBgraFrame(
        const uint8_t* inBgra,
        size_t inBytes,
        uint32_t width,
        uint32_t height,
        const CompositorFrameState& state,
        const CompositorSettings& settings,
        std::vector<uint8_t>& outBgra);

    // Composites overlays onto a tightly packed NV12 (BT.709 limited range)
    // frame in place using the exact same GPU Direct2D rendering path as
    // CompositeBgraFrame.
    ErrorInfo CompositeNv12FrameInPlace(
        uint8_t* nv12Data,
        size_t nv12Bytes,
        uint32_t width,
        uint32_t height,
        const CompositorFrameState& state,
        const CompositorSettings& settings);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Writes a tightly packed BGRA32 buffer to a PNG file via Windows WIC.
ErrorInfo SaveBgraBufferToPng(
    const uint8_t* bgraData,
    uint32_t width,
    uint32_t height,
    const std::string& pngPathUtf8);

// Reads a PNG file via Windows WIC into tightly packed BGRA32 pixels (for
// automated pixel comparison tests).
ErrorInfo LoadPngToBgraBuffer(
    const std::string& pngPathUtf8,
    uint32_t& outWidth,
    uint32_t& outHeight,
    std::vector<uint8_t>& outBgra);

// Converts a tightly packed NV12 (BT.709 limited range, Y plane + interleaved
// CbCr plane, stride = width) frame into tightly packed BGRA32 (B8G8R8A8,
// alpha 255, stride = width * 4). Pure CPU integer math, bit-identical to the
// conversion used for the v0.7 preview and the timeline preview monitor.
void ConvertNv12FrameToBgra(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outBgra);

struct ProjectPreviewFrameResult {
    bool success = false;
    bool cancelled = false;
    ErrorInfo error{};
    uint32_t width = 0;
    uint32_t height = 0;
    double timestampSec = 0.0;
    bool usedHardwareGpu = false;
    bool compositorApplied = false;
    bool legacyCaptureMetadataMissing = false;
    std::vector<uint8_t> bgraPixels;
    std::vector<std::string> warnings;
};

// Diagnostics of the persistent preview scrub decoder (v0.7.1 latency fix):
// one MF Source Reader per session, sequential forward steps, a bounded ring of
// recently decoded frames for short rewinds, seeks only for large jumps.
struct ProjectPreviewDecodeStats {
    uint64_t readerCreates = 0;   // MF Source Reader creations (expected: 1 per Open)
    uint64_t seeks = 0;           // SetCurrentPosition calls
    uint64_t framesDecoded = 0;   // samples pulled from the decoder
    uint64_t ringHits = 0;        // requests served from the recent-frame ring
    uint64_t endBackOffs = 0;     // near-end retries (seek returned no sample)
    uint64_t seekUs = 0;          // cumulative SetCurrentPosition + first-sample latency (microseconds)
    uint64_t readUs = 0;          // cumulative ReadSample time (microseconds)
    uint64_t normalizeUs = 0;     // cumulative NV12 de-stride/crop time (microseconds)
    int64_t frameIntervalHns = 0; // estimated frame cadence (100 ns units)
    uint32_t ringCapacity = 0;    // frames kept for short rewinds
};

// Renders a single composited preview frame of a .mortalsc project at timeSec
// using SharedFrameCompositor. Optional settingsOverride replaces manifest
// compositor settings when non-null.
ProjectPreviewFrameResult RenderProjectPreviewFrame(
    const std::string& projectDirUtf8,
    double timeSec,
    const CompositorSettings* settingsOverride = nullptr,
    const std::atomic<bool>* cancelFlag = nullptr);

// Reusable preview session for interactive UI scrubbing & live parameter tuning:
// keeps a persistent NV12 scrub decoder (sequential steps + recent-frame ring),
// caches the converted base frame at the current frame, raw mouse/key events,
// bounded ZeroPhaseSpringTrack cache, and GPU SharedFrameCompositor resources.
class ProjectPreviewSession {
public:
    ProjectPreviewSession();
    ~ProjectPreviewSession();

    ProjectPreviewSession(const ProjectPreviewSession&) = delete;
    ProjectPreviewSession& operator=(const ProjectPreviewSession&) = delete;

    ErrorInfo Open(const std::string& projectDirUtf8, const std::atomic<bool>* cancelFlag = nullptr);
    void Close();

    bool IsOpen() const noexcept;
    bool HasMouseEvents() const noexcept;
    bool HasKeyEvents() const noexcept;
    bool HasBakedCursorTrack() const noexcept;
    double DurationSec() const noexcept;
    uint32_t Width() const noexcept;
    uint32_t Height() const noexcept;

    ProjectPreviewFrameResult RenderFrame(
        double timeSec,
        const CompositorSettings& settings,
        const std::atomic<bool>* cancelFlag = nullptr);

    // Scrub decoder counters (diagnostics / regression tests).
    ProjectPreviewDecodeStats DecodeStats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mortalsc
