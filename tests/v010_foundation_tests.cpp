#include "mortalsc/app_paths.h"
#include "mortalsc/camera_post.h"
#include "mortalsc/canvas_background.h"
#include "mortalsc/canvas_layout.h"
#include "mortalsc/mockup_frame.h"
#include "mortalsc/scene_preset.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <set>
#include <string>
#include <vector>

using namespace mortalsc;

namespace {

int g_passed = 0;
int g_failed = 0;
int g_testCases = 0;

void Check(bool cond, const char* expr, const char* file, int line) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "[FAIL] " << file << ":" << line << " -> " << expr << "\n";
    }
}

#define EXPECT_TRUE(x) Check((x), #x, __FILE__, __LINE__)
#define EXPECT_FALSE(x) Check(!(x), "!(" #x ")", __FILE__, __LINE__)
#define EXPECT_EQ(a, b) Check(((a) == (b)), #a " == " #b, __FILE__, __LINE__)
#define EXPECT_NEAR(a, b, eps) Check((std::abs((a) - (b)) <= (eps)), #a " ~= " #b, __FILE__, __LINE__)

double MeanBgraLuma(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h,
                    uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    double sum = 0.0;
    uint64_t count = 0;
    for (uint32_t y = y0; y < std::min(y1, h); ++y) {
        for (uint32_t x = x0; x < std::min(x1, w); ++x) {
            const uint8_t* p = bgra.data() + (static_cast<size_t>(y) * w + x) * 4u;
            const double luma = 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
            sum += luma;
            ++count;
        }
    }
    return count > 0 ? (sum / static_cast<double>(count)) : 0.0;
}

double MeanAbsChannelDiff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return 255.0;
    double sum = 0.0;
    for (size_t i = 0; i < a.size(); ++i) {
        sum += std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
    }
    return sum / static_cast<double>(a.size());
}

uint64_t CountNonZeroAlphaPixels(const std::vector<uint8_t>& bgra) {
    uint64_t count = 0;
    for (size_t i = 3; i < bgra.size(); i += 4) {
        if (bgra[i] > 0u) ++count;
    }
    return count;
}

// ---------------------------------------------------------------------------
// 1. Canvas Layout & Non-Destructive Crop Tests
// ---------------------------------------------------------------------------
void TestCanvasAspectPresetsAndCodecPolicy() {
    ++g_testCases;
    const std::array<CanvasAspectPreset, 9> presets = {
        CanvasAspectPreset::Adaptive,
        CanvasAspectPreset::Ratio16x9,
        CanvasAspectPreset::Ratio9x16,
        CanvasAspectPreset::Ratio4x3,
        CanvasAspectPreset::Ratio3x4,
        CanvasAspectPreset::Ratio1x1,
        CanvasAspectPreset::Ratio239x100,
        CanvasAspectPreset::Ratio100x239,
        CanvasAspectPreset::Custom
    };

    for (CanvasAspectPreset p : presets) {
        CanvasAspectPreset parsed = CanvasAspectPreset::Adaptive;
        EXPECT_TRUE(ParseCanvasAspectPreset(ToString(p), parsed));
        EXPECT_EQ(parsed, p);
    }
    CanvasAspectPreset badPreset = CanvasAspectPreset::Adaptive;
    EXPECT_FALSE(ParseCanvasAspectPreset("21:9_unknown", badPreset));

    CropScope scope = CropScope::SourceWide;
    EXPECT_TRUE(ParseCropScope("source", scope) && scope == CropScope::SourceWide);
    EXPECT_TRUE(ParseCropScope("clip", scope) && scope == CropScope::ClipOverride);
    EXPECT_FALSE(ParseCropScope("invalid_scope", scope));

    // Even alignment checks
    EXPECT_EQ(AlignEvenFloor(1921u), 1920u);
    EXPECT_EQ(AlignEvenFloor(1u), 2u);
    EXPECT_EQ(AlignEvenNearest(1080.9), 1080u);
    EXPECT_EQ(AlignEvenNearest(1081.1), 1082u);

    // Resolve all fixed ratios on 1920x1080 landscape source
    for (CanvasAspectPreset p : {
             CanvasAspectPreset::Ratio16x9,
             CanvasAspectPreset::Ratio9x16,
             CanvasAspectPreset::Ratio4x3,
             CanvasAspectPreset::Ratio3x4,
             CanvasAspectPreset::Ratio1x1,
             CanvasAspectPreset::Ratio239x100,
             CanvasAspectPreset::Ratio100x239}) {
        CanvasLayoutConfig cfg{};
        cfg.aspectPreset = p;
        auto res = ResolveCanvasDimensions(1920u, 1080u, cfg, VideoCodec::H264);
        EXPECT_TRUE(res.Ok());
        EXPECT_EQ(res.value.width % 2u, 0u);
        EXPECT_EQ(res.value.height % 2u, 0u);
        EXPECT_NEAR(res.value.effectiveAspect, GetPresetAspectRatio(p), 0.015);
    }

    // Adaptive portrait source stays portrait
    {
        CanvasLayoutConfig cfg{};
        cfg.aspectPreset = CanvasAspectPreset::Adaptive;
        auto res = ResolveCanvasDimensions(1081u, 1921u, cfg, VideoCodec::H264);
        EXPECT_TRUE(res.Ok());
        EXPECT_EQ(res.value.width % 2u, 0u);
        EXPECT_EQ(res.value.height % 2u, 0u);
        EXPECT_TRUE(res.value.height > res.value.width);
    }

    // Custom explicit pixels vs custom ratio
    {
        CanvasLayoutConfig cfg{};
        cfg.aspectPreset = CanvasAspectPreset::Custom;
        cfg.customWidth = 1351u;
        cfg.customHeight = 1081u;
        auto res = ResolveCanvasDimensions(1920u, 1080u, cfg, VideoCodec::H264);
        EXPECT_TRUE(res.Ok());
        EXPECT_EQ(res.value.width, 1352u);
        EXPECT_EQ(res.value.height, 1082u);

        CanvasLayoutConfig ratioCfg{};
        ratioCfg.aspectPreset = CanvasAspectPreset::Custom;
        ratioCfg.customAspectWidth = 21.0;
        ratioCfg.customAspectHeight = 9.0;
        auto resRatio = ResolveCanvasDimensions(1920u, 1080u, ratioCfg, VideoCodec::H264);
        EXPECT_TRUE(resRatio.Ok());
        EXPECT_NEAR(resRatio.value.effectiveAspect, 21.0 / 9.0, 0.01);
    }

    // High-DPI 4K + padding exceeds 4096 -> H.264 clamps proportionally, HEVC preserves ultra-high pixels
    {
        CanvasLayoutConfig cfg{};
        cfg.aspectPreset = CanvasAspectPreset::Ratio16x9;
        cfg.paddingRatio = 0.08; // 3840 / 0.84 = 4572 x 2572
        auto h264Res = ResolveCanvasDimensions(3840u, 2160u, cfg, VideoCodec::H264);
        auto hevcRes = ResolveCanvasDimensions(3840u, 2160u, cfg, VideoCodec::Hevc);
        EXPECT_TRUE(h264Res.Ok());
        EXPECT_TRUE(hevcRes.Ok());

        EXPECT_TRUE(h264Res.value.clampedForCodec);
        EXPECT_TRUE(h264Res.value.width <= kH264MaxCanvasEdgePx);
        EXPECT_TRUE(h264Res.value.height <= kH264MaxCanvasEdgePx);
        EXPECT_EQ(h264Res.value.width, 4096u);
        EXPECT_EQ(h264Res.value.height, 2304u);
        EXPECT_NEAR(h264Res.value.effectiveAspect, 16.0 / 9.0, 0.005);

        EXPECT_FALSE(hevcRes.value.clampedForCodec);
        EXPECT_TRUE(hevcRes.value.width > kH264MaxCanvasEdgePx);
        EXPECT_EQ(hevcRes.value.width % 2u, 0u);
        EXPECT_EQ(hevcRes.value.height % 2u, 0u);
        EXPECT_NEAR(hevcRes.value.effectiveAspect, 16.0 / 9.0, 0.005);
    }

    // Vertical 9:16 > 4096 tall edge also clamps cleanly for H.264
    {
        auto pH264 = ApplyCodecDimensionPolicy(2880u, 5120u, VideoCodec::H264);
        EXPECT_TRUE(pH264.clampedForCodec);
        EXPECT_EQ(pH264.height, 4096u);
        EXPECT_EQ(pH264.width, 2304u);

        auto pHevc = ApplyCodecDimensionPolicy(2880u, 5120u, VideoCodec::Hevc);
        EXPECT_FALSE(pHevc.clampedForCodec);
        EXPECT_EQ(pHevc.width, 2880u);
        EXPECT_EQ(pHevc.height, 5120u);
    }
}

void TestNonDestructiveCropMappingAndDragTools() {
    ++g_testCases;
    // Validation edge cases
    EXPECT_TRUE(ValidateCropRect(NormalizedRect2D{0.1, 0.1, 0.8, 0.8}).Ok());
    EXPECT_FALSE(ValidateCropRect(NormalizedRect2D{-0.1, 0.0, 0.5, 0.5}).Ok());
    EXPECT_FALSE(ValidateCropRect(NormalizedRect2D{0.7, 0.0, 0.5, 0.5}).Ok());
    EXPECT_FALSE(ValidateCropRect(NormalizedRect2D{0.2, 0.2, 0.01, 0.5}).Ok());
    EXPECT_TRUE(IsIdentityCrop(NormalizedRect2D{0.0, 0.0, 1.0, 1.0}));
    EXPECT_FALSE(IsIdentityCrop(NormalizedRect2D{0.1, 0.0, 0.9, 1.0}));

    // Source <-> Canvas mapping round-trip & resolution switch invariance
    const NormalizedRect2D crop{0.15, 0.10, 0.65, 0.70};
    const NormalizedRect2D container{0.08, 0.08, 0.84, 0.84};
    const NormalizedRect2D vp1080 = ComputeFittedContentViewportNorm(1920u, 1080u, 2560u, 1440u, crop, container);
    const NormalizedRect2D vp4k = ComputeFittedContentViewportNorm(3840u, 2160u, 2560u, 1440u, crop, container);

    // Switching output resolution at same aspect preserves normalized framing identically
    EXPECT_NEAR(vp1080.left, vp4k.left, 1e-9);
    EXPECT_NEAR(vp1080.top, vp4k.top, 1e-9);
    EXPECT_NEAR(vp1080.width, vp4k.width, 1e-9);
    EXPECT_NEAR(vp1080.height, vp4k.height, 1e-9);

    const NormalizedPoint2D srcPt{0.42, 0.55};
    const auto toCanvas = MapSourceNormalizedToCanvasNormalized(srcPt, crop, vp1080);
    EXPECT_TRUE(toCanvas.insideBounds);
    const auto backToSrc = MapCanvasNormalizedToSourceNormalized(toCanvas.point, crop, vp1080);
    EXPECT_TRUE(backToSrc.insideBounds);
    EXPECT_NEAR(backToSrc.point.x, srcPt.x, 1e-9);
    EXPECT_NEAR(backToSrc.point.y, srcPt.y, 1e-9);

    // Pixel mapping -> back to source normalized coordinate (for privacy mask / effect binding)
    const PixelPoint2D px4k = MapSourceNormalizedToCanvasPixel(srcPt, crop, vp4k, 3840u, 2160u);
    const auto fromPx4k = MapCanvasPixelToSourceNormalized(px4k, crop, vp4k, 3840u, 2160u);
    EXPECT_TRUE(fromPx4k.insideBounds);
    EXPECT_NEAR(fromPx4k.point.x, srcPt.x, 1e-9);
    EXPECT_NEAR(fromPx4k.point.y, srcPt.y, 1e-9);

    // Rect mapping round-trip
    const NormalizedRect2D blurSrc{0.25, 0.30, 0.20, 0.15};
    const NormalizedRect2D blurCanvas = MapSourceRectToCanvasRect(blurSrc, crop, vp1080);
    const NormalizedRect2D blurBack = MapCanvasRectToSourceRect(blurCanvas, crop, vp1080);
    EXPECT_NEAR(blurBack.left, blurSrc.left, 1e-9);
    EXPECT_NEAR(blurBack.top, blurSrc.top, 1e-9);
    EXPECT_NEAR(blurBack.width, blurSrc.width, 1e-9);
    EXPECT_NEAR(blurBack.height, blurSrc.height, 1e-9);

    // Drag crop handles: boundary clamp, min size, interior move, locked 1:1 corner drag
    const NormalizedRect2D start{0.20, 0.20, 0.50, 0.50};
    const auto movedOut = DragCropRect(start, CropDragHandle::Move, 0.80, -0.90);
    EXPECT_NEAR(movedOut.left, 0.50, 1e-9);
    EXPECT_NEAR(movedOut.top, 0.0, 1e-9);
    EXPECT_NEAR(movedOut.width, 0.50, 1e-9);
    EXPECT_NEAR(movedOut.height, 0.50, 1e-9);

    const auto crushed = DragCropRect(start, CropDragHandle::Left, 0.90, 0.0, 0.10, 0.10);
    EXPECT_NEAR(crushed.width, 0.10, 1e-9);
    EXPECT_NEAR(crushed.Right(), start.Right(), 1e-9);

    const auto lockedSquare = DragCropRect(
        NormalizedRect2D{0.25, 0.25, 0.30, 0.30},
        CropDragHandle::BottomRight,
        0.15,
        0.02,
        0.05,
        0.05,
        1.0, // 1:1 in 1920x1080 pixel space
        1920u,
        1080u);
    const double pxAspect = (lockedSquare.width * 1920.0) / (lockedSquare.height * 1080.0);
    EXPECT_NEAR(pxAspect, 1.0, 1e-3);
    EXPECT_TRUE(ValidateCropRect(lockedSquare).Ok());

    // Rule-of-thirds guides
    const auto guides = ComputeRuleOfThirdsGuides(NormalizedRect2D{0.10, 0.20, 0.60, 0.30});
    EXPECT_NEAR(guides.verticalX[0], 0.30, 1e-9);
    EXPECT_NEAR(guides.verticalX[1], 0.50, 1e-9);
    EXPECT_NEAR(guides.horizontalY[0], 0.30, 1e-9);
    EXPECT_NEAR(guides.horizontalY[1], 0.40, 1e-9);
}

// ---------------------------------------------------------------------------
// 2. Canvas Background, Dynamic Shaders, Wallpapers & Card Layout Tests
// ---------------------------------------------------------------------------
class MockWindowsWallpaperProvider final : public IWindowsWallpaperProvider {
public:
    std::string currentDesktop;
    std::vector<std::string> themePaths;
    std::set<std::string> existingFiles;

    std::string QueryCurrentDesktopWallpaperUtf8() const override { return currentDesktop; }
    std::vector<std::string> EnumerateSystemThemeWallpapersUtf8() const override { return themePaths; }
    bool FileExists(const std::string& pathUtf8) const override { return existingFiles.count(pathUtf8) > 0; }
};

void TestCanvasBackgroundPatternsDynamicGpuAndCardLayout() {
    ++g_testCases;
    constexpr uint32_t W = 96u;
    constexpr uint32_t H = 64u;

    // CPU reference determinism & distinctness for all 5 geometric patterns
    std::vector<std::vector<uint8_t>> patternRenders;
    const std::array<BackgroundPatternType, 5> patterns = {
        BackgroundPatternType::LightGrid,
        BackgroundPatternType::DarkGrid,
        BackgroundPatternType::LightDots,
        BackgroundPatternType::DarkDots,
        BackgroundPatternType::IsometricGrid
    };
    for (BackgroundPatternType pt : patterns) {
        CanvasBackgroundConfig cfg{};
        cfg.kind = BackgroundKind::Pattern;
        cfg.pattern.type = pt;
        cfg.pattern.density = 1.25f;
        cfg.pattern.opacity = 0.75f;

        std::vector<uint8_t> r1, r2;
        EXPECT_TRUE(RenderBackgroundCpu(W, H, cfg, 0.0, r1).Ok());
        EXPECT_TRUE(RenderBackgroundCpu(W, H, cfg, 0.0, r2).Ok());
        EXPECT_EQ(r1, r2); // Bit-exact deterministic
        patternRenders.push_back(std::move(r1));
    }
    // Every pair of patterns produces distinct visual output
    for (size_t i = 0; i < patternRenders.size(); ++i) {
        for (size_t j = i + 1; j < patternRenders.size(); ++j) {
            EXPECT_TRUE(MeanAbsChannelDiff(patternRenders[i], patternRenders[j]) > 0.25);
        }
    }

    // Opacity=0 yields flat base color, higher opacity increases contrast
    {
        CanvasBackgroundConfig zeroOp{};
        zeroOp.kind = BackgroundKind::Pattern;
        zeroOp.pattern.type = BackgroundPatternType::DarkGrid;
        zeroOp.pattern.opacity = 0.0f;
        CanvasBackgroundConfig highOp = zeroOp;
        highOp.pattern.opacity = 0.9f;
        std::vector<uint8_t> b0, b1;
        EXPECT_TRUE(RenderBackgroundCpu(W, H, zeroOp, 0.0, b0).Ok());
        EXPECT_TRUE(RenderBackgroundCpu(W, H, highOp, 0.0, b1).Ok());
        EXPECT_TRUE(MeanAbsChannelDiff(b0, b1) > 1.0);
    }

    // 3 Dynamic backgrounds: deterministic for same timeSec, animate across time
    const std::array<DynamicBackgroundType, 3> dynamics = {
        DynamicBackgroundType::FlowingGrid,
        DynamicBackgroundType::FlowingDots,
        DynamicBackgroundType::FluidGradient
    };
    for (DynamicBackgroundType dt : dynamics) {
        CanvasBackgroundConfig cfg{};
        cfg.kind = BackgroundKind::DynamicShader;
        cfg.dynamic.type = dt;
        cfg.dynamic.speed = 1.2f;
        cfg.dynamic.density = 1.1f;

        std::vector<uint8_t> t0a, t0b, t1;
        EXPECT_TRUE(RenderBackgroundCpu(W, H, cfg, 0.5, t0a).Ok());
        EXPECT_TRUE(RenderBackgroundCpu(W, H, cfg, 0.5, t0b).Ok());
        EXPECT_TRUE(RenderBackgroundCpu(W, H, cfg, 2.0, t1).Ok());
        EXPECT_EQ(t0a, t0b);
        EXPECT_TRUE(MeanAbsChannelDiff(t0a, t1) > 1.0);
    }

    // Real D3D11 WARP HLSL shader compilation & execution + CPU/GPU parity
    {
        CanvasBackgroundGpuRenderer gpu;
        const ErrorInfo initErr = gpu.Initialize(/*forceWarp=*/true);
        EXPECT_TRUE(initErr.Ok());
        EXPECT_TRUE(gpu.IsInitialized());

        // Pattern shader GPU determinism & parity with CPU reference
        for (BackgroundPatternType pt : patterns) {
            CanvasBackgroundConfig cfg{};
            cfg.kind = BackgroundKind::Pattern;
            cfg.pattern.type = pt;
            cfg.pattern.density = 1.2f;
            cfg.pattern.opacity = 0.7f;
            std::vector<uint8_t> gpu1, gpu2, cpu;
            EXPECT_TRUE(gpu.RenderBackgroundBgra(W, H, cfg, 0.0, gpu1).Ok());
            EXPECT_TRUE(gpu.RenderBackgroundBgra(W, H, cfg, 0.0, gpu2).Ok());
            EXPECT_TRUE(RenderBackgroundCpu(W, H, cfg, 0.0, cpu).Ok());
            EXPECT_EQ(gpu1, gpu2);
            EXPECT_TRUE(MeanAbsChannelDiff(gpu1, cpu) < 2.0);
        }

        // Dynamic shader GPU determinism, time evolution & CPU parity
        for (DynamicBackgroundType dt : dynamics) {
            CanvasBackgroundConfig cfg{};
            cfg.kind = BackgroundKind::DynamicShader;
            cfg.dynamic.type = dt;
            cfg.dynamic.speed = 1.0f;
            cfg.dynamic.density = 1.0f;
            std::vector<uint8_t> gpuT1a, gpuT1b, gpuT2, cpuT1;
            EXPECT_TRUE(gpu.RenderBackgroundBgra(W, H, cfg, 1.25, gpuT1a).Ok());
            EXPECT_TRUE(gpu.RenderBackgroundBgra(W, H, cfg, 1.25, gpuT1b).Ok());
            EXPECT_TRUE(gpu.RenderBackgroundBgra(W, H, cfg, 3.00, gpuT2).Ok());
            EXPECT_TRUE(RenderBackgroundCpu(W, H, cfg, 1.25, cpuT1).Ok());
            EXPECT_EQ(gpuT1a, gpuT1b);
            EXPECT_TRUE(MeanAbsChannelDiff(gpuT1a, gpuT2) > 1.0);
            EXPECT_TRUE(MeanAbsChannelDiff(gpuT1a, cpuT1) < 2.5);
        }
    }

    // Loop video wallpaper time mapping
    {
        MediaWallpaperConfig media{};
        media.loopEnabled = true;
        media.timeOffsetSec = 2.0;
        media.playbackRate = 1.5;
        EXPECT_NEAR(EvaluateLoopWallpaperTimeSec(6.0, 5.0, media), 1.0, 1e-6); // (2 + 9) % 5 = 1
        media.loopEnabled = false;
        EXPECT_NEAR(EvaluateLoopWallpaperTimeSec(6.0, 5.0, media), 5.0, 1e-6);
    }

    // Mocked Windows wallpaper discovery (read-only reference, deduplication, missing filter)
    {
        MockWindowsWallpaperProvider mock;
        mock.currentDesktop = "X:/MockWin/Web/Wallpaper/ThemeA/img0.jpg";
        mock.themePaths = {
            "X:/MockWin/Web/Wallpaper/ThemeA/img0.jpg", // duplicate of desktop
            "X:/MockWin/Web/Wallpaper/ThemeA/img1.png",
            "X:/MockWin/Web/Wallpaper/ThemeB/missing.jpg"
        };
        mock.existingFiles.insert("X:/MockWin/Web/Wallpaper/ThemeA/img0.jpg");
        mock.existingFiles.insert("X:/MockWin/Web/Wallpaper/ThemeA/img1.png");

        const auto discovered = DiscoverWindowsWallpapers(mock);
        EXPECT_EQ(discovered.size(), 2u);
        EXPECT_TRUE(discovered[0].isCurrentDesktop);
        EXPECT_EQ(discovered[0].sourceKind, WallpaperSourceKind::CurrentDesktop);
        EXPECT_EQ(discovered[0].displayName, "img0");
        EXPECT_FALSE(discovered[1].isCurrentDesktop);
        EXPECT_EQ(discovered[1].sourceKind, WallpaperSourceKind::SystemThemeDir);
        EXPECT_EQ(discovered[1].displayName, "img1");
    }

    // Card layout pure geometry
    {
        CardLayoutSettings card{};
        card.paddingRatio = 0.10;
        card.scale = 1.0;
        card.cornerRadiusPx = 999.0; // Should clamp to min(w,h)/2 during evaluation, fail validation
        EXPECT_FALSE(ValidateCardLayoutSettings(card).Ok());

        card.cornerRadiusPx = 24.0;
        card.borderWidthPx = 2.0;
        card.shadowIntensity = 0.8;
        card.shadowBlurRadiusPx = 40.0;
        card.backgroundBlurRadiusPx = 18.0;
        EXPECT_TRUE(ValidateCardLayoutSettings(card).Ok());

        const auto geom = EvaluateCardLayout(1920u, 1080u, 16.0 / 9.0, card);
        EXPECT_NEAR(geom.outerPaddedAreaPx.left, 108.0, 1e-6);
        EXPECT_NEAR(geom.outerPaddedAreaPx.height, 864.0, 1e-6);
        EXPECT_NEAR(geom.cardRectPx.width / geom.cardRectPx.height, 16.0 / 9.0, 1e-6);
        EXPECT_NEAR(geom.effectiveCornerRadiusPx, 24.0, 1e-6);
        EXPECT_TRUE(geom.effectiveShadowAlpha > 0.4);
        EXPECT_NEAR(geom.effectiveBackgroundBlurPx, 18.0, 1e-6);
    }
}

// ---------------------------------------------------------------------------
// 3. Vector Mockup Frame Tests
// ---------------------------------------------------------------------------
void TestVectorMockupFramesAndD2DRendering() {
    ++g_testCases;
    const PixelRect2D contentPx{160.0, 120.0, 640.0, 360.0};
    constexpr uint32_t CW = 960u;
    constexpr uint32_t CH = 600u;

    // Enum round-trip
    for (MockupPreset p : {
             MockupPreset::None,
             MockupPreset::DesktopWindowLight,
             MockupPreset::DesktopWindowDark,
             MockupPreset::BrowserLight,
             MockupPreset::BrowserDark,
             MockupPreset::PhoneAuto,
             MockupPreset::TabletAuto}) {
        MockupPreset parsed = MockupPreset::None;
        EXPECT_TRUE(ParseMockupPreset(ToString(p), parsed));
        EXPECT_EQ(parsed, p);
    }

    // Desktop light & dark window chrome geometry + injectable title
    {
        MockupSettings light{};
        light.preset = MockupPreset::DesktopWindowLight;
        light.windowTitle = "Studio Workspace";
        const auto layoutLight = EvaluateMockupLayout(contentPx, CW, CH, light);
        EXPECT_TRUE(layoutLight.outerFrameRectPx.top < contentPx.top);
        EXPECT_TRUE(layoutLight.titleBarRectPx.height > 10.0);
        EXPECT_EQ(layoutLight.vectorScene.textSlots.size(), 1u);
        EXPECT_EQ(layoutLight.vectorScene.textSlots[0].role, "window_title");
        EXPECT_EQ(layoutLight.vectorScene.textSlots[0].textUtf8, "Studio Workspace");

        MockupSettings dark = light;
        dark.preset = MockupPreset::DesktopWindowDark;
        const auto layoutDark = EvaluateMockupLayout(contentPx, CW, CH, dark);

        std::vector<uint8_t> bufLight, bufDark;
        EXPECT_TRUE(RenderMockupFrameD2D(CW, CH, layoutLight, bufLight, true).Ok());
        EXPECT_TRUE(RenderMockupFrameD2D(CW, CH, layoutDark, bufDark, true).Ok());
        EXPECT_TRUE(CountNonZeroAlphaPixels(bufLight) > 1000u);
        EXPECT_TRUE(CountNonZeroAlphaPixels(bufDark) > 1000u);

        // Light window title bar must be brighter than dark window title bar
        const uint32_t tbY0 = static_cast<uint32_t>(std::max(0.0, layoutLight.titleBarRectPx.top + 4.0));
        const uint32_t tbY1 = static_cast<uint32_t>(layoutLight.titleBarRectPx.Bottom() - 2.0);
        const double lumaLight = MeanBgraLuma(bufLight, CW, CH, 200u, tbY0, 500u, tbY1);
        const double lumaDark = MeanBgraLuma(bufDark, CW, CH, 200u, tbY0, 500u, tbY1);
        EXPECT_TRUE(lumaLight > lumaDark + 80.0);
    }

    // Browser frame with injectable title & address bar text (verify text changes rendered pixels)
    {
        MockupSettings b1{};
        b1.preset = MockupPreset::BrowserLight;
        b1.windowTitle = "Docs";
        b1.addressBarText = "https://demo.local/alpha";
        MockupSettings b2 = b1;
        b2.addressBarText = "https://demo.local/completely-different-endpoint";

        const auto l1 = EvaluateMockupLayout(contentPx, CW, CH, b1);
        const auto l2 = EvaluateMockupLayout(contentPx, CW, CH, b2);
        EXPECT_EQ(l1.vectorScene.textSlots.size(), 2u);
        EXPECT_EQ(l1.vectorScene.textSlots[1].role, "address_bar");
        EXPECT_TRUE(l1.addressBarRectPx.width > 100.0);

        std::vector<uint8_t> p1, p2;
        EXPECT_TRUE(RenderMockupFrameD2D(CW, CH, l1, p1, true).Ok());
        EXPECT_TRUE(RenderMockupFrameD2D(CW, CH, l2, p2, true).Ok());
        EXPECT_TRUE(MeanAbsChannelDiff(p1, p2) > 0.02);
    }

    // Phone & Tablet adaptive portrait / landscape orientation
    {
        MockupSettings phone{};
        phone.preset = MockupPreset::PhoneAuto;
        const auto portraitPhone = EvaluateMockupLayout(PixelRect2D{200.0, 60.0, 270.0, 480.0}, CW, CH, phone);
        const auto landscapePhone = EvaluateMockupLayout(PixelRect2D{120.0, 120.0, 480.0, 270.0}, CW, CH, phone);
        EXPECT_EQ(portraitPhone.resolvedOrientation, MockupOrientation::Portrait);
        EXPECT_EQ(landscapePhone.resolvedOrientation, MockupOrientation::Landscape);

        phone.orientationMode = MockupOrientationMode::Portrait;
        const auto forcedPortrait = EvaluateMockupLayout(PixelRect2D{120.0, 120.0, 480.0, 270.0}, CW, CH, phone);
        EXPECT_EQ(forcedPortrait.resolvedOrientation, MockupOrientation::Portrait);

        MockupSettings tablet{};
        tablet.preset = MockupPreset::TabletAuto;
        const auto tabLayout = EvaluateMockupLayout(contentPx, CW, CH, tablet);
        EXPECT_EQ(tabLayout.resolvedOrientation, MockupOrientation::Landscape);
        EXPECT_TRUE(tabLayout.outerFrameRectPx.width > contentPx.width);
    }

    // Normalized quad & 3D perspective projection hook
    {
        MockupSettings mk{};
        mk.preset = MockupPreset::DesktopWindowDark;
        const auto layout = EvaluateMockupLayout(contentPx, CW, CH, mk);

        // Identity homography preserves corners
        const std::array<double, 9> idH = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        const auto qId = TransformQuadHomography(layout.outerQuadNorm, idH);
        for (size_t i = 0; i < 4; ++i) {
            EXPECT_NEAR(qId.corners[i].x, layout.outerQuadNorm.corners[i].x, 1e-9);
            EXPECT_NEAR(qId.corners[i].y, layout.outerQuadNorm.corners[i].y, 1e-9);
        }

        // Zero 3D rotation preserves corners; yaw produces perspective foreshortening
        const auto q0 = ProjectNormalizedQuad3D(layout.outerQuadNorm, 0.0, 0.0, 0.0, 2.5);
        EXPECT_NEAR(q0.corners[0].x, layout.outerQuadNorm.corners[0].x, 1e-9);
        const auto qYaw = ProjectNormalizedQuad3D(layout.outerQuadNorm, 0.0, 18.0, 0.0, 2.5);
        const double leftEdgeH = qYaw.corners[3].y - qYaw.corners[0].y;
        const double rightEdgeH = qYaw.corners[2].y - qYaw.corners[1].y;
        EXPECT_TRUE(std::abs(leftEdgeH - rightEdgeH) > 1e-3);
    }
}

// ---------------------------------------------------------------------------
// 4. Camera Post Geometry, Avoidance, Sync Anchors & Beauty Tests
// ---------------------------------------------------------------------------
void TestCameraPostGeometryAvoidanceSyncAndBeauty() {
    ++g_testCases;
    constexpr uint32_t CW = 1920u;
    constexpr uint32_t CH = 1080u;

    // Shape enum round-trips
    for (CameraShapePreset s : {
             CameraShapePreset::RoundedSquare,
             CameraShapePreset::Landscape,
             CameraShapePreset::Portrait,
             CameraShapePreset::Original,
             CameraShapePreset::Circle,
             CameraShapePreset::FullScreen}) {
        CameraShapePreset parsed = CameraShapePreset::Circle;
        EXPECT_TRUE(ParseCameraShapePreset(ToString(s), parsed));
        EXPECT_EQ(parsed, s);
    }

    // Continuous interpolation FullScreen <-> Bottom-Right Circle PiP
    {
        CameraPostLayout full{};
        full.shape = CameraShapePreset::FullScreen;

        CameraPostLayout pip{};
        pip.shape = CameraShapePreset::Circle;
        pip.centerX = 0.88;
        pip.centerY = 0.82;
        pip.sizeRatio = 0.24;

        const auto gFull = EvaluateCameraGeometry(full, CW, CH, 1920u, 1080u);
        const auto gPip = EvaluateCameraGeometry(pip, CW, CH, 1920u, 1080u);
        EXPECT_NEAR(gFull.rectNorm.width, 1.0, 1e-9);
        EXPECT_NEAR(gFull.effectiveCornerRadiusRatio, 0.0, 1e-9);
        EXPECT_NEAR(gPip.effectiveCornerRadiusRatio, 0.5, 1e-9);

        double prevW = gFull.rectNorm.width;
        double prevR = gFull.effectiveCornerRadiusRatio;
        for (int step = 1; step <= 4; ++step) {
            const double t = static_cast<double>(step) / 4.0;
            const auto gi = InterpolateCameraGeometry(gFull, gPip, t, CW, CH);
            EXPECT_TRUE(gi.rectNorm.width < prevW);
            EXPECT_TRUE(gi.effectiveCornerRadiusRatio > prevR);
            prevW = gi.rectNorm.width;
            prevR = gi.effectiveCornerRadiusRatio;
        }
        const auto gEnd = InterpolateCameraGeometry(gFull, gPip, 1.0, CW, CH);
        EXPECT_NEAR(gEnd.rectNorm.left, gPip.rectNorm.left, 1e-9);
        EXPECT_NEAR(gEnd.effectiveCornerRadiusRatio, 0.5, 1e-9);
    }

    // Arbitrary drag & resize boundary constraints
    {
        CameraPostLayout cam{};
        cam.shape = CameraShapePreset::RoundedSquare;
        cam.sizeRatio = 0.25;
        cam.centerX = 0.5;
        cam.centerY = 0.5;
        const auto dragged = DragCameraLayout(cam, 5.0, 5.0, CW, CH, 1920u, 1080u, 0.03);
        const auto geom = EvaluateCameraGeometry(dragged, CW, CH, 1920u, 1080u, 0.03);
        EXPECT_TRUE(geom.rectNorm.Right() <= 1.0 - 0.03 + 1e-6);
        EXPECT_TRUE(geom.rectNorm.Bottom() <= 1.0 - 0.03 + 1e-6);
        EXPECT_TRUE(geom.rectNorm.left >= 0.03 - 1e-6);
        EXPECT_TRUE(geom.rectNorm.top >= 0.03 - 1e-6);
    }

    // In-mask pan & zoom framing never exposes out-of-bounds UVs
    {
        CameraMaskFraming framing{};
        framing.zoom = 2.0;
        framing.panX = 1.0;
        framing.panY = -1.0;
        const auto uv = ComputeCameraSourceUvRect(16.0 / 9.0, 1.0, framing);
        EXPECT_TRUE(uv.left >= 0.0 && uv.top >= 0.0);
        EXPECT_TRUE(uv.Right() <= 1.0 + 1e-9 && uv.Bottom() <= 1.0 + 1e-9);
        EXPECT_NEAR(uv.Right(), 1.0, 1e-9);
        EXPECT_NEAR(uv.top, 0.0, 1e-9);

        const auto pNorm = MapMaskPointToCameraSourceUv(NormalizedPoint2D{0.0, 0.5}, uv, /*mirror=*/true);
        EXPECT_NEAR(pNorm.x, uv.Right(), 1e-9);
    }

    // Auto-shrink & focus avoidance during screen zoom
    {
        CameraPostLayout cam{};
        cam.shape = CameraShapePreset::Circle;
        cam.centerX = 0.85;
        cam.centerY = 0.80;
        cam.sizeRatio = 0.28;
        cam.avoidance.enabled = true;
        cam.avoidance.zoomThreshold = 1.15;
        cam.avoidance.maxZoomForFullShrink = 2.5;
        cam.avoidance.minShrinkScale = 0.60;

        // Below threshold -> untouched
        ScreenFocusRegion noZoom{1.05, 0.85, 0.80, 0.20};
        const auto r0 = ApplyCameraZoomAvoidance(cam, CW, CH, 1920u, 1080u, noZoom);
        EXPECT_FALSE(r0.wasAvoided);
        EXPECT_NEAR(r0.shrinkFactor, 1.0, 1e-9);

        // Strong zoom overlapping camera -> shrinks and pushes away reducing overlap
        ScreenFocusRegion strongZoom{2.6, 0.85, 0.80, 0.25};
        const auto r1 = ApplyCameraZoomAvoidance(cam, CW, CH, 1920u, 1080u, strongZoom);
        EXPECT_TRUE(r1.wasAvoided);
        EXPECT_NEAR(r1.shrinkFactor, 0.60, 1e-6);
        EXPECT_TRUE(r1.adjustedLayout.sizeRatio < cam.sizeRatio);
        EXPECT_TRUE(r1.overlapBefore > 0.5);
        EXPECT_TRUE(r1.overlapAfter < r1.overlapBefore);
        EXPECT_TRUE(r1.adjustedGeometry.rectNorm.left >= cam.avoidance.safeMarginNorm - 1e-6);
    }

    // Multi-anchor ±10s audio/video sync curve
    {
        CameraSyncOffsetCurve curve{};
        EXPECT_NEAR(EvaluateCameraSyncOffsetSec(curve, 5.0), 0.0, 1e-9);
        EXPECT_TRUE(UpsertCameraSyncAnchor(curve, CameraSyncAnchor{10.0, 0.50}).Ok());
        EXPECT_TRUE(UpsertCameraSyncAnchor(curve, CameraSyncAnchor{2.0, -0.30}).Ok());
        EXPECT_FALSE(UpsertCameraSyncAnchor(curve, CameraSyncAnchor{5.0, 10.5}).Ok());
        EXPECT_FALSE(UpsertCameraSyncAnchor(curve, CameraSyncAnchor{5.0, -10.5}).Ok());
        EXPECT_FALSE(UpsertCameraSyncAnchor(curve, CameraSyncAnchor{-1.0, 0.0}).Ok());
        EXPECT_TRUE(ValidateCameraSyncCurve(curve).Ok());

        EXPECT_NEAR(EvaluateCameraSyncOffsetSec(curve, 0.0), -0.30, 1e-9);
        EXPECT_NEAR(EvaluateCameraSyncOffsetSec(curve, 6.0), 0.10, 1e-9);
        EXPECT_NEAR(EvaluateCameraSyncOffsetSec(curve, 20.0), 0.50, 1e-9);
        EXPECT_NEAR(MapTimelineToCameraSourceSec(curve, 6.0), 6.10, 1e-9);
        EXPECT_NEAR(MapTimelineToCameraSourceSec(curve, 0.1), 0.0, 1e-9); // Clamped >= 0
    }

    // Lightweight beauty filter: CPU reference + D3D11 WARP HLSL execution
    {
        constexpr uint32_t BW = 48u;
        constexpr uint32_t BH = 48u;
        std::vector<uint8_t> synth(static_cast<size_t>(BW) * BH * 4u, 255u);
        // Left half: warm skin tone with deterministic ±10 checkerboard noise;
        // Right half (x >= 24): dark high-contrast edge (hair/eyewear) to verify edge preservation.
        for (uint32_t y = 0; y < BH; ++y) {
            for (uint32_t x = 0; x < BW; ++x) {
                uint8_t* p = synth.data() + (static_cast<size_t>(y) * BW + x) * 4u;
                if (x < 24u) {
                    const int delta = ((x + y) % 2u == 0u) ? 10 : -10;
                    p[0] = static_cast<uint8_t>(118 + delta); // B
                    p[1] = static_cast<uint8_t>(152 + delta); // G
                    p[2] = static_cast<uint8_t>(198 + delta); // R (warm skin tone)
                    p[3] = 255u;
                } else {
                    p[0] = 24u; p[1] = 26u; p[2] = 30u; p[3] = 255u;
                }
            }
        }

        // Disabled -> exact pass-through
        CameraBeautySettings off{};
        off.enabled = false;
        std::vector<uint8_t> cpuOff;
        EXPECT_TRUE(ApplyCameraBeautyCpu(synth.data(), BW, BH, off, cpuOff).Ok());
        EXPECT_EQ(cpuOff, synth);

        // Enabled smoothing + brightening
        CameraBeautySettings on{};
        on.enabled = true;
        on.smoothStrength = 0.80f;
        on.brightenStrength = 0.0f;
        std::vector<uint8_t> cpuSmooth, cpuSmooth2;
        EXPECT_TRUE(ApplyCameraBeautyCpu(synth.data(), BW, BH, on, cpuSmooth).Ok());
        EXPECT_TRUE(ApplyCameraBeautyCpu(synth.data(), BW, BH, on, cpuSmooth2).Ok());
        EXPECT_EQ(cpuSmooth, cpuSmooth2); // Deterministic

        auto skinNoiseAmplitude = [&](const std::vector<uint8_t>& buf) {
            double diffSum = 0.0;
            uint64_t n = 0;
            for (uint32_t y = 4; y < BH - 4; ++y) {
                for (uint32_t x = 4; x < 18; ++x) {
                    const uint8_t* a = buf.data() + (static_cast<size_t>(y) * BW + x) * 4u;
                    const uint8_t* b = buf.data() + (static_cast<size_t>(y) * BW + (x + 1)) * 4u;
                    diffSum += std::abs(static_cast<int>(a[2]) - static_cast<int>(b[2]));
                    ++n;
                }
            }
            return diffSum / static_cast<double>(n);
        };

        const double rawNoise = skinNoiseAmplitude(synth);
        const double smoothedNoise = skinNoiseAmplitude(cpuSmooth);
        EXPECT_TRUE(smoothedNoise < rawNoise * 0.55); // Bilateral filter genuinely smooths skin texture noise

        // Edge contrast across x=23 -> x=24 must stay sharp (edge-preserving!)
        const uint8_t* edgeLeft = cpuSmooth.data() + (24u * BW + 23u) * 4u;
        const uint8_t* edgeRight = cpuSmooth.data() + (24u * BW + 24u) * 4u;
        EXPECT_TRUE((static_cast<int>(edgeLeft[2]) - static_cast<int>(edgeRight[2])) > 130);

        // Brighten lifts skin luminance monotonically
        CameraBeautySettings bright = on;
        bright.brightenStrength = 0.70f;
        std::vector<uint8_t> cpuBright;
        EXPECT_TRUE(ApplyCameraBeautyCpu(synth.data(), BW, BH, bright, cpuBright).Ok());
        const double lumaBase = MeanBgraLuma(cpuSmooth, BW, BH, 4u, 4u, 18u, BH - 4u);
        const double lumaBright = MeanBgraLuma(cpuBright, BW, BH, 4u, 4u, 18u, BH - 4u);
        EXPECT_TRUE(lumaBright > lumaBase + 3.0);

        // D3D11 WARP GPU beauty shader execution & CPU parity
        CameraBeautyGpuProcessor gpuBeauty;
        EXPECT_TRUE(gpuBeauty.Initialize(/*forceWarp=*/true).Ok());
        std::vector<uint8_t> gpuOff, gpuBright1, gpuBright2;
        EXPECT_TRUE(gpuBeauty.ProcessBgra(synth.data(), BW, BH, off, gpuOff).Ok());
        EXPECT_EQ(gpuOff, synth);
        EXPECT_TRUE(gpuBeauty.ProcessBgra(synth.data(), BW, BH, bright, gpuBright1).Ok());
        EXPECT_TRUE(gpuBeauty.ProcessBgra(synth.data(), BW, BH, bright, gpuBright2).Ok());
        EXPECT_EQ(gpuBright1, gpuBright2);
        EXPECT_TRUE(MeanAbsChannelDiff(gpuBright1, cpuBright) < 2.5);
    }
}

// ---------------------------------------------------------------------------
// 5. Scene Preset JSON Round-Trip, Isolated Storage & Cross-Cut Interpolation
// ---------------------------------------------------------------------------
void TestScenePresetSerializationStorageAndInterpolation() {
    ++g_testCases;

    // Build rich preset
    ScenePreset presetA{};
    presetA.id = "studio_dark_01";
    presetA.name = "Studio Dark Pro";
    presetA.isDefaultForNewRecordings = true;
    presetA.createdAtUtc = "2026-12-29T10:00:00Z";
    presetA.canvas.aspectPreset = CanvasAspectPreset::Ratio16x9;
    presetA.canvas.paddingRatio = 0.08;
    presetA.canvas.crop.scope = CropScope::ClipOverride;
    presetA.canvas.crop.sourceId = "src_main";
    presetA.canvas.crop.clipId = "clip_02";
    presetA.canvas.crop.rect = NormalizedRect2D{0.05, 0.05, 0.90, 0.85};
    presetA.background.kind = BackgroundKind::DynamicShader;
    presetA.background.dynamic.type = DynamicBackgroundType::FlowingGrid;
    presetA.background.dynamic.speed = 1.4f;
    presetA.card.cornerRadiusPx = 20.0;
    presetA.card.shadowIntensity = 0.65;
    presetA.card.backgroundBlurRadiusPx = 12.0;
    presetA.mockup.preset = MockupPreset::BrowserDark;
    presetA.mockup.windowTitle = "Preview";
    presetA.mockup.addressBarText = "https://studio.local";
    presetA.camera.shape = CameraShapePreset::FullScreen;
    presetA.camera.framing = CameraMaskFraming{1.35, -0.2, 0.1};
    EXPECT_TRUE(UpsertCameraSyncAnchor(presetA.camera.syncCurve, CameraSyncAnchor{0.0, -0.15}).Ok());
    EXPECT_TRUE(UpsertCameraSyncAnchor(presetA.camera.syncCurve, CameraSyncAnchor{30.0, 0.25}).Ok());
    presetA.beauty.enabled = false;
    presetA.beauty.smoothStrength = 0.0f;
    presetA.hasCursorStyle = true;
    presetA.cursorStyle.cursorScale = 1.5f;
    presetA.cursorStyle.clickEffect = ClickEffectStyle::DoubleRing;
    presetA.extensions["opening"] = JsonValue::MakeString("gather");
    presetA.extensions["audioDuckingDb"] = JsonValue::MakeNumber(-8.0);

    // Full JSON round-trip
    const auto ser = SerializeScenePreset(presetA, 2);
    EXPECT_TRUE(ser.Ok());
    const auto parsed = ParseScenePreset(ser.value);
    EXPECT_TRUE(parsed.Ok());
    EXPECT_EQ(parsed.value.id, presetA.id);
    EXPECT_EQ(parsed.value.name, presetA.name);
    EXPECT_EQ(parsed.value.isDefaultForNewRecordings, true);
    EXPECT_EQ(parsed.value.canvas.aspectPreset, CanvasAspectPreset::Ratio16x9);
    EXPECT_EQ(parsed.value.canvas.crop.scope, CropScope::ClipOverride);
    EXPECT_EQ(parsed.value.canvas.crop.clipId, "clip_02");
    EXPECT_NEAR(parsed.value.canvas.crop.rect.width, 0.90, 1e-9);
    EXPECT_EQ(parsed.value.background.kind, BackgroundKind::DynamicShader);
    EXPECT_EQ(parsed.value.background.dynamic.type, DynamicBackgroundType::FlowingGrid);
    EXPECT_EQ(parsed.value.mockup.preset, MockupPreset::BrowserDark);
    EXPECT_EQ(parsed.value.mockup.addressBarText, "https://studio.local");
    EXPECT_EQ(parsed.value.camera.shape, CameraShapePreset::FullScreen);
    EXPECT_EQ(parsed.value.camera.syncCurve.anchors.size(), 2u);
    EXPECT_NEAR(parsed.value.camera.syncCurve.anchors[1].offsetSec, 0.25, 1e-9);
    EXPECT_TRUE(parsed.value.hasCursorStyle);
    EXPECT_EQ(parsed.value.cursorStyle.clickEffect, ClickEffectStyle::DoubleRing);
    EXPECT_EQ(parsed.value.extensions.GetString("opening"), "gather");

    // Partial/backward-compatible minimal v1 JSON fills safe defaults
    {
        const auto minRes = ParseScenePreset(R"({"id":"minimal_v1","name":"Minimal"})");
        EXPECT_TRUE(minRes.Ok());
        EXPECT_EQ(minRes.value.schemaVersion, 1);
        EXPECT_EQ(minRes.value.canvas.aspectPreset, CanvasAspectPreset::Adaptive);
        EXPECT_EQ(minRes.value.mockup.preset, MockupPreset::None);
    }

    // Strict rejection of invalid JSON / unsupported schema / bad fields / traversal IDs
    {
        EXPECT_FALSE(ParseScenePreset("not json").Ok());
        EXPECT_FALSE(ParseScenePreset("[1, 2, 3]").Ok());
        auto futureSchema = ParseScenePreset(R"({"schemaVersion":2,"id":"future","name":"Future"})");
        EXPECT_FALSE(futureSchema.Ok());
        EXPECT_EQ(futureSchema.error.code, ErrorCode::SchemaUnsupported);

        EXPECT_FALSE(ParseScenePreset(R"({"id":"../escape","name":"Bad"})").Ok());
        EXPECT_FALSE(ParseScenePreset(R"({"id":"bad_enum","name":"Bad","canvas":{"aspectPreset":"99:1"}})").Ok());
        EXPECT_FALSE(ParseScenePreset(R"({"id":"bad_type","name":"Bad","card":{"scale":"big"}})").Ok());
        EXPECT_FALSE(ParseScenePreset(R"({"id":"bad_hex","name":"Bad","background":{"solidColor":"not-a-color"}})").Ok());
        EXPECT_FALSE(ParseScenePreset(R"({"id":"bad_sync","name":"Bad","camera":{"syncAnchors":[{"timelineSec":1,"offsetSec":15.0}]}})").Ok());
    }

    // Isolated storage CRUD in temp directory (never touches real user profile)
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::filesystem::path tempRoot =
            std::filesystem::temp_directory_path() / (L"mortalsc_v010_test_" + std::to_wstring(stamp));
        const std::string tempRootUtf8 = PathToUtf8(tempRoot);
        const std::string presetsDir = GetScenePresetsDirUtf8(tempRootUtf8);

        EXPECT_TRUE(presetsDir.find("mortalsc_v010_test_") != std::string::npos);
        EXPECT_TRUE(SaveScenePresetToDirectory(presetA, presetsDir).Ok());

        // Path traversal rejected on save & delete
        ScenePreset evil = presetA;
        evil.id = "..\\evil";
        EXPECT_FALSE(SaveScenePresetToDirectory(evil, presetsDir).Ok());
        EXPECT_FALSE(DeleteScenePresetInDirectory("../evil", presetsDir).Ok());

        // Write a corrupt JSON file alongside to ensure List skips & reports it safely
        const std::filesystem::path corruptPath = PathFromUtf8(presetsDir) / L"broken.json";
        {
            std::ofstream ofs(corruptPath, std::ios::binary);
            ofs << "{broken";
        }

        std::vector<std::string> skipped;
        const auto listed = ListScenePresetsInDirectory(presetsDir, &skipped);
        EXPECT_TRUE(listed.Ok());
        EXPECT_EQ(listed.value.size(), 1u);
        EXPECT_EQ(listed.value[0].id, presetA.id);
        EXPECT_EQ(skipped.size(), 1u);

        EXPECT_TRUE(DeleteScenePresetInDirectory(presetA.id, presetsDir).Ok());
        const auto listedAfter = ListScenePresetsInDirectory(presetsDir, &skipped);
        EXPECT_TRUE(listedAfter.Ok());
        EXPECT_EQ(listedAfter.value.size(), 0u);

        std::error_code ec;
        std::filesystem::remove_all(tempRoot, ec);
    }

    // Cross-cut transition weight & smooth preset interpolation
    {
        ScenePreset presetB = presetA;
        presetB.id = "tutorial_pip_02";
        presetB.name = "Tutorial PiP";
        presetB.canvas.crop.rect = NormalizedRect2D{0.0, 0.0, 1.0, 1.0};
        presetB.card.paddingRatio = 0.14;
        presetB.card.cornerRadiusPx = 8.0;
        presetB.mockup.preset = MockupPreset::DesktopWindowLight;
        presetB.camera.shape = CameraShapePreset::Circle;
        presetB.camera.centerX = 0.86;
        presetB.camera.centerY = 0.82;
        presetB.camera.sizeRatio = 0.24;
        presetB.beauty.enabled = true;
        presetB.beauty.smoothStrength = 0.60f;
        presetB.beauty.brightenStrength = 0.40f;

        PresetTransitionConfig trans{0.40, PresetTransitionEasing::CubicInOut};
        EXPECT_NEAR(EvaluateCutTransitionWeight(9.70, 10.0, trans), 0.0, 1e-9);
        EXPECT_NEAR(EvaluateCutTransitionWeight(10.0, 10.0, trans), 0.5, 1e-9);
        EXPECT_NEAR(EvaluateCutTransitionWeight(10.30, 10.0, trans), 1.0, 1e-9);

        const auto s0 = InterpolateScenePresets(presetA, presetB, 0.0, 1920u, 1080u, 1920u, 1080u);
        const auto sMid = InterpolateScenePresets(presetA, presetB, 0.5, 1920u, 1080u, 1920u, 1080u);
        const auto s1 = InterpolateScenePresets(presetA, presetB, 1.0, 1920u, 1080u, 1920u, 1080u);

        EXPECT_NEAR(s0.weight, 0.0, 1e-9);
        EXPECT_NEAR(sMid.weight, 0.5, 1e-9);
        EXPECT_NEAR(s1.weight, 1.0, 1e-9);
        EXPECT_NEAR(sMid.fromDiscreteWeight + sMid.toDiscreteWeight, 1.0, 1e-9);

        // Card padding, camera width/cornerRadius, and beauty strength transition smoothly
        EXPECT_NEAR(s0.card.paddingRatio, presetA.card.paddingRatio, 1e-9);
        EXPECT_NEAR(sMid.card.paddingRatio, 0.11, 1e-6);
        EXPECT_NEAR(s1.card.paddingRatio, presetB.card.paddingRatio, 1e-9);

        EXPECT_NEAR(s0.cameraGeometry.rectNorm.width, 1.0, 1e-9);
        EXPECT_TRUE(sMid.cameraGeometry.rectNorm.width < 1.0 && sMid.cameraGeometry.rectNorm.width > 0.20);
        EXPECT_NEAR(sMid.cameraGeometry.effectiveCornerRadiusRatio, 0.25, 1e-6);
        EXPECT_NEAR(s1.cameraGeometry.effectiveCornerRadiusRatio, 0.50, 1e-6);

        EXPECT_FALSE(s0.beauty.enabled);
        EXPECT_TRUE(sMid.beauty.enabled);
        EXPECT_NEAR(sMid.beauty.smoothStrength, 0.30f, 1e-5f);
        EXPECT_NEAR(s1.beauty.smoothStrength, 0.60f, 1e-5f);
    }
}

} // namespace

int main() {
    std::cout << "=== MortalSC v0.10 Foundation Unit Tests ===\n";
    TestCanvasAspectPresetsAndCodecPolicy();
    TestNonDestructiveCropMappingAndDragTools();
    TestCanvasBackgroundPatternsDynamicGpuAndCardLayout();
    TestVectorMockupFramesAndD2DRendering();
    TestCameraPostGeometryAvoidanceSyncAndBeauty();
    TestScenePresetSerializationStorageAndInterpolation();

    std::cout << "Cases: " << g_testCases
              << ", Passed: " << g_passed
              << ", Failed: " << g_failed << "\n";
    return (g_failed == 0) ? 0 : 1;
}
