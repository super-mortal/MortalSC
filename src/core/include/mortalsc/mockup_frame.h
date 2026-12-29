#pragma once

#include "mortalsc/canvas_layout.h"
#include "mortalsc/types.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.10 Neutral Geometric Vector Screen Mockup Frames
// ---------------------------------------------------------------------------

enum class MockupPreset {
    None = 0,
    DesktopWindowLight = 1,
    DesktopWindowDark = 2,
    BrowserLight = 3,
    BrowserDark = 4,
    PhoneAuto = 5,
    TabletAuto = 6
};

enum class MockupOrientationMode {
    Auto = 0,
    Portrait = 1,
    Landscape = 2
};

enum class MockupOrientation {
    Portrait = 0,
    Landscape = 1
};

enum class MockupPrimitiveKind {
    RoundedRect = 0,
    Line = 1,
    Circle = 2,
    Capsule = 3
};

struct MockupSettings {
    MockupPreset preset = MockupPreset::None;
    std::string windowTitle = "Application";
    std::string addressBarText = "https://example.local/demo";
    bool showCaptionControls = true;
    bool showStatusIndicator = true;
    MockupOrientationMode orientationMode = MockupOrientationMode::Auto;
    double frameScale = 1.0;            // 0.5 .. 2.0
    uint32_t accentColorRgba = 0x3B82F6FFu;
};

struct MockupPrimitive {
    MockupPrimitiveKind kind = MockupPrimitiveKind::RoundedRect;
    std::string role;
    PixelRect2D rect{};                 // Used by RoundedRect & Capsule
    PixelPoint2D p0{};                  // Used by Line (start) or Circle (center)
    PixelPoint2D p1{};                  // Used by Line (end)
    double radiusPx = 0.0;              // Corner radius or circle radius
    double strokeWidthPx = 0.0;
    uint32_t fillColorRgba = 0;         // 0 = no fill
    uint32_t strokeColorRgba = 0;       // 0 = no stroke
};

struct MockupTextSlot {
    std::string role;
    std::string textUtf8;
    PixelRect2D boundsPx{};
    double fontSizePx = 12.0;
    uint32_t colorRgba = 0xFFFFFFFFu;
    bool centerAligned = false;
};

struct MockupVectorScene {
    std::vector<MockupPrimitive> primitives;
    std::vector<MockupTextSlot> textSlots;
};

// Four corners in clockwise order: TopLeft, TopRight, BottomRight, BottomLeft.
struct MockupQuad2D {
    std::array<NormalizedPoint2D, 4> corners{};
};

struct EvaluatedMockupLayout {
    MockupPreset preset = MockupPreset::None;
    MockupOrientation resolvedOrientation = MockupOrientation::Landscape;
    PixelRect2D outerFrameRectPx{};
    PixelRect2D screenRectPx{};
    PixelRect2D titleBarRectPx{};
    PixelRect2D addressBarRectPx{};
    double outerCornerRadiusPx = 0.0;
    double screenCornerRadiusPx = 0.0;
    MockupQuad2D outerQuadNorm{};
    MockupQuad2D screenQuadNorm{};
    MockupVectorScene vectorScene{};
};

// Enum string conversions & strict parsers.
const char* ToString(MockupPreset preset) noexcept;
bool ParseMockupPreset(const std::string& text, MockupPreset& out) noexcept;

const char* ToString(MockupOrientationMode mode) noexcept;
bool ParseMockupOrientationMode(const std::string& text, MockupOrientationMode& out) noexcept;

const char* ToString(MockupOrientation orientation) noexcept;

// Validation.
ErrorInfo ValidateMockupSettings(const MockupSettings& settings);

// Resolves device orientation from orientationMode and screen content dimensions.
MockupOrientation ResolveMockupOrientation(
    double contentWidth,
    double contentHeight,
    MockupOrientationMode mode) noexcept;

// Builds a normalized 4-corner quad from a normalized rectangle.
MockupQuad2D MakeNormalizedQuadFromRect(const NormalizedRect2D& rect) noexcept;

// Projects a normalized quad through a row-major 3x3 homography matrix
// (interoperability hook for 3D perspective rendering passes).
MockupQuad2D TransformQuadHomography(
    const MockupQuad2D& quad,
    const std::array<double, 9>& homographyRowMajor) noexcept;

// Pure 3D perspective projection helper for a normalized quad around its center.
MockupQuad2D ProjectNormalizedQuad3D(
    const MockupQuad2D& quad,
    double pitchDeg,
    double yawDeg,
    double rollDeg,
    double perspectiveDistance = 2.5) noexcept;

// Computes the full neutral geometric vector mockup layout that wraps contentRectPx
// inside a canvas of size (canvasWidth, canvasHeight).
EvaluatedMockupLayout EvaluateMockupLayout(
    const PixelRect2D& contentRectPx,
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    const MockupSettings& settings);

// Renders the evaluated vector mockup chrome (including injectable title/address text)
// via Direct2D + DirectWrite onto a BGRA32 buffer (size = canvasWidth * canvasHeight * 4).
// The inner screenRectPx area is left transparent (alpha = 0) unless already populated,
// or composited over an existing BGRA32 canvas when clearBackground == false.
ErrorInfo RenderMockupFrameD2D(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    const EvaluatedMockupLayout& layout,
    std::vector<uint8_t>& inoutBgra,
    bool clearBackground = true);

} // namespace mortalsc
