#include "mortalsc/html_motion_timeline.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/edit_timeline.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace mortalsc {

namespace {

int64_t Round100ns(double v) noexcept {
    return std::isfinite(v) ? static_cast<int64_t>(std::llround(v)) : 0;
}

double Smooth01(double x) noexcept {
    if (!(x > 0.0)) return 0.0;
    if (x >= 1.0) return 1.0;
    return x * x * (3.0 - 2.0 * x);
}

double ClipFadeAt(int64_t t, int64_t start, int64_t end, int64_t fadeIn, int64_t fadeOut) noexcept {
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

bool RectIsSane(const NormalizedRect2D& r) noexcept {
    constexpr double kExtent = 10.0;
    return std::isfinite(r.left) && std::isfinite(r.top) && std::isfinite(r.width) && std::isfinite(r.height) &&
        r.width > 0.0 && r.height > 0.0 &&
        std::fabs(r.left) <= kExtent && std::fabs(r.top) <= kExtent &&
        r.width <= kExtent && r.height <= kExtent;
}

void SortEdits(std::vector<MotionElementEdit>& edits) {
    std::stable_sort(edits.begin(), edits.end(), [](const MotionElementEdit& a, const MotionElementEdit& b) {
        return a.elementId < b.elementId;
    });
}

void DropIdentityEdits(std::vector<MotionElementEdit>& edits) {
    edits.erase(std::remove_if(edits.begin(), edits.end(), [](const MotionElementEdit& e) { return e.IsIdentity(); }), edits.end());
    SortEdits(edits);
}

const HtmlMotionClip* FindIn(const std::vector<HtmlMotionClip>& clips, const std::string& id) noexcept {
    for (const auto& c : clips) {
        if (c.id == id) return &c;
    }
    return nullptr;
}

HtmlMotionClip* FindIn(std::vector<HtmlMotionClip>& clips, const std::string& id) noexcept {
    for (auto& c : clips) {
        if (c.id == id) return &c;
    }
    return nullptr;
}

void SortOverlays(std::vector<HtmlMotionClip>& clips) noexcept {
    std::stable_sort(clips.begin(), clips.end(), [](const HtmlMotionClip& a, const HtmlMotionClip& b) {
        if (a.track != b.track) return a.track < b.track;
        if (a.start100ns != b.start100ns) return a.start100ns < b.start100ns;
        if (a.duration100ns != b.duration100ns) return a.duration100ns > b.duration100ns;
        return a.id < b.id;
    });
}

// Lowest track in [0, kHtmlMotionMaxOverlayTracks) whose clips do not overlap
// [start, end); the last track when every lane is busy.
int LowestFreeTrack(const HtmlMotionTrack& track, int64_t start, int64_t end, const std::string& excludeId) noexcept {
    std::vector<bool> busy(static_cast<size_t>(kHtmlMotionMaxOverlayTracks), false);
    for (const auto& c : track.overlays) {
        if (c.id == excludeId || c.track < 0 || c.track >= kHtmlMotionMaxOverlayTracks) continue;
        if (c.start100ns < end && c.End100ns() > start) busy[static_cast<size_t>(c.track)] = true;
    }
    for (int t = 0; t < kHtmlMotionMaxOverlayTracks; ++t) {
        if (!busy[static_cast<size_t>(t)]) return t;
    }
    return kHtmlMotionMaxOverlayTracks - 1;
}

size_t Utf8Length(const std::string& s) noexcept {
    size_t n = 0;
    for (unsigned char ch : s) {
        if ((ch & 0xC0u) != 0x80u) ++n;
    }
    return n;
}

bool HasControlChars(const std::string& s, bool allowNewline) noexcept {
    for (unsigned char ch : s) {
        if (ch == '\n') {
            if (allowNewline) continue;
            return true;
        }
        if (ch == '\t') continue;
        if (ch < 0x20u || ch == 0x7Fu) return true;
    }
    return false;
}

// Returns the fade fields scaled by `ratio`, clamped to the new duration.
void ScaleFades(HtmlMotionClip& c, double ratio, int64_t newDur) {
    c.fadeIn100ns = std::min(newDur, std::max<int64_t>(0, Round100ns(static_cast<double>(c.fadeIn100ns) * ratio)));
    c.fadeOut100ns = std::min(newDur, std::max<int64_t>(0, Round100ns(static_cast<double>(c.fadeOut100ns) * ratio)));
}

void RemapOverlays(
    std::vector<HtmlMotionClip>& clips,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd)
{
    if (!mapPoint || clips.empty()) return;
    const auto& endFn = mapEnd ? mapEnd : mapPoint;
    std::vector<HtmlMotionClip> kept;
    kept.reserve(clips.size());
    for (auto c : clips) {
        const std::optional<int64_t> ns = mapPoint(c.start100ns);
        const std::optional<int64_t> ne = endFn(c.End100ns());
        if (!ns || !ne) continue;
        const int64_t newStart = std::max<int64_t>(0, *ns);
        const int64_t newDur = *ne - newStart;
        if (newDur < kHtmlMotionClipMinDuration100ns) continue;
        const double ratio = (c.duration100ns > 0)
            ? static_cast<double>(newDur) / static_cast<double>(c.duration100ns)
            : 1.0;
        c.start100ns = newStart;
        c.duration100ns = newDur;
        ScaleFades(c, ratio, newDur);
        kept.push_back(std::move(c));
    }
    clips = std::move(kept);
    SortOverlays(clips);
}

// Template catalogue (the C++ authority; the HTML documents embed the same
// manifest and the unit tests keep both in sync).
struct TemplateTable {
    std::vector<HtmlMotionTemplateInfo> list;
    TemplateTable() {
        list.reserve(4);
        {
            HtmlMotionTemplateInfo t{};
            t.id = HtmlMotionTemplateId::ChapterOpener;
            t.name = "章节开场卡";
            t.description = "全屏渐变背景，章节编号、标题与副标题依次入场，适合章节转场。";
            t.defaultDurationSec = 4.0;
            t.maxDurationSec = 30.0;
            t.opaqueBackground = true;
            t.hasAudio = true;
            t.hasImageSlot = false;
            t.hasCameraSlot = true;
            t.params = {
                {"number", MotionParamType::Text, "01", "章节编号"},
                {"title", MotionParamType::Text, "章节标题", "标题"},
                {"subtitle", MotionParamType::Text, "一句话说明本章内容", "副标题"},
                {"accent", MotionParamType::Color, "#5B8CFF", "强调色"},
            };
            t.elements = {
                {"chapter-number", MotionElementType::Text, "章节编号"},
                {"title", MotionElementType::Text, "标题"},
                {"subtitle", MotionElementType::Text, "副标题"},
                {"accent-bar", MotionElementType::Shape, "强调线条"},
                {"orb", MotionElementType::Shape, "装饰圆环"},
                {"camera-slot", MotionElementType::CameraSlot, "摄像头画面"},
            };
            list.push_back(std::move(t));
        }
        {
            HtmlMotionTemplateInfo t{};
            t.id = HtmlMotionTemplateId::BulletList;
            t.name = "要点列表卡";
            t.description = "半透明卡片中的要点逐条出现，带编号徽标。";
            t.defaultDurationSec = 6.0;
            t.maxDurationSec = 60.0;
            t.opaqueBackground = false;
            t.hasAudio = true;
            t.hasImageSlot = false;
            t.hasCameraSlot = true;
            t.maxLines = 4;
            t.params = {
                {"title", MotionParamType::Text, "要点速览", "标题"},
                {"items", MotionParamType::Lines, "第一点：核心结论\n第二点：关键步骤\n第三点：注意事项", "要点列表（每行一条，最多 4 条）", 4},
                {"accent", MotionParamType::Color, "#34D399", "强调色"},
            };
            t.elements = {
                {"card", MotionElementType::Shape, "卡片"},
                {"title", MotionElementType::Text, "标题"},
                {"badge-1", MotionElementType::Shape, "徽标 1"},
                {"badge-2", MotionElementType::Shape, "徽标 2"},
                {"badge-3", MotionElementType::Shape, "徽标 3"},
                {"badge-4", MotionElementType::Shape, "徽标 4"},
                {"line-1", MotionElementType::Text, "要点 1"},
                {"line-2", MotionElementType::Text, "要点 2"},
                {"line-3", MotionElementType::Text, "要点 3"},
                {"line-4", MotionElementType::Text, "要点 4"},
                {"camera-slot", MotionElementType::CameraSlot, "摄像头画面"},
            };
            list.push_back(std::move(t));
        }
        {
            HtmlMotionTemplateInfo t{};
            t.id = HtmlMotionTemplateId::CodeExplainer;
            t.name = "快捷键/代码讲解卡";
            t.description = "终端风格卡片逐字显示快捷键或代码，附说明与截图位。";
            t.defaultDurationSec = 7.0;
            t.maxDurationSec = 60.0;
            t.opaqueBackground = false;
            t.hasAudio = true;
            t.hasImageSlot = true;
            t.hasCameraSlot = true;
            t.maxLines = 6;
            t.params = {
                {"title", MotionParamType::Text, "快捷键讲解", "标题"},
                {"code", MotionParamType::Code, "Ctrl+K  打开命令面板\nCtrl+Shift+P  执行命令\nAlt+Shift+↓  复制当前行", "代码/快捷键（每行一条，最多 6 行）", 6},
                {"note", MotionParamType::Text, "按住 Ctrl 再按 K，随时唤起", "说明"},
                {"accent", MotionParamType::Color, "#F59E0B", "强调色"},
            };
            t.elements = {
                {"card", MotionElementType::Shape, "卡片"},
                {"title", MotionElementType::Text, "标题"},
                {"code", MotionElementType::Text, "代码"},
                {"note", MotionElementType::Text, "说明"},
                {"image", MotionElementType::Image, "截图"},
                {"camera-slot", MotionElementType::CameraSlot, "摄像头画面"},
            };
            list.push_back(std::move(t));
        }
        {
            HtmlMotionTemplateInfo t{};
            t.id = HtmlMotionTemplateId::EndingFollow;
            t.name = "结尾关注卡";
            t.description = "视频结尾的感谢/关注卡片，带头像位与两个按钮。";
            t.defaultDurationSec = 5.0;
            t.maxDurationSec = 30.0;
            t.opaqueBackground = false;
            t.hasAudio = true;
            t.hasImageSlot = true;
            t.hasCameraSlot = true;
            t.params = {
                {"title", MotionParamType::Text, "感谢观看", "标题"},
                {"subtitle", MotionParamType::Text, "一键三连，下次不迷路", "副标题"},
                {"buttonPrimary", MotionParamType::Text, "关注", "主按钮文字"},
                {"buttonSecondary", MotionParamType::Text, "点赞", "次按钮文字"},
                {"accent", MotionParamType::Color, "#FF6B6B", "强调色"},
            };
            t.elements = {
                {"card", MotionElementType::Shape, "卡片"},
                {"avatar", MotionElementType::Image, "头像"},
                {"title", MotionElementType::Text, "标题"},
                {"subtitle", MotionElementType::Text, "副标题"},
                {"btn-primary", MotionElementType::Shape, "主按钮"},
                {"btn-secondary", MotionElementType::Shape, "次按钮"},
                {"camera-slot", MotionElementType::CameraSlot, "摄像头画面"},
            };
            list.push_back(std::move(t));
        }
    }
};

const TemplateTable& Table() {
    static const TemplateTable table;
    return table;
}

HtmlMotionTemplateId TemplateIndexToId(int index) noexcept {
    switch (index) {
        case 0: return HtmlMotionTemplateId::ChapterOpener;
        case 1: return HtmlMotionTemplateId::BulletList;
        case 2: return HtmlMotionTemplateId::CodeExplainer;
        case 3: return HtmlMotionTemplateId::EndingFollow;
    }
    return HtmlMotionTemplateId::ChapterOpener;
}

int TemplateIdToIndex(HtmlMotionTemplateId id) noexcept {
    switch (id) {
        case HtmlMotionTemplateId::ChapterOpener: return 0;
        case HtmlMotionTemplateId::BulletList: return 1;
        case HtmlMotionTemplateId::CodeExplainer: return 2;
        case HtmlMotionTemplateId::EndingFollow: return 3;
    }
    return 0;
}

// Strict JSON readers (present keys must have the expected type).
ErrorInfo ReadOptBool(const JsonValue& obj, std::string_view key, bool& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsBool()) return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 必须为布尔值。");
    out = v->boolVal;
    return ErrorInfo::Success();
}

ErrorInfo ReadOptString(const JsonValue& obj, std::string_view key, std::string& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsString()) return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 必须为字符串。");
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

ErrorInfo ReadOptInt(const JsonValue& obj, std::string_view key, int& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    int64_t n = 0;
    if (!v->IsNumber() || !TryNumberToInt64(v->numberVal, n) || n < -100000 || n > 100000) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 必须为整数。");
    }
    out = static_cast<int>(n);
    return ErrorInfo::Success();
}

ErrorInfo ReadOptInt64(const JsonValue& obj, std::string_view key, int64_t& out) {
    const JsonValue* v = obj.Find(key);
    if (!v) return ErrorInfo::Success();
    if (!v->IsNumber() || !TryNumberToInt64(v->numberVal, out)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "字段 '" + std::string(key) + "' 必须为整数。");
    }
    return ErrorInfo::Success();
}

ErrorInfo ParseRectJson(const JsonValue& v, NormalizedRect2D& out) {
    if (!v.IsObject()) return ErrorInfo::Make(ErrorCode::InvalidArgument, "slotRect 必须为对象。");
    ErrorInfo err = ReadOptDouble(v, "left", out.left);
    if (!err.Ok()) return err;
    err = ReadOptDouble(v, "top", out.top);
    if (!err.Ok()) return err;
    err = ReadOptDouble(v, "width", out.width);
    if (!err.Ok()) return err;
    err = ReadOptDouble(v, "height", out.height);
    return err;
}

JsonValue RectJson(const NormalizedRect2D& r) {
    JsonValue o = JsonValue::MakeObject();
    o["left"] = JsonValue::MakeNumber(r.left);
    o["top"] = JsonValue::MakeNumber(r.top);
    o["width"] = JsonValue::MakeNumber(r.width);
    o["height"] = JsonValue::MakeNumber(r.height);
    return o;
}

bool HexNibble(char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

} // namespace

// ---------------------------------------------------------------------------
// Enums & catalogue
// ---------------------------------------------------------------------------

size_t HtmlMotionTemplateCount() noexcept { return Table().list.size(); }

const char* ToString(HtmlMotionTemplateId id) noexcept {
    switch (id) {
        case HtmlMotionTemplateId::ChapterOpener: return "chapter-opener";
        case HtmlMotionTemplateId::BulletList: return "bullet-list";
        case HtmlMotionTemplateId::CodeExplainer: return "code-explainer";
        case HtmlMotionTemplateId::EndingFollow: return "ending-follow";
    }
    return "chapter-opener";
}

bool ParseHtmlMotionTemplateId(const std::string& text, HtmlMotionTemplateId& out) noexcept {
    if (text == "chapter-opener") { out = HtmlMotionTemplateId::ChapterOpener; return true; }
    if (text == "bullet-list") { out = HtmlMotionTemplateId::BulletList; return true; }
    if (text == "code-explainer") { out = HtmlMotionTemplateId::CodeExplainer; return true; }
    if (text == "ending-follow") { out = HtmlMotionTemplateId::EndingFollow; return true; }
    return false;
}

bool IsValidHtmlMotionTemplateId(const std::string& text) noexcept {
    HtmlMotionTemplateId id{};
    return ParseHtmlMotionTemplateId(text, id);
}

const char* ToString(MotionParamType type) noexcept {
    switch (type) {
        case MotionParamType::Text: return "text";
        case MotionParamType::Color: return "color";
        case MotionParamType::Lines: return "lines";
        case MotionParamType::Code: return "code";
    }
    return "text";
}

bool ParseMotionParamType(const std::string& text, MotionParamType& out) noexcept {
    if (text == "text") { out = MotionParamType::Text; return true; }
    if (text == "color") { out = MotionParamType::Color; return true; }
    if (text == "lines") { out = MotionParamType::Lines; return true; }
    if (text == "code") { out = MotionParamType::Code; return true; }
    return false;
}

const char* ToString(MotionElementType type) noexcept {
    switch (type) {
        case MotionElementType::Text: return "text";
        case MotionElementType::Shape: return "shape";
        case MotionElementType::Image: return "image";
        case MotionElementType::CameraSlot: return "camera-slot";
    }
    return "text";
}

bool ParseMotionElementType(const std::string& text, MotionElementType& out) noexcept {
    if (text == "text") { out = MotionElementType::Text; return true; }
    if (text == "shape") { out = MotionElementType::Shape; return true; }
    if (text == "image") { out = MotionElementType::Image; return true; }
    if (text == "camera-slot") { out = MotionElementType::CameraSlot; return true; }
    return false;
}

const std::vector<HtmlMotionTemplateInfo>& HtmlMotionTemplates() noexcept { return Table().list; }

const HtmlMotionTemplateInfo& GetHtmlMotionTemplateInfo(HtmlMotionTemplateId id) noexcept {
    return Table().list[static_cast<size_t>(TemplateIdToIndex(id))];
}

const HtmlMotionTemplateInfo* FindHtmlMotionTemplate(const std::string& id) noexcept {
    HtmlMotionTemplateId parsed{};
    if (!ParseHtmlMotionTemplateId(id, parsed)) return nullptr;
    return &GetHtmlMotionTemplateInfo(parsed);
}

const MotionParamDecl* FindMotionParamDecl(const HtmlMotionTemplateInfo& tpl, const std::string& name) noexcept {
    for (const auto& p : tpl.params) {
        if (p.name == name) return &p;
    }
    return nullptr;
}

const MotionElementDecl* FindMotionElementDecl(const HtmlMotionTemplateInfo& tpl, const std::string& elementId) noexcept {
    for (const auto& e : tpl.elements) {
        if (e.id == elementId) return &e;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Clip data
// ---------------------------------------------------------------------------

bool MotionElementEdit::IsIdentity() const noexcept {
    return !hidden && offsetX == 0.0 && offsetY == 0.0 && scale == 1.0 && rotationDeg == 0.0 &&
        color.empty() && fontWeight == 0 && imagePath.empty();
}

bool MotionElementEdit::operator==(const MotionElementEdit& o) const noexcept {
    return elementId == o.elementId && hidden == o.hidden && offsetX == o.offsetX && offsetY == o.offsetY &&
        scale == o.scale && rotationDeg == o.rotationDeg && color == o.color && fontWeight == o.fontWeight &&
        imagePath == o.imagePath;
}

const MotionElementEdit* HtmlMotionClipData::FindEdit(const std::string& elementId) const noexcept {
    for (const auto& e : edits) {
        if (e.elementId == elementId) return &e;
    }
    return nullptr;
}

bool HtmlMotionClipData::IsDefault() const noexcept {
    return params.empty() && edits.empty() && !showCameraSlot &&
        cameraSlotRect.left == 0.70 && cameraSlotRect.top == 0.66 && cameraSlotRect.width == 0.24 && cameraSlotRect.height == 0.28 &&
        slotCornerRadius == 0.08 && !audioMuted && audioGain == 1.0;
}

const HtmlMotionClip* HtmlMotionTrack::Find(const std::string& id) const noexcept { return FindIn(overlays, id); }

int HtmlMotionTrack::MaxTrackInUse() const noexcept {
    int m = -1;
    for (const auto& c : overlays) m = std::max(m, c.track);
    return m;
}

void HtmlMotionTrack::Sort() noexcept { SortOverlays(overlays); }

bool IsHtmlMotionTrackEmpty(const HtmlMotionTrack& track) noexcept { return track.overlays.empty(); }

bool IsHtmlMotionTransitionClip(const EditClip& clip) noexcept { return clip.kind == EditClipKind::Motion; }

size_t HtmlMotionTransitionCount(const EditTimeline& timeline) noexcept {
    size_t n = 0;
    for (const auto& c : timeline.clips) {
        if (c.kind == EditClipKind::Motion) ++n;
    }
    return n;
}

bool IsHtmlMotionIdentity(const EditTimeline& timeline) noexcept {
    return timeline.htmlMotion.overlays.empty() && HtmlMotionTransitionCount(timeline) == 0;
}

bool IsValidHtmlMotionColor(const std::string& color) noexcept {
    return color.size() == 7 && color[0] == '#' && HexNibble(color[1]) && HexNibble(color[2]) && HexNibble(color[3]) &&
        HexNibble(color[4]) && HexNibble(color[5]) && HexNibble(color[6]);
}

std::vector<std::string> SplitMotionLines(const std::string& value) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : value) {
        if (ch == '\n') {
            // trim
            size_t a = cur.find_first_not_of(" \t\r");
            size_t b = cur.find_last_not_of(" \t\r");
            if (a != std::string::npos) out.push_back(cur.substr(a, b - a + 1));
            cur.clear();
            continue;
        }
        cur.push_back(ch);
    }
    size_t a = cur.find_first_not_of(" \t\r");
    size_t b = cur.find_last_not_of(" \t\r");
    if (a != std::string::npos) out.push_back(cur.substr(a, b - a + 1));
    return out;
}

bool IsValidMotionParamValue(const MotionParamDecl& decl, const std::string& value, std::string* why) {
    auto fail = [&](const std::string& msg) {
        if (why) *why = msg;
        return false;
    };
    switch (decl.type) {
        case MotionParamType::Text: {
            if (HasControlChars(value, false)) return fail("包含不允许的控制字符。");
            if (Utf8Length(value) > kHtmlMotionMaxParamTextLength) return fail("文本过长（最多 400 字符）。");
            return true;
        }
        case MotionParamType::Color: {
            if (!IsValidHtmlMotionColor(value)) return fail("颜色必须为 #RRGGBB 格式。");
            return true;
        }
        case MotionParamType::Lines:
        case MotionParamType::Code: {
            if (HasControlChars(value, true)) return fail("包含不允许的控制字符。");
            const std::vector<std::string> lines = SplitMotionLines(value);
            if (lines.empty()) return fail("至少需要一行内容。");
            // The template can only show maxLines rows; never above the global cap.
            const size_t cap = decl.maxLines > 0 ? std::min(decl.maxLines, kHtmlMotionMaxLines) : kHtmlMotionMaxLines;
            if (lines.size() > cap) return fail("行数超出上限（该模板最多 " + std::to_string(cap) + " 行）。");
            size_t total = 0;
            for (const auto& l : lines) {
                const size_t n = Utf8Length(l);
                if (n == 0) return fail("存在空行。");
                if (n > kHtmlMotionMaxParamTextLength) return fail("单行文本过长（最多 400 字符）。");
                total += n;
            }
            if (total > kHtmlMotionMaxParamTextLength * 8) return fail("内容过长。");
            return true;
        }
    }
    return false;
}

std::map<std::string, std::string> ResolveHtmlMotionParams(
    const HtmlMotionClipData& data,
    const HtmlMotionTemplateInfo& tpl)
{
    std::map<std::string, std::string> out;
    for (const auto& p : tpl.params) out[p.name] = p.defaultValue;
    for (const auto& [k, v] : data.params) out[k] = v;
    return out;
}

HtmlMotionClipData MakeHtmlMotionClipData(HtmlMotionTemplateId tpl) {
    HtmlMotionClipData d{};
    d.templateId = ToString(tpl);
    return d;
}

std::string HtmlMotionTemplateDisplayName(const std::string& templateId) {
    const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(templateId);
    return tpl ? tpl->name : templateId;
}

// ---------------------------------------------------------------------------
// Per-frame evaluation
// ---------------------------------------------------------------------------

EvaluatedHtmlMotionFrame EvaluateHtmlMotionFrame(const EditTimeline& timeline, int64_t timeline100ns) noexcept {
    EvaluatedHtmlMotionFrame f{};
    if (const EditClip* c = timeline.ClipAt(timeline100ns)) {
        if (c->kind == EditClipKind::Motion) {
            const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(c->htmlMotion.templateId);
            EvaluatedHtmlMotionLayer L{};
            L.transition = c;
            L.id = c->id;
            L.templateId = c->htmlMotion.templateId;
            L.track = -1;
            L.alpha = 1.0;
            L.localSec = static_cast<double>(timeline100ns - c->timelineStart100ns) / 1e7;
            L.durationSec = static_cast<double>(c->duration100ns) / 1e7;
            L.data = &c->htmlMotion;
            f.layers.push_back(std::move(L));
            f.transitionActive = true;
            f.opaqueTransition = tpl && tpl->opaqueBackground;
        }
    }
    for (const auto& o : timeline.htmlMotion.overlays) {
        if (timeline100ns < o.start100ns || timeline100ns >= o.End100ns()) continue;
        EvaluatedHtmlMotionLayer L{};
        L.overlay = &o;
        L.id = o.id;
        L.templateId = o.data.templateId;
        L.track = o.track;
        L.alpha = std::clamp(o.opacity, 0.0, 1.0) *
            ClipFadeAt(timeline100ns, o.start100ns, o.End100ns(), o.fadeIn100ns, o.fadeOut100ns);
        if (L.alpha <= 1e-4) continue;
        L.localSec = static_cast<double>(timeline100ns - o.start100ns) / 1e7;
        L.durationSec = static_cast<double>(o.duration100ns) / 1e7;
        L.data = &o.data;
        f.layers.push_back(std::move(L));
    }
    f.active = !f.layers.empty();
    return f;
}

// ---------------------------------------------------------------------------
// Edits
// ---------------------------------------------------------------------------

std::string MakeUniqueHtmlMotionClipId(const EditTimeline& timeline) {
    std::vector<bool> used;
    auto note = [&](const std::string& id) {
        const std::string p = "hclip-";
        if (id.size() <= p.size() || id.compare(0, p.size(), p) != 0) return;
        int64_t n = 0;
        for (size_t i = p.size(); i < id.size(); ++i) {
            if (id[i] < '0' || id[i] > '9') return;
            n = n * 10 + (id[i] - '0');
            if (n > 10'000'000) return;
        }
        if (n < 1) return;
        if (static_cast<size_t>(n) >= used.size()) used.resize(static_cast<size_t>(n) + 1, false);
        used[static_cast<size_t>(n)] = true;
    };
    for (const auto& c : timeline.clips) note(c.id);
    for (const auto& s : timeline.sources) note(s.id);
    for (const auto& m : timeline.markers) note(m.id);
    for (const auto& z : timeline.motion.zooms) note(z.id);
    for (const auto& c3 : timeline.motion.clips3d) note(c3.id);
    for (const auto& cm : timeline.scene.cameraMotions) note(cm.id);
    for (const auto& c : timeline.audio.clips) note(c.id);
    for (const auto& s : timeline.audio.sources) note(s.id);
    for (const auto& b : timeline.visual.blurRegions) note(b.id);
    for (const auto& sp : timeline.visual.spotlights) note(sp.id);
    for (const auto& ov : timeline.visual.overlays) note(ov.id);
    for (const auto& st : timeline.visual.stickers) note(st.id);
    for (const auto& h : timeline.htmlMotion.overlays) note(h.id);
    for (const auto& cue : timeline.subtitles.cues) note(cue.id);
    for (size_t n = 1;; ++n) {
        if (n >= used.size() || !used[n]) return "hclip-" + std::to_string(n);
    }
}

namespace {

Result<EditTimeline> FinishHtmlMotion(EditTimeline next) {
    next.htmlMotion.Sort();
    return NormalizeEditTimeline(std::move(next));
}

const HtmlMotionClipData* FindDataIn(const EditTimeline& t, const std::string& id, bool* isTransition) noexcept {
    if (const HtmlMotionClip* o = t.htmlMotion.Find(id)) {
        if (isTransition) *isTransition = false;
        return &o->data;
    }
    if (const EditClip* c = t.FindClip(id)) {
        if (c->kind == EditClipKind::Motion) {
            if (isTransition) *isTransition = true;
            return &c->htmlMotion;
        }
    }
    return nullptr;
}

} // namespace

ErrorInfo HtmlMotionTemplateMaxDurationProblem(const HtmlMotionClipData& data, int64_t duration100ns, const std::string& tag) {
    const HtmlMotionTemplateInfo* info = FindHtmlMotionTemplate(data.templateId);
    if (!info || !(info->maxDurationSec > 0.0)) return ErrorInfo::Success();
    const int64_t maxDur = static_cast<int64_t>(std::llround(info->maxDurationSec * 1e7));
    if (duration100ns <= maxDur) return ErrorInfo::Success();
    return ErrorInfo::Make(
        ErrorCode::InvalidArgument,
        tag + " 时长不能超过模板「" + info->name + "」的上限 " + std::to_string(static_cast<long long>(info->maxDurationSec)) + " s。");
}

const HtmlMotionClipData* FindHtmlMotionClipData(const EditTimeline& timeline, const std::string& id, bool* isTransition) noexcept {
    return FindDataIn(timeline, id, isTransition);
}

Result<EditTimeline> AddHtmlMotionOverlay(const EditTimeline& timeline, HtmlMotionClip clip) {
    EditTimeline next = timeline;
    if (clip.data.templateId.empty()) clip.data.templateId = ToString(HtmlMotionTemplateId::ChapterOpener);
    DropIdentityEdits(clip.data.edits);
    if (clip.id.empty()) clip.id = MakeUniqueHtmlMotionClipId(next);
    if (next.htmlMotion.Find(clip.id) || next.FindClip(clip.id)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "ID 已存在：" + clip.id);
    }
    if (ErrorInfo e = HtmlMotionTemplateMaxDurationProblem(clip.data, clip.duration100ns, "HTML 动效叠加"); !e.Ok()) {
        return Result<EditTimeline>::Failure(e);
    }
    if (clip.track < 0) clip.track = LowestFreeTrack(next.htmlMotion, clip.start100ns, clip.End100ns(), "");
    next.htmlMotion.overlays.push_back(std::move(clip));
    return FinishHtmlMotion(std::move(next));
}

Result<EditTimeline> UpdateHtmlMotionOverlay(const EditTimeline& timeline, const HtmlMotionClip& clip) {
    EditTimeline next = timeline;
    HtmlMotionClip* found = FindIn(next.htmlMotion.overlays, clip.id);
    if (!found) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "HTML 动效图层中不存在 ID 为 \"" + clip.id + "\" 的片段。");
    }
    HtmlMotionClip copy = clip;
    DropIdentityEdits(copy.data.edits);
    if (ErrorInfo e = HtmlMotionTemplateMaxDurationProblem(copy.data, copy.duration100ns, "HTML 动效叠加"); !e.Ok()) {
        return Result<EditTimeline>::Failure(e);
    }
    *found = std::move(copy);
    return FinishHtmlMotion(std::move(next));
}

Result<EditTimeline> RemoveHtmlMotionOverlay(const EditTimeline& timeline, const std::string& id) {
    EditTimeline next = timeline;
    auto& list = next.htmlMotion.overlays;
    for (auto it = list.begin(); it != list.end(); ++it) {
        if (it->id == id) {
            list.erase(it);
            return FinishHtmlMotion(std::move(next));
        }
    }
    return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "HTML 动效图层中不存在 ID 为 \"" + id + "\" 的片段。");
}

Result<EditTimeline> SplitHtmlMotionOverlay(const EditTimeline& timeline, const std::string& id, int64_t timeline100ns) {
    const HtmlMotionClip* c = timeline.htmlMotion.Find(id);
    if (!c) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "HTML 动效图层中不存在 ID 为 \"" + id + "\" 的片段。");
    }
    if (timeline100ns <= c->start100ns || timeline100ns >= c->End100ns()) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument,
            "分割位置必须严格位于片段内部（" + std::to_string(static_cast<double>(c->start100ns) / 1e7) + " ~ " +
                std::to_string(static_cast<double>(c->End100ns()) / 1e7) + " s）。");
    }
    EditTimeline next = timeline;
    HtmlMotionClip left = *c;
    HtmlMotionClip right = *c;
    const int64_t leftDur = timeline100ns - c->start100ns;
    const int64_t rightDur = c->End100ns() - timeline100ns;
    left.duration100ns = leftDur;
    right.duration100ns = rightDur;
    right.start100ns = timeline100ns;
    right.id = MakeUniqueHtmlMotionClipId(next);
    ScaleFades(left, static_cast<double>(leftDur) / static_cast<double>(c->duration100ns), leftDur);
    ScaleFades(right, static_cast<double>(rightDur) / static_cast<double>(c->duration100ns), rightDur);
    HtmlMotionClip* dst = FindIn(next.htmlMotion.overlays, id);
    *dst = std::move(left);
    next.htmlMotion.overlays.push_back(std::move(right));
    return FinishHtmlMotion(std::move(next));
}

Result<EditTimeline> SetHtmlMotionClipData(const EditTimeline& timeline, const std::string& id, HtmlMotionClipData data) {
    EditTimeline next = timeline;
    DropIdentityEdits(data.edits);
    if (HtmlMotionClip* o = FindIn(next.htmlMotion.overlays, id)) {
        o->data = std::move(data);
        return FinishHtmlMotion(std::move(next));
    }
    for (auto& c : next.clips) {
        if (c.id == id && c.kind == EditClipKind::Motion) {
            c.htmlMotion = std::move(data);
            return FinishHtmlMotion(std::move(next));
        }
    }
    return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在 ID 为 \"" + id + "\" 的 HTML 动效片段。");
}

Result<EditTimeline> SetHtmlMotionParam(const EditTimeline& timeline, const std::string& id, const std::string& name, const std::string& value) {
    bool isTransition = false;
    const HtmlMotionClipData* data = FindDataIn(timeline, id, &isTransition);
    if (!data) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在 ID 为 \"" + id + "\" 的 HTML 动效片段。");
    }
    const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(data->templateId);
    if (!tpl) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "未知的 HTML 动效模板：" + data->templateId);
    }
    const MotionParamDecl* decl = FindMotionParamDecl(*tpl, name);
    if (!decl) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument, "模板 " + tpl->name + " 没有参数 \"" + name + "\"。");
    }
    std::string why;
    if (!IsValidMotionParamValue(*decl, value, &why)) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "参数 \"" + name + "\" 无效：" + why);
    }
    HtmlMotionClipData next = *data;
    if (value.empty() || value == decl->defaultValue) next.params.erase(name);
    else next.params[name] = value;
    return SetHtmlMotionClipData(timeline, id, std::move(next));
}

Result<EditTimeline> SetHtmlMotionElementEdit(const EditTimeline& timeline, const std::string& id, const MotionElementEdit& edit) {
    bool isTransition = false;
    const HtmlMotionClipData* data = FindDataIn(timeline, id, &isTransition);
    if (!data) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在 ID 为 \"" + id + "\" 的 HTML 动效片段。");
    }
    const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(data->templateId);
    if (!tpl) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "未知的 HTML 动效模板：" + data->templateId);
    }
    const MotionElementDecl* decl = FindMotionElementDecl(*tpl, edit.elementId);
    if (!decl) {
        return Result<EditTimeline>::Failure(
            ErrorCode::InvalidArgument, "模板 " + tpl->name + " 没有元素 \"" + edit.elementId + "\"。");
    }
    HtmlMotionClipData probe = *data;
    probe.edits = {edit};
    std::vector<ErrorInfo> problems = ValidateHtmlMotionClipData(probe, "元素编辑");
    if (!problems.empty()) {
        return Result<EditTimeline>::Failure(problems.front());
    }
    HtmlMotionClipData next = *data;
    MotionElementEdit* found = nullptr;
    for (auto& e : next.edits) {
        if (e.elementId == edit.elementId) { found = &e; break; }
    }
    if (edit.IsIdentity()) {
        if (found) next.edits.erase(next.edits.begin() + (found - next.edits.data()));
    } else if (found) {
        *found = edit;
    } else {
        next.edits.push_back(edit);
    }
    SortEdits(next.edits);
    return SetHtmlMotionClipData(timeline, id, std::move(next));
}

Result<EditTimeline> SetHtmlMotionCameraSlot(const EditTimeline& timeline, const std::string& id, bool show, const NormalizedRect2D& rect) {
    const HtmlMotionClipData* data = FindDataIn(timeline, id, nullptr);
    if (!data) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在 ID 为 \"" + id + "\" 的 HTML 动效片段。");
    }
    HtmlMotionClipData next = *data;
    next.showCameraSlot = show;
    next.cameraSlotRect = rect;
    return SetHtmlMotionClipData(timeline, id, std::move(next));
}

Result<EditTimeline> SetHtmlMotionAudio(const EditTimeline& timeline, const std::string& id, bool muted, double gain) {
    const HtmlMotionClipData* data = FindDataIn(timeline, id, nullptr);
    if (!data) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "时间线中不存在 ID 为 \"" + id + "\" 的 HTML 动效片段。");
    }
    if (!std::isfinite(gain) || gain < 0.0 || gain > kHtmlMotionMaxAudioGain) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "音频增益必须在 [0, 2] 内。");
    }
    HtmlMotionClipData next = *data;
    next.audioMuted = muted;
    next.audioGain = gain;
    return SetHtmlMotionClipData(timeline, id, std::move(next));
}

// ---------------------------------------------------------------------------
// Image-slot replacement files
// ---------------------------------------------------------------------------

namespace {

// Package-relative ("html-motion/x.png") path of a file already inside the
// package; "" when it lives elsewhere.
std::string RelativeInsidePackage(const std::filesystem::path& pkg, const std::filesystem::path& file) {
    auto canonical = [](const std::filesystem::path& p) {
        std::error_code e;
        std::filesystem::path c = std::filesystem::weakly_canonical(p, e);
        return e ? p.lexically_normal() : c;
    };
    const std::filesystem::path rel = canonical(file).lexically_relative(canonical(pkg));
    const std::string relUtf8 = PathToUtf8(rel);
    std::string normalized = relUtf8;
    for (auto& ch : normalized) {
        if (ch == '\\') ch = '/';
    }
    if (normalized.empty() || rel.is_absolute() || normalized == "." || normalized == ".." ||
        normalized.rfind("../", 0) == 0) {
        return "";
    }
    return normalized;
}

// Image-slot replacements are limited to the still-image formats the engine
// serves (PNG / JPEG / WebP / GIF, see html_motion_engine.cpp) and to
// kHtmlMotionImageMaxBytes, so a mis-pointed path (a video, a disc image, a
// truncated or empty file) is rejected before anything is copied into the
// package. The format is verified by file header, not by extension alone.
ErrorInfo HtmlMotionImageFileProblem(const std::filesystem::path& file, const std::string& display) {
    std::error_code ec;
    const uintmax_t size = std::filesystem::file_size(file, ec);
    if (ec) return ErrorInfo::Make(ErrorCode::IoError, "无法读取图片大小：" + display);
    if (size == 0) return ErrorInfo::Make(ErrorCode::InvalidArgument, "图片文件为空：" + display);
    if (size > kHtmlMotionImageMaxBytes) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            "图片超过 " + std::to_string(kHtmlMotionImageMaxBytes / (1024ull * 1024ull)) + " MiB 上限：" + display);
    }
    unsigned char head[12] = {};
    std::streamsize got = 0;
    {
        std::ifstream in(file, std::ios::binary);
        if (!in.is_open()) return ErrorInfo::Make(ErrorCode::IoError, "无法打开图片：" + display);
        in.read(reinterpret_cast<char*>(head), static_cast<std::streamsize>(sizeof(head)));
        got = in.gcount();
        if (got < 6) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "不是受支持的图片（仅支持 PNG / JPEG / WebP / GIF）：" + display);
        }
    }
    auto starts = [&](const void* sig, size_t n) { return std::memcmp(head, sig, n) == 0; };
    const bool png = starts("\x89PNG\r\n\x1a\n", 8);
    const bool jpeg = starts("\xFF\xD8\xFF", 3);
    const bool gif = starts("GIF87a", 6) || starts("GIF89a", 6);
    const bool webp = got >= 12 && starts("RIFF", 4) && std::memcmp(head + 8, "WEBP", 4) == 0;
    if (!(png || jpeg || gif || webp)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "不是受支持的图片（仅支持 PNG / JPEG / WebP / GIF）：" + display);
    }
    return ErrorInfo::Success();
}

} // namespace

Result<std::string> ResolveHtmlMotionPackageImagePath(
    const std::string& packageDirUtf8,
    const std::string& imagePathUtf8)
{
    if (packageDirUtf8.empty() || imagePathUtf8.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "工程目录或图片路径为空。");
    }
    const std::filesystem::path src = PathFromUtf8(imagePathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(src, ec) || !std::filesystem::is_regular_file(src, ec)) {
        return Result<std::string>::Failure(ErrorCode::IoError, "图片不存在：" + imagePathUtf8);
    }
    if (ErrorInfo e = HtmlMotionImageFileProblem(src, imagePathUtf8); !e.Ok()) return Result<std::string>::Failure(e);
    const std::filesystem::path pkg = PathFromUtf8(packageDirUtf8);
    const std::string inside = RelativeInsidePackage(pkg, src);
    if (!inside.empty()) return Result<std::string>::Success(inside);
    return Result<std::string>::Success("html-motion/" + PathToUtf8(src.filename()));
}

Result<std::string> CopyHtmlMotionImageIntoPackage(
    const std::string& packageDirUtf8,
    const std::string& imagePathUtf8,
    bool* outCreatedNew,
    const std::atomic<bool>* cancelFlag)
{
    if (outCreatedNew) *outCreatedNew = false;
    if (packageDirUtf8.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "工程目录为空，无法复制图片。");
    }
    if (imagePathUtf8.empty()) {
        return Result<std::string>::Failure(ErrorCode::InvalidArgument, "图片路径为空。");
    }
    const std::filesystem::path src = PathFromUtf8(imagePathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(src, ec) || !std::filesystem::is_regular_file(src, ec)) {
        return Result<std::string>::Failure(ErrorCode::IoError, "图片不存在：" + imagePathUtf8);
    }
    if (ErrorInfo e = HtmlMotionImageFileProblem(src, imagePathUtf8); !e.Ok()) return Result<std::string>::Failure(e);
    const std::filesystem::path pkg = PathFromUtf8(packageDirUtf8);

    // Already stored inside the package: reference it as-is (no duplicate copy).
    {
        const std::string inside = RelativeInsidePackage(pkg, src);
        if (!inside.empty()) return Result<std::string>::Success(inside);
    }

    const std::filesystem::path imageDir = pkg / PathFromUtf8("html-motion");
    ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(imageDir));
    if (!dirErr.Ok()) return Result<std::string>::Failure(dirErr);
    const std::string uniquePath = BuildUniqueExportFilePath(imagePathUtf8, PathToUtf8(imageDir));
    const std::filesystem::path dst = PathFromUtf8(uniquePath);
    if (AreSameFilePath(imagePathUtf8, PathToUtf8(dst))) {
        return Result<std::string>::Success(RelativeInsidePackage(pkg, dst));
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
    bool cancelled = false;
    while (in) {
        // A 32 MiB cap bounds the loop; the flag is polled per 1 MiB chunk so a
        // stopped MCP session never waits for the copy on its worker thread.
        if (cancelFlag && cancelFlag->load()) {
            cancelled = true;
            break;
        }
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got <= 0) break;
        out.write(buf.data(), got);
        if (!out.good()) break;
    }
    out.flush();
    const bool ok = !cancelled && out.good() && in.eof();
    out.close();
    in.close();
    if (!ok) {
        std::filesystem::remove(dst, ec);
        if (cancelled) return Result<std::string>::Failure(ErrorCode::Cancelled, "复制图片已取消：" + PathToUtf8(dst));
        return Result<std::string>::Failure(ErrorCode::IoError, "复制图片失败：" + PathToUtf8(dst));
    }
    const std::string rel = RelativeInsidePackage(pkg, dst);
    if (outCreatedNew) *outCreatedNew = true;
    return Result<std::string>::Success(rel.empty() ? ("html-motion/" + PathToUtf8(dst.filename())) : rel);
}

// ---------------------------------------------------------------------------
// Ripple remapping & validation
// ---------------------------------------------------------------------------

void RemapHtmlMotionTrackIntervals(
    HtmlMotionTrack& track,
    const std::function<std::optional<int64_t>(int64_t)>& mapPoint,
    const std::function<std::optional<int64_t>(int64_t)>& mapEnd)
{
    RemapOverlays(track.overlays, mapPoint, mapEnd);
}

std::vector<ErrorInfo> ValidateHtmlMotionClipData(const HtmlMotionClipData& data, const std::string& tag) {
    std::vector<ErrorInfo> problems;
    auto add = [&](std::string msg) {
        problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, std::move(msg)));
    };
    const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(data.templateId);
    if (!tpl) {
        add(tag + " 引用了未知的 HTML 动效模板：" + data.templateId);
        return problems;
    }
    for (const auto& [name, value] : data.params) {
        const MotionParamDecl* decl = FindMotionParamDecl(*tpl, name);
        if (!decl) {
            add(tag + " 含未知参数 \"" + name + "\"。");
            continue;
        }
        std::string why;
        if (!IsValidMotionParamValue(*decl, value, &why)) {
            add(tag + " 参数 \"" + name + "\" 无效：" + why);
        }
    }
    std::set<std::string> seen;
    for (const auto& e : data.edits) {
        const MotionElementDecl* decl = FindMotionElementDecl(*tpl, e.elementId);
        if (!decl) {
            add(tag + " 含未知元素 \"" + e.elementId + "\"。");
            continue;
        }
        if (!seen.insert(e.elementId).second) add(tag + " 元素编辑重复：" + e.elementId);
        const bool finite = std::isfinite(e.offsetX) && std::isfinite(e.offsetY) && std::isfinite(e.scale) && std::isfinite(e.rotationDeg);
        if (!finite || std::fabs(e.offsetX) > kHtmlMotionEditMaxOffset || std::fabs(e.offsetY) > kHtmlMotionEditMaxOffset) {
            add(tag + " 元素 " + e.elementId + " 的位移超出范围（±2 画布单位）。");
        }
        if (!std::isfinite(e.scale) || e.scale < kHtmlMotionEditMinScale || e.scale > kHtmlMotionEditMaxScale) {
            add(tag + " 元素 " + e.elementId + " 的缩放必须在 [0.1, 8] 内。");
        }
        if (!std::isfinite(e.rotationDeg) || std::fabs(e.rotationDeg) > kHtmlMotionEditMaxRotation) {
            add(tag + " 元素 " + e.elementId + " 的旋转必须在 ±360° 内。");
        }
        if (!e.color.empty() && !IsValidHtmlMotionColor(e.color)) {
            add(tag + " 元素 " + e.elementId + " 的颜色必须为 #RRGGBB 格式。");
        }
        if (e.fontWeight != 0 && (e.fontWeight < kHtmlMotionEditMinFontWeight || e.fontWeight > kHtmlMotionEditMaxFontWeight)) {
            add(tag + " 元素 " + e.elementId + " 的字重必须在 100~900 内。");
        }
        // Color / weight are text properties (same rule as the CLI).
        if (!e.color.empty() && decl->type != MotionElementType::Text) {
            add(tag + " 元素 " + e.elementId + " 不是文本元素，不能设置颜色。");
        }
        if (e.fontWeight != 0 && decl->type != MotionElementType::Text) {
            add(tag + " 元素 " + e.elementId + " 不是文本元素，不能设置字重。");
        }
        if (!e.imagePath.empty()) {
            if (decl->type != MotionElementType::Image || !tpl->hasImageSlot) {
                add(tag + " 元素 " + e.elementId + " 不是可替换的图片位。");
            } else {
                const std::filesystem::path p = PathFromUtf8(e.imagePath);
                if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) {
                    add(tag + " 元素 " + e.elementId + " 的图片必须为包内相对路径。");
                } else {
                    for (const auto& part : p) {
                        if (part == L"..") { add(tag + " 元素 " + e.elementId + " 的图片路径不能包含 ..。"); break; }
                    }
                }
            }
        }
    }
    if (data.showCameraSlot && !tpl->hasCameraSlot) {
        add(tag + " 所用模板没有摄像头画面位。");
    }
    if (!RectIsSane(data.cameraSlotRect)) {
        add(tag + " 的摄像头画面位区域无效。");
    }
    if (!std::isfinite(data.slotCornerRadius) || data.slotCornerRadius < 0.0 || data.slotCornerRadius > 1.0) {
        add(tag + " 的摄像头画面位圆角必须在 [0, 1] 内。");
    }
    if (!std::isfinite(data.audioGain) || data.audioGain < 0.0 || data.audioGain > kHtmlMotionMaxAudioGain) {
        add(tag + " 的音频增益必须在 [0, 2] 内。");
    }
    return problems;
}

std::vector<ErrorInfo> ValidateHtmlMotionTrack(
    const HtmlMotionTrack& track,
    int64_t timelineDuration100ns,
    const std::vector<std::string>& reservedIds)
{
    std::vector<ErrorInfo> problems;
    std::set<std::string> used(reservedIds.begin(), reservedIds.end());
    const int64_t total = timelineDuration100ns;
    for (const auto& c : track.overlays) {
        const std::string tag = "HTML 动效片段 " + (c.id.empty() ? std::string("(无 ID)") : c.id);
        if (c.id.empty()) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "HTML 动效片段 ID 不能为空。"));
        } else if (!used.insert(c.id).second) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, "HTML 动效片段 ID 重复：" + c.id));
        }
        if (c.start100ns < 0) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 起点不能为负数。"));
        }
        if (c.duration100ns < kHtmlMotionClipMinDuration100ns || c.duration100ns > kHtmlMotionClipMaxDuration100ns) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 时长无效。"));
        } else if (ErrorInfo e = HtmlMotionTemplateMaxDurationProblem(c.data, c.duration100ns, tag); !e.Ok()) {
            // Known template: its maxDurationSec bounds overlay cards too (same rule as Add / Update).
            problems.push_back(e);
        }
        if (total <= 0) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 所在时间线为空，无法包含 HTML 动效片段。"));
        } else if (c.start100ns > total || c.duration100ns > total - c.start100ns) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 超出时间线末尾。"));
        }
        if (c.track < 0 || c.track >= kHtmlMotionMaxOverlayTracks) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 图层索引必须在 [0, " +
                std::to_string(kHtmlMotionMaxOverlayTracks - 1) + "] 内。"));
        }
        if (!std::isfinite(c.opacity) || c.opacity < 0.0 || c.opacity > 1.0) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 的不透明度必须在 [0, 1] 内。"));
        }
        if (c.fadeIn100ns < 0 || c.fadeIn100ns > kHtmlMotionMaxFade100ns ||
            c.fadeOut100ns < 0 || c.fadeOut100ns > kHtmlMotionMaxFade100ns) {
            problems.push_back(ErrorInfo::Make(ErrorCode::InvalidArgument, tag + " 淡入/淡出时长必须在 [0, 5 s] 内。"));
        }
        for (const ErrorInfo& e : ValidateHtmlMotionClipData(c.data, tag)) problems.push_back(e);
    }
    return problems;
}

// ---------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------

JsonValue HtmlMotionClipDataToJson(const HtmlMotionClipData& d) {
    JsonValue o = JsonValue::MakeObject();
    o["template"] = JsonValue::MakeString(d.templateId);
    if (!d.params.empty()) {
        JsonValue p = JsonValue::MakeObject();
        for (const auto& [k, v] : d.params) p[k] = JsonValue::MakeString(v);
        o["params"] = std::move(p);
    }
    if (!d.edits.empty()) {
        JsonValue arr = JsonValue::MakeArray();
        for (const auto& e : d.edits) {
            JsonValue ev = JsonValue::MakeObject();
            ev["elementId"] = JsonValue::MakeString(e.elementId);
            if (e.hidden) ev["hidden"] = JsonValue::MakeBool(true);
            if (e.offsetX != 0.0) ev["offsetX"] = JsonValue::MakeNumber(e.offsetX);
            if (e.offsetY != 0.0) ev["offsetY"] = JsonValue::MakeNumber(e.offsetY);
            if (e.scale != 1.0) ev["scale"] = JsonValue::MakeNumber(e.scale);
            if (e.rotationDeg != 0.0) ev["rotation"] = JsonValue::MakeNumber(e.rotationDeg);
            if (!e.color.empty()) ev["color"] = JsonValue::MakeString(e.color);
            if (e.fontWeight != 0) ev["fontWeight"] = JsonValue::MakeNumber(static_cast<double>(e.fontWeight));
            if (!e.imagePath.empty()) ev["image"] = JsonValue::MakeString(e.imagePath);
            arr.Push(std::move(ev));
        }
        o["edits"] = std::move(arr);
    }
    if (d.showCameraSlot) o["cameraSlot"] = JsonValue::MakeBool(true);
    const bool defaultRect = d.cameraSlotRect.left == 0.70 && d.cameraSlotRect.top == 0.66 &&
        d.cameraSlotRect.width == 0.24 && d.cameraSlotRect.height == 0.28;
    if (!defaultRect) o["slotRect"] = RectJson(d.cameraSlotRect);
    if (d.slotCornerRadius != 0.08) o["slotRadius"] = JsonValue::MakeNumber(d.slotCornerRadius);
    if (d.audioMuted) o["audioMuted"] = JsonValue::MakeBool(true);
    if (d.audioGain != 1.0) o["audioGain"] = JsonValue::MakeNumber(d.audioGain);
    return o;
}

Result<HtmlMotionClipData> ParseHtmlMotionClipDataJson(const JsonValue& value, const char* what) {
    const std::string prefix = std::string(what) + " 的 htmlMotion ";
    auto fail = [&](const std::string& msg) { return Result<HtmlMotionClipData>::Failure(ErrorCode::InvalidArgument, prefix + msg); };
    if (!value.IsObject()) return fail("必须是对象。");
    HtmlMotionClipData d{};
    ErrorInfo err = ReadOptString(value, "template", d.templateId);
    if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
    if (d.templateId.empty()) return fail("缺少 template。");
    if (const JsonValue* params = value.Find("params")) {
        if (!params->IsObject()) return fail("params 必须为对象。");
        for (const auto& [k, v] : params->objectVal) {
            if (!v.IsString()) return fail("参数 " + k + " 必须为字符串。");
            d.params[k] = v.stringVal;
        }
    }
    if (const JsonValue* edits = value.Find("edits")) {
        if (!edits->IsArray()) return fail("edits 必须为数组。");
        // Element ids are checked here (not only by the validator) so that an
        // unknown element is reported even when its edit carries no change and
        // would otherwise be dropped as an identity edit below.
        const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(d.templateId);
        for (const auto& ev : edits->arrayVal) {
            if (!ev.IsObject()) return fail("edits 元素必须是对象。");
            MotionElementEdit e{};
            e.elementId = ev.GetString("elementId");
            if (e.elementId.empty()) return fail("元素编辑缺少 elementId。");
            if (tpl && !FindMotionElementDecl(*tpl, e.elementId)) return fail("含未知元素 \"" + e.elementId + "\"。");
            err = ReadOptBool(ev, "hidden", e.hidden);
            if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
            err = ReadOptDouble(ev, "offsetX", e.offsetX);
            if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
            err = ReadOptDouble(ev, "offsetY", e.offsetY);
            if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
            err = ReadOptDouble(ev, "scale", e.scale);
            if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
            err = ReadOptDouble(ev, "rotation", e.rotationDeg);
            if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
            e.color = ev.GetString("color");
            int fw = 0;
            err = ReadOptInt(ev, "fontWeight", fw);
            if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
            e.fontWeight = fw;
            e.imagePath = ev.GetString("image");
            d.edits.push_back(std::move(e));
        }
    }
    err = ReadOptBool(value, "cameraSlot", d.showCameraSlot);
    if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
    if (const JsonValue* r = value.Find("slotRect")) {
        err = ParseRectJson(*r, d.cameraSlotRect);
        if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
    }
    err = ReadOptDouble(value, "slotRadius", d.slotCornerRadius);
    if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
    err = ReadOptBool(value, "audioMuted", d.audioMuted);
    if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
    err = ReadOptDouble(value, "audioGain", d.audioGain);
    if (!err.Ok()) return Result<HtmlMotionClipData>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, prefix + err.message));
    DropIdentityEdits(d.edits);
    return Result<HtmlMotionClipData>::Success(std::move(d));
}

namespace {

JsonValue ClipTimingJson(const HtmlMotionClip& c) {
    JsonValue item = JsonValue::MakeObject();
    item["id"] = JsonValue::MakeString(c.id);
    item["start100ns"] = JsonValue::MakeNumber(static_cast<double>(c.start100ns));
    item["duration100ns"] = JsonValue::MakeNumber(static_cast<double>(c.duration100ns));
    if (c.track != 0) item["track"] = JsonValue::MakeNumber(static_cast<double>(c.track));
    if (c.opacity != 1.0) item["opacity"] = JsonValue::MakeNumber(c.opacity);
    if (c.fadeIn100ns != kHtmlMotionDefaultFade100ns) item["fadeIn100ns"] = JsonValue::MakeNumber(static_cast<double>(c.fadeIn100ns));
    if (c.fadeOut100ns != kHtmlMotionDefaultFade100ns) item["fadeOut100ns"] = JsonValue::MakeNumber(static_cast<double>(c.fadeOut100ns));
    if (!c.label.empty()) item["label"] = JsonValue::MakeString(c.label);
    return item;
}

ErrorInfo ParseClipTimingJson(const JsonValue& item, HtmlMotionClip& c) {
    c.id = item.GetString("id");
    // Strict: a start / duration that is present but not an integral number is
    // an error, never a silent 0; negative integers are preserved so
    // ValidateHtmlMotionTrack rejects them instead of clamping to 0.
    int64_t v = 0;
    ErrorInfo err = ReadOptInt64(item, "start100ns", v);
    if (!err.Ok()) return err;
    c.start100ns = v;
    v = 0;
    err = ReadOptInt64(item, "duration100ns", v);
    if (!err.Ok()) return err;
    c.duration100ns = v;
    err = ReadOptInt(item, "track", c.track);
    if (!err.Ok()) return err;
    err = ReadOptDouble(item, "opacity", c.opacity);
    if (!err.Ok()) return err;
    int64_t fade = 0;
    err = ReadOptInt64(item, "fadeIn100ns", fade);
    if (!err.Ok()) return err;
    if (item.Find("fadeIn100ns")) c.fadeIn100ns = fade;
    err = ReadOptInt64(item, "fadeOut100ns", fade);
    if (!err.Ok()) return err;
    if (item.Find("fadeOut100ns")) c.fadeOut100ns = fade;
    c.label = item.GetString("label");
    return ErrorInfo::Success();
}

} // namespace

JsonValue HtmlMotionTrackToJson(const HtmlMotionTrack& track) {
    JsonValue o = JsonValue::MakeObject();
    if (!track.overlays.empty()) {
        JsonValue arr = JsonValue::MakeArray();
        for (const auto& c : track.overlays) {
            JsonValue item = ClipTimingJson(c);
            item["htmlMotion"] = HtmlMotionClipDataToJson(c.data);
            arr.Push(std::move(item));
        }
        o["overlays"] = std::move(arr);
    }
    return o;
}

Result<HtmlMotionTrack> ParseHtmlMotionTrackJson(const JsonValue& value) {
    if (!value.IsObject()) {
        return Result<HtmlMotionTrack>::Failure(ErrorCode::InvalidArgument, "edit_timeline.json 的 htmlMotion 字段必须是对象。");
    }
    HtmlMotionTrack t{};
    if (const JsonValue* arr = value.Find("overlays")) {
        if (!arr->IsArray()) {
            return Result<HtmlMotionTrack>::Failure(ErrorCode::InvalidArgument, "htmlMotion.overlays 必须为数组。");
        }
        for (const auto& item : arr->arrayVal) {
            if (!item.IsObject()) {
                return Result<HtmlMotionTrack>::Failure(ErrorCode::InvalidArgument, "htmlMotion.overlays 元素必须是对象。");
            }
            HtmlMotionClip c{};
            ErrorInfo err = ParseClipTimingJson(item, c);
            if (!err.Ok()) return Result<HtmlMotionTrack>::Failure(ErrorInfo::Make(ErrorCode::InvalidArgument, "htmlMotion.overlays：" + err.message));
            if (c.id.empty()) {
                return Result<HtmlMotionTrack>::Failure(ErrorCode::InvalidArgument, "htmlMotion.overlays 片段缺少 id。");
            }
            const JsonValue* data = item.Find("htmlMotion");
            if (!data) {
                return Result<HtmlMotionTrack>::Failure(ErrorCode::InvalidArgument, "htmlMotion.overlays 片段 " + c.id + " 缺少 htmlMotion 数据。");
            }
            Result<HtmlMotionClipData> parsed = ParseHtmlMotionClipDataJson(*data, "htmlMotion.overlays 片段");
            if (!parsed.Ok()) return Result<HtmlMotionTrack>::Failure(parsed.error);
            c.data = std::move(parsed.value);
            t.overlays.push_back(std::move(c));
        }
    }
    t.Sort();
    return Result<HtmlMotionTrack>::Success(std::move(t));
}

std::string FormatHtmlMotionSummary(const EditTimeline& timeline) {
    const size_t transitions = HtmlMotionTransitionCount(timeline);
    const size_t overlays = timeline.htmlMotion.overlays.size();
    if (transitions == 0 && overlays == 0) return "HTML 动效 无";
    std::ostringstream oss;
    oss << "HTML 动效 转场=" << transitions << " · 叠加=" << overlays;
    return oss.str();
}

} // namespace mortalsc
