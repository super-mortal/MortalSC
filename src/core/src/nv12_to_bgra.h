#pragma once

// Private core helpers: BT.709 limited-range NV12 -> BGRA32 conversions used
// by the export path and the preview compositor (frame_compositor.cpp). The
// test-only bit-identity check of the two variants lives with the tests
// (tests/frame_compositor_test_hooks.cpp), so nothing test-specific is
// compiled into mortal_core. Not part of the public mortalsc API.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mortalsc {
namespace nv12_detail {

inline uint8_t ClampByte(int v) noexcept {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return static_cast<uint8_t>(v);
}

} // namespace nv12_detail

// BT.709 limited-range NV12 -> BGRA32 conversion (fast integer math).
inline void ConvertNv12ToBgraBt709(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outBgra)
{
    const size_t yBytes = static_cast<size_t>(width) * height;
    const uint8_t* yPlane = nv12;
    const uint8_t* uvPlane = nv12 + yBytes;
    outBgra.resize(static_cast<size_t>(width) * height * 4u);
    uint8_t* dst = outBgra.data();

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* yRow = yPlane + static_cast<size_t>(y) * width;
        const uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2) * width;
        uint8_t* dstRow = dst + static_cast<size_t>(y) * width * 4u;
        for (uint32_t x = 0; x < width; ++x) {
            const int Y = static_cast<int>(yRow[x]) - 16;
            const int U = static_cast<int>(uvRow[(x & ~1u)]) - 128;
            const int V = static_cast<int>(uvRow[(x & ~1u) + 1u]) - 128;
            // BT.709: R = 1.164*Y + 1.793*V; G = 1.164*Y - 0.213*U - 0.533*V; B = 1.164*Y + 2.112*U
            const int c = Y * 298;
            const int r = (c + 459 * V + 128) >> 8;
            const int g = (c - 55 * U - 136 * V + 128) >> 8;
            const int b = (c + 541 * U + 128) >> 8;
            dstRow[x * 4u + 0u] = nv12_detail::ClampByte(b);
            dstRow[x * 4u + 1u] = nv12_detail::ClampByte(g);
            dstRow[x * 4u + 2u] = nv12_detail::ClampByte(r);
            dstRow[x * 4u + 3u] = 255;
        }
    }
}

// Preview-only variant of ConvertNv12ToBgraBt709 processing 2x2 pixel blocks so
// each chroma pair is loaded and expanded once instead of four times. The
// per-pixel integer math is identical, so the output is bit-identical to the
// export conversion (asserted by the unit tests); only memory traffic differs.
inline void ConvertNv12ToBgraBt709Paired(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outBgra)
{
    const size_t yBytes = static_cast<size_t>(width) * height;
    const uint8_t* yPlane = nv12;
    const uint8_t* uvPlane = nv12 + yBytes;
    outBgra.resize(yBytes * 4u);
    uint8_t* dst = outBgra.data();

    for (uint32_t y = 0; y < height; y += 2) {
        const bool lastRow = (y + 1u >= height);
        const uint8_t* yRow0 = yPlane + static_cast<size_t>(y) * width;
        const uint8_t* yRow1 = lastRow ? yRow0 : yRow0 + width;
        const uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2) * width;
        uint8_t* dstRow0 = dst + static_cast<size_t>(y) * width * 4u;
        uint8_t* dstRow1 = lastRow ? dstRow0 : dstRow0 + static_cast<size_t>(width) * 4u;
        uint32_t x = 0;
        for (; x + 1u < width; x += 2) {
            const int U = static_cast<int>(uvRow[x]) - 128;
            const int V = static_cast<int>(uvRow[x + 1u]) - 128;
            const int rv = 459 * V;
            const int gu = -55 * U - 136 * V;
            const int bu = 541 * U;
            for (uint32_t k = 0; k < 4u; ++k) {
                const uint8_t* ySrc = (k < 2u) ? yRow0 : yRow1;
                uint8_t* d = ((k < 2u) ? dstRow0 : dstRow1) + (x + (k & 1u)) * 4u;
                const int c = (static_cast<int>(ySrc[x + (k & 1u)]) - 16) * 298;
                d[0] = nv12_detail::ClampByte((c + bu + 128) >> 8);
                d[1] = nv12_detail::ClampByte((c + gu + 128) >> 8);
                d[2] = nv12_detail::ClampByte((c + rv + 128) >> 8);
                d[3] = 255;
            }
        }
        if (x < width) {
            // Odd trailing column: scalar path for the last pixel of both rows.
            for (uint32_t k = 0; k < 2u; ++k) {
                const uint8_t* ySrc = (k == 0u) ? yRow0 : yRow1;
                uint8_t* d = ((k == 0u) ? dstRow0 : dstRow1) + x * 4u;
                const int Y = static_cast<int>(ySrc[x]) - 16;
                const int U = static_cast<int>(uvRow[x & ~1u]) - 128;
                const int V = static_cast<int>(uvRow[(x & ~1u) + 1u]) - 128;
                const int c = Y * 298;
                d[0] = nv12_detail::ClampByte((c + 541 * U + 128) >> 8);
                d[1] = nv12_detail::ClampByte((c - 55 * U - 136 * V + 128) >> 8);
                d[2] = nv12_detail::ClampByte((c + 459 * V + 128) >> 8);
                d[3] = 255;
            }
        }
    }
}

} // namespace mortalsc
