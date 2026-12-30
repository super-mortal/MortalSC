#pragma once

// ---------------------------------------------------------------------------
// v0.10 视觉场景 (canvas / crop / background / card / mockup / camera post /
// lightweight beauty / camera motion clips / scene presets) editor helpers.
//
// Header-only so MortalSC.vcxproj remains unchanged; compiled into
// MainWindow.xaml.cpp via TimelineEditorWindow.h. All geometry helpers work in
// normalized canvas coordinates mapped onto the laid-out monitor frame DIPs so
// fluent (low-res) and native (full-res) previews produce identical overlay
// coordinates without mixing source pixels and canvas pixels.
// ---------------------------------------------------------------------------

#include "TimelineEditorCommon.h"
#include "TimelineEditorMotion.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace mortalsc::ui::te_scene
{
    using te::kTeSec;
    using te::TeClamp;
    using te::wf::Rect;

    inline constexpr double kDefaultCameraMotionDurationSec = 2.0;

    // -----------------------------------------------------------------------
    // Localized labels & combo mappings
    // -----------------------------------------------------------------------

    inline std::wstring AspectPresetLabel(CanvasAspectPreset preset)
    {
        switch (preset)
        {
        case CanvasAspectPreset::Adaptive: return TrSource(L"自适应源比例");
        case CanvasAspectPreset::Ratio16x9: return TrSource(L"16:9 横屏");
        case CanvasAspectPreset::Ratio9x16: return TrSource(L"9:16 竖屏");
        case CanvasAspectPreset::Ratio4x3: return TrSource(L"4:3 传统");
        case CanvasAspectPreset::Ratio3x4: return TrSource(L"3:4 竖版");
        case CanvasAspectPreset::Ratio1x1: return TrSource(L"1:1 方形");
        case CanvasAspectPreset::Ratio239x100: return TrSource(L"2.39:1 宽银幕");
        case CanvasAspectPreset::Ratio100x239: return TrSource(L"1:2.39 竖银幕");
        case CanvasAspectPreset::Custom: return TrSource(L"自定义宽高");
        }
        return TrSource(L"自适应源比例");
    }

    inline int AspectPresetToIndex(CanvasAspectPreset p) noexcept
    {
        return static_cast<int>(p);
    }

    inline CanvasAspectPreset AspectPresetFromIndex(int index) noexcept
    {
        if (index < 0 || index > static_cast<int>(CanvasAspectPreset::Custom))
        {
            return CanvasAspectPreset::Adaptive;
        }
        return static_cast<CanvasAspectPreset>(index);
    }

    // Unified UI background mode selector (14 entries):
    // 0: Off
    // 1: SolidColor
    // 2: LinearGradient
    // 3..7: Patterns (LightGrid, DarkGrid, LightDots, DarkDots, IsometricGrid)
    // 8..10: Dynamic shaders (FlowingGrid, FlowingDots, FluidGradient)
    // 11: ImageFile
    // 12: LoopVideo
    // 13: WindowsWallpaper
    inline int BackgroundToUiIndex(bool enabled, const CanvasBackgroundConfig& bg) noexcept
    {
        if (!enabled) return 0;
        switch (bg.kind)
        {
        case BackgroundKind::SolidColor: return 1;
        case BackgroundKind::LinearGradient: return 2;
        case BackgroundKind::Pattern:
            switch (bg.pattern.type)
            {
            case BackgroundPatternType::LightGrid: return 3;
            case BackgroundPatternType::DarkGrid: return 4;
            case BackgroundPatternType::LightDots: return 5;
            case BackgroundPatternType::DarkDots: return 6;
            case BackgroundPatternType::IsometricGrid: return 7;
            }
            return 4;
        case BackgroundKind::DynamicShader:
            switch (bg.dynamic.type)
            {
            case DynamicBackgroundType::FlowingGrid: return 8;
            case DynamicBackgroundType::FlowingDots: return 9;
            case DynamicBackgroundType::FluidGradient: return 10;
            }
            return 10;
        case BackgroundKind::ImageFile: return 11;
        case BackgroundKind::LoopVideo: return 12;
        case BackgroundKind::WindowsWallpaper: return 13;
        }
        return 0;
    }

    inline void ApplyUiIndexToBackground(int idx, bool& enabled, CanvasBackgroundConfig& bg) noexcept
    {
        if (idx <= 0)
        {
            enabled = false;
            return;
        }
        enabled = true;
        switch (idx)
        {
        case 1: bg.kind = BackgroundKind::SolidColor; break;
        case 2: bg.kind = BackgroundKind::LinearGradient; break;
        case 3: bg.kind = BackgroundKind::Pattern; bg.pattern.type = BackgroundPatternType::LightGrid; break;
        case 4: bg.kind = BackgroundKind::Pattern; bg.pattern.type = BackgroundPatternType::DarkGrid; break;
        case 5: bg.kind = BackgroundKind::Pattern; bg.pattern.type = BackgroundPatternType::LightDots; break;
        case 6: bg.kind = BackgroundKind::Pattern; bg.pattern.type = BackgroundPatternType::DarkDots; break;
        case 7: bg.kind = BackgroundKind::Pattern; bg.pattern.type = BackgroundPatternType::IsometricGrid; break;
        case 8: bg.kind = BackgroundKind::DynamicShader; bg.dynamic.type = DynamicBackgroundType::FlowingGrid; break;
        case 9: bg.kind = BackgroundKind::DynamicShader; bg.dynamic.type = DynamicBackgroundType::FlowingDots; break;
        case 10: bg.kind = BackgroundKind::DynamicShader; bg.dynamic.type = DynamicBackgroundType::FluidGradient; break;
        case 11: bg.kind = BackgroundKind::ImageFile; break;
        case 12: bg.kind = BackgroundKind::LoopVideo; break;
        case 13: bg.kind = BackgroundKind::WindowsWallpaper; break;
        default: enabled = false; break;
        }
    }

    inline std::wstring MockupPresetLabel(MockupPreset p)
    {
        switch (p)
        {
        case MockupPreset::None: return TrSource(L"无边框");
        case MockupPreset::DesktopWindowLight: return TrSource(L"现代桌面窗口（浅色）");
        case MockupPreset::DesktopWindowDark: return TrSource(L"现代桌面窗口（深色）");
        case MockupPreset::BrowserLight: return TrSource(L"现代浏览器（浅色）");
        case MockupPreset::BrowserDark: return TrSource(L"现代浏览器（深色）");
        case MockupPreset::PhoneAuto: return TrSource(L"自适应手机外框");
        case MockupPreset::TabletAuto: return TrSource(L"自适应平板外框");
        }
        return TrSource(L"无边框");
    }

    inline std::wstring CameraShapeLabel(CameraShapePreset s)
    {
        switch (s)
        {
        case CameraShapePreset::RoundedSquare: return TrSource(L"圆角方形");
        case CameraShapePreset::Landscape: return TrSource(L"横向 16:9");
        case CameraShapePreset::Portrait: return TrSource(L"纵向 9:16");
        case CameraShapePreset::Original: return TrSource(L"原始比例");
        case CameraShapePreset::Circle: return TrSource(L"圆形");
        case CameraShapePreset::FullScreen: return TrSource(L"全屏口播");
        }
        return TrSource(L"圆角方形");
    }

    inline std::wstring CameraMotionClipLabel(const CameraMotionClip& c)
    {
        wchar_t buf[48]{};
        swprintf_s(buf, L"%.1fs", te_motion::ToSec(c.duration100ns));
        if (!c.label.empty())
        {
            return mortalsc::Utf8ToWide(c.label) + L" " + buf;
        }
        return std::wstring(CameraShapeLabel(c.targetLayout.shape)) + L" " + buf;
    }

    // -----------------------------------------------------------------------
    // CameraMotionClip timeline helpers
    // -----------------------------------------------------------------------

    inline const CameraMotionClip* FindCameraMotion(const EditTimeline& tl, const std::string& id) noexcept
    {
        return tl.scene.FindCameraMotion(id);
    }

    inline std::string NextCameraMotionId(const EditTimeline& tl)
    {
        for (int n = 1; n < 10000; ++n)
        {
            const std::string cand = "cammotion-" + std::to_string(n);
            bool used = false;
            for (const auto& c : tl.scene.cameraMotions)
            {
                if (c.id == cand) { used = true; break; }
            }
            if (!used) return cand;
        }
        return "cammotion-extra";
    }

    // Finds the first non-overlapping slot >= anchor100ns of length dur100ns.
    inline Result<EditTimeline> AddCameraMotionAtNextFreeSlot(
        const EditTimeline& tl,
        int64_t anchor100ns,
        int64_t dur100ns,
        CameraShapePreset targetShape,
        std::string* outId = nullptr)
    {
        const int64_t total = tl.Duration100ns();
        if (total < kCameraMotionMinDuration100ns)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("时间线为空，无法新建摄像头运镜段。"));
        }
        int64_t dur = std::clamp<int64_t>(dur100ns, kCameraMotionMinDuration100ns, total);
        int64_t pos = std::clamp<int64_t>(anchor100ns, 0, total - dur);
        auto overlaps = [&](int64_t s, int64_t e) -> const CameraMotionClip*
        {
            for (const auto& cm : tl.scene.cameraMotions)
            {
                if (s < cm.End100ns() && e > cm.start100ns) return &cm;
            }
            return nullptr;
        };
        while (const CameraMotionClip* hit = overlaps(pos, pos + dur))
        {
            pos = hit->End100ns();
            if (pos >= total)
            {
                return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("摄像头轨道尾部没有可用空位。"));
            }
            if (pos + dur > total)
            {
                dur = total - pos;
                if (dur < kCameraMotionMinDuration100ns)
                {
                    return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("摄像头轨道剩余空间过短。"));
                }
            }
        }
        CameraMotionClip cm{};
        cm.id = NextCameraMotionId(tl);
        cm.start100ns = pos;
        cm.duration100ns = dur;
        cm.transitionIn100ns = std::min<int64_t>(kCameraMotionDefaultTransition100ns, dur / 3);
        cm.transitionOut100ns = std::min<int64_t>(kCameraMotionDefaultTransition100ns, dur / 3);
        cm.targetLayout = tl.scene.cameraPost;
        cm.targetLayout.shape = targetShape;
        if (targetShape == CameraShapePreset::Circle)
        {
            cm.targetLayout.cornerRadiusRatio = 0.5;
        }
        else if (targetShape == CameraShapePreset::FullScreen)
        {
            cm.targetLayout.cornerRadiusRatio = 0.0;
        }
        if (outId) *outId = cm.id;
        return AddCameraMotionClip(tl, std::move(cm));
    }

    inline Result<EditTimeline> SetCameraMotionTiming(
        const EditTimeline& tl,
        const std::string& id,
        int64_t start100ns,
        int64_t duration100ns)
    {
        const CameraMotionClip* existing = FindCameraMotion(tl, id);
        if (!existing)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("未找到摄像头运镜片段。"));
        }
        const int64_t total = tl.Duration100ns();
        if (duration100ns < kCameraMotionMinDuration100ns || start100ns < 0 || start100ns + duration100ns > total)
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("摄像头运镜片段时机超出时间线范围。"));
        }
        EditTimeline next = tl;
        for (auto& cm : next.scene.cameraMotions)
        {
            if (cm.id == id)
            {
                cm.start100ns = start100ns;
                cm.duration100ns = duration100ns;
                break;
            }
        }
        return NormalizeEditTimeline(std::move(next));
    }

    inline Result<EditTimeline> UpdateCameraMotionClip(
        const EditTimeline& tl,
        const CameraMotionClip& updated)
    {
        if (!FindCameraMotion(tl, updated.id))
        {
            return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, TrS("未找到摄像头运镜片段。"));
        }
        EditTimeline next = tl;
        for (auto& cm : next.scene.cameraMotions)
        {
            if (cm.id == updated.id)
            {
                cm = updated;
                break;
            }
        }
        return NormalizeEditTimeline(std::move(next));
    }

    // -----------------------------------------------------------------------
    // Monitor overlay geometry (canvas-normalized -> monitor frame DIPs)
    //
    // Because the monitor frame is sized strictly to the fitted canvas aspect
    // ratio (`m_monitorFrameW x m_monitorFrameH`), normalized canvas
    // coordinates [0, 1] map linearly to [0, boardW] x [0, boardH] identically
    // under both fluent (low-res) and native (full-res) preview resolutions.
    // -----------------------------------------------------------------------

    struct OverlayRectDip
    {
        bool valid = false;
        double left = 0.0;
        double top = 0.0;
        double width = 0.0;
        double height = 0.0;
        double Right() const noexcept { return left + width; }
        double Bottom() const noexcept { return top + height; }
    };

    inline OverlayRectDip NormToBoardDip(const NormalizedRect2D& norm, double boardW, double boardH) noexcept
    {
        OverlayRectDip r{};
        if (!(boardW > 1.0) || !(boardH > 1.0)) return r;
        r.valid = true;
        r.left = norm.left * boardW;
        r.top = norm.top * boardH;
        r.width = norm.width * boardW;
        r.height = norm.height * boardH;
        return r;
    }

    // Evaluates the normalized canvas bounding box of the card/screen area
    // (used as the reference region for the interactive lossless crop frame).
    inline NormalizedRect2D ComputeScreenAreaNorm(
        const EditTimeline& tl,
        uint32_t canvasW,
        uint32_t canvasH,
        uint32_t srcW,
        uint32_t srcH) noexcept
    {
        if (canvasW < 2u || canvasH < 2u) return NormalizedRect2D{ 0.0, 0.0, 1.0, 1.0 };
        const uint32_t sw = srcW >= 2u ? srcW : canvasW;
        const uint32_t sh = srcH >= 2u ? srcH : canvasH;
        const double aspect = static_cast<double>(sw) / static_cast<double>(sh);
        const EvaluatedCardGeometry cg = EvaluateCardLayout(
            canvasW, canvasH, aspect, tl.scene.card);
        if (cg.cardRectNorm.width <= 1e-6 || cg.cardRectNorm.height <= 1e-6)
        {
            return NormalizedRect2D{ 0.0, 0.0, 1.0, 1.0 };
        }
        return cg.cardRectNorm;
    }

    // Maps the active crop rect into canvas-normalized space (inside the
    // canvas board) so the crop overlay box always sits strictly inside the
    // canvas frame in both fluent and native preview.
    inline NormalizedRect2D CropRectToCanvasNorm(
        const NormalizedRect2D& cropRect,
        const NormalizedRect2D& screenAreaNorm) noexcept
    {
        NormalizedRect2D out{};
        out.left = screenAreaNorm.left + cropRect.left * screenAreaNorm.width;
        out.top = screenAreaNorm.top + cropRect.top * screenAreaNorm.height;
        out.width = cropRect.width * screenAreaNorm.width;
        out.height = cropRect.height * screenAreaNorm.height;
        return out;
    }

    inline CropDragHandle HitTestCropHandle(
        double px,
        double py,
        const OverlayRectDip& box,
        double handleRadius = 10.0) noexcept
    {
        if (!box.valid) return CropDragHandle::None;
        const double l = box.left;
        const double t = box.top;
        const double r = box.Right();
        const double b = box.Bottom();
        const double mx = (l + r) * 0.5;
        const double my = (t + b) * 0.5;
        auto nearPt = [&](double hx, double hy) {
            return std::abs(px - hx) <= handleRadius && std::abs(py - hy) <= handleRadius;
        };
        if (nearPt(l, t)) return CropDragHandle::TopLeft;
        if (nearPt(r, t)) return CropDragHandle::TopRight;
        if (nearPt(l, b)) return CropDragHandle::BottomLeft;
        if (nearPt(r, b)) return CropDragHandle::BottomRight;
        if (nearPt(mx, t)) return CropDragHandle::Top;
        if (nearPt(mx, b)) return CropDragHandle::Bottom;
        if (nearPt(l, my)) return CropDragHandle::Left;
        if (nearPt(r, my)) return CropDragHandle::Right;
        if (px >= l && px <= r && py >= t && py <= b) return CropDragHandle::Move;
        return CropDragHandle::None;
    }

    // -----------------------------------------------------------------------
    // Export H.264 4096px auto-clamp notice
    // -----------------------------------------------------------------------

    inline std::wstring FormatCodecClampNotice(const TimelineExportEstimate& est)
    {
        if (!est.clampedForCodec) return {};
        return TrSource(L"H.264 分辨率自动收敛：原画布 ") +
            std::to_wstring(est.rawCanvasWidth) + L"\u00D7" + std::to_wstring(est.rawCanvasHeight) +
            TrSource(L" 超出 4096px 上限，已等比收敛为偶数尺寸 ") +
            std::to_wstring(est.width) + L"\u00D7" + std::to_wstring(est.height) +
            TrSource(L"（切换至 HEVC 编码可保留原生超高分辨率）。");
    }

    // -----------------------------------------------------------------------
    // Scene preset default helper (isolated directory friendly)
    // -----------------------------------------------------------------------

    inline ErrorInfo SetDefaultScenePresetInDir(
        const std::string& presetId,
        const std::string& presetsDirUtf8)
    {
        auto listed = ListScenePresetsInDirectory(presetsDirUtf8);
        if (!listed.Ok()) return listed.error;
        bool found = false;
        for (auto& p : listed.value)
        {
            const bool want = (p.id == presetId);
            if (want) found = true;
            if (p.isDefaultForNewRecordings != want)
            {
                p.isDefaultForNewRecordings = want;
                ErrorInfo err = SaveScenePresetToDirectory(p, presetsDirUtf8);
                if (!err.Ok()) return err;
            }
        }
        if (!found)
        {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, TrS("未找到场景预设：") + presetId);
        }
        return ErrorInfo::Success();
    }

} // namespace mortalsc::ui::te_scene
