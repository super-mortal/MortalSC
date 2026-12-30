#include "frame_compositor_test_hooks.h"

#include "nv12_to_bgra.h"

namespace mortalsc {
namespace frame_compositor_test {

bool Nv12ToBgraConversionsMatchForTest(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outReference)
{
    outReference.clear();
    if (!nv12 || width < 2 || height < 2) return false;
    std::vector<uint8_t> paired;
    ConvertNv12ToBgraBt709(nv12, width, height, outReference);
    ConvertNv12ToBgraBt709Paired(nv12, width, height, paired);
    return outReference.size() == paired.size() && outReference == paired;
}

} // namespace frame_compositor_test
} // namespace mortalsc
