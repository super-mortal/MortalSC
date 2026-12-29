#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mortalsc {
namespace project_export_test {

struct CameraPlanes {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> y;  // width*height
    std::vector<uint8_t> uv; // width*(height/2), interleaved CbCr
};

// Composites raw NV12 camera planes into an NV12 destination buffer of
// outW x outH using the real checked PiP compositing path. dstBytes is the
// destination capacity; returns false (without writing past dstBytes) when
// any dimension/buffer bound is invalid.
bool CompositePipNv12(
    uint8_t* dst,
    size_t dstBytes,
    uint32_t outW,
    uint32_t outH,
    const CameraPlanes& cam,
    int32_t pipX,
    int32_t pipY,
    int32_t pipWidth,
    int32_t pipHeight,
    bool mirror);

// Stores an NV12 raw sample with a signed row stride (negative = bottom-up)
// into out planes using the same helper as CameraFrameReader::StoreSample.
bool StoreNv12SampleWithStride(
    const uint8_t* data,
    size_t dataBytes,
    uint32_t width,
    uint32_t height,
    int32_t stride,
    CameraPlanes& out);

// Stores an NV12 raw sample with coded macroblock dimensions and a display
// aperture (cropX/cropY, visW/visH) into tight visible out planes, matching
// CameraFrameReader::StoreSample.
bool StoreNv12SampleWithAperture(
    const uint8_t* data,
    size_t dataBytes,
    uint32_t visW,
    uint32_t visH,
    uint32_t codedW,
    uint32_t codedH,
    int32_t stride,
    uint32_t cropX,
    uint32_t cropY,
    CameraPlanes& out);

// Decodes a WAV track through the real WavPcmReader using the TrackClockModel
// mapping (output frame n -> reference time -> InverseMapTrackTime100ns ->
// source position) and returns 48 kHz stereo 16-bit PCM.
bool DecodeWavToStereo48kForTest(
    const std::string& wavPathUtf8,
    double sourceTimeScale,
    int64_t offset100ns,
    uint32_t maxFrames,
    std::vector<int16_t>& outPcm,
    std::string& error);

// Maps an output 48 kHz frame index to the source WAV sample position used by
// export, using TrackClockModel::InverseMapTrackTime100ns.
double MapOutputFrameToSourcePosForTest(
    double sourceTimeScale,
    int64_t offset100ns,
    uint32_t sourceSampleRate,
    int64_t outputFrame);

// Test seam for manifest-name sanitization in ResolveExportOutputPath.
// Returns an empty string and fills error on failure.
std::string ResolveExportOutputPathForTest(
    const std::string& projectDirUtf8,
    const std::string& manifestName,
    const std::string& requestedPathUtf8,
    std::string& error);

// Test seam for NV12 stride/bottom-up/aperture normalization in project export.
bool NormalizeNv12BufferForTest(
    const uint8_t* srcData,
    size_t srcLen,
    uint32_t outW,
    uint32_t outH,
    uint32_t decodedW,
    uint32_t decodedH,
    int32_t srcStride,
    uint32_t cropX,
    uint32_t cropY,
    std::vector<uint8_t>& outNv12);

} // namespace project_export_test
} // namespace mortalsc
