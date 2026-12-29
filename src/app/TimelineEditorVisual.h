#pragma once

// ---------------------------------------------------------------------------
// v0.12 visual layers: pure helpers shared by the editor window, the right
// inspector (TimelineEditorVisualUi.h) and the monitor overlay. Everything
// here is stateless so the window keeps owning the selection, the edits and
// the history (the control / helpers only compute).
// ---------------------------------------------------------------------------

#include "TimelineEditorScene.h"

namespace mortalsc::ui
{
    namespace te_visual_ui
    {
        // Does any visual family hold `id`?
        inline bool ClipExists(const EditTimeline& tl, const std::string& id) noexcept
        {
            return tl.visual.FindBlurRegion(id) != nullptr || tl.visual.FindSpotlight(id) != nullptr
                || tl.visual.FindOverlay(id) != nullptr || tl.visual.FindSticker(id) != nullptr;
        }

        // Family of `id` (Blur when unknown; pair with ClipExists).
        inline VisualClipFamily FamilyOf(const EditTimeline& tl, const std::string& id) noexcept
        {
            if (tl.visual.FindSpotlight(id) != nullptr) return VisualClipFamily::Spotlight;
            if (tl.visual.FindOverlay(id) != nullptr) return VisualClipFamily::Overlay;
            if (tl.visual.FindSticker(id) != nullptr) return VisualClipFamily::Sticker;
            return VisualClipFamily::Blur;
        }

        inline VisualClipFamily LaneFamily(VisualLaneFamily lane) noexcept
        {
            return lane == VisualLaneFamily::Privacy ? VisualClipFamily::Blur : VisualClipFamily::Overlay;
        }

        inline int64_t StartOf(const EditTimeline& tl, const std::string& id) noexcept
        {
            if (const BlurRegionClip* b = tl.visual.FindBlurRegion(id)) return b->start100ns;
            if (const SpotlightClip* s = tl.visual.FindSpotlight(id)) return s->start100ns;
            if (const OverlayVideoClip* o = tl.visual.FindOverlay(id)) return o->start100ns;
            if (const StickerClip* k = tl.visual.FindSticker(id)) return k->start100ns;
            return 0;
        }

        inline int TrackOf(const EditTimeline& tl, const std::string& id) noexcept
        {
            if (const BlurRegionClip* b = tl.visual.FindBlurRegion(id)) return b->track;
            if (const SpotlightClip* s = tl.visual.FindSpotlight(id)) return s->track;
            if (const OverlayVideoClip* o = tl.visual.FindOverlay(id)) return o->track;
            if (const StickerClip* k = tl.visual.FindSticker(id)) return k->track;
            return 0;
        }

        inline NormalizedRect2D RectOf(const EditTimeline& tl, const std::string& id) noexcept
        {
            if (const BlurRegionClip* b = tl.visual.FindBlurRegion(id)) return b->rect;
            if (const SpotlightClip* s = tl.visual.FindSpotlight(id)) return s->rect;
            if (const OverlayVideoClip* o = tl.visual.FindOverlay(id)) return o->rect;
            if (const StickerClip* k = tl.visual.FindSticker(id)) return k->rect;
            return NormalizedRect2D{};
        }

        // Only overlays / stickers may follow the motion-warped source.
        inline bool FollowMotionOf(const EditTimeline& tl, const std::string& id) noexcept
        {
            if (const OverlayVideoClip* o = tl.visual.FindOverlay(id)) return o->followMotion;
            if (const StickerClip* k = tl.visual.FindSticker(id)) return k->followMotion;
            return false;
        }

        inline std::wstring FamilyLabel(VisualClipFamily family)
        {
            switch (family)
            {
            case VisualClipFamily::Spotlight: return L"聚光";
            case VisualClipFamily::Overlay: return L"B-Roll 画中画";
            case VisualClipFamily::Sticker: return L"贴纸";
            default: return L"模糊遮罩";
            }
        }

        inline std::vector<std::wstring> AnimationNames()
        {
            return {
                L"无（直接出现）", L"淡入 / 淡出", L"弹出 Pop", L"上滑入", L"下滑入", L"左滑入", L"右滑入",
                L"放大 Zoom In", L"缩小 Zoom Out", L"弹跳 Bounce", L"旋转 Spin", L"翻转 Flip"
            };
        }

        inline std::vector<std::wstring> MaskShapeNames()
        {
            return { L"矩形", L"圆角矩形", L"圆形" };
        }

        inline int MaskShapeIndex(OverlayMaskShape shape) noexcept
        {
            return shape == OverlayMaskShape::Circle ? 2 : (shape == OverlayMaskShape::Rounded ? 1 : 0);
        }

        inline OverlayMaskShape MaskShapeFromIndex(int index) noexcept
        {
            return index == 2 ? OverlayMaskShape::Circle : (index == 1 ? OverlayMaskShape::Rounded : OverlayMaskShape::Rect);
        }

        // -------------------------------------------------------------------
        // Coordinate spaces. Canvas-aligned clips live in canvas-normalized
        // space (0..1 across the output). follow-motion clips are
        // source-normalized: the compositor maps them through the screen card
        // area, so the overlay shows them mapped onto the (un-warped) card.
        // -------------------------------------------------------------------

        inline NormalizedRect2D ScreenArea(const EditTimeline& tl, uint32_t cw, uint32_t ch, uint32_t sw, uint32_t sh) noexcept
        {
            return te_scene::ComputeScreenAreaNorm(tl, cw, ch, sw, sh);
        }

        inline NormalizedRect2D ToCanvasNorm(const NormalizedRect2D& rect, bool sourceSpace, const NormalizedRect2D& screenArea) noexcept
        {
            return sourceSpace ? te_scene::CropRectToCanvasNorm(rect, screenArea) : rect;
        }

        // Inverse of ToCanvasNorm (clamped to the source area).
        inline NormalizedRect2D FromCanvasNorm(const NormalizedRect2D& canvasRect, bool sourceSpace, const NormalizedRect2D& screenArea) noexcept
        {
            if (!sourceSpace) return canvasRect;
            NormalizedRect2D out{};
            out.left = (canvasRect.left - screenArea.left) / (screenArea.width > 1e-9 ? screenArea.width : 1.0);
            out.top = (canvasRect.top - screenArea.top) / (screenArea.height > 1e-9 ? screenArea.height : 1.0);
            out.width = canvasRect.width / (screenArea.width > 1e-9 ? screenArea.width : 1.0);
            out.height = canvasRect.height / (screenArea.height > 1e-9 ? screenArea.height : 1.0);
            return out;
        }

        // -------------------------------------------------------------------
        // Interactive drag: edge / corner handles + move, minimum size, [0, 1]
        // clamp, then canvas snapping (centre / edges + guides from the other
        // clips of the same family in the same space). `dxNorm` / `dyNorm` are
        // in the clip's own space.
        // -------------------------------------------------------------------

        constexpr double kVisualMinNormalizedSize = 0.02;

        struct VisualDragResult
        {
            NormalizedRect2D rect{};
            CanvasSnapResult snap{};
        };

        inline VisualDragResult DragVisualRect(
            const EditTimeline& tl,
            VisualClipFamily family,
            const std::string& id,
            const NormalizedRect2D& original,
            CropDragHandle handle,
            double dxNorm,
            double dyNorm,
            bool sourceSpace,
            bool snapEnabled)
        {
            VisualDragResult out{};
            NormalizedRect2D r = DragCropRect(original, handle, dxNorm, dyNorm, kVisualMinNormalizedSize, kVisualMinNormalizedSize);
            out.snap.rect = r;
            if (snapEnabled && handle != CropDragHandle::None)
            {
                CanvasSnapGuides guides = CollectCanvasSnapGuides(tl, family, id, sourceSpace);
                out.snap = ComputeCanvasSnap(r, guides);
                r = out.snap.rect;
            }
            // Snapping may pull an edge slightly outside the clip space.
            r.left = te::TeClamp(r.left, 0.0, 1.0 - kVisualMinNormalizedSize);
            r.top = te::TeClamp(r.top, 0.0, 1.0 - kVisualMinNormalizedSize);
            r.width = te::TeClamp(r.width, kVisualMinNormalizedSize, 1.0 - r.left);
            r.height = te::TeClamp(r.height, kVisualMinNormalizedSize, 1.0 - r.top);
            out.rect = r;
            return out;
        }

        inline std::wstring PercentText(double v)
        {
            wchar_t buf[32]{};
            swprintf_s(buf, L"%.1f%%", v * 100.0);
            return buf;
        }

        inline std::wstring RectText(const NormalizedRect2D& r)
        {
            return L"X " + PercentText(r.left) + L" \u00B7 Y " + PercentText(r.top) +
                L" \u00B7 W " + PercentText(r.width) + L" \u00B7 H " + PercentText(r.height);
        }

        inline std::wstring SecondsText(double sec)
        {
            wchar_t buf[32]{};
            swprintf_s(buf, L"%.2f s", sec);
            return buf;
        }

        // Default timing for a new clip at `playhead`: to the end of the
        // timeline or 3 s, whichever is shorter (min 0.5 s).
        inline double DefaultDurationSec(int64_t duration100ns, int64_t start100ns) noexcept
        {
            const double remain = te::Te100ToSec(std::max<int64_t>(0, duration100ns - start100ns));
            return std::max(0.5, std::min(3.0, remain > 0.0 ? remain : 3.0));
        }

        // -------------------------------------------------------------------
        // Generic immutable edits on any visual family (selected id -> clip).
        // -------------------------------------------------------------------

        inline NormalizedRect2D ClampUnit(const NormalizedRect2D& r) noexcept
        {
            NormalizedRect2D out{};
            out.left = te::TeClamp(r.left, 0.0, 1.0 - kVisualMinNormalizedSize);
            out.top = te::TeClamp(r.top, 0.0, 1.0 - kVisualMinNormalizedSize);
            out.width = te::TeClamp(r.width, kVisualMinNormalizedSize, 1.0 - out.left);
            out.height = te::TeClamp(r.height, kVisualMinNormalizedSize, 1.0 - out.top);
            return out;
        }

        inline int64_t DurationOf(const EditTimeline& tl, const std::string& id) noexcept
        {
            if (const BlurRegionClip* b = tl.visual.FindBlurRegion(id)) return b->duration100ns;
            if (const SpotlightClip* s = tl.visual.FindSpotlight(id)) return s->duration100ns;
            if (const OverlayVideoClip* o = tl.visual.FindOverlay(id)) return o->duration100ns;
            if (const StickerClip* k = tl.visual.FindSticker(id)) return k->duration100ns;
            return 0;
        }

        // Applies `edit` to the clip `id` of whichever family holds it and
        // normalizes the result (validation + sort). `unchanged` is returned
        // as the input timeline when no family holds `id`.
        template <typename EditT>
        Result<EditTimeline> EditClip(const EditTimeline& tl, const std::string& id, EditT&& edit)
        {
            if (const BlurRegionClip* b = tl.visual.FindBlurRegion(id))
            {
                BlurRegionClip next = *b;
                edit(next);
                return UpdateBlurRegionClip(tl, next);
            }
            if (const SpotlightClip* s = tl.visual.FindSpotlight(id))
            {
                SpotlightClip next = *s;
                edit(next);
                return UpdateSpotlightClip(tl, next);
            }
            if (const OverlayVideoClip* o = tl.visual.FindOverlay(id))
            {
                OverlayVideoClip next = *o;
                edit(next);
                return UpdateOverlayVideoClip(tl, next);
            }
            if (const StickerClip* k = tl.visual.FindSticker(id))
            {
                StickerClip next = *k;
                edit(next);
                return UpdateStickerClip(tl, next);
            }
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "视觉图层中不存在 ID 为 \"" + id + "\" 的片段。");
        }

        inline Result<EditTimeline> WithRect(const EditTimeline& tl, const std::string& id, const NormalizedRect2D& rect)
        {
            const NormalizedRect2D r = ClampUnit(rect);
            return EditClip(tl, id, [r](auto& c) { c.rect = r; });
        }

        inline Result<EditTimeline> WithTiming(const EditTimeline& tl, const std::string& id, int64_t start100ns, int64_t duration100ns)
        {
            return EditClip(tl, id, [start100ns, duration100ns](auto& c)
            {
                c.start100ns = start100ns;
                c.duration100ns = duration100ns;
            });
        }

        inline Result<EditTimeline> WithTrack(const EditTimeline& tl, const std::string& id, int track)
        {
            const int t = static_cast<int>(te::TeClamp(static_cast<double>(track), 0.0, static_cast<double>(kVisualMaxTracks - 1)));
            return EditClip(tl, id, [t](auto& c) { c.track = t; });
        }

        // -1 keeps the current fade.
        inline Result<EditTimeline> WithFade(const EditTimeline& tl, const std::string& id, int64_t fadeIn100ns, int64_t fadeOut100ns)
        {
            return EditClip(tl, id, [fadeIn100ns, fadeOut100ns](auto& c)
            {
                if (fadeIn100ns >= 0) c.fadeIn100ns = fadeIn100ns;
                if (fadeOut100ns >= 0) c.fadeOut100ns = fadeOut100ns;
            });
        }
    } // namespace te_visual_ui
} // namespace mortalsc::ui
