#pragma once

#include "mortalsc/camera_capture.h"
#include "mortalsc/types.h"

#include <functional>
#include <memory>
#include <string>

namespace mortalsc {

struct RecorderCallbacks {
    std::function<void(RecorderState newState)> onStateChanged;
    std::function<void(const RecordingStats& stats)> onStatsUpdated;
    std::function<void(const std::string& warningMessage)> onWarning;
    std::function<void(const ErrorInfo& error)> onError;
    // Called if capture target (e.g. recorded window) closes unexpectedly.
    std::function<void(const std::string& reason)> onSourceClosed;
    // Called once when the microphone endpoint disconnects mid-recording.
    std::function<void()> onMicDisconnected;
};

// RAII screen/window/region recording controller.
// Pure native Win32/WGC/D3D11/WASAPI/Media Foundation implementation with zero UI framework dependency.
class ScreenRecorder {
public:
    ScreenRecorder();
    ~ScreenRecorder();

    ScreenRecorder(const ScreenRecorder&) = delete;
    ScreenRecorder& operator=(const ScreenRecorder&) = delete;

    void SetCallbacks(RecorderCallbacks callbacks);

    ErrorInfo Start(const RecordingConfig& config);
    ErrorInfo Pause();
    ErrorInfo Resume();
    RecordingResult Stop();

    RecorderState GetState() const noexcept;
    RecordingStats GetStats() const;
    AudioLevels GetAudioLevels() const noexcept;
    double GetCurrentDurationSeconds() const noexcept;

    // Shares the active camera stream with the live preview window while recording
    // (avoids opening the device a second time). Returns true if a newer frame was copied.
    bool CopyLatestCameraFrameIfNewer(uint64_t lastSeq, CameraFrameSnapshot& out);

    // v0.6 project mode timeline markers: persisted into project.json "markers"
    // when Stop() finalizes the project package. Reset per recording session.
    void AddProjectMarker(int64_t timeMs, const std::string& label = {});
    size_t GetProjectMarkerCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mortalsc
