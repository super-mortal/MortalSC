#include "mortalsc/scene_timeline.h"

#include "mortalsc/cursor_motion.h"
#include "mortalsc/edit_timeline.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <sstream>

namespace mortalsc {

namespace {

ErrorInfo ReadOptBool(const JsonValue& obj, std::string_view key, bool& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsBool()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 必须为布尔值。");
    }
    out = v->boolVal;
    return ErrorInfo::Success();
}

ErrorInfo ReadOptString(const JsonValue& obj, std::string_view key, std::string& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsString()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 必须为字符串。");
    }
    out = v->stringVal;
    return ErrorInfo::Success();
}

ErrorInfo ReadOptDouble(const JsonValue& obj, std::string_view key, double& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsNumber() || !std::isfinite(v->numberVal)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 必须为有限数值。");
    }
    out = v->numberVal;
    return ErrorInfo::Success();
}

ErrorInfo ReadOptInt64(const JsonValue& obj, std::string_view key, int64_t& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    int64_t parsed = 0;
    if (!v->IsNumber() || !TryNumberToInt64(v->numberVal, parsed)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 必须为整数。");
    }
    out = parsed;
    return ErrorInfo::Success();
}

ErrorInfo ReadOptColorHex(const JsonValue& obj, std::string_view key, uint32_t& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsString()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 必须为颜色字符串。");
    }
    uint32_t rgba = 0;
    if (!ParseRgbHex(v->stringVal, rgba)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 颜色格式无效。");
    }
    out = rgba;
    return ErrorInfo::Success();
}

template <typename EnumT, typename ParseFn>
ErrorInfo ReadOptEnum(const JsonValue& obj, std::string_view key, EnumT& out, ParseFn fn) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsString() || !fn(v->stringVal, out)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 枚举值无效。");
    }
    return ErrorInfo::Success();
}

JsonValue RectToJsonVal(const NormalizedRect2D& r) {
    JsonValue o = JsonValue::MakeObject();
    o["left"] = JsonValue::MakeNumber(r.left);
    o["top"] = JsonValue::MakeNumber(r.top);
    o["width"] = JsonValue::MakeNumber(r.width);
    o["height"] = JsonValue::MakeNumber(r.height);
    return o;
}

ErrorInfo ParseRectJsonVal(const JsonValue& v, NormalizedRect2D& out) {
    if (!v.IsObject()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "裁切矩形必须为对象。");
    }
    ErrorInfo err = ReadOptDouble(v, "left", out.left);
    if (!err.Ok()) return err;
    err = ReadOptDouble(v, "top", out.top);
    if (!err.Ok()) return err;
    err = ReadOptDouble(v, "width", out.width);
    if (!err.Ok()) return err;
    return ReadOptDouble(v, "height", out.height);
}

JsonValue CameraPostToJson(const CameraPostLayout& cam) {
    ScenePreset tmp{};
    tmp.camera = cam;
    JsonValue full = ScenePresetToJson(tmp);
    const JsonValue* node = full.Find("camera");
    return node ? *node : JsonValue::MakeObject();
}

Result<CameraPostLayout> ParseCameraPostJson(const JsonValue& camVal) {
    if (!camVal.IsObject()) {
        return Result<CameraPostLayout>::Failure(ErrorCode::InvalidArgument, "camera 字段必须为对象。");
    }
    JsonValue wrapper = JsonValue::MakeObject();
    wrapper["schemaVersion"] = JsonValue::MakeNumber(static_cast<double>(kScenePresetSchemaVersion));
    wrapper["id"] = JsonValue::MakeString("inline_cam");
    wrapper["name"] = JsonValue::MakeString("inline_cam");
    wrapper["camera"] = camVal;
    auto parsed = ParseScenePreset(SerializeJson(wrapper, 0));
    if (!parsed.Ok()) {
        return Result<CameraPostLayout>::Failure(parsed.error);
    }
    return Result<CameraPostLayout>::Success(std::move(parsed.value.camera));
}

std::string MakeUniqueCameraMotionId(const EditTimeline& timeline) {
    std::set<std::string> used;
    for (const auto& c : timeline.clips) used.insert(c.id);
    for (const auto& s : timeline.sources) used.insert(s.id);
    for (const auto& m : timeline.markers) used.insert(m.id);
    for (const auto& z : timeline.motion.zooms) used.insert(z.id);
    for (const auto& c3 : timeline.motion.clips3d) used.insert(c3.id);
    for (const auto& cm : timeline.scene.cameraMotions) used.insert(cm.id);
    for (size_t n = 1;; ++n) {
        std::string candidate = "cammotion-" + std::to_string(n);
        if (used.find(candidate) == used.end()) return candidate;
    }
}

ScenePreset BaseStylePresetFromScene(const SceneTrack& scene, const CameraPostLayout* legacyCameraFallback) {
    ScenePreset p{};
    p.id = scene.activePresetId.empty() ? "timeline_base" : scene.activePresetId;
    p.name = p.id;
    p.canvas = scene.canvas;
    p.background = scene.background;
    if (!scene.backgroundEnabled) {
        p.background.kind = BackgroundKind::SolidColor;
        p.background.solidColorRgba = 0x000000FFu;
    }
    p.card = scene.card;
    p.mockup = scene.mockup;
    if (scene.cameraPostCustomized) {
        p.camera = scene.cameraPost;
    } else if (legacyCameraFallback) {
        p.camera = *legacyCameraFallback;
    } else {
        p.camera = scene.cameraPost;
    }
    p.beauty = scene.beauty;
    return p;
}

ScenePreset EffectivePresetForClip(
    const SceneTrack& scene,
    const std::string& clipId,
    const CameraPostLayout* legacyCameraFallback,
    bool& outHasCustomPreset)
{
    auto it = scene.clipPresets.find(clipId);
    if (it != scene.clipPresets.end()) {
        outHasCustomPreset = true;
        return it->second;
    }
    outHasCustomPreset = false;
    return BaseStylePresetFromScene(scene, legacyCameraFallback);
}

bool SameStylePresetSource(
    const SceneTrack& scene,
    const std::string& clipA,
    const std::string& clipB) noexcept
{
    const auto itA = scene.clipPresets.find(clipA);
    const auto itB = scene.clipPresets.find(clipB);
    const bool hasA = (itA != scene.clipPresets.end());
    const bool hasB = (itB != scene.clipPresets.end());
    if (!hasA && !hasB) return true;
    if (hasA != hasB) return false;
    return itA->second.id == itB->second.id;
}

bool BackgroundsEqualDiscrete(const CanvasBackgroundConfig& a, const CanvasBackgroundConfig& b) noexcept {
    if (a.kind != b.kind) return false;
    switch (a.kind) {
        case BackgroundKind::SolidColor:
            return a.solidColorRgba == b.solidColorRgba;
        case BackgroundKind::LinearGradient:
            return a.gradientStartRgba == b.gradientStartRgba &&
                   a.gradientEndRgba == b.gradientEndRgba &&
                   std::abs(a.gradientAngleDeg - b.gradientAngleDeg) < 1e-3f;
        case BackgroundKind::Pattern:
            return a.pattern.type == b.pattern.type &&
                   a.pattern.useCustomColors == b.pattern.useCustomColors;
        case BackgroundKind::DynamicShader:
            return a.dynamic.type == b.dynamic.type;
        case BackgroundKind::ImageFile:
        case BackgroundKind::LoopVideo:
            return a.media.filePathUtf8 == b.media.filePathUtf8 &&
                   a.media.fitMode == b.media.fitMode;
        case BackgroundKind::WindowsWallpaper:
            return a.windowsWallpaperPathUtf8 == b.windowsWallpaperPathUtf8;
    }
    return true;
}

} // namespace

CardLayoutSettings MakeIdentityCardLayoutSettings() noexcept {
    CardLayoutSettings c{};
    c.paddingRatio = 0.0;
    c.scale = 1.0;
    c.offsetX = 0.0;
    c.offsetY = 0.0;
    c.cornerRadiusPx = 0.0;
    c.borderWidthPx = 0.0;
    c.borderColorRgba = 0xFFFFFF00u;
    c.shadowIntensity = 0.0;
    c.shadowBlurRadiusPx = 0.0;
    c.shadowOffsetYPx = 0.0;
    c.backgroundBlurRadiusPx = 0.0;
    return c;
}

bool IsCardLayoutIdentity(const CardLayoutSettings& card) noexcept {
    constexpr double kEps = 1e-6;
    return std::abs(card.paddingRatio) <= kEps &&
           std::abs(card.scale - 1.0) <= kEps &&
           std::abs(card.offsetX) <= kEps &&
           std::abs(card.offsetY) <= kEps &&
           std::abs(card.cornerRadiusPx) <= kEps &&
           std::abs(card.borderWidthPx) <= kEps &&
           std::abs(card.shadowIntensity) <= kEps &&
           std::abs(card.backgroundBlurRadiusPx) <= kEps;
}

const CameraMotionClip* SceneTrack::FindCameraMotion(const std::string& id) const noexcept {
    for (const auto& c : cameraMotions) {
        if (c.id == id) return &c;
    }
    return nullptr;
}

void SceneTrack::Sort() noexcept {
    std::stable_sort(
        cameraMotions.begin(),
        cameraMotions.end(),
        [](const CameraMotionClip& a, const CameraMotionClip& b) {
            if (a.start100ns != b.start100ns) return a.start100ns < b.start100ns;
            return a.id < b.id;
        });
}

NormalizedRect2D SceneTrack::EffectiveCropForClip(const std::string& clipId) const noexcept {
    if (!clipId.empty()) {
        auto it = clipCropOverrides.find(clipId);
        if (it != clipCropOverrides.end()) {
            return it->second;
        }
    }
    return canvas.crop.rect;
}

bool IsSceneIdentity(const SceneTrack& scene) noexcept {
    constexpr double kEps = 1e-6;
    if (scene.canvas.aspectPreset != CanvasAspectPreset::Adaptive) return false;
    if (std::abs(scene.canvas.paddingRatio) > kEps) return false;
    if (!IsIdentityCrop(scene.canvas.crop.rect, kEps)) return false;
    if (!scene.clipCropOverrides.empty()) return false;
    if (scene.backgroundEnabled) return false;
    if (!IsCardLayoutIdentity(scene.card)) return false;
    if (scene.mockup.preset != MockupPreset::None) return false;
    if (scene.cameraPostCustomized) return false;
    if (scene.beauty.enabled) return false;
    if (!scene.cameraMotions.empty()) return false;
    if (!scene.activePresetId.empty()) return false;
    if (!scene.clipPresets.empty()) return false;
    return true;
}

EvaluatedSceneFrameState EvaluateSceneFrame(
    const EditTimeline& timeline,
    int64_t timeline100ns,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    const ScreenFocusRegion* screenFocus,
    const CameraPostLayout* legacyCameraFallback) noexcept
{
    EvaluatedSceneFrameState out{};
    const SceneTrack& scene = timeline.scene;
    out.active = !IsSceneIdentity(scene);
    if (!out.active) {
        out.cropRect = NormalizedRect2D{0.0, 0.0, 1.0, 1.0};
        out.card = MakeIdentityCardLayoutSettings();
        out.mockup.preset = MockupPreset::None;
        out.mockupFollow3dMotion = true;
        out.beauty.enabled = false;
        if (legacyCameraFallback) {
            out.cameraGeometry = EvaluateCameraGeometry(
                *legacyCameraFallback, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight);
        }
        return out;
    }

    const int clipIdx = timeline.FindClipIndexAt(timeline100ns);
    const EditClip* curClip = (clipIdx >= 0) ? &timeline.clips[static_cast<size_t>(clipIdx)] : nullptr;
    const std::string curClipId = curClip ? curClip->id : std::string();

    bool curHasPreset = false;
    ScenePreset curPreset = EffectivePresetForClip(scene, curClipId, legacyCameraFallback, curHasPreset);

    // Check cross-cut style transition with previous or next clip if adjacent
    // clips carry different scene presets.
    const double curSec = static_cast<double>(std::max<int64_t>(0, timeline100ns)) / 1e7;
    const double transDur = std::clamp(
        std::isfinite(scene.cutTransition.durationSec) ? scene.cutTransition.durationSec : 0.0, 0.0, 5.0);
    const double halfTrans = transDur * 0.5;

    bool blendedCut = false;
    InterpolatedSceneStyle interp{};
    ScenePreset fromCutPreset{};
    ScenePreset toCutPreset{};

    if (curClip && halfTrans > 1e-6 && !scene.clipPresets.empty()) {
        // Check cut at clip start (between prev clip and current clip)
        if (clipIdx > 0) {
            const EditClip& prevClip = timeline.clips[static_cast<size_t>(clipIdx - 1)];
            const double cutSec = static_cast<double>(curClip->timelineStart100ns) / 1e7;
            if (curSec >= cutSec - halfTrans && curSec <= cutSec + halfTrans &&
                !SameStylePresetSource(scene, prevClip.id, curClip->id)) {
                bool prevCustom = false;
                fromCutPreset = EffectivePresetForClip(scene, prevClip.id, legacyCameraFallback, prevCustom);
                toCutPreset = curPreset;
                const double w = EvaluateCutTransitionWeight(curSec, cutSec, scene.cutTransition);
                interp = InterpolateScenePresets(
                    fromCutPreset, toCutPreset, w,
                    canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight,
                    PresetTransitionEasing::Linear);
                out.inCutTransition = true;
                out.cutTransitionWeight = w;
                blendedCut = true;
            }
        }
        // Check cut at clip end (between current clip and next clip)
        if (!blendedCut && clipIdx >= 0 && static_cast<size_t>(clipIdx + 1) < timeline.clips.size()) {
            const EditClip& nextClip = timeline.clips[static_cast<size_t>(clipIdx + 1)];
            const double cutSec = static_cast<double>(curClip->TimelineEnd100ns()) / 1e7;
            if (curSec >= cutSec - halfTrans && curSec <= cutSec + halfTrans &&
                !SameStylePresetSource(scene, curClip->id, nextClip.id)) {
                bool nextCustom = false;
                fromCutPreset = curPreset;
                toCutPreset = EffectivePresetForClip(scene, nextClip.id, legacyCameraFallback, nextCustom);
                const double w = EvaluateCutTransitionWeight(curSec, cutSec, scene.cutTransition);
                interp = InterpolateScenePresets(
                    fromCutPreset, toCutPreset, w,
                    canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight,
                    PresetTransitionEasing::Linear);
                out.inCutTransition = true;
                out.cutTransitionWeight = w;
                blendedCut = true;
            }
        }
    }

    CameraPostLayout activeCamLayout = scene.cameraPostCustomized
        ? scene.cameraPost
        : (legacyCameraFallback ? *legacyCameraFallback : scene.cameraPost);
    if (curHasPreset) {
        activeCamLayout = curPreset.camera;
    }

    if (blendedCut) {
        out.cropRect = ClampCropRect(interp.cropRect);
        out.card = interp.card;
        out.mockup = interp.mockup;
        out.mockupFollow3dMotion = scene.mockupFollow3dMotion;
        out.beauty = interp.beauty;
        out.backgroundEnabled = true;
        out.background = fromCutPreset.background;
        if (!BackgroundsEqualDiscrete(fromCutPreset.background, toCutPreset.background) &&
            interp.weight > 1e-4 && interp.weight < 1.0 - 1e-4) {
            out.hasSecondaryBackground = true;
            out.secondaryBackground = toCutPreset.background;
            out.secondaryBackgroundWeight = interp.toDiscreteWeight;
        } else {
            out.background = interp.background;
        }
        out.cameraGeometry = interp.cameraGeometry;
        out.cameraPostActive = scene.cameraPostCustomized || curHasPreset || !scene.cameraMotions.empty() ||
                               out.beauty.enabled;
        out.cameraSyncCurve = (interp.weight < 0.5)
            ? fromCutPreset.camera.syncCurve
            : toCutPreset.camera.syncCurve;
    } else {
        out.cropRect = ClampCropRect(curHasPreset ? curPreset.canvas.crop.rect : scene.EffectiveCropForClip(curClipId));
        // Explicit per-clip crop override takes precedence even when a preset is active.
        if (!curClipId.empty()) {
            auto cropIt = scene.clipCropOverrides.find(curClipId);
            if (cropIt != scene.clipCropOverrides.end()) {
                out.cropRect = ClampCropRect(cropIt->second);
            }
        }
        out.card = curHasPreset ? curPreset.card : scene.card;
        out.mockup = curHasPreset ? curPreset.mockup : scene.mockup;
        out.mockupFollow3dMotion = scene.mockupFollow3dMotion;
        out.beauty = curHasPreset ? curPreset.beauty : scene.beauty;
        out.backgroundEnabled = curHasPreset ? true : scene.backgroundEnabled;
        out.background = curHasPreset ? curPreset.background : scene.background;
        out.cameraPostActive = scene.cameraPostCustomized || curHasPreset || !scene.cameraMotions.empty() ||
                               out.beauty.enabled;
        out.cameraSyncCurve = activeCamLayout.syncCurve;

        // Apply screen-zoom auto-shrink avoidance to base camera layout before camera motion clips.
        CameraPostLayout baseLayoutAfterAvoid = activeCamLayout;
        if (screenFocus && out.cameraPostActive && activeCamLayout.avoidance.enabled &&
            screenFocus->zoomFactor > activeCamLayout.avoidance.zoomThreshold) {
            const CameraAvoidanceResult av = ApplyCameraZoomAvoidance(
                activeCamLayout, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight, *screenFocus);
            baseLayoutAfterAvoid = av.adjustedLayout;
            out.cameraAvoidanceApplied = av.wasAvoided;
            out.cameraShrinkFactor = av.shrinkFactor;
        }
        out.cameraGeometry = EvaluateCameraGeometry(
            baseLayoutAfterAvoid, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight,
            baseLayoutAfterAvoid.avoidance.safeMarginNorm);
    }

    // Apply timeline CameraMotionClip transitions (e.g., FullScreen <-> Circle PiP).
    if (!scene.cameraMotions.empty()) {
        out.cameraPostActive = true;
        const EvaluatedCameraGeometry baseGeom = out.cameraGeometry;
        for (size_t i = 0; i < scene.cameraMotions.size(); ++i) {
            const CameraMotionClip& cm = scene.cameraMotions[i];
            const int64_t s = cm.start100ns;
            const int64_t e = cm.End100ns();
            if (timeline100ns < s || timeline100ns >= e) continue;

            CameraPostLayout clipTarget = cm.targetLayout;
            if (screenFocus && clipTarget.avoidance.enabled &&
                clipTarget.shape != CameraShapePreset::FullScreen &&
                screenFocus->zoomFactor > clipTarget.avoidance.zoomThreshold) {
                const CameraAvoidanceResult av = ApplyCameraZoomAvoidance(
                    clipTarget, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight, *screenFocus);
                clipTarget = av.adjustedLayout;
                out.cameraAvoidanceApplied = av.wasAvoided;
                out.cameraShrinkFactor = av.shrinkFactor;
            }
            const EvaluatedCameraGeometry targetGeom = EvaluateCameraGeometry(
                clipTarget, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight,
                clipTarget.avoidance.safeMarginNorm);

            int64_t inDur = std::max<int64_t>(0, cm.transitionIn100ns);
            int64_t outDur = std::max<int64_t>(0, cm.transitionOut100ns);
            if (inDur + outDur > cm.duration100ns && cm.duration100ns > 0) {
                const double scale = static_cast<double>(cm.duration100ns) / static_cast<double>(inDur + outDur);
                inDur = static_cast<int64_t>(std::llround(static_cast<double>(inDur) * scale));
                outDur = cm.duration100ns - inDur;
            }

            // If touching previous clip, transition seamlessly from previous clip's target.
            EvaluatedCameraGeometry prevGeom = baseGeom;
            if (i > 0 && scene.cameraMotions[i - 1].End100ns() == s) {
                prevGeom = EvaluateCameraGeometry(
                    scene.cameraMotions[i - 1].targetLayout,
                    canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight,
                    scene.cameraMotions[i - 1].targetLayout.avoidance.safeMarginNorm);
            }
            // If touching next clip, hold target cleanly until next clip's transitionIn picks it up.
            const bool touchesNext = (i + 1 < scene.cameraMotions.size() && scene.cameraMotions[i + 1].start100ns == e);

            if (inDur > 0 && timeline100ns < s + inDur) {
                const double raw = static_cast<double>(timeline100ns - s) / static_cast<double>(inDur);
                const double w = ApplyTransitionEasing(raw, cm.easing);
                out.cameraGeometry = InterpolateCameraGeometry(prevGeom, targetGeom, w, canvasWidth, canvasHeight);
            } else if (!touchesNext && outDur > 0 && timeline100ns > e - outDur) {
                const double raw = static_cast<double>(timeline100ns - (e - outDur)) / static_cast<double>(outDur);
                const double w = ApplyTransitionEasing(raw, cm.easing);
                out.cameraGeometry = InterpolateCameraGeometry(targetGeom, baseGeom, w, canvasWidth, canvasHeight);
            } else {
                out.cameraGeometry = targetGeom;
            }
            break;
        }
    }

    return out;
}

SceneScreenLayout EvaluateSceneScreenLayout(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    bool hasSource,
    const NormalizedRect2D& cropRect,
    const CardLayoutSettings& card,
    const MockupSettings& mockup) noexcept
{
    SceneScreenLayout out{};
    out.screenRectPx = PixelRect2D{0.0, 0.0, static_cast<double>(canvasWidth), static_cast<double>(canvasHeight)};
    out.outerRectPx = out.screenRectPx;
    if (!hasSource || canvasWidth < 1u || canvasHeight < 1u || sourceWidth < 2u || sourceHeight < 2u) {
        return out;
    }

    out.crop = ClampCropRect(cropRect);
    const double cropPxW = std::max(1.0, out.crop.width * static_cast<double>(sourceWidth));
    const double cropPxH = std::max(1.0, out.crop.height * static_cast<double>(sourceHeight));
    const double contentAspect = cropPxW / cropPxH;

    out.card = EvaluateCardLayout(canvasWidth, canvasHeight, contentAspect, card);
    PixelRect2D contentPx = out.card.cardRectPx;
    out.mockup = EvaluateMockupLayout(contentPx, canvasWidth, canvasHeight, mockup);

    // Keep mockup chrome inside the padded canvas area without clipping.
    if (mockup.preset != MockupPreset::None &&
        out.mockup.outerFrameRectPx.width > 1.0 && out.mockup.outerFrameRectPx.height > 1.0) {
        const double availW = std::max(16.0, out.card.outerPaddedAreaPx.width);
        const double availH = std::max(16.0, out.card.outerPaddedAreaPx.height);
        const double sx = availW / out.mockup.outerFrameRectPx.width;
        const double sy = availH / out.mockup.outerFrameRectPx.height;
        const double shrink = std::min(1.0, std::min(sx, sy));
        if (shrink < 0.999) {
            const double nw = contentPx.width * shrink;
            const double nh = contentPx.height * shrink;
            contentPx = PixelRect2D{
                contentPx.CenterX() - nw * 0.5,
                contentPx.CenterY() - nh * 0.5,
                nw, nh};
            out.mockup = EvaluateMockupLayout(contentPx, canvasWidth, canvasHeight, mockup);
            // Re-center the whole outer mockup frame inside the padded area.
            const double dx = out.card.cardRectPx.CenterX() - out.mockup.outerFrameRectPx.CenterX();
            const double dy = out.card.cardRectPx.CenterY() - out.mockup.outerFrameRectPx.CenterY();
            contentPx.left += dx;
            contentPx.top += dy;
            out.mockup = EvaluateMockupLayout(contentPx, canvasWidth, canvasHeight, mockup);
        }
    }

    out.contentRectPx = contentPx;
    out.screenRectPx = out.mockup.screenRectPx;
    const bool hasMockup = mockup.preset != MockupPreset::None;
    out.outerRectPx = hasMockup ? out.mockup.outerFrameRectPx : out.screenRectPx;
    out.outerRadiusPx = hasMockup ? out.mockup.outerCornerRadiusPx : out.card.effectiveCornerRadiusPx;
    out.screenRadiusPx = hasMockup ? out.mockup.screenCornerRadiusPx : out.card.effectiveCornerRadiusPx;
    return out;
}

PixelRect2D MapSourceRectToCanvasPx(
    const SceneScreenLayout& layout,
    uint32_t sourceWidth,
    uint32_t sourceHeight,
    double sx0, double sy0, double sx1, double sy1) noexcept
{
    const double cw = std::max(1e-9, layout.crop.width);
    const double ch = std::max(1e-9, layout.crop.height);
    const auto mx = [&](double sx) {
        const double u = sx / static_cast<double>(std::max<uint32_t>(1u, sourceWidth));
        return layout.screenRectPx.left + (u - layout.crop.left) / cw * layout.screenRectPx.width;
    };
    const auto my = [&](double sy) {
        const double v = sy / static_cast<double>(std::max<uint32_t>(1u, sourceHeight));
        return layout.screenRectPx.top + (v - layout.crop.top) / ch * layout.screenRectPx.height;
    };
    return PixelRect2D{mx(sx0), my(sy0), mx(sx1) - mx(sx0), my(sy1) - my(sy0)};
}

ScenePreset BuildScenePresetFromTimeline(
    const EditTimeline& timeline,
    const std::string& presetId,
    const std::string& presetName)
{
    ScenePreset preset{};
    preset.schemaVersion = kScenePresetSchemaVersion;
    preset.id = presetId.empty() ? "scene_preset" : presetId;
    preset.name = presetName.empty() ? preset.id : presetName;
    preset.canvas = timeline.scene.canvas;
    preset.background = timeline.scene.background;
    preset.card = timeline.scene.card;
    preset.mockup = timeline.scene.mockup;
    preset.camera = timeline.scene.cameraPost;
    preset.beauty = timeline.scene.beauty;
    // v0.11: the procedural sound-effect settings travel with the scene.
    ApplySoundSynthToPreset(preset, timeline.audio.synth);
    return preset;
}

// ---------------------------------------------------------------------------
// Immutable timeline edit operations
// ---------------------------------------------------------------------------

Result<EditTimeline> SetTimelineCanvasLayout(
    const EditTimeline& timeline,
    const CanvasLayoutConfig& canvas)
{
    ErrorInfo err = ValidateCanvasLayoutConfig(canvas);
    if (!err.Ok()) return Result<EditTimeline>::Failure(err);
    EditTimeline next = timeline;
    next.scene.canvas = canvas;
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> SetTimelineSourceCrop(
    const EditTimeline& timeline,
    const NormalizedRect2D& cropRect)
{
    ErrorInfo err = ValidateCropRect(cropRect);
    if (!err.Ok()) return Result<EditTimeline>::Failure(err);
    EditTimeline next = timeline;
    next.scene.canvas.crop.scope = CropScope::SourceWide;
    next.scene.canvas.crop.clipId.clear();
    next.scene.canvas.crop.rect = cropRect;
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> SetTimelineClipCrop(
    const EditTimeline& timeline,
    const std::string& clipId,
    const NormalizedRect2D& cropRect)
{
    if (!timeline.FindClip(clipId)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在片段 ID：" + clipId);
    }
    ErrorInfo err = ValidateCropRect(cropRect);
    if (!err.Ok()) return Result<EditTimeline>::Failure(err);
    EditTimeline next = timeline;
    next.scene.clipCropOverrides[clipId] = cropRect;
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> ClearTimelineClipCrop(
    const EditTimeline& timeline,
    const std::string& clipId)
{
    if (!timeline.FindClip(clipId)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在片段 ID：" + clipId);
    }
    EditTimeline next = timeline;
    next.scene.clipCropOverrides.erase(clipId);
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> SetTimelineBackground(
    const EditTimeline& timeline,
    const CanvasBackgroundConfig& background,
    bool enabled)
{
    ErrorInfo err = ValidateCanvasBackgroundConfig(background);
    if (!err.Ok()) return Result<EditTimeline>::Failure(err);
    EditTimeline next = timeline;
    next.scene.background = background;
    next.scene.backgroundEnabled = enabled;
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> SetTimelineCardLayout(
    const EditTimeline& timeline,
    const CardLayoutSettings& card)
{
    ErrorInfo err = ValidateCardLayoutSettings(card);
    if (!err.Ok()) return Result<EditTimeline>::Failure(err);
    EditTimeline next = timeline;
    next.scene.card = card;
    next.scene.canvas.paddingRatio = card.paddingRatio;
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> SetTimelineMockup(
    const EditTimeline& timeline,
    const MockupSettings& mockup,
    bool follow3dMotion)
{
    ErrorInfo err = ValidateMockupSettings(mockup);
    if (!err.Ok()) return Result<EditTimeline>::Failure(err);
    EditTimeline next = timeline;
    next.scene.mockup = mockup;
    next.scene.mockupFollow3dMotion = follow3dMotion;
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> SetTimelineCameraPost(
    const EditTimeline& timeline,
    const CameraPostLayout& cameraPost,
    bool customized)
{
    ErrorInfo err = ValidateCameraPostLayout(cameraPost);
    if (!err.Ok()) return Result<EditTimeline>::Failure(err);
    EditTimeline next = timeline;
    next.scene.cameraPost = cameraPost;
    next.scene.cameraPostCustomized = customized;
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> SetTimelineCameraBeauty(
    const EditTimeline& timeline,
    const CameraBeautySettings& beauty)
{
    ErrorInfo err = ValidateCameraBeautySettings(beauty);
    if (!err.Ok()) return Result<EditTimeline>::Failure(err);
    EditTimeline next = timeline;
    next.scene.beauty = beauty;
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> AddCameraMotionClip(
    const EditTimeline& timeline,
    CameraMotionClip clip)
{
    if (clip.id.empty()) {
        clip.id = MakeUniqueCameraMotionId(timeline);
    }
    EditTimeline next = timeline;
    next.scene.cameraMotions.push_back(std::move(clip));
    next.scene.Sort();
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> RemoveCameraMotionClip(
    const EditTimeline& timeline,
    const std::string& id)
{
    EditTimeline next = timeline;
    auto it = std::remove_if(
        next.scene.cameraMotions.begin(),
        next.scene.cameraMotions.end(),
        [&](const CameraMotionClip& c) { return c.id == id; });
    if (it == next.scene.cameraMotions.end()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "不存在摄像头运动片段 ID：" + id);
    }
    next.scene.cameraMotions.erase(it, next.scene.cameraMotions.end());
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> ApplyScenePresetToTimeline(
    const EditTimeline& timeline,
    const ScenePreset& preset)
{
    ErrorInfo err = ValidateScenePreset(preset);
    if (!err.Ok()) return Result<EditTimeline>::Failure(err);
    EditTimeline next = timeline;
    next.scene.activePresetId = preset.id;
    next.scene.canvas = preset.canvas;
    next.scene.canvas.paddingRatio = preset.card.paddingRatio;
    next.scene.background = preset.background;
    next.scene.backgroundEnabled = true;
    next.scene.card = preset.card;
    next.scene.mockup = preset.mockup;
    next.scene.cameraPost = preset.camera;
    next.scene.cameraPostCustomized = true;
    next.scene.beauty = preset.beauty;
    next.scene.clipPresets.clear();
    // v0.11: presets saved by this version carry sound-synth settings.
    SoundSynthSettings synth{};
    if (SoundSynthFromPreset(preset, synth)) {
        next.audio.synth = synth;
    }
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> ApplyScenePresetToClip(
    const EditTimeline& timeline,
    const std::string& clipId,
    const ScenePreset& preset)
{
    if (!timeline.FindClip(clipId)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在片段 ID：" + clipId);
    }
    ErrorInfo err = ValidateScenePreset(preset);
    if (!err.Ok()) return Result<EditTimeline>::Failure(err);
    EditTimeline next = timeline;
    next.scene.clipPresets[clipId] = preset;
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> ClearClipScenePreset(
    const EditTimeline& timeline,
    const std::string& clipId)
{
    if (!timeline.FindClip(clipId)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在片段 ID：" + clipId);
    }
    EditTimeline next = timeline;
    next.scene.clipPresets.erase(clipId);
    return NormalizeEditTimeline(std::move(next));
}

Result<EditTimeline> SetTimelineCutTransition(
    const EditTimeline& timeline,
    const PresetTransitionConfig& transition)
{
    if (!std::isfinite(transition.durationSec) || transition.durationSec < 0.0 || transition.durationSec > 5.0) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "切点过渡时长必须在 [0.0, 5.0] 秒范围内。");
    }
    EditTimeline next = timeline;
    next.scene.cutTransition = transition;
    return NormalizeEditTimeline(std::move(next));
}

// ---------------------------------------------------------------------------
// Ripple remapping, validation & JSON persistence
// ---------------------------------------------------------------------------

void RemapSceneTrackIntervals(
    SceneTrack& scene,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd)
{
    if (!mapPoint || scene.cameraMotions.empty()) return;
    const auto& endFn = mapEnd ? mapEnd : mapPoint;
    std::vector<CameraMotionClip> kept;
    kept.reserve(scene.cameraMotions.size());
    for (auto cm : scene.cameraMotions) {
        const std::optional<int64_t> ns = mapPoint(cm.start100ns);
        const std::optional<int64_t> ne = endFn(cm.End100ns());
        if (!ns || !ne) continue;
        const int64_t newStart = std::max<int64_t>(0, *ns);
        const int64_t newDur = *ne - newStart;
        if (newDur < kCameraMotionMinDuration100ns) continue;
        const double ratio = (cm.duration100ns > 0)
            ? static_cast<double>(newDur) / static_cast<double>(cm.duration100ns)
            : 1.0;
        cm.start100ns = newStart;
        cm.duration100ns = newDur;
        cm.transitionIn100ns = std::min(newDur, static_cast<int64_t>(std::llround(static_cast<double>(cm.transitionIn100ns) * ratio)));
        cm.transitionOut100ns = std::min(newDur, static_cast<int64_t>(std::llround(static_cast<double>(cm.transitionOut100ns) * ratio)));
        kept.push_back(std::move(cm));
    }
    scene.cameraMotions = std::move(kept);
    scene.Sort();
}

void PropagateSceneClipOverridesOnSplit(
    SceneTrack& scene,
    const std::string& originalClipId,
    const std::string& newRightClipId)
{
    if (originalClipId.empty() || newRightClipId.empty()) return;
    auto cropIt = scene.clipCropOverrides.find(originalClipId);
    if (cropIt != scene.clipCropOverrides.end()) {
        scene.clipCropOverrides[newRightClipId] = cropIt->second;
    }
    auto presetIt = scene.clipPresets.find(originalClipId);
    if (presetIt != scene.clipPresets.end()) {
        scene.clipPresets[newRightClipId] = presetIt->second;
    }
}

void PruneSceneClipOverrides(
    SceneTrack& scene,
    const std::vector<std::string>& validClipIds)
{
    std::set<std::string> validSet(validClipIds.begin(), validClipIds.end());
    for (auto it = scene.clipCropOverrides.begin(); it != scene.clipCropOverrides.end();) {
        if (validSet.find(it->first) == validSet.end()) {
            it = scene.clipCropOverrides.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = scene.clipPresets.begin(); it != scene.clipPresets.end();) {
        if (validSet.find(it->first) == validSet.end()) {
            it = scene.clipPresets.erase(it);
        } else {
            ++it;
        }
    }
}

std::vector<ErrorInfo> ValidateSceneTrack(
    const SceneTrack& scene,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& validClipIds,
    const std::vector<std::string>& reservedIds)
{
    std::vector<ErrorInfo> problems;
    auto check = [&](const ErrorInfo& err) {
        if (!err.Ok()) problems.push_back(err);
    };

    check(ValidateCanvasLayoutConfig(scene.canvas));
    check(ValidateCanvasBackgroundConfig(scene.background));
    check(ValidateCardLayoutSettings(scene.card));
    check(ValidateMockupSettings(scene.mockup));
    check(ValidateCameraPostLayout(scene.cameraPost));
    check(ValidateCameraBeautySettings(scene.beauty));

    if (!std::isfinite(scene.cutTransition.durationSec) ||
        scene.cutTransition.durationSec < 0.0 ||
        scene.cutTransition.durationSec > 5.0) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "场景切点过渡时长必须在 [0.0, 5.0] 秒范围内。"));
    }

    std::set<std::string> clipSet(validClipIds.begin(), validClipIds.end());
    for (const auto& kv : scene.clipCropOverrides) {
        if (clipSet.find(kv.first) == clipSet.end()) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "片段裁切覆写引用了不存在的片段 ID：" + kv.first));
        }
        check(ValidateCropRect(kv.second));
    }

    for (const auto& kv : scene.clipPresets) {
        if (clipSet.find(kv.first) == clipSet.end()) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "片段场景预设引用了不存在的片段 ID：" + kv.first));
        }
        check(ValidateScenePreset(kv.second));
    }

    std::set<std::string> usedIds(reservedIds.begin(), reservedIds.end());
    int64_t prevEnd = 0;
    for (size_t i = 0; i < scene.cameraMotions.size(); ++i) {
        const CameraMotionClip& cm = scene.cameraMotions[i];
        if (cm.id.empty()) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "摄像头运动片段 ID 不能为空。"));
        } else if (!usedIds.insert(cm.id).second) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "摄像头运动片段 ID 重复：" + cm.id));
        }
        if (cm.start100ns < 0) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "摄像头运动片段起点不能为负数：" + cm.id));
        }
        if (cm.duration100ns < kCameraMotionMinDuration100ns || cm.duration100ns > kCameraMotionMaxDuration100ns) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "摄像头运动片段时长无效：" + cm.id));
        }
        if (timelineDuration100ns > 0 && cm.End100ns() > timelineDuration100ns) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "摄像头运动片段超出时间线末尾：" + cm.id));
        }
        if (cm.transitionIn100ns < 0 || cm.transitionOut100ns < 0) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "摄像头运动片段过渡时长不能为负数：" + cm.id));
        }
        if (i > 0 && cm.start100ns < prevEnd) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "摄像头运动片段时间区间重叠：" + cm.id));
        }
        prevEnd = cm.End100ns();
        check(ValidateCameraPostLayout(cm.targetLayout));
    }

    return problems;
}

JsonValue SceneTrackToJson(const SceneTrack& scene) {
    JsonValue obj = JsonValue::MakeObject();

    // Reuse ScenePreset serialization for canvas/background/card/mockup/camera/beauty
    ScenePreset base{};
    base.id = "base";
    base.name = "base";
    base.canvas = scene.canvas;
    base.background = scene.background;
    base.card = scene.card;
    base.mockup = scene.mockup;
    base.camera = scene.cameraPost;
    base.beauty = scene.beauty;
    JsonValue presetJson = ScenePresetToJson(base);

    if (const JsonValue* v = presetJson.Find("canvas")) obj["canvas"] = *v;
    if (const JsonValue* v = presetJson.Find("background")) obj["background"] = *v;
    if (const JsonValue* v = presetJson.Find("card")) obj["card"] = *v;
    if (const JsonValue* v = presetJson.Find("mockup")) obj["mockup"] = *v;
    if (const JsonValue* v = presetJson.Find("camera")) obj["camera"] = *v;
    if (const JsonValue* v = presetJson.Find("beauty")) obj["beauty"] = *v;

    obj["backgroundEnabled"] = JsonValue::MakeBool(scene.backgroundEnabled);
    obj["mockupFollow3dMotion"] = JsonValue::MakeBool(scene.mockupFollow3dMotion);
    obj["cameraPostCustomized"] = JsonValue::MakeBool(scene.cameraPostCustomized);
    if (!scene.activePresetId.empty()) {
        obj["activePresetId"] = JsonValue::MakeString(scene.activePresetId);
    }

    JsonValue trans = JsonValue::MakeObject();
    trans["durationSec"] = JsonValue::MakeNumber(scene.cutTransition.durationSec);
    trans["easing"] = JsonValue::MakeString(ToString(scene.cutTransition.easing));
    obj["cutTransition"] = std::move(trans);

    if (!scene.clipCropOverrides.empty()) {
        JsonValue crops = JsonValue::MakeObject();
        for (const auto& kv : scene.clipCropOverrides) {
            crops[kv.first] = RectToJsonVal(kv.second);
        }
        obj["clipCropOverrides"] = std::move(crops);
    }

    if (!scene.cameraMotions.empty()) {
        JsonValue arr = JsonValue::MakeArray();
        for (const auto& cm : scene.cameraMotions) {
            JsonValue item = JsonValue::MakeObject();
            item["id"] = JsonValue::MakeString(cm.id);
            item["start100ns"] = JsonValue::MakeNumber(static_cast<double>(cm.start100ns));
            item["duration100ns"] = JsonValue::MakeNumber(static_cast<double>(cm.duration100ns));
            item["transitionIn100ns"] = JsonValue::MakeNumber(static_cast<double>(cm.transitionIn100ns));
            item["transitionOut100ns"] = JsonValue::MakeNumber(static_cast<double>(cm.transitionOut100ns));
            item["easing"] = JsonValue::MakeString(ToString(cm.easing));
            if (!cm.label.empty()) item["label"] = JsonValue::MakeString(cm.label);
            item["targetLayout"] = CameraPostToJson(cm.targetLayout);
            arr.Push(std::move(item));
        }
        obj["cameraMotions"] = std::move(arr);
    }

    if (!scene.clipPresets.empty()) {
        JsonValue cp = JsonValue::MakeObject();
        for (const auto& kv : scene.clipPresets) {
            cp[kv.first] = ScenePresetToJson(kv.second);
        }
        obj["clipPresets"] = std::move(cp);
    }

    return obj;
}

Result<SceneTrack> ParseSceneTrackJson(const JsonValue& value) {
    if (!value.IsObject()) {
        return Result<SceneTrack>::Failure(ErrorCode::InvalidArgument, "edit_timeline.json 的 scene 字段必须是对象。");
    }

    // Parse core sub-objects strictly through ParseScenePreset (with identity defaults first).
    JsonValue wrapper = JsonValue::MakeObject();
    wrapper["schemaVersion"] = JsonValue::MakeNumber(static_cast<double>(kScenePresetSchemaVersion));
    wrapper["id"] = JsonValue::MakeString("timeline_scene");
    wrapper["name"] = JsonValue::MakeString("timeline_scene");
    for (const char* key : {"canvas", "background", "card", "mockup", "camera", "beauty"}) {
        if (const JsonValue* sub = value.Find(key)) {
            wrapper[key] = *sub;
        }
    }

    // When `card` is omitted in JSON, keep identity card defaults rather than preset defaults.
    const bool hasCard = (value.Find("card") != nullptr);
    auto baseParsed = ParseScenePreset(SerializeJson(wrapper, 0));
    if (!baseParsed.Ok()) {
        return Result<SceneTrack>::Failure(baseParsed.error);
    }

    SceneTrack scene{};
    scene.canvas = baseParsed.value.canvas;
    scene.background = baseParsed.value.background;
    scene.card = hasCard ? baseParsed.value.card : MakeIdentityCardLayoutSettings();
    scene.mockup = baseParsed.value.mockup;
    scene.cameraPost = baseParsed.value.camera;
    scene.beauty = baseParsed.value.beauty;

    ErrorInfo err = ReadOptBool(value, "backgroundEnabled", scene.backgroundEnabled);
    if (!err.Ok()) return Result<SceneTrack>::Failure(err);
    err = ReadOptBool(value, "mockupFollow3dMotion", scene.mockupFollow3dMotion);
    if (!err.Ok()) return Result<SceneTrack>::Failure(err);
    err = ReadOptBool(value, "cameraPostCustomized", scene.cameraPostCustomized);
    if (!err.Ok()) return Result<SceneTrack>::Failure(err);
    err = ReadOptString(value, "activePresetId", scene.activePresetId);
    if (!err.Ok()) return Result<SceneTrack>::Failure(err);

    if (const JsonValue* tr = value.Find("cutTransition")) {
        if (!tr->IsObject()) {
            return Result<SceneTrack>::Failure(ErrorCode::InvalidArgument, "scene.cutTransition 必须是对象。");
        }
        err = ReadOptDouble(*tr, "durationSec", scene.cutTransition.durationSec);
        if (!err.Ok()) return Result<SceneTrack>::Failure(err);
        err = ReadOptEnum(*tr, "easing", scene.cutTransition.easing, ParsePresetTransitionEasing);
        if (!err.Ok()) return Result<SceneTrack>::Failure(err);
    }

    if (const JsonValue* crops = value.Find("clipCropOverrides")) {
        if (!crops->IsObject()) {
            return Result<SceneTrack>::Failure(ErrorCode::InvalidArgument, "scene.clipCropOverrides 必须是对象。");
        }
        for (const auto& kv : crops->objectVal) {
            NormalizedRect2D rect{};
            err = ParseRectJsonVal(kv.second, rect);
            if (!err.Ok()) return Result<SceneTrack>::Failure(err);
            err = ValidateCropRect(rect);
            if (!err.Ok()) return Result<SceneTrack>::Failure(err);
            scene.clipCropOverrides[kv.first] = rect;
        }
    }

    if (const JsonValue* cms = value.Find("cameraMotions")) {
        if (!cms->IsArray()) {
            return Result<SceneTrack>::Failure(ErrorCode::InvalidArgument, "scene.cameraMotions 必须是数组。");
        }
        for (const auto& item : cms->arrayVal) {
            if (!item.IsObject()) {
                return Result<SceneTrack>::Failure(ErrorCode::InvalidArgument, "scene.cameraMotions 元素必须是对象。");
            }
            CameraMotionClip cm{};
            err = ReadOptString(item, "id", cm.id);
            if (!err.Ok()) return Result<SceneTrack>::Failure(err);
            err = ReadOptInt64(item, "start100ns", cm.start100ns);
            if (!err.Ok()) return Result<SceneTrack>::Failure(err);
            err = ReadOptInt64(item, "duration100ns", cm.duration100ns);
            if (!err.Ok()) return Result<SceneTrack>::Failure(err);
            err = ReadOptInt64(item, "transitionIn100ns", cm.transitionIn100ns);
            if (!err.Ok()) return Result<SceneTrack>::Failure(err);
            err = ReadOptInt64(item, "transitionOut100ns", cm.transitionOut100ns);
            if (!err.Ok()) return Result<SceneTrack>::Failure(err);
            err = ReadOptEnum(item, "easing", cm.easing, ParsePresetTransitionEasing);
            if (!err.Ok()) return Result<SceneTrack>::Failure(err);
            err = ReadOptString(item, "label", cm.label);
            if (!err.Ok()) return Result<SceneTrack>::Failure(err);
            const JsonValue* tl = item.Find("targetLayout");
            if (!tl) {
                return Result<SceneTrack>::Failure(ErrorCode::InvalidArgument, "cameraMotions 缺少 targetLayout 字段。");
            }
            auto parsedCam = ParseCameraPostJson(*tl);
            if (!parsedCam.Ok()) return Result<SceneTrack>::Failure(parsedCam.error);
            cm.targetLayout = std::move(parsedCam.value);
            scene.cameraMotions.push_back(std::move(cm));
        }
    }

    if (const JsonValue* cp = value.Find("clipPresets")) {
        if (!cp->IsObject()) {
            return Result<SceneTrack>::Failure(ErrorCode::InvalidArgument, "scene.clipPresets 必须是对象。");
        }
        for (const auto& kv : cp->objectVal) {
            auto parsedPreset = ParseScenePreset(SerializeJson(kv.second, 0));
            if (!parsedPreset.Ok()) {
                return Result<SceneTrack>::Failure(parsedPreset.error);
            }
            scene.clipPresets[kv.first] = std::move(parsedPreset.value);
        }
    }

    scene.Sort();
    return Result<SceneTrack>::Success(std::move(scene));
}

std::string FormatSceneSummary(const SceneTrack& scene) {
    if (IsSceneIdentity(scene)) {
        return "场景 默认";
    }
    std::ostringstream oss;
    oss << "场景 画布=" << ToString(scene.canvas.aspectPreset);
    if (!IsIdentityCrop(scene.canvas.crop.rect) || !scene.clipCropOverrides.empty()) {
        oss << " · 裁切";
        if (!scene.clipCropOverrides.empty()) {
            oss << "(片段 " << scene.clipCropOverrides.size() << ")";
        }
    }
    if (scene.backgroundEnabled) {
        oss << " · 背景=" << ToString(scene.background.kind);
    }
    if (scene.mockup.preset != MockupPreset::None) {
        oss << " · 样机=" << ToString(scene.mockup.preset);
    }
    if (scene.cameraPostCustomized || !scene.cameraMotions.empty()) {
        oss << " · 摄像头=" << ToString(scene.cameraPost.shape);
        if (!scene.cameraMotions.empty()) {
            oss << "(运动段 " << scene.cameraMotions.size() << ")";
        }
    }
    if (scene.beauty.enabled) {
        oss << " · 美颜";
    }
    if (!scene.activePresetId.empty()) {
        oss << " · 预设=" << scene.activePresetId;
    }
    if (!scene.clipPresets.empty()) {
        oss << " · 片段预设=" << scene.clipPresets.size();
    }
    return oss.str();
}

} // namespace mortalsc
