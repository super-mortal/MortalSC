#include "mortalsc/cursor_motion.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/config.h"
#include "mortalsc/json_lite.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <sstream>

namespace mortalsc {

namespace {

constexpr double kPi = 3.14159265358979323846;

std::string ToLowerAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

float SmoothStep(float edge0, float edge1, float x) noexcept {
    if (edge1 <= edge0) return x >= edge1 ? 1.0f : 0.0f;
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Natural angular frequency (rad/s) for the critically-damped 2nd-order spring.
double SpringOmegaRadPerSec(CursorSmoothPreset preset) noexcept {
    switch (preset) {
        case CursorSmoothPreset::Raw: return 0.0;
        case CursorSmoothPreset::Fast: return 2.0 * kPi * 14.0;
        case CursorSmoothPreset::Moderate: return 2.0 * kPi * 7.5;
        case CursorSmoothPreset::Smooth: return 2.0 * kPi * 3.8;
    }
    return 2.0 * kPi * 7.5;
}

// Half-width (seconds) of the localized C^1 click-anchor correction window.
double AnchorWindowSec(CursorSmoothPreset preset) noexcept {
    switch (preset) {
        case CursorSmoothPreset::Raw: return 0.0;
        case CursorSmoothPreset::Fast: return 0.11;
        case CursorSmoothPreset::Moderate: return 0.18;
        case CursorSmoothPreset::Smooth: return 0.26;
    }
    return 0.18;
}

// Critically-damped 2nd-order spring exact exponential step (unconditionally stable).
inline void StepCriticallyDampedSpring(
    double target,
    double omega,
    double dt,
    double expTerm,
    double& pos,
    double& vel) noexcept
{
    const double d = pos - target;
    const double temp = (vel + omega * d) * dt;
    pos = target + expTerm * (d + temp);
    vel = expTerm * (vel - omega * temp);
}

bool FilterZeroPhaseSpringAxis(
    const std::vector<float>& input,
    double omega,
    double dt,
    const std::atomic<bool>* cancelFlag,
    std::vector<float>& output)
{
    const size_t n = input.size();
    output.resize(n);
    if (n == 0) return true;
    if (n == 1 || omega <= 0.0) {
        output = input;
        return true;
    }

    const double expTerm = std::exp(-omega * dt);
    const size_t pad = std::min<size_t>(n - 1, static_cast<size_t>(std::ceil(3.0 / (omega * dt))));

    std::vector<float> forward(n);

    // Forward pass with reflected boundary warm-up to eliminate start transient.
    double pos = static_cast<double>(input[0]);
    double vel = 0.0;
    for (size_t i = pad; i > 0; --i) {
        const double reflected = 2.0 * static_cast<double>(input[0]) - static_cast<double>(input[i]);
        StepCriticallyDampedSpring(reflected, omega, dt, expTerm, pos, vel);
    }
    for (size_t i = 0; i < n; ++i) {
        if ((i & 4095u) == 0 && cancelFlag && cancelFlag->load()) {
            return false;
        }
        StepCriticallyDampedSpring(static_cast<double>(input[i]), omega, dt, expTerm, pos, vel);
        forward[i] = static_cast<float>(pos);
    }

    // Backward pass on forward output -> exact zero-phase response H(jw)*H(-jw) = |H(jw)|^2.
    pos = static_cast<double>(forward[n - 1]);
    vel = 0.0;
    for (size_t i = pad; i > 0; --i) {
        const double reflected = 2.0 * static_cast<double>(forward[n - 1]) - static_cast<double>(forward[n - 1 - i]);
        StepCriticallyDampedSpring(reflected, omega, dt, expTerm, pos, vel);
    }
    for (size_t idx = n; idx-- > 0;) {
        if ((idx & 4095u) == 0 && cancelFlag && cancelFlag->load()) {
            return false;
        }
        StepCriticallyDampedSpring(static_cast<double>(forward[idx]), omega, dt, expTerm, pos, vel);
        output[idx] = static_cast<float>(pos);
    }
    return true;
}

// Strict whitelist of allowed keycap tokens (modifiers + canonical VirtualKeyComboToken
// names) so arbitrary English words or typed text can never pass through into key hints.
bool IsAllowedKeycapToken(const std::string& tok) {
    if (tok.empty() || tok.size() > 12) return false;
    if (tok.size() == 1) {
        const unsigned char c = static_cast<unsigned char>(tok[0]);
        return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    }
    if (tok[0] == 'F' && tok.size() <= 3) {
        int fn = 0;
        bool allDigits = true;
        for (size_t i = 1; i < tok.size(); ++i) {
            if (tok[i] < '0' || tok[i] > '9') { allDigits = false; break; }
            fn = fn * 10 + (tok[i] - '0');
        }
        if (allDigits && fn >= 1 && fn <= 24) return true;
    }
    static const char* const kAllowed[] = {
        "Ctrl", "Alt", "Shift", "Win",
        "Enter", "Esc", "Space", "Tab", "Backspace", "Delete", "Insert",
        "Home", "End", "PageUp", "PageDown",
        "Left", "Right", "Up", "Down",
        "Plus", "Minus", "Comma", "Period", "Semicolon", "Slash",
        "Backtick", "LBracket", "Backslash", "RBracket", "Quote"
    };
    for (const char* allowed : kAllowed) {
        if (tok == allowed) return true;
    }
    return false;
}

bool SplitSafeComboTokens(const std::string& combo, std::vector<std::string>& outTokens) {
    outTokens.clear();
    if (combo.empty() || combo.size() > 64) return false;
    size_t start = 0;
    while (start <= combo.size()) {
        size_t plus = combo.find('+', start);
        const std::string part = (plus == std::string::npos)
            ? combo.substr(start)
            : combo.substr(start, plus - start);
        if (!IsAllowedKeycapToken(part)) {
            outTokens.clear();
            return false;
        }
        outTokens.push_back(part);
        if (outTokens.size() > 6) {
            outTokens.clear();
            return false;
        }
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    return !outTokens.empty();
}

} // namespace

const char* ToString(CursorSmoothPreset preset) noexcept {
    switch (preset) {
        case CursorSmoothPreset::Raw: return "raw";
        case CursorSmoothPreset::Fast: return "fast";
        case CursorSmoothPreset::Moderate: return "moderate";
        case CursorSmoothPreset::Smooth: return "smooth";
    }
    return "moderate";
}

bool ParseCursorSmoothPreset(const std::string& text, CursorSmoothPreset& out) noexcept {
    const std::string l = ToLowerAscii(text);
    if (l == "raw" || l == "off" || l == "none") { out = CursorSmoothPreset::Raw; return true; }
    if (l == "fast" || l == "quick") { out = CursorSmoothPreset::Fast; return true; }
    if (l == "moderate" || l == "medium" || l == "balanced") { out = CursorSmoothPreset::Moderate; return true; }
    if (l == "smooth" || l == "cinematic") { out = CursorSmoothPreset::Smooth; return true; }
    return false;
}

const char* ToString(CursorShapeOverride shape) noexcept {
    switch (shape) {
        case CursorShapeOverride::Auto: return "auto";
        case CursorShapeOverride::Hidden: return "hidden";
        case CursorShapeOverride::Arrow: return "arrow";
        case CursorShapeOverride::Hand: return "hand";
        case CursorShapeOverride::IBeam: return "ibeam";
        case CursorShapeOverride::Cross: return "cross";
        case CursorShapeOverride::Grab: return "grab";
        case CursorShapeOverride::Forbidden: return "forbidden";
        case CursorShapeOverride::TouchDot: return "touch";
    }
    return "auto";
}

bool ParseCursorShapeOverride(const std::string& text, CursorShapeOverride& out) noexcept {
    const std::string l = ToLowerAscii(text);
    if (l == "auto") { out = CursorShapeOverride::Auto; return true; }
    if (l == "hidden" || l == "none" || l == "hide") { out = CursorShapeOverride::Hidden; return true; }
    if (l == "arrow" || l == "pointer") { out = CursorShapeOverride::Arrow; return true; }
    if (l == "hand" || l == "link") { out = CursorShapeOverride::Hand; return true; }
    if (l == "ibeam" || l == "text" || l == "i-beam") { out = CursorShapeOverride::IBeam; return true; }
    if (l == "cross" || l == "crosshair") { out = CursorShapeOverride::Cross; return true; }
    if (l == "grab" || l == "move") { out = CursorShapeOverride::Grab; return true; }
    if (l == "forbidden" || l == "no" || l == "disabled") { out = CursorShapeOverride::Forbidden; return true; }
    if (l == "touch" || l == "touchdot" || l == "dot") { out = CursorShapeOverride::TouchDot; return true; }
    return false;
}

const char* ToString(ResolvedCursorShape shape) noexcept {
    switch (shape) {
        case ResolvedCursorShape::None: return "none";
        case ResolvedCursorShape::Arrow: return "arrow";
        case ResolvedCursorShape::Hand: return "hand";
        case ResolvedCursorShape::IBeam: return "ibeam";
        case ResolvedCursorShape::Cross: return "cross";
        case ResolvedCursorShape::Grab: return "grab";
        case ResolvedCursorShape::Forbidden: return "forbidden";
        case ResolvedCursorShape::TouchDot: return "touch";
        case ResolvedCursorShape::Wait: return "wait";
        case ResolvedCursorShape::ResizeNS: return "sizens";
        case ResolvedCursorShape::ResizeWE: return "sizewe";
        case ResolvedCursorShape::ResizeNWSE: return "sizenwse";
        case ResolvedCursorShape::ResizeNESW: return "sizenesw";
        case ResolvedCursorShape::Help: return "help";
    }
    return "arrow";
}

const char* ToString(ClickEffectStyle style) noexcept {
    switch (style) {
        case ClickEffectStyle::None: return "none";
        case ClickEffectStyle::Ripple: return "ripple";
        case ClickEffectStyle::SoftGlow: return "glow";
        case ClickEffectStyle::DoubleRing: return "double-ring";
        case ClickEffectStyle::FocusFlash: return "flash";
    }
    return "ripple";
}

bool ParseClickEffectStyle(const std::string& text, ClickEffectStyle& out) noexcept {
    const std::string l = ToLowerAscii(text);
    if (l == "none" || l == "off") { out = ClickEffectStyle::None; return true; }
    if (l == "ripple") { out = ClickEffectStyle::Ripple; return true; }
    if (l == "glow" || l == "soft-glow" || l == "softglow") { out = ClickEffectStyle::SoftGlow; return true; }
    if (l == "double-ring" || l == "doublering" || l == "double_ring") { out = ClickEffectStyle::DoubleRing; return true; }
    if (l == "flash" || l == "focus-flash" || l == "focusflash") { out = ClickEffectStyle::FocusFlash; return true; }
    return false;
}

const char* ToString(KeyHintPosition pos) noexcept {
    switch (pos) {
        case KeyHintPosition::BottomCenter: return "bottom-center";
        case KeyHintPosition::BottomLeft: return "bottom-left";
        case KeyHintPosition::BottomRight: return "bottom-right";
        case KeyHintPosition::TopCenter: return "top-center";
    }
    return "bottom-center";
}

bool ParseKeyHintPosition(const std::string& text, KeyHintPosition& out) noexcept {
    const std::string l = ToLowerAscii(text);
    if (l == "bottom-center" || l == "bottom_center") { out = KeyHintPosition::BottomCenter; return true; }
    if (l == "bottom-left" || l == "bottom_left") { out = KeyHintPosition::BottomLeft; return true; }
    if (l == "bottom-right" || l == "bottom_right") { out = KeyHintPosition::BottomRight; return true; }
    if (l == "top-center" || l == "top_center") { out = KeyHintPosition::TopCenter; return true; }
    return false;
}

ResolvedCursorShape ResolveCursorShape(int32_t recordedShapeId, CursorShapeOverride overrideShape) noexcept {
    switch (overrideShape) {
        case CursorShapeOverride::Hidden: return ResolvedCursorShape::None;
        case CursorShapeOverride::Arrow: return ResolvedCursorShape::Arrow;
        case CursorShapeOverride::Hand: return ResolvedCursorShape::Hand;
        case CursorShapeOverride::IBeam: return ResolvedCursorShape::IBeam;
        case CursorShapeOverride::Cross: return ResolvedCursorShape::Cross;
        case CursorShapeOverride::Grab: return ResolvedCursorShape::Grab;
        case CursorShapeOverride::Forbidden: return ResolvedCursorShape::Forbidden;
        case CursorShapeOverride::TouchDot: return ResolvedCursorShape::TouchDot;
        case CursorShapeOverride::Auto: break;
    }
    switch (recordedShapeId) {
        case 1: return ResolvedCursorShape::Arrow;      // IDC_ARROW
        case 2: return ResolvedCursorShape::IBeam;      // IDC_IBEAM
        case 3: return ResolvedCursorShape::Wait;       // IDC_WAIT
        case 4: return ResolvedCursorShape::Cross;      // IDC_CROSS
        case 5: return ResolvedCursorShape::Arrow;      // IDC_UPARROW
        case 6: return ResolvedCursorShape::ResizeNWSE; // IDC_SIZENWSE
        case 7: return ResolvedCursorShape::ResizeNESW; // IDC_SIZENESW
        case 8: return ResolvedCursorShape::ResizeWE;   // IDC_SIZEWE
        case 9: return ResolvedCursorShape::ResizeNS;   // IDC_SIZENS
        case 10: return ResolvedCursorShape::Grab;      // IDC_SIZEALL
        case 11: return ResolvedCursorShape::Forbidden; // IDC_NO
        case 12: return ResolvedCursorShape::Hand;      // IDC_HAND
        case 13: return ResolvedCursorShape::Wait;      // IDC_APPSTARTING
        case 14: return ResolvedCursorShape::Help;      // IDC_HELP
        case 15: return ResolvedCursorShape::TouchDot;  // synthetic/touch shape
        default: return ResolvedCursorShape::Arrow;
    }
}

std::string FormatRgbHex(uint32_t rgba) {
    char buf[16];
    const uint32_t r = (rgba >> 24) & 0xFFu;
    const uint32_t g = (rgba >> 16) & 0xFFu;
    const uint32_t b = (rgba >> 8) & 0xFFu;
    const uint32_t a = rgba & 0xFFu;
    // Opaque colors keep the compact legacy "#RRGGBB" form; semi-transparent
    // colors are written as "#RRGGBBAA" so alpha survives manifest / AppConfig
    // persistence (ParseRgbHex accepts both forms).
    if (a == 0xFFu) {
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", r, g, b);
    } else {
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X%02X", r, g, b, a);
    }
    return std::string(buf);
}

bool ParseRgbHex(const std::string& text, uint32_t& outRgba) noexcept {
    std::string s = text;
    if (!s.empty() && s[0] == '#') {
        s.erase(s.begin());
    }
    if (s.size() != 6 && s.size() != 8) return false;
    uint32_t val = 0;
    for (char c : s) {
        val <<= 4;
        if (c >= '0' && c <= '9') val |= static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(c - 'A' + 10);
        else return false;
    }
    if (s.size() == 6) {
        outRgba = (val << 8) | 0xFFu;
    } else {
        outRgba = val;
    }
    return true;
}

CompositorSettings SanitizeCompositorSettings(const CompositorSettings& in) noexcept {
    CompositorSettings out = in;
    if (!std::isfinite(out.cursorScale)) out.cursorScale = 1.0f;
    out.cursorScale = std::clamp(out.cursorScale, 0.25f, 6.0f);

    if (!std::isfinite(out.idleHideTimeoutSec)) out.idleHideTimeoutSec = 3.0f;
    out.idleHideTimeoutSec = std::clamp(out.idleHideTimeoutSec, 0.2f, 8.0f);

    if (!std::isfinite(out.idleFadeDurationSec)) out.idleFadeDurationSec = 0.35f;
    out.idleFadeDurationSec = std::clamp(out.idleFadeDurationSec, 0.05f, 2.0f);

    if (!std::isfinite(out.clickOpacity)) out.clickOpacity = 0.85f;
    out.clickOpacity = std::clamp(out.clickOpacity, 0.0f, 1.0f);

    if (!std::isfinite(out.clickRadiusPx)) out.clickRadiusPx = 36.0f;
    out.clickRadiusPx = std::clamp(out.clickRadiusPx, 12.0f, 160.0f);

    if (!std::isfinite(out.keyHintFontSize)) out.keyHintFontSize = 18.0f;
    out.keyHintFontSize = std::clamp(out.keyHintFontSize, 12.0f, 40.0f);

    if (!std::isfinite(out.keyHintOpacity)) out.keyHintOpacity = 0.88f;
    out.keyHintOpacity = std::clamp(out.keyHintOpacity, 0.1f, 1.0f);

    if ((out.clickColorRgba & 0xFFu) == 0u) {
        out.clickColorRgba |= 0xFFu;
    }
    return out;
}

void CursorCoordinateMapper::MapToCanvas(double screenX, double screenY, float& outX, float& outY) const noexcept {
    const double localX = screenX - static_cast<double>(captureOriginX);
    const double localY = screenY - static_cast<double>(captureOriginY);
    const uint32_t srcW = (captureWidth > 0) ? captureWidth : outputWidth;
    const uint32_t srcH = (captureHeight > 0) ? captureHeight : outputHeight;
    if (srcW == 0 || srcH == 0 || outputWidth == 0 || outputHeight == 0) {
        outX = static_cast<float>(localX);
        outY = static_cast<float>(localY);
        return;
    }
    if (srcW == outputWidth && srcH == outputHeight) {
        outX = static_cast<float>(localX);
        outY = static_cast<float>(localY);
        return;
    }
    if (preserveAspectRatio) {
        const double srcAspect = static_cast<double>(srcW) / static_cast<double>(srcH);
        const double dstAspect = static_cast<double>(outputWidth) / static_cast<double>(outputHeight);
        double fitW = static_cast<double>(outputWidth);
        double fitH = static_cast<double>(outputHeight);
        double fitX = 0.0;
        double fitY = 0.0;
        if (srcAspect > dstAspect) {
            fitH = static_cast<double>(outputWidth) / srcAspect;
            fitY = (static_cast<double>(outputHeight) - fitH) * 0.5;
        } else {
            fitW = static_cast<double>(outputHeight) * srcAspect;
            fitX = (static_cast<double>(outputWidth) - fitW) * 0.5;
        }
        const double sx = fitW / static_cast<double>(srcW);
        const double sy = fitH / static_cast<double>(srcH);
        outX = static_cast<float>(fitX + localX * sx);
        outY = static_cast<float>(fitY + localY * sy);
    } else {
        const double sx = static_cast<double>(outputWidth) / static_cast<double>(srcW);
        const double sy = static_cast<double>(outputHeight) / static_cast<double>(srcH);
        outX = static_cast<float>(localX * sx);
        outY = static_cast<float>(localY * sy);
    }
}

bool ParseMouseEventJsonLine(const std::string& line, MouseEventRecord& out) {
    if (line.empty()) return false;
    JsonValue v;
    if (!ParseJson(line, v, nullptr) || !v.IsObject()) return false;
    const JsonValue* tVal = v.Find("t");
    if (!tVal || !tVal->IsNumber()) return false;
    out = MouseEventRecord{};
    out.tMs = v.GetInt("t", 0);
    out.type = v.GetString("type", "move");
    out.x = static_cast<int32_t>(v.GetInt("x", 0));
    out.y = static_cast<int32_t>(v.GetInt("y", 0));
    out.button = v.GetString("button", {});
    out.mods = v.GetString("mods", {});
    out.cursorShapeId = static_cast<int32_t>(v.GetInt("cursor", 1));
    out.visible = v.GetBool("visible", true);
    return true;
}

bool ParseKeyEventJsonLine(const std::string& line, KeyEventRecord& out) {
    if (line.empty()) return false;
    JsonValue v;
    if (!ParseJson(line, v, nullptr) || !v.IsObject()) return false;
    const JsonValue* tVal = v.Find("t");
    if (!tVal || !tVal->IsNumber()) return false;

    // Strict schema check: only allow the 4 privacy-safe keys (t, kind, mods, combo).
    for (const auto& kv : v.objectVal) {
        if (kv.first != "t" && kv.first != "kind" && kv.first != "mods" && kv.first != "combo") {
            return false;
        }
    }

    const std::string kind = v.GetString("kind", {});
    if (kind != "combo" && kind != "typing") {
        return false;
    }

    out = KeyEventRecord{};
    out.tMs = v.GetInt("t", 0);
    out.kind = kind;
    if (kind == "typing") {
        // Privacy invariant: typing indicator must never carry mods or combo text.
        if (!v.GetString("mods", {}).empty() || !v.GetString("combo", {}).empty()) {
            return false;
        }
        out.mods.clear();
        out.combo.clear();
        return true;
    }
    const std::string combo = v.GetString("combo", {});
    std::vector<std::string> tokens;
    if (!SplitSafeComboTokens(combo, tokens)) {
        return false;
    }
    const std::string mods = v.GetString("mods", {});
    if (!mods.empty()) {
        std::vector<std::string> modTokens;
        if (!SplitSafeComboTokens(mods, modTokens)) {
            return false;
        }
    }
    out.mods = mods;
    out.combo = combo;
    return true;
}

Result<std::vector<MouseEventRecord>> LoadMouseEventsJsonl(
    const std::string& pathUtf8,
    const std::atomic<bool>* cancelFlag)
{
    std::ifstream ifs(PathFromUtf8(pathUtf8), std::ios::binary);
    if (!ifs.is_open()) {
        return Result<std::vector<MouseEventRecord>>::Failure(
            ErrorCode::IoError, "无法打开鼠标事件轨：" + pathUtf8);
    }
    std::vector<MouseEventRecord> events;
    std::string line;
    size_t lineCount = 0;
    while (std::getline(ifs, line)) {
        if ((++lineCount & 2047u) == 0 && cancelFlag && cancelFlag->load()) {
            return Result<std::vector<MouseEventRecord>>::Failure(ErrorCode::Cancelled, "事件读取已取消。");
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        MouseEventRecord ev{};
        if (ParseMouseEventJsonLine(line, ev)) {
            events.push_back(std::move(ev));
        }
    }
    std::stable_sort(events.begin(), events.end(), [](const MouseEventRecord& a, const MouseEventRecord& b) {
        return a.tMs < b.tMs;
    });
    return Result<std::vector<MouseEventRecord>>::Success(std::move(events));
}

Result<std::vector<KeyEventRecord>> LoadKeyEventsJsonl(
    const std::string& pathUtf8,
    const std::atomic<bool>* cancelFlag)
{
    std::ifstream ifs(PathFromUtf8(pathUtf8), std::ios::binary);
    if (!ifs.is_open()) {
        return Result<std::vector<KeyEventRecord>>::Failure(
            ErrorCode::IoError, "无法打开快捷键事件轨：" + pathUtf8);
    }
    std::vector<KeyEventRecord> events;
    std::string line;
    size_t lineCount = 0;
    while (std::getline(ifs, line)) {
        if ((++lineCount & 2047u) == 0 && cancelFlag && cancelFlag->load()) {
            return Result<std::vector<KeyEventRecord>>::Failure(ErrorCode::Cancelled, "事件读取已取消。");
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        KeyEventRecord ev{};
        if (ParseKeyEventJsonLine(line, ev)) {
            events.push_back(std::move(ev));
        }
    }
    std::stable_sort(events.begin(), events.end(), [](const KeyEventRecord& a, const KeyEventRecord& b) {
        return a.tMs < b.tMs;
    });
    return Result<std::vector<KeyEventRecord>>::Success(std::move(events));
}

double ClickEffectDurationSec(ClickEffectStyle style) noexcept {
    switch (style) {
        case ClickEffectStyle::None: return 0.0;
        case ClickEffectStyle::Ripple: return 0.45;
        case ClickEffectStyle::SoftGlow: return 0.42;
        case ClickEffectStyle::DoubleRing: return 0.50;
        case ClickEffectStyle::FocusFlash: return 0.34;
    }
    return 0.45;
}

// ---------------------------------------------------------------------------
// ZeroPhaseSpringTrack
// ---------------------------------------------------------------------------

ErrorInfo ZeroPhaseSpringTrack::Build(
    const std::vector<MouseEventRecord>& rawEvents,
    const CursorCoordinateMapper& mapper,
    CursorSmoothPreset preset,
    double durationSecHint,
    const std::atomic<bool>* cancelFlag)
{
    posX_.clear();
    posY_.clear();
    clicks_.clear();
    states_.clear();
    preset_ = preset;
    startTimeSec_ = 0.0;
    endTimeSec_ = 0.0;
    sampleRateHz_ = kDefaultSampleRateHz;

    auto clearAllOnCancel = [&]() -> ErrorInfo {
        posX_.clear();
        posY_.clear();
        clicks_.clear();
        states_.clear();
        startTimeSec_ = 0.0;
        endTimeSec_ = 0.0;
        return ErrorInfo::Make(ErrorCode::Cancelled, "轨迹平滑已取消。");
    };

    if (rawEvents.empty()) {
        return ErrorInfo::Success();
    }
    if (cancelFlag && cancelFlag->load()) {
        return clearAllOnCancel();
    }

    // Map raw events to canvas coordinates and extract click anchors + state spans.
    struct MappedEv {
        double tSec = 0.0;
        float x = 0.0f;
        float y = 0.0f;
        int32_t shapeId = 1;
        bool visible = true;
        bool isDown = false;
        bool isUp = false;
        std::string button;
    };

    std::vector<MappedEv> mapped;
    mapped.reserve(rawEvents.size());
    for (size_t i = 0; i < rawEvents.size(); ++i) {
        if ((i & 4095u) == 0 && cancelFlag && cancelFlag->load()) {
            return clearAllOnCancel();
        }
        const auto& ev = rawEvents[i];
        MappedEv me{};
        me.tSec = std::max(0.0, static_cast<double>(ev.tMs) / 1000.0);
        mapper.MapToCanvas(static_cast<double>(ev.x), static_cast<double>(ev.y), me.x, me.y);
        me.shapeId = ev.cursorShapeId;
        me.visible = ev.visible;
        me.isDown = (ev.type == "down");
        me.isUp = (ev.type == "up");
        me.button = ev.button;
        mapped.push_back(std::move(me));
    }

    std::stable_sort(mapped.begin(), mapped.end(), [](const MappedEv& a, const MappedEv& b) {
        return a.tSec < b.tSec;
    });

    // Build compact state timeline (activity tracking, press/release tracking, shape/visibility).
    states_.reserve(mapped.size());
    bool anyDown = false;
    int heldCount = 0;
    float lastActX = mapped.front().x;
    float lastActY = mapped.front().y;
    double lastActSec = mapped.front().tSec;
    double lastPressSec = -10.0;
    double lastReleaseSec = -10.0;
    int32_t prevShape = mapped.front().shapeId;
    bool prevVis = mapped.front().visible;

    for (size_t i = 0; i < mapped.size(); ++i) {
        if ((i & 4095u) == 0 && cancelFlag && cancelFlag->load()) {
            return clearAllOnCancel();
        }
        const auto& me = mapped[i];
        const float dx = me.x - lastActX;
        const float dy = me.y - lastActY;
        const bool movedEnough = (dx * dx + dy * dy) > (1.5f * 1.5f);
        if (i == 0 || movedEnough || me.isDown || me.isUp || me.shapeId != prevShape || me.visible != prevVis) {
            lastActSec = me.tSec;
            lastActX = me.x;
            lastActY = me.y;
        }
        if (me.isDown) {
            ++heldCount;
            anyDown = true;
            lastPressSec = me.tSec;
            ClickEventAnchor anchor{};
            anchor.timeSec = me.tSec;
            anchor.x = me.x;
            anchor.y = me.y;
            anchor.button = me.button.empty() ? "left" : me.button;
            clicks_.push_back(std::move(anchor));
        } else if (me.isUp) {
            heldCount = std::max(0, heldCount - 1);
            anyDown = (heldCount > 0);
            lastReleaseSec = me.tSec;
        }
        prevShape = me.shapeId;
        prevVis = me.visible;

        StateKey sk{};
        sk.timeSec = me.tSec;
        sk.shapeId = me.shapeId;
        sk.visible = me.visible;
        sk.buttonDown = anyDown;
        sk.lastActivitySec = lastActSec;
        sk.lastPressSec = lastPressSec;
        sk.lastReleaseSec = lastReleaseSec;
        if (!states_.empty() && std::abs(states_.back().timeSec - sk.timeSec) < 1e-6) {
            states_.back() = sk;
        } else {
            states_.push_back(sk);
        }
    }

    startTimeSec_ = 0.0;
    endTimeSec_ = std::max(mapped.back().tSec, std::max(0.0, durationSecHint));
    if (endTimeSec_ < 1.0 / kDefaultSampleRateHz) {
        endTimeSec_ = 1.0 / kDefaultSampleRateHz;
    }

    // Choose sample rate (240 Hz up to ~2 hours; gracefully decimate only beyond 2 hours to bound memory).
    double sr = kDefaultSampleRateHz;
    size_t sampleCount = static_cast<size_t>(std::ceil(endTimeSec_ * sr)) + 1u;
    if (sampleCount > kMaxSamples) {
        sampleCount = kMaxSamples;
        sr = static_cast<double>(sampleCount - 1u) / endTimeSec_;
    }
    sampleRateHz_ = sr;
    const double dt = 1.0 / sampleRateHz_;

    // Resample raw trajectory onto uniform grid using linear interpolation between events.
    std::vector<float> rawX(sampleCount);
    std::vector<float> rawY(sampleCount);
    size_t evIdx = 0;
    for (size_t i = 0; i < sampleCount; ++i) {
        if ((i & 4095u) == 0 && cancelFlag && cancelFlag->load()) {
            return clearAllOnCancel();
        }
        const double t = static_cast<double>(i) * dt;
        while (evIdx + 1 < mapped.size() && mapped[evIdx + 1].tSec <= t) {
            ++evIdx;
        }
        if (t <= mapped.front().tSec || evIdx + 1 >= mapped.size()) {
            rawX[i] = mapped[evIdx].x;
            rawY[i] = mapped[evIdx].y;
        } else {
            const double t0 = mapped[evIdx].tSec;
            const double t1 = mapped[evIdx + 1].tSec;
            const double span = t1 - t0;
            const double alpha = (span > 1e-9) ? std::clamp((t - t0) / span, 0.0, 1.0) : 0.0;
            rawX[i] = static_cast<float>(mapped[evIdx].x * (1.0 - alpha) + mapped[evIdx + 1].x * alpha);
            rawY[i] = static_cast<float>(mapped[evIdx].y * (1.0 - alpha) + mapped[evIdx + 1].y * alpha);
        }
    }

    if (preset == CursorSmoothPreset::Raw) {
        posX_ = std::move(rawX);
        posY_ = std::move(rawY);
        return ErrorInfo::Success();
    }

    const double omega = SpringOmegaRadPerSec(preset);
    if (!FilterZeroPhaseSpringAxis(rawX, omega, dt, cancelFlag, posX_) ||
        !FilterZeroPhaseSpringAxis(rawY, omega, dt, cancelFlag, posY_)) {
        return clearAllOnCancel();
    }

    // Exact Click-Moment Anchor Pinning:
    // Compute residuals from the unmodified zero-phase filtered curve, then apply
    // symmetric C^1 raised-cosine bumps with partition-of-unity normalization when
    // ultra-rapid clicks (< 12 ms apart) have overlapping windows. This prevents
    // over/under-correction spikes while landing on exact target pixels at click time.
    if (!clicks_.empty()) {
        // Deduplicate clicks within half a sample period (keep last anchor).
        std::vector<ClickEventAnchor> uniqueClicks;
        uniqueClicks.reserve(clicks_.size());
        const double dedupEps = std::max(1e-4, dt * 0.5);
        for (const auto& c : clicks_) {
            if (!uniqueClicks.empty() && std::abs(uniqueClicks.back().timeSec - c.timeSec) < dedupEps) {
                uniqueClicks.back() = c;
            } else {
                uniqueClicks.push_back(c);
            }
        }

        const double baseHalfWidth = AnchorWindowSec(preset);
        struct AnchorBump {
            double timeSec = 0.0;
            double halfW = 0.0;
            double errX = 0.0;
            double errY = 0.0;
            size_t i0 = 0;
            size_t i1 = 0;
        };
        std::vector<AnchorBump> bumps;
        bumps.reserve(uniqueClicks.size());

        for (size_t cIdx = 0; cIdx < uniqueClicks.size(); ++cIdx) {
            if ((cIdx & 255u) == 0 && cancelFlag && cancelFlag->load()) {
                return clearAllOnCancel();
            }
            const auto& c = uniqueClicks[cIdx];
            double minGap = baseHalfWidth * 4.0;
            if (cIdx > 0) {
                minGap = std::min(minGap, c.timeSec - uniqueClicks[cIdx - 1].timeSec);
            }
            if (cIdx + 1 < uniqueClicks.size()) {
                minGap = std::min(minGap, uniqueClicks[cIdx + 1].timeSec - c.timeSec);
            }
            // Keep adjacent windows strictly non-overlapping when clicks are >= 3 samples
            // apart, and smoothly shrunk for ultra-rapid clicks (< 12 ms).
            const double maxNonOverlap = std::max(dt * 0.75, 0.48 * minGap);
            const double halfW = std::min(baseHalfWidth, maxNonOverlap);

            float filteredX = 0.0f;
            float filteredY = 0.0f;
            SamplePosition(c.timeSec, filteredX, filteredY);
            const double errX = static_cast<double>(c.x) - static_cast<double>(filteredX);
            const double errY = static_cast<double>(c.y) - static_cast<double>(filteredY);
            if (std::abs(errX) < 1e-6 && std::abs(errY) < 1e-6) {
                continue;
            }
            const double tMin = std::max(0.0, c.timeSec - halfW);
            const double tMax = std::min(endTimeSec_, c.timeSec + halfW);
            AnchorBump b{};
            b.timeSec = c.timeSec;
            b.halfW = halfW;
            b.errX = errX;
            b.errY = errY;
            b.i0 = static_cast<size_t>(std::floor(tMin * sampleRateHz_));
            b.i1 = std::min(sampleCount - 1u, static_cast<size_t>(std::ceil(tMax * sampleRateHz_)));
            bumps.push_back(b);
        }

        // Apply bumps in a single sparse pass with weight normalization where windows overlap.
        std::unordered_map<size_t, std::pair<double, std::pair<double, double>>> accum;
        for (size_t bIdx = 0; bIdx < bumps.size(); ++bIdx) {
            if ((bIdx & 255u) == 0 && cancelFlag && cancelFlag->load()) {
                return clearAllOnCancel();
            }
            const auto& b = bumps[bIdx];
            const bool mightOverlap =
                (bIdx > 0 && bumps[bIdx - 1].i1 >= b.i0) ||
                (bIdx + 1 < bumps.size() && bumps[bIdx + 1].i0 <= b.i1);
            if (!mightOverlap) {
                for (size_t i = b.i0; i <= b.i1; ++i) {
                    const double t = static_cast<double>(i) * dt;
                    const double s = std::abs(t - b.timeSec) / b.halfW;
                    if (s < 1.0) {
                        const double w = 0.5 * (1.0 + std::cos(kPi * s));
                        posX_[i] = static_cast<float>(static_cast<double>(posX_[i]) + b.errX * w);
                        posY_[i] = static_cast<float>(static_cast<double>(posY_[i]) + b.errY * w);
                    }
                }
            } else {
                for (size_t i = b.i0; i <= b.i1; ++i) {
                    const double t = static_cast<double>(i) * dt;
                    const double s = std::abs(t - b.timeSec) / b.halfW;
                    if (s < 1.0) {
                        const double w = 0.5 * (1.0 + std::cos(kPi * s));
                        auto& entry = accum[i];
                        entry.first += w;
                        entry.second.first += b.errX * w;
                        entry.second.second += b.errY * w;
                    }
                }
            }
        }
        for (const auto& kv : accum) {
            const size_t i = kv.first;
            const double sumW = kv.second.first;
            const double norm = (sumW > 1.0) ? (1.0 / sumW) : 1.0;
            posX_[i] = static_cast<float>(static_cast<double>(posX_[i]) + kv.second.second.first * norm);
            posY_[i] = static_cast<float>(static_cast<double>(posY_[i]) + kv.second.second.second * norm);
        }
    }

    return ErrorInfo::Success();
}

bool ZeroPhaseSpringTrack::SamplePosition(double timeSec, float& outX, float& outY) const noexcept {
    if (posX_.empty()) return false;
    if (posX_.size() == 1 || timeSec <= startTimeSec_) {
        outX = posX_.front();
        outY = posY_.front();
        return true;
    }
    const double fIdx = (timeSec - startTimeSec_) * sampleRateHz_;
    if (fIdx >= static_cast<double>(posX_.size() - 1u)) {
        outX = posX_.back();
        outY = posY_.back();
        return true;
    }
    const size_t i0 = static_cast<size_t>(std::floor(fIdx));
    const size_t i1 = std::min(i0 + 1u, posX_.size() - 1u);
    const double frac = fIdx - static_cast<double>(i0);
    outX = static_cast<float>(posX_[i0] * (1.0 - frac) + posX_[i1] * frac);
    outY = static_cast<float>(posY_[i0] * (1.0 - frac) + posY_[i1] * frac);
    return true;
}

EvaluatedCursorState ZeroPhaseSpringTrack::Evaluate(double timeSec, const CompositorSettings& rawSettings) const {
    EvaluatedCursorState out{};
    if (posX_.empty() || states_.empty()) {
        return out;
    }
    const CompositorSettings settings = SanitizeCompositorSettings(rawSettings);
    out.hasData = true;

    // Sample smoothed position, snapping cleanly onto an exact click anchor
    // when queried within half a sample period of a click timestamp.
    SamplePosition(timeSec, out.x, out.y);
    if (!clicks_.empty()) {
        const double snapTol = 0.5 / std::max(1.0, sampleRateHz_);
        auto it = std::lower_bound(
            clicks_.begin(), clicks_.end(), timeSec - snapTol,
            [](const ClickEventAnchor& c, double t) { return c.timeSec < t; });
        while (it != clicks_.end() && it->timeSec <= timeSec + snapTol) {
            if (std::abs(it->timeSec - timeSec) <= snapTol) {
                out.x = it->x;
                out.y = it->y;
            }
            ++it;
        }
    }

    // Lookup state span at timeSec via binary search.
    auto sit = std::upper_bound(
        states_.begin(), states_.end(), timeSec,
        [](double t, const StateKey& s) { return t < s.timeSec; });
    const StateKey& st = (sit == states_.begin()) ? states_.front() : *(sit - 1);

    out.buttonDown = st.buttonDown;
    out.shape = settings.cursorEnabled
        ? ResolveCursorShape(st.shapeId, settings.cursorShape)
        : ResolvedCursorShape::None;

    // Velocity via symmetric central difference over +-16ms for clean tilt.
    const double h = 0.016;
    float xPrev = out.x, yPrev = out.y;
    float xNext = out.x, yNext = out.y;
    const double tPrev = std::max(startTimeSec_, timeSec - h);
    const double tNext = std::min(endTimeSec_, timeSec + h);
    SamplePosition(tPrev, xPrev, yPrev);
    SamplePosition(tNext, xNext, yNext);
    const double dtVel = tNext - tPrev;
    if (dtVel > 1e-5) {
        out.velocityXPxPerSec = static_cast<float>((xNext - xPrev) / dtVel);
        out.velocityYPxPerSec = static_cast<float>((yNext - yPrev) / dtVel);
    }

    // Natural velocity-driven inertia tilt (soft-saturated via tanh, max +-18 deg).
    if (settings.motionTiltEnabled) {
        out.tiltDegrees = static_cast<float>(std::tanh(static_cast<double>(out.velocityXPxPerSec) / 900.0) * 18.0);
    } else {
        out.tiltDegrees = 0.0f;
    }

    // Press-down compression & release spring rebound (scaled around hotspot so tip never drifts).
    float bounce = 1.0f;
    if (settings.clickBounceEnabled) {
        if (st.buttonDown) {
            const float sincePress = static_cast<float>(std::max(0.0, timeSec - st.lastPressSec));
            const float pressEase = SmoothStep(0.0f, 0.055f, sincePress);
            bounce = 1.0f - 0.14f * pressEase; // compresses to 0.86x
        } else if (st.lastReleaseSec >= 0.0 && timeSec >= st.lastReleaseSec) {
            const float sinceRel = static_cast<float>(timeSec - st.lastReleaseSec);
            if (sinceRel < 0.18f) {
                // Damped spring overshoot: 0.86 -> ~1.06 -> 1.0
                const float decay = std::exp(-18.0f * sinceRel);
                bounce = 1.0f - 0.14f * decay * std::cos(28.0f * sinceRel);
            }
        }
    }
    out.bounceScale = bounce;
    out.scale = settings.cursorScale * bounce;

    // Idle auto-hide fade-out.
    float opacity = 1.0f;
    if (!settings.cursorEnabled || out.shape == ResolvedCursorShape::None) {
        opacity = 0.0f;
    } else if (!st.visible && settings.cursorShape == CursorShapeOverride::Auto) {
        opacity = 0.0f;
    } else if (settings.idleHideEnabled && !st.buttonDown) {
        const float idleSec = static_cast<float>(std::max(0.0, timeSec - st.lastActivitySec));
        if (idleSec >= settings.idleHideTimeoutSec + settings.idleFadeDurationSec) {
            opacity = 0.0f;
        } else if (idleSec > settings.idleHideTimeoutSec) {
            opacity = 1.0f - SmoothStep(
                settings.idleHideTimeoutSec,
                settings.idleHideTimeoutSec + settings.idleFadeDurationSec,
                idleSec);
        }
    }
    out.opacity = std::clamp(opacity, 0.0f, 1.0f);
    out.visible = (out.opacity > 1e-3f) && (out.shape != ResolvedCursorShape::None);

    // Evaluate active click effects (independent of cursor hide/idle opacity, aligned to exact anchor).
    if (settings.clickEffect != ClickEffectStyle::None && settings.clickOpacity > 1e-3f && !clicks_.empty()) {
        const double dur = ClickEffectDurationSec(settings.clickEffect);
        if (dur > 0.0) {
            auto cit = std::lower_bound(
                clicks_.begin(), clicks_.end(), timeSec - dur,
                [](const ClickEventAnchor& c, double t) { return c.timeSec < t; });
            while (cit != clicks_.end() && cit->timeSec <= timeSec) {
                const double elapsed = timeSec - cit->timeSec;
                if (elapsed >= 0.0 && elapsed <= dur) {
                    ActiveClickEffect fx{};
                    fx.x = cit->x;
                    fx.y = cit->y;
                    fx.progress = static_cast<float>(elapsed / dur);
                    fx.radiusPx = settings.clickRadiusPx;
                    fx.opacity = settings.clickOpacity;
                    fx.colorRgba = settings.clickColorRgba;
                    fx.style = settings.clickEffect;
                    fx.isSecondaryButton = (cit->button == "right");
                    out.activeClicks.push_back(fx);
                }
                ++cit;
            }
        }
    }

    return out;
}

size_t ZeroPhaseSpringTrack::EstimatedMemoryBytes() const noexcept {
    return posX_.capacity() * sizeof(float) +
           posY_.capacity() * sizeof(float) +
           clicks_.capacity() * sizeof(ClickEventAnchor) +
           states_.capacity() * sizeof(StateKey) +
           sizeof(ZeroPhaseSpringTrack);
}

// ---------------------------------------------------------------------------
// CursorTrackCache
// ---------------------------------------------------------------------------

CursorTrackCache::CursorTrackCache(size_t maxBytes)
    : maxBytes_(std::max<size_t>(maxBytes, 1024u * 1024u)) {}

std::shared_ptr<const ZeroPhaseSpringTrack> CursorTrackCache::GetOrBuild(
    const std::string& cacheKey,
    const std::vector<MouseEventRecord>& rawEvents,
    const CursorCoordinateMapper& mapper,
    CursorSmoothPreset preset,
    double durationSecHint,
    const std::atomic<bool>* cancelFlag,
    ErrorInfo* outError)
{
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = map_.find(cacheKey);
        if (it != map_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second);
            if (outError) *outError = ErrorInfo::Success();
            return it->second->track;
        }
    }

    auto track = std::make_shared<ZeroPhaseSpringTrack>();
    ErrorInfo err = track->Build(rawEvents, mapper, preset, durationSecHint, cancelFlag);
    if (!err.Ok()) {
        if (outError) *outError = err;
        return nullptr;
    }

    const size_t bytes = track->EstimatedMemoryBytes();
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto existing = map_.find(cacheKey);
        if (existing != map_.end()) {
            totalBytes_ -= existing->second->bytes;
            lru_.erase(existing->second);
            map_.erase(existing);
        }
        if (bytes <= maxBytes_) {
            lru_.push_front(Entry{cacheKey, track, bytes});
            map_[cacheKey] = lru_.begin();
            totalBytes_ += bytes;
            EvictIfNeededLocked();
        }
    }
    if (outError) *outError = ErrorInfo::Success();
    return track;
}

void CursorTrackCache::EvictIfNeededLocked() {
    while (totalBytes_ > maxBytes_ && !lru_.empty()) {
        const auto& tail = lru_.back();
        totalBytes_ -= tail.bytes;
        map_.erase(tail.key);
        lru_.pop_back();
    }
}

void CursorTrackCache::Clear() {
    std::lock_guard<std::mutex> lk(mutex_);
    lru_.clear();
    map_.clear();
    totalBytes_ = 0;
}

size_t CursorTrackCache::CurrentBytes() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return totalBytes_;
}

size_t CursorTrackCache::EntryCount() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return lru_.size();
}

// ---------------------------------------------------------------------------
// KeyHintTrack
// ---------------------------------------------------------------------------

KeyHintRect ComputeKeyHintPillRect(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    float pillWidth,
    float pillHeight,
    KeyHintPosition position,
    float marginPx) noexcept
{
    KeyHintRect r{};
    const float cw = static_cast<float>(canvasWidth);
    const float ch = static_cast<float>(canvasHeight);
    const float margin = std::clamp(marginPx, 8.0f, std::min(cw, ch) * 0.25f);
    r.width = std::clamp(pillWidth, 16.0f, std::max(16.0f, cw - margin * 2.0f));
    r.height = std::clamp(pillHeight, 16.0f, std::max(16.0f, ch - margin * 2.0f));

    switch (position) {
        case KeyHintPosition::BottomCenter:
            r.x = (cw - r.width) * 0.5f;
            r.y = ch - margin - r.height;
            break;
        case KeyHintPosition::BottomLeft:
            r.x = margin;
            r.y = ch - margin - r.height;
            break;
        case KeyHintPosition::BottomRight:
            r.x = cw - margin - r.width;
            r.y = ch - margin - r.height;
            break;
        case KeyHintPosition::TopCenter:
            r.x = (cw - r.width) * 0.5f;
            r.y = margin;
            break;
    }
    r.x = std::clamp(r.x, 4.0f, std::max(4.0f, cw - r.width - 4.0f));
    r.y = std::clamp(r.y, 4.0f, std::max(4.0f, ch - r.height - 4.0f));
    return r;
}

void KeyHintTrack::Build(const std::vector<KeyEventRecord>& events) {
    items_.clear();
    if (events.empty()) return;

    std::vector<KeyEventRecord> sorted = events;
    std::stable_sort(sorted.begin(), sorted.end(), [](const KeyEventRecord& a, const KeyEventRecord& b) {
        return a.tMs < b.tMs;
    });

    constexpr double kComboDurationSec = 1.45;
    constexpr double kTypingMergeGapSec = 0.85;
    constexpr double kTypingTailSec = 0.65;

    for (const auto& ev : sorted) {
        const double tSec = std::max(0.0, static_cast<double>(ev.tMs) / 1000.0);
        if (ev.kind == "typing") {
            if (!items_.empty() && items_.back().isTyping &&
                tSec <= items_.back().endSec + kTypingMergeGapSec) {
                items_.back().endSec = std::max(items_.back().endSec, tSec + kTypingTailSec);
            } else {
                HintSpan span{};
                span.startSec = tSec;
                span.endSec = tSec + kTypingTailSec;
                span.isTyping = true;
                span.displayLabel = "\xE6\xAD\xA3\xE5\x9C\xA8\xE8\xBE\x93\xE5\x85\xA5..."; // "正在输入..."
                items_.push_back(std::move(span));
            }
        } else if (ev.kind == "combo") {
            std::vector<std::string> tokens;
            if (!SplitSafeComboTokens(ev.combo, tokens)) {
                continue;
            }
            HintSpan span{};
            span.startSec = tSec;
            span.endSec = tSec + kComboDurationSec;
            span.isTyping = false;
            span.keycaps = std::move(tokens);
            for (size_t i = 0; i < span.keycaps.size(); ++i) {
                if (i > 0) span.displayLabel += " + ";
                span.displayLabel += span.keycaps[i];
            }
            items_.push_back(std::move(span));
        }
    }
}

std::vector<ActiveKeyHint> KeyHintTrack::Evaluate(double timeSec, const CompositorSettings& rawSettings) const {
    std::vector<ActiveKeyHint> active;
    const CompositorSettings settings = SanitizeCompositorSettings(rawSettings);
    if (!settings.keyHintsVisible || items_.empty()) {
        return active;
    }

    constexpr double kFadeInSec = 0.10;
    constexpr double kFadeOutSec = 0.25;

    // Collect active spans (keep at most the 3 most recent to keep overlay crisp).
    for (const auto& span : items_) {
        if (timeSec < span.startSec || timeSec > span.endSec) continue;
        float alpha = 1.0f;
        const double sinceStart = timeSec - span.startSec;
        const double untilEnd = span.endSec - timeSec;
        if (sinceStart < kFadeInSec) {
            alpha *= SmoothStep(0.0f, static_cast<float>(kFadeInSec), static_cast<float>(sinceStart));
        }
        if (untilEnd < kFadeOutSec) {
            alpha *= SmoothStep(0.0f, static_cast<float>(kFadeOutSec), static_cast<float>(untilEnd));
        }
        alpha *= settings.keyHintOpacity;
        if (alpha <= 1e-3f) continue;

        ActiveKeyHint h{};
        h.isTypingIndicator = span.isTyping;
        h.keycaps = span.keycaps;
        h.displayLabel = span.displayLabel;
        h.opacity = std::clamp(alpha, 0.0f, 1.0f);
        h.scale = 0.94f + 0.06f * SmoothStep(0.0f, static_cast<float>(kFadeInSec), static_cast<float>(sinceStart));
        active.push_back(std::move(h));
    }

    if (active.size() > 3) {
        active.erase(active.begin(), active.end() - 3);
    }
    return active;
}

} // namespace mortalsc
