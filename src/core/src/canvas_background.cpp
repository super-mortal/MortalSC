#include "mortalsc/canvas_background.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcommon.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <unordered_set>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

constexpr double kPi = 3.14159265358979323846;

using PfnD3DCompile = HRESULT(WINAPI*)(
    LPCVOID pSrcData,
    SIZE_T SrcDataSize,
    LPCSTR pSourceName,
    const D3D_SHADER_MACRO* pDefines,
    ID3DInclude* pInclude,
    LPCSTR pEntrypoint,
    LPCSTR pTarget,
    UINT Flags1,
    UINT Flags2,
    ID3DBlob** ppCode,
    ID3DBlob** ppErrorMsgs);

std::string ToLowerAscii(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

double Frac(double x) noexcept {
    return x - std::floor(x);
}

double SmoothStepD(double edge0, double edge1, double x) noexcept {
    if (std::abs(edge1 - edge0) < 1e-12) {
        return x >= edge1 ? 1.0 : 0.0;
    }
    const double t = std::clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

RgbaColorF BlendOver(const RgbaColorF& base, const RgbaColorF& fg, float alpha) noexcept {
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    RgbaColorF out{};
    out.r = base.r * (1.0f - a) + fg.r * a;
    out.g = base.g * (1.0f - a) + fg.g * a;
    out.b = base.b * (1.0f - a) + fg.b * a;
    out.a = 1.0f;
    return out;
}

inline uint8_t FloatToByte(float v) noexcept {
    const float clamped = std::clamp(v, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::lround(clamped * 255.0f));
}

bool IsSupportedWallpaperExtension(const std::filesystem::path& path) {
    std::string ext = ToLowerAscii(PathToUtf8(path.extension()));
    return ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp" || ext == ".webp";
}

class SystemWindowsWallpaperProvider final : public IWindowsWallpaperProvider {
public:
    std::string QueryCurrentDesktopWallpaperUtf8() const override {
        wchar_t buf[MAX_PATH * 4]{};
        if (SystemParametersInfoW(
                SPI_GETDESKWALLPAPER,
                static_cast<UINT>(std::size(buf)),
                buf,
                0) != 0) {
            std::wstring ws(buf);
            if (!ws.empty()) {
                return WideToUtf8(ws);
            }
        }
        return {};
    }

    std::vector<std::string> EnumerateSystemThemeWallpapersUtf8() const override {
        std::vector<std::string> paths;
        wchar_t winDirBuf[MAX_PATH]{};
        const UINT len = GetWindowsDirectoryW(winDirBuf, static_cast<UINT>(std::size(winDirBuf)));
        if (len == 0u || len >= std::size(winDirBuf)) {
            return paths;
        }
        const std::filesystem::path root =
            std::filesystem::path(std::wstring_view(winDirBuf, len)) / L"Web" / L"Wallpaper";
        std::error_code ec;
        if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec)) {
            return paths;
        }
        constexpr size_t kMaxEntries = 256u;
        for (auto it = std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::skip_permission_denied, ec);
             !ec && it != std::filesystem::recursive_directory_iterator();
             it.increment(ec)) {
            if (paths.size() >= kMaxEntries) {
                break;
            }
            if (it->is_regular_file(ec) && IsSupportedWallpaperExtension(it->path())) {
                paths.push_back(PathToUtf8(it->path()));
            }
        }
        std::sort(paths.begin(), paths.end());
        return paths;
    }

    bool FileExists(const std::string& pathUtf8) const override {
        if (pathUtf8.empty()) {
            return false;
        }
        std::error_code ec;
        return std::filesystem::is_regular_file(PathFromUtf8(pathUtf8), ec);
    }
};

// HLSL shader sources (100% original procedural math, Shader Model 5.0).
constexpr const char* kFullscreenVsHlsl = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    // Clockwise fullscreen triangle in D3D11 NDC: (-1,-1) -> (-1,3) -> (3,-1)
    float2 p = float2((vid == 2) ? 3.0 : -1.0, (vid == 1) ? 3.0 : -1.0);
    o.pos = float4(p, 0.0, 1.0);
    o.uv  = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
    return o;
}
)";

constexpr const char* kPatternPsHlsl = R"(
cbuffer PatternCB : register(b0) {
    float4 baseColor;
    float4 patternColor;
    float2 resolution;
    float  density;
    float  opacity;
    int    patternType;
    float3 _pad;
};

struct PSIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float4 PSMain(PSIn i) : SV_Target {
    float2 px = i.uv * resolution;
    float spacing = max(8.0, 32.0 / max(0.25, density));
    float mask = 0.0;

    if (patternType == 0 || patternType == 1) {
        // Orthogonal grid (light / dark)
        float2 cell = abs(frac(px / spacing + 0.5) - 0.5) * spacing;
        float dist = min(cell.x, cell.y);
        mask = 1.0 - smoothstep(0.65, 1.45, dist);
    } else if (patternType == 2 || patternType == 3) {
        // Dot lattice (light / dark)
        float2 cell = (frac(px / spacing) - 0.5) * spacing;
        float dist = length(cell);
        float radius = clamp(spacing * 0.085, 1.2, 4.0);
        mask = 1.0 - smoothstep(radius - 0.5, radius + 0.6, dist);
    } else {
        // Isometric 60-degree triangular lattice (0, +60, -60 deg)
        float isoSpace = spacing * 1.15;
        float d0 = abs(frac(px.y / isoSpace + 0.5) - 0.5) * isoSpace;
        float proj1 = 0.8660254 * px.x + 0.5 * px.y;
        float proj2 = 0.8660254 * px.x - 0.5 * px.y;
        float d1 = abs(frac(proj1 / isoSpace + 0.5) - 0.5) * isoSpace;
        float d2 = abs(frac(proj2 / isoSpace + 0.5) - 0.5) * isoSpace;
        float dist = min(d0, min(d1, d2));
        mask = 1.0 - smoothstep(0.60, 1.40, dist);
    }

    float blendAlpha = saturate(mask * opacity * patternColor.a);
    float3 rgb = lerp(baseColor.rgb, patternColor.rgb, blendAlpha);
    return float4(rgb, 1.0);
}
)";

constexpr const char* kDynamicPsHlsl = R"(
cbuffer DynamicCB : register(b0) {
    float4 colorA;
    float4 colorB;
    float4 colorC;
    float2 resolution;
    float  timeSec;
    float  speed;
    float  density;
    float  opacity;
    int    dynamicType;
    float  _pad;
};

struct PSIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float4 PSMain(PSIn i) : SV_Target {
    float t = timeSec * max(0.0, speed);
    float2 uv = i.uv;
    float aspect = resolution.x / max(1.0, resolution.y);
    float2 p = float2((uv.x - 0.5) * aspect, uv.y - 0.5);

    // Shared soft aurora gradient field
    float w1 = 0.5 + 0.5 * sin(p.x * 2.6 * density + t * 0.85 + cos(p.y * 2.1 - t * 0.55));
    float w2 = 0.5 + 0.5 * cos(p.y * 2.8 * density - t * 0.72 + sin(p.x * 1.9 + t * 0.63));
    float3 aurora = lerp(colorA.rgb, colorB.rgb, saturate(w1));
    aurora = lerp(aurora, colorC.rgb, saturate(w2 * 0.65));

    if (dynamicType == 2) {
        // Fluid gradient
        float ribbon = 0.5 + 0.5 * sin((p.x + p.y) * 3.4 * density + t * 1.1 + w1 * 2.2);
        float3 col = lerp(aurora, colorC.rgb, saturate(ribbon * 0.35 * opacity));
        return float4(col, 1.0);
    }

    float spacing = max(10.0, 36.0 / max(0.25, density));
    float2 px = uv * resolution;

    if (dynamicType == 0) {
        // Flowing grid
        float2 flowPx = px + float2(t * 28.0, t * 16.0);
        flowPx.y += sin(uv.x * 6.2831853 + t * 1.2) * 8.0;
        float2 cell = abs(frac(flowPx / spacing + 0.5) - 0.5) * spacing;
        float dist = min(cell.x, cell.y);
        float lineMask = 1.0 - smoothstep(0.65, 1.55, dist);
        float pulse = 0.45 + 0.55 * sin(uv.x * 4.0 + uv.y * 3.0 - t * 1.6);
        float3 accent = lerp(colorB.rgb, colorC.rgb, saturate(pulse));
        float3 col = lerp(aurora * 0.55 + colorA.rgb * 0.45, accent, saturate(lineMask * 0.65 * opacity));
        return float4(col, 1.0);
    }

    // Flowing dots
    float2 driftPx = px + float2(t * 20.0, -t * 14.0);
    float2 cellIdx = floor(driftPx / spacing);
    float2 cellLocal = (frac(driftPx / spacing) - 0.5) * spacing;
    float wave = 0.5 + 0.5 * sin(cellIdx.x * 0.55 + cellIdx.y * 0.45 - t * 2.1);
    float radius = lerp(1.3, max(2.2, spacing * 0.14), wave);
    float dotMask = 1.0 - smoothstep(radius - 0.5, radius + 0.6, length(cellLocal));
    float3 dotColor = lerp(colorB.rgb, colorC.rgb, wave);
    float3 col = lerp(aurora * 0.50 + colorA.rgb * 0.50, dotColor, saturate(dotMask * 0.78 * opacity));
    return float4(col, 1.0);
}
)";

struct alignas(16) PatternConstants {
    float baseColor[4];
    float patternColor[4];
    float resolution[2];
    float density;
    float opacity;
    int32_t patternType;
    float pad[3];
};

struct alignas(16) DynamicConstants {
    float colorA[4];
    float colorB[4];
    float colorC[4];
    float resolution[2];
    float timeSec;
    float speed;
    float density;
    float opacity;
    int32_t dynamicType;
    float pad;
};

} // namespace

const char* ToString(BackgroundKind kind) noexcept {
    switch (kind) {
        case BackgroundKind::SolidColor: return "solid";
        case BackgroundKind::LinearGradient: return "gradient";
        case BackgroundKind::Pattern: return "pattern";
        case BackgroundKind::DynamicShader: return "dynamic";
        case BackgroundKind::ImageFile: return "image";
        case BackgroundKind::LoopVideo: return "video";
        case BackgroundKind::WindowsWallpaper: return "windows_wallpaper";
    }
    return "pattern";
}

bool ParseBackgroundKind(const std::string& text, BackgroundKind& out) noexcept {
    const std::string lower = ToLowerAscii(text);
    if (lower == "solid" || lower == "solid_color") { out = BackgroundKind::SolidColor; return true; }
    if (lower == "gradient" || lower == "linear_gradient") { out = BackgroundKind::LinearGradient; return true; }
    if (lower == "pattern") { out = BackgroundKind::Pattern; return true; }
    if (lower == "dynamic" || lower == "dynamic_shader") { out = BackgroundKind::DynamicShader; return true; }
    if (lower == "image" || lower == "image_file") { out = BackgroundKind::ImageFile; return true; }
    if (lower == "video" || lower == "loop_video") { out = BackgroundKind::LoopVideo; return true; }
    if (lower == "windows_wallpaper" || lower == "system_wallpaper") { out = BackgroundKind::WindowsWallpaper; return true; }
    return false;
}

const char* ToString(BackgroundPatternType type) noexcept {
    switch (type) {
        case BackgroundPatternType::LightGrid: return "light_grid";
        case BackgroundPatternType::DarkGrid: return "dark_grid";
        case BackgroundPatternType::LightDots: return "light_dots";
        case BackgroundPatternType::DarkDots: return "dark_dots";
        case BackgroundPatternType::IsometricGrid: return "isometric_grid";
    }
    return "dark_grid";
}

bool ParseBackgroundPatternType(const std::string& text, BackgroundPatternType& out) noexcept {
    const std::string lower = ToLowerAscii(text);
    if (lower == "light_grid") { out = BackgroundPatternType::LightGrid; return true; }
    if (lower == "dark_grid") { out = BackgroundPatternType::DarkGrid; return true; }
    if (lower == "light_dots") { out = BackgroundPatternType::LightDots; return true; }
    if (lower == "dark_dots") { out = BackgroundPatternType::DarkDots; return true; }
    if (lower == "isometric_grid" || lower == "isometric") { out = BackgroundPatternType::IsometricGrid; return true; }
    return false;
}

const char* ToString(DynamicBackgroundType type) noexcept {
    switch (type) {
        case DynamicBackgroundType::FlowingGrid: return "flowing_grid";
        case DynamicBackgroundType::FlowingDots: return "flowing_dots";
        case DynamicBackgroundType::FluidGradient: return "fluid_gradient";
    }
    return "fluid_gradient";
}

bool ParseDynamicBackgroundType(const std::string& text, DynamicBackgroundType& out) noexcept {
    const std::string lower = ToLowerAscii(text);
    if (lower == "flowing_grid") { out = DynamicBackgroundType::FlowingGrid; return true; }
    if (lower == "flowing_dots") { out = DynamicBackgroundType::FlowingDots; return true; }
    if (lower == "fluid_gradient") { out = DynamicBackgroundType::FluidGradient; return true; }
    return false;
}

const char* ToString(WallpaperFitMode mode) noexcept {
    switch (mode) {
        case WallpaperFitMode::Cover: return "cover";
        case WallpaperFitMode::Contain: return "contain";
        case WallpaperFitMode::Stretch: return "stretch";
        case WallpaperFitMode::Tile: return "tile";
        case WallpaperFitMode::Center: return "center";
    }
    return "cover";
}

bool ParseWallpaperFitMode(const std::string& text, WallpaperFitMode& out) noexcept {
    const std::string lower = ToLowerAscii(text);
    if (lower == "cover") { out = WallpaperFitMode::Cover; return true; }
    if (lower == "contain") { out = WallpaperFitMode::Contain; return true; }
    if (lower == "stretch") { out = WallpaperFitMode::Stretch; return true; }
    if (lower == "tile") { out = WallpaperFitMode::Tile; return true; }
    if (lower == "center") { out = WallpaperFitMode::Center; return true; }
    return false;
}

RgbaColorF UnpackRgbaColorF(uint32_t rgba) noexcept {
    return RgbaColorF{
        static_cast<float>((rgba >> 24) & 0xFFu) / 255.0f,
        static_cast<float>((rgba >> 16) & 0xFFu) / 255.0f,
        static_cast<float>((rgba >> 8) & 0xFFu) / 255.0f,
        static_cast<float>(rgba & 0xFFu) / 255.0f};
}

uint32_t PackRgbaColorF(const RgbaColorF& color) noexcept {
    const uint32_t r = FloatToByte(color.r);
    const uint32_t g = FloatToByte(color.g);
    const uint32_t b = FloatToByte(color.b);
    const uint32_t a = FloatToByte(color.a);
    return (r << 24) | (g << 16) | (b << 8) | a;
}

uint32_t LerpRgbaColor(uint32_t a, uint32_t b, double t) noexcept {
    const float w = static_cast<float>(std::clamp(t, 0.0, 1.0));
    const RgbaColorF ca = UnpackRgbaColorF(a);
    const RgbaColorF cb = UnpackRgbaColorF(b);
    return PackRgbaColorF(RgbaColorF{
        ca.r + (cb.r - ca.r) * w,
        ca.g + (cb.g - ca.g) * w,
        ca.b + (cb.b - ca.b) * w,
        ca.a + (cb.a - ca.a) * w});
}

void GetDefaultPatternColors(
    BackgroundPatternType type,
    uint32_t& outBaseRgba,
    uint32_t& outPatternRgba) noexcept
{
    switch (type) {
        case BackgroundPatternType::LightGrid:
            outBaseRgba = 0xF4F6FAFFu;
            outPatternRgba = 0x1E293BFFu;
            break;
        case BackgroundPatternType::DarkGrid:
            outBaseRgba = 0x0F131BFFu;
            outPatternRgba = 0x94A3B8FFu;
            break;
        case BackgroundPatternType::LightDots:
            outBaseRgba = 0xF8FAFCFFu;
            outPatternRgba = 0x334155FFu;
            break;
        case BackgroundPatternType::DarkDots:
            outBaseRgba = 0x10141DFFu;
            outPatternRgba = 0xCBD5E1FFu;
            break;
        case BackgroundPatternType::IsometricGrid:
            outBaseRgba = 0x111726FFu;
            outPatternRgba = 0x60A5FAFFu;
            break;
    }
}

ErrorInfo ValidateCanvasBackgroundConfig(const CanvasBackgroundConfig& config) {
    if (!std::isfinite(config.gradientAngleDeg)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Background gradientAngleDeg must be finite.");
    }
    if (!std::isfinite(config.pattern.density) || config.pattern.density < 0.25f || config.pattern.density > 4.0f) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Background pattern density must be within [0.25, 4.0].");
    }
    if (!std::isfinite(config.pattern.opacity) || config.pattern.opacity < 0.0f || config.pattern.opacity > 1.0f) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Background pattern opacity must be within [0.0, 1.0].");
    }
    if (!std::isfinite(config.dynamic.speed) || config.dynamic.speed < 0.0f || config.dynamic.speed > 4.0f) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Dynamic background speed must be within [0.0, 4.0].");
    }
    if (!std::isfinite(config.dynamic.density) || config.dynamic.density < 0.25f || config.dynamic.density > 4.0f) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Dynamic background density must be within [0.25, 4.0].");
    }
    if (!std::isfinite(config.dynamic.opacity) || config.dynamic.opacity < 0.0f || config.dynamic.opacity > 1.0f) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Dynamic background opacity must be within [0.0, 1.0].");
    }
    if (!std::isfinite(config.media.timeOffsetSec) || config.media.timeOffsetSec < 0.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Media wallpaper timeOffsetSec must be finite and >= 0.");
    }
    if (!std::isfinite(config.media.playbackRate) || config.media.playbackRate < 0.1 || config.media.playbackRate > 4.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Media wallpaper playbackRate must be within [0.1, 4.0].");
    }
    if (!std::isfinite(config.media.tileScale) || config.media.tileScale < 0.25f || config.media.tileScale > 4.0f) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Media wallpaper tileScale must be within [0.25, 4.0].");
    }
    return ErrorInfo::Success();
}

ErrorInfo ValidateCardLayoutSettings(const CardLayoutSettings& settings) {
    if (!std::isfinite(settings.paddingRatio) ||
        settings.paddingRatio < 0.0 || settings.paddingRatio > kMaxCanvasPaddingRatio + 1e-9) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Card paddingRatio must be within [0.0, 0.40].");
    }
    if (!std::isfinite(settings.scale) || settings.scale < 0.25 || settings.scale > 2.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Card scale must be within [0.25, 2.0].");
    }
    if (!std::isfinite(settings.offsetX) || settings.offsetX < -1.0 || settings.offsetX > 1.0 ||
        !std::isfinite(settings.offsetY) || settings.offsetY < -1.0 || settings.offsetY > 1.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Card offsetX/offsetY must be within [-1.0, 1.0].");
    }
    if (!std::isfinite(settings.cornerRadiusPx) || settings.cornerRadiusPx < 0.0 || settings.cornerRadiusPx > 120.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Card cornerRadiusPx must be within [0.0, 120.0].");
    }
    if (!std::isfinite(settings.borderWidthPx) || settings.borderWidthPx < 0.0 || settings.borderWidthPx > 24.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Card borderWidthPx must be within [0.0, 24.0].");
    }
    if (!std::isfinite(settings.shadowIntensity) || settings.shadowIntensity < 0.0 || settings.shadowIntensity > 1.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Card shadowIntensity must be within [0.0, 1.0].");
    }
    if (!std::isfinite(settings.shadowBlurRadiusPx) || settings.shadowBlurRadiusPx < 0.0 || settings.shadowBlurRadiusPx > 160.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Card shadowBlurRadiusPx must be within [0.0, 160.0].");
    }
    if (!std::isfinite(settings.shadowOffsetYPx) || settings.shadowOffsetYPx < -64.0 || settings.shadowOffsetYPx > 64.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Card shadowOffsetYPx must be within [-64.0, 64.0].");
    }
    if (!std::isfinite(settings.backgroundBlurRadiusPx) || settings.backgroundBlurRadiusPx < 0.0 || settings.backgroundBlurRadiusPx > 80.0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Card backgroundBlurRadiusPx must be within [0.0, 80.0].");
    }
    return ErrorInfo::Success();
}

double EvaluateLoopWallpaperTimeSec(
    double timelineSec,
    double mediaDurationSec,
    const MediaWallpaperConfig& config) noexcept
{
    if (!std::isfinite(timelineSec) || !std::isfinite(mediaDurationSec) || mediaDurationSec <= 0.0) {
        return 0.0;
    }
    const double rate = std::clamp(std::isfinite(config.playbackRate) ? config.playbackRate : 1.0, 0.1, 4.0);
    const double offset = std::max(0.0, std::isfinite(config.timeOffsetSec) ? config.timeOffsetSec : 0.0);
    const double raw = offset + std::max(0.0, timelineSec) * rate;
    if (config.loopEnabled) {
        double wrapped = std::fmod(raw, mediaDurationSec);
        if (wrapped < 0.0) {
            wrapped += mediaDurationSec;
        }
        return wrapped;
    }
    return std::clamp(raw, 0.0, mediaDurationSec);
}

EvaluatedCardGeometry EvaluateCardLayout(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    double contentAspectRatio,
    const CardLayoutSettings& settings) noexcept
{
    EvaluatedCardGeometry out{};
    if (canvasWidth == 0u || canvasHeight == 0u) {
        return out;
    }

    const double cw = static_cast<double>(canvasWidth);
    const double ch = static_cast<double>(canvasHeight);
    const double shortEdge = std::min(cw, ch);
    const double padRatio = std::clamp(std::isfinite(settings.paddingRatio) ? settings.paddingRatio : 0.0, 0.0, kMaxCanvasPaddingRatio);
    const double padPx = shortEdge * padRatio;

    const double areaW = std::max(2.0, cw - 2.0 * padPx);
    const double areaH = std::max(2.0, ch - 2.0 * padPx);
    out.outerPaddedAreaPx = PixelRect2D{padPx, padPx, areaW, areaH};

    const double aspect = (std::isfinite(contentAspectRatio) && contentAspectRatio > 1e-4)
                              ? contentAspectRatio
                              : (cw / ch);
    const double areaAspect = areaW / areaH;

    double fitW = areaW;
    double fitH = areaH;
    if (aspect > areaAspect) {
        fitH = areaW / aspect;
    } else {
        fitW = areaH * aspect;
    }

    const double scale = std::clamp(std::isfinite(settings.scale) ? settings.scale : 1.0, 0.25, 2.0);
    const double cardW = fitW * scale;
    const double cardH = fitH * scale;
    const double shiftX = std::clamp(std::isfinite(settings.offsetX) ? settings.offsetX : 0.0, -1.0, 1.0) * cw;
    const double shiftY = std::clamp(std::isfinite(settings.offsetY) ? settings.offsetY : 0.0, -1.0, 1.0) * ch;

    const double cardLeft = (cw - cardW) * 0.5 + shiftX;
    const double cardTop = (ch - cardH) * 0.5 + shiftY;
    out.cardRectPx = PixelRect2D{cardLeft, cardTop, cardW, cardH};
    out.cardRectNorm = NormalizedRect2D{cardLeft / cw, cardTop / ch, cardW / cw, cardH / ch};

    const double maxRadius = std::min(cardW, cardH) * 0.5;
    const double reqRadius = std::clamp(std::isfinite(settings.cornerRadiusPx) ? settings.cornerRadiusPx : 0.0, 0.0, 120.0);
    out.effectiveCornerRadiusPx = std::min(reqRadius, maxRadius);

    const double borderW = std::clamp(std::isfinite(settings.borderWidthPx) ? settings.borderWidthPx : 0.0, 0.0, 24.0);
    out.innerClipSpec = RoundedRectSpec{out.cardRectPx, out.effectiveCornerRadiusPx, 0.0, 0u};
    out.outerStrokeSpec = RoundedRectSpec{
        PixelRect2D{
            cardLeft - borderW * 0.5,
            cardTop - borderW * 0.5,
            cardW + borderW,
            cardH + borderW},
        out.effectiveCornerRadiusPx + borderW * 0.5,
        borderW,
        settings.borderColorRgba};

    const double shadowInt = std::clamp(std::isfinite(settings.shadowIntensity) ? settings.shadowIntensity : 0.0, 0.0, 1.0);
    const double shadowBlur = std::clamp(std::isfinite(settings.shadowBlurRadiusPx) ? settings.shadowBlurRadiusPx : 0.0, 0.0, 160.0);
    out.effectiveShadowBlurPx = shadowBlur * (0.35 + 0.65 * shadowInt);
    out.effectiveShadowAlpha = 0.55 * shadowInt;
    out.effectiveShadowOffsetYPx = std::clamp(std::isfinite(settings.shadowOffsetYPx) ? settings.shadowOffsetYPx : 0.0, -64.0, 64.0);
    out.effectiveBackgroundBlurPx = std::clamp(std::isfinite(settings.backgroundBlurRadiusPx) ? settings.backgroundBlurRadiusPx : 0.0, 0.0, 80.0);
    return out;
}

RgbaColorF EvaluatePatternPixel(
    const BackgroundPatternConfig& config,
    double u,
    double v,
    uint32_t widthPx,
    uint32_t heightPx) noexcept
{
    uint32_t baseRgba = config.baseColorRgba;
    uint32_t patRgba = config.patternColorRgba;
    if (!config.useCustomColors) {
        GetDefaultPatternColors(config.type, baseRgba, patRgba);
    }
    const RgbaColorF base = UnpackRgbaColorF(baseRgba);
    const RgbaColorF pat = UnpackRgbaColorF(patRgba);

    const double density = std::clamp(static_cast<double>(config.density), 0.25, 4.0);
    const double opacity = std::clamp(static_cast<double>(config.opacity), 0.0, 1.0);
    const double px = u * static_cast<double>(std::max(1u, widthPx));
    const double py = v * static_cast<double>(std::max(1u, heightPx));
    const double spacing = std::max(8.0, 32.0 / density);

    double mask = 0.0;
    if (config.type == BackgroundPatternType::LightGrid ||
        config.type == BackgroundPatternType::DarkGrid) {
        const double cx = std::abs(Frac(px / spacing + 0.5) - 0.5) * spacing;
        const double cy = std::abs(Frac(py / spacing + 0.5) - 0.5) * spacing;
        const double dist = std::min(cx, cy);
        mask = 1.0 - SmoothStepD(0.65, 1.45, dist);
    } else if (config.type == BackgroundPatternType::LightDots ||
               config.type == BackgroundPatternType::DarkDots) {
        const double cx = (Frac(px / spacing) - 0.5) * spacing;
        const double cy = (Frac(py / spacing) - 0.5) * spacing;
        const double dist = std::hypot(cx, cy);
        const double radius = std::clamp(spacing * 0.085, 1.2, 4.0);
        mask = 1.0 - SmoothStepD(radius - 0.5, radius + 0.6, dist);
    } else {
        const double isoSpace = spacing * 1.15;
        const double d0 = std::abs(Frac(py / isoSpace + 0.5) - 0.5) * isoSpace;
        const double proj1 = 0.8660254 * px + 0.5 * py;
        const double proj2 = 0.8660254 * px - 0.5 * py;
        const double d1 = std::abs(Frac(proj1 / isoSpace + 0.5) - 0.5) * isoSpace;
        const double d2 = std::abs(Frac(proj2 / isoSpace + 0.5) - 0.5) * isoSpace;
        const double dist = std::min(d0, std::min(d1, d2));
        mask = 1.0 - SmoothStepD(0.60, 1.40, dist);
    }

    return BlendOver(base, pat, static_cast<float>(mask * opacity * pat.a));
}

RgbaColorF EvaluateDynamicBackgroundPixel(
    const DynamicBackgroundConfig& config,
    double u,
    double v,
    uint32_t widthPx,
    uint32_t heightPx,
    double timeSec) noexcept
{
    const RgbaColorF cA = UnpackRgbaColorF(config.colorARgba);
    const RgbaColorF cB = UnpackRgbaColorF(config.colorBRgba);
    const RgbaColorF cC = UnpackRgbaColorF(config.colorCRgba);

    const double speed = std::clamp(static_cast<double>(config.speed), 0.0, 4.0);
    const double density = std::clamp(static_cast<double>(config.density), 0.25, 4.0);
    const double opacity = std::clamp(static_cast<double>(config.opacity), 0.0, 1.0);
    const double t = (std::isfinite(timeSec) ? timeSec : 0.0) * speed;

    const double w = static_cast<double>(std::max(1u, widthPx));
    const double h = static_cast<double>(std::max(1u, heightPx));
    const double aspect = w / h;
    const double pxNorm = (u - 0.5) * aspect;
    const double pyNorm = v - 0.5;

    const double w1 = 0.5 + 0.5 * std::sin(pxNorm * 2.6 * density + t * 0.85 + std::cos(pyNorm * 2.1 - t * 0.55));
    const double w2 = 0.5 + 0.5 * std::cos(pyNorm * 2.8 * density - t * 0.72 + std::sin(pxNorm * 1.9 + t * 0.63));
    RgbaColorF aurora = BlendOver(cA, cB, static_cast<float>(std::clamp(w1, 0.0, 1.0)));
    aurora = BlendOver(aurora, cC, static_cast<float>(std::clamp(w2 * 0.65, 0.0, 1.0)));

    if (config.type == DynamicBackgroundType::FluidGradient) {
        const double ribbon = 0.5 + 0.5 * std::sin((pxNorm + pyNorm) * 3.4 * density + t * 1.1 + w1 * 2.2);
        return BlendOver(aurora, cC, static_cast<float>(std::clamp(ribbon * 0.35 * opacity, 0.0, 1.0)));
    }

    const double spacing = std::max(10.0, 36.0 / density);
    const double px = u * w;
    const double py = v * h;

    if (config.type == DynamicBackgroundType::FlowingGrid) {
        const double fx = px + t * 28.0;
        const double fy = py + t * 16.0 + std::sin(u * 2.0 * kPi + t * 1.2) * 8.0;
        const double cx = std::abs(Frac(fx / spacing + 0.5) - 0.5) * spacing;
        const double cy = std::abs(Frac(fy / spacing + 0.5) - 0.5) * spacing;
        const double dist = std::min(cx, cy);
        const double lineMask = 1.0 - SmoothStepD(0.65, 1.55, dist);
        const double pulse = 0.45 + 0.55 * std::sin(u * 4.0 + v * 3.0 - t * 1.6);
        const RgbaColorF accent = BlendOver(cB, cC, static_cast<float>(std::clamp(pulse, 0.0, 1.0)));
        const RgbaColorF backdrop = BlendOver(cA, aurora, 0.55f);
        return BlendOver(backdrop, accent, static_cast<float>(std::clamp(lineMask * 0.65 * opacity, 0.0, 1.0)));
    }

    // Flowing dots
    const double dx = px + t * 20.0;
    const double dy = py - t * 14.0;
    const double idxX = std::floor(dx / spacing);
    const double idxY = std::floor(dy / spacing);
    const double lx = (Frac(dx / spacing) - 0.5) * spacing;
    const double ly = (Frac(dy / spacing) - 0.5) * spacing;
    const double wave = 0.5 + 0.5 * std::sin(idxX * 0.55 + idxY * 0.45 - t * 2.1);
    const double radius = 1.3 + (std::max(2.2, spacing * 0.14) - 1.3) * wave;
    const double dotMask = 1.0 - SmoothStepD(radius - 0.5, radius + 0.6, std::hypot(lx, ly));
    const RgbaColorF dotColor = BlendOver(cB, cC, static_cast<float>(wave));
    const RgbaColorF backdrop = BlendOver(cA, aurora, 0.50f);
    return BlendOver(backdrop, dotColor, static_cast<float>(std::clamp(dotMask * 0.78 * opacity, 0.0, 1.0)));
}

ErrorInfo RenderBackgroundCpu(
    uint32_t width,
    uint32_t height,
    const CanvasBackgroundConfig& config,
    double timeSec,
    std::vector<uint8_t>& outBgra)
{
    if (width == 0u || height == 0u || width > 4096u || height > 4096u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "CPU background render dimensions must be in [1, 4096].");
    }
    const ErrorInfo err = ValidateCanvasBackgroundConfig(config);
    if (!err.Ok()) {
        return err;
    }

    outBgra.resize(static_cast<size_t>(width) * height * 4u);
    const double angleRad = static_cast<double>(config.gradientAngleDeg) * (kPi / 180.0);
    const double dirX = std::cos(angleRad);
    const double dirY = std::sin(angleRad);
    const RgbaColorF gradStart = UnpackRgbaColorF(config.gradientStartRgba);
    const RgbaColorF gradEnd = UnpackRgbaColorF(config.gradientEndRgba);
    const RgbaColorF solid = UnpackRgbaColorF(config.solidColorRgba);

    for (uint32_t y = 0; y < height; ++y) {
        const double v = (static_cast<double>(y) + 0.5) / static_cast<double>(height);
        uint8_t* row = outBgra.data() + static_cast<size_t>(y) * width * 4u;
        for (uint32_t x = 0; x < width; ++x) {
            const double u = (static_cast<double>(x) + 0.5) / static_cast<double>(width);
            RgbaColorF c = solid;
            if (config.kind == BackgroundKind::LinearGradient) {
                const double proj = (u - 0.5) * dirX + (v - 0.5) * dirY + 0.5;
                c = BlendOver(gradStart, gradEnd, static_cast<float>(std::clamp(proj, 0.0, 1.0)));
            } else if (config.kind == BackgroundKind::Pattern) {
                c = EvaluatePatternPixel(config.pattern, u, v, width, height);
            } else if (config.kind == BackgroundKind::DynamicShader) {
                c = EvaluateDynamicBackgroundPixel(config.dynamic, u, v, width, height, timeSec);
            }
            row[x * 4u + 0u] = FloatToByte(c.b);
            row[x * 4u + 1u] = FloatToByte(c.g);
            row[x * 4u + 2u] = FloatToByte(c.r);
            row[x * 4u + 3u] = FloatToByte(c.a);
        }
    }
    return ErrorInfo::Success();
}

const char* GetBackgroundFullscreenVertexHlslSource() noexcept {
    return kFullscreenVsHlsl;
}

const char* GetPatternBackgroundHlslSource() noexcept {
    return kPatternPsHlsl;
}

const char* GetDynamicBackgroundHlslSource() noexcept {
    return kDynamicPsHlsl;
}

struct CanvasBackgroundGpuRenderer::Impl {
    HMODULE compilerModule = nullptr;
    PfnD3DCompile compileFn = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> fullscreenVs;
    ComPtr<ID3D11PixelShader> patternPs;
    ComPtr<ID3D11PixelShader> dynamicPs;
    ComPtr<ID3D11Buffer> patternCb;
    ComPtr<ID3D11Buffer> dynamicCb;
    bool hardwareAccelerated = false;
    bool initialized = false;

    ~Impl() {
        dynamicCb.Reset();
        patternCb.Reset();
        dynamicPs.Reset();
        patternPs.Reset();
        fullscreenVs.Reset();
        context.Reset();
        device.Reset();
        if (compilerModule) {
            FreeLibrary(compilerModule);
            compilerModule = nullptr;
        }
    }

    ErrorInfo CompileShaderBlob(
        const char* source,
        const char* entryPoint,
        const char* target,
        ComPtr<ID3DBlob>& outBlob)
    {
        if (!compileFn) {
            return ErrorInfo::Make(ErrorCode::Direct3DError, "D3DCompile function not loaded.");
        }
        ComPtr<ID3DBlob> errors;
        const HRESULT hr = compileFn(
            source,
            std::strlen(source),
            "mortalsc_background.hlsl",
            nullptr,
            nullptr,
            entryPoint,
            target,
            0u,
            0u,
            &outBlob,
            &errors);
        if (FAILED(hr) || !outBlob) {
            std::string msg = "Failed to compile background HLSL shader (" + std::string(entryPoint) + ")";
            if (errors && errors->GetBufferPointer() && errors->GetBufferSize() > 0) {
                msg += ": ";
                msg.append(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
            }
            return ErrorInfo::Make(ErrorCode::Direct3DError, std::move(msg), static_cast<int32_t>(hr));
        }
        return ErrorInfo::Success();
    }
};

CanvasBackgroundGpuRenderer::CanvasBackgroundGpuRenderer()
    : impl_(std::make_unique<Impl>()) {}

CanvasBackgroundGpuRenderer::~CanvasBackgroundGpuRenderer() = default;

ErrorInfo CanvasBackgroundGpuRenderer::Initialize(bool forceWarp) {
    if (impl_->initialized) {
        return ErrorInfo::Success();
    }

    impl_->compilerModule = LoadLibraryW(L"d3dcompiler_47.dll");
    if (!impl_->compilerModule) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "d3dcompiler_47.dll is unavailable on this system.");
    }
    impl_->compileFn = reinterpret_cast<PfnD3DCompile>(
        GetProcAddress(impl_->compilerModule, "D3DCompile"));
    if (!impl_->compileFn) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "Failed to resolve D3DCompile from d3dcompiler_47.dll.");
    }

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0
    };
    D3D_FEATURE_LEVEL achieved = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = E_FAIL;

    if (!forceWarp) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &impl_->device,
            &achieved,
            &impl_->context);
        if (SUCCEEDED(hr)) {
            impl_->hardwareAccelerated = true;
        }
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &impl_->device,
            &achieved,
            &impl_->context);
        if (FAILED(hr)) {
            return ErrorInfo::Make(
                ErrorCode::Direct3DError,
                "Failed to create D3D11 device (hardware and WARP fallback failed).",
                static_cast<int32_t>(hr));
        }
        impl_->hardwareAccelerated = false;
    }

    ComPtr<ID3DBlob> vsBlob;
    ErrorInfo err = impl_->CompileShaderBlob(kFullscreenVsHlsl, "VSMain", "vs_5_0", vsBlob);
    if (!err.Ok()) return err;
    hr = impl_->device->CreateVertexShader(
        vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &impl_->fullscreenVs);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateVertexShader failed.", static_cast<int32_t>(hr));
    }

    ComPtr<ID3DBlob> patBlob;
    err = impl_->CompileShaderBlob(kPatternPsHlsl, "PSMain", "ps_5_0", patBlob);
    if (!err.Ok()) return err;
    hr = impl_->device->CreatePixelShader(
        patBlob->GetBufferPointer(), patBlob->GetBufferSize(), nullptr, &impl_->patternPs);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreatePixelShader (pattern) failed.", static_cast<int32_t>(hr));
    }

    ComPtr<ID3DBlob> dynBlob;
    err = impl_->CompileShaderBlob(kDynamicPsHlsl, "PSMain", "ps_5_0", dynBlob);
    if (!err.Ok()) return err;
    hr = impl_->device->CreatePixelShader(
        dynBlob->GetBufferPointer(), dynBlob->GetBufferSize(), nullptr, &impl_->dynamicPs);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreatePixelShader (dynamic) failed.", static_cast<int32_t>(hr));
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.Usage = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

    cbDesc.ByteWidth = sizeof(PatternConstants);
    hr = impl_->device->CreateBuffer(&cbDesc, nullptr, &impl_->patternCb);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateBuffer (pattern CB) failed.", static_cast<int32_t>(hr));
    }

    cbDesc.ByteWidth = sizeof(DynamicConstants);
    hr = impl_->device->CreateBuffer(&cbDesc, nullptr, &impl_->dynamicCb);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateBuffer (dynamic CB) failed.", static_cast<int32_t>(hr));
    }

    impl_->initialized = true;
    return ErrorInfo::Success();
}

bool CanvasBackgroundGpuRenderer::IsInitialized() const noexcept {
    return impl_->initialized;
}

bool CanvasBackgroundGpuRenderer::IsHardwareAccelerated() const noexcept {
    return impl_->hardwareAccelerated;
}

ErrorInfo CanvasBackgroundGpuRenderer::RenderBackgroundBgra(
    uint32_t width,
    uint32_t height,
    const CanvasBackgroundConfig& config,
    double timeSec,
    std::vector<uint8_t>& outBgra)
{
    if (!impl_->initialized) {
        return ErrorInfo::Make(ErrorCode::InvalidState, "CanvasBackgroundGpuRenderer is not initialized.");
    }
    if (width == 0u || height == 0u || width > 4096u || height > 4096u) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "GPU background render dimensions must be in [1, 4096].");
    }
    const ErrorInfo err = ValidateCanvasBackgroundConfig(config);
    if (!err.Ok()) {
        return err;
    }
    if (config.kind != BackgroundKind::Pattern && config.kind != BackgroundKind::DynamicShader) {
        return RenderBackgroundCpu(width, height, config, timeSec, outBgra);
    }

    D3D11_TEXTURE2D_DESC rtDesc{};
    rtDesc.Width = width;
    rtDesc.Height = height;
    rtDesc.MipLevels = 1;
    rtDesc.ArraySize = 1;
    rtDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    rtDesc.SampleDesc.Count = 1;
    rtDesc.Usage = D3D11_USAGE_DEFAULT;
    rtDesc.BindFlags = D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> rtTex;
    HRESULT hr = impl_->device->CreateTexture2D(&rtDesc, nullptr, &rtTex);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateTexture2D (RT) failed.", static_cast<int32_t>(hr));
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = impl_->device->CreateRenderTargetView(rtTex.Get(), nullptr, &rtv);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateRenderTargetView failed.", static_cast<int32_t>(hr));
    }

    D3D11_TEXTURE2D_DESC stgDesc = rtDesc;
    stgDesc.Usage = D3D11_USAGE_STAGING;
    stgDesc.BindFlags = 0;
    stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stagingTex;
    hr = impl_->device->CreateTexture2D(&stgDesc, nullptr, &stagingTex);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "CreateTexture2D (staging) failed.", static_cast<int32_t>(hr));
    }

    ID3D11RenderTargetView* rtvs[] = {rtv.Get()};
    impl_->context->OMSetRenderTargets(1, rtvs, nullptr);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    impl_->context->RSSetViewports(1, &vp);
    impl_->context->IASetInputLayout(nullptr);
    impl_->context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    impl_->context->VSSetShader(impl_->fullscreenVs.Get(), nullptr, 0);

    if (config.kind == BackgroundKind::Pattern) {
        uint32_t baseRgba = config.pattern.baseColorRgba;
        uint32_t patRgba = config.pattern.patternColorRgba;
        if (!config.pattern.useCustomColors) {
            GetDefaultPatternColors(config.pattern.type, baseRgba, patRgba);
        }
        const RgbaColorF base = UnpackRgbaColorF(baseRgba);
        const RgbaColorF pat = UnpackRgbaColorF(patRgba);
        PatternConstants cb{};
        cb.baseColor[0] = base.r; cb.baseColor[1] = base.g; cb.baseColor[2] = base.b; cb.baseColor[3] = base.a;
        cb.patternColor[0] = pat.r; cb.patternColor[1] = pat.g; cb.patternColor[2] = pat.b; cb.patternColor[3] = pat.a;
        cb.resolution[0] = static_cast<float>(width);
        cb.resolution[1] = static_cast<float>(height);
        cb.density = config.pattern.density;
        cb.opacity = config.pattern.opacity;
        cb.patternType = static_cast<int32_t>(config.pattern.type);
        impl_->context->UpdateSubresource(impl_->patternCb.Get(), 0, nullptr, &cb, 0, 0);
        ID3D11Buffer* cbs[] = {impl_->patternCb.Get()};
        impl_->context->PSSetConstantBuffers(0, 1, cbs);
        impl_->context->PSSetShader(impl_->patternPs.Get(), nullptr, 0);
    } else {
        const RgbaColorF cA = UnpackRgbaColorF(config.dynamic.colorARgba);
        const RgbaColorF cB = UnpackRgbaColorF(config.dynamic.colorBRgba);
        const RgbaColorF cC = UnpackRgbaColorF(config.dynamic.colorCRgba);
        DynamicConstants cb{};
        cb.colorA[0] = cA.r; cb.colorA[1] = cA.g; cb.colorA[2] = cA.b; cb.colorA[3] = cA.a;
        cb.colorB[0] = cB.r; cb.colorB[1] = cB.g; cb.colorB[2] = cB.b; cb.colorB[3] = cB.a;
        cb.colorC[0] = cC.r; cb.colorC[1] = cC.g; cb.colorC[2] = cC.b; cb.colorC[3] = cC.a;
        cb.resolution[0] = static_cast<float>(width);
        cb.resolution[1] = static_cast<float>(height);
        cb.timeSec = static_cast<float>(std::isfinite(timeSec) ? timeSec : 0.0);
        cb.speed = config.dynamic.speed;
        cb.density = config.dynamic.density;
        cb.opacity = config.dynamic.opacity;
        cb.dynamicType = static_cast<int32_t>(config.dynamic.type);
        impl_->context->UpdateSubresource(impl_->dynamicCb.Get(), 0, nullptr, &cb, 0, 0);
        ID3D11Buffer* cbs[] = {impl_->dynamicCb.Get()};
        impl_->context->PSSetConstantBuffers(0, 1, cbs);
        impl_->context->PSSetShader(impl_->dynamicPs.Get(), nullptr, 0);
    }

    impl_->context->Draw(3, 0);
    impl_->context->CopyResource(stagingTex.Get(), rtTex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = impl_->context->Map(stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::Direct3DError, "Map(stagingTex) failed.", static_cast<int32_t>(hr));
    }

    outBgra.resize(static_cast<size_t>(width) * height * 4u);
    const size_t rowBytes = static_cast<size_t>(width) * 4u;
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(
            outBgra.data() + static_cast<size_t>(y) * rowBytes,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
            rowBytes);
    }
    impl_->context->Unmap(stagingTex.Get(), 0);
    return ErrorInfo::Success();
}

std::unique_ptr<IWindowsWallpaperProvider> CreateSystemWindowsWallpaperProvider() {
    return std::make_unique<SystemWindowsWallpaperProvider>();
}

std::vector<WallpaperEntry> DiscoverWindowsWallpapers(const IWindowsWallpaperProvider& provider) {
    std::vector<WallpaperEntry> entries;
    std::unordered_set<std::string> seenLower;

    auto addEntry = [&](const std::string& pathUtf8, WallpaperSourceKind sourceKind, bool isCurrent) {
        if (pathUtf8.empty() || !provider.FileExists(pathUtf8)) {
            return;
        }
        std::string normalized = PathToUtf8(PathFromUtf8(pathUtf8).lexically_normal());
        std::string key = ToLowerAscii(normalized);
        std::replace(key.begin(), key.end(), '\\', '/');
        if (!seenLower.insert(key).second) {
            return;
        }
        WallpaperEntry entry{};
        entry.pathUtf8 = normalized;
        entry.displayName = PathToUtf8(PathFromUtf8(normalized).stem());
        entry.sourceKind = sourceKind;
        entry.isCurrentDesktop = isCurrent;
        entries.push_back(std::move(entry));
    };

    addEntry(provider.QueryCurrentDesktopWallpaperUtf8(), WallpaperSourceKind::CurrentDesktop, true);
    for (const std::string& p : provider.EnumerateSystemThemeWallpapersUtf8()) {
        addEntry(p, WallpaperSourceKind::SystemThemeDir, false);
    }
    return entries;
}

} // namespace mortalsc
