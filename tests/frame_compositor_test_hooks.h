#pragma once

// Test-only helper for mortal_core_tests: the bit-identity check between the
// export NV12 -> BGRA conversion and the preview's 2x2-paired variant. It is
// compiled into the test executable only (tests/frame_compositor_test_hooks.cpp),
// never into mortal_core.

#include <cstdint>
#include <vector>

namespace mortalsc {
namespace frame_compositor_test {

// Converts a tightly packed NV12 (BT.709 limited range) frame with the export
// conversion (ConvertNv12ToBgraBt709) and with the preview's 2x2-paired
// variant, writing the export-path BGRA pixels into outReference, and returns
// true only when both conversions are bit-identical.
bool Nv12ToBgraConversionsMatchForTest(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outReference);

} // namespace frame_compositor_test
} // namespace mortalsc
