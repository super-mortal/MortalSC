#pragma once

// Private core header: the v0.9 camera-motion frame pipeline shared by the MP4
// export (timeline_export.cpp) and the timeline preview (timeline_preview.cpp).
//
// Both callers go through the same three steps for every non-black frame so
// the preview shows exactly what the export writes:
//   1. MotionEvalContext from the canvas size, the letterbox rect of the
//      picture, the evaluated cursor (mouse-follow parallax) and the camera
//      PiP layout (opening "gather" target).
//   2. ResolveMotionQuality() from the compositor's device type + the track.
//   3. EvaluateMotionFrame() for the output-clock frame start / duration, then
//      SharedFrameCompositor::CompositeMotionFrame() with the same request
//      layout (source-aligned overlays before the warp, canvas-aligned key
//      hints and the GPU camera PiP after it).
// Not part of the public mortalsc API.

#include "mortalsc/frame_compositor.h"
#include "mortalsc/motion_track.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace mortalsc {
namespace motion_pipeline {

// Evaluation context for one frame. `cursor` may be null (no parallax); it is
// only honoured when the cursor is actually drawn so the parallax follows the
// visible pointer. `pip` may be null (no camera; the gather opening then
// starts from the canvas centre).
inline MotionEvalContext BuildMotionEvalContext(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    const FittedRect& letterbox,
    const EvaluatedCursorState* cursor,
    const PipLayout* pip) noexcept
{
    MotionEvalContext ctx{};
    ctx.canvasWidth = canvasWidth;
    ctx.canvasHeight = canvasHeight;
    ctx.letterbox = letterbox;
    if (cursor && cursor->visible && cursor->shape != ResolvedCursorShape::None && cursor->opacity > 1e-3f) {
        ctx.hasCursor = true;
        ctx.cursorX = static_cast<double>(cursor->x);
        ctx.cursorY = static_cast<double>(cursor->y);
    }
    if (pip && pip->width > 0 && pip->height > 0 && canvasWidth > 0 && canvasHeight > 0) {
        ctx.hasCameraPip = true;
        ctx.pipCenterX = (static_cast<double>(pip->x) + static_cast<double>(pip->width) * 0.5)
            / static_cast<double>(canvasWidth);
        ctx.pipCenterY = (static_cast<double>(pip->y) + static_cast<double>(pip->height) * 0.5)
            / static_cast<double>(canvasHeight);
    }
    return ctx;
}

// Nominal frame duration (100 ns) of an output rate given as fpsNum / fpsDen
// (e.g. 30000 / 1001). Falls back to 30 fps for a zero numerator.
inline int64_t FrameDuration100ns(uint32_t fpsNum, uint32_t fpsDen) noexcept {
    if (fpsNum == 0) fpsNum = 30;
    if (fpsDen == 0) fpsDen = 1;
    return static_cast<int64_t>(std::llround(1e7 * static_cast<double>(fpsDen) / static_cast<double>(fpsNum)));
}

// Same for a decimal rate (29.97 -> 3336667). Invalid values fall back to 30 fps.
inline int64_t FrameDuration100nsFromDouble(double fps) noexcept {
    if (!std::isfinite(fps) || fps < 1.0 || fps > 1000.0) fps = 30.0;
    return static_cast<int64_t>(std::llround(1e7 / fps));
}

struct MotionFramePlan {
    MotionQuality quality{};
    MotionFrameState frame{};
    int supersample = 1;        // quality.supersample clamped to {1, 2}
    bool motionActive = false;  // track can change pixels
};

// Quality tier + sub-frame evaluation for one frame. The compositor must be
// initialized (its device type selects the tier).
inline MotionFramePlan PlanMotionFrame(
    const EditTimeline& timeline,
    const SharedFrameCompositor& compositor,
    int64_t frameStart100ns,
    int64_t frameDuration100ns,
    const MotionEvalContext& ctx,
    bool motionEnabled) noexcept
{
    MotionFramePlan plan{};
    plan.quality = ResolveMotionQuality(compositor.IsHardwareAccelerated(), timeline.motion);
    plan.supersample = (plan.quality.supersample == 2) ? 2 : 1;
    plan.frame = EvaluateMotionFrame(
        timeline, frameStart100ns, frameDuration100ns, ctx, plan.quality.maxSubframes);
    plan.motionActive = motionEnabled && plan.frame.motionActive;
    if (!plan.motionActive) {
        plan.frame.subframes.resize(1);
        plan.frame.subframes[0] = MotionViewState{};
        plan.frame.camera = OpeningElementState{};
        plan.frame.poster = PosterElementState{};
    }
    return plan;
}

} // namespace motion_pipeline
} // namespace mortalsc
