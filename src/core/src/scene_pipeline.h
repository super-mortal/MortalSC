#pragma once

// Private core header: the v0.10 scene pipeline helpers shared by MP4 export
// (timeline_export.cpp) and interactive timeline preview (timeline_preview.cpp).
// Keeps canvas dimension policy (H.264 4096 auto-clamp vs HEVC native),
// wallpaper asset loading (WIC static image / read-only Windows wallpaper /
// Media Foundation looping video), camera ±10s multi-anchor sync offset, and
// v0.9 Auto-Zoom -> camera avoidance linkage 100% identical between preview
// and export. Not part of the public mortalsc API.

#include "mortalsc/clip_exporter.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/scene_timeline.h"
#include "mortalsc/timeline_export.h"
#include "source_video_reader.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {
namespace scene_pipeline {

// Resolves final output canvas dimensions incorporating v0.10 aspect preset,
// padding expansion, export resolution tier, and codec 4096px policy.
inline ResolvedCanvasDimensions ResolveTimelineCanvasDimensions(
    const EditTimeline& timeline,
    uint32_t primaryWidth,
    uint32_t primaryHeight,
    TimelineExportResolution resolution,
    VideoCodec codec) noexcept
{
    const uint32_t srcW = (primaryWidth >= 2u) ? (primaryWidth & ~1u) : 1920u;
    const uint32_t srcH = (primaryHeight >= 2u) ? (primaryHeight & ~1u) : 1080u;

    if (IsSceneIdentity(timeline.scene)) {
        const Dimensions base = ResolveTimelineExportDimensions(srcW, srcH, resolution);
        return ApplyCodecDimensionPolicy(base.width, base.height, codec);
    }

    CanvasLayoutConfig cfg = timeline.scene.canvas;
    cfg.paddingRatio = std::clamp(
        std::max(cfg.paddingRatio, timeline.scene.card.paddingRatio),
        0.0,
        kMaxCanvasPaddingRatio);

    auto naturalRes = ResolveCanvasDimensions(srcW, srcH, cfg, codec);
    if (!naturalRes.Ok()) {
        const Dimensions fallback = ResolveTimelineExportDimensions(srcW, srcH, resolution);
        return ApplyCodecDimensionPolicy(fallback.width, fallback.height, codec);
    }

    if (resolution == TimelineExportResolution::Original) {
        return naturalRes.value;
    }

    // Explicit resolution tier (1080p / 1440p / 4K): fit the canvas aspect ratio
    // so the short/long edge matches the chosen tier while keeping exact aspect.
    const Dimensions box = TimelineExportResolutionBox(resolution);
    const double aspect = naturalRes.value.effectiveAspect;
    double targetW = static_cast<double>(box.width);
    double targetH = static_cast<double>(box.height);
    if (aspect >= 1.0) {
        targetH = static_cast<double>(box.height);
        targetW = targetH * aspect;
        if (targetW > static_cast<double>(box.width)) {
            targetW = static_cast<double>(box.width);
            targetH = targetW / aspect;
        }
    } else {
        targetW = static_cast<double>(box.height);
        targetH = targetW / aspect;
        if (targetH > static_cast<double>(box.width)) {
            targetH = static_cast<double>(box.width);
            targetW = targetH * aspect;
        }
    }
    return ApplyCodecDimensionPolicy(
        AlignEvenNearest(targetW, 2u),
        AlignEvenNearest(targetH, 2u),
        codec);
}

// Converts v0.6 manifest PiP settings into a CameraPostLayout fallback.
inline CameraPostLayout BuildLegacyCameraPostLayout(
    CameraPosition pos,
    CameraSizePreset sizePreset,
    bool mirror) noexcept
{
    CameraPostLayout cam{};
    cam.enabled = true;
    cam.shape = CameraShapePreset::Circle;
    cam.cornerRadiusRatio = 0.5;
    cam.mirrorHorizontal = mirror;
    cam.borderWidthPx = 0.0;
    cam.shadowIntensity = 0.0;
    cam.avoidance.enabled = false;
    switch (sizePreset) {
        case CameraSizePreset::Small: cam.sizeRatio = 0.16; break;
        case CameraSizePreset::Large: cam.sizeRatio = 0.30; break;
        case CameraSizePreset::Medium:
        default: cam.sizeRatio = 0.22; break;
    }
    switch (pos) {
        case CameraPosition::BottomLeft:  cam.centerX = 0.14; cam.centerY = 0.82; break;
        case CameraPosition::TopRight:    cam.centerX = 0.86; cam.centerY = 0.18; break;
        case CameraPosition::TopLeft:     cam.centerX = 0.14; cam.centerY = 0.18; break;
        case CameraPosition::BottomRight:
        default:                          cam.centerX = 0.86; cam.centerY = 0.82; break;
    }
    return cam;
}

// Builds ScreenFocusRegion from evaluated v0.9 motion state so v0.10 camera
// auto-shrink avoidance reacts identically in preview and export.
inline ScreenFocusRegion BuildScreenFocusFromMotion(const MotionFrameState& motion) noexcept {
    ScreenFocusRegion focus{};
    focus.zoomFactor = 1.0;
    focus.focusCenterX = 0.5;
    focus.focusCenterY = 0.5;
    focus.focusRadiusNorm = 0.24;
    if (!motion.motionActive || motion.subframes.empty()) {
        return focus;
    }
    const MotionViewState& v = motion.subframes.front();
    focus.zoomFactor = std::max(1.0, v.zoom);
    focus.focusCenterX = std::clamp(v.centerX, 0.0, 1.0);
    focus.focusCenterY = std::clamp(v.centerY, 0.0, 1.0);
    focus.focusRadiusNorm = std::clamp(0.45 / std::max(1.0, v.zoom), 0.12, 0.35);
    return focus;
}

// Resolves camera track sample timestamp (100 ns) applying both TrackClockModel
// alignment and v0.10 multi-anchor ±10s sync offset curve.
inline int64_t ResolveCameraTargetTimeWithSync100ns(
    const TrackClockModel& screenClock,
    const TrackClockModel& cameraClock,
    int64_t screenSrcTime100ns,
    int64_t timeline100ns,
    const CameraSyncOffsetCurve& syncCurve) noexcept
{
    int64_t baseCamTs = cameraClock.InverseMapTrackTime100ns(
        screenClock.MapTrackTime100ns(screenSrcTime100ns));
    if (!syncCurve.anchors.empty()) {
        const double timelineSec = static_cast<double>(std::max<int64_t>(0, timeline100ns)) / 1e7;
        const double offsetSec = EvaluateCameraSyncOffsetSec(syncCurve, timelineSec);
        const int64_t delta100ns = static_cast<int64_t>(std::llround(offsetSec * 1e7));
        baseCamTs = std::max<int64_t>(0, baseCamTs + delta100ns);
    }
    return baseCamTs;
}

// Caches WIC-decoded wallpaper images (ImageFile / read-only WindowsWallpaper)
// and Media Foundation SourceVideoReaders for LoopVideo wallpapers.
class WallpaperAssetCache {
public:
    void Clear() {
        images_.clear();
        videos_.clear();
    }

    bool Fetch(
        const CanvasBackgroundConfig& bg,
        double timelineSec,
        const uint8_t*& outBgra,
        uint32_t& outW,
        uint32_t& outH,
        const std::atomic<bool>* cancelFlag = nullptr,
        std::vector<std::string>* warnings = nullptr)
    {
        outBgra = nullptr;
        outW = 0;
        outH = 0;

        if (bg.kind == BackgroundKind::ImageFile || bg.kind == BackgroundKind::WindowsWallpaper) {
            const std::string& path = (bg.kind == BackgroundKind::WindowsWallpaper)
                ? bg.windowsWallpaperPathUtf8
                : bg.media.filePathUtf8;
            if (path.empty()) return false;
            auto it = images_.find(path);
            if (it == images_.end()) {
                CachedImage img{};
                ErrorInfo err = LoadImageFileToBgra(path, img.width, img.height, img.bgra);
                img.valid = err.Ok() && img.width >= 2u && img.height >= 2u;
                if (!img.valid && warnings) {
                    warnings->push_back("背景图片壁纸加载失败，已回退纯色背景：" + path);
                }
                it = images_.emplace(path, std::move(img)).first;
            }
            if (!it->second.valid) return false;
            outBgra = it->second.bgra.data();
            outW = it->second.width;
            outH = it->second.height;
            return true;
        }

        if (bg.kind == BackgroundKind::LoopVideo) {
            const std::string& path = bg.media.filePathUtf8;
            if (path.empty()) return false;
            auto it = videos_.find(path);
            if (it == videos_.end()) {
                auto slot = std::make_unique<CachedVideo>();
                std::error_code ec;
                const std::filesystem::path fsPath = PathFromUtf8(path);
                if (std::filesystem::is_regular_file(fsPath, ec)) {
                    MediaProbeInfo probe = ProbeMp4MediaInfo(path, cancelFlag);
                    if (probe.valid && probe.durationSeconds > 0.0) {
                        slot->durationSec = probe.durationSeconds;
                    }
                    slot->reader = std::make_unique<export_detail::SourceVideoReader>();
                    slot->reader->sourceId = "wallpaper_video";
                    slot->reader->path = fsPath;
                    slot->reader->cancelFlag = cancelFlag;
                    ErrorInfo openErr = slot->reader->Open();
                    slot->valid = openErr.Ok() && slot->reader->frameW >= 2u && slot->reader->frameH >= 2u;
                    if (!slot->valid && warnings) {
                        warnings->push_back("循环视频壁纸无法解码，已回退纯色背景：" + path);
                    }
                } else if (warnings) {
                    warnings->push_back("循环视频壁纸文件缺失，已回退纯色背景：" + path);
                }
                it = videos_.emplace(path, std::move(slot)).first;
            }
            CachedVideo& vid = *it->second;
            if (!vid.valid || !vid.reader) return false;
            vid.reader->cancelFlag = cancelFlag;
            const double durSec = (vid.durationSec > 0.0) ? vid.durationSec : 1.0;
            const double targetSec = EvaluateLoopWallpaperTimeSec(timelineSec, durSec, bg.media);
            const int64_t target100ns = static_cast<int64_t>(std::llround(targetSec * 1e7));
            const std::vector<uint8_t>* nv12 = vid.reader->FrameAt(target100ns);
            if (!nv12 || nv12->empty()) return false;
            ConvertNv12FrameToBgra(nv12->data(), vid.reader->frameW, vid.reader->frameH, vid.lastBgra);
            outBgra = vid.lastBgra.data();
            outW = vid.reader->frameW;
            outH = vid.reader->frameH;
            return true;
        }

        return false;
    }

private:
    struct CachedImage {
        bool valid = false;
        uint32_t width = 0;
        uint32_t height = 0;
        std::vector<uint8_t> bgra;
    };
    struct CachedVideo {
        bool valid = false;
        double durationSec = 0.0;
        std::unique_ptr<export_detail::SourceVideoReader> reader;
        std::vector<uint8_t> lastBgra;
    };
    std::map<std::string, CachedImage> images_;
    std::map<std::string, std::unique_ptr<CachedVideo>> videos_;
};

} // namespace scene_pipeline
} // namespace mortalsc
