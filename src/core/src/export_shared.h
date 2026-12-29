#pragma once

// Private core header: export primitives shared by the v0.7 single-segment
// project export (project_export.cpp) and the v0.8 multi-clip timeline export
// (timeline_export.cpp). Everything here was extracted verbatim from the v0.7
// exporter so both paths keep byte-identical NV12 normalization, MP4 sink
// setup, PCM sample layout and camera PiP compositing. Not part of the public
// mortalsc API; include after <windows.h> / <mfreadwrite.h>.

#include "mortalsc/config.h"
#include "mortalsc/timeline.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

namespace mortalsc {
namespace export_detail {

using Microsoft::WRL::ComPtr;

inline constexpr uint32_t kOutAudioSampleRate = 48000;
inline constexpr uint32_t kOutAudioChannels = 2;
inline constexpr uint32_t kOutAudioBitsPerSample = 16;
inline constexpr uint32_t kOutAudioBlockAlign = kOutAudioChannels * (kOutAudioBitsPerSample / 8);
inline constexpr int64_t kHnsPerSecond = 10'000'000LL;

enum class ExportVideoCodec {
    H264 = 0,
    HEVC = 1
};

struct VideoStreamSpec {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fpsNum = 30;
    uint32_t fpsDen = 1;
    uint32_t bitrateMbps = 8;
};

struct ExportSink {
    ComPtr<IMFSinkWriter> writer;
    DWORD videoStreamIdx = 0;
    DWORD audioStreamIdx = 0;
    bool hasAudio = false;
};

// Creates an MP4 sink writer with one H.264/HEVC video stream (NV12 input) and
// an optional AAC audio stream (48 kHz stereo 16-bit PCM input).
ErrorInfo TryCreateExportSink(
    const std::wstring& wideOutPath,
    const VideoStreamSpec& vspec,
    bool hasAudio,
    bool enableHardwareTransforms,
    ExportSink& out,
    ExportVideoCodec codec = ExportVideoCodec::H264);

// Copies a decoded NV12 sample into a tight, cropped, top-down NV12 sample
// with the given output timestamp/duration (see NormalizeNv12Buffer).
HRESULT BuildCleanNv12Sample(
    IMFSample* srcSample,
    uint32_t outW,
    uint32_t outH,
    uint32_t decodedW,
    uint32_t decodedH,
    LONG srcStride,
    uint32_t cropX,
    uint32_t cropY,
    int64_t newTs100ns,
    int64_t newDur100ns,
    ComPtr<IMFSample>& outSample);

// Wraps interleaved 48 kHz stereo 16-bit PCM into an MF sample.
HRESULT BuildPcmSample(
    const int16_t* pcmStereo,
    uint32_t frameCount,
    int64_t ts100ns,
    int64_t dur100ns,
    ComPtr<IMFSample>& outSample);

// v0.11 audio-only export: an MPEG-4 container with a single AAC stream
// (same stream parameters as the MP4 export's audio track). videoStreamIdx
// stays 0 and must not be written to.
ErrorInfo TryCreateAudioOnlySink(
    const std::wstring& wideOutPath,
    bool enableHardwareTransforms,
    ExportSink& out);

// Wraps a tight top-down NV12 buffer into an MF sample.
HRESULT BuildNv12SampleFromBuffer(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    int64_t ts100ns,
    int64_t dur100ns,
    ComPtr<IMFSample>& outSample);

// ---------------------------------------------------------------------------
// Camera PiP compositing (CPU NV12 patch)
// ---------------------------------------------------------------------------

struct CameraFrameStore {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> y;  // width*height
    std::vector<uint8_t> uv; // width*height/2 (interleaved CbCr)
    bool valid = false;
};

bool CompositeCameraPipNv12Checked(
    uint8_t* dst, size_t dstBytes, uint32_t outW, uint32_t outH,
    const CameraFrameStore& cam,
    const PipLayout& pip,
    bool mirror);

void CompositeCameraPipNv12(
    uint8_t* dst, uint32_t outW, uint32_t outH,
    const CameraFrameStore& cam,
    const PipLayout& pip,
    bool mirror);

bool StoreNv12PlanesFromSample(
    const uint8_t* data,
    size_t len,
    uint32_t width,
    uint32_t height,
    int32_t stride,
    CameraFrameStore& out);

// Stores an NV12 decoder sample whose storage layout may carry macroblock
// padding (codedW/codedH), signed stride (negative = bottom-up) and a display
// aperture (cropX/cropY, visW/visH) into tight visible planes. Discards
// cropped-out macroblock padding rows (e.g. rows 90..95 on 160x90 or
// 1080..1087 on 1920x1080 H.264 streams) instead of leaking uninitialized
// decoder padding into the camera PiP.
bool StoreNv12PlanesFromApertureSample(
    const uint8_t* data,
    size_t len,
    uint32_t visW,
    uint32_t visH,
    uint32_t codedW,
    uint32_t codedH,
    int32_t stride,
    uint32_t cropX,
    uint32_t cropY,
    CameraFrameStore& out,
    std::vector<uint8_t>* scratchNv12 = nullptr);

struct CameraFrameReader {
    ComPtr<IMFSourceReader> reader;
    uint32_t width = 0;   // even-aligned visible display width
    uint32_t height = 0;  // even-aligned visible display height
    uint32_t codedW = 0;  // decoder coded width (macroblock-aligned)
    uint32_t codedH = 0;  // decoder coded height (macroblock-aligned)
    uint32_t cropX = 0;   // display aperture X offset (even-aligned)
    uint32_t cropY = 0;   // display aperture Y offset (even-aligned)
    LONG stride = 0;
    LONGLONG nominalFrameDur = 0;
    bool eos = false;
    ComPtr<IMFSample> pending;
    LONGLONG pendingTs = 0;
    CameraFrameStore latest;
    std::vector<uint8_t> scratchNv12;
    // Manifest TrackClockModel for the camera track (track time -> reference).
    TrackClockModel clock{};
    // Previous AdvanceCameraTo() target (track time, 100 ns); -1 = none yet.
    LONGLONG lastTargetTs = -1;
    // No frame stored since Open()/SeekTo(): the next pending sample is the
    // first frame of the stream position and is always shown (see AdvanceTo).
    bool primed = false;

    bool Open(const std::filesystem::path& p, std::string& error);
    void InspectCurrentType();
    bool ReadNext();
    bool StoreSample(IMFSample* sample);
    // Advances the camera stream forward so the latest stored frame is the
    // newest one with timestamp <= targetTs + tolerance. The first frame of
    // the stream position is always shown: a target before it (software
    // encoders stamp the first frame of a file one frame late) would else
    // leave the picture empty, or hold the frame from before a jump back,
    // while the screen picture already shows its first frame. Forward only:
    // once the stream moved past a frame it is never shown again (use
    // AdvanceCameraTo for random access).
    bool AdvanceTo(LONGLONG targetTs);
    // Positions the stream for `targetTs` (track time, 100 ns) with the same
    // rules for the export and the interactive preview, so both draw the same
    // camera picture-in-picture for a given mapped source time: when the
    // stream already moved past the target (repeated clip, slower speed after
    // a faster one, playhead moved back) it is seeked back first, then
    // advanced forward. Calling it again with an unchanged target (every
    // frame of a Freeze clip) is a no-op, so the picture holds. Returns true
    // when a new frame was stored; `lastTargetTs` tracks the target.
    bool AdvanceCameraTo(LONGLONG targetTs);
    // Repositions the stream to targetTs and drops the pending frame so a
    // following AdvanceTo(target) also serves targets behind the current
    // position. Used by AdvanceCameraTo().
    void SeekTo(LONGLONG targetTs);
};

// Returns true when the pending/latest camera frame is aligned enough to draw.
bool HasCameraFrame(const CameraFrameReader& cam);

// ---------------------------------------------------------------------------
// Output naming
// ---------------------------------------------------------------------------

std::string SanitizeExportStem(const std::string& rawName);

// Resolves the export output path: empty request or a directory ->
// <project parent>/<stem><extension>; a file path keeps its name and gets
// the requested extension when it differs (case-insensitive).
Result<std::string> ResolveExportOutputPath(
    const std::string& projectDirUtf8,
    const std::string& manifestName,
    const std::string& requestedPathUtf8,
    const wchar_t* extension = L".mp4");

// ---------------------------------------------------------------------------
// v0.8: CPU NV12 scaler with letterbox (bilinear Y/UV, BT.709 neutral borders)
// ---------------------------------------------------------------------------

// Scales a tight top-down NV12 source (sw x sh) into a tight top-down NV12
// destination (dw x dh), preserving the source aspect ratio: the picture is
// fitted inside the destination and the remaining area is filled with video
// black (Y=16, UV=128). dstBytes is the destination capacity (dw*dh*3/2).
// When the source already matches the destination exactly the frame is copied.
bool ScaleNv12Letterbox(
    const uint8_t* src,
    uint32_t sw,
    uint32_t sh,
    uint8_t* dst,
    size_t dstBytes,
    uint32_t dw,
    uint32_t dh);

// Fills a tight NV12 frame with video black (limited range Y=16, UV=128).
void FillNv12Black(uint8_t* dst, size_t dstBytes, uint32_t width, uint32_t height);

// Destination rectangle (canvas pixels) of a sw x sh source letterboxed into
// a dw x dh canvas - the exact rule ScaleNv12Letterbox applies (aspect-fit,
// even-aligned, centred). Shared by the v0.9 motion pipeline so the zoom /
// 3D viewport and the focus mapping use the real picture rectangle.
FittedRect LetterboxDstRect(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) noexcept;

} // namespace export_detail
} // namespace mortalsc
