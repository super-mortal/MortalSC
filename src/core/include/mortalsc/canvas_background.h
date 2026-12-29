#pragma once

#include "mortalsc/canvas_layout.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.10 Canvas Background, Procedural Patterns, Dynamic Shaders & Card Layout
// ---------------------------------------------------------------------------

enum class BackgroundKind {
    SolidColor = 0,
    LinearGradient = 1,
    Pattern = 2,
    DynamicShader = 3,
    ImageFile = 4,
    LoopVideo = 5,
    WindowsWallpaper = 6
};

enum class BackgroundPatternType {
    LightGrid = 0,
    DarkGrid = 1,
    LightDots = 2,
    DarkDots = 3,
    IsometricGrid = 4
};

enum class DynamicBackgroundType {
    FlowingGrid = 0,
    FlowingDots = 1,
    FluidGradient = 2
};

enum class WallpaperFitMode {
    Cover = 0,
    Contain = 1,
    Stretch = 2,
    Tile = 3,
    Center = 4
};

enum class WallpaperSourceKind {
    CurrentDesktop = 0,
    SystemThemeDir = 1
};

struct RgbaColorF {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 1.0f;
};

struct BackgroundPatternConfig {
    BackgroundPatternType type = BackgroundPatternType::DarkGrid;
    float density = 1.0f;               // 0.25 .. 4.0
    float opacity = 0.45f;              // 0.0 .. 1.0
    bool useCustomColors = false;
    uint32_t baseColorRgba = 0x121620FFu;
    uint32_t patternColorRgba = 0xFFFFFF33u;
};

struct DynamicBackgroundConfig {
    DynamicBackgroundType type = DynamicBackgroundType::FluidGradient;
    float speed = 1.0f;                 // 0.0 .. 4.0
    float density = 1.0f;               // 0.25 .. 4.0
    float opacity = 1.0f;               // 0.0 .. 1.0
    uint32_t colorARgba = 0x0F172AFFu;
    uint32_t colorBRgba = 0x1D4ED8FFu;
    uint32_t colorCRgba = 0xF97316FFu;
};

struct MediaWallpaperConfig {
    std::string filePathUtf8;
    WallpaperFitMode fitMode = WallpaperFitMode::Cover;
    bool loopEnabled = true;
    double timeOffsetSec = 0.0;         // >= 0.0
    double playbackRate = 1.0;          // 0.1 .. 4.0
    float tileScale = 1.0f;             // 0.25 .. 4.0
};

struct CanvasBackgroundConfig {
    BackgroundKind kind = BackgroundKind::Pattern;
    uint32_t solidColorRgba = 0x0F1115FFu;
    uint32_t gradientStartRgba = 0x111827FFu;
    uint32_t gradientEndRgba = 0x1E293BFFu;
    float gradientAngleDeg = 135.0f;    // 0 .. 360
    BackgroundPatternConfig pattern{};
    DynamicBackgroundConfig dynamic{};
    MediaWallpaperConfig media{};
    // Read-only path reference to a Windows system wallpaper (never copied into repo/bundle).
    std::string windowsWallpaperPathUtf8;
};

struct WallpaperEntry {
    std::string pathUtf8;
    std::string displayName;
    WallpaperSourceKind sourceKind = WallpaperSourceKind::SystemThemeDir;
    bool isCurrentDesktop = false;
};

// Injectable provider interface so Windows wallpaper discovery is unit-testable in isolation.
class IWindowsWallpaperProvider {
public:
    virtual ~IWindowsWallpaperProvider() = default;
    virtual std::string QueryCurrentDesktopWallpaperUtf8() const = 0;
    virtual std::vector<std::string> EnumerateSystemThemeWallpapersUtf8() const = 0;
    virtual bool FileExists(const std::string& pathUtf8) const = 0;
};

struct CardLayoutSettings {
    double paddingRatio = 0.08;         // 0.0 .. 0.40 (fraction of canvas short edge per side)
    double scale = 1.0;                 // 0.25 .. 2.0
    double offsetX = 0.0;               // -1.0 .. 1.0 (normalized canvas shift)
    double offsetY = 0.0;               // -1.0 .. 1.0 (normalized canvas shift)
    double cornerRadiusPx = 16.0;       // 0.0 .. 120.0
    double borderWidthPx = 1.0;         // 0.0 .. 24.0
    uint32_t borderColorRgba = 0xFFFFFF2Eu;
    double shadowIntensity = 0.45;      // 0.0 .. 1.0
    double shadowBlurRadiusPx = 36.0;   // 0.0 .. 160.0
    double shadowOffsetYPx = 12.0;      // -64.0 .. 64.0
    double backgroundBlurRadiusPx = 0.0;// 0.0 .. 80.0
};

struct RoundedRectSpec {
    PixelRect2D rect{};
    double cornerRadiusPx = 0.0;
    double strokeWidthPx = 0.0;
    uint32_t strokeColorRgba = 0;
};

struct EvaluatedCardGeometry {
    PixelRect2D outerPaddedAreaPx{};
    PixelRect2D cardRectPx{};
    NormalizedRect2D cardRectNorm{};
    RoundedRectSpec outerStrokeSpec{};
    RoundedRectSpec innerClipSpec{};
    double effectiveCornerRadiusPx = 0.0;
    double effectiveShadowBlurPx = 0.0;
    double effectiveShadowAlpha = 0.0;
    double effectiveShadowOffsetYPx = 0.0;
    double effectiveBackgroundBlurPx = 0.0;
};

// Enum string conversions & strict parsers.
const char* ToString(BackgroundKind kind) noexcept;
bool ParseBackgroundKind(const std::string& text, BackgroundKind& out) noexcept;

const char* ToString(BackgroundPatternType type) noexcept;
bool ParseBackgroundPatternType(const std::string& text, BackgroundPatternType& out) noexcept;

const char* ToString(DynamicBackgroundType type) noexcept;
bool ParseDynamicBackgroundType(const std::string& text, DynamicBackgroundType& out) noexcept;

const char* ToString(WallpaperFitMode mode) noexcept;
bool ParseWallpaperFitMode(const std::string& text, WallpaperFitMode& out) noexcept;

// Color helpers.
RgbaColorF UnpackRgbaColorF(uint32_t rgba) noexcept;
uint32_t PackRgbaColorF(const RgbaColorF& color) noexcept;
uint32_t LerpRgbaColor(uint32_t a, uint32_t b, double t) noexcept;

// Default palette for each geometric pattern preset.
void GetDefaultPatternColors(
    BackgroundPatternType type,
    uint32_t& outBaseRgba,
    uint32_t& outPatternRgba) noexcept;

// Validation helpers.
ErrorInfo ValidateCanvasBackgroundConfig(const CanvasBackgroundConfig& config);
ErrorInfo ValidateCardLayoutSettings(const CardLayoutSettings& settings);

// Pure loop-video wallpaper timestamp evaluation (no video decoding).
double EvaluateLoopWallpaperTimeSec(
    double timelineSec,
    double mediaDurationSec,
    const MediaWallpaperConfig& config) noexcept;

// Pure card layout geometry evaluation.
EvaluatedCardGeometry EvaluateCardLayout(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    double contentAspectRatio,
    const CardLayoutSettings& settings) noexcept;

// Deterministic CPU reference pixel evaluators for patterns and dynamic shader backgrounds.
RgbaColorF EvaluatePatternPixel(
    const BackgroundPatternConfig& config,
    double u,
    double v,
    uint32_t widthPx,
    uint32_t heightPx) noexcept;

RgbaColorF EvaluateDynamicBackgroundPixel(
    const DynamicBackgroundConfig& config,
    double u,
    double v,
    uint32_t widthPx,
    uint32_t heightPx,
    double timeSec) noexcept;

// Renders SolidColor, LinearGradient, Pattern, or DynamicShader deterministically on CPU into BGRA32.
ErrorInfo RenderBackgroundCpu(
    uint32_t width,
    uint32_t height,
    const CanvasBackgroundConfig& config,
    double timeSec,
    std::vector<uint8_t>& outBgra);

// Original HLSL Shader Model 5.0 sources (Vertex + Pixel shaders for D3D11).
const char* GetBackgroundFullscreenVertexHlslSource() noexcept;
const char* GetPatternBackgroundHlslSource() noexcept;
const char* GetDynamicBackgroundHlslSource() noexcept;

// D3D11 GPU renderer (hardware preferred or WARP fallback) for pattern & dynamic HLSL backgrounds.
class CanvasBackgroundGpuRenderer {
public:
    CanvasBackgroundGpuRenderer();
    ~CanvasBackgroundGpuRenderer();

    CanvasBackgroundGpuRenderer(const CanvasBackgroundGpuRenderer&) = delete;
    CanvasBackgroundGpuRenderer& operator=(const CanvasBackgroundGpuRenderer&) = delete;

    ErrorInfo Initialize(bool forceWarp = false);
    bool IsInitialized() const noexcept;
    bool IsHardwareAccelerated() const noexcept;

    ErrorInfo RenderBackgroundBgra(
        uint32_t width,
        uint32_t height,
        const CanvasBackgroundConfig& config,
        double timeSec,
        std::vector<uint8_t>& outBgra);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Creates the default read-only Windows system wallpaper provider.
std::unique_ptr<IWindowsWallpaperProvider> CreateSystemWindowsWallpaperProvider();

// Discovers read-only Windows wallpaper path references (current desktop + system theme folder).
std::vector<WallpaperEntry> DiscoverWindowsWallpapers(const IWindowsWallpaperProvider& provider);

} // namespace mortalsc
