#include "mortalsc/scene_preset.h"

#include "mortalsc/app_paths.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>

namespace mortalsc {

namespace {

std::string ToLowerAscii(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

ErrorInfo ReadOptionalBool(const JsonValue& obj, std::string_view key, bool& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsBool()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Expected boolean for field '" + std::string(key) + "'.");
    }
    out = v->boolVal;
    return ErrorInfo::Success();
}

ErrorInfo ReadOptionalString(const JsonValue& obj, std::string_view key, std::string& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsString()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Expected string for field '" + std::string(key) + "'.");
    }
    out = v->stringVal;
    return ErrorInfo::Success();
}

ErrorInfo ReadOptionalDouble(const JsonValue& obj, std::string_view key, double& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsNumber() || !std::isfinite(v->numberVal)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Expected finite number for field '" + std::string(key) + "'.");
    }
    out = v->numberVal;
    return ErrorInfo::Success();
}

ErrorInfo ReadOptionalFloat(const JsonValue& obj, std::string_view key, float& out) {
    double tmp = static_cast<double>(out);
    const ErrorInfo err = ReadOptionalDouble(obj, key, tmp);
    if (!err.Ok()) return err;
    out = static_cast<float>(tmp);
    return ErrorInfo::Success();
}

ErrorInfo ReadOptionalUInt32(const JsonValue& obj, std::string_view key, uint32_t& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    int64_t val = 0;
    if (!v->IsNumber() || !TryNumberToInt64(v->numberVal, val) || val < 0 || val > 0xFFFFFFFFll) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Expected non-negative integer for field '" + std::string(key) + "'.");
    }
    out = static_cast<uint32_t>(val);
    return ErrorInfo::Success();
}

ErrorInfo ReadOptionalColorHex(const JsonValue& obj, std::string_view key, uint32_t& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsString()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Expected hex color string for field '" + std::string(key) + "'.");
    }
    uint32_t parsed = 0;
    if (!ParseRgbHex(v->stringVal, parsed)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Invalid hex color for field '" + std::string(key) + "'.");
    }
    out = parsed;
    return ErrorInfo::Success();
}

template <typename EnumT, typename ParserFn>
ErrorInfo ReadOptionalEnum(const JsonValue& obj, std::string_view key, EnumT& out, ParserFn parser) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsString()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Expected string enum for field '" + std::string(key) + "'.");
    }
    if (!parser(v->stringVal, out)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Unknown value '" + v->stringVal + "' for field '" + std::string(key) + "'.");
    }
    return ErrorInfo::Success();
}

JsonValue RectToJson(const NormalizedRect2D& r) {
    JsonValue o = JsonValue::MakeObject();
    o["left"] = JsonValue::MakeNumber(r.left);
    o["top"] = JsonValue::MakeNumber(r.top);
    o["width"] = JsonValue::MakeNumber(r.width);
    o["height"] = JsonValue::MakeNumber(r.height);
    return o;
}

ErrorInfo ParseRectJson(const JsonValue& obj, NormalizedRect2D& out) {
    if (!obj.IsObject()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Expected object for normalized rect.");
    }
    ErrorInfo err = ReadOptionalDouble(obj, "left", out.left);
    if (!err.Ok()) return err;
    err = ReadOptionalDouble(obj, "top", out.top);
    if (!err.Ok()) return err;
    err = ReadOptionalDouble(obj, "width", out.width);
    if (!err.Ok()) return err;
    return ReadOptionalDouble(obj, "height", out.height);
}

} // namespace

const char* ToString(PresetTransitionEasing easing) noexcept {
    switch (easing) {
        case PresetTransitionEasing::Linear: return "linear";
        case PresetTransitionEasing::SmoothStep: return "smoothstep";
        case PresetTransitionEasing::CubicInOut: return "cubic_in_out";
        case PresetTransitionEasing::QuinticInOut: return "quintic_in_out";
    }
    return "cubic_in_out";
}

bool ParsePresetTransitionEasing(const std::string& text, PresetTransitionEasing& out) noexcept {
    const std::string lower = ToLowerAscii(text);
    if (lower == "linear") { out = PresetTransitionEasing::Linear; return true; }
    if (lower == "smoothstep") { out = PresetTransitionEasing::SmoothStep; return true; }
    if (lower == "cubic_in_out" || lower == "cubic") { out = PresetTransitionEasing::CubicInOut; return true; }
    if (lower == "quintic_in_out" || lower == "quintic") { out = PresetTransitionEasing::QuinticInOut; return true; }
    return false;
}

ErrorInfo ValidateScenePresetId(const std::string& id) {
    if (id.empty() || id.size() > 64u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Scene preset id must be 1..64 ASCII characters.");
    }
    for (unsigned char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') ||
                        c == '_' || c == '-';
        if (!ok) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "Scene preset id may only contain [A-Za-z0-9_-].");
        }
    }
    return ErrorInfo::Success();
}

ErrorInfo ValidateScenePreset(const ScenePreset& preset) {
    if (preset.schemaVersion <= 0 || preset.schemaVersion > kScenePresetSchemaVersion) {
        return ErrorInfo::Make(
            ErrorCode::SchemaUnsupported,
            "Unsupported scene preset schemaVersion: " + std::to_string(preset.schemaVersion));
    }
    ErrorInfo err = ValidateScenePresetId(preset.id);
    if (!err.Ok()) return err;
    if (preset.name.empty() || preset.name.size() > 128u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Scene preset name must be 1..128 bytes.");
    }
    err = ValidateCanvasLayoutConfig(preset.canvas);
    if (!err.Ok()) return err;
    err = ValidateCanvasBackgroundConfig(preset.background);
    if (!err.Ok()) return err;
    err = ValidateCardLayoutSettings(preset.card);
    if (!err.Ok()) return err;
    err = ValidateMockupSettings(preset.mockup);
    if (!err.Ok()) return err;
    err = ValidateCameraPostLayout(preset.camera);
    if (!err.Ok()) return err;
    err = ValidateCameraBeautySettings(preset.beauty);
    if (!err.Ok()) return err;
    if (!preset.extensions.IsObject() && !preset.extensions.IsNull()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Scene preset extensions must be a JSON object.");
    }
    return ErrorInfo::Success();
}

JsonValue ScenePresetToJson(const ScenePreset& preset) {
    JsonValue root = JsonValue::MakeObject();
    root["schemaVersion"] = JsonValue::MakeNumber(static_cast<double>(preset.schemaVersion));
    root["id"] = JsonValue::MakeString(preset.id);
    root["name"] = JsonValue::MakeString(preset.name);
    root["isDefaultForNewRecordings"] = JsonValue::MakeBool(preset.isDefaultForNewRecordings);
    if (!preset.createdAtUtc.empty()) {
        root["createdAtUtc"] = JsonValue::MakeString(preset.createdAtUtc);
    }
    if (!preset.updatedAtUtc.empty()) {
        root["updatedAtUtc"] = JsonValue::MakeString(preset.updatedAtUtc);
    }

    // Canvas
    JsonValue canvas = JsonValue::MakeObject();
    canvas["aspectPreset"] = JsonValue::MakeString(ToString(preset.canvas.aspectPreset));
    canvas["customWidth"] = JsonValue::MakeNumber(static_cast<double>(preset.canvas.customWidth));
    canvas["customHeight"] = JsonValue::MakeNumber(static_cast<double>(preset.canvas.customHeight));
    canvas["customAspectWidth"] = JsonValue::MakeNumber(preset.canvas.customAspectWidth);
    canvas["customAspectHeight"] = JsonValue::MakeNumber(preset.canvas.customAspectHeight);
    canvas["paddingRatio"] = JsonValue::MakeNumber(preset.canvas.paddingRatio);
    JsonValue crop = JsonValue::MakeObject();
    crop["scope"] = JsonValue::MakeString(ToString(preset.canvas.crop.scope));
    if (!preset.canvas.crop.sourceId.empty()) crop["sourceId"] = JsonValue::MakeString(preset.canvas.crop.sourceId);
    if (!preset.canvas.crop.clipId.empty()) crop["clipId"] = JsonValue::MakeString(preset.canvas.crop.clipId);
    crop["rect"] = RectToJson(preset.canvas.crop.rect);
    canvas["crop"] = std::move(crop);
    root["canvas"] = std::move(canvas);

    // Background
    JsonValue bg = JsonValue::MakeObject();
    bg["kind"] = JsonValue::MakeString(ToString(preset.background.kind));
    bg["solidColor"] = JsonValue::MakeString(FormatRgbHex(preset.background.solidColorRgba));
    bg["gradientStart"] = JsonValue::MakeString(FormatRgbHex(preset.background.gradientStartRgba));
    bg["gradientEnd"] = JsonValue::MakeString(FormatRgbHex(preset.background.gradientEndRgba));
    bg["gradientAngleDeg"] = JsonValue::MakeNumber(preset.background.gradientAngleDeg);

    JsonValue pat = JsonValue::MakeObject();
    pat["type"] = JsonValue::MakeString(ToString(preset.background.pattern.type));
    pat["density"] = JsonValue::MakeNumber(preset.background.pattern.density);
    pat["opacity"] = JsonValue::MakeNumber(preset.background.pattern.opacity);
    pat["useCustomColors"] = JsonValue::MakeBool(preset.background.pattern.useCustomColors);
    pat["baseColor"] = JsonValue::MakeString(FormatRgbHex(preset.background.pattern.baseColorRgba));
    pat["patternColor"] = JsonValue::MakeString(FormatRgbHex(preset.background.pattern.patternColorRgba));
    bg["pattern"] = std::move(pat);

    JsonValue dyn = JsonValue::MakeObject();
    dyn["type"] = JsonValue::MakeString(ToString(preset.background.dynamic.type));
    dyn["speed"] = JsonValue::MakeNumber(preset.background.dynamic.speed);
    dyn["density"] = JsonValue::MakeNumber(preset.background.dynamic.density);
    dyn["opacity"] = JsonValue::MakeNumber(preset.background.dynamic.opacity);
    dyn["colorA"] = JsonValue::MakeString(FormatRgbHex(preset.background.dynamic.colorARgba));
    dyn["colorB"] = JsonValue::MakeString(FormatRgbHex(preset.background.dynamic.colorBRgba));
    dyn["colorC"] = JsonValue::MakeString(FormatRgbHex(preset.background.dynamic.colorCRgba));
    bg["dynamic"] = std::move(dyn);

    JsonValue media = JsonValue::MakeObject();
    media["filePath"] = JsonValue::MakeString(preset.background.media.filePathUtf8);
    media["fitMode"] = JsonValue::MakeString(ToString(preset.background.media.fitMode));
    media["loopEnabled"] = JsonValue::MakeBool(preset.background.media.loopEnabled);
    media["timeOffsetSec"] = JsonValue::MakeNumber(preset.background.media.timeOffsetSec);
    media["playbackRate"] = JsonValue::MakeNumber(preset.background.media.playbackRate);
    media["tileScale"] = JsonValue::MakeNumber(preset.background.media.tileScale);
    bg["media"] = std::move(media);

    if (!preset.background.windowsWallpaperPathUtf8.empty()) {
        bg["windowsWallpaperPath"] = JsonValue::MakeString(preset.background.windowsWallpaperPathUtf8);
    }
    root["background"] = std::move(bg);

    // Card layout
    JsonValue card = JsonValue::MakeObject();
    card["paddingRatio"] = JsonValue::MakeNumber(preset.card.paddingRatio);
    card["scale"] = JsonValue::MakeNumber(preset.card.scale);
    card["offsetX"] = JsonValue::MakeNumber(preset.card.offsetX);
    card["offsetY"] = JsonValue::MakeNumber(preset.card.offsetY);
    card["cornerRadiusPx"] = JsonValue::MakeNumber(preset.card.cornerRadiusPx);
    card["borderWidthPx"] = JsonValue::MakeNumber(preset.card.borderWidthPx);
    card["borderColor"] = JsonValue::MakeString(FormatRgbHex(preset.card.borderColorRgba));
    card["shadowIntensity"] = JsonValue::MakeNumber(preset.card.shadowIntensity);
    card["shadowBlurRadiusPx"] = JsonValue::MakeNumber(preset.card.shadowBlurRadiusPx);
    card["shadowOffsetYPx"] = JsonValue::MakeNumber(preset.card.shadowOffsetYPx);
    card["backgroundBlurRadiusPx"] = JsonValue::MakeNumber(preset.card.backgroundBlurRadiusPx);
    root["card"] = std::move(card);

    // Mockup frame
    JsonValue mockup = JsonValue::MakeObject();
    mockup["preset"] = JsonValue::MakeString(ToString(preset.mockup.preset));
    mockup["windowTitle"] = JsonValue::MakeString(preset.mockup.windowTitle);
    mockup["addressBarText"] = JsonValue::MakeString(preset.mockup.addressBarText);
    mockup["showCaptionControls"] = JsonValue::MakeBool(preset.mockup.showCaptionControls);
    mockup["showStatusIndicator"] = JsonValue::MakeBool(preset.mockup.showStatusIndicator);
    mockup["orientationMode"] = JsonValue::MakeString(ToString(preset.mockup.orientationMode));
    mockup["frameScale"] = JsonValue::MakeNumber(preset.mockup.frameScale);
    mockup["accentColor"] = JsonValue::MakeString(FormatRgbHex(preset.mockup.accentColorRgba));
    root["mockup"] = std::move(mockup);

    // Camera post layout
    JsonValue cam = JsonValue::MakeObject();
    cam["enabled"] = JsonValue::MakeBool(preset.camera.enabled);
    cam["shape"] = JsonValue::MakeString(ToString(preset.camera.shape));
    cam["cornerRadiusRatio"] = JsonValue::MakeNumber(preset.camera.cornerRadiusRatio);
    cam["centerX"] = JsonValue::MakeNumber(preset.camera.centerX);
    cam["centerY"] = JsonValue::MakeNumber(preset.camera.centerY);
    cam["sizeRatio"] = JsonValue::MakeNumber(preset.camera.sizeRatio);
    cam["opacity"] = JsonValue::MakeNumber(preset.camera.opacity);
    cam["mirrorHorizontal"] = JsonValue::MakeBool(preset.camera.mirrorHorizontal);
    cam["borderWidthPx"] = JsonValue::MakeNumber(preset.camera.borderWidthPx);
    cam["borderColor"] = JsonValue::MakeString(FormatRgbHex(preset.camera.borderColorRgba));
    cam["shadowIntensity"] = JsonValue::MakeNumber(preset.camera.shadowIntensity);

    JsonValue framing = JsonValue::MakeObject();
    framing["zoom"] = JsonValue::MakeNumber(preset.camera.framing.zoom);
    framing["panX"] = JsonValue::MakeNumber(preset.camera.framing.panX);
    framing["panY"] = JsonValue::MakeNumber(preset.camera.framing.panY);
    cam["framing"] = std::move(framing);

    JsonValue avoid = JsonValue::MakeObject();
    avoid["enabled"] = JsonValue::MakeBool(preset.camera.avoidance.enabled);
    avoid["zoomThreshold"] = JsonValue::MakeNumber(preset.camera.avoidance.zoomThreshold);
    avoid["maxZoomForFullShrink"] = JsonValue::MakeNumber(preset.camera.avoidance.maxZoomForFullShrink);
    avoid["minShrinkScale"] = JsonValue::MakeNumber(preset.camera.avoidance.minShrinkScale);
    avoid["pushAwayFromFocus"] = JsonValue::MakeBool(preset.camera.avoidance.pushAwayFromFocus);
    avoid["safeMarginNorm"] = JsonValue::MakeNumber(preset.camera.avoidance.safeMarginNorm);
    cam["avoidance"] = std::move(avoid);

    JsonValue syncArr = JsonValue::MakeArray();
    for (const auto& anchor : preset.camera.syncCurve.anchors) {
        JsonValue item = JsonValue::MakeObject();
        item["timelineSec"] = JsonValue::MakeNumber(anchor.timelineSec);
        item["offsetSec"] = JsonValue::MakeNumber(anchor.offsetSec);
        syncArr.Push(std::move(item));
    }
    cam["syncAnchors"] = std::move(syncArr);
    root["camera"] = std::move(cam);

    // Camera beauty
    JsonValue beauty = JsonValue::MakeObject();
    beauty["enabled"] = JsonValue::MakeBool(preset.beauty.enabled);
    beauty["smoothStrength"] = JsonValue::MakeNumber(preset.beauty.smoothStrength);
    beauty["brightenStrength"] = JsonValue::MakeNumber(preset.beauty.brightenStrength);
    beauty["spatialSigmaPx"] = JsonValue::MakeNumber(preset.beauty.spatialSigmaPx);
    beauty["rangeSigma"] = JsonValue::MakeNumber(preset.beauty.rangeSigma);
    root["beauty"] = std::move(beauty);

    // Optional cursor style (v0.7 compositor settings)
    if (preset.hasCursorStyle) {
        JsonValue cursor = JsonValue::MakeObject();
        cursor["cursorEnabled"] = JsonValue::MakeBool(preset.cursorStyle.cursorEnabled);
        cursor["cursorShape"] = JsonValue::MakeString(ToString(preset.cursorStyle.cursorShape));
        cursor["cursorScale"] = JsonValue::MakeNumber(preset.cursorStyle.cursorScale);
        cursor["smoothPreset"] = JsonValue::MakeString(ToString(preset.cursorStyle.smoothPreset));
        cursor["idleHideEnabled"] = JsonValue::MakeBool(preset.cursorStyle.idleHideEnabled);
        cursor["idleHideTimeoutSec"] = JsonValue::MakeNumber(preset.cursorStyle.idleHideTimeoutSec);
        cursor["clickEffect"] = JsonValue::MakeString(ToString(preset.cursorStyle.clickEffect));
        cursor["clickColor"] = JsonValue::MakeString(FormatRgbHex(preset.cursorStyle.clickColorRgba));
        cursor["clickOpacity"] = JsonValue::MakeNumber(preset.cursorStyle.clickOpacity);
        cursor["clickRadiusPx"] = JsonValue::MakeNumber(preset.cursorStyle.clickRadiusPx);
        cursor["keyHintsVisible"] = JsonValue::MakeBool(preset.cursorStyle.keyHintsVisible);
        cursor["keyHintFontSize"] = JsonValue::MakeNumber(preset.cursorStyle.keyHintFontSize);
        cursor["keyHintOpacity"] = JsonValue::MakeNumber(preset.cursorStyle.keyHintOpacity);
        cursor["keyHintPosition"] = JsonValue::MakeString(ToString(preset.cursorStyle.keyHintPosition));
        root["cursorStyle"] = std::move(cursor);
    }

    if (preset.extensions.IsObject() && !preset.extensions.objectVal.empty()) {
        root["extensions"] = preset.extensions;
    }

    return root;
}

Result<std::string> SerializeScenePreset(const ScenePreset& preset, int indent) {
    const ErrorInfo err = ValidateScenePreset(preset);
    if (!err.Ok()) {
        return Result<std::string>::Failure(err);
    }
    return Result<std::string>::Success(SerializeJson(ScenePresetToJson(preset), indent));
}

Result<ScenePreset> ParseScenePreset(const std::string& jsonText) {
    JsonValue root;
    std::string parseErr;
    if (!ParseJson(jsonText, root, &parseErr)) {
        return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Invalid JSON: " + parseErr);
    }
    if (!root.IsObject()) {
        return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Scene preset JSON root must be an object.");
    }

    ScenePreset preset{};

    // Strict schemaVersion check (defaults to 1 if omitted for forward/legacy partial compatibility;
    // rejects non-integer, <=0, or > kScenePresetSchemaVersion).
    if (const JsonValue* ver = root.Find("schemaVersion")) {
        int64_t verInt = 0;
        if (!ver->IsNumber() || !TryNumberToInt64(ver->numberVal, verInt)) {
            return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "schemaVersion must be an integer.");
        }
        if (verInt <= 0 || verInt > kScenePresetSchemaVersion) {
            return Result<ScenePreset>::Failure(
                ErrorCode::SchemaUnsupported,
                "Unsupported scene preset schemaVersion: " + std::to_string(verInt));
        }
        preset.schemaVersion = static_cast<int32_t>(verInt);
    }

    ErrorInfo err = ReadOptionalString(root, "id", preset.id);
    if (!err.Ok()) return Result<ScenePreset>::Failure(err);
    err = ReadOptionalString(root, "name", preset.name);
    if (!err.Ok()) return Result<ScenePreset>::Failure(err);
    err = ReadOptionalBool(root, "isDefaultForNewRecordings", preset.isDefaultForNewRecordings);
    if (!err.Ok()) return Result<ScenePreset>::Failure(err);
    err = ReadOptionalString(root, "createdAtUtc", preset.createdAtUtc);
    if (!err.Ok()) return Result<ScenePreset>::Failure(err);
    err = ReadOptionalString(root, "updatedAtUtc", preset.updatedAtUtc);
    if (!err.Ok()) return Result<ScenePreset>::Failure(err);

    // Canvas
    if (const JsonValue* cv = root.Find("canvas")) {
        if (!cv->IsObject()) {
            return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'canvas' must be an object.");
        }
        err = ReadOptionalEnum(*cv, "aspectPreset", preset.canvas.aspectPreset, ParseCanvasAspectPreset);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalUInt32(*cv, "customWidth", preset.canvas.customWidth);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalUInt32(*cv, "customHeight", preset.canvas.customHeight);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*cv, "customAspectWidth", preset.canvas.customAspectWidth);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*cv, "customAspectHeight", preset.canvas.customAspectHeight);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*cv, "paddingRatio", preset.canvas.paddingRatio);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        if (const JsonValue* cr = cv->Find("crop")) {
            if (!cr->IsObject()) {
                return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'canvas.crop' must be an object.");
            }
            err = ReadOptionalEnum(*cr, "scope", preset.canvas.crop.scope, ParseCropScope);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalString(*cr, "sourceId", preset.canvas.crop.sourceId);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalString(*cr, "clipId", preset.canvas.crop.clipId);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            if (const JsonValue* r = cr->Find("rect")) {
                err = ParseRectJson(*r, preset.canvas.crop.rect);
                if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            }
        }
    }

    // Background
    if (const JsonValue* bg = root.Find("background")) {
        if (!bg->IsObject()) {
            return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'background' must be an object.");
        }
        err = ReadOptionalEnum(*bg, "kind", preset.background.kind, ParseBackgroundKind);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalColorHex(*bg, "solidColor", preset.background.solidColorRgba);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalColorHex(*bg, "gradientStart", preset.background.gradientStartRgba);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalColorHex(*bg, "gradientEnd", preset.background.gradientEndRgba);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalFloat(*bg, "gradientAngleDeg", preset.background.gradientAngleDeg);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalString(*bg, "windowsWallpaperPath", preset.background.windowsWallpaperPathUtf8);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);

        if (const JsonValue* pat = bg->Find("pattern")) {
            if (!pat->IsObject()) {
                return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'background.pattern' must be an object.");
            }
            err = ReadOptionalEnum(*pat, "type", preset.background.pattern.type, ParseBackgroundPatternType);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalFloat(*pat, "density", preset.background.pattern.density);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalFloat(*pat, "opacity", preset.background.pattern.opacity);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalBool(*pat, "useCustomColors", preset.background.pattern.useCustomColors);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalColorHex(*pat, "baseColor", preset.background.pattern.baseColorRgba);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalColorHex(*pat, "patternColor", preset.background.pattern.patternColorRgba);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        }

        if (const JsonValue* dyn = bg->Find("dynamic")) {
            if (!dyn->IsObject()) {
                return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'background.dynamic' must be an object.");
            }
            err = ReadOptionalEnum(*dyn, "type", preset.background.dynamic.type, ParseDynamicBackgroundType);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalFloat(*dyn, "speed", preset.background.dynamic.speed);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalFloat(*dyn, "density", preset.background.dynamic.density);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalFloat(*dyn, "opacity", preset.background.dynamic.opacity);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalColorHex(*dyn, "colorA", preset.background.dynamic.colorARgba);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalColorHex(*dyn, "colorB", preset.background.dynamic.colorBRgba);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalColorHex(*dyn, "colorC", preset.background.dynamic.colorCRgba);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        }

        if (const JsonValue* media = bg->Find("media")) {
            if (!media->IsObject()) {
                return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'background.media' must be an object.");
            }
            err = ReadOptionalString(*media, "filePath", preset.background.media.filePathUtf8);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalEnum(*media, "fitMode", preset.background.media.fitMode, ParseWallpaperFitMode);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalBool(*media, "loopEnabled", preset.background.media.loopEnabled);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalDouble(*media, "timeOffsetSec", preset.background.media.timeOffsetSec);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalDouble(*media, "playbackRate", preset.background.media.playbackRate);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalFloat(*media, "tileScale", preset.background.media.tileScale);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        }
    }

    // Card
    if (const JsonValue* card = root.Find("card")) {
        if (!card->IsObject()) {
            return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'card' must be an object.");
        }
        err = ReadOptionalDouble(*card, "paddingRatio", preset.card.paddingRatio);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*card, "scale", preset.card.scale);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*card, "offsetX", preset.card.offsetX);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*card, "offsetY", preset.card.offsetY);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*card, "cornerRadiusPx", preset.card.cornerRadiusPx);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*card, "borderWidthPx", preset.card.borderWidthPx);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalColorHex(*card, "borderColor", preset.card.borderColorRgba);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*card, "shadowIntensity", preset.card.shadowIntensity);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*card, "shadowBlurRadiusPx", preset.card.shadowBlurRadiusPx);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*card, "shadowOffsetYPx", preset.card.shadowOffsetYPx);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*card, "backgroundBlurRadiusPx", preset.card.backgroundBlurRadiusPx);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
    }

    // Mockup
    if (const JsonValue* mk = root.Find("mockup")) {
        if (!mk->IsObject()) {
            return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'mockup' must be an object.");
        }
        err = ReadOptionalEnum(*mk, "preset", preset.mockup.preset, ParseMockupPreset);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalString(*mk, "windowTitle", preset.mockup.windowTitle);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalString(*mk, "addressBarText", preset.mockup.addressBarText);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalBool(*mk, "showCaptionControls", preset.mockup.showCaptionControls);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalBool(*mk, "showStatusIndicator", preset.mockup.showStatusIndicator);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalEnum(*mk, "orientationMode", preset.mockup.orientationMode, ParseMockupOrientationMode);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*mk, "frameScale", preset.mockup.frameScale);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalColorHex(*mk, "accentColor", preset.mockup.accentColorRgba);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
    }

    // Camera
    if (const JsonValue* cam = root.Find("camera")) {
        if (!cam->IsObject()) {
            return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'camera' must be an object.");
        }
        err = ReadOptionalBool(*cam, "enabled", preset.camera.enabled);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalEnum(*cam, "shape", preset.camera.shape, ParseCameraShapePreset);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*cam, "cornerRadiusRatio", preset.camera.cornerRadiusRatio);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*cam, "centerX", preset.camera.centerX);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*cam, "centerY", preset.camera.centerY);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*cam, "sizeRatio", preset.camera.sizeRatio);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*cam, "opacity", preset.camera.opacity);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalBool(*cam, "mirrorHorizontal", preset.camera.mirrorHorizontal);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*cam, "borderWidthPx", preset.camera.borderWidthPx);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalColorHex(*cam, "borderColor", preset.camera.borderColorRgba);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalDouble(*cam, "shadowIntensity", preset.camera.shadowIntensity);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);

        if (const JsonValue* fr = cam->Find("framing")) {
            if (!fr->IsObject()) {
                return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'camera.framing' must be an object.");
            }
            err = ReadOptionalDouble(*fr, "zoom", preset.camera.framing.zoom);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalDouble(*fr, "panX", preset.camera.framing.panX);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalDouble(*fr, "panY", preset.camera.framing.panY);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        }

        if (const JsonValue* av = cam->Find("avoidance")) {
            if (!av->IsObject()) {
                return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'camera.avoidance' must be an object.");
            }
            err = ReadOptionalBool(*av, "enabled", preset.camera.avoidance.enabled);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalDouble(*av, "zoomThreshold", preset.camera.avoidance.zoomThreshold);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalDouble(*av, "maxZoomForFullShrink", preset.camera.avoidance.maxZoomForFullShrink);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalDouble(*av, "minShrinkScale", preset.camera.avoidance.minShrinkScale);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalBool(*av, "pushAwayFromFocus", preset.camera.avoidance.pushAwayFromFocus);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
            err = ReadOptionalDouble(*av, "safeMarginNorm", preset.camera.avoidance.safeMarginNorm);
            if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        }

        if (const JsonValue* anchors = cam->Find("syncAnchors")) {
            if (!anchors->IsArray()) {
                return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'camera.syncAnchors' must be an array.");
            }
            preset.camera.syncCurve.anchors.clear();
            for (const auto& item : anchors->arrayVal) {
                if (!item.IsObject()) {
                    return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Each syncAnchor must be an object.");
                }
                CameraSyncAnchor anchor{};
                err = ReadOptionalDouble(item, "timelineSec", anchor.timelineSec);
                if (!err.Ok()) return Result<ScenePreset>::Failure(err);
                err = ReadOptionalDouble(item, "offsetSec", anchor.offsetSec);
                if (!err.Ok()) return Result<ScenePreset>::Failure(err);
                preset.camera.syncCurve.anchors.push_back(anchor);
            }
        }
    }

    // Beauty
    if (const JsonValue* bt = root.Find("beauty")) {
        if (!bt->IsObject()) {
            return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'beauty' must be an object.");
        }
        err = ReadOptionalBool(*bt, "enabled", preset.beauty.enabled);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalFloat(*bt, "smoothStrength", preset.beauty.smoothStrength);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalFloat(*bt, "brightenStrength", preset.beauty.brightenStrength);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalFloat(*bt, "spatialSigmaPx", preset.beauty.spatialSigmaPx);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalFloat(*bt, "rangeSigma", preset.beauty.rangeSigma);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
    }

    // Optional cursor style
    if (const JsonValue* cs = root.Find("cursorStyle")) {
        if (!cs->IsObject()) {
            return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'cursorStyle' must be an object.");
        }
        preset.hasCursorStyle = true;
        err = ReadOptionalBool(*cs, "cursorEnabled", preset.cursorStyle.cursorEnabled);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalEnum(*cs, "cursorShape", preset.cursorStyle.cursorShape, ParseCursorShapeOverride);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalFloat(*cs, "cursorScale", preset.cursorStyle.cursorScale);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalEnum(*cs, "smoothPreset", preset.cursorStyle.smoothPreset, ParseCursorSmoothPreset);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalBool(*cs, "idleHideEnabled", preset.cursorStyle.idleHideEnabled);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalFloat(*cs, "idleHideTimeoutSec", preset.cursorStyle.idleHideTimeoutSec);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalEnum(*cs, "clickEffect", preset.cursorStyle.clickEffect, ParseClickEffectStyle);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalColorHex(*cs, "clickColor", preset.cursorStyle.clickColorRgba);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalFloat(*cs, "clickOpacity", preset.cursorStyle.clickOpacity);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalFloat(*cs, "clickRadiusPx", preset.cursorStyle.clickRadiusPx);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalBool(*cs, "keyHintsVisible", preset.cursorStyle.keyHintsVisible);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalFloat(*cs, "keyHintFontSize", preset.cursorStyle.keyHintFontSize);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalFloat(*cs, "keyHintOpacity", preset.cursorStyle.keyHintOpacity);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
        err = ReadOptionalEnum(*cs, "keyHintPosition", preset.cursorStyle.keyHintPosition, ParseKeyHintPosition);
        if (!err.Ok()) return Result<ScenePreset>::Failure(err);
    }

    if (const JsonValue* ext = root.Find("extensions")) {
        if (!ext->IsObject()) {
            return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Field 'extensions' must be an object.");
        }
        preset.extensions = *ext;
    }

    err = ValidateScenePreset(preset);
    if (!err.Ok()) {
        return Result<ScenePreset>::Failure(err);
    }
    return Result<ScenePreset>::Success(std::move(preset));
}

std::string GetScenePresetsDirUtf8(const std::string& profileRootOverrideUtf8) {
    if (!profileRootOverrideUtf8.empty()) {
        const std::filesystem::path p = PathFromUtf8(profileRootOverrideUtf8) / L".mortalsc" / L"presets";
        return PathToUtf8(p);
    }
    const std::filesystem::path p = PathFromUtf8(GetConfigDirUtf8()) / L"presets";
    return PathToUtf8(p);
}

Result<std::string> BuildScenePresetFilePathUtf8(
    const std::string& presetId,
    const std::string& presetsDirUtf8)
{
    const ErrorInfo idErr = ValidateScenePresetId(presetId);
    if (!idErr.Ok()) {
        return Result<std::string>::Failure(idErr);
    }
    if (presetsDirUtf8.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "Presets directory path is empty.");
    }
    const std::filesystem::path p = PathFromUtf8(presetsDirUtf8) / PathFromUtf8(presetId + ".json");
    return Result<std::string>::Success(PathToUtf8(p));
}

ErrorInfo SaveScenePresetToDirectory(
    const ScenePreset& preset,
    const std::string& presetsDirUtf8)
{
    const auto pathRes = BuildScenePresetFilePathUtf8(preset.id, presetsDirUtf8);
    if (!pathRes.Ok()) {
        return pathRes.error;
    }
    const auto serialized = SerializeScenePreset(preset, 2);
    if (!serialized.Ok()) {
        return serialized.error;
    }
    return WriteLocalTextFileUtf8(pathRes.value, serialized.value);
}

Result<ScenePreset> LoadScenePresetFromFile(const std::string& filePathUtf8) {
    if (filePathUtf8.empty()) {
        return Result<ScenePreset>::Failure(ErrorCode::InvalidArgument, "Preset file path is empty.");
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(PathFromUtf8(filePathUtf8), ec)) {
        return Result<ScenePreset>::Failure(ErrorCode::IoError, "Preset file does not exist.");
    }
    const auto readRes = ReadLocalTextFileUtf8(filePathUtf8);
    if (!readRes.Ok()) {
        return Result<ScenePreset>::Failure(readRes.error);
    }
    return ParseScenePreset(readRes.value);
}

Result<std::vector<ScenePreset>> ListScenePresetsInDirectory(
    const std::string& presetsDirUtf8,
    std::vector<std::string>* outSkippedInvalidFiles)
{
    std::vector<ScenePreset> presets;
    if (outSkippedInvalidFiles) {
        outSkippedInvalidFiles->clear();
    }
    if (presetsDirUtf8.empty()) {
        return Result<std::vector<ScenePreset>>::Failure(ErrorCode::InvalidArgument, "Presets directory path is empty.");
    }
    const std::filesystem::path dirPath = PathFromUtf8(presetsDirUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(dirPath, ec)) {
        return Result<std::vector<ScenePreset>>::Success(std::move(presets));
    }
    if (!std::filesystem::is_directory(dirPath, ec)) {
        return Result<std::vector<ScenePreset>>::Failure(ErrorCode::IoError, "Presets path is not a directory.");
    }

    for (const auto& entry : std::filesystem::directory_iterator(dirPath, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        if (ToLowerAscii(PathToUtf8(entry.path().extension())) != ".json") continue;
        const std::string fileUtf8 = PathToUtf8(entry.path());
        auto loaded = LoadScenePresetFromFile(fileUtf8);
        if (loaded.Ok()) {
            presets.push_back(std::move(loaded.value));
        } else if (outSkippedInvalidFiles) {
            outSkippedInvalidFiles->push_back(fileUtf8);
        }
    }

    std::sort(
        presets.begin(),
        presets.end(),
        [](const ScenePreset& a, const ScenePreset& b) { return a.id < b.id; });
    return Result<std::vector<ScenePreset>>::Success(std::move(presets));
}

ErrorInfo DeleteScenePresetInDirectory(
    const std::string& presetId,
    const std::string& presetsDirUtf8)
{
    const auto pathRes = BuildScenePresetFilePathUtf8(presetId, presetsDirUtf8);
    if (!pathRes.Ok()) {
        return pathRes.error;
    }
    std::error_code ec;
    std::filesystem::remove(PathFromUtf8(pathRes.value), ec);
    if (ec) {
        return ErrorInfo::Make(ErrorCode::IoError, "Failed to delete scene preset file.");
    }
    return ErrorInfo::Success();
}

double ApplyTransitionEasing(double t, PresetTransitionEasing easing) noexcept {
    const double x = std::clamp(std::isfinite(t) ? t : 0.0, 0.0, 1.0);
    switch (easing) {
        case PresetTransitionEasing::Linear:
            return x;
        case PresetTransitionEasing::SmoothStep:
            return x * x * (3.0 - 2.0 * x);
        case PresetTransitionEasing::CubicInOut:
            return (x < 0.5) ? (4.0 * x * x * x) : (1.0 - std::pow(-2.0 * x + 2.0, 3.0) * 0.5);
        case PresetTransitionEasing::QuinticInOut:
            return (x < 0.5) ? (16.0 * x * x * x * x * x) : (1.0 - std::pow(-2.0 * x + 2.0, 5.0) * 0.5);
    }
    return x;
}

double EvaluateCutTransitionWeight(
    double timeSec,
    double cutTimeSec,
    const PresetTransitionConfig& transition) noexcept
{
    if (!std::isfinite(timeSec) || !std::isfinite(cutTimeSec)) {
        return 0.0;
    }
    const double dur = std::clamp(std::isfinite(transition.durationSec) ? transition.durationSec : 0.0, 0.0, 5.0);
    if (dur <= 1e-9) {
        return (timeSec >= cutTimeSec) ? 1.0 : 0.0;
    }
    const double start = cutTimeSec - dur * 0.5;
    const double raw = (timeSec - start) / dur;
    return ApplyTransitionEasing(raw, transition.easing);
}

InterpolatedSceneStyle InterpolateScenePresets(
    const ScenePreset& fromPreset,
    const ScenePreset& toPreset,
    double rawWeight,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    uint32_t cameraSourceWidth,
    uint32_t cameraSourceHeight,
    PresetTransitionEasing easing) noexcept
{
    const double w = ApplyTransitionEasing(rawWeight, easing);
    auto lerpD = [w](double a, double b) noexcept { return a + (b - a) * w; };
    auto lerpF = [w](float a, float b) noexcept { return a + (b - a) * static_cast<float>(w); };

    InterpolatedSceneStyle out{};
    out.weight = w;
    out.fromDiscreteWeight = 1.0 - w;
    out.toDiscreteWeight = w;
    out.fromPresetId = fromPreset.id;
    out.toPresetId = toPreset.id;

    // Crop rect
    out.cropRect = NormalizedRect2D{
        lerpD(fromPreset.canvas.crop.rect.left, toPreset.canvas.crop.rect.left),
        lerpD(fromPreset.canvas.crop.rect.top, toPreset.canvas.crop.rect.top),
        lerpD(fromPreset.canvas.crop.rect.width, toPreset.canvas.crop.rect.width),
        lerpD(fromPreset.canvas.crop.rect.height, toPreset.canvas.crop.rect.height)};

    // Card layout
    out.card.paddingRatio = lerpD(fromPreset.card.paddingRatio, toPreset.card.paddingRatio);
    out.card.scale = lerpD(fromPreset.card.scale, toPreset.card.scale);
    out.card.offsetX = lerpD(fromPreset.card.offsetX, toPreset.card.offsetX);
    out.card.offsetY = lerpD(fromPreset.card.offsetY, toPreset.card.offsetY);
    out.card.cornerRadiusPx = lerpD(fromPreset.card.cornerRadiusPx, toPreset.card.cornerRadiusPx);
    out.card.borderWidthPx = lerpD(fromPreset.card.borderWidthPx, toPreset.card.borderWidthPx);
    out.card.borderColorRgba = LerpRgbaColor(fromPreset.card.borderColorRgba, toPreset.card.borderColorRgba, w);
    out.card.shadowIntensity = lerpD(fromPreset.card.shadowIntensity, toPreset.card.shadowIntensity);
    out.card.shadowBlurRadiusPx = lerpD(fromPreset.card.shadowBlurRadiusPx, toPreset.card.shadowBlurRadiusPx);
    out.card.shadowOffsetYPx = lerpD(fromPreset.card.shadowOffsetYPx, toPreset.card.shadowOffsetYPx);
    out.card.backgroundBlurRadiusPx = lerpD(fromPreset.card.backgroundBlurRadiusPx, toPreset.card.backgroundBlurRadiusPx);

    // Background (continuous params interpolated; discrete mode switches at midpoint with blend weights)
    out.background = (w < 0.5) ? fromPreset.background : toPreset.background;
    out.background.solidColorRgba = LerpRgbaColor(fromPreset.background.solidColorRgba, toPreset.background.solidColorRgba, w);
    out.background.gradientStartRgba = LerpRgbaColor(fromPreset.background.gradientStartRgba, toPreset.background.gradientStartRgba, w);
    out.background.gradientEndRgba = LerpRgbaColor(fromPreset.background.gradientEndRgba, toPreset.background.gradientEndRgba, w);
    out.background.gradientAngleDeg = lerpF(fromPreset.background.gradientAngleDeg, toPreset.background.gradientAngleDeg);
    out.background.pattern.density = lerpF(fromPreset.background.pattern.density, toPreset.background.pattern.density);
    out.background.pattern.opacity = lerpF(fromPreset.background.pattern.opacity, toPreset.background.pattern.opacity);
    out.background.pattern.baseColorRgba = LerpRgbaColor(fromPreset.background.pattern.baseColorRgba, toPreset.background.pattern.baseColorRgba, w);
    out.background.pattern.patternColorRgba = LerpRgbaColor(fromPreset.background.pattern.patternColorRgba, toPreset.background.pattern.patternColorRgba, w);
    out.background.dynamic.speed = lerpF(fromPreset.background.dynamic.speed, toPreset.background.dynamic.speed);
    out.background.dynamic.density = lerpF(fromPreset.background.dynamic.density, toPreset.background.dynamic.density);
    out.background.dynamic.opacity = lerpF(fromPreset.background.dynamic.opacity, toPreset.background.dynamic.opacity);
    out.background.dynamic.colorARgba = LerpRgbaColor(fromPreset.background.dynamic.colorARgba, toPreset.background.dynamic.colorARgba, w);
    out.background.dynamic.colorBRgba = LerpRgbaColor(fromPreset.background.dynamic.colorBRgba, toPreset.background.dynamic.colorBRgba, w);
    out.background.dynamic.colorCRgba = LerpRgbaColor(fromPreset.background.dynamic.colorCRgba, toPreset.background.dynamic.colorCRgba, w);

    // Mockup
    out.mockup = (w < 0.5) ? fromPreset.mockup : toPreset.mockup;
    out.mockup.frameScale = lerpD(fromPreset.mockup.frameScale, toPreset.mockup.frameScale);
    out.mockup.accentColorRgba = LerpRgbaColor(fromPreset.mockup.accentColorRgba, toPreset.mockup.accentColorRgba, w);

    // Camera geometry (smooth continuous transition, including FullScreen <-> PiP)
    const EvaluatedCameraGeometry fromCam = EvaluateCameraGeometry(
        fromPreset.camera, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight);
    const EvaluatedCameraGeometry toCam = EvaluateCameraGeometry(
        toPreset.camera, canvasWidth, canvasHeight, cameraSourceWidth, cameraSourceHeight);
    out.cameraGeometry = InterpolateCameraGeometry(fromCam, toCam, w, canvasWidth, canvasHeight);

    // Camera beauty (ramping smoothly from 0 if one side is disabled)
    const float fromSmooth = fromPreset.beauty.enabled ? fromPreset.beauty.smoothStrength : 0.0f;
    const float toSmooth = toPreset.beauty.enabled ? toPreset.beauty.smoothStrength : 0.0f;
    const float fromBright = fromPreset.beauty.enabled ? fromPreset.beauty.brightenStrength : 0.0f;
    const float toBright = toPreset.beauty.enabled ? toPreset.beauty.brightenStrength : 0.0f;
    out.beauty.smoothStrength = lerpF(fromSmooth, toSmooth);
    out.beauty.brightenStrength = lerpF(fromBright, toBright);
    out.beauty.spatialSigmaPx = lerpF(fromPreset.beauty.spatialSigmaPx, toPreset.beauty.spatialSigmaPx);
    out.beauty.rangeSigma = lerpF(fromPreset.beauty.rangeSigma, toPreset.beauty.rangeSigma);
    out.beauty.enabled = (out.beauty.smoothStrength > 1e-4f || out.beauty.brightenStrength > 1e-4f);

    return out;
}

} // namespace mortalsc
