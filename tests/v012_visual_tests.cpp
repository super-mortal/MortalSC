// v0.12 visual overlay unit tests: privacy blur / spotlight, multi-layer
// B-Roll overlay video, image stickers with animations, canvas snapping,
// one-click layer organization, JSON persistence (visual block since schema 5), ripple remaps,
// GPU composition (preview == export), the asset cache and the CLI surface.
//
// Every expectation below was derived from the implementation constants
// (smoothstep fades, ease-out cubic / back / bounce, 3-pass box blur,
// spotlight gradient band) so the tests are deterministic on any GPU: the
// compositor cases only compare relative pixel facts (centroid, std-dev,
// ratios) or byte-identical renders, never absolute colours of a specific
// driver.
#include "mortalsc/visual_timeline.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/timeline_export.h"
#include "mortalsc/timeline_preview.h"
#include "mortalsc/project.h"
#include "mortalsc/scene_timeline.h"
#include "mortalsc/camera_post.h"
#include "mortalsc/cursor_motion.h"
#include "mortalsc/motion_track.h"
#include "mortalsc/json_lite.h"

#include "media_synth.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <cstdlib>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

using namespace mortalsc;
using namespace mortalsc_test;

namespace fs = std::filesystem;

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
#define EXPECT_NE(a, b) Check(((a) != (b)), #a " != " #b, __FILE__, __LINE__)
#define EXPECT_NEAR(a, b, eps) do { auto _va = (a); auto _vb = (b); bool _ok = (std::abs(_va - _vb) <= (eps)); if (!_ok) std::cerr << "  [NEAR] got=" << _va << " want=" << _vb << " diff=" << std::abs(_va - _vb) << " eps=" << (eps) << "\n"; Check(_ok, #a " ~= " #b, __FILE__, __LINE__); } while (0)
#define EXPECT_LT(a, b) Check(((a) < (b)), #a " < " #b, __FILE__, __LINE__)
#define EXPECT_GT(a, b) Check(((a) > (b)), #a " > " #b, __FILE__, __LINE__)
#define EXPECT_GE(a, b) Check(((a) >= (b)), #a " >= " #b, __FILE__, __LINE__)
#define EXPECT_LE(a, b) Check(((a) <= (b)), #a " <= " #b, __FILE__, __LINE__)

constexpr int64_t kSec = 10'000'000LL;

inline int64_t S(double sec) { return static_cast<int64_t>(std::llround(sec * 1e7)); }

// Floor rule matching SourceVideoReader::FrameAt: greatest timestamp <= t
// (or frame 0 before the first frame). Works on the container's actual
// timestamps, including software H.264 streams whose B-picture reorder delay
// shifts the presentation timeline start by one frame duration.
int FloorFrameIndex(const std::vector<int64_t>& ts, int64_t t) {
    int k = -1;
    for (size_t i = 0; i < ts.size(); ++i) {
        if (ts[i] <= t) k = static_cast<int>(i);
        else break;
    }
    return k < 0 ? (ts.empty() ? -1 : 0) : k;
}

std::vector<int64_t> DecodedFrameTimestamps(const fs::path& mp4) {
    DecodedVideo dv;
    if (!DecodeMp4Frames(mp4, dv, 0)) return {};
    std::vector<int64_t> ts;
    ts.reserve(dv.frames.size());
    for (const auto& f : dv.frames) ts.push_back(f.ts100ns);
    return ts;
}

bool Contains(const std::string& text, const std::string& needle) {
    return needle.empty() || text.find(needle) != std::string::npos;
}

std::string JoinMessages(const std::vector<ErrorInfo>& problems) {
    std::string joined;
    for (const auto& p : problems) {
        if (!joined.empty()) joined += " | ";
        joined += p.message;
    }
    return joined;
}

// Simple paper timeline: one 4 s Media clip of one screen source (320x180@30).
EditTimeline PaperTimeline(double durationSec = 4.0) {
    EditTimeline tl{};
    tl.schemaVersion = kCurrentEditTimelineSchemaVersion;
    EditMediaSource src{};
    src.id = "src-1";
    src.kind = EditSourceKind::Screen;
    src.path = "tracks/screen.mp4";
    src.displayName = "Screen";
    src.width = 320;
    src.height = 180;
    src.fps = 30.0;
    src.duration100ns = S(durationSec);
    tl.sources.push_back(src);
    EditClip clip{};
    clip.id = "clip-1";
    clip.kind = EditClipKind::Media;
    clip.sourceId = src.id;
    clip.sourceIn100ns = 0;
    clip.sourceOut100ns = S(durationSec);
    clip.speed = 1.0;
    clip.timelineStart100ns = 0;
    clip.duration100ns = S(durationSec);
    tl.clips.push_back(clip);
    return tl;
}

BlurRegionClip MakeBlur(const std::string& id, double startSec, double durSec, int track = 0) {
    BlurRegionClip c{};
    c.id = id;
    c.start100ns = S(startSec);
    c.duration100ns = S(durSec);
    c.track = track;
    c.fadeIn100ns = 0;
    c.fadeOut100ns = 0;
    return c;
}

SpotlightClip MakeSpot(const std::string& id, double startSec, double durSec, int track = 0) {
    SpotlightClip c{};
    c.id = id;
    c.start100ns = S(startSec);
    c.duration100ns = S(durSec);
    c.track = track;
    c.fadeIn100ns = 0;
    c.fadeOut100ns = 0;
    return c;
}

OverlayVideoClip MakeOverlay(const std::string& id, double startSec, double durSec, int track = 0,
                             const std::string& sourceId = "src-1") {
    OverlayVideoClip c{};
    c.id = id;
    c.start100ns = S(startSec);
    c.duration100ns = S(durSec);
    c.track = track;
    c.sourceId = sourceId;
    c.fadeIn100ns = 0;
    c.fadeOut100ns = 0;
    return c;
}

StickerClip MakeSticker(const std::string& id, double startSec, double durSec, int track = 0,
                        const std::string& imagePath = "stickers/a.png") {
    StickerClip c{};
    c.id = id;
    c.start100ns = S(startSec);
    c.duration100ns = S(durSec);
    c.track = track;
    c.imagePath = imagePath;
    c.fadeIn100ns = 0;
    c.fadeOut100ns = 0;
    c.enterAnimation = StickerAnimation::None;
    c.exitAnimation = StickerAnimation::None;
    return c;
}

// ---------------------------------------------------------------------------
// Shared fixture: a package "proj.mortalsc" with a luma/grey-coded screen track
// plus 48 kHz stereo WAV audio tracks (v0.8 style), for export / preview / CLI.
// ---------------------------------------------------------------------------
struct Fixture {
    fs::path root;
    fs::path pkg;
    fs::path screenMp4;
    fs::path systemWav;
    fs::path micWav;
    bool ready = false;

    explicit Fixture(const wchar_t* name) : root(fs::temp_directory_path() / fs::path(name)) {
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
        pkg = root / L"proj.mortalsc";
        ready = CreateProjectLayout(PathToUtf8(pkg)).Ok();
        screenMp4 = pkg / L"tracks" / L"screen.mp4";
        systemWav = pkg / L"tracks" / L"system_audio.wav";
        micWav = pkg / L"tracks" / L"mic_audio.wav";
    }

    ~Fixture() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    bool MakeScreen(uint32_t fps, uint32_t frames, uint32_t w = 320, uint32_t h = 180, double systemHz = 220.0,
                    bool grey = false) {
        if (!ready) return false;
        SynthMp4Spec spec;
        spec.width = w;
        spec.height = h;
        spec.fps = fps;
        spec.frameCount = frames;
        spec.greyCoded = grey;   // neutral chroma: survives RGB round trips (scene pipeline)
        std::string err;
        if (!CreateSynthMp4(screenMp4, spec, &err)) {
            std::cerr << "[v0.12] CreateSynthMp4(screen) failed: " << err << "\n";
            return false;
        }
        const double seconds = static_cast<double>(frames) / static_cast<double>(fps);
        if (!WriteToneWav(systemWav, seconds, systemHz, 0.25)) return false;
        if (!WriteToneWav(micWav, seconds, 0.0, 0.0)) return false;
        return SaveManifest(fps, w, h, seconds);
    }

    bool SaveManifest(uint32_t fps, uint32_t w, uint32_t h, double seconds) {
        ProjectManifest pm{};
        pm.schemaVersion = 1;
        pm.projectId = "v012";
        pm.name = "V012";
        pm.durationSec = seconds;
        pm.width = w;
        pm.height = h;
        pm.fps = fps;
        pm.videoCodec = "h264";
        pm.sourceClientVersion = "0.7.0";
        ProjectTrack st{};
        st.id = "screen";
        st.type = ProjectTrackType::Screen;
        st.path = "tracks/screen.mp4";
        st.codec = "h264";
        st.width = w;
        st.height = h;
        st.fps = fps;
        st.cursorMode = "none";
        st.hasCaptureMetadata = true;
        st.captureWidth = w;
        st.captureHeight = h;
        pm.tracks.push_back(st);
        ProjectTrack sa{};
        sa.id = "system_audio";
        sa.type = ProjectTrackType::SystemAudio;
        sa.path = "tracks/system_audio.wav";
        sa.codec = "pcm";
        sa.sampleRate = 48000;
        sa.channels = 2;
        pm.tracks.push_back(sa);
        ProjectTrack ma{};
        ma.id = "mic_audio";
        ma.type = ProjectTrackType::Microphone;
        ma.path = "tracks/mic_audio.wav";
        ma.codec = "pcm";
        ma.sampleRate = 48000;
        ma.channels = 2;
        pm.tracks.push_back(ma);
        return SaveProjectManifest(PathToUtf8(pkg), pm, true).Ok();
    }

    bool MakeExternalWithSpec(const wchar_t* fileName, const SynthMp4Spec& spec) {
        std::string err;
        if (!CreateSynthMp4(root / fileName, spec, &err)) {
            std::cerr << "[v0.12] CreateSynthMp4(" << PathToUtf8(fs::path(fileName)) << ") failed: " << err << "\n";
            return false;
        }
        return true;
    }
};

struct TempDir {
    fs::path dir;
    explicit TempDir(const wchar_t* name) : dir(fs::temp_directory_path() / fs::path(name)) {
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

// ---------------------------------------------------------------------------
// Pixel helpers (tightly packed BGRA)
// ---------------------------------------------------------------------------
double BgraLuma(const uint8_t* p) { return 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2]; }

void MeanRegionRgb(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h,
                   uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                   double& outR, double& outG, double& outB) {
    double sr = 0.0, sg = 0.0, sb = 0.0;
    uint64_t n = 0;
    for (uint32_t y = y0; y < std::min(y1, h); ++y) {
        for (uint32_t x = x0; x < std::min(x1, w); ++x) {
            const uint8_t* p = bgra.data() + (static_cast<size_t>(y) * w + x) * 4u;
            sb += p[0];
            sg += p[1];
            sr += p[2];
            ++n;
        }
    }
    if (n == 0) n = 1;
    outB = sb / static_cast<double>(n);
    outG = sg / static_cast<double>(n);
    outR = sr / static_cast<double>(n);
}

double RegionMean(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h,
                  uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    double r = 0, g = 0, b = 0;
    MeanRegionRgb(bgra, w, h, x0, y0, x1, y1, r, g, b);
    return 0.114 * b + 0.587 * g + 0.299 * r;
}

double RegionStdLuma(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h,
                     uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    double sum = 0.0, sum2 = 0.0;
    uint64_t n = 0;
    for (uint32_t y = y0; y < std::min(y1, h); ++y) {
        for (uint32_t x = x0; x < std::min(x1, w); ++x) {
            const double l = BgraLuma(bgra.data() + (static_cast<size_t>(y) * w + x) * 4u);
            sum += l;
            sum2 += l * l;
            ++n;
        }
    }
    if (n < 2) return 0.0;
    const double mean = sum / static_cast<double>(n);
    return std::sqrt(std::max(0.0, sum2 / static_cast<double>(n) - mean * mean));
}

int MaxRegionAbsDiff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b,
                     uint32_t w, int x0, int y0, int x1, int y1) {
    int best = 0;
    for (int y = std::max(0, y0); y < y1; ++y) {
        for (int x = std::max(0, x0); x < x1; ++x) {
            const uint8_t* pa = a.data() + (static_cast<size_t>(y) * w + x) * 4u;
            const uint8_t* pb = b.data() + (static_cast<size_t>(y) * w + x) * 4u;
            for (int c = 0; c < 3; ++c) best = std::max(best, std::abs(static_cast<int>(pa[c]) - static_cast<int>(pb[c])));
        }
    }
    return best;
}

// Max abs channel diff outside the open rect (x0,y0)-(x1,y1).
int MaxDiffOutside(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, uint32_t w, uint32_t h,
                   int x0, int y0, int x1, int y1) {
    int best = 0;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            if (static_cast<int>(x) >= x0 && static_cast<int>(x) < x1 && static_cast<int>(y) >= y0 && static_cast<int>(y) < y1) continue;
            const uint8_t* pa = a.data() + (static_cast<size_t>(y) * w + x) * 4u;
            const uint8_t* pb = b.data() + (static_cast<size_t>(y) * w + x) * 4u;
            for (int c = 0; c < 3; ++c) best = std::max(best, std::abs(static_cast<int>(pa[c]) - static_cast<int>(pb[c])));
        }
    }
    return best;
}

int MaxDiffFarFrom(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, uint32_t w, uint32_t h,
                   double cx, double cy, double dist) {
    int best = 0;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const double dx = static_cast<double>(x) + 0.5 - cx;
            const double dy = static_cast<double>(y) + 0.5 - cy;
            if (std::sqrt(dx * dx + dy * dy) <= dist) continue;
            const uint8_t* pa = a.data() + (static_cast<size_t>(y) * w + x) * 4u;
            const uint8_t* pb = b.data() + (static_cast<size_t>(y) * w + x) * 4u;
            for (int c = 0; c < 3; ++c) best = std::max(best, std::abs(static_cast<int>(pa[c]) - static_cast<int>(pb[c])));
        }
    }
    return best;
}

void DiffCentroid(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, uint32_t w, uint32_t h,
                  double& outX, double& outY, int threshold = 8) {
    double sx = 0.0, sy = 0.0, sw = 0.0;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* pa = a.data() + (static_cast<size_t>(y) * w + x) * 4u;
            const uint8_t* pb = b.data() + (static_cast<size_t>(y) * w + x) * 4u;
            int d = 0;
            for (int c = 0; c < 3; ++c) d = std::max(d, std::abs(static_cast<int>(pa[c]) - static_cast<int>(pb[c])));
            if (d < threshold) continue;
            sx += (static_cast<double>(x) + 0.5) * d;
            sy += (static_cast<double>(y) + 0.5) * d;
            sw += d;
        }
    }
    if (sw <= 0.0) {
        outX = -1.0;
        outY = -1.0;
        return;
    }
    outX = sx / sw;
    outY = sy / sw;
}

void DiffBbox(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, uint32_t w, uint32_t h,
              int threshold, int& x0, int& y0, int& x1, int& y1) {
    x0 = static_cast<int>(w);
    y0 = static_cast<int>(h);
    x1 = -1;
    y1 = -1;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* pa = a.data() + (static_cast<size_t>(y) * w + x) * 4u;
            const uint8_t* pb = b.data() + (static_cast<size_t>(y) * w + x) * 4u;
            int d = 0;
            for (int c = 0; c < 3; ++c) d = std::max(d, std::abs(static_cast<int>(pa[c]) - static_cast<int>(pb[c])));
            if (d < threshold) continue;
            x0 = std::min(x0, static_cast<int>(x));
            y0 = std::min(y0, static_cast<int>(y));
            x1 = std::max(x1, static_cast<int>(x));
            y1 = std::max(y1, static_cast<int>(y));
        }
    }
}

// Mean |diff| ratio between two renders and the reference (plain vs blurred).
double MeanFadeRatio(const std::vector<uint8_t>& plain, const std::vector<uint8_t>& full, const std::vector<uint8_t>& half,
                     uint32_t w, int x0, int y0, int x1, int y1) {
    double sFull = 0.0, sHalf = 0.0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const uint8_t* pp = plain.data() + (static_cast<size_t>(y) * w + x) * 4u;
            const uint8_t* pf = full.data() + (static_cast<size_t>(y) * w + x) * 4u;
            const uint8_t* ph = half.data() + (static_cast<size_t>(y) * w + x) * 4u;
            for (int c = 0; c < 3; ++c) {
                sFull += std::abs(static_cast<int>(pf[c]) - static_cast<int>(pp[c]));
                sHalf += std::abs(static_cast<int>(ph[c]) - static_cast<int>(pp[c]));
            }
        }
    }
    return sFull > 0.0 ? sHalf / sFull : 0.0;
}

// Neutral UV checkerboard NV12 (Y 32 / 200 -> BGRA luma ~19 / ~214).
std::vector<uint8_t> MakeNv12Checker(uint32_t w, uint32_t h, uint32_t cell) {
    std::vector<uint8_t> nv12(static_cast<size_t>(w) * h * 3u / 2u, 128u);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const bool dark = ((((x / cell) + (y / cell)) & 1u) == 0u);
            nv12[static_cast<size_t>(y) * w + x] = dark ? 32u : 200u;
        }
    }
    return nv12;
}

std::vector<uint8_t> MakeCheckerBgra(uint32_t w, uint32_t h, uint32_t cell) {
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4u, 255u);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const bool dark = ((((x / cell) + (y / cell)) & 1u) == 0u);
            uint8_t* p = bgra.data() + (static_cast<size_t>(y) * w + x) * 4u;
            p[0] = p[1] = p[2] = dark ? 19u : 214u;
        }
    }
    return bgra;
}

std::vector<uint8_t> MakeSolidBgra(uint32_t w, uint32_t h, uint8_t b, uint8_t g, uint8_t r, uint8_t a = 255u) {
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4u);
    for (size_t i = 0; i < bgra.size(); i += 4u) {
        bgra[i] = b;
        bgra[i + 1] = g;
        bgra[i + 2] = r;
        bgra[i + 3] = a;
    }
    return bgra;
}

// ---------------------------------------------------------------------------
// Scene composition helpers
// ---------------------------------------------------------------------------
EvaluatedSceneFrameState IdentityScene() {
    EvaluatedSceneFrameState st{};
    st.active = true;
    st.cropRect = NormalizedRect2D{0.0, 0.0, 1.0, 1.0};
    st.card = MakeIdentityCardLayoutSettings();
    st.backgroundEnabled = false;
    return st;
}

// Output pixel centre -> source texel centre homography for a view state (the
// exact matrix the compositor uploads for a 320x180 identity card, background
// disabled, mockup None => 3D overscan on).
MotionHomography WarpH(uint32_t w, uint32_t h, const MotionViewState& view) {
    MotionEvalContext ctx{};
    ctx.canvasWidth = w;
    ctx.canvasHeight = h;
    ctx.letterbox = FittedRect{0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h)};
    MotionHomographyInput in{};
    in.canvasWidth = w;
    in.canvasHeight = h;
    in.viewport = ComputeMotionViewport(view, ctx);
    in.pitchDeg = view.pitchDeg;
    in.yawDeg = view.yawDeg;
    in.rollDeg = view.rollDeg;
    in.perspective = view.perspective;
    in.screenScale = view.screenScale;
    in.screenOffsetX = view.screenOffsetX;
    in.screenOffsetY = view.screenOffsetY;
    in.screenYawDeg = view.screenYawDeg;
    in.screenPitchDeg = view.screenPitchDeg;
    in.screenRollDeg = view.screenRollDeg;
    in.screenPerspective = view.screenPerspective;
    return ComputeMotionHomography(in);
}

struct RenderOpts {
    bool useMotion = false;
    MotionFrameState motion{};
    bool drawCamera = false;
    EvaluatedCameraGeometry cameraGeom{};
    const uint8_t* cameraBgra = nullptr;
    uint32_t camW = 0;
    uint32_t camH = 0;
    std::vector<VisualBitmapRef> overlayFrames;
    std::vector<VisualBitmapRef> stickerImages;
    bool overrideVisual = false;
    EvaluatedVisualFrame visual{};
    // Optional scene overrides (default: identity scene).
    bool useCropRect = false;
    NormalizedRect2D cropRect{};
    MockupPreset mockupPreset = MockupPreset::None;
    bool mockupFollow3dMotion = true;
    double cardVisibility = 1.0;     // "hide layers below" card alpha (needs visual.active)
};

bool RenderScene(SharedFrameCompositor& comp, const EditTimeline& tl, double tSec,
                 const std::vector<uint8_t>& nv12, uint32_t sw, uint32_t sh,
                 uint32_t cw, uint32_t ch, const RenderOpts& opts, std::vector<uint8_t>& out) {
    SceneCompositeRequest req{};
    req.sourceNv12 = nv12.data();
    req.sourceNv12Bytes = nv12.size();
    req.sourceWidth = sw;
    req.sourceHeight = sh;
    req.canvasWidth = cw;
    req.canvasHeight = ch;
    req.timelineSec = tSec;
    req.scene = IdentityScene();
    if (opts.useCropRect) req.scene.cropRect = opts.cropRect;
    if (opts.mockupPreset != MockupPreset::None) {
        req.scene.mockup.preset = opts.mockupPreset;
        req.scene.mockupFollow3dMotion = opts.mockupFollow3dMotion;
    }
    if (opts.drawCamera) {
        req.scene.cameraPostActive = true;
        req.scene.cameraGeometry = opts.cameraGeom;
    }
    req.cursorInSourcePixels = true;
    req.frame.cursor.visible = false;
    if (opts.useMotion) req.motion = opts.motion;
    req.drawCamera = opts.drawCamera;
    req.cameraBgra = opts.cameraBgra;
    req.cameraWidth = opts.camW;
    req.cameraHeight = opts.camH;
    req.overlayFrames = opts.overlayFrames;
    req.stickerImages = opts.stickerImages;
    req.visual = opts.overrideVisual ? opts.visual : EvaluateVisualFrame(tl, S(tSec));
    if (opts.cardVisibility != 1.0 && req.visual.active) req.visual.cardVisibility = opts.cardVisibility;
    req.outBgra = &out;
    return comp.CompositeSceneFrame(req).Ok();
}

double GoertzelMag(const DecodedAudio& audio, double t0Sec, double t1Sec, double hz) {
    const uint32_t sr = audio.sampleRate;
    const uint32_t ch = audio.channels;
    if (sr == 0 || ch == 0) return 0.0;
    const int64_t total = static_cast<int64_t>(audio.Frames());
    const int64_t i0 = std::max<int64_t>(0, static_cast<int64_t>(t0Sec * static_cast<double>(sr)));
    const int64_t i1 = std::min<int64_t>(total, static_cast<int64_t>(t1Sec * static_cast<double>(sr)));
    if (i1 <= i0) return 0.0;
    const double w = 2.0 * 3.14159265358979323846 * hz / static_cast<double>(sr);
    const double coeff = 2.0 * std::cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    uint64_t n = 0;
    for (int64_t i = i0; i < i1; ++i) {
        double mono = 0.0;
        for (uint32_t c = 0; c < ch; ++c) mono += static_cast<double>(audio.pcm[static_cast<size_t>(i) * ch + c]);
        mono /= static_cast<double>(ch);
        s0 = coeff * s1 - s2 + mono;
        s2 = s1;
        s1 = s0;
        ++n;
    }
    return std::sqrt(std::max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2)) / static_cast<double>(n);
}

// ---------------------------------------------------------------------------
// CLI helpers
// ---------------------------------------------------------------------------
std::wstring CliExePath() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::wstring();
    std::error_code ec;
    const fs::path exe = fs::path(std::wstring(buf, n)).parent_path() / L"mortalsc-cli.exe";
    return fs::is_regular_file(exe, ec) ? exe.wstring() : std::wstring();
}

int RunCli(std::string& out, const std::vector<std::string>& args) {
    out.clear();
    const std::wstring exe = CliExePath();
    if (exe.empty()) return -1;
    static int counter = 0;
    const fs::path outFile =
        fs::temp_directory_path() / ("mortalsc_v012_cli_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(++counter) + ".txt");
    std::wstring cmd = L"\"\"" + exe + L"\"";
    for (const auto& a : args) cmd += L" \"" + Utf8ToWide(a) + L"\"";
    cmd += L" > \"" + outFile.wstring() + L"\" 2>&1\"";
    const int rc = _wsystem(cmd.c_str());
    std::vector<uint8_t> bytes;
    ReadFileBytes(outFile, bytes);
    out.assign(bytes.begin(), bytes.end());
    std::error_code ec;
    fs::remove(outFile, ec);
    if (rc != 0 && rc != 1) {
        std::cerr << "[v0.12] cli launch returned " << rc << " for: " << WideToUtf8(cmd) << "\n" << out << "\n";
    }
    return rc;
}

// Prints the full CLI output when a needle is missing (diagnostics only).
void ExpectCliOutputContains(const std::string& out, const std::string& needle) {
    if (!Contains(out, needle)) std::cerr << "[v0.12] CLI output lacks \"" << needle << "\":\n" << out << "\n";
    EXPECT_TRUE(Contains(out, needle));
}

// COM + Media Foundation on the calling thread (Media Foundation decoders
// opened directly by a test need both; balanced on destruction).
struct ScopedComMf {
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT mf = SUCCEEDED(com) ? MFStartup(MF_VERSION) : E_FAIL;
    ScopedComMf() = default;
    ScopedComMf(const ScopedComMf&) = delete;
    ScopedComMf& operator=(const ScopedComMf&) = delete;
    ~ScopedComMf() {
        if (SUCCEEDED(mf)) MFShutdown();
        if (SUCCEEDED(com)) CoUninitialize();
    }
};

// ---------------------------------------------------------------------------
// (a) Enums & names
// ---------------------------------------------------------------------------
void TestEnumsAndNames() {
    ++g_testCases;
    OverlayMaskShape m = OverlayMaskShape::Rect;
    EXPECT_TRUE(ParseOverlayMaskShape("rect", m));
    EXPECT_EQ(std::string(ToString(m)), "rect");
    EXPECT_TRUE(ParseOverlayMaskShape("rounded", m));
    EXPECT_EQ(std::string(ToString(m)), "rounded");
    EXPECT_TRUE(ParseOverlayMaskShape("circle", m));
    EXPECT_EQ(std::string(ToString(m)), "circle");
    EXPECT_FALSE(ParseOverlayMaskShape("Rect", m));
    EXPECT_FALSE(ParseOverlayMaskShape("", m));
    EXPECT_EQ(std::string(ToString(static_cast<OverlayMaskShape>(7))), "rect");

    const std::array<const char*, 12> names = {
        "none", "fade", "pop", "slide_up", "slide_down", "slide_left", "slide_right",
        "zoom_in", "zoom_out", "bounce", "spin", "flip"};
    for (size_t i = 0; i < names.size(); ++i) {
        StickerAnimation a = StickerAnimation::None;
        EXPECT_TRUE(ParseStickerAnimation(names[i], a));
        EXPECT_EQ(std::string(ToString(a)), std::string(names[i]));
        EXPECT_EQ(static_cast<int>(a), static_cast<int>(i));
    }
    EXPECT_EQ(static_cast<int>(StickerAnimation::Flip), 11);
    EXPECT_EQ(StickerAnimationCount(), size_t(11));
    StickerAnimation a = StickerAnimation::None;
    EXPECT_FALSE(ParseStickerAnimation("Fade", a));
    EXPECT_FALSE(ParseStickerAnimation("slide", a));
    EXPECT_EQ(std::string(ToString(static_cast<StickerAnimation>(99))), "fade");

    VisualClipFamily f = VisualClipFamily::Blur;
    EXPECT_TRUE(ParseVisualClipFamily("blur", f));
    EXPECT_EQ(std::string(ToString(f)), "blur");
    EXPECT_TRUE(ParseVisualClipFamily("spotlight", f));
    EXPECT_EQ(std::string(ToString(f)), "spotlight");
    EXPECT_TRUE(ParseVisualClipFamily("overlay", f));
    EXPECT_EQ(std::string(ToString(f)), "overlay");
    EXPECT_TRUE(ParseVisualClipFamily("sticker", f));
    EXPECT_EQ(std::string(ToString(f)), "sticker");
    EXPECT_FALSE(ParseVisualClipFamily("blur ", f));
    EXPECT_EQ(std::string(ToString(static_cast<VisualClipFamily>(-1))), "blur");

    EXPECT_EQ(kVisualMaxTracks, 4);
    EXPECT_EQ(kVisualMaxFade100ns, S(5.0));
    EXPECT_EQ(kVisualMaxAnimDuration100ns, S(5.0));
    EXPECT_NEAR(kVisualMaxStickerStrokePx, 64.0, 1e-12);
}

// ---------------------------------------------------------------------------
// (b) Model edits: add / update / remove / unique ids / sort / SourceTimeAt /
//     sticker import into the package
// ---------------------------------------------------------------------------
void TestModelEdits() {
    ++g_testCases;
    EditTimeline base = PaperTimeline(4.0);
    EXPECT_TRUE(IsVisualIdentity(base.visual));
    EXPECT_EQ(base.visual.MaxTrackInUse(VisualClipFamily::Blur), -1);
    EXPECT_EQ(base.visual.ClipCount(), size_t(0));

    // Auto ids
    auto b1 = AddBlurRegionClip(base, MakeBlur("", 1.0, 1.0));
    EXPECT_TRUE(b1.Ok());
    EXPECT_EQ(b1.value.visual.blurRegions.size(), size_t(1));
    EXPECT_EQ(b1.value.visual.blurRegions[0].id, "blur-1");
    auto b2 = AddBlurRegionClip(b1.value, MakeBlur("", 1.0, 1.0));
    EXPECT_TRUE(b2.Ok());
    EXPECT_EQ(b2.value.visual.blurRegions[1].id, "blur-2");
    auto s1 = AddSpotlightClip(base, MakeSpot("", 1.0, 1.0));
    EXPECT_EQ(s1.value.visual.spotlights[0].id, "spot-1");
    auto o1 = AddOverlayVideoClip(base, MakeOverlay("", 1.0, 1.0));
    EXPECT_EQ(o1.value.visual.overlays[0].id, "ovl-1");
    auto k1 = AddStickerClip(base, MakeSticker("", 1.0, 1.0));
    EXPECT_EQ(k1.value.visual.stickers[0].id, "stk-1");
    EXPECT_FALSE(IsVisualIdentity(b1.value.visual));

    // Duplicate inside the family
    {
        Result<EditTimeline> dup = AddBlurRegionClip(b1.value, MakeBlur("blur-1", 2.0, 1.0));
        EXPECT_FALSE(dup.Ok());
        EXPECT_EQ(dup.error.code, ErrorCode::InvalidArgument);
        EXPECT_TRUE(Contains(dup.error.message, "ID 已存在：blur-1"));
    }
    // Cross-family / main clip / source collisions are rejected by validation
    {
        Result<EditTimeline> dup = AddBlurRegionClip(b1.value, MakeBlur("clip-1", 2.0, 1.0));
        EXPECT_FALSE(dup.Ok());
        EXPECT_TRUE(Contains(dup.error.message, "ID 重复：clip-1"));
        dup = AddStickerClip(b1.value, MakeSticker("src-1", 2.0, 1.0));
        EXPECT_FALSE(dup.Ok());
        EXPECT_TRUE(Contains(dup.error.message, "ID 重复：src-1"));
        dup = AddSpotlightClip(b1.value, MakeSpot("blur-1", 2.0, 1.0));
        EXPECT_FALSE(dup.Ok());
        EXPECT_TRUE(Contains(dup.error.message, "ID 重复：blur-1"));
    }
    // MakeUniqueVisualClipId notes every family (and the other tracks)
    {
        EditTimeline tl = b2.value;
        auto ov = AddOverlayVideoClip(tl, MakeOverlay("blur-3", 0.5, 1.0));
        EXPECT_TRUE(ov.Ok());
        tl = ov.value;
        EXPECT_EQ(MakeUniqueVisualClipId(tl, VisualClipFamily::Blur), "blur-4");
        EXPECT_EQ(MakeUniqueVisualClipId(tl, VisualClipFamily::Spotlight), "spot-1");
        EXPECT_EQ(MakeUniqueVisualClipId(tl, VisualClipFamily::Overlay), "ovl-1");
        EXPECT_EQ(MakeUniqueVisualClipId(tl, VisualClipFamily::Sticker), "stk-1");
        // A main clip id "ovl-7" reserves that number too
        EditClip extra{};
        extra.id = "ovl-7";
        extra.kind = EditClipKind::Black;
        extra.duration100ns = S(0.5);
        extra.timelineStart100ns = S(4.0);
        tl.clips.push_back(extra);
        tl = NormalizeEditTimeline(tl).value;
        EXPECT_EQ(MakeUniqueVisualClipId(tl, VisualClipFamily::Overlay), "ovl-1");
        auto ov2 = AddOverlayVideoClip(tl, MakeOverlay("", 0.0, 0.5));
        EXPECT_TRUE(ov2.Ok());
        EXPECT_EQ(ov2.value.visual.overlays.front().id, "ovl-1");   // "ovl-7" only reserves 7; sorted first (starts at 0)
    }
    // Inputs untouched by edits
    {
        EditTimeline tl = b1.value;
        const size_t before = tl.visual.blurRegions.size();
        auto upd = UpdateBlurRegionClip(tl, [&]() {
            BlurRegionClip c = tl.visual.blurRegions[0];
            c.blurStrength = 0.9;
            c.rect = NormalizedRect2D{0.1, 0.1, 0.5, 0.5};
            return c;
        }());
        EXPECT_TRUE(upd.Ok());
        EXPECT_EQ(tl.visual.blurRegions.size(), before);
        EXPECT_NEAR(tl.visual.blurRegions[0].blurStrength, 0.5, 1e-12);
        EXPECT_NEAR(upd.value.visual.blurRegions[0].blurStrength, 0.9, 1e-12);
        auto rm = RemoveBlurRegionClip(tl, "blur-1");
        EXPECT_TRUE(rm.Ok());
        EXPECT_EQ(rm.value.visual.blurRegions.size(), size_t(0));
        EXPECT_EQ(tl.visual.blurRegions.size(), before);
    }
    // Update / remove miss
    {
        Result<EditTimeline> miss = UpdateBlurRegionClip(b1.value, MakeBlur("blur-none", 0.0, 1.0));
        EXPECT_FALSE(miss.Ok());
        EXPECT_TRUE(Contains(miss.error.message, "视觉图层中不存在 ID 为 \"blur-none\" 的片段。"));
        miss = RemoveStickerClip(b1.value, "stk-none");
        EXPECT_FALSE(miss.Ok());
        EXPECT_TRUE(Contains(miss.error.message, "视觉图层中不存在 ID 为 \"stk-none\" 的片段。"));
    }
    // Sort order: track asc -> start asc -> duration desc -> id
    {
        EditTimeline tl = base;
        tl.visual.blurRegions = {
            MakeBlur("c", 0.0, 2.0, 1),
            MakeBlur("b", 1.0, 2.0, 0),
            MakeBlur("a", 1.0, 3.0, 0),
            MakeBlur("d", 0.0, 1.0, 0)};
        tl.visual.Sort();
        EXPECT_EQ(tl.visual.blurRegions[0].id, "d");
        EXPECT_EQ(tl.visual.blurRegions[1].id, "a");
        EXPECT_EQ(tl.visual.blurRegions[2].id, "b");
        EXPECT_EQ(tl.visual.blurRegions[3].id, "c");
        EXPECT_EQ(tl.visual.MaxTrackInUse(VisualClipFamily::Blur), 1);
        tl.visual.blurRegions.clear();
        EXPECT_EQ(tl.visual.MaxTrackInUse(VisualClipFamily::Blur), -1);
        const BlurRegionClip* found = tl.visual.FindBlurRegion("a");
        EXPECT_EQ(found, nullptr);
    }
    // Overlays above camera toggles identity
    {
        auto ab = SetVisualOverlaysAboveCamera(base, true);
        EXPECT_TRUE(ab.Ok());
        EXPECT_FALSE(IsVisualIdentity(ab.value.visual));
        EXPECT_TRUE(ab.value.visual.overlaysAboveCamera);
        EXPECT_EQ(ab.value.visual.ClipCount(), size_t(0));
        auto back = SetVisualOverlaysAboveCamera(ab.value, false);
        EXPECT_TRUE(IsVisualIdentity(back.value.visual));
        EXPECT_FALSE(base.visual.overlaysAboveCamera);
    }
    // SourceTimeAt (exact, never accumulated)
    {
        OverlayVideoClip o = MakeOverlay("ovl-1", 1.0, 2.0);
        o.sourceIn100ns = S(0.5);
        o.speed = 2.0;
        EXPECT_EQ(o.SourceTimeAt(S(1.0)), S(0.5));
        EXPECT_EQ(o.SourceTimeAt(S(1.5)), S(1.5));
        EXPECT_EQ(o.SourceTimeAt(S(2.0)), S(2.5));
        EXPECT_EQ(o.SourceTimeAt(S(0.0)), S(0.5));
        EXPECT_EQ(o.SourceTimeAt(S(-3.0)), S(0.5));
        o.speed = 0.25;
        EXPECT_EQ(o.SourceTimeAt(S(2.0)), S(0.75));
    }
    // CopyStickerIntoPackage
    {
        Fixture fx(L"mortalsc_v012_sticker_copy");
        EXPECT_TRUE(fx.ready);
        const fs::path outside = fx.root / L"a.png";
        std::vector<uint8_t> blue = MakeSolidBgra(16, 16, 255, 0, 0);
        EXPECT_TRUE(SaveBgraBufferToPng(blue.data(), 16, 16, PathToUtf8(outside)).Ok());
        bool created = false;
        Result<std::string> r = CopyStickerIntoPackage(PathToUtf8(fx.pkg), PathToUtf8(outside), &created);
        EXPECT_TRUE(r.Ok());
        EXPECT_EQ(r.value, "stickers/a.png");
        EXPECT_TRUE(created);
        EXPECT_TRUE(fs::is_regular_file(fx.pkg / L"stickers" / L"a.png"));
        // Already inside the package: referenced as-is, nothing copied
        created = false;
        r = CopyStickerIntoPackage(PathToUtf8(fx.pkg), PathToUtf8(fx.pkg / L"stickers" / L"a.png"), &created);
        EXPECT_TRUE(r.Ok());
        EXPECT_EQ(r.value, "stickers/a.png");
        EXPECT_FALSE(created);
        // Second external file with a different name lands under stickers/ too
        const fs::path outside2 = fx.root / L"b.png";
        EXPECT_TRUE(SaveBgraBufferToPng(blue.data(), 16, 16, PathToUtf8(outside2)).Ok());
        created = false;
        r = CopyStickerIntoPackage(PathToUtf8(fx.pkg), PathToUtf8(outside2), &created);
        EXPECT_TRUE(r.Ok());
        EXPECT_TRUE(r.value.rfind("stickers/", 0) == 0);
        EXPECT_NE(r.value, "stickers/a.png");
        EXPECT_TRUE(fs::is_regular_file(fx.pkg / PathFromUtf8(r.value)));
        EXPECT_TRUE(created);
        // Errors
        r = CopyStickerIntoPackage(PathToUtf8(fx.pkg), PathToUtf8(fx.root / L"missing.png"), &created);
        EXPECT_FALSE(r.Ok());
        EXPECT_TRUE(Contains(r.error.message, "贴纸图片不存在"));
        EXPECT_FALSE(created);
        r = CopyStickerIntoPackage(PathToUtf8(fx.pkg), "", &created);
        EXPECT_FALSE(r.Ok());
        EXPECT_TRUE(Contains(r.error.message, "贴纸图片路径为空"));
        r = CopyStickerIntoPackage("", PathToUtf8(outside), &created);
        EXPECT_FALSE(r.Ok());
        EXPECT_TRUE(Contains(r.error.message, "工程目录为空"));
    }
}

// ---------------------------------------------------------------------------
// (c) Validation (boundary rejection) through ValidateEditTimeline
// ---------------------------------------------------------------------------
template <typename ClipT, typename Mutate>
std::string ProblemsWith(const EditTimeline& base, std::vector<ClipT> VisualTrack::*member, ClipT clip, Mutate mutate) {
    mutate(clip);
    EditTimeline tl = base;
    (tl.visual.*member).push_back(clip);
    return JoinMessages(ValidateEditTimeline(tl));
}

void TestValidation() {
    ++g_testCases;
    const EditTimeline base = PaperTimeline(4.0);
    auto memberOf = [](auto member) { return member; };
    (void)memberOf;

    auto blurProblem = [&](BlurRegionClip c, auto mutate) {
        return ProblemsWith(base, &VisualTrack::blurRegions, c, mutate);
    };
    auto spotProblem = [&](SpotlightClip c, auto mutate) {
        return ProblemsWith(base, &VisualTrack::spotlights, c, mutate);
    };
    auto ovlProblem = [&](OverlayVideoClip c, auto mutate) {
        return ProblemsWith(base, &VisualTrack::overlays, c, mutate);
    };
    auto stkProblem = [&](StickerClip c, auto mutate) {
        return ProblemsWith(base, &VisualTrack::stickers, c, mutate);
    };

    // A valid set validates clean
    {
        EditTimeline tl = base;
        tl.visual.overlaysAboveCamera = true;
        tl.visual.blurRegions.push_back(MakeBlur("blur-1", 0.0, 4.0, 3));
        tl.visual.spotlights.push_back(MakeSpot("spot-1", 0.5, 3.0, 3));
        tl.visual.overlays.push_back(MakeOverlay("ovl-1", 0.0, 4.0, 3));
        tl.visual.stickers.push_back(MakeSticker("stk-1", 0.0, 4.0, 3));
        EXPECT_TRUE(ValidateEditTimeline(tl).empty());
    }
    // Fully populated extremes validate clean
    {
        EditTimeline tl = base;
        BlurRegionClip b = MakeBlur("blur-1", 0.0, 4.0, 3);
        b.rect = NormalizedRect2D{0.0, 0.0, 1.0, 1.0};
        b.cornerRadius = 1.0;
        b.blurStrength = 1.0;
        b.fadeIn100ns = kVisualMaxFade100ns;
        b.fadeOut100ns = kVisualMaxFade100ns;
        tl.visual.blurRegions.push_back(b);
        SpotlightClip s = MakeSpot("spot-1", 0.0, 4.0, 0);
        s.cornerRadius = 0.0;
        s.dimming = 1.0;
        s.concentration = 1.0;
        tl.visual.spotlights.push_back(s);
        OverlayVideoClip o = MakeOverlay("ovl-1", 0.0, 4.0, 3);
        o.rect = NormalizedRect2D{0.9, 0.9, 0.3, 0.3};   // canvas space: may exceed the canvas
        o.opacity = 1.0;
        o.volume = 0.0;
        o.speed = 4.0;
        o.mask = OverlayMaskShape::Rounded;
        o.maskCornerRadius = 1.0;
        tl.visual.overlays.push_back(o);
        StickerClip k = MakeSticker("stk-1", 0.0, 4.0, 1);
        k.rect = NormalizedRect2D{-1.0, -1.0, 5.0, 5.0};
        k.rotationDeg = -360.0;
        k.strokeWidth = 64.0;
        k.shadow = 1.0;
        k.backdropBlur = 1.0;
        k.hideLayersBelow = true;
        k.enterDuration100ns = kVisualMaxAnimDuration100ns;
        k.exitDuration100ns = kVisualMaxAnimDuration100ns;
        tl.visual.stickers.push_back(k);
        tl.visual.overlaysAboveCamera = true;
        EXPECT_TRUE(JoinMessages(ValidateEditTimeline(tl)) == "");
    }

    // Common
    EXPECT_TRUE(Contains(blurProblem(MakeBlur("blur-1", 0.0, 0.0), [](BlurRegionClip&) {}), "时长无效"));
    EXPECT_TRUE(Contains(blurProblem(MakeBlur("blur-1", 1.0, 5.0), [](BlurRegionClip&) {}), "超出时间线末尾"));
    EXPECT_TRUE(Contains(spotProblem(MakeSpot("spot-1", 0.0, 1.0, 4), [](SpotlightClip&) {}), "图层索引必须在 [0, 3] 内"));
    EXPECT_TRUE(Contains(spotProblem(MakeSpot("spot-1", 0.0, 1.0, -1), [](SpotlightClip&) {}), "图层索引必须在"));
    EXPECT_TRUE(Contains(blurProblem(MakeBlur("blur-1", 0.0, 1.0), [](BlurRegionClip& c) { c.rect = NormalizedRect2D{0.9, 0.9, 0.3, 0.3}; }), "必须位于源画面"));
    EXPECT_TRUE(Contains(spotProblem(MakeSpot("spot-1", 0.0, 1.0), [](SpotlightClip& c) { c.rect = NormalizedRect2D{-0.1, 0.0, 0.5, 0.5}; }), "必须位于源画面"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.fadeIn100ns = kVisualMaxFade100ns + 1; }), "淡入/淡出时长必须在"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0), [](StickerClip& c) { c.fadeOut100ns = -1; }), "淡入/淡出时长必须在"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", -1.0, 1.0), [](StickerClip&) {}), "起点不能为负数"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("", 0.0, 1.0), [](OverlayVideoClip&) {}), "ID 不能为空"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("clip-1", 0.0, 1.0), [](StickerClip&) {}), "ID 重复：clip-1"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("src-1", 0.0, 1.0), [](OverlayVideoClip&) {}), "ID 重复：src-1"));
    // Family specific
    EXPECT_TRUE(Contains(blurProblem(MakeBlur("blur-1", 0.0, 1.0), [](BlurRegionClip& c) { c.cornerRadius = 1.2; }), "圆角"));
    EXPECT_TRUE(Contains(spotProblem(MakeSpot("spot-1", 0.0, 1.0), [](SpotlightClip& c) { c.cornerRadius = 2.0; }), "圆角"));
    EXPECT_TRUE(Contains(blurProblem(MakeBlur("blur-1", 0.0, 1.0), [](BlurRegionClip& c) { c.blurStrength = -0.1; }), "模糊强度"));
    EXPECT_TRUE(Contains(spotProblem(MakeSpot("spot-1", 0.0, 1.0), [](SpotlightClip& c) { c.dimming = 1.5; }), "压暗"));
    EXPECT_TRUE(Contains(spotProblem(MakeSpot("spot-1", 0.0, 1.0), [](SpotlightClip& c) { c.concentration = -1.0; }), "聚光度"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0, 0, ""), [](OverlayVideoClip&) {}), "缺少媒体来源"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0, 0, "src-none"), [](OverlayVideoClip&) {}), "引用了不存在的媒体来源"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.sourceIn100ns = -1; }), "源入点为负数"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.speed = 5.0; }), "速度必须在 [0.250000, 4.000000] 范围内"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.speed = 0.2; }), "速度必须在"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.opacity = 2.0; }), "不透明度"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.volume = -1.0; }), "音量"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.maskCornerRadius = 1.5; }), "蒙版圆角"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.mask = static_cast<OverlayMaskShape>(3); }), "蒙版形状无效"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.rect.width = 0.0; }), "区域无效"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.rect.left = std::numeric_limits<double>::quiet_NaN(); }), "区域无效"));
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.rect.left = 11.0; }), "区域无效"));
    // Width / height are bounded like the offsets (10x the canvas).
    EXPECT_TRUE(Contains(ovlProblem(MakeOverlay("ovl-1", 0.0, 1.0), [](OverlayVideoClip& c) { c.rect.width = 10.5; }), "区域无效"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0), [](StickerClip& c) { c.rect.height = 1e9; }), "区域无效"));
    EXPECT_FALSE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0), [](StickerClip& c) { c.rect.width = 10.0; c.rect.height = 10.0; }), "区域无效"));
    // The end check is overflow safe: start + duration cannot wrap int64.
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0), [](StickerClip& c) { c.start100ns = INT64_MAX - 1; }), "超出时间线末尾"));
    EXPECT_TRUE(Contains(blurProblem(MakeBlur("blur-1", 0.0, 1.0), [](BlurRegionClip& c) { c.start100ns = INT64_MAX; }), "超出时间线末尾"));
    // An empty timeline cannot carry a visual clip at all.
    {
        EditTimeline empty{};
        empty.schemaVersion = kCurrentEditTimelineSchemaVersion;
        empty.visual.blurRegions.push_back(MakeBlur("blur-1", 0.0, 1.0));
        EXPECT_TRUE(Contains(JoinMessages(ValidateEditTimeline(empty)), "所在时间线为空"));
        EditTimeline empty2 = empty;
        empty2.visual.blurRegions.clear();
        empty2.visual.stickers.push_back(MakeSticker("stk-1", 0.0, 1.0));
        EXPECT_TRUE(Contains(JoinMessages(ValidateEditTimeline(empty2)), "所在时间线为空"));
        // A zero-length clip on an empty timeline reports both problems.
        empty2.visual.stickers[0].duration100ns = 0;
        const std::string both = JoinMessages(ValidateEditTimeline(empty2));
        EXPECT_TRUE(Contains(both, "时长无效"));
        EXPECT_TRUE(Contains(both, "所在时间线为空"));
    }
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0, 0, ""), [](StickerClip&) {}), "图片路径无效"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0, 0, "../x.png"), [](StickerClip&) {}), "图片路径无效"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0, 0, "C:/x.png"), [](StickerClip&) {}), "图片路径无效"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0), [](StickerClip& c) { c.rotationDeg = 361.0; }), "旋转角度"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0), [](StickerClip& c) { c.strokeWidth = 65.0; }), "描边宽度"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0), [](StickerClip& c) { c.shadow = 1.5; }), "阴影"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0), [](StickerClip& c) { c.backdropBlur = -0.2; }), "背景模糊"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0), [](StickerClip& c) { c.enterAnimation = static_cast<StickerAnimation>(12); }), "入场/出场动画无效"));
    EXPECT_TRUE(Contains(stkProblem(MakeSticker("stk-1", 0.0, 1.0), [](StickerClip& c) { c.enterDuration100ns = kVisualMaxAnimDuration100ns + 1; }), "动画时长必须在"));
    // A duplicate id only reports once per family but validation still finds it
    {
        EditTimeline tl = base;
        tl.visual.blurRegions.push_back(MakeBlur("dup", 0.0, 1.0));
        tl.visual.blurRegions.push_back(MakeBlur("dup", 1.0, 1.0));
        const std::string all = JoinMessages(ValidateEditTimeline(tl));
        EXPECT_TRUE(Contains(all, "模糊区域片段 ID 重复：dup"));
    }
}

// ---------------------------------------------------------------------------
// (d) JSON persistence (schema 5, backward compatible)
// ---------------------------------------------------------------------------
std::string ReplaceAll(std::string text, const std::string& from, const std::string& to) {
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

void TestJsonPersistence() {
    ++g_testCases;
    // Identity: the visual key is omitted, schema is 6
    {
        EditTimeline tl = PaperTimeline(4.0);
        const std::string js = SerializeEditTimelineJson(tl);
        EXPECT_EQ(js.find("\"visual\""), std::string::npos);
        EXPECT_TRUE(Contains(js, "\"schemaVersion\": " + std::to_string(kCurrentEditTimelineSchemaVersion)));
        Result<EditTimeline> back = ParseEditTimelineJson(js);
        EXPECT_TRUE(back.Ok());
        EXPECT_TRUE(IsVisualIdentity(back.value.visual));
    }
    // Full track
    EditTimeline full = PaperTimeline(4.0);
    full.visual.overlaysAboveCamera = true;
    {
        BlurRegionClip b = MakeBlur("blur-1", 1.0, 1.0, 2);
        b.rect = NormalizedRect2D{0.1, 0.2, 0.3, 0.4};
        b.cornerRadius = 0.25;
        b.blurStrength = 0.75;
        b.fadeIn100ns = S(0.2);
        b.fadeOut100ns = S(0.1);
        b.label = "secret";
        full.visual.blurRegions.push_back(b);
        SpotlightClip s = MakeSpot("spot-1", 0.0, 4.0, 0);
        s.rect = NormalizedRect2D{0.3, 0.3, 0.4, 0.4};
        s.cornerRadius = 0.0;
        s.dimming = 0.8;
        s.concentration = 0.2;
        full.visual.spotlights.push_back(s);
        OverlayVideoClip o = MakeOverlay("ovl-1", 0.5, 2.0, 1);
        o.sourceIn100ns = S(0.25);
        o.speed = 1.5;
        o.followMotion = true;
        o.rect = NormalizedRect2D{-0.5, 0.2, 0.3, 0.3};
        o.opacity = 0.5;
        o.volume = 0.25;
        o.mask = OverlayMaskShape::Rounded;
        o.maskCornerRadius = 0.3;
        o.fadeIn100ns = S(0.4);
        full.visual.overlays.push_back(o);
        StickerClip k = MakeSticker("stk-1", 0.0, 2.0, 3);
        k.imagePath = "stickers/logo.png";
        k.followMotion = true;
        k.rect = NormalizedRect2D{0.0, 0.0, 0.25, 0.25};
        k.opacity = 0.9;
        k.rotationDeg = -45.0;
        k.cornerRadius = 0.5;
        k.strokeWidth = 6.0;
        k.strokeColorRgba = 0x80FF8080u;
        k.shadow = 0.4;
        k.backdropBlur = 0.6;
        k.hideLayersBelow = true;
        k.enterAnimation = StickerAnimation::Pop;
        k.exitAnimation = StickerAnimation::SlideLeft;
        k.enterDuration100ns = S(0.25);
        k.exitDuration100ns = S(0.3);
        k.fadeOut100ns = S(0.2);
        full.visual.stickers.push_back(k);
        full.visual.Sort();
    }
    const std::string fullJson = SerializeEditTimelineJson(full);
    EXPECT_TRUE(Contains(fullJson, "\"aboveCamera\": true"));
    EXPECT_TRUE(Contains(fullJson, "\"mask\": \"rounded\""));
    EXPECT_TRUE(Contains(fullJson, "\"enter\": \"pop\""));
    EXPECT_TRUE(Contains(fullJson, "\"exit\": \"slide_left\""));
    EXPECT_TRUE(Contains(fullJson, "\"#80FF8080\""));
    EXPECT_TRUE(Contains(fullJson, "\"image\": \"stickers/logo.png\""));
    EXPECT_TRUE(Contains(fullJson, "\"followMotion\": true"));
    EXPECT_TRUE(Contains(fullJson, "\"hideLayersBelow\": true"));
    {
        Result<EditTimeline> back = ParseEditTimelineJson(fullJson);
        EXPECT_TRUE(back.Ok());
        EXPECT_TRUE(JoinMessages(ValidateEditTimeline(back.value)) == "");
        // Every field survives
        EXPECT_TRUE(back.value.visual.overlaysAboveCamera);
        EXPECT_EQ(back.value.visual.blurRegions.size(), size_t(1));
        const BlurRegionClip& b = back.value.visual.blurRegions[0];
        EXPECT_EQ(b.id, "blur-1");
        EXPECT_EQ(b.track, 2);
        EXPECT_EQ(b.start100ns, S(1.0));
        EXPECT_EQ(b.duration100ns, S(1.0));
        EXPECT_NEAR(b.rect.left, 0.1, 1e-12);
        EXPECT_NEAR(b.rect.height, 0.4, 1e-12);
        EXPECT_NEAR(b.cornerRadius, 0.25, 1e-12);
        EXPECT_NEAR(b.blurStrength, 0.75, 1e-12);
        EXPECT_EQ(b.fadeIn100ns, S(0.2));
        EXPECT_EQ(b.label, "secret");
        const SpotlightClip& s = back.value.visual.spotlights[0];
        EXPECT_NEAR(s.dimming, 0.8, 1e-12);
        EXPECT_NEAR(s.concentration, 0.2, 1e-12);
        const OverlayVideoClip& o = back.value.visual.overlays[0];
        EXPECT_EQ(o.sourceId, "src-1");
        EXPECT_EQ(o.sourceIn100ns, S(0.25));
        EXPECT_NEAR(o.speed, 1.5, 1e-12);
        EXPECT_TRUE(o.followMotion);
        EXPECT_NEAR(o.rect.left, -0.5, 1e-12);
        EXPECT_NEAR(o.opacity, 0.5, 1e-12);
        EXPECT_NEAR(o.volume, 0.25, 1e-12);
        EXPECT_EQ(o.mask, OverlayMaskShape::Rounded);
        EXPECT_NEAR(o.maskCornerRadius, 0.3, 1e-12);
        EXPECT_EQ(o.fadeIn100ns, S(0.4));
        const StickerClip& k = back.value.visual.stickers[0];
        EXPECT_EQ(k.imagePath, "stickers/logo.png");
        EXPECT_TRUE(k.followMotion);
        EXPECT_NEAR(k.opacity, 0.9, 1e-12);
        EXPECT_NEAR(k.rotationDeg, -45.0, 1e-12);
        EXPECT_NEAR(k.cornerRadius, 0.5, 1e-12);
        EXPECT_NEAR(k.strokeWidth, 6.0, 1e-12);
        EXPECT_EQ(k.strokeColorRgba, 0x80FF8080u);
        EXPECT_NEAR(k.shadow, 0.4, 1e-12);
        EXPECT_NEAR(k.backdropBlur, 0.6, 1e-12);
        EXPECT_TRUE(k.hideLayersBelow);
        EXPECT_EQ(k.enterAnimation, StickerAnimation::Pop);
        EXPECT_EQ(k.exitAnimation, StickerAnimation::SlideLeft);
        EXPECT_EQ(k.enterDuration100ns, S(0.25));
        EXPECT_EQ(k.exitDuration100ns, S(0.3));
        EXPECT_EQ(k.fadeOut100ns, S(0.2));
        // Byte-stable round trip
        EXPECT_EQ(SerializeEditTimelineJson(back.value), fullJson);
    }
    // Save / load through a package directory
    {
        TempDir tmp(L"mortalsc_v012_json");
        const std::string dir = PathToUtf8(tmp.dir);
        Result<EditTimeline> parsed = ParseEditTimelineJson(fullJson);
        EXPECT_TRUE(SaveEditTimeline(dir, parsed.value).Ok());
        EXPECT_TRUE(HasEditTimelineFile(dir));
        Result<EditTimeline> loaded = LoadEditTimeline(dir);
        EXPECT_TRUE(loaded.Ok());
        EXPECT_EQ(loaded.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_FALSE(loaded.value.derivedFromLegacyProject);
        EXPECT_EQ(SerializeEditTimelineJson(loaded.value), fullJson);
    }
    // Schema 1..5 files with a visual block load, upgrade to the current version and reserialize identically
    const std::string schemaKey = "\"schemaVersion\": " + std::to_string(kCurrentEditTimelineSchemaVersion);
    for (int v = 1; v < kCurrentEditTimelineSchemaVersion; ++v) {
        const std::string older = ReplaceAll(fullJson, schemaKey, "\"schemaVersion\": " + std::to_string(v));
        Result<EditTimeline> o = ParseEditTimelineJson(older);
        EXPECT_TRUE(o.Ok());
        EXPECT_EQ(o.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_TRUE(IsAudioIdentity(o.value.audio));
        EXPECT_TRUE(IsSubtitleTrackIdentity(o.value.subtitles));
        EXPECT_EQ(SerializeEditTimelineJson(o.value), fullJson);
    }
    // Future schema is refused
    {
        const std::string newer = ReplaceAll(fullJson, schemaKey, "\"schemaVersion\": " + std::to_string(kCurrentEditTimelineSchemaVersion + 1));
        Result<EditTimeline> s6 = ParseEditTimelineJson(newer);
        EXPECT_FALSE(s6.Ok());
        EXPECT_EQ(s6.error.code, ErrorCode::SchemaUnsupported);
    }
    // Malformed visual blocks
    auto bad = [](const std::string& visualJson, const std::string& needle) {
        Result<EditTimeline> r = ParseEditTimelineJson(
            "{\"schemaVersion\": " + std::to_string(kCurrentEditTimelineSchemaVersion) + ", \"sources\": [], \"clips\": [], \"markers\": [], \"visual\": " + visualJson + "}");
        EXPECT_FALSE(r.Ok());
        EXPECT_EQ(r.error.code, ErrorCode::InvalidArgument);
        EXPECT_TRUE(Contains(r.error.message, "edit_timeline.json 内容无效："));
        EXPECT_TRUE(Contains(r.error.message, needle));
    };
    bad("1", "visual 字段必须是对象");
    bad("{\"blurRegions\": 1}", "visual.blurRegions 必须是数组");
    bad("{\"spotlights\": [1]}", "visual.spotlights 元素必须是对象");
    bad("{\"aboveCamera\": 1}", "'aboveCamera' 必须为布尔值");
    bad("{\"blurRegions\": [{\"id\": 5}]}", "'id' 必须为字符串");
    bad("{\"overlays\": [{\"track\": 1.5}]}", "'track' 必须为整数");
    bad("{\"blurRegions\": [{\"blurStrength\": \"x\"}]}", "'blurStrength' 必须为有限数值");
    bad("{\"overlays\": [{\"mask\": \"hexagon\"}]}", "'mask' 枚举值无效");
    bad("{\"stickers\": [{\"strokeColor\": \"red\"}]}", "'strokeColor' 颜色格式无效");
    bad("{\"stickers\": [{\"enter\": \"wiggle\"}]}", "'enter' 枚举值无效");
    bad("{\"blurRegions\": [{\"rect\": 1}]}", "rect 必须为对象");
    bad("{\"stickers\": [{\"rect\": {\"width\": \"a\"}}]}", "'width' 必须为有限数值");
    // ParseVisualTrackJson directly
    {
        JsonValue parsed{};
        EXPECT_TRUE(ParseJson("{\"aboveCamera\": true, \"stickers\": [{\"id\": \"stk-9\", \"start100ns\": 5, \"duration100ns\": 100, \"image\": \"stickers/x.webp\"}]}", parsed));
        Result<VisualTrack> v = ParseVisualTrackJson(parsed);
        EXPECT_TRUE(v.Ok());
        EXPECT_TRUE(v.value.overlaysAboveCamera);
        EXPECT_EQ(v.value.stickers.size(), size_t(1));
        EXPECT_EQ(v.value.stickers[0].start100ns, 5);
        EXPECT_EQ(v.value.stickers[0].enterAnimation, StickerAnimation::Fade);
    }
    // Summary strings
    {
        VisualTrack v{};
        EXPECT_EQ(FormatVisualSummary(v), "视觉 默认");
        v.blurRegions.push_back(MakeBlur("blur-1", 0.0, 1.0));
        EXPECT_TRUE(Contains(FormatVisualSummary(v), "模糊=1"));
        EXPECT_TRUE(Contains(FormatVisualSummary(v), "聚光灯=0"));
        EXPECT_FALSE(Contains(FormatVisualSummary(v), "图层在"));
        v.spotlights.push_back(MakeSpot("spot-1", 0.0, 1.0));
        EXPECT_TRUE(Contains(FormatVisualSummary(v), "聚光灯=1"));
        v.overlays.push_back(MakeOverlay("ovl-1", 0.0, 1.0));
        EXPECT_TRUE(Contains(FormatVisualSummary(v), "画中画=1"));
        EXPECT_TRUE(Contains(FormatVisualSummary(v), "图层在摄像头下方"));
        v.overlaysAboveCamera = true;
        EXPECT_TRUE(Contains(FormatVisualSummary(v), "图层在摄像头上方"));
        v.stickers.push_back(MakeSticker("stk-1", 0.0, 1.0));
        EXPECT_TRUE(Contains(FormatVisualSummary(v), "贴纸=1"));
    }
}

// ---------------------------------------------------------------------------
// (e) Canvas snapping & free-layer assignment
// ---------------------------------------------------------------------------
void TestCanvasSnap() {
    ++g_testCases;
    // AssignLowestFreeTrack
    {
        std::vector<std::vector<std::pair<int64_t, int64_t>>> tracks(static_cast<size_t>(kVisualMaxTracks));
        EXPECT_EQ(AssignLowestFreeTrack(S(0.0), S(1.0), tracks), 0);
        tracks[0].push_back({S(0.0), S(1.0)});
        EXPECT_EQ(AssignLowestFreeTrack(S(1.0), S(2.0), tracks), 0);   // touching is free
        EXPECT_EQ(AssignLowestFreeTrack(S(0.5), S(1.5), tracks), 1);   // overlap -> next layer
        tracks[0].push_back({S(1.0), S(3.0)});
        tracks[1].push_back({S(0.0), S(3.0)});
        tracks[2].push_back({S(0.5), S(3.0)});
        EXPECT_EQ(AssignLowestFreeTrack(S(1.0), S(2.0), tracks), 3);   // layers 0-2 busy, 3 free
        tracks[3].push_back({S(1.5), S(3.0)});
        EXPECT_EQ(AssignLowestFreeTrack(S(1.0), S(2.0), tracks), 3);   // all busy -> last layer
        EXPECT_EQ(AssignLowestFreeTrack(S(0.0), S(0.5), tracks), 2);   // free again before 0.5 on layer 2
        EXPECT_EQ(AssignLowestFreeTrack(S(1.0), S(2.0), {}), 0);       // degenerate
    }
    // ComputeCanvasSnap: rect 0.305..0.705 -> centre 0.505 snaps to 0.5 (left 0.30); y 0.2..0.4 has no guide
    {
        CanvasSnapResult r = ComputeCanvasSnap(NormalizedRect2D{0.305, 0.2, 0.4, 0.2}, CanvasSnapGuides{});
        EXPECT_TRUE(r.snappedX);
        EXPECT_FALSE(r.snappedY);
        EXPECT_NEAR(r.rect.left, 0.30, 1e-12);
        EXPECT_NEAR(r.rect.CenterX(), 0.5, 1e-12);
        EXPECT_EQ(r.hitVertical.size(), size_t(1));
        EXPECT_NEAR(r.hitVertical[0], 0.5, 1e-12);
        EXPECT_EQ(r.hitHorizontal.size(), size_t(0));
    }
    // Right edge wins when it is closer (0.703 -> 0.703 guide; left 0.303 vs guide 0.5 is 0.197 away)
    {
        CanvasSnapGuides g;
        g.vertical.push_back(0.703);
        CanvasSnapResult r = ComputeCanvasSnap(NormalizedRect2D{0.305, 0.2, 0.4, 0.2}, g);
        EXPECT_TRUE(r.snappedX);
        EXPECT_NEAR(r.rect.left, 0.303, 1e-12);
        EXPECT_NEAR(r.hitVertical[0], 0.703, 1e-12);
    }
    // Threshold semantics
    {
        const NormalizedRect2D rc{0.305, 0.2, 0.4, 0.2};
        CanvasSnapGuides none;
        EXPECT_FALSE(ComputeCanvasSnap(rc, none, 0.0).snappedX);          // 0 = off (Alt)
        EXPECT_FALSE(ComputeCanvasSnap(rc, none, 0.004).snappedX);        // 0.005 away from both 0.30 / 0.5
        CanvasSnapGuides g;
        g.vertical.push_back(0.703);
        EXPECT_TRUE(ComputeCanvasSnap(rc, g, 0.004).snappedX);            // right edge 0.002 from the guide
        EXPECT_TRUE(ComputeCanvasSnap(rc, none, -0.01).snappedX);         // negative = abs()
        EXPECT_FALSE(ComputeCanvasSnap(rc, none, std::numeric_limits<double>::quiet_NaN()).snappedX);
        EXPECT_FALSE(ComputeCanvasSnap(NormalizedRect2D{0.32, 0.2, 0.4, 0.2}, none).snappedX);
        EXPECT_FALSE(ComputeCanvasSnap(NormalizedRect2D{0.32, 0.2, 0.4, 0.2}, none).snappedY);
        // Centre x 0.52 is 0.02 away from 0.5: outside the default 0.01 threshold
        EXPECT_FALSE(ComputeCanvasSnap(NormalizedRect2D{0.32, 0.2, 0.4, 0.2}, CanvasSnapGuides{}).snappedX);
        // Centre x exactly on 0.5 (0.3 + 0.2): snapped with zero delta, hit recorded, y untouched
        CanvasSnapResult c = ComputeCanvasSnap(NormalizedRect2D{0.3, 0.2, 0.4, 0.2}, CanvasSnapGuides{});
        EXPECT_TRUE(c.snappedX);
        EXPECT_NEAR(c.rect.left, 0.3, 1e-12);
        EXPECT_NEAR(c.rect.CenterX(), 0.5, 1e-12);
        EXPECT_EQ(c.hitVertical.size(), size_t(1));
        EXPECT_NEAR(c.hitVertical[0], 0.5, 1e-12);
        EXPECT_FALSE(c.snappedY);
        EXPECT_NEAR(c.rect.top, 0.2, 1e-12);
    }
    // CollectCanvasSnapGuides
    {
        EditTimeline tl = PaperTimeline(4.0);
        tl.visual.blurRegions.push_back(MakeBlur("blur-1", 0.0, 1.0));
        tl.visual.blurRegions[0].rect = NormalizedRect2D{0.3, 0.3, 0.4, 0.4};
        tl.visual.spotlights.push_back(MakeSpot("spot-1", 0.0, 1.0));
        tl.visual.spotlights[0].rect = NormalizedRect2D{0.5, 0.1, 0.2, 0.2};
        tl.visual.overlays.push_back(MakeOverlay("ovl-1", 0.0, 1.0));
        tl.visual.overlays[0].rect = NormalizedRect2D{0.1, 0.1, 0.2, 0.2};
        tl.visual.overlays[0].followMotion = false;
        tl.visual.stickers.push_back(MakeSticker("stk-1", 0.0, 1.0));
        tl.visual.stickers[0].rect = NormalizedRect2D{0.7, 0.7, 0.2, 0.2};
        tl.visual.stickers[0].followMotion = true;

        CanvasSnapGuides g = CollectCanvasSnapGuides(tl, VisualClipFamily::Blur, "", true);
        // blur-1: x 0.3/0.5/0.7, y 0.3/0.5/0.7 ; spot-1: x 0.5/0.6/0.7, y 0.1/0.2/0.3 (deduped + sorted)
        EXPECT_EQ(g.vertical.size(), size_t(4));     // 0.3 0.5 0.6 0.7
        EXPECT_EQ(g.horizontal.size(), size_t(5));   // 0.1 0.2 0.3 0.5 0.7
        EXPECT_NEAR(g.vertical[0], 0.3, 1e-12);
        EXPECT_NEAR(g.vertical[1], 0.5, 1e-12);
        EXPECT_NEAR(g.vertical[2], 0.6, 1e-12);
        EXPECT_NEAR(g.vertical[3], 0.7, 1e-12);
        EXPECT_NEAR(g.horizontal[0], 0.1, 1e-12);
        EXPECT_NEAR(g.horizontal[1], 0.2, 1e-12);
        EXPECT_NEAR(g.horizontal[2], 0.3, 1e-12);
        EXPECT_NEAR(g.horizontal[3], 0.5, 1e-12);
        EXPECT_NEAR(g.horizontal[4], 0.7, 1e-12);
        // Excluding the dragged clip
        g = CollectCanvasSnapGuides(tl, VisualClipFamily::Blur, "blur-1", true);
        EXPECT_EQ(g.vertical.size(), size_t(3));
        EXPECT_EQ(g.horizontal.size(), size_t(3));
        EXPECT_NEAR(g.vertical[0], 0.5, 1e-12);
        EXPECT_NEAR(g.vertical[2], 0.7, 1e-12);
        EXPECT_NEAR(g.horizontal[2], 0.3, 1e-12);
        // Overlay family, canvas space: ovl-1 only (stk-1 follows motion)
        g = CollectCanvasSnapGuides(tl, VisualClipFamily::Overlay, "", false);
        EXPECT_EQ(g.vertical.size(), size_t(3));
        EXPECT_NEAR(g.vertical[0], 0.1, 1e-12);
        EXPECT_NEAR(g.vertical[1], 0.2, 1e-12);
        EXPECT_NEAR(g.vertical[2], 0.3, 1e-12);
        // Sticker family, source space: stk-1 only
        g = CollectCanvasSnapGuides(tl, VisualClipFamily::Sticker, "", true);
        EXPECT_EQ(g.vertical.size(), size_t(3));
        EXPECT_NEAR(g.vertical[0], 0.7, 1e-12);
        EXPECT_NEAR(g.vertical[1], 0.8, 1e-12);
        EXPECT_NEAR(g.vertical[2], 0.9, 1e-12);
        EXPECT_EQ(g.horizontal.size(), size_t(3));
    }
    // ComputeCanvasEdgeSnap: only the dragged edges move; the opposite edges
    // stay exactly where they are (the width / height absorb the snap).
    {
        const CanvasSnapGuides none{};
        // Right handle: right edge 0.705 -> 0.7 guide; left edge 0.3 untouched.
        CanvasSnapGuides g;
        g.vertical.push_back(0.7);
        CanvasSnapResult r = ComputeCanvasEdgeSnap(NormalizedRect2D{0.3, 0.2, 0.405, 0.2}, g, false, true, false, false);
        EXPECT_TRUE(r.snappedX);
        EXPECT_FALSE(r.snappedY);
        EXPECT_NEAR(r.rect.left, 0.3, 1e-12);
        EXPECT_NEAR(r.rect.Right(), 0.7, 1e-12);
        EXPECT_NEAR(r.rect.width, 0.4, 1e-12);
        EXPECT_NEAR(r.rect.top, 0.2, 1e-12);
        EXPECT_EQ(r.hitVertical.size(), size_t(1));
        // Left handle: left edge 0.305 -> canvas edge 0.0 is 0.305 away (no), centre 0.5 no;
        // with a guide at 0.3 it snaps and the right edge stays at 0.705.
        g.vertical.clear();
        g.vertical.push_back(0.3);
        r = ComputeCanvasEdgeSnap(NormalizedRect2D{0.305, 0.2, 0.4, 0.2}, g, true, false, false, false);
        EXPECT_TRUE(r.snappedX);
        EXPECT_NEAR(r.rect.left, 0.3, 1e-12);
        EXPECT_NEAR(r.rect.Right(), 0.705, 1e-12);
        EXPECT_NEAR(r.rect.width, 0.405, 1e-12);
        // The rect centre is never a candidate for an edge handle: a 0.405-wide
        // box at left 0.3 has centre 0.5025 (within threshold of 0.5) but must not move.
        r = ComputeCanvasEdgeSnap(NormalizedRect2D{0.3, 0.2, 0.405, 0.2}, none, true, false, false, false);
        EXPECT_FALSE(r.snappedX);
        EXPECT_NEAR(r.rect.left, 0.3, 1e-12);
        EXPECT_NEAR(r.rect.width, 0.405, 1e-12);
        // Bottom-right corner: right -> 1.0 and bottom -> 0.5 guide; left / top fixed.
        CanvasSnapGuides gh;
        gh.horizontal.push_back(0.5);
        r = ComputeCanvasEdgeSnap(NormalizedRect2D{0.3, 0.2, 0.695, 0.295}, gh, false, true, false, true);
        EXPECT_TRUE(r.snappedX);
        EXPECT_TRUE(r.snappedY);
        EXPECT_NEAR(r.rect.left, 0.3, 1e-12);
        EXPECT_NEAR(r.rect.top, 0.2, 1e-12);
        EXPECT_NEAR(r.rect.Right(), 1.0, 1e-12);
        EXPECT_NEAR(r.rect.Bottom(), 0.5, 1e-12);
        EXPECT_NEAR(r.rect.width, 0.7, 1e-12);
        EXPECT_NEAR(r.rect.height, 0.3, 1e-12);
        // Top-left corner to the canvas origin.
        r = ComputeCanvasEdgeSnap(NormalizedRect2D{0.006, 0.006, 0.5, 0.8}, none, true, false, true, false);
        EXPECT_TRUE(r.snappedX);
        EXPECT_TRUE(r.snappedY);
        EXPECT_NEAR(r.rect.left, 0.0, 1e-12);
        EXPECT_NEAR(r.rect.top, 0.0, 1e-12);
        EXPECT_NEAR(r.rect.width, 0.506, 1e-12);
        EXPECT_NEAR(r.rect.height, 0.806, 1e-12);
        // Off: no edge selected, threshold 0, NaN threshold.
        r = ComputeCanvasEdgeSnap(NormalizedRect2D{0.305, 0.2, 0.4, 0.2}, g, false, false, false, false);
        EXPECT_FALSE(r.snappedX);
        EXPECT_NEAR(r.rect.left, 0.305, 1e-12);
        r = ComputeCanvasEdgeSnap(NormalizedRect2D{0.305, 0.2, 0.4, 0.2}, g, true, false, false, false, 0.0);
        EXPECT_FALSE(r.snappedX);
        r = ComputeCanvasEdgeSnap(NormalizedRect2D{0.305, 0.2, 0.4, 0.2}, g, true, false, false, false,
                                  std::numeric_limits<double>::quiet_NaN());
        EXPECT_FALSE(r.snappedX);
    }
}

// ---------------------------------------------------------------------------
// (f) One-click layer organization
// ---------------------------------------------------------------------------
void TestOrganizeLayers() {
    ++g_testCases;
    EditTimeline base = PaperTimeline(4.0);
    EditTimeline tl = base;
    tl.visual.overlays.push_back(MakeOverlay("ovl-a", 0.0, 3.0, 3));
    tl.visual.overlays.push_back(MakeOverlay("ovl-b", 1.0, 2.0, 2));
    tl.visual.overlays.push_back(MakeOverlay("ovl-d", 1.0, 2.0, 0));
    tl.visual.overlays.push_back(MakeOverlay("ovl-c", 2.0, 2.0, 1));
    tl.visual.blurRegions.push_back(MakeBlur("blur-y", 0.0, 2.0, 0));
    tl.visual.blurRegions.push_back(MakeBlur("blur-z", 0.0, 2.0, 2));
    tl.visual.Sort();
    size_t changed = 0;
    Result<EditTimeline> r = OrganizeVisualLayers(tl, &changed);
    EXPECT_TRUE(r.Ok());
    // Processed in (start asc, duration desc, id) order: a[0,3) -> 0 ; b[1,3) -> 1 ;
    // d[1,3) -> 2 ; c[2,4) overlaps a/b/d -> 3. All four changed + blur-z 2 -> 1.
    EXPECT_EQ(changed, size_t(5));
    EXPECT_EQ(r.value.visual.FindOverlay("ovl-a")->track, 0);
    EXPECT_EQ(r.value.visual.FindOverlay("ovl-b")->track, 1);
    EXPECT_EQ(r.value.visual.FindOverlay("ovl-d")->track, 2);
    EXPECT_EQ(r.value.visual.FindOverlay("ovl-c")->track, 3);
    EXPECT_EQ(r.value.visual.FindBlurRegion("blur-y")->track, 0);
    EXPECT_EQ(r.value.visual.FindBlurRegion("blur-z")->track, 1);
    EXPECT_EQ(r.value.visual.overlays[0].id, "ovl-a");
    EXPECT_EQ(r.value.visual.overlays[1].id, "ovl-b");
    EXPECT_EQ(r.value.visual.overlays[2].id, "ovl-d");
    EXPECT_EQ(r.value.visual.overlays[3].id, "ovl-c");
    EXPECT_EQ(r.value.visual.blurRegions[0].id, "blur-y");
    // Input untouched
    EXPECT_EQ(tl.visual.FindOverlay("ovl-a")->track, 3);
    EXPECT_EQ(tl.visual.FindBlurRegion("blur-z")->track, 2);
    // Idempotent
    size_t changed2 = 999;
    Result<EditTimeline> r2 = OrganizeVisualLayers(r.value, &changed2);
    EXPECT_TRUE(r2.Ok());
    EXPECT_EQ(changed2, size_t(0));
    EXPECT_EQ(SerializeEditTimelineJson(r2.value), SerializeEditTimelineJson(r.value));
    // Five overlapping stickers stack on 4 layers (the 5th reuses the last)
    {
        EditTimeline t5 = base;
        for (int i = 0; i < 5; ++i) {
            t5.visual.stickers.push_back(MakeSticker("stk-" + std::to_string(i), 0.0, 2.0, 0));
        }
        size_t ch = 0;
        Result<EditTimeline> o = OrganizeVisualLayers(t5, &ch);
        EXPECT_TRUE(o.Ok());
        EXPECT_EQ(ch, size_t(4));
        EXPECT_EQ(o.value.visual.FindSticker("stk-0")->track, 0);
        EXPECT_EQ(o.value.visual.FindSticker("stk-1")->track, 1);
        EXPECT_EQ(o.value.visual.FindSticker("stk-2")->track, 2);
        EXPECT_EQ(o.value.visual.FindSticker("stk-3")->track, 3);
        EXPECT_EQ(o.value.visual.FindSticker("stk-4")->track, 3);
        EXPECT_TRUE(o.value.visual.MaxTrackInUse(VisualClipFamily::Sticker) <= kVisualMaxTracks - 1);
    }
    // Empty timeline: no-op
    {
        size_t ch = 0;
        Result<EditTimeline> e = OrganizeVisualLayers(base, &ch);
        EXPECT_TRUE(e.Ok());
        EXPECT_EQ(ch, size_t(0));
        EXPECT_TRUE(IsVisualIdentity(e.value.visual));
    }
}

// ---------------------------------------------------------------------------
// (g) Per-frame evaluation (fades, z-order, hide-layers-below, animations)
// ---------------------------------------------------------------------------
void TestEvaluateVisualFrame() {
    ++g_testCases;
    EditTimeline base = PaperTimeline(4.0);
    // Blur fades (300 ms in/out on [1, 3))
    {
        EditTimeline tl = base;
        BlurRegionClip b = MakeBlur("blur-1", 1.0, 2.0);
        b.fadeIn100ns = S(0.3);
        b.fadeOut100ns = S(0.3);
        b.blurStrength = 0.7;
        tl.visual.blurRegions.push_back(b);
        EXPECT_EQ(EvaluateVisualFrame(tl, S(0.5)).blurs.size(), size_t(0));
        EXPECT_EQ(EvaluateVisualFrame(tl, S(1.0)).blurs.size(), size_t(0));
        EXPECT_EQ(EvaluateVisualFrame(tl, S(3.0)).blurs.size(), size_t(0));
        EXPECT_EQ(EvaluateVisualFrame(tl, S(2.99)).blurs.size(), size_t(1));   // fade 0.0033 > 1e-4
        EXPECT_EQ(EvaluateVisualFrame(tl, S(2.999)).blurs.size(), size_t(0));  // fade 3.3e-5 is dropped
        EvaluatedVisualFrame e = EvaluateVisualFrame(tl, S(1.15));
        EXPECT_TRUE(e.active);
        EXPECT_EQ(e.blurs.size(), size_t(1));
        EXPECT_NEAR(e.blurs[0].fade, 0.5, 1e-9);
        EXPECT_EQ(e.blurs[0].clip, &tl.visual.blurRegions[0]);
        e = EvaluateVisualFrame(tl, S(2.0));
        EXPECT_NEAR(e.blurs[0].fade, 1.0, 1e-12);
        e = EvaluateVisualFrame(tl, S(2.85));
        EXPECT_NEAR(e.blurs[0].fade, 0.5, 1e-9);
        e = EvaluateVisualFrame(tl, S(2.95));
        EXPECT_NEAR(e.blurs[0].fade, 0.07407407407407407, 1e-9);
        // VisualClipFadeAt: both ramps simply extend beyond the clip (0 before
        // the start and after the end); the range check is the caller's job.
        EXPECT_NEAR(VisualClipFadeAt(S(0.0), S(1.0), S(3.0), S(0.3), S(0.3)), 0.0, 1e-12);
        EXPECT_NEAR(VisualClipFadeAt(S(3.5), S(1.0), S(3.0), S(0.3), S(0.3)), 0.0, 1e-12);
        EXPECT_NEAR(VisualClipFadeAt(S(1.15), S(1.0), S(3.0), S(0.3), S(0.3)), 0.5, 1e-9);
        EXPECT_NEAR(VisualClipFadeAt(S(2.0), S(1.0), S(3.0), S(0.3), S(0.3)), 1.0, 1e-12);
        EXPECT_NEAR(VisualClipFadeAt(S(2.0), S(1.0), S(3.0), 0, 0), 1.0, 1e-12);
    }
    // z-order and hideLayersBelow
    {
        EditTimeline tl = base;
        tl.visual.overlays.push_back(MakeOverlay("ovl-1", 0.0, 4.0, 0));
        StickerClip k = MakeSticker("stk-1", 0.0, 4.0, 1);
        k.hideLayersBelow = true;
        tl.visual.stickers.push_back(k);
        EvaluatedVisualFrame e = EvaluateVisualFrame(tl, S(2.0));
        EXPECT_EQ(e.layers.size(), size_t(2));
        EXPECT_EQ(e.layers[0].id, "ovl-1");
        EXPECT_EQ(e.layers[1].id, "stk-1");
        EXPECT_NEAR(e.layers[0].visibility, 0.0, 1e-12);
        EXPECT_NEAR(e.layers[1].visibility, 1.0, 1e-12);
        EXPECT_NEAR(e.cardVisibility, 0.0, 1e-12);
        EXPECT_NEAR(e.cameraVisibility, 1.0, 1e-12);
        EXPECT_FALSE(e.overlaysAboveCamera);
        tl.visual.overlaysAboveCamera = true;
        e = EvaluateVisualFrame(tl, S(2.0));
        EXPECT_TRUE(e.overlaysAboveCamera);
        EXPECT_NEAR(e.cameraVisibility, 0.0, 1e-12);
        // Half opacity -> half hide (the sticker itself stays fully visible; its alpha carries the 0.5)
        auto upd = UpdateStickerClip(tl, [&]() { StickerClip c = tl.visual.stickers[0]; c.opacity = 0.5; return c; }());
        EXPECT_TRUE(upd.Ok());
        e = EvaluateVisualFrame(upd.value, S(2.0));
        EXPECT_NEAR(e.layers[0].visibility, 0.5, 1e-12);
        EXPECT_NEAR(e.layers[1].visibility, 1.0, 1e-12);
        EXPECT_NEAR(e.layers[1].alpha, 0.5, 1e-12);
        EXPECT_NEAR(e.cardVisibility, 0.5, 1e-12);
        EXPECT_NEAR(e.cameraVisibility, 0.5, 1e-12);
        // A followMotion sticker never hides the card
        auto fm = UpdateStickerClip(upd.value, [&]() { StickerClip c = upd.value.visual.stickers[0]; c.followMotion = true; return c; }());
        e = EvaluateVisualFrame(fm.value, S(2.0));
        EXPECT_TRUE(e.layers[1].followMotion);
        EXPECT_NEAR(e.cardVisibility, 1.0, 1e-12);
        EXPECT_NEAR(e.layers[0].visibility, 1.0, 1e-12);
    }
    // Layers outside their range are dropped; alpha 0 dropped
    {
        EditTimeline tl = base;
        OverlayVideoClip o = MakeOverlay("ovl-1", 1.0, 1.0, 0);
        o.fadeIn100ns = S(0.3);
        tl.visual.overlays.push_back(o);
        EXPECT_EQ(EvaluateVisualFrame(tl, S(0.5)).layers.size(), size_t(0));
        EXPECT_EQ(EvaluateVisualFrame(tl, S(1.0)).layers.size(), size_t(0));   // fade 0 at start
        EXPECT_EQ(EvaluateVisualFrame(tl, S(1.5)).layers.size(), size_t(1));
        o.opacity = 0.0;
        tl.visual.overlays[0] = o;
        EXPECT_EQ(EvaluateVisualFrame(tl, S(1.5)).layers.size(), size_t(0));
    }
    // Enter animation (SlideUp, 1 s, rotation 30)
    {
        EditTimeline tl = base;
        StickerClip k = MakeSticker("stk-1", 1.0, 2.0);
        k.enterAnimation = StickerAnimation::SlideUp;
        k.enterDuration100ns = S(1.0);
        k.rotationDeg = 30.0;
        tl.visual.stickers.push_back(k);
        EvaluatedVisualFrame e = EvaluateVisualFrame(tl, S(1.25));
        EXPECT_EQ(e.layers.size(), size_t(1));
        const EvaluatedVisualLayer& L = e.layers[0];
        EXPECT_NEAR(L.animOffsetY, 0.06328125, 1e-12);
        EXPECT_NEAR(L.animOffsetX, 0.0, 1e-12);
        EXPECT_NEAR(L.alpha, 0.5, 1e-12);
        EXPECT_NEAR(L.rotationDeg, 30.0, 1e-12);
        EXPECT_NEAR(L.animScale, 1.0, 1e-12);
        e = EvaluateVisualFrame(tl, S(2.0));    // p == 1 -> identity (exit starts at 2.6)
        EXPECT_NEAR(e.layers[0].animOffsetY, 0.0, 1e-12);
        EXPECT_NEAR(e.layers[0].alpha, 1.0, 1e-12);
        EXPECT_NEAR(e.layers[0].rotationDeg, 30.0, 1e-12);
    }
    // Exit animation (SlideLeft, 1 s, clip [1, 3))
    {
        EditTimeline tl = base;
        StickerClip k = MakeSticker("stk-1", 1.0, 2.0);
        k.enterAnimation = StickerAnimation::None;
        k.exitAnimation = StickerAnimation::SlideLeft;
        k.exitDuration100ns = S(1.0);
        tl.visual.stickers.push_back(k);
        EvaluatedVisualFrame e = EvaluateVisualFrame(tl, S(2.25));   // q = 0.25
        EXPECT_NEAR(e.layers[0].animOffsetX, -0.00234375, 1e-12);
        EXPECT_NEAR(e.layers[0].alpha, 1.0, 1e-12);
        e = EvaluateVisualFrame(tl, S(2.98));                          // q = 0.98 -> p = 0.02 -> alpha 0.04
        EXPECT_NEAR(e.layers[0].alpha, 0.04, 1e-9);
        EXPECT_LT(e.layers[0].alpha, 0.1);
    }
    // Spin: alpha 0 at the very start (dropped), rotating at p = 0.5
    {
        EditTimeline tl = base;
        StickerClip k = MakeSticker("stk-1", 1.0, 2.0);
        k.enterAnimation = StickerAnimation::Spin;
        k.enterDuration100ns = S(1.0);
        k.exitAnimation = StickerAnimation::None;
        tl.visual.stickers.push_back(k);
        EXPECT_EQ(EvaluateVisualFrame(tl, S(1.0)).layers.size(), size_t(0));
        EvaluatedVisualFrame e = EvaluateVisualFrame(tl, S(1.5));
        EXPECT_NEAR(e.layers[0].rotationDeg, 45.0, 1e-9);
        EXPECT_NEAR(e.layers[0].animScale, 0.9125, 1e-12);
        EXPECT_NEAR(e.layers[0].alpha, 1.0, 1e-12);
    }
}

// ---------------------------------------------------------------------------
// (h) Sticker animation math (all 11 kinds)
// ---------------------------------------------------------------------------
void TestStickerAnimations() {
    ++g_testCases;
    const std::array<StickerAnimation, 11> anims = {
        StickerAnimation::Fade, StickerAnimation::Pop, StickerAnimation::SlideUp, StickerAnimation::SlideDown,
        StickerAnimation::SlideLeft, StickerAnimation::SlideRight, StickerAnimation::ZoomIn,
        StickerAnimation::ZoomOut, StickerAnimation::Bounce, StickerAnimation::Spin, StickerAnimation::Flip};
    for (StickerAnimation a : anims) {
        StickerAnimTransform enterEnd = EvaluateStickerAnimation(a, 1.0, false);
        EXPECT_NEAR(enterEnd.offsetX, 0.0, 1e-12);
        EXPECT_NEAR(enterEnd.offsetY, 0.0, 1e-12);
        EXPECT_NEAR(enterEnd.scale, 1.0, 1e-12);
        EXPECT_NEAR(enterEnd.rotationDeg, 0.0, 1e-12);
        EXPECT_NEAR(enterEnd.flipScaleX, 1.0, 1e-12);
        EXPECT_NEAR(enterEnd.alpha, 1.0, 1e-12);
        StickerAnimTransform exitStart = EvaluateStickerAnimation(a, 0.0, true);
        EXPECT_NEAR(exitStart.offsetX, 0.0, 1e-12);
        EXPECT_NEAR(exitStart.offsetY, 0.0, 1e-12);
        EXPECT_NEAR(exitStart.scale, 1.0, 1e-12);
        EXPECT_NEAR(exitStart.alpha, 1.0, 1e-12);
        EXPECT_NEAR(EvaluateStickerAnimation(a, 0.0, false).alpha, 0.0, 1e-12);
        EXPECT_NEAR(EvaluateStickerAnimation(a, 1.0, true).alpha, 0.0, 1e-12);
    }
    // Clamping
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::Fade, 5.0, false).alpha, 1.0, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::Fade, -3.0, false).alpha, 0.0, 1e-12);
    {
        StickerAnimTransform none = EvaluateStickerAnimation(StickerAnimation::None, 0.3, true);
        EXPECT_NEAR(none.alpha, 1.0, 1e-12);
        EXPECT_NEAR(none.scale, 1.0, 1e-12);
        EXPECT_NEAR(none.offsetY, 0.0, 1e-12);
    }
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::Fade, 0.5, false).alpha, 0.5, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::ZoomIn, 0.0, false).scale, 0.2, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::ZoomIn, 0.5, false).scale, 0.9, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::ZoomOut, 0.0, false).scale, 1.8, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::ZoomOut, 1.0, true).scale, 1.8, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::SlideUp, 0.0, false).offsetY, 0.15, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::SlideUp, 1.0, true).offsetY, -0.15, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::SlideDown, 0.0, false).offsetY, -0.15, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::SlideDown, 1.0, true).offsetY, 0.15, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::SlideLeft, 0.0, false).offsetX, 0.15, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::SlideLeft, 1.0, true).offsetX, -0.15, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::SlideRight, 0.0, false).offsetX, -0.15, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::SlideRight, 1.0, true).offsetX, 0.15, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::SlideUp, 0.3, false).offsetX, 0.0, 1e-12);
    {
        StickerAnimTransform sp = EvaluateStickerAnimation(StickerAnimation::Spin, 0.0, false);
        EXPECT_NEAR(sp.rotationDeg, 360.0, 1e-9);
        EXPECT_NEAR(sp.scale, 0.3, 1e-12);
        sp = EvaluateStickerAnimation(StickerAnimation::Spin, 1.0, true);
        EXPECT_NEAR(sp.rotationDeg, -360.0, 1e-9);
    }
    {
        StickerAnimTransform fl = EvaluateStickerAnimation(StickerAnimation::Flip, 0.0, false);
        EXPECT_NEAR(fl.flipScaleX, 0.02, 1e-12);
        EXPECT_NEAR(fl.alpha, 0.0, 1e-12);
        fl = EvaluateStickerAnimation(StickerAnimation::Flip, 0.5, false);
        EXPECT_NEAR(fl.flipScaleX, 0.7071067811865476, 1e-9);
        EXPECT_NEAR(fl.alpha, 0.5, 1e-12);
    }
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::Pop, 0.0, false).scale, 0.5, 1e-12);
    EXPECT_GT(EvaluateStickerAnimation(StickerAnimation::Pop, 0.5, false).scale, 1.0);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::Bounce, 0.0, false).offsetY, 0.12, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::Bounce, 1.0, false).offsetY, 0.0, 1e-12);
    EXPECT_NEAR(EvaluateStickerAnimation(StickerAnimation::Bounce, 1.0 / 2.75, false).offsetY, 0.0, 1e-9);
    EXPECT_GT(EvaluateStickerAnimation(StickerAnimation::Bounce, 0.5, false).offsetY, 0.0);
    EXPECT_LT(EvaluateStickerAnimation(StickerAnimation::Bounce, 0.5, false).offsetY, 0.12);
}

// ---------------------------------------------------------------------------
// (i) Privacy masks (CPU, deterministic)
// ---------------------------------------------------------------------------
void TestPrivacyMasks() {
    ++g_testCases;
    // PrivacyShapeMask: 1 px antialiased edge
    {
        const NormalizedRect2D sq{0.0, 0.0, 20.0, 20.0};
        EXPECT_NEAR(PrivacyShapeMask(sq, 0.0, 10.0, 10.0), 1.0, 1e-12);
        EXPECT_NEAR(PrivacyShapeMask(sq, 0.0, 0.0, 10.0), 0.5, 1e-12);
        EXPECT_NEAR(PrivacyShapeMask(sq, 0.0, -0.5, 10.0), 0.0, 1e-12);
        EXPECT_NEAR(PrivacyShapeMask(sq, 0.0, 20.5, 10.0), 0.0, 1e-12);
        EXPECT_NEAR(PrivacyShapeMask(sq, 0.0, 10.0, 19.75), 0.75, 1e-12);
        // cornerRadius in [0, 0.5) is a fraction of HALF the shorter side
        // (0.3 -> r = 0.6 * 10 = 6 px): the corner tip is cut, the flat part
        // of the edge (|x - cx| <= hx - r) is kept.
        EXPECT_NEAR(PrivacyShapeMask(sq, 0.3, 0.5, 0.5), 0.0, 1e-12);     // rounded corner cuts the tip
        EXPECT_NEAR(PrivacyShapeMask(sq, 0.3, 10.0, 0.5), 1.0, 1e-12);    // but keeps the flat edge
        EXPECT_NEAR(PrivacyShapeMask(sq, 0.3, 1.757359313, 1.757359313), 0.5, 0.01);  // on the 6 px corner arc
        // The capsule limit meets the ellipse variant without a jump: a point
        // on the r = 10 circle reads the same at 0.4999 and at 0.5.
        EXPECT_NEAR(PrivacyShapeMask(sq, 0.4999, 2.928932188, 2.928932188), 0.5, 0.02);
        EXPECT_NEAR(PrivacyShapeMask(sq, 0.5, 2.928932188, 2.928932188), 0.5, 0.02);
        // Corner-radius helpers: privacy [0, 0.5) -> [0, half shorter side),
        // >= 0.5 = ellipse (full capsule); layers [0, 1] -> half shorter side.
        EXPECT_NEAR(PrivacyCornerRadiusPx(0.0, 100.0, 40.0), 0.0, 1e-12);
        EXPECT_NEAR(PrivacyCornerRadiusPx(0.25, 100.0, 40.0), 10.0, 1e-12);
        EXPECT_NEAR(PrivacyCornerRadiusPx(0.4999, 100.0, 40.0), 19.996, 1e-3);
        EXPECT_NEAR(PrivacyCornerRadiusPx(0.5, 100.0, 40.0), 20.0, 1e-12);
        EXPECT_NEAR(PrivacyCornerRadiusPx(2.0, 100.0, 40.0), 20.0, 1e-12);
        EXPECT_NEAR(PrivacyCornerRadiusPx(-1.0, 100.0, 40.0), 0.0, 1e-12);
        EXPECT_NEAR(LayerCornerRadiusPx(0.0, 100.0, 40.0), 0.0, 1e-12);
        EXPECT_NEAR(LayerCornerRadiusPx(0.5, 100.0, 40.0), 10.0, 1e-12);
        EXPECT_NEAR(LayerCornerRadiusPx(1.0, 100.0, 40.0), 20.0, 1e-12);   // full capsule
        EXPECT_NEAR(LayerCornerRadiusPx(3.0, 100.0, 40.0), 20.0, 1e-12);   // clamped
        const NormalizedRect2D ell{0.0, 0.0, 40.0, 20.0};
        EXPECT_NEAR(PrivacyShapeMask(ell, 0.5, 20.0, 10.0), 1.0, 1e-12);
        EXPECT_NEAR(PrivacyShapeMask(ell, 0.5, 40.0, 10.0), 0.5, 1e-12);
        EXPECT_NEAR(PrivacyShapeMask(ell, 0.5, 41.0, 10.0), 0.0, 1e-12);
        EXPECT_NEAR(PrivacyShapeMask(ell, 0.5, 20.0, 0.0), 0.5, 1e-12);
        EXPECT_NEAR(PrivacyShapeMask(ell, 0.5, 30.0, 10.0), 1.0, 1e-12);
        EXPECT_NEAR(PrivacyShapeMask(ell, 0.5, 38.0, 10.0), 1.0, 1e-12);  // 0.9 of the semi-axis: still inside
        EXPECT_NEAR(PrivacyShapeMask(ell, 0.5, 35.0, 18.0), 0.0, 1e-12);  // (0.75^2 + 0.8^2) > 1: outside
    }
    // BoxBlurBgra3Pass: a single blue pixel spreads, mean preserved, uniform
    // alpha untouched
    {
        std::vector<uint8_t> img = MakeSolidBgra(16, 16, 0, 0, 255);
        img[(8u * 16u + 8u) * 4u + 0u] = 255u;   // B
        img[(8u * 16u + 8u) * 4u + 2u] = 0u;     // R
        BoxBlurBgra3Pass(img, 16, 16, 1);
        int spread = 0;
        double sumB = 0.0, sumR = 0.0;
        int maxG = 0, minA = 255;
        for (size_t i = 0; i < img.size(); i += 4u) {
            if (img[i] > 0u) ++spread;
            sumB += img[i];
            sumR += img[i + 2];
            maxG = std::max(maxG, static_cast<int>(img[i + 1]));
            minA = std::min(minA, static_cast<int>(img[i + 3]));
        }
        EXPECT_GT(spread, 9);
        EXPECT_LE(spread, 49);
        EXPECT_NEAR(sumB / 256.0, 255.0 / 256.0, 1.0);
        EXPECT_NEAR(sumR / 256.0, 255.0 * 255.0 / 256.0, 1.0);
        EXPECT_EQ(maxG, 0);
        EXPECT_EQ(minA, 255);
        // radiusPx <= 0 is a no-op (not clamped to a 1 px blur)
        {
            std::vector<uint8_t> orig = MakeSolidBgra(8, 8, 10, 20, 30);
            orig[(3u * 8u + 4u) * 4u + 2u] = 250u;
            std::vector<uint8_t> copy = orig;
            BoxBlurBgra3Pass(copy, 8, 8, 0);
            EXPECT_EQ(copy, orig);
            BoxBlurBgra3Pass(copy, 8, 8, -7);
            EXPECT_EQ(copy, orig);
        }
        // All four channels are blurred, so a premultiplied image stays
        // premultiplied (RGB <= A) across a soft edge: no colour bleeds into
        // the transparent texels (A = 0) around an opaque block. (A 3-pass
        // box blur with radius 2 reaches 6 px: in a 32x32 image with the
        // block at [8,24) the corners stay exactly 0 and the centre is
        // untouched.)
        {
            std::vector<uint8_t> pm = MakeSolidBgra(32, 32, 0, 0, 0, 0);    // transparent black
            for (int y = 8; y < 24; ++y) {
                for (int x = 8; x < 24; ++x) {
                    uint8_t* p = pm.data() + (static_cast<size_t>(y) * 32u + static_cast<size_t>(x)) * 4u;
                    p[0] = 200; p[1] = 100; p[2] = 50; p[3] = 255;         // premultiplied colour
                }
            }
            BoxBlurBgra3Pass(pm, 32, 32, 2);
            bool invariant = true;
            int softEdge = 0;
            for (size_t i = 0; i < pm.size(); i += 4u) {
                if (pm[i] > pm[i + 3] || pm[i + 1] > pm[i + 3] || pm[i + 2] > pm[i + 3]) invariant = false;
                if (pm[i + 3] > 0u && pm[i + 3] < 255u) ++softEdge;
            }
            EXPECT_TRUE(invariant);
            EXPECT_GT(softEdge, 0);
            // The fully transparent texels far from the block stay exactly 0.
            EXPECT_EQ(pm[0], 0u);
            EXPECT_EQ(pm[3], 0u);
            const size_t corner = (31u * 32u + 31u) * 4u;
            EXPECT_EQ(pm[corner + 3], 0u);
            // The block centre is untouched (A = 255, premultiplied RGB kept).
            const size_t centre = (16u * 32u + 16u) * 4u;
            EXPECT_EQ(pm[centre + 0], 200u);
            EXPECT_EQ(pm[centre + 1], 100u);
            EXPECT_EQ(pm[centre + 2], 50u);
            EXPECT_EQ(pm[centre + 3], 255u);
        }
        // Degenerate sizes are ignored
        std::vector<uint8_t> one = MakeSolidBgra(1, 1, 9, 9, 9);
        BoxBlurBgra3Pass(one, 1, 1, 3);
        EXPECT_EQ(one[0], 9u);
    }
    // BuildBlurPatches: 64x64 checker, rect {0.25,0.25,0.5,0.5}, strength 1
    {
        const uint32_t W = 64, H = 64;
        std::vector<uint8_t> src = MakeCheckerBgra(W, H, 8);
        EditTimeline tl = PaperTimeline(4.0);
        BlurRegionClip b = MakeBlur("blur-1", 0.0, 4.0);
        b.rect = NormalizedRect2D{0.25, 0.25, 0.5, 0.5};
        b.blurStrength = 1.0;
        tl.visual.blurRegions.push_back(b);
        EvaluatedVisualFrame vis = EvaluateVisualFrame(tl, S(2.0));
        std::vector<PrivacyPatch> patches;
        BuildBlurPatches(vis, src.data(), W, H, patches);
        EXPECT_EQ(patches.size(), size_t(1));
        const PrivacyPatch& p = patches[0];
        EXPECT_EQ(p.x, 14);
        EXPECT_EQ(p.y, 14);
        EXPECT_EQ(p.width, 36u);
        EXPECT_EQ(p.height, 36u);
        auto alphaAt = [&](int x, int y) { return p.bgra[(static_cast<size_t>(y) * p.width + static_cast<size_t>(x)) * 4u + 3]; };
        EXPECT_EQ(alphaAt(3, 3), 255u);    // (17.5, 17.5): inside
        EXPECT_EQ(alphaAt(0, 0), 0u);      // (14.5, 14.5): outside
        EXPECT_EQ(alphaAt(35, 35), 0u);
        EXPECT_EQ(alphaAt(3, 18), 255u);
        // Interior is flat: std-dev far below the checker's; mean preserved
        const double srcStd = RegionStdLuma(src, W, H, 20, 20, 44, 44);
        const double patchStd = RegionStdLuma(p.bgra, p.width, p.height, 6, 6, 30, 30);
        EXPECT_GT(srcStd, 50.0);
        EXPECT_LT(patchStd, 0.4 * srcStd);
        const double srcMeanAll = RegionMean(src, W, H, 0, 0, W, H);
        const double patchMean = RegionMean(p.bgra, p.width, p.height, 6, 6, 30, 30);
        EXPECT_NEAR(patchMean, srcMeanAll, 5.0);
        // Half fade -> half alpha
        b.fadeIn100ns = S(1.0);
        tl.visual.blurRegions[0] = b;
        vis = EvaluateVisualFrame(tl, S(0.5));
        patches.clear();
        BuildBlurPatches(vis, src.data(), W, H, patches);
        EXPECT_EQ(patches.size(), size_t(1));
        EXPECT_NEAR(patches[0].bgra[(static_cast<size_t>(3) * patches[0].width + 3) * 4u + 3], 128.0, 1.0);
        // strength 0 -> no patch; null source -> none
        vis = EvaluateVisualFrame(tl, S(2.0));
        EvaluatedVisualFrame vis0 = vis;
        vis0.blurs[0].blurStrength = 0.0;
        patches.clear();
        BuildBlurPatches(vis0, src.data(), W, H, patches);
        EXPECT_EQ(patches.size(), size_t(0));
        patches.clear();
        BuildBlurPatches(vis, nullptr, W, H, patches);
        EXPECT_EQ(patches.size(), size_t(0));
        // A region below 1 px is skipped
        EvaluatedVisualFrame tiny = vis;
        tiny.blurs[0].rect = NormalizedRect2D{0.0, 0.0, 0.005, 0.005};
        patches.clear();
        BuildBlurPatches(tiny, src.data(), W, H, patches);
        EXPECT_EQ(patches.size(), size_t(0));
    }
    // BlurBackdropRegion (sticker frosted-glass): ROI 128x128 checker, output rect
    // [32,32,96,96) relative to it, radius 9 px -> flat interior, mean preserved,
    // output exactly the requested rect; boundaries are clamped/rejected.
    {
        const uint32_t R = 128;
        std::vector<uint8_t> roi = MakeCheckerBgra(R, R, 8);
        BackdropBlurPatch p;
        EXPECT_TRUE(BlurBackdropRegion(roi.data(), R, R, 32, 32, 96, 96, 9.0, p));
        EXPECT_EQ(p.width, 64u);
        EXPECT_EQ(p.height, 64u);
        EXPECT_EQ(p.bgra.size(), size_t(64) * 64u * 4u);
        EXPECT_GT(RegionStdLuma(roi, R, R, 40, 40, 88, 88), 80.0);
        EXPECT_LT(RegionStdLuma(p.bgra, 64, 64, 8, 8, 56, 56), 2.0);
        EXPECT_NEAR(RegionMean(p.bgra, 64, 64, 8, 8, 56, 56), RegionMean(roi, R, R, 0, 0, R, R), 3.0);
        // Every pixel opaque (premultiplied BGRA from an opaque canvas)
        uint8_t minA = 255;
        for (size_t i = 3; i < p.bgra.size(); i += 4u) minA = std::min(minA, p.bgra[i]);
        EXPECT_EQ(minA, 255u);
        // A weak blur keeps more structure than the full one
        BackdropBlurPatch soft;
        EXPECT_TRUE(BlurBackdropRegion(roi.data(), R, R, 32, 32, 96, 96, 1.4, soft));
        EXPECT_GT(RegionStdLuma(soft.bgra, 64, 64, 8, 8, 56, 56), RegionStdLuma(p.bgra, 64, 64, 8, 8, 56, 56));
        // Rect partly outside the ROI is clamped to it; fully outside -> false
        BackdropBlurPatch clipped;
        EXPECT_TRUE(BlurBackdropRegion(roi.data(), R, R, 100, 100, 200, 200, 9.0, clipped));
        EXPECT_EQ(clipped.width, 28u);
        EXPECT_EQ(clipped.height, 28u);
        EXPECT_FALSE(BlurBackdropRegion(roi.data(), R, R, 200, 0, 260, 20, 9.0, clipped));
        EXPECT_EQ(clipped.width, 0u);
        EXPECT_FALSE(BlurBackdropRegion(roi.data(), R, R, 10, 10, 10, 20, 9.0, clipped));   // empty
        EXPECT_FALSE(BlurBackdropRegion(roi.data(), R, R, 10, 10, 20, 20, 0.1, clipped));   // radius too small
        EXPECT_FALSE(BlurBackdropRegion(nullptr, R, R, 10, 10, 20, 20, 9.0, clipped));
        EXPECT_FALSE(BlurBackdropRegion(roi.data(), 1, 1, 0, 0, 1, 1, 9.0, clipped));
    }
    // BuildSpotlightMask
    {
        EvaluatedSpotlight sp{};
        sp.rect = NormalizedRect2D{0.4, 0.4, 0.2, 0.2};
        sp.cornerRadius = 0.5;
        sp.concentration = 0.5;
        SpotlightMask m;
        EXPECT_TRUE(BuildSpotlightMask(sp, 320, 180, m));
        EXPECT_EQ(m.width, 320u);
        EXPECT_EQ(m.height, 180u);
        EXPECT_NEAR(m.sourcePxPerMaskPx, 1.0, 1e-12);
        auto at = [&](int x, int y) { return static_cast<int>(m.a8[static_cast<size_t>(y) * m.width + static_cast<size_t>(x)]); };
        EXPECT_EQ(at(160, 90), 0);            // centre fully lit -> no darkening
        EXPECT_EQ(at(0, 0), 255);             // far corner fully dimmed
        EXPECT_GE(at(128, 90), 250);          // on the ellipse edge
        EXPECT_EQ(at(151, 90), 0);            // inside the lit band
        EXPECT_NEAR(at(132, 90), 128, 4);     // band midpoint (x = 27.5 px from centre, band 9 px)
        EXPECT_GT(at(125, 90), at(132, 90));  // monotone outward
        // 1920x1080 -> 480x270 (ds 4)
        EXPECT_TRUE(BuildSpotlightMask(sp, 1920, 1080, m));
        EXPECT_EQ(m.width, 480u);
        EXPECT_EQ(m.height, 270u);
        EXPECT_NEAR(m.sourcePxPerMaskPx, 4.0, 1e-12);
        EXPECT_EQ(m.a8[static_cast<size_t>(135) * m.width + 240u], 0u);
        EXPECT_EQ(m.a8[0], 255u);
        // Crisp edge (concentration 1): narrower gradient band
        sp.concentration = 1.0;
        EXPECT_TRUE(BuildSpotlightMask(sp, 320, 180, m));
        EXPECT_LT(at(132, 90), 128);
        EXPECT_EQ(at(151, 90), 0);
        // Invalid size
        EXPECT_FALSE(BuildSpotlightMask(sp, 0, 0, m));
        EXPECT_EQ(m.width, 0u);
    }
}

// ---------------------------------------------------------------------------
// (j) GPU composition: privacy under zoom + 3D, overlays, stickers, camera order
// ---------------------------------------------------------------------------
void TestCompositorVisuals() {
    ++g_testCases;
    constexpr uint32_t W = 320;
    constexpr uint32_t H = 180;
    SharedFrameCompositor comp;
    if (!comp.Initialize(W, H).Ok()) {
        std::cerr << "[v0.12] compositor init failed; GPU tests skipped\n";
        EXPECT_TRUE(false);
        return;
    }
    const std::vector<uint8_t> nv12 = MakeNv12Checker(W, H, 8);
    const EditTimeline base = PaperTimeline(4.0);

    std::vector<uint8_t> plain;
    EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, RenderOpts{}, plain));
    EXPECT_EQ(plain.size(), size_t(W) * H * 4u);
    {
        double r = 0, g = 0, b = 0;
        MeanRegionRgb(plain, W, H, 0, 0, 8, 8, r, g, b);
        EXPECT_NEAR(r, 19.0, 3.0);
        MeanRegionRgb(plain, W, H, 8, 0, 16, 8, r, g, b);
        EXPECT_NEAR(r, 214.0, 3.0);
    }

    // An active but empty visual track (only the above-camera flag) renders byte-identical
    {
        EditTimeline tl = base;
        tl.visual.overlaysAboveCamera = true;
        std::vector<uint8_t> out;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, RenderOpts{}, out));
        EXPECT_EQ(out, plain);
    }

    // Determinism: two renders identical
    {
        std::vector<uint8_t> again;
        EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, RenderOpts{}, again));
        EXPECT_EQ(again, plain);
    }

    // Privacy blur {0.6,0.3,0.2,0.3} strength 1: flat interior, confined to the rect
    {
        EditTimeline tl = base;
        BlurRegionClip b = MakeBlur("blur-1", 0.0, 4.0);
        b.rect = NormalizedRect2D{0.6, 0.3, 0.2, 0.3};
        b.blurStrength = 1.0;
        tl.visual.blurRegions.push_back(b);
        std::vector<uint8_t> blurred;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, RenderOpts{}, blurred));
        double cx = 0, cy = 0;
        DiffCentroid(plain, blurred, W, H, cx, cy);
        EXPECT_NEAR(cx, 224.0, 1.5);
        EXPECT_NEAR(cy, 81.0, 1.5);
        const double plainStd = RegionStdLuma(plain, W, H, 210, 72, 238, 90);
        const double blurStd = RegionStdLuma(blurred, W, H, 210, 72, 238, 90);
        EXPECT_GT(plainStd, 50.0);
        EXPECT_LT(blurStd, 0.4 * plainStd);
        EXPECT_LE(MaxDiffOutside(plain, blurred, W, H, 186, 48, 262, 114), 2);
        // Mean luma is preserved (privacy, not painting)
        EXPECT_NEAR(RegionMean(blurred, W, H, 196, 58, 252, 104), RegionMean(plain, W, H, 196, 58, 252, 104), 4.0);
        // Fade: half fade -> roughly half the change
        b.fadeIn100ns = S(0.6);
        tl.visual.blurRegions[0] = b;
        std::vector<uint8_t> half;
        EXPECT_TRUE(RenderScene(comp, tl, 0.3, nv12, W, H, W, H, RenderOpts{}, half));
        const double ratio = MeanFadeRatio(plain, blurred, half, W, 196, 58, 252, 104);
        EXPECT_GT(ratio, 0.3);
        EXPECT_LT(ratio, 0.7);
        // Zero-offset under zoom + 3D: the blurred patch is where the warp puts the source rect
        MotionViewState view;
        view.zoom = 1.5;
        view.pitchDeg = 10.0;
        view.perspective = 0.4;
        MotionFrameState mf;
        mf.subframes.push_back(view);
        mf.motionActive = true;
        RenderOpts mo;
        mo.useMotion = true;
        mo.motion = mf;
        std::vector<uint8_t> plainM, blurM;
        EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, mo, plainM));
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, mo, blurM));
        EXPECT_GT(MaxRegionAbsDiff(plainM, plain, W, 0, 0, static_cast<int>(W), static_cast<int>(H)), 20);   // the warp really moved pixels
        const MotionHomography Hm = WarpH(W, H, view);
        double mx = 0, my = 0;
        EXPECT_TRUE(Hm.Inverse().Apply(224.0, 81.0, mx, my));
        double bx = 0, by = 0;
        DiffCentroid(plainM, blurM, W, H, bx, by);
        EXPECT_NEAR(bx, mx, 8.0);
        EXPECT_NEAR(by, my, 8.0);
        // Far away from the mapped centre nothing changes (no leaks)
        EXPECT_LE(MaxDiffFarFrom(plainM, blurM, W, H, mx, my, 90.0), 2);
        // Changed-pixel bbox stays close to the mapped patch rect (192,54)-(256,108)
        double cxs[4] = {192.0, 256.0, 192.0, 256.0};
        double cys[4] = {54.0, 54.0, 108.0, 108.0};
        double bx0 = 1e9, by0 = 1e9, bx1 = -1e9, by1 = -1e9;
        for (int i = 0; i < 4; ++i) {
            double px = 0, py = 0;
            EXPECT_TRUE(Hm.Inverse().Apply(cxs[i], cys[i], px, py));
            bx0 = std::min(bx0, px); by0 = std::min(by0, py);
            bx1 = std::max(bx1, px); by1 = std::max(by1, py);
        }
        int dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0;
        DiffBbox(plainM, blurM, W, H, 8, dx0, dy0, dx1, dy1);
        EXPECT_GE(dx0, static_cast<int>(std::floor(bx0)) - 10);
        EXPECT_LE(dx1, static_cast<int>(std::ceil(bx1)) + 10);
        EXPECT_GE(dy0, static_cast<int>(std::floor(by0)) - 10);
        EXPECT_LE(dy1, static_cast<int>(std::ceil(by1)) + 10);
        EXPECT_GT(dx1 - dx0, 40);   // and it is not degenerate
        EXPECT_GT(dy1 - dy0, 30);
    }

    // Spotlight: dims everything outside the ellipse, keeps the centre untouched
    {
        EditTimeline tl = base;
        SpotlightClip s = MakeSpot("spot-1", 0.0, 4.0);
        s.rect = NormalizedRect2D{0.4, 0.4, 0.2, 0.2};
        s.cornerRadius = 0.5;
        s.dimming = 0.6;
        s.concentration = 0.5;
        tl.visual.spotlights.push_back(s);
        std::vector<uint8_t> dim;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, RenderOpts{}, dim));
        double pr = 0, pg = 0, pb = 0, dr = 0, dg = 0, db = 0;
        MeanRegionRgb(plain, W, H, 2, 2, 18, 18, pr, pg, pb);
        MeanRegionRgb(dim, W, H, 2, 2, 18, 18, dr, dg, db);
        EXPECT_GT(pr, 50.0);
        EXPECT_GT(dr / pr, 0.32);
        EXPECT_LT(dr / pr, 0.48);
        MeanRegionRgb(plain, W, H, 152, 84, 168, 96, pr, pg, pb);
        MeanRegionRgb(dim, W, H, 152, 84, 168, 96, dr, dg, db);
        EXPECT_LE(MaxRegionAbsDiff(plain, dim, W, 152, 84, 168, 96), 2);
        // Fade in (0.6 s) at 0.3 s: half the darkening
        s.fadeIn100ns = S(0.6);
        tl.visual.spotlights[0] = s;
        std::vector<uint8_t> half;
        EXPECT_TRUE(RenderScene(comp, tl, 0.3, nv12, W, H, W, H, RenderOpts{}, half));
        MeanRegionRgb(half, W, H, 2, 2, 18, 18, dr, dg, db);
        EXPECT_GT(dr / pr, 0.62);
        EXPECT_LT(dr / pr, 0.80);
        // Spotlight + blur stack (both drawn before the cursor, inside the
        // card): relative to the spotlight-only render the blur rect is flat
        // and the far corner is untouched.
        BlurRegionClip b = MakeBlur("blur-1", 0.0, 4.0);
        b.rect = NormalizedRect2D{0.1, 0.6, 0.2, 0.3};
        b.blurStrength = 1.0;
        tl.visual.blurRegions.push_back(b);
        std::vector<uint8_t> both;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, RenderOpts{}, both));
        EXPECT_LT(RegionStdLuma(both, W, H, 36, 114, 60, 132), 0.4 * RegionStdLuma(dim, W, H, 36, 114, 60, 132));
        EXPECT_LE(MaxRegionAbsDiff(dim, both, W, 2, 2, 18, 18), 2);
    }

    // Source-aligned elements under a lossless crop: the spotlight brush
    // space, the blur patches and followMotion layers are the screen image of
    // their SOURCE rect, so the crop moves them together with the picture.
    // Crop {0.25,0.25,0.5,0.5} (the centre half of the 320x180 source
    // stretched to the canvas) maps source-normalized (u,v) -> ((u-0.25)/0.5).
    {
        RenderOpts co;
        co.useCropRect = true;
        co.cropRect = NormalizedRect2D{0.25, 0.25, 0.5, 0.5};
        std::vector<uint8_t> cropPlain;
        EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, co, cropPlain));
        EXPECT_GT(MaxRegionAbsDiff(cropPlain, plain, W, 0, 0, static_cast<int>(W), static_cast<int>(H)), 20);   // the crop is real
        // Blur {0.3,0.3,0.2,0.2}: source centre (0.4,0.4) -> canvas (96,54)
        {
            EditTimeline tl = base;
            BlurRegionClip b = MakeBlur("blur-1", 0.0, 4.0);
            b.rect = NormalizedRect2D{0.3, 0.3, 0.2, 0.2};
            b.blurStrength = 1.0;
            tl.visual.blurRegions.push_back(b);
            std::vector<uint8_t> blurC;
            EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, co, blurC));
            double bx = 0, by = 0;
            DiffCentroid(cropPlain, blurC, W, H, bx, by);
            EXPECT_NEAR(bx, 96.0, 2.0);
            EXPECT_NEAR(by, 54.0, 2.0);
        }
        // Spotlight {0.3,0.3,0.1,0.1} (crisp): lit centre at source (0.35,0.35)
        // -> canvas (64,36). A brush in canvas pixels (the un-mapped mask)
        // would have lit (112,63) instead.
        EditTimeline stl = base;
        SpotlightClip s = MakeSpot("spot-1", 0.0, 4.0);
        s.rect = NormalizedRect2D{0.3, 0.3, 0.1, 0.1};
        s.cornerRadius = 0.5;
        s.dimming = 0.6;
        s.concentration = 1.0;
        stl.visual.spotlights.push_back(s);
        std::vector<uint8_t> cropDim;
        EXPECT_TRUE(RenderScene(comp, stl, 2.0, nv12, W, H, W, H, co, cropDim));
        double pr = 0, pg = 0, pb = 0, dr = 0, dg = 0, db = 0;
        EXPECT_LE(MaxRegionAbsDiff(cropPlain, cropDim, W, 58, 30, 70, 42), 3);       // centre untouched
        MeanRegionRgb(cropPlain, W, H, 106, 57, 118, 69, pr, pg, pb);
        MeanRegionRgb(cropDim, W, H, 106, 57, 118, 69, dr, dg, db);
        EXPECT_GT(pr, 40.0);
        EXPECT_GT(dr / pr, 0.32);
        EXPECT_LT(dr / pr, 0.48);                                                     // dimmed there
        MeanRegionRgb(cropPlain, W, H, 280, 150, 310, 170, pr, pg, pb);
        MeanRegionRgb(cropDim, W, H, 280, 150, 310, 170, dr, dg, db);
        EXPECT_GT(pr, 40.0);
        EXPECT_GT(dr / pr, 0.32);
        EXPECT_LT(dr / pr, 0.48);                                                     // far corner dimmed
        // Under zoom + 3D on top of the crop: the lit centre is where the warp
        // puts canvas (64,36); the un-mapped spot (112,63) is dimmed.
        MotionViewState view;
        view.zoom = 1.5;
        view.pitchDeg = 10.0;
        view.perspective = 0.4;
        MotionFrameState mf;
        mf.subframes.push_back(view);
        mf.motionActive = true;
        RenderOpts mo = co;
        mo.useMotion = true;
        mo.motion = mf;
        std::vector<uint8_t> plainM, dimM;
        EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, mo, plainM));
        EXPECT_TRUE(RenderScene(comp, stl, 2.0, nv12, W, H, W, H, mo, dimM));
        EXPECT_GT(MaxRegionAbsDiff(plainM, cropPlain, W, 0, 0, static_cast<int>(W), static_cast<int>(H)), 20);
        const MotionHomography Hm = WarpH(W, H, view);
        double mx = 0, my = 0, wx = 0, wy = 0, kx = 0, ky = 0;
        EXPECT_TRUE(Hm.Inverse().Apply(64.0, 36.0, mx, my));
        EXPECT_TRUE(Hm.Inverse().Apply(112.0, 63.0, wx, wy));
        EXPECT_TRUE(Hm.Inverse().Apply(96.0, 54.0, kx, ky));
        const int mx0 = static_cast<int>(mx) - 4, my0 = static_cast<int>(my) - 3;
        const int wx0 = static_cast<int>(wx) - 4, wy0 = static_cast<int>(wy) - 3;
        EXPECT_LE(MaxRegionAbsDiff(plainM, dimM, W, mx0, my0, mx0 + 8, my0 + 6), 3);  // lit centre follows the warp
        MeanRegionRgb(plainM, W, H, static_cast<uint32_t>(wx0), static_cast<uint32_t>(wy0),
                      static_cast<uint32_t>(wx0 + 8), static_cast<uint32_t>(wy0 + 6), pr, pg, pb);
        MeanRegionRgb(dimM, W, H, static_cast<uint32_t>(wx0), static_cast<uint32_t>(wy0),
                      static_cast<uint32_t>(wx0 + 8), static_cast<uint32_t>(wy0 + 6), dr, dg, db);
        EXPECT_GT(pr, 40.0);
        EXPECT_GT(dr / pr, 0.32);
        EXPECT_LT(dr / pr, 0.48);
        // followMotion layers are source-normalized: sticker {0.3,0.3,0.2,0.2}
        // lands at canvas {0.1,0.1,0.4,0.4} = (32..160, 18..90) under the crop.
        EditTimeline ktl = base;
        StickerClip k = MakeSticker("stk-1", 0.0, 4.0);
        k.rect = NormalizedRect2D{0.3, 0.3, 0.2, 0.2};
        k.followMotion = true;
        ktl.visual.stickers.push_back(k);
        std::vector<uint8_t> blue = MakeSolidBgra(64, 64, 255, 0, 0);
        RenderOpts ko = co;
        ko.stickerImages.push_back(VisualBitmapRef{"stk-1", blue.data(), 64, 64, true});
        std::vector<uint8_t> kCrop;
        EXPECT_TRUE(RenderScene(comp, ktl, 2.0, nv12, W, H, W, H, ko, kCrop));
        MeanRegionRgb(kCrop, W, H, 40, 24, 60, 40, dr, dg, db);
        EXPECT_GT(db, 240.0); EXPECT_LT(dr, 10.0);           // inside the mapped rect only
        MeanRegionRgb(kCrop, W, H, 120, 96, 140, 106, dr, dg, db);
        EXPECT_LT(db - dr, 40.0);                            // inside the un-mapped rect only: checker
        EXPECT_LE(MaxRegionAbsDiff(cropPlain, kCrop, W, 170, 100, 190, 110), 2);   // outside both: untouched
        // ... and it follows the warp (centre (96,54) -> (kx,ky))
        RenderOpts km = ko;
        km.useMotion = true;
        km.motion = mf;
        std::vector<uint8_t> kM;
        EXPECT_TRUE(RenderScene(comp, ktl, 2.0, nv12, W, H, W, H, km, kM));
        MeanRegionRgb(kM, W, H, static_cast<uint32_t>(static_cast<int>(kx) - 4), static_cast<uint32_t>(static_cast<int>(ky) - 3),
                      static_cast<uint32_t>(static_cast<int>(kx) + 4), static_cast<uint32_t>(static_cast<int>(ky) + 3), dr, dg, db);
        EXPECT_GT(db, 240.0); EXPECT_LT(dr, 10.0);
        // Canvas-aligned sticker: keeps its canvas rect under crop + warp
        k.followMotion = false;
        k.rect = NormalizedRect2D{0.4, 0.4, 0.2, 0.2};
        ktl.visual.stickers[0] = k;
        std::vector<uint8_t> kAlign;
        EXPECT_TRUE(RenderScene(comp, ktl, 2.0, nv12, W, H, W, H, km, kAlign));
        MeanRegionRgb(kAlign, W, H, 150, 85, 170, 95, dr, dg, db);
        EXPECT_GT(db, 240.0); EXPECT_LT(dr, 10.0);
        EXPECT_LE(MaxRegionAbsDiff(plainM, kAlign, W, 40, 24, 60, 40), 2);
    }

    // Layer cornerRadius 1.0 = full capsule (radius = half the shorter side):
    // the corners of a 96x108 layer are cut, the straight sides and the top
    // apex stay. (Before: clamped to a quarter of the shorter side.)
    {
        EditTimeline tl = base;
        OverlayVideoClip o = MakeOverlay("ovl-1", 0.0, 4.0);
        o.rect = NormalizedRect2D{0.6, 0.2, 0.3, 0.6};          // (192..288, 36..144)
        o.mask = OverlayMaskShape::Rounded;
        o.maskCornerRadius = 1.0;
        tl.visual.overlays.push_back(o);
        std::vector<uint8_t> red = MakeSolidBgra(64, 64, 0, 0, 255);
        RenderOpts ro;
        ro.overlayFrames.push_back(VisualBitmapRef{"ovl-1", red.data(), 64, 64, false});
        std::vector<uint8_t> cap;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, cap));
        double r = 0, g = 0, b = 0;
        MeanRegionRgb(cap, W, H, 194, 38, 202, 44, r, g, b);
        EXPECT_LT(r - b, 40.0);                                 // corner cut (checker)
        MeanRegionRgb(cap, W, H, 278, 38, 286, 44, r, g, b);
        EXPECT_LT(r - b, 40.0);                                 // top-right corner cut
        MeanRegionRgb(cap, W, H, 194, 86, 200, 94, r, g, b);
        EXPECT_GT(r, 240.0); EXPECT_LT(b, 10.0);                // straight left side
        MeanRegionRgb(cap, W, H, 236, 37, 244, 41, r, g, b);
        EXPECT_GT(r, 240.0);                                    // top apex
        EXPECT_LE(MaxDiffOutside(plain, cap, W, H, 190, 34, 290, 146), 2);
        // The same for a sticker
        StickerClip k = MakeSticker("stk-1", 0.0, 4.0);
        k.rect = NormalizedRect2D{0.6, 0.2, 0.3, 0.6};
        k.cornerRadius = 1.0;
        tl.visual.overlays.clear();
        tl.visual.stickers.push_back(k);
        RenderOpts so;
        so.stickerImages.push_back(VisualBitmapRef{"stk-1", red.data(), 64, 64, true});
        // Asset-cache cookie: this 16 KB `red` buffer may be allocated at the
        // address of the freed 16 KB `blue` sticker a few blocks above, so its
        // GPU bitmap must be keyed by identity, never by (pointer, size).
        so.stickerImages[0].serial = 7101;
        std::vector<uint8_t> capS;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, so, capS));
        MeanRegionRgb(capS, W, H, 194, 38, 202, 44, r, g, b);
        EXPECT_LT(r - b, 40.0);
        MeanRegionRgb(capS, W, H, 194, 86, 200, 94, r, g, b);
        EXPECT_GT(r, 240.0); EXPECT_LT(b, 10.0);
    }

    // Post-warp static mockup (follow3dMotion = false) honours the card
    // visibility: drawn at full / half intensity, skipped at zero.
    {
        MotionViewState view;
        view.zoom = 1.5;
        view.pitchDeg = 10.0;
        view.perspective = 0.4;
        MotionFrameState mf;
        mf.subframes.push_back(view);
        mf.motionActive = true;
        EvaluatedVisualFrame vis;
        vis.active = true;                       // "hide layers below" owner, no layers
        RenderOpts mo;
        mo.useMotion = true;
        mo.motion = mf;
        mo.mockupPreset = MockupPreset::DesktopWindowLight;
        mo.mockupFollow3dMotion = false;
        mo.overrideVisual = true;
        mo.visual = vis;
        std::vector<uint8_t> full, half, zero;
        mo.cardVisibility = 1.0;
        EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, mo, full));
        mo.cardVisibility = 0.5;
        EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, mo, half));
        mo.cardVisibility = 0.0;
        EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, mo, zero));
        // References without the mockup at the same visibilities
        std::vector<uint8_t> fullNo, halfNo;
        mo.mockupPreset = MockupPreset::None;
        mo.cardVisibility = 1.0;
        EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, mo, fullNo));
        mo.cardVisibility = 0.5;
        EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, mo, halfNo));
        MockupSettings ms;
        ms.preset = MockupPreset::DesktopWindowLight;
        const SceneScreenLayout layout = EvaluateSceneScreenLayout(
            W, H, W, H, true, NormalizedRect2D{0.0, 0.0, 1.0, 1.0}, MakeIdentityCardLayoutSettings(), ms);
        EXPECT_EQ(layout.mockup.preset, MockupPreset::DesktopWindowLight);
        EXPECT_GT(layout.mockup.titleBarRectPx.width, 10.0);
        // The whole title bar row (text included): light chrome over the card.
        const int tx0 = static_cast<int>(layout.mockup.titleBarRectPx.left) + 4;
        const int tx1 = static_cast<int>(layout.mockup.titleBarRectPx.Right()) - 4;
        const int ty0 = static_cast<int>(layout.mockup.titleBarRectPx.CenterY()) - 1;
        const int ty1 = ty0 + 3;
        double fr = 0, fg = 0, fb = 0, hr = 0, hg = 0, hb = 0, nr = 0, ng = 0, nb = 0;
        MeanRegionRgb(full, W, H, static_cast<uint32_t>(tx0), static_cast<uint32_t>(ty0),
                      static_cast<uint32_t>(tx1), static_cast<uint32_t>(ty1), fr, fg, fb);
        MeanRegionRgb(fullNo, W, H, static_cast<uint32_t>(tx0), static_cast<uint32_t>(ty0),
                      static_cast<uint32_t>(tx1), static_cast<uint32_t>(ty1), nr, ng, nb);
        EXPECT_GT(fg, 180.0);                                      // the light title bar is drawn
        EXPECT_LT(ng, 150.0);                                      // (the warped checker alone: 19 / 214 mix)
        MeanRegionRgb(half, W, H, static_cast<uint32_t>(tx0), static_cast<uint32_t>(ty0),
                      static_cast<uint32_t>(tx1), static_cast<uint32_t>(ty1), hr, hg, hb);
        MeanRegionRgb(halfNo, W, H, static_cast<uint32_t>(tx0), static_cast<uint32_t>(ty0),
                      static_cast<uint32_t>(tx1), static_cast<uint32_t>(ty1), nr, ng, nb);
        EXPECT_GT(hg - ng, 30.0);                                  // still drawn at half visibility
        EXPECT_LT(hg, fr * 0.8);                                   // ... at reduced intensity
        int maxZero = 0;
        for (size_t i = 0; i < zero.size(); i += 4u) {
            maxZero = std::max(maxZero, static_cast<int>(zero[i]));
            maxZero = std::max(maxZero, static_cast<int>(zero[i + 1]));
            maxZero = std::max(maxZero, static_cast<int>(zero[i + 2]));
        }
        EXPECT_LE(maxZero, 1);                                     // skipped at visibility 0
    }

    // Overlays: masks, opacity, missing bitmap
    {
        EditTimeline tl = base;
        OverlayVideoClip o = MakeOverlay("ovl-1", 0.0, 4.0);
        o.rect = NormalizedRect2D{0.6, 0.2, 0.3, 0.6};
        tl.visual.overlays.push_back(o);
        std::vector<uint8_t> red = MakeSolidBgra(64, 64, 0, 0, 255);
        RenderOpts ro;
        ro.overlayFrames.push_back(VisualBitmapRef{"ovl-1", red.data(), 64, 64, false});
        std::vector<uint8_t> rectOut;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, rectOut));
        double r = 0, g = 0, b = 0;
        MeanRegionRgb(rectOut, W, H, 195, 39, 200, 44, r, g, b);
        EXPECT_GT(r, 240.0); EXPECT_LT(g, 10.0); EXPECT_LT(b, 10.0);
        // Outside the rect unchanged
        EXPECT_LE(MaxDiffOutside(plain, rectOut, W, H, 190, 34, 290, 146), 2);
        // Circle mask: corners show the checker, the centre column is red
        o.mask = OverlayMaskShape::Circle;
        tl.visual.overlays[0] = o;
        std::vector<uint8_t> circOut;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, circOut));
        MeanRegionRgb(circOut, W, H, 195, 39, 200, 44, r, g, b);
        EXPECT_LT(r - b, 40.0);   // grey checker
        MeanRegionRgb(circOut, W, H, 196, 88, 200, 92, r, g, b);
        EXPECT_GT(r, 240.0); EXPECT_LT(b, 10.0);
        // Rounded mask (0.5 -> radius 24): corner cut, top-middle kept
        o.mask = OverlayMaskShape::Rounded;
        o.maskCornerRadius = 0.5;
        tl.visual.overlays[0] = o;
        std::vector<uint8_t> roundOut;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, roundOut));
        MeanRegionRgb(roundOut, W, H, 195, 39, 198, 42, r, g, b);
        EXPECT_LT(r - b, 40.0);
        MeanRegionRgb(roundOut, W, H, 238, 39, 242, 44, r, g, b);
        EXPECT_GT(r, 240.0);
        // Opacity 0.5 blends over the checker
        o.mask = OverlayMaskShape::Rect;
        o.opacity = 0.5;
        tl.visual.overlays[0] = o;
        std::vector<uint8_t> halfOut;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, halfOut));
        double pr = 0, pgn = 0, pbn = 0;
        MeanRegionRgb(plain, W, H, 236, 86, 244, 94, pr, pgn, pbn);
        MeanRegionRgb(halfOut, W, H, 236, 86, 244, 94, r, g, b);
        EXPECT_NEAR(r, 127.5 + 0.5 * pr, 14.0);
        EXPECT_NEAR(g, 0.5 * pgn, 14.0);
        EXPECT_NEAR(b, 0.5 * pbn, 14.0);
        // Missing bitmap: nothing drawn
        RenderOpts empty;
        std::vector<uint8_t> none;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, empty, none));
        EXPECT_LE(MaxRegionAbsDiff(plain, none, W, 0, 0, static_cast<int>(W), static_cast<int>(H)), 2);
    }

    // Camera PiP vs overlay z-order (default: camera on top; aboveCamera: overlay on top)
    {
        EditTimeline tl = base;
        OverlayVideoClip o = MakeOverlay("ovl-1", 0.0, 4.0);
        o.rect = NormalizedRect2D{0.6, 0.2, 0.3, 0.6};
        tl.visual.overlays.push_back(o);
        std::vector<uint8_t> red = MakeSolidBgra(64, 64, 0, 0, 255);
        std::vector<uint8_t> green = MakeSolidBgra(64, 64, 0, 255, 0);
        RenderOpts ro;
        ro.overlayFrames.push_back(VisualBitmapRef{"ovl-1", red.data(), 64, 64, false});
        ro.drawCamera = true;
        ro.cameraGeom.visible = true;
        ro.cameraGeom.rectPx = PixelRect2D{192.0, 36.0, 96.0, 108.0};
        ro.cameraGeom.mirrorHorizontal = false;
        ro.cameraBgra = green.data();
        ro.camW = 64;
        ro.camH = 64;
        std::vector<uint8_t> camTop;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, camTop));
        double r = 0, g = 0, b = 0;
        MeanRegionRgb(camTop, W, H, 230, 80, 250, 100, r, g, b);
        EXPECT_GT(g, 240.0); EXPECT_LT(r, 10.0);
        tl.visual.overlaysAboveCamera = true;
        std::vector<uint8_t> ovlTop;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, ovlTop));
        MeanRegionRgb(ovlTop, W, H, 230, 80, 250, 100, r, g, b);
        EXPECT_GT(r, 240.0); EXPECT_LT(g, 10.0);
    }

    // hideLayersBelow: the card (checker), a lower overlay and the camera fade to black beneath the sticker
    {
        EditTimeline tl = base;
        OverlayVideoClip o = MakeOverlay("ovl-1", 0.0, 4.0, 0);
        o.rect = NormalizedRect2D{0.6, 0.2, 0.3, 0.3};
        tl.visual.overlays.push_back(o);
        StickerClip k = MakeSticker("stk-1", 0.0, 4.0, 1);
        k.rect = NormalizedRect2D{0.25, 0.25, 0.5, 0.5};
        tl.visual.stickers.push_back(k);
        std::vector<uint8_t> red = MakeSolidBgra(64, 64, 0, 0, 255);
        std::vector<uint8_t> blue = MakeSolidBgra(64, 64, 255, 0, 0);   // opaque == premultiplied
        std::vector<uint8_t> green = MakeSolidBgra(64, 64, 0, 255, 0);
        RenderOpts ro;
        ro.overlayFrames.push_back(VisualBitmapRef{"ovl-1", red.data(), 64, 64, false});
        ro.stickerImages.push_back(VisualBitmapRef{"stk-1", blue.data(), 64, 64, true});
        std::vector<uint8_t> noHide;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, noHide));
        double r = 0, g = 0, b = 0;
        MeanRegionRgb(noHide, W, H, 2, 2, 18, 18, r, g, b);
        EXPECT_GT(std::abs(r - b), -1.0);
        EXPECT_NEAR(r, g, 6.0);
        MeanRegionRgb(noHide, W, H, 250, 55, 270, 75, r, g, b);
        EXPECT_GT(r, 240.0); EXPECT_LT(b, 10.0);
        MeanRegionRgb(noHide, W, H, 150, 85, 170, 95, r, g, b);
        EXPECT_GT(b, 240.0); EXPECT_LT(r, 10.0);
        // With hideLayersBelow (camera above by default: the camera stays
        // visible where it covers the hidden card, the card itself is black)
        k.hideLayersBelow = true;
        tl.visual.stickers[0] = k;
        ro.drawCamera = true;
        ro.cameraGeom.visible = true;
        ro.cameraGeom.rectPx = PixelRect2D{10.0, 10.0, 40.0, 40.0};
        ro.cameraGeom.mirrorHorizontal = false;
        ro.cameraBgra = green.data();
        ro.camW = 64;
        ro.camH = 64;
        std::vector<uint8_t> hide;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, hide));
        MeanRegionRgb(hide, W, H, 20, 20, 40, 40, r, g, b);
        EXPECT_GT(g, 240.0); EXPECT_LT(r + b, 12.0);                       // camera on top, card hidden
        MeanRegionRgb(hide, W, H, 2, 130, 18, 150, r, g, b);
        EXPECT_LT(r + g + b, 12.0);                                        // card hidden outside the camera
        MeanRegionRgb(hide, W, H, 250, 55, 270, 75, r, g, b);
        EXPECT_LT(r + g + b, 12.0);                                        // lower overlay hidden
        MeanRegionRgb(hide, W, H, 150, 85, 170, 95, r, g, b);
        EXPECT_GT(b, 240.0); EXPECT_LT(r + g, 12.0);                       // the sticker itself
        // Overlays above the camera: the camera is hidden as well
        tl.visual.overlaysAboveCamera = true;
        std::vector<uint8_t> hideAll;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, hideAll));
        MeanRegionRgb(hideAll, W, H, 2, 2, 18, 18, r, g, b);
        EXPECT_LT(r + g + b, 12.0);
    }

    // Sticker transforms: rotation, animation offset, animation scale, stroke
    {
        EditTimeline tl = base;
        StickerClip k = MakeSticker("stk-1", 0.0, 4.0);
        k.rect = NormalizedRect2D{0.4, 0.25, 0.2, 0.5};
        k.rotationDeg = 90.0;
        tl.visual.stickers.push_back(k);
        std::vector<uint8_t> blue = MakeSolidBgra(64, 64, 255, 0, 0);
        RenderOpts ro;
        ro.stickerImages.push_back(VisualBitmapRef{"stk-1", blue.data(), 64, 64, true});
        std::vector<uint8_t> rot;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, rot));
        double r = 0, g = 0, b = 0;
        MeanRegionRgb(rot, W, H, 120, 90, 122, 92, r, g, b);
        EXPECT_GT(b, 240.0); EXPECT_LT(r, 10.0);          // rotated into the left part
        MeanRegionRgb(rot, W, H, 159, 50, 161, 52, r, g, b);
        EXPECT_LT(b - r, 40.0);                            // and out of the former top
        EXPECT_LE(MaxRegionAbsDiff(plain, rot, W, 0, 0, 100, 180), 2);
        // Stroke 4 px #0000FFFF around a red sticker
        tl.visual.stickers[0] = MakeSticker("stk-1", 0.0, 4.0);
        tl.visual.stickers[0].rect = NormalizedRect2D{0.4, 0.4, 0.2, 0.2};
        tl.visual.stickers[0].strokeWidth = 4.0;
        tl.visual.stickers[0].strokeColorRgba = 0x0000FFFFu;
        std::vector<uint8_t> red = MakeSolidBgra(64, 64, 0, 0, 255);
        ro.stickerImages.clear();
        ro.stickerImages.push_back(VisualBitmapRef{"stk-1", red.data(), 64, 64, true});
        std::vector<uint8_t> stroked;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, stroked));
        MeanRegionRgb(stroked, W, H, 128, 89, 130, 91, r, g, b);
        EXPECT_GT(b, 240.0); EXPECT_LT(r, 10.0);           // left edge = stroke (blue)
        MeanRegionRgb(stroked, W, H, 140, 89, 142, 91, r, g, b);
        EXPECT_GT(r, 240.0); EXPECT_LT(b, 10.0);           // interior = image (red)
    }
    // Animation offsets / scale are applied around the rect centre (canvas fractions)
    {
        EditTimeline tl = base;
        tl.visual.stickers.push_back(MakeSticker("stk-1", 0.0, 4.0));
        tl.visual.stickers[0].rect = NormalizedRect2D{0.1, 0.1, 0.25, 0.25};
        EvaluatedVisualFrame vis = EvaluateVisualFrame(tl, S(2.0));
        EXPECT_EQ(vis.layers.size(), size_t(1));
        vis.layers[0].animOffsetX = 0.1;
        std::vector<uint8_t> blue = MakeSolidBgra(64, 64, 255, 0, 0);
        RenderOpts ro;
        ro.overrideVisual = true;
        ro.visual = vis;
        ro.stickerImages.push_back(VisualBitmapRef{"stk-1", blue.data(), 64, 64, true});
        std::vector<uint8_t> shifted;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, shifted));
        double r = 0, g = 0, b = 0;
        MeanRegionRgb(shifted, W, H, 116, 28, 140, 44, r, g, b);
        EXPECT_GT(b, 240.0); EXPECT_LT(r, 10.0);
        MeanRegionRgb(shifted, W, H, 36, 28, 60, 44, r, g, b);
        EXPECT_LE(MaxRegionAbsDiff(plain, shifted, W, 36, 28, 60, 44), 2);
        // animScale 0.5 around the centre
        tl.visual.stickers[0].rect = NormalizedRect2D{0.4, 0.4, 0.2, 0.2};
        vis = EvaluateVisualFrame(tl, S(2.0));
        vis.layers[0].animScale = 0.5;
        ro.visual = vis;
        std::vector<uint8_t> scaled;
        EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, ro, scaled));
        MeanRegionRgb(scaled, W, H, 150, 85, 170, 95, r, g, b);
        EXPECT_GT(b, 240.0);
        EXPECT_LE(MaxRegionAbsDiff(plain, scaled, W, 130, 85, 140, 95), 2);
        EXPECT_LE(MaxRegionAbsDiff(plain, scaled, W, 176, 85, 190, 95), 2);
        EXPECT_GT(MaxRegionAbsDiff(plain, scaled, W, 150, 85, 170, 95), 100);
    }
    // Sticker drop shadow + frosted-glass backdrop. The backdrop reads back what
    // is under the sticker mid-pass, blurs it (3-pass box blur, same as the
    // privacy regions) and draws the patch inside the sticker layer; a
    // transparent-interior image lets the frosted card show through.
    {
        EditTimeline tl = base;
        tl.visual.stickers.push_back(MakeSticker("stk-1", 0.0, 4.0));
        tl.visual.stickers[0].rect = NormalizedRect2D{0.4, 0.4, 0.2, 0.2};   // 128..192 x 72..108 px
        // 64x64 P-BGRA: 4 px opaque red frame, fully transparent interior
        std::vector<uint8_t> frame(64u * 64u * 4u, 0u);
        for (uint32_t y = 0; y < 64u; ++y) {
            for (uint32_t x = 0; x < 64u; ++x) {
                if (x < 4u || y < 4u || x >= 60u || y >= 60u) {
                    uint8_t* p = frame.data() + (static_cast<size_t>(y) * 64u + x) * 4u;
                    p[2] = 255u;
                    p[3] = 255u;
                }
            }
        }
        RenderOpts ro;
        ro.stickerImages.push_back(VisualBitmapRef{"stk-1", frame.data(), 64, 64, true});
        ro.stickerImages[0].serial = 7001;   // asset-cache cookie: keys the GPU bitmap by identity
        std::vector<uint8_t> noBackdrop;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, noBackdrop));
        EXPECT_EQ(noBackdrop.size(), plain.size());
        // The frame itself is drawn (left border), and without a backdrop the 8 px
        // checker card shows unchanged through the transparent interior
        EXPECT_GT(MaxRegionAbsDiff(noBackdrop, plain, W, 128, 72, 132, 108), 100);
        EXPECT_LE(MaxRegionAbsDiff(plain, noBackdrop, W, 140, 84, 180, 100), 2);
        EXPECT_GT(RegionStdLuma(noBackdrop, W, H, 140, 84, 180, 100), 80.0);
        // Frosted glass: backdropBlur 1 (radius 9 px at this canvas height, 3-pass
        // box blur) flattens the checker but keeps its mean
        tl.visual.stickers[0].backdropBlur = 1.0;
        std::vector<uint8_t> frosted;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, frosted));
        EXPECT_EQ(frosted.size(), plain.size());
        if (frosted.size() == plain.size()) {
            EXPECT_LT(RegionStdLuma(frosted, W, H, 140, 84, 180, 100), 6.0);
            EXPECT_NEAR(RegionMean(frosted, W, H, 140, 84, 180, 100), RegionMean(plain, W, H, 140, 84, 180, 100), 8.0);
            // Confined to the sticker layer: the card outside the rect is untouched
            EXPECT_LE(MaxRegionAbsDiff(plain, frosted, W, 96, 72, 128, 108), 2);
            EXPECT_LE(MaxRegionAbsDiff(plain, frosted, W, 192, 72, 224, 108), 2);
            EXPECT_LE(MaxRegionAbsDiff(plain, frosted, W, 128, 40, 192, 72), 2);
        }
        // A weak backdrop keeps more structure than the full one
        tl.visual.stickers[0].backdropBlur = 0.15;
        std::vector<uint8_t> soft;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, soft));
        EXPECT_EQ(soft.size(), plain.size());
        if (soft.size() == plain.size() && frosted.size() == plain.size()) {
            EXPECT_GT(RegionStdLuma(soft, W, H, 140, 84, 180, 100), RegionStdLuma(frosted, W, H, 140, 84, 180, 100));
        }
        // Drop shadow darkens the card just below the sticker (outside its rect),
        // never brightens it, and leaves the far card untouched
        tl.visual.stickers[0].backdropBlur = 0.0;
        tl.visual.stickers[0].shadow = 1.0;
        std::vector<uint8_t> shadowed;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, shadowed));
        EXPECT_EQ(shadowed.size(), plain.size());
        if (shadowed.size() == plain.size()) {
            const double below = RegionMean(plain, W, H, 140, 110, 180, 114);
            EXPECT_GT(RegionMean(shadowed, W, H, 140, 110, 180, 114), below * 0.35);
            EXPECT_LT(RegionMean(shadowed, W, H, 140, 110, 180, 114), below * 0.75);
            EXPECT_LE(MaxRegionAbsDiff(plain, shadowed, W, 8, 8, 48, 48), 2);
        }
        // Identity-keyed bitmap cache: the same buffer at the same address with a
        // new serial is a new image (opaque green) and must not serve the stale
        // frame bitmap that was uploaded under the previous serial.
        tl.visual.stickers[0].shadow = 0.0;
        for (size_t i = 0; i < frame.size(); i += 4u) { frame[i + 1] = 255u; frame[i + 3] = 255u; }
        ro.stickerImages[0].serial = 7002;
        std::vector<uint8_t> green;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, green));
        EXPECT_EQ(green.size(), plain.size());
        if (green.size() == plain.size()) {
            double r = 0, g = 0, b = 0;
            MeanRegionRgb(green, W, H, 140, 84, 180, 100, r, g, b);
            EXPECT_GT(g, 240.0); EXPECT_LT(r + b, 12.0);
        }
    }
    // followMotion overlay is warped together with the screen
    {
        EditTimeline tl = base;
        OverlayVideoClip o = MakeOverlay("ovl-1", 0.0, 4.0);
        o.rect = NormalizedRect2D{0.6, 0.3, 0.2, 0.3};
        o.followMotion = true;
        tl.visual.overlays.push_back(o);
        std::vector<uint8_t> red = MakeSolidBgra(64, 64, 0, 0, 255);
        RenderOpts ro;
        ro.overlayFrames.push_back(VisualBitmapRef{"ovl-1", red.data(), 64, 64, false});
        MotionViewState view;
        view.zoom = 1.5;
        view.pitchDeg = 10.0;
        view.perspective = 0.4;
        MotionFrameState mf;
        mf.subframes.push_back(view);
        mf.motionActive = true;
        ro.useMotion = true;
        ro.motion = mf;
        std::vector<uint8_t> warped;
        EXPECT_TRUE(RenderScene(comp, tl, 2.0, nv12, W, H, W, H, ro, warped));
        const MotionHomography Hm = WarpH(W, H, view);
        double mx = 0, my = 0;
        EXPECT_TRUE(Hm.Inverse().Apply(224.0, 81.0, mx, my));
        double cx = 0, cy = 0;
        // Compare against the plain warped render (no visual track).
        std::vector<uint8_t> plainM;
        EXPECT_TRUE(RenderScene(comp, base, 2.0, nv12, W, H, W, H, ro, plainM));
        DiffCentroid(plainM, warped, W, H, cx, cy);
        EXPECT_NEAR(cx, mx, 8.0);
        EXPECT_NEAR(cy, my, 8.0);
        EXPECT_GT(std::abs(mx - 224.0), 10.0);   // sanity: the warp really moved it
    }
}

// ---------------------------------------------------------------------------
// (k) Asset cache (sticker LRU by bytes, overlay decoders LRU by count)
// ---------------------------------------------------------------------------
void TestVisualAssetCache() {
    ++g_testCases;
    // Overlay decoders: 3 sources through a 2-decoder cache (the decoder
    // opens through Media Foundation, so the calling thread needs COM + MF).
    {
        Fixture fx(L"mortalsc_v012_assets");
        EXPECT_TRUE(fx.ready);
        ScopedComMf mfGuard;
        EXPECT_TRUE(SUCCEEDED(mfGuard.com));
        EXPECT_TRUE(SUCCEEDED(mfGuard.mf));
        SynthMp4Spec spec;
        spec.width = 160;
        spec.height = 90;
        spec.fps = 30;
        spec.frameCount = 60;
        spec.greyCoded = true;
        spec.codeOffset = 20;
        std::array<fs::path, 3> paths = {fx.root / L"o0.mp4", fx.root / L"o1.mp4", fx.root / L"o2.mp4"};
        std::array<std::vector<int64_t>, 3> trackTs;
        for (size_t i = 0; i < paths.size(); ++i) {
            EXPECT_TRUE(CreateSynthMp4(paths[i], spec));
            EXPECT_TRUE(fs::is_regular_file(paths[i]));
            trackTs[i] = DecodedFrameTimestamps(paths[i]);
            EXPECT_EQ(trackTs[i].size(), size_t(60));
        }
        const std::string p0 = PathToUtf8(paths[0]);
        const std::string p1 = PathToUtf8(paths[1]);
        const std::string p2 = PathToUtf8(paths[2]);
        VisualAssetCache cache;
        cache.SetMaxOverlayDecoders(2);
        EXPECT_EQ(cache.GetStats().maxOverlayDecoders, size_t(2));
        auto tsFor = [&](const std::string& path, int frame) -> int64_t {
            const auto& ts = (path == p0) ? trackTs[0] : ((path == p1) ? trackTs[1] : trackTs[2]);
            if (frame >= 0 && static_cast<size_t>(frame) < ts.size()) {
                return ts[static_cast<size_t>(frame)] + 100000;
            }
            return S(frame / 30.0) + 100000;
        };
        auto fetchFrame = [&](const std::string& path, int frame, VisualAssetCache::OverlayFrame& out) {
            return cache.FetchOverlayFrame(path, tsFor(path, frame), out);
        };
        auto meanR = [](const VisualAssetCache::OverlayFrame& f) {
            uint64_t sum = 0;
            const uint64_t n = static_cast<uint64_t>(f.width) * f.height;
            for (uint64_t i = 0; i < n; ++i) sum += f.bgra->at(i * 4u + 2u);
            return static_cast<int>(sum / n);
        };
        auto fetch = [&](const std::string& path, int frame, uint8_t& r) {
            VisualAssetCache::OverlayFrame f;
            ErrorInfo e = fetchFrame(path, frame, f);
            if (!e.Ok()) {
                std::cerr << "[v0.12] FetchOverlayFrame failed: " << e.message << "\n";
                return false;
            }
            if (f.width != 160u || f.height != 90u || !f.bgra || f.bgra->size() != 160u * 90u * 4u) return false;
            r = static_cast<uint8_t>(meanR(f));
            return true;
        };
        uint8_t r0 = 0, r2 = 0, r1 = 0;
        EXPECT_TRUE(fetch(p0, 0, r0));
        EXPECT_EQ(cache.GetStats().overlayCount, size_t(1));
        EXPECT_TRUE(cache.HasOverlay(p0));
        EXPECT_TRUE(fetch(p2, 2, r2));
        EXPECT_EQ(cache.GetStats().overlayCount, size_t(2));
        EXPECT_TRUE(fetch(p1, 1, r1));
        EXPECT_LE(cache.GetStats().overlayCount, size_t(2));
        EXPECT_GE(cache.GetStats().overlayEvictions, 1u);
        // The decoded frame follows the grey code (f + 20) through the BT.709 limited conversion
        auto expectedR = [](int frame) {
            const double y = GreyCodeY(frame + 20);
            return static_cast<int>(std::lround((y - 16.0) * 255.0 / 219.0));
        };
        EXPECT_NEAR(static_cast<int>(r0), expectedR(0), 4);
        EXPECT_NEAR(static_cast<int>(r2), expectedR(2), 4);
        EXPECT_NEAR(static_cast<int>(r1), expectedR(1), 4);
        // The least recently used decoder was evicted, then re-opened on demand
        EXPECT_FALSE(cache.HasOverlay(p0));
        EXPECT_TRUE(fetch(p0, 0, r0));
        EXPECT_TRUE(cache.HasOverlay(p0));
        EXPECT_NEAR(static_cast<int>(r0), expectedR(0), 4);
        // Later frames decode too (floor rule: +10 ms lands inside frame f)
        uint8_t r30 = 0;
        EXPECT_TRUE(fetch(p1, 30, r30));
        EXPECT_NEAR(static_cast<int>(r30), expectedR(30), 4);
        // Sequential + forward/backward jumps through one cached decoder: every
        // fetch must return the frame for its own time (the reader updates its
        // frame buffer in place, so a stale conversion cache would repeat a frame).
        for (int f : {0, 1, 2, 3, 15, 29, 30, 31, 45, 59, 7, 20}) {
            uint8_t rf = 0;
            const bool okf = fetch(p1, f, rf);
            if (!okf) std::cerr << "[v0.12] overlay fetch failed at frame " << f << "\n";
            EXPECT_TRUE(okf);
            EXPECT_NEAR(static_cast<int>(rf), expectedR(f), 4);
        }

        // Handouts co-own their buffer: two layers on the SAME source at two
        // times (one composite frame) each keep their own pixels, and the
        // earlier one is not overwritten by the later decode.
        {
            VisualAssetCache::OverlayFrame fa, fb;
            EXPECT_TRUE(fetchFrame(p1, 10, fa).Ok());
            EXPECT_TRUE(fetchFrame(p1, 40, fb).Ok());
            EXPECT_TRUE(fa.bgra && fb.bgra);
            EXPECT_NE(fa.bgra.get(), fb.bgra.get());
            EXPECT_NE(fa.serial, fb.serial);
            EXPECT_NEAR(meanR(fa), expectedR(10), 4);
            EXPECT_NEAR(meanR(fb), expectedR(40), 4);
            // The same frame again reuses the slot's last buffer (same identity).
            VisualAssetCache::OverlayFrame fb2;
            EXPECT_TRUE(fetchFrame(p1, 40, fb2).Ok());
            EXPECT_EQ(fb2.serial, fb.serial);
            EXPECT_EQ(fb2.bgra.get(), fb.bgra.get());
            // A third distinct decode: the two earlier handouts are untouched.
            VisualAssetCache::OverlayFrame fc;
            EXPECT_TRUE(fetchFrame(p1, 0, fc).Ok());
            EXPECT_NE(fc.serial, fa.serial);
            EXPECT_NE(fc.serial, fb.serial);
            EXPECT_NEAR(meanR(fa), expectedR(10), 4);
            EXPECT_NEAR(meanR(fb), expectedR(40), 4);
            EXPECT_NEAR(meanR(fc), expectedR(0), 4);
        }
        // A handout survives decoder eviction (other sources pushed its
        // decoder out) and Clear(): the frame is co-owned, never dangling.
        {
            VisualAssetCache::OverlayFrame keep;
            EXPECT_TRUE(fetchFrame(p0, 5, keep).Ok());
            EXPECT_NEAR(meanR(keep), expectedR(5), 4);
            const uint64_t keepSerial = keep.serial;
            EXPECT_TRUE(fetch(p2, 50, r2));
            EXPECT_TRUE(fetch(p1, 51, r1));
            EXPECT_FALSE(cache.HasOverlay(p0));                    // decoder evicted
            EXPECT_TRUE(keep.bgra && keep.bgra->size() == 160u * 90u * 4u);
            EXPECT_NEAR(meanR(keep), expectedR(5), 4);             // pixels still valid
            cache.Clear();
            EXPECT_EQ(cache.GetStats().overlayCount, size_t(0));
            EXPECT_TRUE(keep.bgra != nullptr);
            EXPECT_EQ(keep.serial, keepSerial);
            EXPECT_NEAR(meanR(keep), expectedR(5), 4);
        }
        // Errors
        {
            VisualAssetCache::OverlayFrame f;
            ErrorInfo e = cache.FetchOverlayFrame(PathToUtf8(fx.root / L"missing.mp4"), 0, f);
            EXPECT_FALSE(e.Ok());
            EXPECT_TRUE(f.bgra == nullptr);
            e = cache.FetchOverlayFrame("", 0, f);
            EXPECT_FALSE(e.Ok());
            EXPECT_TRUE(Contains(e.message, "画中画视频路径为空"));
        }
        cache.Clear();
        EXPECT_EQ(cache.GetStats().overlayCount, size_t(0));
        EXPECT_FALSE(cache.HasOverlay(p0));
    }
    // Stickers: byte-capped LRU keyed by path; relative-path validation
    {
        Fixture fx(L"mortalsc_v012_stickers");
        EXPECT_TRUE(fx.ready);
        std::vector<uint8_t> blue = MakeSolidBgra(64, 64, 255, 0, 0);
        const std::string pkg = PathToUtf8(fx.pkg);
        fs::create_directories(fx.pkg / L"stickers");
        for (const char* n : {"a.png", "b.png", "c.png"}) {
            EXPECT_TRUE(SaveBgraBufferToPng(blue.data(), 64, 64, pkg + "/stickers/" + n).Ok());
        }
        VisualAssetCache cache;
        cache.SetStickerByteCap(40000);   // 16384 B per 64x64 image -> two fit
        EXPECT_EQ(cache.GetStats().stickerByteCap, size_t(40000));
        std::shared_ptr<const VisualImage> a, b, c;
        EXPECT_TRUE(cache.FetchSticker(pkg, "stickers/a.png", a).Ok());
        EXPECT_TRUE(a && a->width == 64u && a->height == 64u && a->bgra.size() == 64u * 64u * 4u);
        EXPECT_TRUE(cache.FetchSticker(pkg, "stickers/b.png", b).Ok());
        EXPECT_TRUE(b != nullptr);
        EXPECT_EQ(cache.GetStats().stickerCount, size_t(2));
        EXPECT_LE(cache.GetStats().stickerBytes, size_t(40000));
        // Same key -> same image (cached, no reload) and the same identity cookie
        std::shared_ptr<const VisualImage> b2;
        EXPECT_TRUE(cache.FetchSticker(pkg, "stickers/b.png", b2).Ok());
        EXPECT_EQ(b2.get(), b.get());
        EXPECT_EQ(cache.GetStats().stickerCount, size_t(2));
        EXPECT_NE(b->serial, 0u);
        EXPECT_EQ(b2->serial, b->serial);
        EXPECT_NE(a->serial, b->serial);
        // C evicts the LRU (a) from the cache; the handed-out `a` stays valid
        // (co-owned) and keeps its identity cookie.
        const uint64_t aSerial = a->serial;
        const uint8_t aPixel0 = a->bgra[0];
        EXPECT_TRUE(cache.FetchSticker(pkg, "stickers/c.png", c).Ok());
        EXPECT_TRUE(c != nullptr);
        EXPECT_LE(cache.GetStats().stickerCount, size_t(2));
        EXPECT_LE(cache.GetStats().stickerBytes, size_t(40000));
        EXPECT_GE(cache.GetStats().stickerEvictions, 1u);
        EXPECT_EQ(a->serial, aSerial);
        EXPECT_EQ(a->bgra[0], aPixel0);
        EXPECT_EQ(a->bgra.size(), 64u * 64u * 4u);
        // A again evicts b (the LRU); the reload gets a fresh identity cookie
        // (never equal to the evicted one) while the old `a` is still readable.
        std::shared_ptr<const VisualImage> a2;
        EXPECT_TRUE(cache.FetchSticker(pkg, "stickers/a.png", a2).Ok());
        EXPECT_NE(a2->serial, aSerial);
        EXPECT_LE(cache.GetStats().stickerCount, size_t(2));
        EXPECT_EQ(a->bgra[0], aPixel0);
        // Premultiplied opaque blue decodes as B=255 R=0
        EXPECT_EQ(a2->bgra[0], 255u);
        EXPECT_EQ(a2->bgra[2], 0u);
        EXPECT_EQ(a2->bgra[3], 255u);
        // Clear() drops the cache's references; held ones remain valid.
        cache.Clear();
        EXPECT_EQ(cache.GetStats().stickerCount, size_t(0));
        EXPECT_EQ(cache.GetStats().stickerBytes, size_t(0));
        EXPECT_EQ(a2->bgra[0], 255u);
        EXPECT_EQ(a2->serial != 0u, true);
        // Errors
        std::shared_ptr<const VisualImage> bad;
        ErrorInfo e = cache.FetchSticker(pkg, "stickers/..", bad);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(Contains(e.message, "贴纸图片路径不得包含 .."));
        e = cache.FetchSticker(pkg, "C:/x.png", bad);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(Contains(e.message, "贴纸图片路径必须为工程包内相对路径"));
        e = cache.FetchSticker(pkg, "/abs.png", bad);
        EXPECT_FALSE(e.Ok());
        // An empty package directory is refused instead of resolving relative
        // to the current working directory.
        e = cache.FetchSticker("", "stickers/a.png", bad);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(Contains(e.message, "工程目录为空"));
        e = cache.FetchSticker(pkg, "stickers/none.png", bad);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(Contains(e.message, "打开贴纸图片失败"));
        EXPECT_EQ(bad, nullptr);
        // Lowering the cap evicts down to the cap
        EXPECT_TRUE(cache.FetchSticker(pkg, "stickers/a.png", bad).Ok());
        EXPECT_TRUE(cache.FetchSticker(pkg, "stickers/b.png", bad).Ok());
        cache.SetStickerByteCap(20000);
        EXPECT_LE(cache.GetStats().stickerCount, size_t(2));
        cache.Clear();
        EXPECT_EQ(cache.GetStats().stickerCount, size_t(0));
        EXPECT_EQ(cache.GetStats().stickerBytes, size_t(0));
    }
}

// ---------------------------------------------------------------------------
// (l) Ripple remaps of visual clips (delete / insert / speed)
// ---------------------------------------------------------------------------
void TestRippleRemaps() {
    ++g_testCases;
    const EditTimeline base = PaperTimeline(4.0);
    // RippleDeleteRange [0.5, 1.5)
    {
        EditTimeline tl = base;
        BlurRegionClip b = MakeBlur("blur-1", 1.0, 2.0);
        b.fadeIn100ns = S(0.3);
        b.fadeOut100ns = S(0.3);
        tl.visual.blurRegions.push_back(b);
        tl.visual.blurRegions.push_back(MakeBlur("blur-2", 0.6, 0.8));
        tl.visual.spotlights.push_back(MakeSpot("spot-1", 2.5, 1.0));
        tl.visual.overlays.push_back(MakeOverlay("ovl-1", 2.0, 1.0));
        tl.visual.stickers.push_back(MakeSticker("stk-1", 0.0, 0.4));
        tl.visual.Sort();
        Result<EditTimeline> r = RippleDeleteRange(tl, S(0.5), S(1.5));
        EXPECT_TRUE(r.Ok());
        EXPECT_EQ(r.value.Duration100ns(), S(3.0));
        EXPECT_EQ(r.value.visual.blurRegions.size(), size_t(1));
        const BlurRegionClip& nb = r.value.visual.blurRegions[0];
        EXPECT_EQ(nb.id, "blur-1");
        EXPECT_EQ(nb.start100ns, S(0.5));
        EXPECT_EQ(nb.End100ns(), S(2.0));
        EXPECT_EQ(nb.fadeIn100ns, 2250000);
        EXPECT_EQ(nb.fadeOut100ns, 2250000);
        const SpotlightClip* sp = r.value.visual.FindSpotlight("spot-1");
        EXPECT_EQ(sp->start100ns, S(1.5));
        EXPECT_EQ(sp->End100ns(), S(2.5));
        EXPECT_EQ(r.value.visual.FindOverlay("ovl-1")->start100ns, S(1.0));
        EXPECT_EQ(r.value.visual.FindSticker("stk-1")->start100ns, 0);
        EXPECT_TRUE(JoinMessages(ValidateEditTimeline(r.value)) == "");
        // Sticker animation durations scale with the clip too
        EditTimeline t2 = base;
        StickerClip k = MakeSticker("stk-1", 1.0, 2.0);
        k.enterDuration100ns = S(1.0);
        k.exitDuration100ns = S(1.0);
        t2.visual.stickers.push_back(k);
        r = RippleDeleteRange(t2, S(1.0), S(2.0));
        EXPECT_EQ(r.value.visual.stickers[0].start100ns, S(1.0));
        EXPECT_EQ(r.value.visual.stickers[0].duration100ns, S(1.0));
        EXPECT_EQ(r.value.visual.stickers[0].enterDuration100ns, S(0.5));
        EXPECT_EQ(r.value.visual.stickers[0].exitDuration100ns, S(0.5));
    }
    // InsertBlack shifts later clips (end boundary inclusive)
    {
        EditTimeline tl = base;
        tl.visual.blurRegions.push_back(MakeBlur("blur-1", 0.8, 1.2));
        Result<EditTimeline> r = InsertBlack(tl, S(0.5), S(1.0));
        EXPECT_TRUE(r.Ok());
        EXPECT_EQ(r.value.Duration100ns(), S(5.0));
        EXPECT_EQ(r.value.visual.blurRegions[0].start100ns, S(1.8));
        EXPECT_EQ(r.value.visual.blurRegions[0].End100ns(), S(3.0));
        r = InsertBlack(r.value, S(1.8), S(0.5));
        EXPECT_TRUE(r.Ok());
        EXPECT_EQ(r.value.visual.blurRegions[0].start100ns, S(2.3));
        EXPECT_EQ(r.value.visual.blurRegions[0].End100ns(), S(3.5));
        // A clip ending exactly at the insert point does not move
        EditTimeline t2 = base;
        t2.visual.spotlights.push_back(MakeSpot("spot-1", 0.0, 0.5));
        r = InsertBlack(t2, S(0.5), S(1.0));
        EXPECT_EQ(r.value.visual.spotlights[0].start100ns, 0);
        EXPECT_EQ(r.value.visual.spotlights[0].End100ns(), S(0.5));
    }
    // RippleDeleteClip of the only clip -> everything gone (duration 0 is rejected for the last clip? no: keeps clip count)
    {
        EditTimeline tl = base;
        tl.visual.overlays.push_back(MakeOverlay("ovl-1", 1.0, 1.0));
        EditTimeline two = tl;
        EditClip c2{};
        c2.id = "clip-2";
        c2.kind = EditClipKind::Black;
        c2.duration100ns = S(1.0);
        c2.timelineStart100ns = S(4.0);
        two.clips.push_back(c2);
        two = NormalizeEditTimeline(two).value;
        two.visual.overlays.push_back(MakeOverlay("ovl-2", 4.0, 0.5));
        Result<EditTimeline> r = RippleDeleteClip(two, "clip-1");
        EXPECT_TRUE(r.Ok());
        EXPECT_EQ(r.value.Duration100ns(), S(1.0));
        EXPECT_EQ(r.value.visual.overlays.size(), size_t(1));
        EXPECT_EQ(r.value.visual.overlays[0].id, "ovl-2");
        EXPECT_EQ(r.value.visual.overlays[0].start100ns, 0);
    }
    // SetClipSpeed rescales inside the clip and shifts later clips
    {
        EditTimeline tl = base;
        BlurRegionClip b = MakeBlur("blur-1", 1.0, 2.0);
        b.fadeIn100ns = S(0.3);
        tl.visual.blurRegions.push_back(b);
        tl.visual.stickers.push_back(MakeSticker("stk-1", 3.0, 1.0));
        Result<EditTimeline> r = SetClipSpeed(tl, "clip-1", 2.0);
        EXPECT_TRUE(r.Ok());
        EXPECT_EQ(r.value.Duration100ns(), S(2.0));
        EXPECT_EQ(r.value.visual.blurRegions[0].start100ns, S(0.5));
        EXPECT_EQ(r.value.visual.blurRegions[0].End100ns(), S(1.5));
        EXPECT_EQ(r.value.visual.blurRegions[0].fadeIn100ns, 1500000);
        EXPECT_EQ(r.value.visual.stickers[0].start100ns, S(1.5));
        EXPECT_EQ(r.value.visual.stickers[0].duration100ns, S(0.5));
        EXPECT_TRUE(JoinMessages(ValidateEditTimeline(r.value)) == "");
    }
}

// ---------------------------------------------------------------------------
// (m) Export: overlays + stickers render, B-Roll audio volume/fade, fast path off
// ---------------------------------------------------------------------------
void TestExportVisuals() {
    ++g_testCases;
    Fixture fx(L"mortalsc_v012_export");
    EXPECT_TRUE(fx.ready);
    // Grey-coded screen (neutral chroma): the scene pipeline's RGB round trip
    // shifts saturated chroma codes, neutral luma codes come through unchanged.
    if (!fx.MakeScreen(30, 60, 320, 180, 220.0, true)) {
        EXPECT_TRUE(false);
        return;
    }
    const std::string pkg = PathToUtf8(fx.pkg);
    // B-Roll: 160x90 grey-coded (offset 20) with an 880 Hz tone
    SynthMp4Spec brollSpec;
    brollSpec.width = 160;
    brollSpec.height = 90;
    brollSpec.fps = 30;
    brollSpec.frameCount = 60;
    brollSpec.greyCoded = true;
    brollSpec.codeOffset = 20;
    brollSpec.toneHz = 880.0;
    EXPECT_TRUE(fx.MakeExternalWithSpec(L"broll.mp4", brollSpec));
    EditMediaSource broll{};
    broll.id = "src-broll";
    broll.kind = EditSourceKind::External;
    broll.path = PathToUtf8(fx.root / L"broll.mp4");
    broll.external = true;
    broll.displayName = "B-Roll";
    broll.width = 160;
    broll.height = 90;
    broll.fps = 30.0;
    broll.duration100ns = S(2.0);
    broll.hasAudio = true;
    broll.videoCodec = "h264";
    broll.audioCodec = "aac";
    Result<EditTimeline> loaded = LoadEditTimeline(pkg);
    EXPECT_TRUE(loaded.Ok());
    EditTimeline base = loaded.value;
    base.sources.push_back(broll);
    base = NormalizeEditTimeline(base).value;
    EXPECT_TRUE(SaveEditTimeline(pkg, base).Ok());

    // Blue sticker inside the package
    fs::create_directories(fx.pkg / L"stickers");
    std::vector<uint8_t> blue = MakeSolidBgra(16, 16, 255, 0, 0);
    EXPECT_TRUE(SaveBgraBufferToPng(blue.data(), 16, 16, pkg + "/stickers/blue.png").Ok());

    EditTimeline tl = base;
    OverlayVideoClip o = MakeOverlay("ovl-1", 0.0, 2.0, 0, "src-broll");
    o.rect = NormalizedRect2D{0.6, 0.6, 0.3, 0.3};
    o.fadeIn100ns = S(0.3);
    tl.visual.overlays.push_back(o);
    StickerClip k = MakeSticker("stk-1", 0.0, 2.0);
    k.imagePath = "stickers/blue.png";
    k.rect = NormalizedRect2D{0.05, 0.05, 0.2, 0.2};
    tl.visual.stickers.push_back(k);
    tl.visual.Sort();
    EXPECT_TRUE(JoinMessages(ValidateEditTimeline(tl)) == "");

    TimelineExportOptions opts;
    opts.fps = 30;
    EXPECT_TRUE(IsTimelineExportFastPathEligible(base, opts, 30, 1));
    EXPECT_FALSE(IsTimelineExportFastPathEligible(tl, opts, 30, 1));

    // Estimate reports the visual track
    {
        Result<TimelineExportEstimate> est = EstimateTimelineExport(tl, opts);
        EXPECT_TRUE(est.Ok());
        EXPECT_EQ(est.value.width, 320u);
        EXPECT_EQ(est.value.height, 180u);
    }

    auto exportWith = [&](const EditTimeline& t, const fs::path& out) {
        return ExportEditTimelineToMp4(pkg, t, PathToUtf8(out), &opts);
    };
    const fs::path mp4Vol1 = fx.root / L"visual_vol1.mp4";
    TimelineExportResult r1 = exportWith(tl, mp4Vol1);
    EXPECT_TRUE(r1.success);
    if (!r1.success) {
        std::cerr << "[v0.12] export failed: " << r1.error.message << "\n";
        return;
    }
    EXPECT_TRUE(r1.visualApplied);
    EXPECT_FALSE(r1.sceneApplied);      // no v0.10 scene clips: the visual track alone forced the scene pipeline
    EXPECT_FALSE(r1.usedFastPath);
    EXPECT_EQ(r1.videoFramesWritten, 60u);
    EXPECT_EQ(r1.estimate.width, 320u);
    EXPECT_EQ(r1.estimate.height, 180u);

    // Second export with the B-Roll volume at 0
    EditTimeline tlVol0 = UpdateOverlayVideoClip(tl, [&]() { OverlayVideoClip c = tl.visual.overlays[0]; c.volume = 0.0; return c; }()).value;
    const fs::path mp4Vol0 = fx.root / L"visual_vol0.mp4";
    TimelineExportResult r0 = exportWith(tlVol0, mp4Vol0);
    EXPECT_TRUE(r0.success);
    EXPECT_TRUE(r0.visualApplied);

    // Video: overlay shows the grey-coded B-Roll frame (code = srcIdx + 20), the sticker is blue.
    // Derive expected source frame indices via the container's real timestamps and the floor rule
    // (software H.264 B-picture reorder delay shifts container presentation start by +1 frame).
    const std::vector<int64_t> screenTs = DecodedFrameTimestamps(fx.pkg / L"tracks" / L"screen.mp4");
    const std::vector<int64_t> brollTs = DecodedFrameTimestamps(fx.root / L"broll.mp4");
    EXPECT_EQ(screenTs.size(), size_t(60));
    EXPECT_EQ(brollTs.size(), size_t(60));
    const auto outTimeAt = [](int frame) { return (static_cast<int64_t>(frame) * kSec) / 30; };
    const int brollIdx15 = FloorFrameIndex(brollTs, outTimeAt(15));
    const int brollIdx30 = FloorFrameIndex(brollTs, outTimeAt(30));
    const int screenIdx15 = FloorFrameIndex(screenTs, outTimeAt(15));
    const int screenIdx45 = FloorFrameIndex(screenTs, outTimeAt(45));
    for (const fs::path* path : {&mp4Vol1, &mp4Vol0}) {
        LumaProbeRect probe{};
        probe.x0 = 205; probe.y0 = 118; probe.x1 = 282; probe.y1 = 157;   // inside the overlay (192..288, 108..162)
        LumaProbeRect sprobe{};
        sprobe.x0 = 24; sprobe.y0 = 16; sprobe.x1 = 72; sprobe.y1 = 38;   // inside the sticker (16..80, 9..45)
        DecodedVideo dv;
        if (!DecodeMp4Frames(*path, dv, 0, &probe)) {
            EXPECT_TRUE(false);
            continue;
        }
        EXPECT_TRUE(dv.valid);
        EXPECT_EQ(dv.width, 320u);
        EXPECT_EQ(dv.height, 180u);
        EXPECT_GE(dv.frames.size(), size_t(60));
        if (dv.frames.size() < 31) continue;
        // B-Roll grey code: output frame f shows the B-Roll source frame selected by the floor rule
        EXPECT_NEAR(dv.frames[15].probeMeanY, GreyCodeY(brollIdx15 + 20), 3.0);
        EXPECT_NEAR(dv.frames[30].probeMeanY, GreyCodeY(brollIdx30 + 20), 3.0);
        EXPECT_NEAR(dv.frames[15].probeMeanCb, 128.0, 6.0);
        // Screen area outside the overlay / sticker still carries the screen code
        LumaProbeRect scprobe{};
        scprobe.x0 = 24; scprobe.y0 = 60; scprobe.x1 = 160; scprobe.y1 = 100;   // screen only
        DecodedVideo dsc;
        if (DecodeMp4Frames(*path, dsc, 0, &scprobe) && dsc.frames.size() > 45) {
            EXPECT_NEAR(dsc.frames[15].probeMeanY, GreyCodeY(screenIdx15), 1.5);
            EXPECT_NEAR(dsc.frames[45].probeMeanY, GreyCodeY(screenIdx45), 1.5);
        } else {
            EXPECT_TRUE(false);
        }
        // Sticker: decode again with the sticker probe
        DecodedVideo ds;
        if (DecodeMp4Frames(*path, ds, 0, &sprobe) && ds.frames.size() > 15) {
            EXPECT_GT(ds.frames[15].probeMeanCb, 140.0);
            EXPECT_GT(ds.frames[15].probeMeanB, ds.frames[15].probeMeanR + 60.0);
        } else {
            EXPECT_TRUE(false);
        }
    }

    // Audio: the B-Roll tone is mixed at its own volume and faded in with the overlay
    {
        DecodedAudio a1, a0;
        EXPECT_TRUE(DecodeMp4Audio(mp4Vol1, a1));
        EXPECT_TRUE(DecodeMp4Audio(mp4Vol0, a0));
        EXPECT_TRUE(a1.valid && a0.valid);
        EXPECT_EQ(a1.sampleRate, 48000u);
        EXPECT_GE(a1.Frames(), 90000u);
        const double v1 = GoertzelMag(a1, 0.5, 1.0, 880.0);
        const double v0 = GoertzelMag(a0, 0.5, 1.0, 880.0);
        EXPECT_GT(v1 / std::max(v0, 1e-9), 6.0);
        // Fade in (300 ms): the first 100 ms are clearly quieter than the plateau
        const double head = GoertzelMag(a1, 0.0, 0.1, 880.0);
        const double plateau = GoertzelMag(a1, 0.8, 1.2, 880.0);
        EXPECT_LT(head / plateau, 0.35);
        // The screen's own 220 Hz system tone is untouched by the B-Roll volume
        const double s1 = GoertzelMag(a1, 0.5, 1.0, 220.0);
        const double s0 = GoertzelMag(a0, 0.5, 1.0, 220.0);
        EXPECT_GT(s1 / s0, 0.8);
        EXPECT_LT(s1 / s0, 1.25);
        // Dominant frequency in the plateau window is the B-Roll tone
        const int64_t f0 = static_cast<int64_t>(0.5 * 48000);
        const double dom = GoertzelDominantHz(a1.pcm.data() + static_cast<size_t>(f0) * a1.channels,
                                              static_cast<size_t>(24000), a1.sampleRate, 700.0, 1100.0);
        EXPECT_GT(dom, 860.0);
        EXPECT_LT(dom, 900.0);
    }

    // Save / load round trip of the edited timeline is byte-stable
    {
        EXPECT_TRUE(SaveEditTimeline(pkg, tl).Ok());
        Result<EditTimeline> back = LoadEditTimeline(pkg);
        EXPECT_TRUE(back.Ok());
        EXPECT_EQ(SerializeEditTimelineJson(back.value), SerializeEditTimelineJson(tl));
        EXPECT_EQ(back.value.visual.overlays[0].sourceId, "src-broll");
        EXPECT_TRUE(JoinMessages(ValidateEditSourceFiles(back.value, pkg)) == "");

        // B-Roll sources (often never on the main track) and sticker files are
        // checked up front, so a missing file fails before the encoder runs
        // instead of mid-export when the layer first becomes active.
        {
            EditTimeline t = back.value;
            for (auto& src : t.sources) {
                if (src.id == "src-broll") src.path = PathToUtf8(fx.root / L"moved-away.mp4");
            }
            const std::string missingOvl = JoinMessages(ValidateEditSourceFiles(t, pkg));
            EXPECT_TRUE(Contains(missingOvl, "媒体文件不存在"));
            EXPECT_TRUE(Contains(missingOvl, "moved-away.mp4"));
            EXPECT_TRUE(Contains(missingOvl, "src-broll"));
            t = back.value;
            t.visual.stickers[0].imagePath = "stickers/gone.png";
            const std::string missingStk = JoinMessages(ValidateEditSourceFiles(t, pkg));
            EXPECT_TRUE(Contains(missingStk, "贴纸图片不存在"));
            EXPECT_TRUE(Contains(missingStk, "gone.png"));
            EXPECT_TRUE(Contains(missingStk, "贴纸 stk-1"));
            EXPECT_FALSE(Contains(missingStk, "媒体文件不存在"));
            // A sticker without a path is reported too.
            t = back.value;
            t.visual.stickers[0].imagePath.clear();
            EXPECT_TRUE(Contains(JoinMessages(ValidateEditSourceFiles(t, pkg)), "贴纸 stk-1 缺少图片路径"));
            // An overlay whose source is not registered at all.
            t = back.value;
            t.visual.overlays[0].sourceId = "src-nowhere";
            EXPECT_TRUE(Contains(JoinMessages(ValidateEditSourceFiles(t, pkg)), "引用了不存在的媒体来源 src-nowhere"));
        }

        // v0.13.x: the audio-only export never decodes sticker images, so the
        // AudioMix scope of ValidateEditSourceFiles skips them while still checking
        // the B-Roll video sources (their audio is part of the mix). A missing
        // sticker PNG therefore still refuses the MP4 export up front but no
        // longer blocks the .m4a.
        {
            EditTimeline t = back.value;
            t.visual.stickers[0].imagePath = "stickers/gone.png";
            EXPECT_TRUE(JoinMessages(ValidateEditSourceFiles(t, pkg, EditSourceFileScope::AudioMix)) == "");
            EXPECT_TRUE(Contains(JoinMessages(ValidateEditSourceFiles(t, pkg)), "贴纸图片不存在"));
            EXPECT_TRUE(Contains(JoinMessages(ValidateEditSourceFiles(t, pkg, EditSourceFileScope::All)), "贴纸图片不存在"));
            EditTimeline t2 = back.value;
            for (auto& src : t2.sources) {
                if (src.id == "src-broll") src.path = PathToUtf8(fx.root / L"moved-away.mp4");
            }
            const std::string ovlAudioScope = JoinMessages(ValidateEditSourceFiles(t2, pkg, EditSourceFileScope::AudioMix));
            EXPECT_TRUE(Contains(ovlAudioScope, "媒体文件不存在"));
            EXPECT_TRUE(Contains(ovlAudioScope, "moved-away.mp4"));
            EditTimeline t3 = back.value;
            t3.visual.stickers[0].imagePath.clear();
            EXPECT_TRUE(JoinMessages(ValidateEditSourceFiles(t3, pkg, EditSourceFileScope::AudioMix)) == "");
            EXPECT_TRUE(Contains(JoinMessages(ValidateEditSourceFiles(t3, pkg)), "贴纸 stk-1 缺少图片路径"));

            // MP4: refused before an encoder is created, nothing written.
            const fs::path refusedMp4 = fx.root / L"sticker_gone.mp4";
            TimelineExportResult mp4 = exportWith(t, refusedMp4);
            EXPECT_FALSE(mp4.success);
            EXPECT_TRUE(Contains(mp4.error.message, "贴纸图片不存在"));
            EXPECT_FALSE(fs::exists(refusedMp4));

            // .m4a: the mix does not need the image, the export succeeds.
            const fs::path goneM4a = fx.root / L"sticker_gone.m4a";
            const TimelineAudioExportResult au = ExportEditTimelineToM4a(pkg, t, PathToUtf8(goneM4a), nullptr);
            EXPECT_TRUE(au.success);
            if (!au.success) std::cerr << "[v0.12] m4a export with a missing sticker failed: " << au.error.message << "\n";
            EXPECT_TRUE(fs::exists(goneM4a));
            EXPECT_TRUE(au.fileSizeBytes > 1000);
            EXPECT_FALSE(fs::exists(fx.root / L"sticker_gone.m4a.partial.m4a"));
        }
    }

    // (n) Preview == export: same frame at 0.5 s (and at low resolution)
    {
        TimelinePreviewOpenOptions po;
        po.width = 320;
        po.height = 180;
        po.includeCamera = false;
        po.motionEnabled = true;
        TimelinePreviewSession sess;
        EXPECT_TRUE(sess.Open(pkg, tl, po).Ok());
        EXPECT_TRUE(sess.HasVisual());
        EXPECT_FALSE(sess.HasScene());   // scene track identity; the frames still go through the scene path
        TimelinePreviewFrameResult fr = sess.RenderFrame(S(0.5));
        EXPECT_TRUE(fr.success);
        EXPECT_TRUE(fr.visualApplied);
        EXPECT_TRUE(fr.sceneApplied);
        EXPECT_EQ(fr.width, 320u);
        EXPECT_EQ(fr.height, 180u);
        // Export frame 15 (t = 0.5 s) decoded with the same probe
        LumaProbeRect probe{};
        probe.x0 = 205; probe.y0 = 118; probe.x1 = 282; probe.y1 = 157;
        DecodedVideo dv;
        EXPECT_TRUE(DecodeMp4Frames(mp4Vol1, dv, 16, &probe));
        EXPECT_EQ(dv.frames.size(), size_t(16));
        double pr = 0, pg = 0, pb = 0;
        MeanRegionRgb(fr.bgraPixels, 320, 180, 205, 118, 282, 157, pr, pg, pb);
        EXPECT_NEAR(pr, dv.frames[15].probeMeanR, 16.0);
        EXPECT_NEAR(pg, dv.frames[15].probeMeanG, 16.0);
        EXPECT_NEAR(pb, dv.frames[15].probeMeanB, 16.0);
        // Deterministic
        TimelinePreviewFrameResult fr2 = sess.RenderFrame(S(0.5));
        EXPECT_EQ(fr.bgraPixels, fr2.bgraPixels);
        // Low-res preview (160x90): the overlay still sits at the same relative place
        EXPECT_TRUE(sess.SetOutputSize(160, 90).Ok());
        TimelinePreviewFrameResult lo = sess.RenderFrame(S(0.5));
        EXPECT_TRUE(lo.success);
        EXPECT_EQ(lo.width, 160u);
        EXPECT_EQ(lo.height, 90u);
        EXPECT_TRUE(lo.visualApplied);
        double lr = 0, lg = 0, lb = 0;
        MeanRegionRgb(lo.bgraPixels, 160, 90, 103, 60, 141, 79, lr, lg, lb);
        EXPECT_NEAR(lr, dv.frames[15].probeMeanR, 20.0);
        EXPECT_NEAR(lg, dv.frames[15].probeMeanG, 20.0);
        EXPECT_NEAR(lb, dv.frames[15].probeMeanB, 20.0);
        // A timeline without visuals reports no visual pipeline
        TimelinePreviewSession plainSess;
        EXPECT_TRUE(plainSess.Open(pkg, base, po).Ok());
        EXPECT_FALSE(plainSess.HasVisual());
        TimelinePreviewFrameResult pf = plainSess.RenderFrame(S(0.5));
        EXPECT_TRUE(pf.success);
        EXPECT_FALSE(pf.visualApplied);
    }
}

// ---------------------------------------------------------------------------
// (o) CLI --timeline-visual
// ---------------------------------------------------------------------------
void TestCliVisual() {
    ++g_testCases;
    // Make sure the CLI is available at all
    std::string probe;
    if (RunCli(probe, {"--help"}) < 0) {
        std::cerr << "[v0.12] mortalsc-cli.exe not found; CLI tests skipped\n";
        EXPECT_TRUE(false);
        return;
    }
    EXPECT_TRUE(Contains(probe, "--timeline-visual"));
    EXPECT_TRUE(Contains(probe, "--visual-overlay-add"));

    Fixture fx(L"mortalsc_v012_cli");
    EXPECT_TRUE(fx.ready);
    if (!fx.MakeScreen(30, 60)) {
        EXPECT_TRUE(false);
        return;
    }
    const std::string pkg = PathToUtf8(fx.pkg);
    SynthMp4Spec brollSpec;
    brollSpec.width = 160;
    brollSpec.height = 90;
    brollSpec.fps = 30;
    brollSpec.frameCount = 60;
    brollSpec.greyCoded = true;
    brollSpec.codeOffset = 20;
    EXPECT_TRUE(fx.MakeExternalWithSpec(L"broll.mp4", brollSpec));
    EditMediaSource broll{};
    broll.id = "src-broll";
    broll.kind = EditSourceKind::External;
    broll.path = PathToUtf8(fx.root / L"broll.mp4");
    broll.external = true;
    broll.displayName = "B-Roll";
    broll.width = 160;
    broll.height = 90;
    broll.fps = 30.0;
    broll.duration100ns = S(2.0);
    Result<EditTimeline> loaded = LoadEditTimeline(pkg);
    EXPECT_TRUE(loaded.Ok());
    EditTimeline base = loaded.value;
    base.sources.push_back(broll);
    base = NormalizeEditTimeline(base).value;
    EXPECT_TRUE(SaveEditTimeline(pkg, base).Ok());
    const fs::path timelineFile = PathFromUtf8(EditTimelinePathUtf8(pkg));
    // Sticker image outside the package
    std::vector<uint8_t> blue = MakeSolidBgra(16, 16, 255, 0, 0);
    const fs::path bluePng = fx.root / L"blue.png";
    EXPECT_TRUE(SaveBgraBufferToPng(blue.data(), 16, 16, PathToUtf8(bluePng)).Ok());

    auto readTimelineFile = [&]() {
        std::vector<uint8_t> bytes;
        ReadFileBytes(timelineFile, bytes);
        return bytes;
    };
    auto runOk = [&](const std::vector<std::string>& args, const std::vector<std::string>& needles) {
        std::string out;
        const int rc = RunCli(out, args);
        EXPECT_EQ(rc, 0);
        if (rc != 0) std::cerr << out << "\n";
        for (const auto& n : needles) ExpectCliOutputContains(out, n);
        return out;
    };
    auto runFail = [&](const std::vector<std::string>& args, const std::vector<std::string>& needles) {
        const std::vector<uint8_t> before = readTimelineFile();
        std::string out;
        const int rc = RunCli(out, args);
        EXPECT_EQ(rc, 1);
        if (rc != 1) std::cerr << out << "\n";
        for (const auto& n : needles) ExpectCliOutputContains(out, n);
        EXPECT_EQ(readTimelineFile(), before);
    };

    // Base state
    runOk({"--timeline-info", pkg}, {"visualBlur=0 visualSpotlight=0 visualOverlays=0 visualStickers=0 visualActive=0", "视觉 默认"});

    // Dry runs never write
    {
        const std::vector<uint8_t> before = readTimelineFile();
        runOk({"--timeline-visual", pkg, "--visual-blur-add", "--dry-run", "--at-sec", "0.5", "--duration", "1", "--visual-rect", "0.1,0.1,0.3,0.3"},
              {"TIMELINE_VISUAL ok=1 saved=0", "op=blur-add", "id=blur-1", "(dry run)"});
        EXPECT_EQ(readTimelineFile(), before);
        runOk({"--timeline-visual", pkg, "--visual-sticker-add", "--dry-run", "--visual-image", PathToUtf8(bluePng)},
              {"TIMELINE_VISUAL ok=1 saved=0", "op=sticker-add", "image=stickers/blue.png copied=0", "(dry run)"});
        EXPECT_EQ(readTimelineFile(), before);
        EXPECT_FALSE(fs::exists(fx.pkg / L"stickers" / L"blue.png"));
    }

    // Adds
    runOk({"--timeline-visual", pkg, "--visual-blur-add", "--at-sec", "0.5", "--duration", "1", "--visual-rect", "0.1,0.1,0.3,0.3", "--visual-blur", "0.8"},
          {"TIMELINE_VISUAL ok=1 saved=1", "op=blur-add", "blurs=1", "id=blur-1", "file="});
    runOk({"--timeline-visual", pkg, "--visual-spotlight-add", "--at-sec", "1", "--duration", "1", "--visual-dimming", "0.7", "--visual-radius", "0.5"},
          {"TIMELINE_VISUAL ok=1 saved=1", "op=spotlight-add", "spotlights=1", "id=spot-1"});
    runOk({"--timeline-visual", pkg, "--visual-overlay-add", "--source-id", "src-broll", "--at-sec", "0", "--duration", "2", "--visual-volume", "0.5"},
          {"TIMELINE_VISUAL ok=1 saved=1", "op=overlay-add", "overlays=1", "id=ovl-1", "source=src-broll"});
    runOk({"--timeline-visual", pkg, "--visual-sticker-add", "--visual-image", PathToUtf8(bluePng), "--at-sec", "0", "--duration", "2"},
          {"TIMELINE_VISUAL ok=1 saved=1", "op=sticker-add", "stickers=1", "id=stk-1", "image=stickers/blue.png copied=1"});
    EXPECT_TRUE(fs::is_regular_file(fx.pkg / L"stickers" / L"blue.png"));
    {
        Result<EditTimeline> tl = LoadEditTimeline(pkg);
        EXPECT_TRUE(tl.Ok());
        EXPECT_EQ(tl.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_EQ(tl.value.visual.blurRegions.size(), size_t(1));
        EXPECT_NEAR(tl.value.visual.blurRegions[0].blurStrength, 0.8, 1e-12);
        EXPECT_NEAR(tl.value.visual.blurRegions[0].rect.width, 0.3, 1e-12);
        EXPECT_NEAR(tl.value.visual.spotlights[0].dimming, 0.7, 1e-12);
        EXPECT_NEAR(tl.value.visual.overlays[0].volume, 0.5, 1e-12);
        EXPECT_EQ(tl.value.visual.stickers[0].imagePath, "stickers/blue.png");
    }
    // Info lists every family
    runOk({"--timeline-info", pkg},
          {"Privacy Blur:", "Spotlights:", "Overlay Videos:", "Stickers:", "blur-1 L0 0.500 - 1.500", "spot-1", "ovl-1", "stk-1",
           "visualBlur=1 visualSpotlight=1 visualOverlays=1 visualStickers=1 visualActive=1", "图层在摄像头下方"});
    // Update / remove / organize / above-camera
    runOk({"--timeline-visual", pkg, "--visual-update", "ovl-1", "--visual-volume", "0", "--visual-opacity", "0.8"},
          {"TIMELINE_VISUAL ok=1 saved=1", "op=update", "id=ovl-1 source=src-broll"});
    {
        Result<EditTimeline> tl = LoadEditTimeline(pkg);
        EXPECT_NEAR(tl.value.visual.FindOverlay("ovl-1")->volume, 0.0, 1e-12);
        EXPECT_NEAR(tl.value.visual.FindOverlay("ovl-1")->opacity, 0.8, 1e-12);
        EXPECT_EQ(tl.value.visual.FindOverlay("ovl-1")->start100ns, 0);
        EXPECT_EQ(tl.value.visual.FindOverlay("ovl-1")->duration100ns, S(2.0));
    }
    runOk({"--timeline-visual", pkg, "--visual-remove", "spot-1"}, {"TIMELINE_VISUAL ok=1 saved=1", "op=remove", "spotlights=0", "id=spot-1"});
    runOk({"--timeline-visual", pkg, "--visual-overlay-add", "--source-id", "src-broll", "--at-sec", "0.5", "--duration", "1.5", "--visual-track", "3"},
          {"TIMELINE_VISUAL ok=1 saved=1", "id=ovl-2", "overlays=2"});
    runOk({"--timeline-visual", pkg, "--visual-organize"}, {"TIMELINE_VISUAL ok=1 saved=1", "op=organize", "changed=1"});
    {
        Result<EditTimeline> tl = LoadEditTimeline(pkg);
        EXPECT_EQ(tl.value.visual.FindOverlay("ovl-2")->track, 1);
        EXPECT_EQ(tl.value.visual.FindOverlay("ovl-1")->track, 0);
    }
    runOk({"--timeline-visual", pkg, "--visual-organize"}, {"op=organize", "changed=0"});
    runOk({"--timeline-visual", pkg, "--visual-above-camera", "1"}, {"TIMELINE_VISUAL ok=1 saved=1", "op=above-camera", "aboveCamera=1"});
    runOk({"--timeline-info", pkg}, {"图层在摄像头上方"});
    runOk({"--timeline-visual", pkg, "--visual-above-camera", "0"}, {"TIMELINE_VISUAL ok=1 saved=1", "op=above-camera", "aboveCamera=0"});
    runOk({"--timeline-visual", pkg, "--visual-update", "stk-1", "--visual-enter", "pop", "--visual-stroke-color", "#80FF8080", "--visual-stroke", "3"},
          {"TIMELINE_VISUAL ok=1 saved=1", "op=update", "id=stk-1"});
    {
        Result<EditTimeline> tl = LoadEditTimeline(pkg);
        EXPECT_EQ(tl.value.visual.FindSticker("stk-1")->enterAnimation, StickerAnimation::Pop);
        EXPECT_EQ(tl.value.visual.FindSticker("stk-1")->strokeColorRgba, 0x80FF8080u);
    }
    // Export (estimate + real) reports the visual pipeline
    runOk({"--timeline-export", pkg, "--estimate-only"}, {"TIMELINE_ESTIMATE", " visual=1"});
    runOk({"--timeline-export", pkg, PathToUtf8(fx.root / L"cli_out.mp4"), "--export-quality", "compact"},
          {"TIMELINE_EXPORT success=1", " visual=1", "fastPath=0"});

    // Negative matrix: exit code 1, message, nothing written
    const std::string tv = "--timeline-visual";
    runFail({tv, pkg}, {"requires one operation"});
    runFail({tv, pkg, "--visual-blur-add", "--visual-spotlight-add"}, {"only one --visual-* operation per invocation"});
    runFail({tv, pkg, "--visual-overlay-add"}, {"--visual-overlay-add requires --source-id <id>."});
    runFail({tv, pkg, "--visual-sticker-add"}, {"--visual-sticker-add requires --visual-image <path>."});
    runFail({tv, pkg, "--visual-sticker-add", "--visual-image", PathToUtf8(fx.root / L"nope.png")},
            {"Sticker image copy failed", "贴纸图片不存在"});
    runFail({tv, pkg, "--visual-update", "blur-none", "--visual-blur", "0.3"}, {"no visual clip with id 'blur-none'."});
    runFail({tv, pkg, "--visual-remove", "blur-none"}, {"no visual clip with id 'blur-none'."});
    runFail({tv, pkg, "--visual-update", "ovl-1"}, {"requires at least one"});
    runFail({tv, pkg, "--visual-remove", "ovl-2", "--visual-opacity", "0.5"}, {"does not take --visual-* property options."});
    runFail({tv, pkg, "--visual-organize", "--visual-blur", "0.5"}, {"does not take --visual-* property options."});
    runFail({tv, pkg, "--visual-blur-add", "--visual-dimming", "0.5"}, {"--visual-dimming is not valid for a blur clip."});
    runFail({tv, pkg, "--visual-blur-add", "--visual-image", PathToUtf8(bluePng)}, {"--visual-image is not valid for a blur clip."});
    runFail({tv, pkg, "--visual-update", "ovl-1", "--visual-blur", "0.5"}, {"--visual-blur is not valid for a overlay clip."});
    runFail({tv, pkg, "--visual-update", "blur-1", "--visual-volume", "0.5"}, {"--visual-volume is not valid for a blur clip."});
    runFail({tv, pkg, "--visual-overlay-add", "--source-id", "src-none"}, {"Visual edit (--visual-overlay-add) failed", "引用了不存在的媒体来源"});
    runFail({tv, pkg, "--visual-overlay-add", "--source-id", "src-broll", "--visual-speed", "5"}, {"Invalid --visual-speed"});
    runFail({tv, pkg, "--visual-blur-add", "--visual-radius", "2"}, {"Invalid --visual-radius"});
    runFail({tv, pkg, "--visual-blur-add", "--visual-track", "4"}, {"Invalid --visual-track"});
    runFail({tv, pkg, "--visual-above-camera", "2"}, {"Invalid --visual-above-camera flag"});
    runFail({tv, pkg, "--visual-sticker-add", "--visual-image", PathToUtf8(bluePng), "--visual-enter", "wiggle"}, {"Invalid --visual-enter"});
    runFail({tv, pkg, "--visual-sticker-add", "--visual-image", PathToUtf8(bluePng), "--visual-stroke-color", "red"}, {"Invalid --visual-stroke-color"});
    runFail({tv, pkg, "--visual-overlay-add", "--source-id", "src-broll", "--visual-mask", "hexagon"}, {"Invalid --visual-mask"});
    runFail({tv, pkg, "--visual-blur-add", "--visual-rect", "0.1,0.1,0"}, {"Invalid --visual-rect"});
    runFail({tv, pkg, "--visual-blur-add", "--visual-rect", "0.9,0.9,0.3,0.3"}, {"Invalid --visual-rect (expected l,t,w,h inside [0, 1]"});
    runFail({tv, pkg, "--visual-blur-add", "--visual-fade-in", "abc"}, {"Invalid --visual-fade-in"});
    runFail({tv, pkg, "--visual-sticker-add", "--visual-image", PathToUtf8(bluePng), "--visual-enter-dur", "6"}, {"Invalid --visual-enter-dur"});
    runFail({tv, pkg, "--visual-blur-add", "--at-sec", "10"}, {"Visual edit (--visual-blur-add) failed", "超出时间线末尾"});
    runFail({tv, pkg, "--visual-blur-add", "--duration", "0"}, {"Invalid --duration for --visual-blur-add"});
    runFail({tv, pkg, "--visual-blur-add", "--at-sec", "-1"}, {"Invalid --at-sec"});
    // Exactly one operation per invocation: a repeated (or second) op is an
    // error even when the first one would have been valid on its own.
    runFail({tv, pkg, "--visual-organize", "--visual-organize"}, {"only one --visual-* operation per invocation"});
    runFail({tv, pkg, "--visual-remove", "ovl-2", "--visual-update", "ovl-1", "--visual-opacity", "0.5"},
            {"only one --visual-* operation per invocation"});
    runFail({tv, pkg, "--visual-blur-add", "--visual-spotlight-add", "--at-sec", "0.5"}, {"only one --visual-* operation per invocation"});
    // Non-timed operations do not take --at-sec / --duration
    runFail({tv, pkg, "--visual-organize", "--at-sec", "1"}, {"--visual-organize does not take --at-sec / --duration"});
    runFail({tv, pkg, "--visual-above-camera", "1", "--duration", "1"}, {"--visual-above-camera does not take --at-sec / --duration"});
    runFail({tv, pkg, "--visual-remove", "ovl-2", "--at-sec", "1", "--duration", "1"}, {"--visual-remove does not take --at-sec / --duration"});
    // --timeline-visual is a package command of its own
    runFail({tv, pkg, "--visual-organize", "--timeline-canvas", pkg}, {"--timeline-visual cannot be combined with --timeline-canvas"});
    runFail({tv, pkg, "--visual-organize", "--timeline-auto-zoom", pkg}, {"--timeline-visual cannot be combined with --timeline-auto-zoom"});
    runFail({tv, pkg, "--visual-organize", "--timeline-trim", pkg}, {"--timeline-visual cannot be combined with a --timeline-* edit command"});
    // ... including the v0.11 audio command family: those combinations are
    // refused by the v0.11 exclusivity checks (which list --timeline-visual as
    // another --timeline-* command), in both argument orders.
    runFail({tv, pkg, "--visual-organize", "--timeline-audio", pkg, "--audio-duck", "1"},
            {"--timeline-audio* commands cannot be combined with other --timeline-*"});
    runFail({"--timeline-audio", pkg, "--audio-duck", "1", "--timeline-visual", pkg, "--visual-organize"},
            {"--timeline-audio* commands cannot be combined with other --timeline-*"});
    runFail({tv, pkg, "--visual-organize", "--export-audio-m4a", pkg},
            {"--export-audio-m4a cannot be combined with other --timeline-*"});
    runFail({tv, pkg, "--visual-organize", "--sound-synth-render", PathToUtf8(fx.root / L"mix.wav")},
            {"--sound-synth-render cannot be combined with timeline commands"});
    // ... and with --timeline-info / --timeline-export: --timeline-info used to be
    // dispatched first (silently dropping the visual edit) and --timeline-export used
    // to be silently dropped by the visual dispatch. Both are refused up front in
    // either argument order; no export file is created.
    const std::string neverMp4 = PathToUtf8(fx.root / L"never_written.mp4");
    runFail({tv, pkg, "--visual-organize", "--timeline-info", pkg},
            {"--timeline-visual cannot be combined with --timeline-info; run them as separate invocations."});
    runFail({"--timeline-info", pkg, tv, pkg, "--visual-organize"},
            {"--timeline-visual cannot be combined with --timeline-info; run them as separate invocations."});
    runFail({tv, pkg, "--visual-organize", "--timeline-export", pkg, neverMp4, "--estimate-only"},
            {"--timeline-visual cannot be combined with --timeline-export; run them as separate invocations."});
    // ... and for a real (non --estimate-only) export request in the other argument
    // order: the exclusivity check runs before any dispatch, so the export never
    // starts and the output file is not created.
    runFail({"--timeline-export", pkg, neverMp4, tv, pkg, "--visual-organize"},
            {"--timeline-visual cannot be combined with --timeline-export; run them as separate invocations."});
    EXPECT_FALSE(fs::exists(fx.root / L"never_written.mp4"));
    // Orphans and conflicts with the other command families
    // Orphan options: reported before the command runs (so pair them with --timeline-info)
    runFail({"--timeline-info", pkg, "--visual-blur-add"}, {"--visual-blur-add requires --timeline-visual."});
    runFail({"--timeline-info", pkg, "--visual-blur", "0.5"}, {"--visual-blur requires --timeline-visual."});
    runFail({tv, pkg, "--visual-bogus"}, {"Unknown option: --visual-bogus"});
    runFail({"--timeline-info", pkg, "--dry-run"}, {"--dry-run requires a --timeline-* edit command."});
    runFail({tv, pkg, "--visual-blur-add", "--source-id", "x"}, {"--source-id is only valid with --visual-overlay-add."});
    runFail({tv, pkg, "--visual-blur-add", "--clip-id", "clip-1"}, {"--clip-id is not valid with --timeline-visual."});
    runFail({tv, pkg, "--visual-blur-add", "--media", "x.mp4"}, {"--media is not valid with --timeline-visual."});
    runFail({"--timeline-info", pkg, "--visual-organize"}, {"--visual-organize requires --timeline-visual."});
    runFail({tv, PathToUtf8(fx.root / L"nope.mortalsc"), "--visual-organize"}, {"Timeline load failed"});
    // The failing edits above never touched the file: the saved timeline is still valid
    {
        Result<EditTimeline> tl = LoadEditTimeline(pkg);
        EXPECT_TRUE(tl.Ok());
        EXPECT_EQ(tl.value.visual.blurRegions.size(), size_t(1));
        EXPECT_EQ(tl.value.visual.spotlights.size(), size_t(0));
        EXPECT_EQ(tl.value.visual.overlays.size(), size_t(2));
        EXPECT_EQ(tl.value.visual.stickers.size(), size_t(1));
    }
}

} // namespace

int main() {
    std::cout << "=== MortalSC v0.12 Visual Overlay Unit Tests ===\n";
    TestEnumsAndNames();
    TestModelEdits();
    TestValidation();
    TestJsonPersistence();
    TestCanvasSnap();
    TestOrganizeLayers();
    TestEvaluateVisualFrame();
    TestStickerAnimations();
    TestPrivacyMasks();
    TestCompositorVisuals();
    TestVisualAssetCache();
    TestRippleRemaps();
    TestExportVisuals();
    TestCliVisual();

    std::cout << "Cases: " << g_testCases
              << ", Passed: " << g_passed
              << " | Failed: " << g_failed << "\n";
    return (g_failed == 0) ? 0 : 1;
}
