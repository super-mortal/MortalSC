#pragma once

#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

struct CameraFrameSnapshot {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t seq = 0;
    std::vector<uint8_t> bgra; // Top-down tightly packed BGRA (4 bytes/pixel, alpha=255)
};

struct CameraCaptureStats {
    bool active = false;
    std::string deviceId;
    std::string deviceName;
    std::string status;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t framesCaptured = 0;
    uint64_t framesDropped = 0;
    double actualFps = 0.0;
    CameraResolutionTier requestedTier = CameraResolutionTier::P1080;
    CameraResolutionTier actualTier = CameraResolutionTier::P1080;
    bool tierFallback = false;
};

// RAII Media Foundation webcam capture controller.
// Uses asynchronous IMFSourceReaderCallback keeping only the latest frame so screen capture
// and video encoding are never blocked by camera cadence.
class CameraCapture {
public:
    CameraCapture();
    ~CameraCapture();

    CameraCapture(const CameraCapture&) = delete;
    CameraCapture& operator=(const CameraCapture&) = delete;

    // Opens the requested camera (empty deviceId = first available camera), selects the native
    // format for the requested resolution tier (720p/1080p/1440p/4K) and negotiates RGB32 output.
    ErrorInfo Start(
        const std::string& deviceId = {},
        CameraResolutionTier tier = CameraResolutionTier::P1080);

    // Stops asynchronous reads, shuts down IMFMediaSource, and releases the camera device handle.
    void Stop();

    bool IsActive() const noexcept;
    uint64_t LatestFrameSeq() const noexcept;

    // Copies the newest camera frame into out if its sequence number is newer than lastSeq.
    // Returns true if a new frame was copied.
    bool CopyLatestFrameIfNewer(uint64_t lastSeq, CameraFrameSnapshot& out);

    CameraCaptureStats GetStats() const;

    // Native resolution tiers supported by the most recently opened camera.
    std::vector<CameraResolutionTier> GetSupportedTiers() const;

    // Opens the camera briefly (without streaming) to enumerate its supported native tiers.
    static ErrorInfo QuerySupportedTiers(
        const std::string& deviceId,
        std::vector<CameraResolutionTier>& outTiers);

private:
    ErrorInfo StartInternal(
        const std::string& deviceId,
        CameraResolutionTier tier,
        bool formatsOnly,
        std::vector<CameraResolutionTier>* outTiers);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mortalsc
