#pragma once

#include "mortalsc/types.h"

#include <cstdint>
#include <vector>

namespace mortalsc {

enum class SelectionAspectRatio {
    Free = 0,
    Ratio16x9 = 1,
    Ratio9x16 = 2,
    Ratio4x3 = 3,
    Ratio1x1 = 4
};

enum class SelectionHandle {
    None = 0,
    Left,
    Right,
    Top,
    Bottom,
    TopLeft,
    TopRight,
    BottomLeft,
    BottomRight,
    Move
};

bool IsResizeHandle(SelectionHandle handle) noexcept;
bool IsCornerHandle(SelectionHandle handle) noexcept;

// Locks a selection to the given aspect ratio, keeping it centered in its original
// rectangle, clamped inside bounds, with even >= 2 width/height and exact integer ratio.
RegionRect FitSelectionToAspect(
    const RegionRect& rect,
    SelectionAspectRatio aspect,
    const RegionRect& bounds,
    int32_t minSize = 16) noexcept;

// Moves the whole selection by (dx, dy), clamping it inside bounds without resizing.
RegionRect MoveSelection(
    const RegionRect& original,
    int32_t dx,
    int32_t dy,
    const RegionRect& bounds) noexcept;

// Keyboard nudge: shifts selection by (dx, dy) pixels, clamped inside bounds.
RegionRect NudgeSelection(
    const RegionRect& current,
    int32_t dx,
    int32_t dy,
    const RegionRect& bounds) noexcept;

// Computes effective bounds for resizing/moving an existing selection from monitor
// work areas that intersect it (union bounding box, clamped to fallbackBounds).
// Single-monitor selections keep that monitor's work area (taskbar excluded), while
// cross-monitor selections span all intersecting work areas instead of only the center monitor.
RegionRect UnionIntersectingWorkAreas(
    const RegionRect& selection,
    const std::vector<RegionRect>& monitorWorkAreas,
    const RegionRect& fallbackBounds) noexcept;

// Drags one of the 8 resize handles (or Move) by pointer delta (dx, dy) relative to drag start.
// Respects aspect ratio lock, monitor/work-area bounds, minimum size and even width/height alignment.
RegionRect DragSelectionHandle(
    const RegionRect& original,
    SelectionHandle handle,
    int32_t dx,
    int32_t dy,
    SelectionAspectRatio aspect,
    const RegionRect& bounds,
    int32_t minSize = 16) noexcept;

// Hit-tests a point against the 8 resize handles, interior move area, or outside (None).
SelectionHandle HitTestSelectionHandle(
    const RegionRect& rect,
    int32_t x,
    int32_t y,
    int32_t handleRadius = 8,
    int32_t edgeTolerance = 4) noexcept;

} // namespace mortalsc
