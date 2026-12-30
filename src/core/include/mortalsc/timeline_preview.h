#pragma once

#include "mortalsc/cursor_motion.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/html_motion_engine.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.8 timeline preview: renders the frame the edit timeline shows at a given
// output time, using the exact same per-frame pipeline as the MP4 export
// (ExportEditTimelineToMp4): output time -> MapOutputTimeToSource -> floor
// frame decode -> letterbox scale -> camera PiP (primary screen segments only)
// -> cursor / spring / click / key-capsule overlays evaluated at the mapped
// source time -> NV12 -> BGRA for the UI surface. Audio is not part of this
// session (the editor monitor is silent by design in v0.8.0).
//
// v0.9: when the timeline carries a camera-motion track (Auto-Zoom, 3D
// perspective, opening) every non-black frame is evaluated through the shared
// motion pipeline (same context, quality tier and sub-frame set as the export)
// and composited by SharedFrameCompositor::CompositeMotionFrame. The opening
// poster is captured once per timeline from output time 0, exactly like the
// export's first frame.
//
// Thread-safety: Open / SetTimeline / RenderFrame may be called from any
// thread; calls are serialized internally. Media Foundation objects are
// created lazily on the thread that first renders, so the UI worker thread
// owns them for their whole lifetime.
// ---------------------------------------------------------------------------

// v0.14: element boxes of one HTML motion layer of a rendered preview frame
// (canvas fractions), for the editor's click-to-select / drag hit testing.
struct HtmlMotionLayerLayout {
    std::string clipId;
    std::string templateId;
    int track = 0;
    bool transition = false;     // main-track Motion clip (chapter transition)
    double alpha = 1.0;
    std::vector<HtmlMotionElementBox> elements;
};

struct TimelinePreviewFrameResult {
    bool success = false;
    bool cancelled = false;
    ErrorInfo error{};
    uint32_t width = 0;
    uint32_t height = 0;
    int64_t timeline100ns = 0;        // clamped output position actually rendered
    int64_t source100ns = 0;          // mapped source time (Freeze: held frame time)
    int clipIndex = -1;
    EditClipKind clipKind = EditClipKind::Media;
    bool blackFrame = false;
    bool cameraPipApplied = false;
    bool compositorApplied = false;
    // v0.9 camera motion: the frame went through the GPU warp; sub-frame
    // count (motion blur) and supersampling of the quality tier used.
    bool motionApplied = false;
    int motionSubframes = 1;
    int supersample = 1;
    // v0.10 scene composition (canvas/crop/background/card/mockup/camera-post/beauty/presets).
    bool sceneApplied = false;
    // v0.12: the visual track (privacy / B-Roll overlays / stickers) was rendered.
    bool visualApplied = false;
    // v0.14: the timeline carries HTML motion; the layers actually drawn and
    // their element boxes (empty when the WebView2 runtime is missing -- the
    // frame then renders without them and carries the guidance in warnings).
    bool htmlApplied = false;
    std::vector<HtmlMotionLayerLayout> htmlLayers;
    bool usedHardwareGpu = false;
    bool legacyCaptureMetadataMissing = false;
    std::vector<uint8_t> bgraPixels;  // tightly packed B8G8R8A8 (width * 4 stride)
    std::vector<std::string> warnings;
};

struct TimelinePreviewOpenOptions {
    // Output frame size (even-aligned). 0/0 derives the size from the primary
    // screen source fitted inside 1920x1080; the UI passes smaller sizes for
    // the low-latency preview mode.
    uint32_t width = 0;
    uint32_t height = 0;
    bool includeCamera = true;
    // v0.9: render the camera-motion track (Auto-Zoom, 3D, opening) exactly
    // as the export does; false shows the v0.8 look.
    bool motionEnabled = true;
    // Output frame rate the export will use; it sets the frame interval the
    // motion-blur sub-frames are sampled over (integer or fractional fps).
    double fps = 30.0;
    // Optional v0.7 compositor override (same semantics as ProjectExportOptions).
    bool useCompositorOverride = false;
    CompositorSettings compositorOverride{};
};

struct TimelinePreviewStats {
    uint64_t framesDecoded = 0;    // samples pulled from the decoders
    uint64_t seeks = 0;            // source reader SetCurrentPosition calls
    uint64_t renderedFrames = 0;
    uint64_t cameraFrames = 0;     // frames that received the camera PiP
    uint64_t compositedFrames = 0; // frames that received GPU overlays
    uint64_t motionFrames = 0;     // frames that went through the motion warp
    uint32_t openReaders = 0;
};

class TimelinePreviewSession {
public:
    TimelinePreviewSession();
    ~TimelinePreviewSession();

    TimelinePreviewSession(const TimelinePreviewSession&) = delete;
    TimelinePreviewSession& operator=(const TimelinePreviewSession&) = delete;

    // Opens the .mortalsc package and binds the first timeline snapshot. Reads
    // project.json + event tracks and builds the cursor spring track; media
    // decoders are opened lazily on the first RenderFrame that needs them.
    ErrorInfo Open(
        const std::string& packageDirUtf8,
        const EditTimeline& timeline,
        const TimelinePreviewOpenOptions& options = {},
        const std::atomic<bool>* cancelFlag = nullptr);

    // Releases every decoder / GPU resource. Safe to call repeatedly.
    void Close();

    bool IsOpen() const noexcept;

    // Rebinds to a new immutable snapshot of the same package after an edit.
    // Readers of unchanged sources are kept (so undo/redo of a label is
    // cheap); readers whose source path changed (relink) are re-opened on
    // the next render; readers of removed sources are released.
    ErrorInfo SetTimeline(const EditTimeline& timeline);

    // Changes the output frame size (even-aligned, clamped to [16, 3840] x
    // [16, 2160]). The GPU compositor is re-created on the next frame.
    ErrorInfo SetOutputSize(uint32_t width, uint32_t height);

    uint32_t Width() const noexcept;
    uint32_t Height() const noexcept;
    // Probed size of the primary screen source (0 until known).
    void PrimarySourceSize(uint32_t& outWidth, uint32_t& outHeight) const noexcept;
    int64_t Duration100ns() const noexcept;
    bool HasCamera() const noexcept;
    bool HasOverlays() const noexcept;      // mouse / key event tracks present
    bool HasBakedCursorTrack() const noexcept;
    // v0.9: the bound timeline carries a camera-motion track that is rendered
    // (false for an identity track or when motionEnabled is off).
    bool HasMotion() const noexcept;
    // v0.10: the bound timeline carries a non-identity visual scene track.
    bool HasScene() const noexcept;
    // v0.12: the bound timeline carries privacy / overlay / sticker clips.
    bool HasVisual() const noexcept;
    // v0.13: the bound timeline carries enabled subtitle cues.
    bool HasSubtitles() const noexcept;
    // v0.14: the bound timeline carries HTML motion (transition clips or
    // overlay lanes). Layers are drawn only when the WebView2 runtime is
    // available; otherwise the preview renders without them (guidance in
    // Warnings()).
    bool HasHtml() const noexcept;
    bool LegacyCaptureMetadataMissing() const noexcept;
    std::string ProjectName() const;
    const std::vector<std::string>& Warnings() const noexcept;

    // Effective compositor settings (override wins over the project's saved
    // settings); the baked-cursor guard is applied by RenderFrame.
    CompositorSettings EffectiveCompositorSettings(const CompositorSettings* settingsOverride) const;

    // Renders the frame shown at timeline100ns (clamped into the timeline).
    // `settingsOverride` replaces the project's compositor settings when
    // non-null (same semantics as ProjectPreviewSession::RenderFrame).
    TimelinePreviewFrameResult RenderFrame(
        int64_t timeline100ns,
        const CompositorSettings* settingsOverride = nullptr,
        const std::atomic<bool>* cancelFlag = nullptr);

    TimelinePreviewStats Stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mortalsc
