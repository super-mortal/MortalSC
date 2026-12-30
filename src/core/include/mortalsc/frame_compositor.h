#pragma once

#include "mortalsc/canvas_layout.h"
#include "mortalsc/cursor_motion.h"
#include "mortalsc/motion_track.h"
#include "mortalsc/scene_timeline.h"
#include "mortalsc/subtitle_track.h"
#include "mortalsc/types.h"
#include "mortalsc/visual_timeline.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

struct CompositorFrameState {
    EvaluatedCursorState cursor{};
    std::vector<ActiveKeyHint> keyHints;
    EvaluatedSubtitleFrame subtitle{};
};

// ---------------------------------------------------------------------------
// v0.9 camera-motion compositing (Auto-Zoom, 3D perspective, opening)
// ---------------------------------------------------------------------------

// Quality tier of the motion pipeline. Degradation rules are explicit so the
// preview and the export always agree:
//   * hardware GPU: 2x supersampling when neither motion blur nor depth of
//     field is active (both effects already average several samples per
//     pixel), otherwise 1x; up to 8 motion-blur sub-frames (4 with DoF); DoF
//     allowed.
//   * WARP (software rasterizer): no supersampling, at most 2 sub-frames and
//     no depth of field - the disc blur would exceed the frame budget by an
//     order of magnitude on a CPU device.
struct MotionQuality {
    int supersample = 1;    // per axis: 1 or 2
    int maxSubframes = 1;   // cap for EvaluateMotionFrame (1 = no blur)
    bool allowDof = false;
};
MotionQuality ResolveMotionQuality(bool hardwareAccelerated, const MotionTrack& track) noexcept;

// Row-major 3x3 projective matrix (homogeneous pixel coordinates).
struct MotionHomography {
    double m[9] = {1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};

    // out = (m * (x, y, 1)).xy / (m * (x, y, 1)).z; false when w == 0.
    bool Apply(double x, double y, double& outX, double& outY) const noexcept;
    MotionHomography Inverse() const noexcept;   // identity when singular
};

struct MotionHomographyInput {
    uint32_t canvasWidth = 0;
    uint32_t canvasHeight = 0;
    // Zoom viewport in canvas pixels (ComputeMotionViewport) - the part of
    // the 1x picture that fills the canvas.
    MotionRectD viewport{};
    // 3D pose (pitch / yaw / roll / perspective); the quad is uniformly
    // enlarged (overscan) until it covers the whole canvas, so a 3D clip
    // never exposes a black border.
    double pitchDeg = 0.0;
    double yawDeg = 0.0;
    double rollDeg = 0.0;
    double perspective = 0.0;
    // Opening pose applied on top (no overscan: scale < 1 / offsets /
    // rotation intentionally show the black canvas around the quad).
    double screenScale = 1.0;
    double screenOffsetX = 0.0;      // fraction of the canvas width
    double screenOffsetY = 0.0;      // fraction of the canvas height
    double screenPitchDeg = 0.0;
    double screenYawDeg = 0.0;
    double screenRollDeg = 0.0;
    double screenPerspective = 0.0;
};

// Output pixel centre -> input texel centre homography of one screen-quad
// pose (composition: zoom viewport -> 3D pose with overscan -> opening pose).
// Pure CPU double math; the GPU warp uploads the result. `outOverscan`
// (optional) receives the uniform coverage scale applied to the 3D quad.
MotionHomography ComputeMotionHomography(
    const MotionHomographyInput& input,
    double* outOverscan = nullptr) noexcept;

// Decal homography (output pixel centre -> poster texel centre) for the
// first-frame poster of the opening sequence.
MotionHomography ComputePosterHomography(
    uint32_t canvasWidth,
    uint32_t canvasHeight,
    const PosterElementState& poster) noexcept;

// Planar NV12 camera frame (tight Y plane + interleaved CbCr plane, same
// layout as export_detail::CameraFrameStore) -> tightly packed B8G8R8A8 with
// the identical BT.709 limited-range integer math as the compositor's own
// NV12 -> BGRA conversion, so the GPU camera PiP shows the same colours as
// the CPU PiP of the identity path.
void ConvertPlanarNv12ToBgraBt709(
    const uint8_t* yPlane,
    const uint8_t* uvPlane,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outBgra);

// One composited motion frame (NV12 in, NV12 or BGRA out). Evaluated by the
// caller with EvaluateMotionFrame() so preview and export share the math.
struct MotionCompositeRequest {
    // Tight NV12 frame, width x height. Written back in place when
    // writeNv12InPlace is true (like CompositeNv12FrameInPlace).
    uint8_t* nv12Data = nullptr;
    size_t nv12Bytes = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    CompositorFrameState frame{};        // cursor / clicks (source aligned) + key hints (canvas aligned)
    CompositorSettings settings{};
    MotionFrameState motion{};           // sub-frames, camera, poster
    // Destination rect of the 1x picture inside the canvas (the letterbox
    // the caller used for MotionEvalContext::letterbox).
    FittedRect letterbox{};
    int supersample = 1;                 // 1 or 2 (ResolveMotionQuality)
    // First frame of the sequence: store the 1x picture as the poster decal.
    bool capturePoster = false;
    // Camera picture-in-picture (canvas aligned, drawn after the warp on the
    // GPU so it stays stable while the screen picture zooms and tilts).
    bool drawCameraPip = false;
    const uint8_t* cameraBgra = nullptr; // tight B8G8R8A8 camera frame
    uint32_t cameraWidth = 0;
    uint32_t cameraHeight = 0;
    PipLayout pip{};
    bool cameraMirror = true;
    // true: write NV12 back in place; false: fill *outBgra instead.
    bool writeNv12InPlace = true;
    std::vector<uint8_t>* outBgra = nullptr;
};

// v0.12: one decoded BGRA bitmap for a visual layer (B-Roll overlay video or
// image sticker), matched to EvaluatedVisualFrame::layers by clip id.
struct VisualBitmapRef {
    std::string id;
    const uint8_t* bgra = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    bool premultiplied = false;   // stickers: PBGRA; overlay video: opaque BGRA
    // Identity cookie from the asset cache (VisualImage::serial / overlay frame
    // serial). Non-zero keys the compositor's bitmap cache by identity instead
    // of by (pointer, size), so a reloaded buffer reusing a freed address can
    // never serve the stale bitmap.
    uint64_t serial = 0;
    // Optional co-ownership of the pixel buffer (the shared_ptr returned by
    // VisualAssetCache::FetchSticker / FetchOverlayFrame). Holding it here
    // keeps `bgra` alive until the request has been composited, independent
    // of later cache evictions or decodes.
    std::shared_ptr<const void> keepAlive;
};

// v0.14: one HTML motion layer of a frame (premultiplied B8G8R8A8 at canvas
// size, rendered offline by HtmlMotionEngine::RenderFrame for exactly this
// output time). Layers are matched to EvaluatedHtmlMotionFrame::layers by id.
struct HtmlLayerBitmapRef {
    std::string id;
    const uint8_t* bgra = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    double alpha = 1.0;             // opacity x fade (0 -> skipped)
    std::shared_ptr<const void> keepAlive;
};

// v0.10 unified scene composition request: renders background (solid/gradient/
// 5 geometric patterns/3 GPU HLSL dynamic flows/image/loop-video/Windows
// wallpaper + optional blur), lossless cropped screen + source-aligned cursor/
// clicks, card layout (padding/scale/offset/radius/border/shadow), neutral
// vector mockup frame (optionally warped with v0.9 3D perspective & opening),
// post-production camera (continuous rounded-rect/fullscreen<->PiP morph,
// pan/zoom, HLSL bilateral beauty, zoom avoidance), and top-layer key hints.
struct SceneCompositeRequest {
    const uint8_t* sourceNv12 = nullptr;
    size_t sourceNv12Bytes = 0;
    uint32_t sourceWidth = 0;
    uint32_t sourceHeight = 0;
    bool blackFrame = false;

    uint32_t canvasWidth = 0;
    uint32_t canvasHeight = 0;
    double timelineSec = 0.0;

    EvaluatedSceneFrameState scene{};

    // Optional pre-decoded BGRA wallpaper textures (for ImageFile, WindowsWallpaper,
    // or LoopVideo decoded by the caller's session/exporter).
    const uint8_t* wallpaperBgra = nullptr;
    uint32_t wallpaperWidth = 0;
    uint32_t wallpaperHeight = 0;
    const uint8_t* secondaryWallpaperBgra = nullptr;
    uint32_t secondaryWallpaperWidth = 0;
    uint32_t secondaryWallpaperHeight = 0;

    CompositorFrameState frame{};
    CompositorSettings settings{};
    // When true, cursor & click coordinates in `frame.cursor` are in source
    // pixel space [0..sourceWidth] x [0..sourceHeight] and are mapped through
    // lossless crop into the card/mockup screen viewport.
    bool cursorInSourcePixels = true;

    // Optional v0.9 camera-motion state (Auto-Zoom, 3D tilt, opening, vignette,
    // motion blur, DoF). Applied to the card+mockup+screen layer over the background.
    MotionFrameState motion{};
    int supersample = 1;
    bool capturePoster = false;

    // Optional raw (un-mirrored) camera frame in BGRA32.
    bool drawCamera = false;
    const uint8_t* cameraBgra = nullptr;
    uint32_t cameraWidth = 0;
    uint32_t cameraHeight = 0;

    // Optional v0.12 visual overlays (privacy blur / spotlight inside the card
    // clip, multi-layer B-Roll overlays and image stickers before/after the
    // warp). An identity `visual` yields the exact v0.10 output.
    EvaluatedVisualFrame visual{};
    std::vector<VisualBitmapRef> overlayFrames;   // one per active overlay layer (by id)
    std::vector<VisualBitmapRef> stickerImages;   // one per active sticker layer (by id, PBGRA)

    // v0.14 HTML motion layers (full-canvas premultiplied bitmaps, transition
    // first then the overlay lanes) drawn above the camera picture and below
    // the key hints. An identity timeline leaves this empty (v0.12 output).
    std::vector<HtmlLayerBitmapRef> htmlLayers;
    // When true the camera picture is drawn INSIDE the camera slot of the
    // active HTML layer (rounded, aspect-fill) instead of the scene camera
    // post geometry, so the embedded slot frames the picture.
    bool htmlCameraSlotActive = false;
    NormalizedRect2D htmlCameraSlotRect{0.70, 0.66, 0.24, 0.28};
    double htmlCameraSlotRadius = 0.08;          // fraction of min(w, h) / 2

    // Output targets (at least one of outNv12 or outBgra must be non-null).
    uint8_t* outNv12 = nullptr;
    size_t outNv12Bytes = 0;
    std::vector<uint8_t>* outBgra = nullptr;
};

// Shared GPU Frame Compositor (Direct3D 11 + Direct2D 1.1 + DirectWrite).
// Used identically by both real-time preview rendering and final MP4 export so
// enabled cursor, click effect, and key-hint overlays are pixel-identical.
class SharedFrameCompositor {
public:
    SharedFrameCompositor();
    ~SharedFrameCompositor();

    SharedFrameCompositor(const SharedFrameCompositor&) = delete;
    SharedFrameCompositor& operator=(const SharedFrameCompositor&) = delete;

    // Initializes D3D11 (hardware preferred, WARP fallback), Direct2D 1.1, and DirectWrite.
    ErrorInfo Initialize(uint32_t width, uint32_t height);
    bool IsInitialized() const noexcept;
    bool IsHardwareAccelerated() const noexcept;
    uint32_t Width() const noexcept;
    uint32_t Height() const noexcept;

    // Composites cursor, click effects, and key-hint capsules onto a tightly
    // packed BGRA32 (B8G8R8A8, stride = width * 4) frame on the GPU and writes
    // the composited BGRA pixels into outBgra (may alias inBgra).
    ErrorInfo CompositeBgraFrame(
        const uint8_t* inBgra,
        size_t inBytes,
        uint32_t width,
        uint32_t height,
        const CompositorFrameState& state,
        const CompositorSettings& settings,
        std::vector<uint8_t>& outBgra);

    // Composites overlays onto a tightly packed NV12 (BT.709 limited range)
    // frame in place using the exact same GPU Direct2D rendering path as
    // CompositeBgraFrame.
    ErrorInfo CompositeNv12FrameInPlace(
        uint8_t* nv12Data,
        size_t nv12Bytes,
        uint32_t width,
        uint32_t height,
        const CompositorFrameState& state,
        const CompositorSettings& settings);

    // v0.9: letterboxed 1x picture + source-aligned cursor / click effects ->
    // GPU perspective warp per motion-blur sub-frame (zoom viewport, 3D pose
    // with overscan, opening pose, vignette, DoF) -> poster decal -> GPU
    // camera PiP + canvas-aligned key hints -> NV12 / BGRA output. Fails with
    // Direct3DError when the motion resources cannot be created (no silent
    // degradation; callers fall back to the identity path only when the track
    // is identity).
    ErrorInfo CompositeMotionFrame(const MotionCompositeRequest& request);

    // v0.10: unified scene composition (background + lossless crop + card +
    // vector mockup + optional v0.9 3D/Auto-Zoom/opening warp + post camera
    // with HLSL beauty + top-layer key hints). Shared by preview & export.
    ErrorInfo CompositeSceneFrame(const SceneCompositeRequest& request);

    // A poster decal has been captured for this compositor instance.
    bool HasPoster() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Writes a tightly packed BGRA32 buffer to a PNG file via Windows WIC.
ErrorInfo SaveBgraBufferToPng(
    const uint8_t* bgraData,
    uint32_t width,
    uint32_t height,
    const std::string& pngPathUtf8);

// Reads a PNG/JPEG/BMP/WebP image file via Windows WIC into tightly packed BGRA32 pixels.
ErrorInfo LoadImageFileToBgra(
    const std::string& imagePathUtf8,
    uint32_t& outWidth,
    uint32_t& outHeight,
    std::vector<uint8_t>& outBgra);

// Reads a PNG file via Windows WIC into tightly packed BGRA32 pixels (for
// automated pixel comparison tests).
ErrorInfo LoadPngToBgraBuffer(
    const std::string& pngPathUtf8,
    uint32_t& outWidth,
    uint32_t& outHeight,
    std::vector<uint8_t>& outBgra);

// Converts a tightly packed NV12 (BT.709 limited range, Y plane + interleaved
// CbCr plane, stride = width) frame into tightly packed BGRA32 (B8G8R8A8,
// alpha 255, stride = width * 4). Pure CPU integer math, bit-identical to the
// conversion used for the v0.7 preview and the timeline preview monitor.
void ConvertNv12FrameToBgra(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& outBgra);

struct ProjectPreviewFrameResult {
    bool success = false;
    bool cancelled = false;
    ErrorInfo error{};
    uint32_t width = 0;
    uint32_t height = 0;
    double timestampSec = 0.0;
    bool usedHardwareGpu = false;
    bool compositorApplied = false;
    bool legacyCaptureMetadataMissing = false;
    std::vector<uint8_t> bgraPixels;
    std::vector<std::string> warnings;
};

// Diagnostics of the persistent preview scrub decoder (v0.7.1 latency fix):
// one MF Source Reader per session, sequential forward steps, a bounded ring of
// recently decoded frames for short rewinds, seeks only for large jumps.
struct ProjectPreviewDecodeStats {
    uint64_t readerCreates = 0;   // MF Source Reader creations (expected: 1 per Open)
    uint64_t seeks = 0;           // SetCurrentPosition calls
    uint64_t framesDecoded = 0;   // samples pulled from the decoder
    uint64_t ringHits = 0;        // requests served from the recent-frame ring
    uint64_t endBackOffs = 0;     // requests served after backing off from the end of the stream (counted per served request, not per attempt)
    uint64_t seekUs = 0;          // cumulative SetCurrentPosition + first-sample latency (microseconds)
    uint64_t readUs = 0;          // cumulative ReadSample time (microseconds)
    uint64_t normalizeUs = 0;     // cumulative NV12 de-stride/crop time (microseconds)
    int64_t frameIntervalHns = 0; // estimated frame cadence (100 ns units)
    uint32_t ringCapacity = 0;    // frames kept for short rewinds
};

// Renders a single composited preview frame of a .mortalsc project at timeSec
// using SharedFrameCompositor. Optional settingsOverride replaces manifest
// compositor settings when non-null.
ProjectPreviewFrameResult RenderProjectPreviewFrame(
    const std::string& projectDirUtf8,
    double timeSec,
    const CompositorSettings* settingsOverride = nullptr,
    const std::atomic<bool>* cancelFlag = nullptr);

// Reusable preview session for interactive UI scrubbing & live parameter tuning:
// keeps a persistent NV12 scrub decoder (sequential steps + recent-frame ring),
// caches the converted base frame at the current frame, raw mouse/key events,
// bounded ZeroPhaseSpringTrack cache, and GPU SharedFrameCompositor resources.
// Threading: Open, RenderFrame and Close must all run on the SAME thread (the
// editor's preview worker). The scrub decoder initializes COM and Media
// Foundation on that thread and only uninitializes COM when Close() is called
// from it; a Close() from another thread releases the reader but leaves the
// thread's COM apartment alone.
class ProjectPreviewSession {
public:
    ProjectPreviewSession();
    ~ProjectPreviewSession();

    ProjectPreviewSession(const ProjectPreviewSession&) = delete;
    ProjectPreviewSession& operator=(const ProjectPreviewSession&) = delete;

    ErrorInfo Open(const std::string& projectDirUtf8, const std::atomic<bool>* cancelFlag = nullptr);
    void Close();

    bool IsOpen() const noexcept;
    bool HasMouseEvents() const noexcept;
    bool HasKeyEvents() const noexcept;
    bool HasBakedCursorTrack() const noexcept;
    double DurationSec() const noexcept;
    uint32_t Width() const noexcept;
    uint32_t Height() const noexcept;

    ProjectPreviewFrameResult RenderFrame(
        double timeSec,
        const CompositorSettings& settings,
        const std::atomic<bool>* cancelFlag = nullptr);

    // Scrub decoder counters (diagnostics / regression tests).
    ProjectPreviewDecodeStats DecodeStats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mortalsc
