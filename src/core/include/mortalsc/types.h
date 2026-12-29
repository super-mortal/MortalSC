#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mortalsc {

enum class ErrorCode {
    Ok = 0,
    InvalidArgument,
    InvalidState,
    DeviceNotFound,
    WindowNotFound,
    WindowMinimized,
    CaptureUnsupported,
    EncoderUnavailable,
    AudioInitFailed,
    CameraUnavailable,
    MediaFoundationError,
    Direct3DError,
    IoError,
    RuntimeError,
    Cancelled,
    SchemaUnsupported
};

struct ErrorInfo {
    ErrorCode code = ErrorCode::Ok;
    std::string message;
    int32_t hresult = 0;

    bool Ok() const noexcept { return code == ErrorCode::Ok; }
    explicit operator bool() const noexcept { return Ok(); }

    static ErrorInfo Success() { return ErrorInfo{}; }
    static ErrorInfo Make(ErrorCode c, std::string msg, int32_t hr = 0) {
        return ErrorInfo{c, std::move(msg), hr};
    }
};

template <typename T>
struct Result {
    T value{};
    ErrorInfo error{};

    bool Ok() const noexcept { return error.Ok(); }
    explicit operator bool() const noexcept { return Ok(); }

    static Result<T> Success(T v) {
        Result<T> r;
        r.value = std::move(v);
        return r;
    }
    static Result<T> Failure(ErrorCode c, std::string msg, int32_t hr = 0) {
        Result<T> r;
        r.error = ErrorInfo::Make(c, std::move(msg), hr);
        return r;
    }
    static Result<T> Failure(ErrorInfo err) {
        Result<T> r;
        r.error = std::move(err);
        return r;
    }
};

enum class CaptureMode {
    Screen = 0,
    Window = 1,
    Region = 2,
    Camera = 3
};

enum class VideoCodec {
    H264 = 0,
    Hevc = 1
};

enum class QualityPreset {
    Low = 0,
    Medium = 1,
    High = 2,
    Master = 3
};

enum class AudioSourceMode {
    System = 0,
    SelectedApp = 1
};

enum class ResolutionPreset {
    Original = 0,
    P1080 = 1,
    P1440 = 2,
    P2160 = 3,
    Custom = 4
};

enum class RecorderState {
    Idle = 0,
    Starting = 1,
    Recording = 2,
    Paused = 3,
    Stopping = 4
};

enum class AudioDeviceRole {
    RenderLoopback = 0,
    CaptureMic = 1
};

enum class CameraPosition {
    BottomRight = 0,
    BottomLeft = 1,
    TopRight = 2,
    TopLeft = 3
};

enum class CameraSizePreset {
    Small = 0,
    Medium = 1,
    Large = 2
};

enum class CameraResolutionTier {
    P720 = 0,
    P1080 = 1,
    P1440 = 2,
    P2160 = 3
};

enum class CameraPreviewShape {
    Circle = 0,
    RoundedSquare = 1,
    Native = 2
};

struct CameraDeviceInfo {
    std::string id;
    std::string name;
    bool isDefault = false;
};

struct RegionRect {
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;

    bool IsValid() const noexcept { return width >= 2 && height >= 2; }
};

struct DisplayInfo {
    uint32_t index = 0;
    std::string deviceName;
    std::string friendlyName;
    int32_t left = 0;
    int32_t top = 0;
    int32_t width = 0;
    int32_t height = 0;
    uint32_t refreshRateHz = 60;
    uint32_t dpiX = 96;
    uint32_t dpiY = 96;
    float scaleFactor = 1.0f;
    bool isPrimary = false;
    int32_t dxgiAdapterIndex = 0;
    std::string dxgiAdapterName;
    uint64_t monitorHandle = 0;
};

struct WindowInfo {
    uint64_t hwnd = 0;
    std::string title;
    std::string className;
    uint32_t processId = 0;
    int32_t width = 0;
    int32_t height = 0;
    bool isMinimized = false;
};

struct AudioDeviceInfo {
    std::string id;
    std::string name;
    AudioDeviceRole role = AudioDeviceRole::RenderLoopback;
    uint32_t sampleRate = 0;
    uint16_t channels = 0;
    uint16_t bitsPerSample = 0;
    bool isDefault = false;
};

struct EncoderCapabilities {
    int32_t adapterIndex = 0;
    std::string adapterName;
    bool h264HardwareAvailable = false;
    std::vector<std::string> h264HardwareEncoders;
    bool hevcHardwareAvailable = false;
    bool hevcD3d11AwareOnAdapter = false;
    std::vector<std::string> hevcHardwareEncoders;
};

struct RecordingConfig {
    CaptureMode mode = CaptureMode::Screen;

    // Screen mode target
    int32_t displayIndex = -1;       // < 0 selects primary monitor
    std::string displayName;         // optional device name (e.g. \\.\DISPLAY1)

    // Window mode target
    uint64_t windowHandle = 0;       // Win32 HWND cast to uint64_t
    std::string windowTitleQuery;    // UTF-8 substring match if windowHandle == 0

    // Region mode target (virtual screen coordinates)
    RegionRect region{};
    bool regionInLogicalDips = false;

    // Video settings
    uint32_t fps = 60;
    ResolutionPreset resolutionPreset = ResolutionPreset::Original;
    uint32_t customWidth = 0;
    uint32_t customHeight = 0;
    bool preserveAspectRatio = true;
    VideoCodec codec = VideoCodec::H264;
    bool allowHevcFallbackToH264 = false;
    QualityPreset quality = QualityPreset::High;
    uint32_t bitrateMbpsOverride = 0; // 0 = computed from resolution, fps, quality, codec
    bool compactHevc = false;         // HEVC-only compact bitrate (window/camera/screen modes)
    bool captureCursor = true;
    bool disableCaptureBorder = true;

    // Audio settings
    bool enableSystemAudio = true;
    bool enableMicrophone = false;
    AudioSourceMode audioSource = AudioSourceMode::System;
    uint32_t audioAppPid = 0;              // target process ID when audioSource == SelectedApp
    std::string microphoneDeviceId;        // empty = default capture device
    std::string microphoneDeviceNameQuery; // optional substring match if ID empty
    float systemAudioGain = 1.0f;
    float microphoneGain = 0.85f;
    int32_t audioOffsetMs = -21;           // compensates MF AAC priming (~21ms at 48kHz)

    // Camera Picture-in-Picture / camera-only settings
    bool enableCamera = false;
    std::string cameraDeviceId; // empty = default (first available) camera
    CameraPosition cameraPosition = CameraPosition::BottomRight;
    CameraSizePreset cameraSize = CameraSizePreset::Medium;
    bool cameraMirror = true;
    CameraResolutionTier cameraTier = CameraResolutionTier::P1080;

    // GPU selection (-1 = automatic same-adapter affinity for target monitor)
    int32_t adapterIndexOverride = -1;

    // Output MP4 path (UTF-8). Empty or directory path generates MortalSC_YYYYMMDD_HHMMSS.mp4
    std::string outputPath;

    // v0.6 multi-track project mode (.mortalsc package). Legacy/CLI default is false
    // so existing --output file.mp4 behavior remains compatible.
    bool projectMode = false;
    // "极简模式：仅直出单个 MP4" overrides projectMode and writes only one MP4.
    bool minimalMode = false;
    // Default-off privacy toggle: records only modifier combos + timestamps,
    // skipping password fields and never storing typed text.
    bool recordKeysAndHints = false;
    // Project-mode mouse trajectory/button/cursor-shape track.
    bool recordMouseEvents = true;
};

struct AudioLevels {
    float systemPeak = 0.0f;
    float micPeak = 0.0f;
    bool systemActive = false;
    bool micActive = false;
};

struct RecordingStats {
    RecorderState state = RecorderState::Idle;
    double activeDurationSec = 0.0;
    double wallDurationSec = 0.0;

    uint64_t framesArrived = 0;
    uint64_t framesEncoded = 0;
    uint64_t framesDuplicated = 0;
    uint64_t framesDropped = 0;
    uint64_t framesSkippedPaused = 0;
    uint64_t writeErrors = 0;

    uint64_t audioChunksWritten = 0;
    uint64_t audioFramesWritten = 0;
    bool loopbackActive = false;
    std::string loopbackDevice;
    std::string loopbackStatus;
    std::string loopbackFallbackReason;
    AudioSourceMode audioSource = AudioSourceMode::System;
    uint32_t audioTargetPid = 0;
    bool audioTargetExited = false;
    bool micActive = false;
    std::string micDevice;
    std::string micStatus;

    bool cameraActive = false;
    std::string cameraDevice;
    std::string cameraStatus;
    uint64_t cameraFramesCaptured = 0;
    uint64_t cameraFramesDropped = 0;
    double cameraFps = 0.0;
    uint32_t cameraSourceWidth = 0;
    uint32_t cameraSourceHeight = 0;
    CameraResolutionTier cameraTier = CameraResolutionTier::P1080;

    uint32_t outputWidth = 0;
    uint32_t outputHeight = 0;
    uint32_t fps = 0;
    uint32_t targetBitrateMbps = 0;
    uint32_t gopSize = 0;
    VideoCodec activeCodec = VideoCodec::H264;
    std::string encoderName;
    bool hardwareAccelerated = false;
    int32_t adapterIndex = 0;
    std::string adapterName;

    // v0.6 frame interval diagnostics (measured between encoded frames).
    uint64_t frameIntervalSamples = 0;
    double frameIntervalP50Ms = 0.0;
    double frameIntervalP90Ms = 0.0;
    double frameIntervalP95Ms = 0.0;
    double frameIntervalP99Ms = 0.0;
    double frameIntervalMaxMs = 0.0;
    bool projectMode = false;
    bool minimalMode = false;
    bool keyHintsEnabled = false;
    uint64_t mouseEventsWritten = 0;
    uint64_t keyEventsWritten = 0;
    uint64_t keyEventsSuppressed = 0;
};

struct RecorderMarker {
    int64_t timeMs = 0;
    std::string label;
};

struct RecordingResult {
    bool success = false;
    ErrorInfo error{};
    std::string outputPath;
    uint64_t fileSizeBytes = 0;
    RecordingStats stats{};
    std::vector<std::string> warnings;

    // v0.6 outputs
    bool projectMode = false;
    bool minimalMode = false;
    std::string projectPath;
    std::string primaryMp4Path;
    std::string screenTrackPath;
    std::string mouseEventsPath;
    std::string keyEventsPath;
    std::string recoveryJournalId;
    uint64_t projectSizeBytes = 0;
    // Project-mode camera track (empty when no independent camera track was written).
    std::string cameraTrackPath;
    // Timeline markers captured during the session (also persisted in project.json
    // for project-mode recordings).
    std::vector<RecorderMarker> markers;
};

struct MediaVerificationResult {
    bool valid = false;
    ErrorInfo error{};
    std::string filePath;
    uint64_t fileSizeBytes = 0;
    double containerDurationSec = 0.0;
    double overallBitrateMbps = 0.0;

    bool hasVideo = false;
    std::string videoCodec;
    uint32_t videoWidth = 0;
    uint32_t videoHeight = 0;
    double nominalFps = 0.0;
    uint64_t decodedVideoFrames = 0;
    double decodedVideoSpanSec = 0.0;
    double effectiveFps = 0.0;
    double minFrameDeltaMs = 0.0;
    double avgFrameDeltaMs = 0.0;
    double maxFrameDeltaMs = 0.0;
    uint64_t frameGapsOver25ms = 0;
    uint64_t frameGapsOver50ms = 0;

    bool hasAudio = false;
    std::string audioCodec;
    uint32_t audioSampleRate = 0;
    uint32_t audioChannels = 0;
    double audioBitrateKbps = 0.0;
    uint64_t decodedAudioFrames = 0;
    double decodedAudioDurationSec = 0.0;
    double audioPeakAmplitude = 0.0;
    // v0.11: the file has an audio stream but no video stream (.m4a).
    bool audioOnly = false;
    // Waveform content diagnostics (decoded mono mix, 16-bit PCM normalized):
    // a healthy sine has blockStdRatio ~= 1, small blockDcRatio, and a
    // frequency close to the source tone. A 4096-frame staircase has a very
    // small blockStdRatio and/or large blockDcRatio.
    double audioRmsAmplitude = 0.0;
    double audioBlockStdRatio = 0.0;
    double audioBlockDcRatio = 0.0;
    uint64_t audioZeroCrossings = 0;
    double audioEstimatedFrequencyHz = 0.0;

    // Per-track container durations from moov (tkhd relative to movie timescale,
    // mdhd relative to media timescale). Used to detect container/track
    // duration disagreements (e.g. audio track overwritten with video length).
    bool hasVideoTrackDuration = false;
    double videoTkhdDurationSec = 0.0;
    double videoMdhdDurationSec = 0.0;
    bool hasAudioTrackDuration = false;
    double audioTkhdDurationSec = 0.0;
    double audioMdhdDurationSec = 0.0;
    double audioDurationDeviationSec = 0.0;

    // Trailing mfra index diagnostics.
    bool mfraPresent = false;
    std::string mfraStatus;
    bool mfraIndexValid = false;
    double mfraLastTimeSec = 0.0;
    std::string mfraReason;
};

// UTF-8 / UTF-16 & filesystem helpers (safe for Unicode / Chinese paths)
std::string WideToUtf8(std::wstring_view wide);
std::wstring Utf8ToWide(std::string_view utf8);
std::filesystem::path PathFromUtf8(std::string_view utf8);
std::string PathToUtf8(const std::filesystem::path& path);
std::string FormatHResult(int32_t hr);
int64_t NowQpc100ns();

const char* ToString(RecorderState state) noexcept;
const char* ToString(CaptureMode mode) noexcept;
const char* ToString(VideoCodec codec) noexcept;
const char* ToString(QualityPreset quality) noexcept;
const char* ToString(AudioSourceMode source) noexcept;
const char* ToString(ResolutionPreset preset) noexcept;
const char* ToString(CameraPosition position) noexcept;
const char* ToString(CameraSizePreset sizePreset) noexcept;
const char* ToString(CameraPreviewShape shape) noexcept;
const char* ToString(ErrorCode code) noexcept;

} // namespace mortalsc
