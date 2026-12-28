#pragma once

// Private core helpers shared between project_export.cpp (MP4 export decode
// path) and the interactive preview scrub decoder in frame_compositor.cpp.
// Not part of the public mortalsc API; include after <windows.h> / <mfobjects.h>.

#include <cstddef>
#include <cstdint>

#include <windows.h>
#include <mfobjects.h>

namespace mortalsc {

// Inspects an MF video media type: coded frame size, default stride and the
// minimum display aperture (crop origin + visible size).
void InspectMfVideoType(
    IMFMediaType* mt,
    UINT32& codedW,
    UINT32& codedH,
    LONG& stride,
    UINT32& cropX,
    UINT32& cropY,
    UINT32& visW,
    UINT32& visH);

// De-strides / crops a decoder NV12 buffer (coded size + MF_MT_DEFAULT_STRIDE +
// MF_MT_MINIMUM_DISPLAY_APERTURE, top-down or bottom-up) into a tightly packed
// outW x outH NV12 buffer. Returns false for undersized/invalid layouts (N-R2).
bool NormalizeNv12Buffer(
    const uint8_t* srcData,
    size_t srcLen,
    uint32_t outW,
    uint32_t outH,
    uint32_t decodedW,
    uint32_t decodedH,
    LONG srcStride,
    uint32_t cropX,
    uint32_t cropY,
    uint8_t* dstData,
    size_t dstTotalBytes);

} // namespace mortalsc
