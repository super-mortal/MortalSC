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

// Renders a single composited preview frame of a .mortalsc project at timeSec
// using SharedFrameCompositor. Optional settingsOverride replaces manifest
// compositor settings when non-null.
ProjectPreviewFrameResult RenderProjectPreviewFrame(
    const std::string& projectDirUtf8,
    double timeSec,
    const CompositorSettings* settingsOverride = nullptr,
    const std::atomic<bool>* cancelFlag = nullptr);

// Reusable preview session for interactive UI scrubbing & live parameter tuning:
// caches decoded base frame at the current timestamp, raw mouse/key events,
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

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mortalsc
