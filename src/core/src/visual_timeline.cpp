#include "mortalsc/visual_timeline.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/cursor_motion.h"
#include "mortalsc/edit_timeline.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace mortalsc {

namespace {

int64_t Round100ns(double v) noexcept {
    return static_cast<int64_t>(std::llround(v));
}

double Clamp01(double v) noexcept {
    if (!std::isfinite(v)) return 0.0;
    return std::clamp(v, 0.0, 1.0);
}

double Smooth01(double x) noexcept {
    x = Clamp01(x);
    return x * x * (3.0 - 2.0 * x);
}

double EaseOutCubic(double p) noexcept {
    p = Clamp01(p);
    const double q = 1.0 - p;
    return 1.0 - q * q * q;
}

double EaseOutBack(double p) noexcept {
    p = Clamp01(p);
    constexpr double c1 = 1.70158;
    constexpr double c3 = c1 + 1.0;
    const double q = p - 1.0;
    return 1.0 + c3 * q * q * q + c1 * q * q;
}

double EaseOutBounce(double p) noexcept {
    p = Clamp01(p);
    constexpr double n1 = 7.5625;
    constexpr double d1 = 2.75;
    if (p < 1.0 / d1) return n1 * p * p;
    if (p < 2.0 / d1) {
        p -= 1.5 / d1;
        return n1 * p * p + 0.75;
    }
    if (p < 2.5 / d1) {
        p -= 2.25 / d1;
        return n1 * p * p + 0.9375;
    }
    p -= 2.625 / d1;
    return n1 * p * p + 0.984375;
}

// Fade factor (smoothstep in/out, 1 in the middle of the clip).
double FadeAt(int64_t t, int64_t start, int64_t end, int64_t fadeIn, int64_t fadeOut) noexcept {
    return VisualClipFadeAt(t, start, end, fadeIn, fadeOut);
}

NormalizedRect2D ClampUnitRect(const NormalizedRect2D& r) noexcept {
    NormalizedRect2D out = r;
    out.left = Clamp01(out.left);
    out.top = Clamp01(out.top);
    out.width = std::clamp(out.width, 0.0, 1.0 - out.left);
    out.height = std::clamp(out.height, 0.0, 1.0 - out.top);
    return out;
}

bool RectIsFinite(const NormalizedRect2D& r) noexcept {
    return std::isfinite(r.left) && std::isfinite(r.top) && std::isfinite(r.width) && std::isfinite(r.height);
}

bool RectIsUnit(const NormalizedRect2D& r) noexcept {
    return RectIsFinite(r) && r.width > 0.0 && r.height > 0.0 &&
        r.left >= 0.0 && r.top >= 0.0 && r.Right() <= 1.0 + 1e-9 && r.Bottom() <= 1.0 + 1e-9;
}

// Signed distance (px, negative inside) to a rounded rectangle (cornerRadius
// in [0, 0.5) = fraction of half the shorter side, 0.5 -> full capsule) or an
// ellipse (>= 0.5). The capsule limit meets the ellipse variant without a
// jump: both put the corner arc at the full half shorter side.
double ShapeSignedDistance(const NormalizedRect2D& rectPx, double cornerRadius, double px, double py) noexcept {
    const double hx = std::max(0.5, rectPx.width * 0.5);
    const double hy = std::max(0.5, rectPx.height * 0.5);
    const double x = px - rectPx.CenterX();
    const double y = py - rectPx.CenterY();
    if (cornerRadius >= 0.5) {
        const double nx = x / hx;
        const double ny = y / hy;
        const double k0 = std::sqrt(nx * nx + ny * ny);
        if (k0 < 1e-9) return -std::min(hx, hy);
        const double ex = x / (hx * hx);
        const double ey = y / (hy * hy);
        const double k1 = std::sqrt(ex * ex + ey * ey);
        if (k1 < 1e-12) return (k0 - 1.0) * std::min(hx, hy);
        return k0 * (k0 - 1.0) / k1;
    }
    const double r = std::clamp(cornerRadius, 0.0, 0.5) * 2.0 * std::min(hx, hy);
    const double qx = std::fabs(x) - (hx - r);
    const double qy = std::fabs(y) - (hy - r);
    const double ox = std::max(qx, 0.0);
    const double oy = std::max(qy, 0.0);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0) - r;
}

bool IsPackageRelative(const std::string& rel) {
    if (rel.empty()) return false;
    const std::filesystem::path p = PathFromUtf8(rel);
    if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) return false;
    for (const auto& part : p) {
        if (part == L"..") return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Strict JSON readers (same conventions as scene_timeline.cpp)
// ---------------------------------------------------------------------------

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

ErrorInfo ReadOptInt(const JsonValue& obj, std::string_view key, int& out) {
    int64_t parsed = 0;
    const ErrorInfo err = ReadOptInt64(obj, key, parsed);
    if (!err.Ok()) return err;
    if (parsed < std::numeric_limits<int>::min() || parsed > std::numeric_limits<int>::max()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 超出整数范围。");
    }
    out = static_cast<int>(parsed);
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
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "rect 必须为对象。");
    }
    ErrorInfo err = ReadOptDouble(v, "left", out.left);
    if (!err.Ok()) return err;
    err = ReadOptDouble(v, "top", out.top);
    if (!err.Ok()) return err;
    err = ReadOptDouble(v, "width", out.width);
    if (!err.Ok()) return err;
    return ReadOptDouble(v, "height", out.height);
}

// Common time / track / label fields shared by every visual clip family.
template <typename ClipT>
ErrorInfo ReadTimingJson(const JsonValue& item, ClipT& c, const char* what) {
    ErrorInfo err = ReadOptString(item, "id", c.id);
    if (!err.Ok()) return err;
    err = ReadOptInt64(item, "start100ns", c.start100ns);
    if (!err.Ok()) return err;
    err = ReadOptInt64(item, "duration100ns", c.duration100ns);
    if (!err.Ok()) return err;
    err = ReadOptInt(item, "track", c.track);
    if (!err.Ok()) return err;
    const JsonValue* rect = item.Find("rect");
    if (rect) {
        err = ParseRectJsonVal(*rect, c.rect);
        if (!err.Ok()) return err;
    }
    err = ReadOptInt64(item, "fadeIn100ns", c.fadeIn100ns);
    if (!err.Ok()) return err;
    err = ReadOptInt64(item, "fadeOut100ns", c.fadeOut100ns);
    if (!err.Ok()) return err;
    err = ReadOptString(item, "label", c.label);
    if (!err.Ok()) return err;
    (void)what;
    return ErrorInfo::Success();
}

template <typename ClipT>
void WriteTimingJson(JsonValue& item, const ClipT& c) {
    item["id"] = JsonValue::MakeString(c.id);
    item["start100ns"] = JsonValue::MakeNumber(static_cast<double>(c.start100ns));
    item["duration100ns"] = JsonValue::MakeNumber(static_cast<double>(c.duration100ns));
    item["track"] = JsonValue::MakeNumber(static_cast<double>(c.track));
    item["rect"] = RectToJsonVal(c.rect);
    item["fadeIn100ns"] = JsonValue::MakeNumber(static_cast<double>(c.fadeIn100ns));
    item["fadeOut100ns"] = JsonValue::MakeNumber(static_cast<double>(c.fadeOut100ns));
    if (!c.label.empty()) item["label"] = JsonValue::MakeString(c.label);
}

// ---------------------------------------------------------------------------
// Generic helpers over the four clip families
// ---------------------------------------------------------------------------

template <typename ClipT>
void SortClips(std::vector<ClipT>& clips) noexcept {
    std::sort(clips.begin(), clips.end(), [](const ClipT& a, const ClipT& b) {
        if (a.track != b.track) return a.track < b.track;
        if (a.start100ns != b.start100ns) return a.start100ns < b.start100ns;
        if (a.duration100ns != b.duration100ns) return a.duration100ns > b.duration100ns;
        return a.id < b.id;
    });
}

template <typename ClipT>
const ClipT* FindClipIn(const std::vector<ClipT>& clips, const std::string& id) noexcept {
    for (const auto& c : clips) {
        if (c.id == id) return &c;
    }
    return nullptr;
}

template <typename ClipT>
int MaxTrackIn(const std::vector<ClipT>& clips) noexcept {
    int m = -1;
    for (const auto& c : clips) m = std::max(m, c.track);
    return m;
}

// Returns the clip's fade/transition fields scaled by `ratio`, clamped to the new duration.
template <typename ClipT>
void ScaleClipTransitions(ClipT& c, double ratio, int64_t newDur) {
    c.fadeIn100ns = std::min(newDur, std::max<int64_t>(0, Round100ns(static_cast<double>(c.fadeIn100ns) * ratio)));
    c.fadeOut100ns = std::min(newDur, std::max<int64_t>(0, Round100ns(static_cast<double>(c.fadeOut100ns) * ratio)));
    if constexpr (std::is_same_v<ClipT, StickerClip>) {
        c.enterDuration100ns = std::min(newDur, std::max<int64_t>(0, Round100ns(static_cast<double>(c.enterDuration100ns) * ratio)));
        c.exitDuration100ns = std::min(newDur, std::max<int64_t>(0, Round100ns(static_cast<double>(c.exitDuration100ns) * ratio)));
    }
}

template <typename ClipT>
void RemapClips(
    std::vector<ClipT>& clips,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd)
{
    if (!mapPoint || clips.empty()) return;
    const auto& endFn = mapEnd ? mapEnd : mapPoint;
    std::vector<ClipT> kept;
    kept.reserve(clips.size());
    for (auto c : clips) {
        const std::optional<int64_t> ns = mapPoint(c.start100ns);
        const std::optional<int64_t> ne = endFn(c.End100ns());
        if (!ns || !ne) continue;
        const int64_t newStart = std::max<int64_t>(0, *ns);
        const int64_t newDur = *ne - newStart;
        if (newDur < kVisualClipMinDuration100ns) continue;
        const double ratio = (c.duration100ns > 0)
            ? static_cast<double>(newDur) / static_cast<double>(c.duration100ns)
            : 1.0;
        c.start100ns = newStart;
        c.duration100ns = newDur;
        ScaleClipTransitions(c, ratio, newDur);
        kept.push_back(std::move(c));
    }
    clips = std::move(kept);
    SortClips(clips);
}

// Validates the fields every family shares. Returns false when the id is
// unusable (empty / duplicate); family-specific fields are checked by caller.
template <typename ClipT>
bool ValidateCommon(
    const ClipT& c,
    const char* what,
    int64_t total,
    std::set<std::string>& used,
    std::vector<ErrorInfo>& problems,
    bool unitRect)
{
    const std::string tag = std::string(what) + " " + (c.id.empty() ? std::string("(无 ID)") : c.id);
    bool ok = true;
    if (c.id.empty()) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, std::string(what) + "片段 ID 不能为空。"));
        ok = false;
    } else if (!used.insert(c.id).second) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, std::string(what) + "片段 ID 重复：" + c.id));
        ok = false;
    }
    if (c.start100ns < 0) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 起点不能为负数。"));
    }
    if (c.duration100ns < kVisualClipMinDuration100ns || c.duration100ns > kVisualClipMaxDuration100ns) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 时长无效。"));
    }
    // End check by subtraction (start + duration could overflow int64 for a
    // malformed file). An empty timeline cannot carry a visual clip at all.
    if (total <= 0) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 所在时间线为空，无法包含视觉片段。"));
    } else if (c.start100ns > total || c.duration100ns > total - c.start100ns) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 超出时间线末尾。"));
    }
    if (c.track < 0 || c.track >= kVisualMaxTracks) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 图层索引必须在 [0, " +
            std::to_string(kVisualMaxTracks - 1) + "] 内。"));
    }
    // Canvas / source boxes may leave the unit square a little (pan / zoom
    // animations) but never by an unbounded amount.
    constexpr double kVisualRectMaxExtent = 10.0;
    const bool rectBad = unitRect
        ? !RectIsUnit(c.rect)
        : (!RectIsFinite(c.rect) || c.rect.width <= 0.0 || c.rect.height <= 0.0 ||
           std::fabs(c.rect.left) > kVisualRectMaxExtent || std::fabs(c.rect.top) > kVisualRectMaxExtent ||
           c.rect.width > kVisualRectMaxExtent || c.rect.height > kVisualRectMaxExtent);
    if (rectBad) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, unitRect
            ? tag + " 的区域必须位于源画面 [0, 1] 归一化范围内。"
            : tag + " 的区域无效（需要有限数值，宽高为正且不超过 10 倍画布）。"));
    }
    if (c.fadeIn100ns < 0 || c.fadeIn100ns > kVisualMaxFade100ns ||
        c.fadeOut100ns < 0 || c.fadeOut100ns > kVisualMaxFade100ns) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 淡入/淡出时长必须在 [0, 5 s] 内。"));
    }
    return ok;
}

void PushRangeProblem(std::vector<ErrorInfo>& problems, const std::string& tag, const char* field, double lo, double hi) {
    problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 的" + field + "必须在 [" +
        std::to_string(lo) + ", " + std::to_string(hi) + "] 范围内。"));
}

template <typename ClipT>
size_t OrganizeFamily(std::vector<ClipT>& clips) {
    std::vector<ClipT*> order;
    order.reserve(clips.size());
    for (auto& c : clips) order.push_back(&c);
    std::sort(order.begin(), order.end(), [](const ClipT* a, const ClipT* b) {
        if (a->start100ns != b->start100ns) return a->start100ns < b->start100ns;
        if (a->duration100ns != b->duration100ns) return a->duration100ns > b->duration100ns;
        return a->id < b->id;
    });
    std::vector<std::vector<std::pair<int64_t, int64_t>>> placedByTrack(static_cast<size_t>(kVisualMaxTracks));
    size_t changed = 0;
    for (ClipT* c : order) {
        const int tr = AssignLowestFreeTrack(c->start100ns, c->End100ns(), placedByTrack);
        placedByTrack[static_cast<size_t>(tr)].push_back({c->start100ns, c->End100ns()});
        if (tr != c->track) {
            c->track = tr;
            ++changed;
        }
    }
    SortClips(clips);
    return changed;
}

// Family trait used by the generic helpers below.
template <typename ClipT> struct VisualFamilyOf;
template <> struct VisualFamilyOf<BlurRegionClip> { static constexpr VisualClipFamily value = VisualClipFamily::Blur; };
template <> struct VisualFamilyOf<SpotlightClip> { static constexpr VisualClipFamily value = VisualClipFamily::Spotlight; };
template <> struct VisualFamilyOf<OverlayVideoClip> { static constexpr VisualClipFamily value = VisualClipFamily::Overlay; };
template <> struct VisualFamilyOf<StickerClip> { static constexpr VisualClipFamily value = VisualClipFamily::Sticker; };

template <typename ClipT>
Result<EditTimeline> AddClip(const EditTimeline& timeline, ClipT clip, std::vector<ClipT> VisualTrack::*member) {
    EditTimeline next = timeline;
    std::vector<ClipT>& list = (next.visual.*member);
    if (clip.id.empty()) clip.id = MakeUniqueVisualClipId(next, VisualFamilyOf<ClipT>::value);
    if (FindClipIn(list, clip.id) != nullptr) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "ID 已存在：" + clip.id);
    }
    list.push_back(std::move(clip));
    return NormalizeEditTimeline(std::move(next));
}

template <typename ClipT>
Result<EditTimeline> UpdateClip(const EditTimeline& timeline, const ClipT& clip, std::vector<ClipT> VisualTrack::*member) {
    EditTimeline next = timeline;
    std::vector<ClipT>& list = (next.visual.*member);
    bool found = false;
    for (auto& c : list) {
        if (c.id == clip.id) {
            c = clip;
            found = true;
            break;
        }
    }
    if (!found) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "视觉图层中不存在 ID 为 \"" + clip.id + "\" 的片段。");
    }
    return NormalizeEditTimeline(std::move(next));
}

template <typename ClipT>
Result<EditTimeline> RemoveClip(const EditTimeline& timeline, const std::string& id, std::vector<ClipT> VisualTrack::*member) {
    EditTimeline next = timeline;
    std::vector<ClipT>& list = (next.visual.*member);
    bool found = false;
    for (auto it = list.begin(); it != list.end(); ++it) {
        if (it->id == id) {
            list.erase(it);
            found = true;
            break;
        }
    }
    if (!found) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "视觉图层中不存在 ID 为 \"" + id + "\" 的片段。");
    }
    return NormalizeEditTimeline(std::move(next));
}

const char* FamilyIdPrefix(VisualClipFamily family) noexcept {
    switch (family) {
        case VisualClipFamily::Blur: return "blur";
        case VisualClipFamily::Spotlight: return "spot";
        case VisualClipFamily::Overlay: return "ovl";
        case VisualClipFamily::Sticker: return "stk";
    }
    return "vis";
}

bool EnumInRange(int v, int maxExclusive) noexcept {
    return v >= 0 && v < maxExclusive;
}

} // namespace

double PrivacyCornerRadiusPx(double cornerRadius, double w, double h) noexcept {
    const double half = 0.5 * (std::max)(0.0, (std::min)(w, h));
    if (!(cornerRadius >= 0.0)) return 0.0;
    if (cornerRadius >= 0.5) return half;   // ellipse (the box outline approximates it)
    return std::clamp(cornerRadius * 2.0, 0.0, 1.0) * half;
}

double LayerCornerRadiusPx(double cornerRadius, double w, double h) noexcept {
    const double half = 0.5 * (std::max)(0.0, (std::min)(w, h));
    if (!(cornerRadius >= 0.0)) return 0.0;
    return std::clamp(cornerRadius, 0.0, 1.0) * half;
}

double VisualClipFadeAt(int64_t t, int64_t start, int64_t end, int64_t fadeIn, int64_t fadeOut) noexcept {
    double f = 1.0;
    if (fadeIn > 0) {
        const double local = static_cast<double>(t - start);
        if (local < static_cast<double>(fadeIn)) f *= Smooth01(local / static_cast<double>(fadeIn));
    }
    if (fadeOut > 0) {
        const double remaining = static_cast<double>(end - t);
        if (remaining < static_cast<double>(fadeOut)) f *= Smooth01(remaining / static_cast<double>(fadeOut));
    }
    return f;
}

// ---------------------------------------------------------------------------
// Enums
// ---------------------------------------------------------------------------

const char* ToString(OverlayMaskShape shape) noexcept {
    switch (shape) {
        case OverlayMaskShape::Rect: return "rect";
        case OverlayMaskShape::Rounded: return "rounded";
        case OverlayMaskShape::Circle: return "circle";
    }
    return "rect";
}

bool ParseOverlayMaskShape(const std::string& text, OverlayMaskShape& out) noexcept {
    if (text == "rect") { out = OverlayMaskShape::Rect; return true; }
    if (text == "rounded") { out = OverlayMaskShape::Rounded; return true; }
    if (text == "circle") { out = OverlayMaskShape::Circle; return true; }
    return false;
}

const char* ToString(StickerAnimation anim) noexcept {
    switch (anim) {
        case StickerAnimation::None: return "none";
        case StickerAnimation::Fade: return "fade";
        case StickerAnimation::Pop: return "pop";
        case StickerAnimation::SlideUp: return "slide_up";
        case StickerAnimation::SlideDown: return "slide_down";
        case StickerAnimation::SlideLeft: return "slide_left";
        case StickerAnimation::SlideRight: return "slide_right";
        case StickerAnimation::ZoomIn: return "zoom_in";
        case StickerAnimation::ZoomOut: return "zoom_out";
        case StickerAnimation::Bounce: return "bounce";
        case StickerAnimation::Spin: return "spin";
        case StickerAnimation::Flip: return "flip";
    }
    return "fade";
}

bool ParseStickerAnimation(const std::string& text, StickerAnimation& out) noexcept {
    if (text == "none") { out = StickerAnimation::None; return true; }
    if (text == "fade") { out = StickerAnimation::Fade; return true; }
    if (text == "pop") { out = StickerAnimation::Pop; return true; }
    if (text == "slide_up") { out = StickerAnimation::SlideUp; return true; }
    if (text == "slide_down") { out = StickerAnimation::SlideDown; return true; }
    if (text == "slide_left") { out = StickerAnimation::SlideLeft; return true; }
    if (text == "slide_right") { out = StickerAnimation::SlideRight; return true; }
    if (text == "zoom_in") { out = StickerAnimation::ZoomIn; return true; }
    if (text == "zoom_out") { out = StickerAnimation::ZoomOut; return true; }
    if (text == "bounce") { out = StickerAnimation::Bounce; return true; }
    if (text == "spin") { out = StickerAnimation::Spin; return true; }
    if (text == "flip") { out = StickerAnimation::Flip; return true; }
    return false;
}

size_t StickerAnimationCount() noexcept {
    return 11u;
}

const char* ToString(VisualClipFamily family) noexcept {
    switch (family) {
        case VisualClipFamily::Blur: return "blur";
        case VisualClipFamily::Spotlight: return "spotlight";
        case VisualClipFamily::Overlay: return "overlay";
        case VisualClipFamily::Sticker: return "sticker";
    }
    return "blur";
}

bool ParseVisualClipFamily(const std::string& text, VisualClipFamily& out) noexcept {
    if (text == "blur") { out = VisualClipFamily::Blur; return true; }
    if (text == "spotlight") { out = VisualClipFamily::Spotlight; return true; }
    if (text == "overlay") { out = VisualClipFamily::Overlay; return true; }
    if (text == "sticker") { out = VisualClipFamily::Sticker; return true; }
    return false;
}

// ---------------------------------------------------------------------------
// Model
// ---------------------------------------------------------------------------

int64_t OverlayVideoClip::SourceTimeAt(int64_t timeline100ns) const noexcept {
    const int64_t local = timeline100ns - start100ns;
    if (local <= 0) return sourceIn100ns;
    return sourceIn100ns + Round100ns(static_cast<double>(local) * speed);
}

const BlurRegionClip* VisualTrack::FindBlurRegion(const std::string& id) const noexcept { return FindClipIn(blurRegions, id); }
const SpotlightClip* VisualTrack::FindSpotlight(const std::string& id) const noexcept { return FindClipIn(spotlights, id); }
const OverlayVideoClip* VisualTrack::FindOverlay(const std::string& id) const noexcept { return FindClipIn(overlays, id); }
const StickerClip* VisualTrack::FindSticker(const std::string& id) const noexcept { return FindClipIn(stickers, id); }

int VisualTrack::MaxTrackInUse(VisualClipFamily family) const noexcept {
    switch (family) {
        case VisualClipFamily::Blur: return MaxTrackIn(blurRegions);
        case VisualClipFamily::Spotlight: return MaxTrackIn(spotlights);
        case VisualClipFamily::Overlay: return MaxTrackIn(overlays);
        case VisualClipFamily::Sticker: return MaxTrackIn(stickers);
    }
    return -1;
}

void VisualTrack::Sort() noexcept {
    SortClips(blurRegions);
    SortClips(spotlights);
    SortClips(overlays);
    SortClips(stickers);
}

bool IsVisualIdentity(const VisualTrack& visual) noexcept {
    return !visual.overlaysAboveCamera && visual.blurRegions.empty() && visual.spotlights.empty() &&
        visual.overlays.empty() && visual.stickers.empty();
}

// ---------------------------------------------------------------------------
// Evaluation
// ---------------------------------------------------------------------------

StickerAnimTransform EvaluateStickerAnimation(StickerAnimation anim, double progress01, bool exit) noexcept {
    StickerAnimTransform t{};
    double p = Clamp01(progress01);
    if (exit) p = 1.0 - p;
    double sign = 1.0;
    if (exit) sign = -1.0;
    // Quick alpha ramp so the sticker is visible early in slide/zoom/spin moves.
    auto fastAlpha = [p]() { return std::min(1.0, p * 2.0); };
    switch (anim) {
        case StickerAnimation::None:
            break;
        case StickerAnimation::Fade:
            t.alpha = Smooth01(p);
            break;
        case StickerAnimation::Pop: {
            const double e = EaseOutBack(p);
            t.scale = 0.5 + 0.5 * e;
            t.alpha = fastAlpha();
            break;
        }
        case StickerAnimation::SlideUp:
            t.offsetY = sign * (1.0 - EaseOutCubic(p)) * 0.15;
            t.alpha = fastAlpha();
            break;
        case StickerAnimation::SlideDown:
            t.offsetY = -sign * (1.0 - EaseOutCubic(p)) * 0.15;
            t.alpha = fastAlpha();
            break;
        case StickerAnimation::SlideLeft:
            t.offsetX = sign * (1.0 - EaseOutCubic(p)) * 0.15;
            t.alpha = fastAlpha();
            break;
        case StickerAnimation::SlideRight:
            t.offsetX = -sign * (1.0 - EaseOutCubic(p)) * 0.15;
            t.alpha = fastAlpha();
            break;
        case StickerAnimation::ZoomIn: {
            const double e = EaseOutCubic(p);
            t.scale = 0.2 + 0.8 * e;
            t.alpha = fastAlpha();
            break;
        }
        case StickerAnimation::ZoomOut: {
            const double e = EaseOutCubic(p);
            t.scale = 1.8 - 0.8 * e;
            t.alpha = fastAlpha();
            break;
        }
        case StickerAnimation::Bounce:
            t.offsetY = sign * (1.0 - EaseOutBounce(p)) * 0.12;
            t.alpha = fastAlpha();
            break;
        case StickerAnimation::Spin: {
            const double e = EaseOutCubic(p);
            t.rotationDeg = sign * (1.0 - e) * 360.0;
            t.scale = 0.3 + 0.7 * e;
            t.alpha = fastAlpha();
            break;
        }
        case StickerAnimation::Flip: {
            const double theta = (1.0 - p) * 1.5707963267948966;
            t.flipScaleX = std::max(0.02, std::fabs(std::cos(theta)));
            t.alpha = Smooth01(p);
            break;
        }
    }
    t.alpha = Clamp01(t.alpha);
    return t;
}

namespace {

void ComposeAnim(StickerAnimTransform& dst, const StickerAnimTransform& add) noexcept {
    dst.offsetX += add.offsetX;
    dst.offsetY += add.offsetY;
    dst.scale *= add.scale;
    dst.rotationDeg += add.rotationDeg;
    dst.flipScaleX *= add.flipScaleX;
    dst.alpha *= add.alpha;
}

} // namespace

EvaluatedVisualFrame EvaluateVisualFrame(const EditTimeline& timeline, int64_t timeline100ns) noexcept {
    EvaluatedVisualFrame out;
    const VisualTrack& v = timeline.visual;
    out.active = !IsVisualIdentity(v);
    if (!out.active) return out;
    out.overlaysAboveCamera = v.overlaysAboveCamera;

    for (const auto& b : v.blurRegions) {
        if (timeline100ns < b.start100ns || timeline100ns >= b.End100ns()) continue;
        EvaluatedBlurRegion e{};
        e.clip = &b;
        e.fade = FadeAt(timeline100ns, b.start100ns, b.End100ns(), b.fadeIn100ns, b.fadeOut100ns);
        if (e.fade < 1e-4) continue;
        e.rect = ClampUnitRect(b.rect);
        e.cornerRadius = Clamp01(b.cornerRadius);
        e.blurStrength = Clamp01(b.blurStrength);
        out.blurs.push_back(e);
    }
    for (const auto& s : v.spotlights) {
        if (timeline100ns < s.start100ns || timeline100ns >= s.End100ns()) continue;
        EvaluatedSpotlight e{};
        e.clip = &s;
        e.fade = FadeAt(timeline100ns, s.start100ns, s.End100ns(), s.fadeIn100ns, s.fadeOut100ns);
        if (e.fade < 1e-4) continue;
        e.rect = ClampUnitRect(s.rect);
        e.cornerRadius = Clamp01(s.cornerRadius);
        e.dimming = Clamp01(s.dimming);
        e.concentration = Clamp01(s.concentration);
        out.spotlights.push_back(e);
    }

    // Overlays + stickers share one z-order: track asc, then start, longer
    // clips first, id (the same order Sort() produces per family).
    struct Entry {
        int track;
        int64_t start;
        int64_t dur;
        const std::string* id;
        const OverlayVideoClip* overlay;
        const StickerClip* sticker;
    };
    std::vector<Entry> entries;
    entries.reserve(v.overlays.size() + v.stickers.size());
    for (const auto& o : v.overlays) {
        if (timeline100ns < o.start100ns || timeline100ns >= o.End100ns()) continue;
        entries.push_back({o.track, o.start100ns, o.duration100ns, &o.id, &o, nullptr});
    }
    for (const auto& s : v.stickers) {
        if (timeline100ns < s.start100ns || timeline100ns >= s.End100ns()) continue;
        entries.push_back({s.track, s.start100ns, s.duration100ns, &s.id, nullptr, &s});
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        if (a.track != b.track) return a.track < b.track;
        if (a.start != b.start) return a.start < b.start;
        if (a.dur != b.dur) return a.dur > b.dur;
        return *a.id < *b.id;
    });
    out.layers.reserve(entries.size());
    for (const Entry& en : entries) {
        EvaluatedVisualLayer L{};
        L.track = en.track;
        if (en.overlay) {
            const OverlayVideoClip& o = *en.overlay;
            L.overlay = &o;
            L.id = o.id;
            L.followMotion = o.followMotion;
            L.rect = o.rect;
            L.alpha = Clamp01(o.opacity) * FadeAt(timeline100ns, o.start100ns, o.End100ns(), o.fadeIn100ns, o.fadeOut100ns);
        } else {
            const StickerClip& s = *en.sticker;
            L.sticker = &s;
            L.id = s.id;
            L.followMotion = s.followMotion;
            L.rect = s.rect;
            const double fade = FadeAt(timeline100ns, s.start100ns, s.End100ns(), s.fadeIn100ns, s.fadeOut100ns);
            StickerAnimTransform xf{};
            if (s.enterAnimation != StickerAnimation::None && s.enterDuration100ns > 0) {
                const double p = static_cast<double>(timeline100ns - s.start100ns) /
                    static_cast<double>(s.enterDuration100ns);
                if (p < 1.0) ComposeAnim(xf, EvaluateStickerAnimation(s.enterAnimation, p, false));
            }
            if (s.exitAnimation != StickerAnimation::None && s.exitDuration100ns > 0) {
                const double q = static_cast<double>(timeline100ns - (s.End100ns() - s.exitDuration100ns)) /
                    static_cast<double>(s.exitDuration100ns);
                if (q > 0.0) ComposeAnim(xf, EvaluateStickerAnimation(s.exitAnimation, q, true));
            }
            L.animOffsetX = xf.offsetX;
            L.animOffsetY = xf.offsetY;
            L.animScale = xf.scale;
            L.rotationDeg = s.rotationDeg + xf.rotationDeg;
            L.flipScaleX = xf.flipScaleX;
            L.alpha = Clamp01(s.opacity) * fade * xf.alpha;
        }
        if (L.alpha < 1e-4) continue;
        out.layers.push_back(std::move(L));
    }

    // hideLayersBelow: a canvas-aligned sticker hides everything beneath it
    // (screen card, camera when below, lower visual layers) in proportion to
    // its effective alpha, with a smooth crossfade.
    double hideAbove = 0.0;
    for (size_t i = out.layers.size(); i-- > 0;) {
        EvaluatedVisualLayer& L = out.layers[i];
        L.visibility = 1.0 - hideAbove;
        if (L.sticker && L.sticker->hideLayersBelow && !L.followMotion) {
            hideAbove = 1.0 - (1.0 - hideAbove) * (1.0 - Clamp01(L.alpha));
        }
    }
    out.cardVisibility = 1.0 - hideAbove;
    out.cameraVisibility = out.overlaysAboveCamera ? (1.0 - hideAbove) : 1.0;
    return out;
}

// ---------------------------------------------------------------------------
// Privacy masks
// ---------------------------------------------------------------------------

double PrivacyShapeMask(const NormalizedRect2D& rectPx, double cornerRadius, double px, double py) noexcept {
    return Clamp01(0.5 - ShapeSignedDistance(rectPx, cornerRadius, px, py));
}

void BoxBlurBgra3Pass(std::vector<uint8_t>& bgra, uint32_t w, uint32_t h, int radiusPx) {
    // radiusPx <= 0 is a no-op (the caller asked for no blur). Blurring all
    // four channels keeps a premultiplied image premultiplied: every channel
    // is filtered by the same non-negative kernel, so RGB <= A is preserved.
    if (radiusPx <= 0 || w < 2u || h < 2u || bgra.size() < static_cast<size_t>(w) * h * 4u) return;
    const int r = std::clamp(radiusPx, 1, 4096);
    const int iw = static_cast<int>(w);
    const int ih = static_cast<int>(h);
    const int span = 2 * r + 1;
    std::vector<uint8_t> tmp(bgra.size());
    auto blurPass = [&](const std::vector<uint8_t>& src, std::vector<uint8_t>& dst, bool horizontal) {
        if (horizontal) {
            for (int y = 0; y < ih; ++y) {
                const uint8_t* row = src.data() + static_cast<size_t>(y) * iw * 4u;
                uint8_t* out = dst.data() + static_cast<size_t>(y) * iw * 4u;
                int sB = 0, sG = 0, sR = 0, sA = 0;
                for (int k = -r; k <= r; ++k) {
                    const int cx = std::clamp(k, 0, iw - 1);
                    sB += row[cx * 4 + 0];
                    sG += row[cx * 4 + 1];
                    sR += row[cx * 4 + 2];
                    sA += row[cx * 4 + 3];
                }
                for (int x = 0; x < iw; ++x) {
                    out[x * 4 + 0] = static_cast<uint8_t>(sB / span);
                    out[x * 4 + 1] = static_cast<uint8_t>(sG / span);
                    out[x * 4 + 2] = static_cast<uint8_t>(sR / span);
                    out[x * 4 + 3] = static_cast<uint8_t>(sA / span);
                    const int rem = std::clamp(x - r, 0, iw - 1);
                    const int add = std::clamp(x + r + 1, 0, iw - 1);
                    sB += row[add * 4 + 0] - row[rem * 4 + 0];
                    sG += row[add * 4 + 1] - row[rem * 4 + 1];
                    sR += row[add * 4 + 2] - row[rem * 4 + 2];
                    sA += row[add * 4 + 3] - row[rem * 4 + 3];
                }
            }
        } else {
            for (int x = 0; x < iw; ++x) {
                int sB = 0, sG = 0, sR = 0, sA = 0;
                for (int k = -r; k <= r; ++k) {
                    const int cy = std::clamp(k, 0, ih - 1);
                    const uint8_t* p = src.data() + (static_cast<size_t>(cy) * iw + x) * 4u;
                    sB += p[0];
                    sG += p[1];
                    sR += p[2];
                    sA += p[3];
                }
                for (int y = 0; y < ih; ++y) {
                    uint8_t* d = dst.data() + (static_cast<size_t>(y) * iw + x) * 4u;
                    d[0] = static_cast<uint8_t>(sB / span);
                    d[1] = static_cast<uint8_t>(sG / span);
                    d[2] = static_cast<uint8_t>(sR / span);
                    d[3] = static_cast<uint8_t>(sA / span);
                    const int rem = std::clamp(y - r, 0, ih - 1);
                    const int add = std::clamp(y + r + 1, 0, ih - 1);
                    const uint8_t* pr = src.data() + (static_cast<size_t>(rem) * iw + x) * 4u;
                    const uint8_t* pa = src.data() + (static_cast<size_t>(add) * iw + x) * 4u;
                    sB += pa[0] - pr[0];
                    sG += pa[1] - pr[1];
                    sR += pa[2] - pr[2];
                    sA += pa[3] - pr[3];
                }
            }
        }
    };
    for (int pass = 0; pass < 3; ++pass) {
        blurPass(bgra, tmp, true);
        blurPass(tmp, bgra, false);
    }
}

void BuildBlurPatches(
    const EvaluatedVisualFrame& vis,
    const uint8_t* srcBgra,
    uint32_t w,
    uint32_t h,
    std::vector<PrivacyPatch>& out)
{
    if (!srcBgra || w < 2u || h < 2u) return;
    const int iw = static_cast<int>(w);
    const int ih = static_cast<int>(h);
    for (const EvaluatedBlurRegion& b : vis.blurs) {
        const NormalizedRect2D rectPx{
            b.rect.left * static_cast<double>(w),
            b.rect.top * static_cast<double>(h),
            b.rect.width * static_cast<double>(w),
            b.rect.height * static_cast<double>(h)};
        if (rectPx.width < 1.0 || rectPx.height < 1.0) continue;
        const double radius = std::clamp(b.blurStrength, 0.0, 1.0) * kVisualBlurMaxRadiusRatio * static_cast<double>(h);
        if (radius < 0.35) continue;

        const int x0 = std::max(0, static_cast<int>(std::floor(rectPx.left)) - 2);
        const int y0 = std::max(0, static_cast<int>(std::floor(rectPx.top)) - 2);
        const int x1 = std::min(iw, static_cast<int>(std::ceil(rectPx.Right())) + 2);
        const int y1 = std::min(ih, static_cast<int>(std::ceil(rectPx.Bottom())) + 2);
        if (x1 <= x0 || y1 <= y0) continue;

        const int pad = std::max(1, static_cast<int>(std::ceil(radius)));
        const int rx0 = std::max(0, x0 - pad);
        const int ry0 = std::max(0, y0 - pad);
        const int rx1 = std::min(iw, x1 + pad);
        const int ry1 = std::min(ih, y1 + pad);
        const int ds = (radius <= 12.0) ? 1 : ((radius <= 48.0) ? 2 : 4);
        const int sw = std::max(1, (rx1 - rx0 + ds - 1) / ds);
        const int sh = std::max(1, (ry1 - ry0 + ds - 1) / ds);

        // Box-average downsample of the expanded ROI (opaque source: B/G/R only).
        std::vector<uint8_t> small(static_cast<size_t>(sw) * sh * 4u, 0);
        for (int sy = 0; sy < sh; ++sy) {
            for (int sx = 0; sx < sw; ++sx) {
                uint32_t accB = 0, accG = 0, accR = 0;
                uint32_t n = 0;
                const int by0 = ry0 + sy * ds;
                const int bx0 = rx0 + sx * ds;
                for (int yy = 0; yy < ds; ++yy) {
                    const int sy2 = std::min(ih - 1, by0 + yy);
                    if (by0 + yy >= ry1) break;
                    const uint8_t* row = srcBgra + (static_cast<size_t>(sy2) * w) * 4u;
                    for (int xx = 0; xx < ds; ++xx) {
                        const int sx2 = std::min(iw - 1, bx0 + xx);
                        if (bx0 + xx >= rx1) break;
                        accB += row[sx2 * 4 + 0];
                        accG += row[sx2 * 4 + 1];
                        accR += row[sx2 * 4 + 2];
                        ++n;
                    }
                }
                if (n == 0) n = 1;
                uint8_t* d = small.data() + (static_cast<size_t>(sy) * sw + sx) * 4u;
                d[0] = static_cast<uint8_t>(accB / n);
                d[1] = static_cast<uint8_t>(accG / n);
                d[2] = static_cast<uint8_t>(accR / n);
                d[3] = 255u;
            }
        }
        BoxBlurBgra3Pass(small, static_cast<uint32_t>(sw), static_cast<uint32_t>(sh), std::max(1, static_cast<int>(std::lround(radius / ds))));

        PrivacyPatch patch;
        patch.x = x0;
        patch.y = y0;
        patch.width = static_cast<uint32_t>(x1 - x0);
        patch.height = static_cast<uint32_t>(y1 - y0);
        patch.bgra.assign(static_cast<size_t>(patch.width) * patch.height * 4u, 0u);
        for (int py = 0; py < static_cast<int>(patch.height); ++py) {
            const double fy = static_cast<double>(y0 + py) + 0.5;
            uint8_t* dstRow = patch.bgra.data() + static_cast<size_t>(py) * patch.width * 4u;
            for (int px = 0; px < static_cast<int>(patch.width); ++px) {
                const double fx = static_cast<double>(x0 + px) + 0.5;
                const double m = b.fade * PrivacyShapeMask(rectPx, b.cornerRadius, fx, fy);
                if (m < (1.0 / 255.0)) continue;
                // Bilinear sample of the blurred low-res ROI (clamped edges).
                const double u = (fx - static_cast<double>(rx0)) / static_cast<double>(ds) - 0.5;
                const double v = (fy - static_cast<double>(ry0)) / static_cast<double>(ds) - 0.5;
                int iu = static_cast<int>(std::floor(u));
                int iv = static_cast<int>(std::floor(v));
                const double fu = u - static_cast<double>(iu);
                const double fv = v - static_cast<double>(iv);
                iu = std::clamp(iu, 0, sw - 1);
                iv = std::clamp(iv, 0, sh - 1);
                const int ju = std::min(sw - 1, iu + 1);
                const int jv = std::min(sh - 1, iv + 1);
                const uint8_t* p00 = small.data() + (static_cast<size_t>(iv) * sw + iu) * 4u;
                const uint8_t* p10 = small.data() + (static_cast<size_t>(iv) * sw + ju) * 4u;
                const uint8_t* p01 = small.data() + (static_cast<size_t>(jv) * sw + iu) * 4u;
                const uint8_t* p11 = small.data() + (static_cast<size_t>(jv) * sw + ju) * 4u;
                uint8_t* d = dstRow + px * 4;
                for (int c = 0; c < 3; ++c) {
                    const double top = p00[c] + (p10[c] - p00[c]) * fu;
                    const double bot = p01[c] + (p11[c] - p01[c]) * fu;
                    const double val = top + (bot - top) * fv;
                    d[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(val * m)), 0, 255));
                }
                d[3] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(m * 255.0)), 0, 255));
            }
        }
        out.push_back(std::move(patch));
    }
}

bool BlurBackdropRegion(
    const uint8_t* roiBgra,
    uint32_t roiW,
    uint32_t roiH,
    int outX0,
    int outY0,
    int outX1,
    int outY1,
    double blurRadiusPx,
    BackdropBlurPatch& out)
{
    out = BackdropBlurPatch{};
    if (!roiBgra || roiW < 2u || roiH < 2u) return false;
    const int iw = static_cast<int>(roiW);
    const int ih = static_cast<int>(roiH);
    const int x0 = std::clamp(outX0, 0, iw);
    const int y0 = std::clamp(outY0, 0, ih);
    const int x1 = std::clamp(outX1, 0, iw);
    const int y1 = std::clamp(outY1, 0, ih);
    if (x1 <= x0 || y1 <= y0) return false;
    const double radius = std::clamp(blurRadiusPx, 0.0, 256.0);
    if (radius < 0.35) return false;

    // Same downsample ladder as the privacy blur: a 3-pass box blur of radius
    // r/ds at 1/ds scale, then a bilinear upsample, is visually identical to a
    // full-resolution blur of radius r at a fraction of the cost.
    const int ds = (radius <= 12.0) ? 1 : ((radius <= 48.0) ? 2 : 4);
    const int sw = std::max(1, (iw + ds - 1) / ds);
    const int sh = std::max(1, (ih + ds - 1) / ds);

    // Box-average downsample of all four channels (premultiplied, so linear).
    std::vector<uint8_t> small(static_cast<size_t>(sw) * sh * 4u, 0u);
    for (int sy = 0; sy < sh; ++sy) {
        for (int sx = 0; sx < sw; ++sx) {
            uint32_t acc[4] = {0u, 0u, 0u, 0u};
            uint32_t n = 0;
            const int by0 = sy * ds;
            const int bx0 = sx * ds;
            for (int yy = 0; yy < ds; ++yy) {
                const int y2 = std::min(ih - 1, by0 + yy);
                if (by0 + yy >= ih) break;
                const uint8_t* row = roiBgra + (static_cast<size_t>(y2) * roiW) * 4u;
                for (int xx = 0; xx < ds; ++xx) {
                    const int x2 = std::min(iw - 1, bx0 + xx);
                    if (bx0 + xx >= iw) break;
                    for (int c = 0; c < 4; ++c) acc[c] += row[x2 * 4 + c];
                    ++n;
                }
            }
            if (n == 0) n = 1;
            uint8_t* d = small.data() + (static_cast<size_t>(sy) * sw + sx) * 4u;
            for (int c = 0; c < 4; ++c) d[c] = static_cast<uint8_t>(acc[c] / n);
        }
    }
    // Blur all four channels (premultiplied stays premultiplied, so no
    // colour leaks into A = 0 texels outside the card at a soft edge).
    BoxBlurBgra3Pass(small, static_cast<uint32_t>(sw), static_cast<uint32_t>(sh), std::max(1, static_cast<int>(std::lround(radius / ds))));

    out.width = static_cast<uint32_t>(x1 - x0);
    out.height = static_cast<uint32_t>(y1 - y0);
    out.bgra.assign(static_cast<size_t>(out.width) * out.height * 4u, 0u);
    for (int py = 0; py < static_cast<int>(out.height); ++py) {
        const double fy = static_cast<double>(y0 + py) + 0.5;
        uint8_t* dstRow = out.bgra.data() + static_cast<size_t>(py) * out.width * 4u;
        for (int px = 0; px < static_cast<int>(out.width); ++px) {
            const double fx = static_cast<double>(x0 + px) + 0.5;
            const double u = fx / static_cast<double>(ds) - 0.5;
            const double v = fy / static_cast<double>(ds) - 0.5;
            int iu = static_cast<int>(std::floor(u));
            int iv = static_cast<int>(std::floor(v));
            const double fu = u - static_cast<double>(iu);
            const double fv = v - static_cast<double>(iv);
            iu = std::clamp(iu, 0, sw - 1);
            iv = std::clamp(iv, 0, sh - 1);
            const int ju = std::min(sw - 1, iu + 1);
            const int jv = std::min(sh - 1, iv + 1);
            const uint8_t* p00 = small.data() + (static_cast<size_t>(iv) * sw + iu) * 4u;
            const uint8_t* p10 = small.data() + (static_cast<size_t>(iv) * sw + ju) * 4u;
            const uint8_t* p01 = small.data() + (static_cast<size_t>(jv) * sw + iu) * 4u;
            const uint8_t* p11 = small.data() + (static_cast<size_t>(jv) * sw + ju) * 4u;
            uint8_t* d = dstRow + px * 4;
            for (int c = 0; c < 4; ++c) {
                const double top = p00[c] + (p10[c] - p00[c]) * fu;
                const double bot = p01[c] + (p11[c] - p01[c]) * fu;
                d[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(top + (bot - top) * fv)), 0, 255));
            }
        }
    }
    return true;
}

bool BuildSpotlightMask(const EvaluatedSpotlight& spot, uint32_t srcW, uint32_t srcH, SpotlightMask& out) {
    out = SpotlightMask{};
    if (srcW < 1u || srcH < 1u) return false;
    const NormalizedRect2D rectPx{
        spot.rect.left * static_cast<double>(srcW),
        spot.rect.top * static_cast<double>(srcH),
        spot.rect.width * static_cast<double>(srcW),
        spot.rect.height * static_cast<double>(srcH)};
    if (rectPx.width < 1.0 || rectPx.height < 1.0) return false;
    const double ds = std::max(1.0, std::ceil(std::max(static_cast<double>(srcW), static_cast<double>(srcH)) / 512.0));
    const uint32_t mw = static_cast<uint32_t>(std::ceil(static_cast<double>(srcW) / ds));
    const uint32_t mh = static_cast<uint32_t>(std::ceil(static_cast<double>(srcH) / ds));
    out.width = mw;
    out.height = mh;
    out.sourcePxPerMaskPx = ds;
    out.a8.assign(static_cast<size_t>(mw) * mh, 255u);

    // Gradient band: fully lit inside `inner` of the shape, falling to the
    // dimming level at the edge. concentration 1 = crisp, 0 = very soft.
    const double inner = 0.15 + 0.70 * Clamp01(spot.concentration);
    const double band = std::max(1e-3, (1.0 - inner) * std::min(rectPx.width, rectPx.height) * 0.5);
    for (uint32_t v = 0; v < mh; ++v) {
        const double py = (static_cast<double>(v) + 0.5) * ds;
        uint8_t* row = out.a8.data() + static_cast<size_t>(v) * mw;
        for (uint32_t u = 0; u < mw; ++u) {
            const double px = (static_cast<double>(u) + 0.5) * ds;
            const double d = ShapeSignedDistance(rectPx, spot.cornerRadius, px, py);
            const double m = Smooth01(-d / band);
            row[u] = static_cast<uint8_t>(std::lround(255.0 * (1.0 - m)));
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Canvas snapping
// ---------------------------------------------------------------------------

CanvasSnapResult ComputeCanvasSnap(
    const NormalizedRect2D& rect,
    const CanvasSnapGuides& guides,
    double thresholdNorm) noexcept
{
    CanvasSnapResult r;
    r.rect = rect;
    double thr = (std::isfinite(thresholdNorm) ? std::abs(thresholdNorm) : 0.0);
    thr = std::min(thr, 0.5);
    if (thr <= 0.0) return r;

    auto snapAxis = [thr](double& anchor, const double (&cands)[3], const std::vector<double>& extra,
                          std::vector<double>& hits, bool& snapped) {
        double bestAbs = thr + 1e-12;
        double bestDelta = 0.0;
        double hitGuide = 0.0;
        bool found = false;
        auto consider = [&](double c, double guide) {
            const double d = guide - c;
            const double ad = std::fabs(d);
            if (ad <= thr && ad < bestAbs) {
                bestAbs = ad;
                bestDelta = d;
                hitGuide = guide;
                found = true;
            }
        };
        const double builtin[3] = {0.0, 0.5, 1.0};
        for (double c : cands) {
            for (double g : builtin) consider(c, g);
            for (double g : extra) consider(c, g);
        }
        if (found) {
            anchor += bestDelta;
            hits.push_back(hitGuide);
            snapped = true;
        }
    };
    double left = r.rect.left;
    double top = r.rect.top;
    const double xs[3] = {r.rect.left, r.rect.CenterX(), r.rect.Right()};
    const double ys[3] = {r.rect.top, r.rect.CenterY(), r.rect.Bottom()};
    snapAxis(left, xs, guides.vertical, r.hitVertical, r.snappedX);
    snapAxis(top, ys, guides.horizontal, r.hitHorizontal, r.snappedY);
    r.rect.left = left;
    r.rect.top = top;
    return r;
}

namespace {

// Snaps a single edge value to {0, 0.5, 1} and `extra` within `thr`.
// Returns the snapped position (or `v` unchanged) and records the hit.
double SnapEdgeValue(double v, const std::vector<double>& extra, double thr,
                     std::vector<double>& hits, bool& snapped) {
    double bestAbs = thr + 1e-12;
    double best = v;
    double hitGuide = 0.0;
    bool found = false;
    auto consider = [&](double guide) {
        const double d = guide - v;
        const double ad = std::fabs(d);
        if (ad <= thr && ad < bestAbs) {
            bestAbs = ad;
            best = v + d;
            hitGuide = guide;
            found = true;
        }
    };
    for (double g : {0.0, 0.5, 1.0}) consider(g);
    for (double g : extra) consider(g);
    if (found) {
        hits.push_back(hitGuide);
        snapped = true;
    }
    return best;
}

} // namespace

CanvasSnapResult ComputeCanvasEdgeSnap(
    const NormalizedRect2D& rect,
    const CanvasSnapGuides& guides,
    bool moveLeft,
    bool moveRight,
    bool moveTop,
    bool moveBottom,
    double thresholdNorm) noexcept
{
    CanvasSnapResult r;
    r.rect = rect;
    double thr = (std::isfinite(thresholdNorm) ? std::abs(thresholdNorm) : 0.0);
    thr = std::min(thr, 0.5);
    if (thr <= 0.0 || !(moveLeft || moveRight || moveTop || moveBottom)) return r;
    if (!RectIsFinite(rect)) return r;

    // Horizontal: only the dragged edges move; the others stay put.
    if (moveLeft || moveRight) {
        double left = r.rect.left;
        double right = r.rect.Right();
        if (moveLeft) {
            left = SnapEdgeValue(left, guides.vertical, thr, r.hitVertical, r.snappedX);
            // Never cross the opposite edge (keeps the width positive).
            if (right - left < 1e-6) left = right - 1e-6;
        }
        if (moveRight) {
            right = SnapEdgeValue(right, guides.vertical, thr, r.hitVertical, r.snappedX);
            if (right - left < 1e-6) right = left + 1e-6;
        }
        r.rect.left = left;
        r.rect.width = right - left;
    }
    if (moveTop || moveBottom) {
        double top = r.rect.top;
        double bottom = r.rect.Bottom();
        if (moveTop) {
            top = SnapEdgeValue(top, guides.horizontal, thr, r.hitHorizontal, r.snappedY);
            if (bottom - top < 1e-6) top = bottom - 1e-6;
        }
        if (moveBottom) {
            bottom = SnapEdgeValue(bottom, guides.horizontal, thr, r.hitHorizontal, r.snappedY);
            if (bottom - top < 1e-6) bottom = top + 1e-6;
        }
        r.rect.top = top;
        r.rect.height = bottom - top;
    }
    return r;
}

namespace {

// Privacy clips always live in source space; overlays/stickers choose.
inline bool ClipFollowsMotion(const BlurRegionClip&) noexcept { return true; }
inline bool ClipFollowsMotion(const SpotlightClip&) noexcept { return true; }
inline bool ClipFollowsMotion(const OverlayVideoClip& c) noexcept { return c.followMotion; }
inline bool ClipFollowsMotion(const StickerClip& c) noexcept { return c.followMotion; }

template <typename ClipT>
void AddGuidesFrom(const std::vector<ClipT>& clips, const std::string& excludeId, bool sourceSpace, CanvasSnapGuides& g) {
    for (const auto& c : clips) {
        if (c.id == excludeId) continue;
        if (ClipFollowsMotion(c) != sourceSpace) continue;
        g.vertical.push_back(c.rect.left);
        g.vertical.push_back(c.rect.Right());
        g.vertical.push_back(c.rect.CenterX());
        g.horizontal.push_back(c.rect.top);
        g.horizontal.push_back(c.rect.Bottom());
        g.horizontal.push_back(c.rect.CenterY());
    }
}

void DedupeGuides(std::vector<double>& v) noexcept {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end(), [](double a, double b) { return std::fabs(a - b) < 1e-6; }), v.end());
}

} // namespace

CanvasSnapGuides CollectCanvasSnapGuides(
    const EditTimeline& timeline,
    VisualClipFamily family,
    const std::string& excludeId,
    bool sourceSpace) noexcept
{
    CanvasSnapGuides g;
    const VisualTrack& v = timeline.visual;
    switch (family) {
        case VisualClipFamily::Blur:
            AddGuidesFrom(v.blurRegions, excludeId, true, g);
            AddGuidesFrom(v.spotlights, excludeId, true, g);
            break;
        case VisualClipFamily::Spotlight:
            AddGuidesFrom(v.spotlights, excludeId, true, g);
            AddGuidesFrom(v.blurRegions, excludeId, true, g);
            break;
        case VisualClipFamily::Overlay:
        case VisualClipFamily::Sticker:
            AddGuidesFrom(v.overlays, excludeId, sourceSpace, g);
            AddGuidesFrom(v.stickers, excludeId, sourceSpace, g);
            break;
    }
    DedupeGuides(g.vertical);
    DedupeGuides(g.horizontal);
    return g;
}

// ---------------------------------------------------------------------------
// Edits
// ---------------------------------------------------------------------------

std::string MakeUniqueVisualClipId(const EditTimeline& timeline, VisualClipFamily family) {
    const std::string prefix = std::string(FamilyIdPrefix(family)) + "-";
    std::vector<bool> used;
    auto note = [&](const std::string& id) {
        if (id.size() <= prefix.size() || id.compare(0, prefix.size(), prefix) != 0) return;
        int64_t n = 0;
        bool ok = true;
        for (size_t i = prefix.size(); i < id.size(); ++i) {
            if (id[i] < '0' || id[i] > '9') { ok = false; break; }
            n = n * 10 + (id[i] - '0');
            if (n > 10'000'000) { ok = false; break; }
        }
        if (!ok || n < 1) return;
        if (static_cast<size_t>(n) >= used.size()) used.resize(static_cast<size_t>(n) + 1, false);
        used[static_cast<size_t>(n)] = true;
    };
    for (const auto& c : timeline.clips) note(c.id);
    for (const auto& s : timeline.sources) note(s.id);
    for (const auto& m : timeline.markers) note(m.id);
    for (const auto& z : timeline.motion.zooms) note(z.id);
    for (const auto& c3 : timeline.motion.clips3d) note(c3.id);
    for (const auto& cm : timeline.scene.cameraMotions) note(cm.id);
    const VisualTrack& v = timeline.visual;
    for (const auto& b : v.blurRegions) note(b.id);
    for (const auto& s : v.spotlights) note(s.id);
    for (const auto& o : v.overlays) note(o.id);
    for (const auto& s : v.stickers) note(s.id);
    for (size_t n = 1;; ++n) {
        if (n >= used.size() || !used[n]) {
            return prefix + std::to_string(n);
        }
    }
}

Result<EditTimeline> AddBlurRegionClip(const EditTimeline& timeline, BlurRegionClip clip) {
    return AddClip(timeline, std::move(clip), &VisualTrack::blurRegions);
}
Result<EditTimeline> UpdateBlurRegionClip(const EditTimeline& timeline, const BlurRegionClip& clip) {
    return UpdateClip(timeline, clip, &VisualTrack::blurRegions);
}
Result<EditTimeline> RemoveBlurRegionClip(const EditTimeline& timeline, const std::string& id) {
    return RemoveClip(timeline, id, &VisualTrack::blurRegions);
}
Result<EditTimeline> AddSpotlightClip(const EditTimeline& timeline, SpotlightClip clip) {
    return AddClip(timeline, std::move(clip), &VisualTrack::spotlights);
}
Result<EditTimeline> UpdateSpotlightClip(const EditTimeline& timeline, const SpotlightClip& clip) {
    return UpdateClip(timeline, clip, &VisualTrack::spotlights);
}
Result<EditTimeline> RemoveSpotlightClip(const EditTimeline& timeline, const std::string& id) {
    return RemoveClip(timeline, id, &VisualTrack::spotlights);
}
Result<EditTimeline> AddOverlayVideoClip(const EditTimeline& timeline, OverlayVideoClip clip) {
    return AddClip(timeline, std::move(clip), &VisualTrack::overlays);
}
Result<EditTimeline> UpdateOverlayVideoClip(const EditTimeline& timeline, const OverlayVideoClip& clip) {
    return UpdateClip(timeline, clip, &VisualTrack::overlays);
}
Result<EditTimeline> RemoveOverlayVideoClip(const EditTimeline& timeline, const std::string& id) {
    return RemoveClip(timeline, id, &VisualTrack::overlays);
}
Result<EditTimeline> AddStickerClip(const EditTimeline& timeline, StickerClip clip) {
    return AddClip(timeline, std::move(clip), &VisualTrack::stickers);
}
Result<EditTimeline> UpdateStickerClip(const EditTimeline& timeline, const StickerClip& clip) {
    return UpdateClip(timeline, clip, &VisualTrack::stickers);
}
Result<EditTimeline> RemoveStickerClip(const EditTimeline& timeline, const std::string& id) {
    return RemoveClip(timeline, id, &VisualTrack::stickers);
}

Result<EditTimeline> SetVisualOverlaysAboveCamera(const EditTimeline& timeline, bool above) {
    EditTimeline next = timeline;
    next.visual.overlaysAboveCamera = above;
    return NormalizeEditTimeline(std::move(next));
}

int AssignLowestFreeTrack(
    int64_t start100ns,
    int64_t end100ns,
    const std::vector<std::vector<std::pair<int64_t, int64_t>>>& placedByTrack) noexcept
{
    const int count = static_cast<int>(placedByTrack.size());
    for (int tr = 0; tr < count; ++tr) {
        bool free = true;
        for (const auto& iv : placedByTrack[static_cast<size_t>(tr)]) {
            if (iv.first < end100ns && start100ns < iv.second) {
                free = false;
                break;
            }
        }
        if (free) return tr;
    }
    return std::max(0, count - 1);
}

Result<EditTimeline> OrganizeVisualLayers(const EditTimeline& timeline, size_t* changedCount) {
    EditTimeline next = timeline;
    VisualTrack& v = next.visual;
    size_t changed = 0;
    changed += OrganizeFamily(v.blurRegions);
    changed += OrganizeFamily(v.spotlights);
    changed += OrganizeFamily(v.overlays);
    changed += OrganizeFamily(v.stickers);
    v.Sort();
    if (changedCount) *changedCount = changed;
    return NormalizeEditTimeline(std::move(next));
}

Result<std::string> CopyStickerIntoPackage(
    const std::string& packageDirUtf8,
    const std::string& imagePathUtf8,
    bool* outCreatedNew)
{
    if (outCreatedNew) *outCreatedNew = false;
    if (packageDirUtf8.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "工程目录为空，无法复制贴纸图片。");
    }
    if (imagePathUtf8.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "贴纸图片路径为空。");
    }
    const std::filesystem::path src = PathFromUtf8(imagePathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(src, ec) || !std::filesystem::is_regular_file(src, ec)) {
        return Result<std::string>::Failure(ErrorCode::IoError, "贴纸图片不存在：" + imagePathUtf8);
    }
    const std::filesystem::path pkg = PathFromUtf8(packageDirUtf8);

    auto canonical = [](const std::filesystem::path& p) {
        std::error_code e;
        std::filesystem::path c = std::filesystem::weakly_canonical(p, e);
        return e ? p.lexically_normal() : c;
    };
    auto relativeUtf8 = [&](const std::filesystem::path& absPath) {
        std::string rel = PathToUtf8(canonical(absPath).lexically_relative(canonical(pkg)));
        for (auto& ch : rel) {
            if (ch == '\\') ch = '/';
        }
        return rel;
    };

    // Already stored inside the package: reference it as-is (no duplicate copy).
    {
        const std::filesystem::path rel = canonical(src).lexically_relative(canonical(pkg));
        const std::string relUtf8 = PathToUtf8(rel);
        if (!relUtf8.empty() && !rel.is_absolute() && relUtf8 != "." &&
            relUtf8.rfind("..", 0) != 0 && relUtf8.find("..\\") != 0 && relUtf8.find("../") != 0) {
            return Result<std::string>::Success(relativeUtf8(src));
        }
    }

    const std::filesystem::path stickerDir = pkg / PathFromUtf8("stickers");
    ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(stickerDir));
    if (!dirErr.Ok()) return Result<std::string>::Failure(dirErr);
    const std::string uniquePath = BuildUniqueExportFilePath(imagePathUtf8, PathToUtf8(stickerDir));
    const std::filesystem::path dst = PathFromUtf8(uniquePath);
    if (AreSameFilePath(imagePathUtf8, PathToUtf8(dst))) {
        return Result<std::string>::Success(relativeUtf8(dst));
    }
    if (std::filesystem::exists(dst, ec)) {
        return Result<std::string>::Failure(ErrorCode::IoError, "目标文件已存在，拒绝覆盖：" + PathToUtf8(dst));
    }
    std::ifstream in(src, std::ios::binary);
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!in.is_open() || !out.is_open()) {
        out.close();
        in.close();
        std::filesystem::remove(dst, ec);
        return Result<std::string>::Failure(ErrorCode::IoError, "无法打开文件进行复制：" + PathToUtf8(dst));
    }
    constexpr size_t kChunk = 1024u * 1024u;
    std::vector<char> buf(kChunk);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got <= 0) break;
        out.write(buf.data(), got);
        if (!out.good()) break;
    }
    out.flush();
    const bool ok = out.good() && in.eof();
    out.close();
    in.close();
    if (!ok) {
        std::filesystem::remove(dst, ec);
        return Result<std::string>::Failure(ErrorCode::IoError, "复制贴纸图片失败：" + PathToUtf8(dst));
    }
    if (outCreatedNew) *outCreatedNew = true;
    return Result<std::string>::Success(relativeUtf8(dst));
}

// ---------------------------------------------------------------------------
// Ripple remapping
// ---------------------------------------------------------------------------

void RemapVisualTrackIntervals(
    VisualTrack& visual,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd)
{
    RemapClips(visual.blurRegions, mapPoint, mapEnd);
    RemapClips(visual.spotlights, mapPoint, mapEnd);
    RemapClips(visual.overlays, mapPoint, mapEnd);
    RemapClips(visual.stickers, mapPoint, mapEnd);
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

std::vector<ErrorInfo> ValidateVisualTrack(
    const VisualTrack& visual,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& validSourceIds,
    const std::vector<std::string>& reservedIds)
{
    std::vector<ErrorInfo> problems;
    std::set<std::string> used(reservedIds.begin(), reservedIds.end());
    std::set<std::string> sources(validSourceIds.begin(), validSourceIds.end());
    const int64_t total = timelineDuration100ns;

    for (const auto& b : visual.blurRegions) {
        if (!ValidateCommon(b, "模糊区域", total, used, problems, true)) continue;
        const std::string tag = "模糊区域 " + b.id;
        if (!std::isfinite(b.cornerRadius) || b.cornerRadius < 0.0 || b.cornerRadius > 1.0) {
            PushRangeProblem(problems, tag, "圆角", 0.0, 1.0);
        }
        if (!std::isfinite(b.blurStrength) || b.blurStrength < 0.0 || b.blurStrength > 1.0) {
            PushRangeProblem(problems, tag, "模糊强度", 0.0, 1.0);
        }
    }
    for (const auto& s : visual.spotlights) {
        if (!ValidateCommon(s, "聚光灯", total, used, problems, true)) continue;
        const std::string tag = "聚光灯 " + s.id;
        if (!std::isfinite(s.cornerRadius) || s.cornerRadius < 0.0 || s.cornerRadius > 1.0) {
            PushRangeProblem(problems, tag, "圆角", 0.0, 1.0);
        }
        if (!std::isfinite(s.dimming) || s.dimming < 0.0 || s.dimming > 1.0) {
            PushRangeProblem(problems, tag, "压暗", 0.0, 1.0);
        }
        if (!std::isfinite(s.concentration) || s.concentration < 0.0 || s.concentration > 1.0) {
            PushRangeProblem(problems, tag, "聚光度", 0.0, 1.0);
        }
    }
    for (const auto& o : visual.overlays) {
        if (!ValidateCommon(o, "画中画视频", total, used, problems, false)) continue;
        const std::string tag = "画中画视频 " + o.id;
        if (o.sourceId.empty()) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 缺少媒体来源。"));
        } else if (sources.find(o.sourceId) == sources.end()) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 引用了不存在的媒体来源 " + o.sourceId + "。"));
        }
        if (o.sourceIn100ns < 0) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 的源入点为负数。"));
        }
        if (!std::isfinite(o.speed) || o.speed < kVisualMinOverlaySpeed || o.speed > kVisualMaxOverlaySpeed) {
            PushRangeProblem(problems, tag, "速度", kVisualMinOverlaySpeed, kVisualMaxOverlaySpeed);
        }
        if (!std::isfinite(o.opacity) || o.opacity < 0.0 || o.opacity > 1.0) PushRangeProblem(problems, tag, "不透明度", 0.0, 1.0);
        if (!std::isfinite(o.volume) || o.volume < 0.0 || o.volume > 1.0) PushRangeProblem(problems, tag, "音量", 0.0, 1.0);
        if (!std::isfinite(o.maskCornerRadius) || o.maskCornerRadius < 0.0 || o.maskCornerRadius > 1.0) {
            PushRangeProblem(problems, tag, "蒙版圆角", 0.0, 1.0);
        }
        if (!EnumInRange(static_cast<int>(o.mask), 3)) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 的蒙版形状无效。"));
        }
    }
    for (const auto& s : visual.stickers) {
        if (!ValidateCommon(s, "贴纸", total, used, problems, false)) continue;
        const std::string tag = "贴纸 " + s.id;
        if (!IsPackageRelative(s.imagePath)) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument,
                tag + " 的图片路径无效（必须为工程包内相对路径且不含 ..）：" + s.imagePath));
        }
        if (!std::isfinite(s.opacity) || s.opacity < 0.0 || s.opacity > 1.0) PushRangeProblem(problems, tag, "不透明度", 0.0, 1.0);
        if (!std::isfinite(s.rotationDeg) || s.rotationDeg < -360.0 || s.rotationDeg > 360.0) {
            PushRangeProblem(problems, tag, "旋转角度", -360.0, 360.0);
        }
        if (!std::isfinite(s.cornerRadius) || s.cornerRadius < 0.0 || s.cornerRadius > 1.0) PushRangeProblem(problems, tag, "圆角", 0.0, 1.0);
        if (!std::isfinite(s.strokeWidth) || s.strokeWidth < 0.0 || s.strokeWidth > kVisualMaxStickerStrokePx) {
            PushRangeProblem(problems, tag, "描边宽度", 0.0, kVisualMaxStickerStrokePx);
        }
        if (!std::isfinite(s.shadow) || s.shadow < 0.0 || s.shadow > 1.0) PushRangeProblem(problems, tag, "阴影", 0.0, 1.0);
        if (!std::isfinite(s.backdropBlur) || s.backdropBlur < 0.0 || s.backdropBlur > 1.0) PushRangeProblem(problems, tag, "背景模糊", 0.0, 1.0);
        if (!EnumInRange(static_cast<int>(s.enterAnimation), 12) || !EnumInRange(static_cast<int>(s.exitAnimation), 12)) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 的入场/出场动画无效。"));
        }
        if (s.enterDuration100ns < 0 || s.enterDuration100ns > kVisualMaxAnimDuration100ns ||
            s.exitDuration100ns < 0 || s.exitDuration100ns > kVisualMaxAnimDuration100ns) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 的动画时长必须在 [0, 5 s] 内。"));
        }
    }
    return problems;
}

// ---------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------

JsonValue VisualTrackToJson(const VisualTrack& v) {
    JsonValue obj = JsonValue::MakeObject();
    if (v.overlaysAboveCamera) obj["aboveCamera"] = JsonValue::MakeBool(true);
    if (!v.blurRegions.empty()) {
        JsonValue arr = JsonValue::MakeArray();
        for (const auto& b : v.blurRegions) {
            JsonValue item = JsonValue::MakeObject();
            WriteTimingJson(item, b);
            item["cornerRadius"] = JsonValue::MakeNumber(b.cornerRadius);
            item["blurStrength"] = JsonValue::MakeNumber(b.blurStrength);
            arr.Push(std::move(item));
        }
        obj["blurRegions"] = std::move(arr);
    }
    if (!v.spotlights.empty()) {
        JsonValue arr = JsonValue::MakeArray();
        for (const auto& s : v.spotlights) {
            JsonValue item = JsonValue::MakeObject();
            WriteTimingJson(item, s);
            item["cornerRadius"] = JsonValue::MakeNumber(s.cornerRadius);
            item["dimming"] = JsonValue::MakeNumber(s.dimming);
            item["concentration"] = JsonValue::MakeNumber(s.concentration);
            arr.Push(std::move(item));
        }
        obj["spotlights"] = std::move(arr);
    }
    if (!v.overlays.empty()) {
        JsonValue arr = JsonValue::MakeArray();
        for (const auto& o : v.overlays) {
            JsonValue item = JsonValue::MakeObject();
            WriteTimingJson(item, o);
            item["source"] = JsonValue::MakeString(o.sourceId);
            item["sourceIn100ns"] = JsonValue::MakeNumber(static_cast<double>(o.sourceIn100ns));
            item["speed"] = JsonValue::MakeNumber(o.speed);
            if (o.followMotion) item["followMotion"] = JsonValue::MakeBool(true);
            item["opacity"] = JsonValue::MakeNumber(o.opacity);
            item["volume"] = JsonValue::MakeNumber(o.volume);
            item["mask"] = JsonValue::MakeString(ToString(o.mask));
            item["maskCornerRadius"] = JsonValue::MakeNumber(o.maskCornerRadius);
            arr.Push(std::move(item));
        }
        obj["overlays"] = std::move(arr);
    }
    if (!v.stickers.empty()) {
        JsonValue arr = JsonValue::MakeArray();
        for (const auto& s : v.stickers) {
            JsonValue item = JsonValue::MakeObject();
            WriteTimingJson(item, s);
            item["image"] = JsonValue::MakeString(s.imagePath);
            if (s.followMotion) item["followMotion"] = JsonValue::MakeBool(true);
            item["opacity"] = JsonValue::MakeNumber(s.opacity);
            item["rotation"] = JsonValue::MakeNumber(s.rotationDeg);
            item["cornerRadius"] = JsonValue::MakeNumber(s.cornerRadius);
            item["strokeWidth"] = JsonValue::MakeNumber(s.strokeWidth);
            item["strokeColor"] = JsonValue::MakeString(FormatRgbHex(s.strokeColorRgba));
            item["shadow"] = JsonValue::MakeNumber(s.shadow);
            item["backdropBlur"] = JsonValue::MakeNumber(s.backdropBlur);
            if (s.hideLayersBelow) item["hideLayersBelow"] = JsonValue::MakeBool(true);
            item["enter"] = JsonValue::MakeString(ToString(s.enterAnimation));
            item["exit"] = JsonValue::MakeString(ToString(s.exitAnimation));
            item["enterDuration100ns"] = JsonValue::MakeNumber(static_cast<double>(s.enterDuration100ns));
            item["exitDuration100ns"] = JsonValue::MakeNumber(static_cast<double>(s.exitDuration100ns));
            arr.Push(std::move(item));
        }
        obj["stickers"] = std::move(arr);
    }
    return obj;
}

namespace {

ErrorInfo ParseClipArray(
    const JsonValue& value,
    const char* key,
    std::function<ErrorInfo(const JsonValue&)> parseItem)
{
    const JsonValue* arr = value.Find(key);
    if (!arr) return ErrorInfo::Success();
    if (!arr->IsArray()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, std::string("visual.") + key + " 必须是数组。");
    }
    for (const auto& item : arr->arrayVal) {
        if (!item.IsObject()) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, std::string("visual.") + key + " 元素必须是对象。");
        }
        const ErrorInfo err = parseItem(item);
        if (!err.Ok()) return err;
    }
    return ErrorInfo::Success();
}

} // namespace

Result<VisualTrack> ParseVisualTrackJson(const JsonValue& value) {
    if (!value.IsObject()) {
        return Result<VisualTrack>::Failure(ErrorCode::InvalidArgument, "edit_timeline.json 的 visual 字段必须是对象。");
    }
    VisualTrack v{};
    ErrorInfo err = ReadOptBool(value, "aboveCamera", v.overlaysAboveCamera);
    if (!err.Ok()) return Result<VisualTrack>::Failure(err);

    err = ParseClipArray(value, "blurRegions", [&](const JsonValue& item) -> ErrorInfo {
        BlurRegionClip b{};
        ErrorInfo e = ReadTimingJson(item, b, "blurRegions");
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "cornerRadius", b.cornerRadius);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "blurStrength", b.blurStrength);
        if (!e.Ok()) return e;
        v.blurRegions.push_back(std::move(b));
        return ErrorInfo::Success();
    });
    if (!err.Ok()) return Result<VisualTrack>::Failure(err);

    err = ParseClipArray(value, "spotlights", [&](const JsonValue& item) -> ErrorInfo {
        SpotlightClip s{};
        ErrorInfo e = ReadTimingJson(item, s, "spotlights");
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "cornerRadius", s.cornerRadius);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "dimming", s.dimming);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "concentration", s.concentration);
        if (!e.Ok()) return e;
        v.spotlights.push_back(std::move(s));
        return ErrorInfo::Success();
    });
    if (!err.Ok()) return Result<VisualTrack>::Failure(err);

    err = ParseClipArray(value, "overlays", [&](const JsonValue& item) -> ErrorInfo {
        OverlayVideoClip o{};
        ErrorInfo e = ReadTimingJson(item, o, "overlays");
        if (!e.Ok()) return e;
        e = ReadOptString(item, "source", o.sourceId);
        if (!e.Ok()) return e;
        e = ReadOptInt64(item, "sourceIn100ns", o.sourceIn100ns);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "speed", o.speed);
        if (!e.Ok()) return e;
        e = ReadOptBool(item, "followMotion", o.followMotion);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "opacity", o.opacity);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "volume", o.volume);
        if (!e.Ok()) return e;
        e = ReadOptEnum(item, "mask", o.mask, ParseOverlayMaskShape);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "maskCornerRadius", o.maskCornerRadius);
        if (!e.Ok()) return e;
        v.overlays.push_back(std::move(o));
        return ErrorInfo::Success();
    });
    if (!err.Ok()) return Result<VisualTrack>::Failure(err);

    err = ParseClipArray(value, "stickers", [&](const JsonValue& item) -> ErrorInfo {
        StickerClip s{};
        ErrorInfo e = ReadTimingJson(item, s, "stickers");
        if (!e.Ok()) return e;
        e = ReadOptString(item, "image", s.imagePath);
        if (!e.Ok()) return e;
        e = ReadOptBool(item, "followMotion", s.followMotion);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "opacity", s.opacity);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "rotation", s.rotationDeg);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "cornerRadius", s.cornerRadius);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "strokeWidth", s.strokeWidth);
        if (!e.Ok()) return e;
        e = ReadOptColorHex(item, "strokeColor", s.strokeColorRgba);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "shadow", s.shadow);
        if (!e.Ok()) return e;
        e = ReadOptDouble(item, "backdropBlur", s.backdropBlur);
        if (!e.Ok()) return e;
        e = ReadOptBool(item, "hideLayersBelow", s.hideLayersBelow);
        if (!e.Ok()) return e;
        e = ReadOptEnum(item, "enter", s.enterAnimation, ParseStickerAnimation);
        if (!e.Ok()) return e;
        e = ReadOptEnum(item, "exit", s.exitAnimation, ParseStickerAnimation);
        if (!e.Ok()) return e;
        e = ReadOptInt64(item, "enterDuration100ns", s.enterDuration100ns);
        if (!e.Ok()) return e;
        e = ReadOptInt64(item, "exitDuration100ns", s.exitDuration100ns);
        if (!e.Ok()) return e;
        v.stickers.push_back(std::move(s));
        return ErrorInfo::Success();
    });
    if (!err.Ok()) return Result<VisualTrack>::Failure(err);

    v.Sort();
    return Result<VisualTrack>::Success(std::move(v));
}

std::string FormatVisualSummary(const VisualTrack& visual) {
    if (IsVisualIdentity(visual)) {
        return "视觉 默认";
    }
    std::ostringstream oss;
    oss << "视觉 模糊=" << visual.blurRegions.size()
        << " · 聚光灯=" << visual.spotlights.size()
        << " · 画中画=" << visual.overlays.size()
        << " · 贴纸=" << visual.stickers.size();
    if (!visual.overlays.empty() || !visual.stickers.empty()) {
        oss << (visual.overlaysAboveCamera ? " · 图层在摄像头上方" : " · 图层在摄像头下方");
    }
    return oss.str();
}

} // namespace mortalsc
