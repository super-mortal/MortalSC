#include "mortalsc/mockup_frame.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

constexpr double kPi = 3.14159265358979323846;

std::string ToLowerAscii(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

D2D1_COLOR_F ToD2DColor(uint32_t rgba) noexcept {
    return D2D1::ColorF(
        static_cast<float>((rgba >> 24) & 0xFFu) / 255.0f,
        static_cast<float>((rgba >> 16) & 0xFFu) / 255.0f,
        static_cast<float>((rgba >> 8) & 0xFFu) / 255.0f,
        static_cast<float>(rgba & 0xFFu) / 255.0f);
}

void AddRoundedRect(
    MockupVectorScene& scene,
    std::string role,
    const PixelRect2D& rect,
    double radiusPx,
    uint32_t fillRgba,
    uint32_t strokeRgba = 0u,
    double strokeWidthPx = 0.0)
{
    MockupPrimitive p{};
    p.kind = MockupPrimitiveKind::RoundedRect;
    p.role = std::move(role);
    p.rect = rect;
    p.radiusPx = radiusPx;
    p.fillColorRgba = fillRgba;
    p.strokeColorRgba = strokeRgba;
    p.strokeWidthPx = strokeWidthPx;
    scene.primitives.push_back(std::move(p));
}

void AddCapsule(
    MockupVectorScene& scene,
    std::string role,
    const PixelRect2D& rect,
    uint32_t fillRgba,
    uint32_t strokeRgba = 0u,
    double strokeWidthPx = 0.0)
{
    MockupPrimitive p{};
    p.kind = MockupPrimitiveKind::Capsule;
    p.role = std::move(role);
    p.rect = rect;
    p.radiusPx = std::min(rect.width, rect.height) * 0.5;
    p.fillColorRgba = fillRgba;
    p.strokeColorRgba = strokeRgba;
    p.strokeWidthPx = strokeWidthPx;
    scene.primitives.push_back(std::move(p));
}

void AddLine(
    MockupVectorScene& scene,
    std::string role,
    const PixelPoint2D& p0,
    const PixelPoint2D& p1,
    uint32_t strokeRgba,
    double strokeWidthPx)
{
    MockupPrimitive p{};
    p.kind = MockupPrimitiveKind::Line;
    p.role = std::move(role);
    p.p0 = p0;
    p.p1 = p1;
    p.strokeColorRgba = strokeRgba;
    p.strokeWidthPx = strokeWidthPx;
    scene.primitives.push_back(std::move(p));
}

void AddCircle(
    MockupVectorScene& scene,
    std::string role,
    const PixelPoint2D& center,
    double radiusPx,
    uint32_t fillRgba,
    uint32_t strokeRgba = 0u,
    double strokeWidthPx = 0.0)
{
    MockupPrimitive p{};
    p.kind = MockupPrimitiveKind::Circle;
    p.role = std::move(role);
    p.p0 = center;
    p.radiusPx = radiusPx;
    p.fillColorRgba = fillRgba;
    p.strokeColorRgba = strokeRgba;
    p.strokeWidthPx = strokeWidthPx;
    scene.primitives.push_back(std::move(p));
}

// Neutral geometric window caption controls (minimize dash, maximize square, close cross).
void AddNeutralWindowCaptionGlyphs(
    MockupVectorScene& scene,
    const PixelRect2D& titleBarRect,
    double scale,
    uint32_t glyphColorRgba)
{
    const double btnW = 28.0 * scale;
    const double glyphSize = 9.0 * scale;
    const double stroke = std::max(1.0, 1.35 * scale);
    const double cy = titleBarRect.CenterY();

    const double closeCx = titleBarRect.Right() - 18.0 * scale;
    const double maxCx = closeCx - btnW;
    const double minCx = maxCx - btnW;

    // Minimize horizontal dash
    AddLine(
        scene,
        "caption_minimize",
        PixelPoint2D{minCx - glyphSize * 0.5, cy},
        PixelPoint2D{minCx + glyphSize * 0.5, cy},
        glyphColorRgba,
        stroke);

    // Maximize neutral square outline
    AddRoundedRect(
        scene,
        "caption_maximize",
        PixelRect2D{maxCx - glyphSize * 0.5, cy - glyphSize * 0.5, glyphSize, glyphSize},
        1.5 * scale,
        0u,
        glyphColorRgba,
        stroke);

    // Close diagonal cross
    AddLine(
        scene,
        "caption_close_a",
        PixelPoint2D{closeCx - glyphSize * 0.45, cy - glyphSize * 0.45},
        PixelPoint2D{closeCx + glyphSize * 0.45, cy + glyphSize * 0.45},
        glyphColorRgba,
        stroke);
    AddLine(
        scene,
        "caption_close_b",
        PixelPoint2D{closeCx + glyphSize * 0.45, cy - glyphSize * 0.45},
        PixelPoint2D{closeCx - glyphSize * 0.45, cy + glyphSize * 0.45},
        glyphColorRgba,
        stroke);
}

struct ComInitializerGuard {
    bool shouldUninit = false;
    ComInitializerGuard() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        shouldUninit = SUCCEEDED(hr);
    }
    ~ComInitializerGuard() {
        if (shouldUninit) {
            CoUninitialize();
        }
    }
};

} // namespace

const char* ToString(MockupPreset preset) noexcept {
    switch (preset) {
        case MockupPreset::None: return "none";
        case MockupPreset::DesktopWindowLight: return "desktop_window_light";
        case MockupPreset::DesktopWindowDark: return "desktop_window_dark";
        case MockupPreset::BrowserLight: return "browser_light";
        case MockupPreset::BrowserDark: return "browser_dark";
        case MockupPreset::PhoneAuto: return "phone_auto";
        case MockupPreset::TabletAuto: return "tablet_auto";
    }
    return "none";
}

bool ParseMockupPreset(const std::string& text, MockupPreset& out) noexcept {
    const std::string lower = ToLowerAscii(text);
    if (lower == "none") { out = MockupPreset::None; return true; }
    if (lower == "desktop_window_light" || lower == "window_light") {
        out = MockupPreset::DesktopWindowLight;
        return true;
    }
    if (lower == "desktop_window_dark" || lower == "window_dark") {
        out = MockupPreset::DesktopWindowDark;
        return true;
    }
    if (lower == "browser_light") { out = MockupPreset::BrowserLight; return true; }
    if (lower == "browser_dark") { out = MockupPreset::BrowserDark; return true; }
    if (lower == "phone_auto" || lower == "phone") { out = MockupPreset::PhoneAuto; return true; }
    if (lower == "tablet_auto" || lower == "tablet") { out = MockupPreset::TabletAuto; return true; }
    return false;
}

const char* ToString(MockupOrientationMode mode) noexcept {
    switch (mode) {
        case MockupOrientationMode::Auto: return "auto";
        case MockupOrientationMode::Portrait: return "portrait";
        case MockupOrientationMode::Landscape: return "landscape";
    }
    return "auto";
}

bool ParseMockupOrientationMode(const std::string& text, MockupOrientationMode& out) noexcept {
    const std::string lower = ToLowerAscii(text);
    if (lower == "auto") { out = MockupOrientationMode::Auto; return true; }
    if (lower == "portrait") { out = MockupOrientationMode::Portrait; return true; }
    if (lower == "landscape") { out = MockupOrientationMode::Landscape; return true; }
    return false;
}

const char* ToString(MockupOrientation orientation) noexcept {
    return orientation == MockupOrientation::Portrait ? "portrait" : "landscape";
}

ErrorInfo ValidateMockupSettings(const MockupSettings& settings) {
    if (!std::isfinite(settings.frameScale) || settings.frameScale < 0.5 || settings.frameScale > 2.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Mockup frameScale must be within [0.5, 2.0].");
    }
    if (settings.windowTitle.size() > 256u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Mockup windowTitle exceeds 256 bytes.");
    }
    if (settings.addressBarText.size() > 512u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Mockup addressBarText exceeds 512 bytes.");
    }
    return ErrorInfo::Success();
}

MockupOrientation ResolveMockupOrientation(
    double contentWidth,
    double contentHeight,
    MockupOrientationMode mode) noexcept
{
    if (mode == MockupOrientationMode::Portrait) {
        return MockupOrientation::Portrait;
    }
    if (mode == MockupOrientationMode::Landscape) {
        return MockupOrientation::Landscape;
    }
    return (contentHeight > contentWidth) ? MockupOrientation::Portrait : MockupOrientation::Landscape;
}

MockupQuad2D MakeNormalizedQuadFromRect(const NormalizedRect2D& rect) noexcept {
    MockupQuad2D quad{};
    quad.corners[0] = NormalizedPoint2D{rect.left, rect.top};
    quad.corners[1] = NormalizedPoint2D{rect.Right(), rect.top};
    quad.corners[2] = NormalizedPoint2D{rect.Right(), rect.Bottom()};
    quad.corners[3] = NormalizedPoint2D{rect.left, rect.Bottom()};
    return quad;
}

MockupQuad2D TransformQuadHomography(
    const MockupQuad2D& quad,
    const std::array<double, 9>& h) noexcept
{
    MockupQuad2D out{};
    for (size_t i = 0; i < 4u; ++i) {
        const double x = quad.corners[i].x;
        const double y = quad.corners[i].y;
        const double nx = h[0] * x + h[1] * y + h[2];
        const double ny = h[3] * x + h[4] * y + h[5];
        const double nw = h[6] * x + h[7] * y + h[8];
        const double safeW = (std::abs(nw) < 1e-6) ? (nw < 0.0 ? -1e-6 : 1e-6) : nw;
        out.corners[i] = NormalizedPoint2D{nx / safeW, ny / safeW};
    }
    return out;
}

MockupQuad2D ProjectNormalizedQuad3D(
    const MockupQuad2D& quad,
    double pitchDeg,
    double yawDeg,
    double rollDeg,
    double perspectiveDistance) noexcept
{
    const double cx = 0.25 * (quad.corners[0].x + quad.corners[1].x + quad.corners[2].x + quad.corners[3].x);
    const double cy = 0.25 * (quad.corners[0].y + quad.corners[1].y + quad.corners[2].y + quad.corners[3].y);

    const double rx = (std::isfinite(pitchDeg) ? pitchDeg : 0.0) * (kPi / 180.0);
    const double ry = (std::isfinite(yawDeg) ? yawDeg : 0.0) * (kPi / 180.0);
    const double rz = (std::isfinite(rollDeg) ? rollDeg : 0.0) * (kPi / 180.0);
    const double dist = std::max(0.5, std::isfinite(perspectiveDistance) ? perspectiveDistance : 2.5);

    const double cxr = std::cos(rx), sxr = std::sin(rx);
    const double cyr = std::cos(ry), syr = std::sin(ry);
    const double czr = std::cos(rz), szr = std::sin(rz);

    MockupQuad2D out{};
    for (size_t i = 0; i < 4u; ++i) {
        const double lx = quad.corners[i].x - cx;
        const double ly = quad.corners[i].y - cy;
        // Apply Rz * Ry * Rx to (lx, ly, 0)
        const double x1 = lx;
        const double y1 = ly * cxr;
        const double z1 = ly * sxr;

        const double x2 = x1 * cyr + z1 * syr;
        const double y2 = y1;
        const double z2 = -x1 * syr + z1 * cyr;

        const double x3 = x2 * czr - y2 * szr;
        const double y3 = x2 * szr + y2 * czr;
        const double z3 = z2;

        const double denom = std::max(0.2, dist + z3);
        const double persp = dist / denom;
        out.corners[i] = NormalizedPoint2D{cx + x3 * persp, cy + y3 * persp};
    }
    return out;
}

EvaluatedMockupLayout EvaluateMockupLayout(
    const PixelRect2D& contentRectPx,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    const MockupSettings& settings)
{
    EvaluatedMockupLayout layout{};
    layout.preset = settings.preset;
    layout.screenRectPx = contentRectPx;
    layout.outerFrameRectPx = contentRectPx;
    layout.resolvedOrientation = ResolveMockupOrientation(
        contentRectPx.width, contentRectPx.height, settings.orientationMode);

    const double cw = static_cast<double>(std::max(1u, canvasWidth));
    const double ch = static_cast<double>(std::max(1u, canvasHeight));
    const double scale = std::clamp(std::isfinite(settings.frameScale) ? settings.frameScale : 1.0, 0.5, 2.0);
    const double shortSide = std::max(16.0, std::min(contentRectPx.width, contentRectPx.height));
    const double uiScale = std::clamp(shortSide / 640.0, 0.5, 2.2) * scale;

    auto finalizeQuads = [&]() {
        const NormalizedRect2D outerNorm{
            layout.outerFrameRectPx.left / cw,
            layout.outerFrameRectPx.top / ch,
            layout.outerFrameRectPx.width / cw,
            layout.outerFrameRectPx.height / ch};
        const NormalizedRect2D screenNorm{
            layout.screenRectPx.left / cw,
            layout.screenRectPx.top / ch,
            layout.screenRectPx.width / cw,
            layout.screenRectPx.height / ch};
        layout.outerQuadNorm = MakeNormalizedQuadFromRect(outerNorm);
        layout.screenQuadNorm = MakeNormalizedQuadFromRect(screenNorm);
    };

    if (settings.preset == MockupPreset::None) {
        finalizeQuads();
        return layout;
    }

    const bool isLight = (settings.preset == MockupPreset::DesktopWindowLight ||
                          settings.preset == MockupPreset::BrowserLight);

    if (settings.preset == MockupPreset::DesktopWindowLight ||
        settings.preset == MockupPreset::DesktopWindowDark) {
        const double titleH = 34.0 * uiScale;
        const double sideBorder = 2.0 * uiScale;
        const double bottomBorder = 2.0 * uiScale;
        const double outerRadius = 12.0 * uiScale;

        layout.outerFrameRectPx = PixelRect2D{
            contentRectPx.left - sideBorder,
            contentRectPx.top - titleH,
            contentRectPx.width + 2.0 * sideBorder,
            contentRectPx.height + titleH + bottomBorder};
        layout.titleBarRectPx = PixelRect2D{
            layout.outerFrameRectPx.left,
            layout.outerFrameRectPx.top,
            layout.outerFrameRectPx.width,
            titleH};
        layout.outerCornerRadiusPx = outerRadius;
        layout.screenCornerRadiusPx = std::max(2.0, outerRadius - sideBorder);

        const uint32_t frameFill = isLight ? 0xF3F5F8FFu : 0x1D222BFFu;
        const uint32_t frameBorder = isLight ? 0xD0D7E2FFu : 0x374151FFu;
        const uint32_t dividerRgba = isLight ? 0xDCE2ECFFu : 0x2C3442FFu;
        const uint32_t textRgba = isLight ? 0x1E293BFFu : 0xE5E7EBFFu;
        const uint32_t glyphRgba = isLight ? 0x475569FFu : 0xCBD5E1FFu;

        AddRoundedRect(
            layout.vectorScene,
            "outer_body",
            layout.outerFrameRectPx,
            layout.outerCornerRadiusPx,
            frameFill,
            frameBorder,
            std::max(1.0, 1.2 * uiScale));

        AddLine(
            layout.vectorScene,
            "title_divider",
            PixelPoint2D{layout.outerFrameRectPx.left, contentRectPx.top},
            PixelPoint2D{layout.outerFrameRectPx.Right(), contentRectPx.top},
            dividerRgba,
            std::max(1.0, uiScale));

        // Neutral geometric app badge square on left side of title bar.
        const double badgeSz = 10.0 * uiScale;
        AddRoundedRect(
            layout.vectorScene,
            "window_icon_badge",
            PixelRect2D{
                layout.titleBarRectPx.left + 12.0 * uiScale,
                layout.titleBarRectPx.CenterY() - badgeSz * 0.5,
                badgeSz,
                badgeSz},
            2.5 * uiScale,
            settings.accentColorRgba);

        if (settings.showCaptionControls) {
            AddNeutralWindowCaptionGlyphs(layout.vectorScene, layout.titleBarRectPx, uiScale, glyphRgba);
        }

        if (!settings.windowTitle.empty()) {
            const double rightReserve = settings.showCaptionControls ? (102.0 * uiScale) : (16.0 * uiScale);
            MockupTextSlot titleSlot{};
            titleSlot.role = "window_title";
            titleSlot.textUtf8 = settings.windowTitle;
            titleSlot.boundsPx = PixelRect2D{
                layout.titleBarRectPx.left + 30.0 * uiScale,
                layout.titleBarRectPx.top + 4.0 * uiScale,
                std::max(10.0, layout.titleBarRectPx.width - 30.0 * uiScale - rightReserve),
                std::max(10.0, titleH - 8.0 * uiScale)};
            titleSlot.fontSizePx = std::clamp(12.5 * uiScale, 8.0, 32.0);
            titleSlot.colorRgba = textRgba;
            titleSlot.centerAligned = false;
            layout.vectorScene.textSlots.push_back(std::move(titleSlot));
        }

        finalizeQuads();
        return layout;
    }

    if (settings.preset == MockupPreset::BrowserLight ||
        settings.preset == MockupPreset::BrowserDark) {
        const double tabRowH = 26.0 * uiScale;
        const double toolbarH = 34.0 * uiScale;
        const double totalHeaderH = tabRowH + toolbarH;
        const double sideBorder = 2.0 * uiScale;
        const double bottomBorder = 2.0 * uiScale;
        const double outerRadius = 12.0 * uiScale;

        layout.outerFrameRectPx = PixelRect2D{
            contentRectPx.left - sideBorder,
            contentRectPx.top - totalHeaderH,
            contentRectPx.width + 2.0 * sideBorder,
            contentRectPx.height + totalHeaderH + bottomBorder};
        layout.titleBarRectPx = PixelRect2D{
            layout.outerFrameRectPx.left,
            layout.outerFrameRectPx.top,
            layout.outerFrameRectPx.width,
            tabRowH};

        const double navAreaW = 76.0 * uiScale;
        const double addrMarginX = 14.0 * uiScale;
        const double addrH = 22.0 * uiScale;
        layout.addressBarRectPx = PixelRect2D{
            layout.outerFrameRectPx.left + navAreaW,
            layout.outerFrameRectPx.top + tabRowH + (toolbarH - addrH) * 0.5,
            std::max(40.0, layout.outerFrameRectPx.width - navAreaW - addrMarginX),
            addrH};

        layout.outerCornerRadiusPx = outerRadius;
        layout.screenCornerRadiusPx = std::max(2.0, outerRadius - sideBorder);

        const uint32_t frameFill = isLight ? 0xEEF2F7FFu : 0x181C24FFu;
        const uint32_t toolbarFill = isLight ? 0xF9FAFBFFu : 0x222834FFu;
        const uint32_t addrFill = isLight ? 0xE5EAF2FFu : 0x131720FFu;
        const uint32_t frameBorder = isLight ? 0xCBD5E1FFu : 0x334155FFu;
        const uint32_t textRgba = isLight ? 0x1E293BFFu : 0xF1F5F9FFu;
        const uint32_t subTextRgba = isLight ? 0x475569FFu : 0x94A3B8FFu;

        AddRoundedRect(
            layout.vectorScene,
            "outer_body",
            layout.outerFrameRectPx,
            layout.outerCornerRadiusPx,
            frameFill,
            frameBorder,
            std::max(1.0, 1.2 * uiScale));

        // Toolbar strip
        AddRoundedRect(
            layout.vectorScene,
            "browser_toolbar",
            PixelRect2D{
                layout.outerFrameRectPx.left + 1.0,
                layout.outerFrameRectPx.top + tabRowH,
                std::max(4.0, layout.outerFrameRectPx.width - 2.0),
                toolbarH},
            0.0,
            toolbarFill);

        // Active tab pill in top row
        const double tabW = std::min(layout.titleBarRectPx.width * 0.42, 220.0 * uiScale);
        const PixelRect2D activeTabRect{
            layout.titleBarRectPx.left + 10.0 * uiScale,
            layout.titleBarRectPx.top + 4.0 * uiScale,
            std::max(48.0 * uiScale, tabW),
            tabRowH - 4.0 * uiScale};
        AddRoundedRect(
            layout.vectorScene,
            "active_tab",
            activeTabRect,
            6.0 * uiScale,
            toolbarFill,
            frameBorder,
            std::max(0.8, 0.8 * uiScale));

        // Neutral geometric navigation chevrons (back, forward) + reload circle
        const double navCy = layout.addressBarRectPx.CenterY();
        const double stroke = std::max(1.0, 1.4 * uiScale);
        const double backX = layout.outerFrameRectPx.left + 18.0 * uiScale;
        AddLine(layout.vectorScene, "nav_back_top",
            PixelPoint2D{backX + 4.0 * uiScale, navCy - 4.0 * uiScale},
            PixelPoint2D{backX, navCy}, subTextRgba, stroke);
        AddLine(layout.vectorScene, "nav_back_bottom",
            PixelPoint2D{backX, navCy},
            PixelPoint2D{backX + 4.0 * uiScale, navCy + 4.0 * uiScale}, subTextRgba, stroke);

        const double fwdX = backX + 20.0 * uiScale;
        AddLine(layout.vectorScene, "nav_forward_top",
            PixelPoint2D{fwdX, navCy - 4.0 * uiScale},
            PixelPoint2D{fwdX + 4.0 * uiScale, navCy}, subTextRgba, stroke);
        AddLine(layout.vectorScene, "nav_forward_bottom",
            PixelPoint2D{fwdX + 4.0 * uiScale, navCy},
            PixelPoint2D{fwdX, navCy + 4.0 * uiScale}, subTextRgba, stroke);

        AddCircle(
            layout.vectorScene,
            "nav_reload",
            PixelPoint2D{fwdX + 22.0 * uiScale, navCy},
            4.2 * uiScale,
            0u,
            subTextRgba,
            stroke);

        // Address bar capsule
        AddCapsule(
            layout.vectorScene,
            "address_bar",
            layout.addressBarRectPx,
            addrFill,
            frameBorder,
            std::max(0.8, 0.9 * uiScale));

        if (settings.showCaptionControls) {
            AddNeutralWindowCaptionGlyphs(layout.vectorScene, layout.titleBarRectPx, uiScale * 0.92, subTextRgba);
        }

        if (!settings.windowTitle.empty()) {
            MockupTextSlot tabSlot{};
            tabSlot.role = "window_title";
            tabSlot.textUtf8 = settings.windowTitle;
            tabSlot.boundsPx = PixelRect2D{
                activeTabRect.left + 10.0 * uiScale,
                activeTabRect.top + 2.0 * uiScale,
                std::max(10.0, activeTabRect.width - 20.0 * uiScale),
                std::max(8.0, activeTabRect.height - 4.0 * uiScale)};
            tabSlot.fontSizePx = std::clamp(11.0 * uiScale, 8.0, 28.0);
            tabSlot.colorRgba = textRgba;
            tabSlot.centerAligned = false;
            layout.vectorScene.textSlots.push_back(std::move(tabSlot));
        }

        if (!settings.addressBarText.empty()) {
            MockupTextSlot addrSlot{};
            addrSlot.role = "address_bar";
            addrSlot.textUtf8 = settings.addressBarText;
            addrSlot.boundsPx = PixelRect2D{
                layout.addressBarRectPx.left + 12.0 * uiScale,
                layout.addressBarRectPx.top + 2.0 * uiScale,
                std::max(10.0, layout.addressBarRectPx.width - 24.0 * uiScale),
                std::max(8.0, layout.addressBarRectPx.height - 4.0 * uiScale)};
            addrSlot.fontSizePx = std::clamp(11.5 * uiScale, 8.0, 28.0);
            addrSlot.colorRgba = subTextRgba;
            addrSlot.centerAligned = false;
            layout.vectorScene.textSlots.push_back(std::move(addrSlot));
        }

        finalizeQuads();
        return layout;
    }

    // Neutral modern mobile device frames: PhoneAuto & TabletAuto (adaptive portrait/landscape).
    const bool isPhone = (settings.preset == MockupPreset::PhoneAuto);
    const bool isPortrait = (layout.resolvedOrientation == MockupOrientation::Portrait);

    const double bezelSide = (isPhone ? 12.0 : 20.0) * uiScale;
    const double bezelEnd = (isPhone ? 18.0 : 24.0) * uiScale;
    const double bezelLeft = isPortrait ? bezelSide : bezelEnd;
    const double bezelRight = isPortrait ? bezelSide : bezelEnd;
    const double bezelTop = isPortrait ? bezelEnd : bezelSide;
    const double bezelBottom = isPortrait ? bezelEnd : bezelSide;

    layout.outerFrameRectPx = PixelRect2D{
        contentRectPx.left - bezelLeft,
        contentRectPx.top - bezelTop,
        contentRectPx.width + bezelLeft + bezelRight,
        contentRectPx.height + bezelTop + bezelBottom};
    layout.outerCornerRadiusPx = (isPhone ? 34.0 : 26.0) * uiScale;
    layout.screenCornerRadiusPx = std::max(4.0, layout.outerCornerRadiusPx - std::min(bezelSide, bezelEnd) * 0.72);

    const uint32_t chassisFill = 0x161920FFu;
    const uint32_t chassisRim = 0x475569FFu;
    const uint32_t sensorFill = 0x0A0D12FFu;
    const uint32_t sensorRing = 0x334155FFu;
    const uint32_t gestureBarRgba = 0xCBD5E199u;

    AddRoundedRect(
        layout.vectorScene,
        "outer_body",
        layout.outerFrameRectPx,
        layout.outerCornerRadiusPx,
        chassisFill,
        chassisRim,
        std::max(1.5, 2.2 * uiScale));

    // Neutral front camera dot centered on the top bezel (portrait) or left bezel (landscape).
    const PixelPoint2D cameraPos = isPortrait
        ? PixelPoint2D{layout.outerFrameRectPx.CenterX(), layout.outerFrameRectPx.top + bezelTop * 0.5}
        : PixelPoint2D{layout.outerFrameRectPx.left + bezelLeft * 0.5, layout.outerFrameRectPx.CenterY()};
    AddCircle(
        layout.vectorScene,
        "camera_sensor",
        cameraPos,
        (isPhone ? 3.5 : 4.0) * uiScale,
        sensorFill,
        sensorRing,
        std::max(0.8, 1.0 * uiScale));

    // Side hardware button notch (neutral geometric bar outside frame rim).
    const double btnThick = 2.5 * uiScale;
    if (isPortrait) {
        AddCapsule(
            layout.vectorScene,
            "side_button",
            PixelRect2D{
                layout.outerFrameRectPx.Right(),
                layout.outerFrameRectPx.top + layout.outerFrameRectPx.height * 0.24,
                btnThick,
                (isPhone ? 42.0 : 34.0) * uiScale},
            chassisRim);
    } else {
        AddCapsule(
            layout.vectorScene,
            "side_button",
            PixelRect2D{
                layout.outerFrameRectPx.left + layout.outerFrameRectPx.width * 0.24,
                layout.outerFrameRectPx.top - btnThick,
                (isPhone ? 42.0 : 34.0) * uiScale,
                btnThick},
            chassisRim);
    }

    // Subtle home gesture indicator pill on the bottom edge of the screen area.
    if (settings.showStatusIndicator) {
        const double indW = std::min(contentRectPx.width * 0.32, (isPhone ? 96.0 : 140.0) * uiScale);
        const double indH = std::max(2.5, 3.5 * uiScale);
        AddCapsule(
            layout.vectorScene,
            "home_indicator",
            PixelRect2D{
                contentRectPx.CenterX() - indW * 0.5,
                contentRectPx.Bottom() - indH - 6.0 * uiScale,
                indW,
                indH},
            gestureBarRgba);
    }

    finalizeQuads();
    return layout;
}

ErrorInfo RenderMockupFrameD2D(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    const EvaluatedMockupLayout& layout,
    std::vector<uint8_t>& inoutBgra,
    bool clearBackground)
{
    if (canvasWidth == 0u || canvasHeight == 0u || canvasWidth > 8192u || canvasHeight > 8192u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Mockup render dimensions must be in [1, 8192].");
    }
    const size_t expectedBytes = static_cast<size_t>(canvasWidth) * canvasHeight * 4u;
    if (clearBackground) {
        inoutBgra.assign(expectedBytes, 0u);
    } else if (inoutBgra.size() != expectedBytes) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Input BGRA buffer size mismatch.");
    }

    if (layout.preset == MockupPreset::None ||
        (layout.vectorScene.primitives.empty() && layout.vectorScene.textSlots.empty())) {
        return ErrorInfo::Success();
    }

    ComInitializerGuard comGuard;

    ComPtr<IWICImagingFactory> wicFactory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&wicFactory));
    if (FAILED(hr) || !wicFactory) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "Failed to create WIC imaging factory.", static_cast<int32_t>(hr));
    }

    ComPtr<IWICBitmap> wicBitmap;
    hr = wicFactory->CreateBitmapFromMemory(
        canvasWidth,
        canvasHeight,
        GUID_WICPixelFormat32bppPBGRA,
        canvasWidth * 4u,
        static_cast<UINT>(expectedBytes),
        inoutBgra.data(),
        &wicBitmap);
    if (FAILED(hr) || !wicBitmap) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "Failed to create WIC bitmap for mockup rendering.", static_cast<int32_t>(hr));
    }

    ComPtr<ID2D1Factory> d2dFactory;
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory.GetAddressOf());
    if (FAILED(hr) || !d2dFactory) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "D2D1CreateFactory failed.", static_cast<int32_t>(hr));
    }

    D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1RenderTarget> rt;
    hr = d2dFactory->CreateWicBitmapRenderTarget(wicBitmap.Get(), rtProps, &rt);
    if (FAILED(hr) || !rt) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateWicBitmapRenderTarget failed.", static_cast<int32_t>(hr));
    }

    ComPtr<IDWriteFactory> dwriteFactory;
    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwriteFactory.GetAddressOf()));
    if (FAILED(hr) || !dwriteFactory) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "DWriteCreateFactory failed.", static_cast<int32_t>(hr));
    }

    ComPtr<ID2D1SolidColorBrush> brush;
    hr = rt->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &brush);
    if (FAILED(hr) || !brush) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateSolidColorBrush failed.", static_cast<int32_t>(hr));
    }

    rt->BeginDraw();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    for (const MockupPrimitive& prim : layout.vectorScene.primitives) {
        if (prim.kind == MockupPrimitiveKind::RoundedRect ||
            prim.kind == MockupPrimitiveKind::Capsule) {
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(
                    static_cast<float>(prim.rect.left),
                    static_cast<float>(prim.rect.top),
                    static_cast<float>(prim.rect.Right()),
                    static_cast<float>(prim.rect.Bottom())),
                static_cast<float>(prim.radiusPx),
                static_cast<float>(prim.radiusPx));
            if ((prim.fillColorRgba & 0xFFu) > 0u) {
                brush->SetColor(ToD2DColor(prim.fillColorRgba));
                rt->FillRoundedRectangle(rr, brush.Get());
            }
            if (prim.strokeWidthPx > 0.0 && (prim.strokeColorRgba & 0xFFu) > 0u) {
                brush->SetColor(ToD2DColor(prim.strokeColorRgba));
                rt->DrawRoundedRectangle(rr, brush.Get(), static_cast<float>(prim.strokeWidthPx));
            }
        } else if (prim.kind == MockupPrimitiveKind::Line) {
            if (prim.strokeWidthPx > 0.0 && (prim.strokeColorRgba & 0xFFu) > 0u) {
                brush->SetColor(ToD2DColor(prim.strokeColorRgba));
                rt->DrawLine(
                    D2D1::Point2F(static_cast<float>(prim.p0.x), static_cast<float>(prim.p0.y)),
                    D2D1::Point2F(static_cast<float>(prim.p1.x), static_cast<float>(prim.p1.y)),
                    brush.Get(),
                    static_cast<float>(prim.strokeWidthPx));
            }
        } else if (prim.kind == MockupPrimitiveKind::Circle) {
            const D2D1_ELLIPSE el = D2D1::Ellipse(
                D2D1::Point2F(static_cast<float>(prim.p0.x), static_cast<float>(prim.p0.y)),
                static_cast<float>(prim.radiusPx),
                static_cast<float>(prim.radiusPx));
            if ((prim.fillColorRgba & 0xFFu) > 0u) {
                brush->SetColor(ToD2DColor(prim.fillColorRgba));
                rt->FillEllipse(el, brush.Get());
            }
            if (prim.strokeWidthPx > 0.0 && (prim.strokeColorRgba & 0xFFu) > 0u) {
                brush->SetColor(ToD2DColor(prim.strokeColorRgba));
                rt->DrawEllipse(el, brush.Get(), static_cast<float>(prim.strokeWidthPx));
            }
        }
    }

    for (const MockupTextSlot& slot : layout.vectorScene.textSlots) {
        if (slot.textUtf8.empty()) {
            continue;
        }
        const std::wstring textW = Utf8ToWide(slot.textUtf8);
        ComPtr<IDWriteTextFormat> textFormat;
        hr = dwriteFactory->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            static_cast<float>(slot.fontSizePx),
            L"",
            &textFormat);
        if (SUCCEEDED(hr) && textFormat) {
            textFormat->SetTextAlignment(
                slot.centerAligned ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
            textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            brush->SetColor(ToD2DColor(slot.colorRgba));
            const D2D1_RECT_F rectF = D2D1::RectF(
                static_cast<float>(slot.boundsPx.left),
                static_cast<float>(slot.boundsPx.top),
                static_cast<float>(slot.boundsPx.Right()),
                static_cast<float>(slot.boundsPx.Bottom()));
            rt->DrawTextW(
                textW.c_str(),
                static_cast<UINT32>(textW.size()),
                textFormat.Get(),
                rectF,
                brush.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    hr = rt->EndDraw();
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "D2D EndDraw failed during mockup rendering.", static_cast<int32_t>(hr));
    }

    WICRect lockRect{0, 0, static_cast<INT>(canvasWidth), static_cast<INT>(canvasHeight)};
    ComPtr<IWICBitmapLock> lock;
    hr = wicBitmap->Lock(&lockRect, WICBitmapLockRead, &lock);
    if (FAILED(hr) || !lock) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "WIC bitmap Lock failed.", static_cast<int32_t>(hr));
    }
    UINT stride = 0;
    UINT bufSize = 0;
    BYTE* ptr = nullptr;
    hr = lock->GetStride(&stride);
    if (SUCCEEDED(hr)) hr = lock->GetDataPointer(&bufSize, &ptr);
    if (FAILED(hr) || !ptr) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "WIC bitmap GetDataPointer failed.", static_cast<int32_t>(hr));
    }

    const size_t rowBytes = static_cast<size_t>(canvasWidth) * 4u;
    for (uint32_t y = 0; y < canvasHeight; ++y) {
        std::memcpy(inoutBgra.data() + static_cast<size_t>(y) * rowBytes, ptr + static_cast<size_t>(y) * stride, rowBytes);
    }
    return ErrorInfo::Success();
}

} // namespace mortalsc
