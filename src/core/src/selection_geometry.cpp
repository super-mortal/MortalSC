#include "mortalsc/selection_geometry.h"

#include <algorithm>
#include <cstdlib>

namespace mortalsc {

namespace {

struct AspectGrid {
    int32_t baseWidth = 2;   // width for k = 1, always even
    int32_t baseHeight = 2;  // height for k = 1, always even
};

AspectGrid AspectGridFor(SelectionAspectRatio aspect) noexcept {
    switch (aspect) {
        case SelectionAspectRatio::Ratio16x9: return AspectGrid{32, 18};
        case SelectionAspectRatio::Ratio9x16: return AspectGrid{18, 32};
        case SelectionAspectRatio::Ratio4x3:  return AspectGrid{8, 6};
        case SelectionAspectRatio::Ratio1x1:  return AspectGrid{2, 2};
        case SelectionAspectRatio::Free:
        default:
            return AspectGrid{2, 2};
    }
}

int32_t EvenFloor(int32_t value) noexcept {
    return value & ~1;
}

int32_t EvenCeil(int32_t value) noexcept {
    return (value + 1) & ~1;
}

int32_t ClampInt(int32_t v, int32_t lo, int32_t hi) noexcept {
    if (hi < lo) {
        return lo;
    }
    return std::clamp(v, lo, hi);
}

// Constrains an arbitrary rectangle into bounds with even >= minDim width/height.
RegionRect ConstrainEven(const RegionRect& rect, const RegionRect& bounds, int32_t minSize) noexcept {
    const int32_t boundsW = std::max(0, bounds.width);
    const int32_t boundsH = std::max(0, bounds.height);
    if (boundsW < 2 || boundsH < 2) {
        return RegionRect{bounds.x, bounds.y, 0, 0};
    }
    int32_t minDim = std::max(2, EvenCeil(std::max(2, minSize)));
    const int32_t maxW = EvenFloor(boundsW);
    const int32_t maxH = EvenFloor(boundsH);
    if (minDim > maxW) minDim = std::max(2, maxW);
    if (minDim > maxH) minDim = std::min(minDim, std::max(2, maxH));

    int32_t w = EvenFloor(std::max(rect.width, 2));
    int32_t h = EvenFloor(std::max(rect.height, 2));
    w = ClampInt(w, minDim, maxW);
    h = ClampInt(h, minDim, maxH);

    const int32_t x = ClampInt(rect.x, bounds.x, bounds.x + boundsW - w);
    const int32_t y = ClampInt(rect.y, bounds.y, bounds.y + boundsH - h);
    return RegionRect{x, y, w, h};
}

bool HandleHasLeft(SelectionHandle h) noexcept {
    return h == SelectionHandle::Left || h == SelectionHandle::TopLeft || h == SelectionHandle::BottomLeft;
}
bool HandleHasRight(SelectionHandle h) noexcept {
    return h == SelectionHandle::Right || h == SelectionHandle::TopRight || h == SelectionHandle::BottomRight;
}
bool HandleHasTop(SelectionHandle h) noexcept {
    return h == SelectionHandle::Top || h == SelectionHandle::TopLeft || h == SelectionHandle::TopRight;
}
bool HandleHasBottom(SelectionHandle h) noexcept {
    return h == SelectionHandle::Bottom || h == SelectionHandle::BottomLeft || h == SelectionHandle::BottomRight;
}

RegionRect DragFree(
    const RegionRect& original,
    SelectionHandle handle,
    int32_t dx,
    int32_t dy,
    const RegionRect& bounds,
    int32_t minSize) noexcept
{
    int32_t minDim = std::max(2, EvenCeil(std::max(2, minSize)));
    const int32_t boundsW = EvenFloor(std::max(0, bounds.width));
    const int32_t boundsH = EvenFloor(std::max(0, bounds.height));
    if (boundsW < 2 || boundsH < 2) {
        return RegionRect{bounds.x, bounds.y, 0, 0};
    }
    if (minDim > boundsW) minDim = boundsW;
    if (minDim > boundsH) minDim = boundsH;

    const RegionRect base = ConstrainEven(original, bounds, minDim);
    const int32_t bL = bounds.x;
    const int32_t bT = bounds.y;
    const int32_t bR = bounds.x + bounds.width;
    const int32_t bB = bounds.y + bounds.height;

    int32_t left = base.x;
    int32_t top = base.y;
    int32_t right = base.x + base.width;
    int32_t bottom = base.y + base.height;

    const bool moveLeft = HandleHasLeft(handle);
    const bool moveRight = HandleHasRight(handle);
    const bool moveTop = HandleHasTop(handle);
    const bool moveBottom = HandleHasBottom(handle);

    if (moveLeft) {
        left = ClampInt(base.x + dx, bL, std::max(bL, right - minDim));
    } else if (moveRight) {
        right = ClampInt(base.x + base.width + dx, std::min(bR, left + minDim), bR);
    }
    if (moveTop) {
        top = ClampInt(base.y + dy, bT, std::max(bT, bottom - minDim));
    } else if (moveBottom) {
        bottom = ClampInt(base.y + base.height + dy, std::min(bB, top + minDim), bB);
    }

    int32_t w = EvenFloor(right - left);
    int32_t h = EvenFloor(bottom - top);
    if (w < minDim) w = minDim;
    if (h < minDim) h = minDim;
    if (moveLeft) left = right - w;
    else right = left + w;
    if (moveTop) top = bottom - h;
    else bottom = top + h;

    // Final clamp in case rounding pushed an edge outside.
    left = ClampInt(left, bL, std::max(bL, bR - w));
    top = ClampInt(top, bT, std::max(bT, bB - h));
    return RegionRect{left, top, w, h};
}

RegionRect DragAspect(
    const RegionRect& original,
    SelectionHandle handle,
    int32_t dx,
    int32_t dy,
    SelectionAspectRatio aspect,
    const RegionRect& bounds,
    int32_t minSize) noexcept
{
    const AspectGrid grid = AspectGridFor(aspect);
    const int32_t bw = grid.baseWidth;
    const int32_t bh = grid.baseHeight;
    const int32_t bL = bounds.x;
    const int32_t bT = bounds.y;
    const int32_t bR = bounds.x + bounds.width;
    const int32_t bB = bounds.y + bounds.height;
    if (bounds.width < bw || bounds.height < bh) {
        return ConstrainEven(original, bounds, minSize);
    }

    const bool hasLeft = HandleHasLeft(handle);
    const bool hasRight = HandleHasRight(handle);
    const bool hasTop = HandleHasTop(handle);
    const bool hasBottom = HandleHasBottom(handle);

    const bool horizontalActive = hasLeft || hasRight;
    const bool verticalActive = hasTop || hasBottom;

    // Anchors are fixed edges (corners) or center lines (single-edge handles).
    int32_t anchorX = original.x;
    if (hasLeft) anchorX = original.x + original.width;
    const int32_t anchorXC = original.x + original.width / 2;
    int32_t anchorY = original.y;
    if (hasTop) anchorY = original.y + original.height;
    const int32_t anchorYC = original.y + original.height / 2;

    const int32_t rawW = hasLeft ? (original.width - dx) : (original.width + dx);
    const int32_t rawH = hasTop ? (original.height - dy) : (original.height + dy);

    auto floorDiv = [](int32_t num, int32_t den) -> int32_t {
        if (den <= 0) return 0;
        if (num >= 0) return num / den;
        return -(((-num) + den - 1) / den);
    };

    int32_t candidateK = 0;
    if (horizontalActive && verticalActive) {
        const int32_t kW = floorDiv(rawW, bw);
        const int32_t kH = floorDiv(rawH, bh);
        const double deltaW = static_cast<double>(rawW - original.width) / static_cast<double>(bw);
        const double deltaH = static_cast<double>(rawH - original.height) / static_cast<double>(bh);
        candidateK = (std::abs(deltaW) >= std::abs(deltaH)) ? kW : kH;
    } else if (horizontalActive) {
        candidateK = floorDiv(rawW, bw);
    } else if (verticalActive) {
        candidateK = floorDiv(rawH, bh);
    }

    // Maximum k allowed by bounds given anchor placement / centering.
    int32_t maxK = 0x3FFFFFFF;
    if (horizontalActive) {
        if (hasLeft) {
            maxK = std::min(maxK, (anchorX - bL) / bw);
        } else {
            maxK = std::min(maxK, (bR - anchorX) / bw);
        }
    } else {
        const int32_t maxW = 2 * std::min(anchorXC - bL, bR - anchorXC);
        maxK = std::min(maxK, maxW / bw);
    }
    if (verticalActive) {
        if (hasTop) {
            maxK = std::min(maxK, (anchorY - bT) / bh);
        } else {
            maxK = std::min(maxK, (bB - anchorY) / bh);
        }
    } else {
        const int32_t maxH = 2 * std::min(anchorYC - bT, bB - anchorYC);
        maxK = std::min(maxK, maxH / bh);
    }

    if (maxK < 1) {
        return ConstrainEven(original, bounds, minSize);
    }

    const int32_t minSide = std::min(bw, bh);
    const int32_t requestedMin = std::max(2, minSize);
    const int32_t minK = std::max(1, (requestedMin + minSide - 1) / minSide);
    const int32_t effectiveMinK = std::min(minK, maxK);
    const int32_t k = ClampInt(candidateK, effectiveMinK, maxK);

    const int32_t w = bw * k;
    const int32_t h = bh * k;
    int32_t x = 0;
    int32_t y = 0;
    if (hasLeft) x = anchorX - w;
    else if (hasRight) x = anchorX;
    else x = anchorXC - w / 2;

    if (hasTop) y = anchorY - h;
    else if (hasBottom) y = anchorY;
    else y = anchorYC - h / 2;

    x = ClampInt(x, bL, std::max(bL, bR - w));
    y = ClampInt(y, bT, std::max(bT, bB - h));
    return RegionRect{x, y, w, h};
}

} // namespace

bool IsResizeHandle(SelectionHandle handle) noexcept {
    return handle != SelectionHandle::None && handle != SelectionHandle::Move;
}

bool IsCornerHandle(SelectionHandle handle) noexcept {
    return handle == SelectionHandle::TopLeft || handle == SelectionHandle::TopRight ||
           handle == SelectionHandle::BottomLeft || handle == SelectionHandle::BottomRight;
}

RegionRect FitSelectionToAspect(
    const RegionRect& rect,
    SelectionAspectRatio aspect,
    const RegionRect& bounds,
    int32_t minSize) noexcept
{
    if (aspect == SelectionAspectRatio::Free) {
        return ConstrainEven(rect, bounds, minSize);
    }
    const AspectGrid grid = AspectGridFor(aspect);
    const int32_t bw = grid.baseWidth;
    const int32_t bh = grid.baseHeight;
    if (bounds.width < bw || bounds.height < bh) {
        return ConstrainEven(rect, bounds, minSize);
    }

    const int32_t maxK = std::min(bounds.width / bw, bounds.height / bh);
    if (maxK < 1) {
        return ConstrainEven(rect, bounds, minSize);
    }
    const int32_t minSide = std::min(bw, bh);
    const int32_t requestedMin = std::max(2, minSize);
    const int32_t minK = std::max(1, (requestedMin + minSide - 1) / minSide);
    const int32_t effectiveMinK = std::min(minK, maxK);

    int32_t k = std::min(rect.width / bw, rect.height / bh);
    if (k < effectiveMinK) {
        k = effectiveMinK;
    }
    k = ClampInt(k, effectiveMinK, maxK);

    const int32_t w = bw * k;
    const int32_t h = bh * k;
    const int32_t cx = rect.x + rect.width / 2;
    const int32_t cy = rect.y + rect.height / 2;
    int32_t x = cx - w / 2;
    int32_t y = cy - h / 2;
    x = ClampInt(x, bounds.x, bounds.x + bounds.width - w);
    y = ClampInt(y, bounds.y, bounds.y + bounds.height - h);
    return RegionRect{x, y, w, h};
}

RegionRect MoveSelection(
    const RegionRect& original,
    int32_t dx,
    int32_t dy,
    const RegionRect& bounds) noexcept
{
    if (bounds.width < 2 || bounds.height < 2) {
        return RegionRect{bounds.x, bounds.y, 0, 0};
    }
    const RegionRect base = ConstrainEven(original, bounds, 2);
    const int32_t x = ClampInt(base.x + dx, bounds.x, bounds.x + bounds.width - base.width);
    const int32_t y = ClampInt(base.y + dy, bounds.y, bounds.y + bounds.height - base.height);
    return RegionRect{x, y, base.width, base.height};
}

RegionRect NudgeSelection(
    const RegionRect& current,
    int32_t dx,
    int32_t dy,
    const RegionRect& bounds) noexcept
{
    return MoveSelection(current, dx, dy, bounds);
}

RegionRect UnionIntersectingWorkAreas(
    const RegionRect& selection,
    const std::vector<RegionRect>& monitorWorkAreas,
    const RegionRect& fallbackBounds) noexcept
{
    if (selection.width <= 0 || selection.height <= 0) {
        return fallbackBounds;
    }
    const int32_t selLeft = selection.x;
    const int32_t selTop = selection.y;
    const int32_t selRight = selection.x + selection.width;
    const int32_t selBottom = selection.y + selection.height;

    bool any = false;
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;
    for (const auto& area : monitorWorkAreas) {
        if (area.width <= 0 || area.height <= 0) {
            continue;
        }
        const int32_t areaLeft = area.x;
        const int32_t areaTop = area.y;
        const int32_t areaRight = area.x + area.width;
        const int32_t areaBottom = area.y + area.height;
        if (selRight <= areaLeft || selLeft >= areaRight ||
            selBottom <= areaTop || selTop >= areaBottom) {
            continue;
        }
        if (!any) {
            left = areaLeft;
            top = areaTop;
            right = areaRight;
            bottom = areaBottom;
            any = true;
        } else {
            left = std::min(left, areaLeft);
            top = std::min(top, areaTop);
            right = std::max(right, areaRight);
            bottom = std::max(bottom, areaBottom);
        }
    }
    if (!any) {
        return fallbackBounds;
    }
    if (fallbackBounds.width > 0 && fallbackBounds.height > 0) {
        left = std::max(left, fallbackBounds.x);
        top = std::max(top, fallbackBounds.y);
        right = std::min(right, fallbackBounds.x + fallbackBounds.width);
        bottom = std::min(bottom, fallbackBounds.y + fallbackBounds.height);
    }
    if (right - left < 2 || bottom - top < 2) {
        return fallbackBounds;
    }
    return RegionRect{left, top, right - left, bottom - top};
}

RegionRect DragSelectionHandle(
    const RegionRect& original,
    SelectionHandle handle,
    int32_t dx,
    int32_t dy,
    SelectionAspectRatio aspect,
    const RegionRect& bounds,
    int32_t minSize) noexcept
{
    if (handle == SelectionHandle::None) {
        return original;
    }
    if (handle == SelectionHandle::Move) {
        return MoveSelection(original, dx, dy, bounds);
    }
    if (aspect != SelectionAspectRatio::Free) {
        return DragAspect(original, handle, dx, dy, aspect, bounds, minSize);
    }
    return DragFree(original, handle, dx, dy, bounds, minSize);
}

SelectionHandle HitTestSelectionHandle(
    const RegionRect& rect,
    int32_t x,
    int32_t y,
    int32_t handleRadius,
    int32_t edgeTolerance) noexcept
{
    if (rect.width < 2 || rect.height < 2) {
        return SelectionHandle::None;
    }
    const int32_t r = std::max(2, handleRadius);
    const int32_t left = rect.x;
    const int32_t top = rect.y;
    const int32_t right = rect.x + rect.width;
    const int32_t bottom = rect.y + rect.height;

    const bool nearLeft = std::abs(x - left) <= r;
    const bool nearRight = std::abs(x - right) <= r;
    const bool nearTop = std::abs(y - top) <= r;
    const bool nearBottom = std::abs(y - bottom) <= r;
    const bool inX = x >= left && x <= right;
    const bool inY = y >= top && y <= bottom;
    const int32_t tol = std::max(1, edgeTolerance);
    const bool onLeftEdge = std::abs(x - left) <= tol;
    const bool onRightEdge = std::abs(x - right) <= tol;
    const bool onTopEdge = std::abs(y - top) <= tol;
    const bool onBottomEdge = std::abs(y - bottom) <= tol;

    // Corners accept pointer positions slightly outside the selection so the
    // centered handle dots are easy to grab from any direction.
    if (nearLeft && nearTop) return SelectionHandle::TopLeft;
    if (nearRight && nearTop) return SelectionHandle::TopRight;
    if (nearLeft && nearBottom) return SelectionHandle::BottomLeft;
    if (nearRight && nearBottom) return SelectionHandle::BottomRight;

    if (x >= left - tol && x <= right + tol && onTopEdge) return SelectionHandle::Top;
    if (x >= left - tol && x <= right + tol && onBottomEdge) return SelectionHandle::Bottom;
    if (y >= top - tol && y <= bottom + tol && onLeftEdge) return SelectionHandle::Left;
    if (y >= top - tol && y <= bottom + tol && onRightEdge) return SelectionHandle::Right;

    if (x > left && x < right && y > top && y < bottom) {
        return SelectionHandle::Move;
    }
    return SelectionHandle::None;
}

} // namespace mortalsc
