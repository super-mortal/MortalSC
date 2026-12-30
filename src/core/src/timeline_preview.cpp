#include "mortalsc/timeline_preview.h"

#include "mortalsc/config.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/html_motion_engine.h"
#include "mortalsc/project.h"
#include "export_shared.h"
#include "mf_scope.h"
#include "motion_pipeline.h"
#include "scene_pipeline.h"
#include "source_video_reader.h"

#include <objbase.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace mortalsc {

namespace {

using export_detail::CameraFrameReader;

CameraPosition ParsePipPosition(const std::string& s) {
    if (s == "bottom_left") return CameraPosition::BottomLeft;
    if (s == "top_right") return CameraPosition::TopRight;
    if (s == "top_left") return CameraPosition::TopLeft;
    return CameraPosition::BottomRight;
}

CameraSizePreset ParsePipSize(const std::string& s) {
    if (s == "small") return CameraSizePreset::Small;
    if (s == "large") return CameraSizePreset::Large;
    return CameraSizePreset::Medium;
}

// Fits (w, h) inside the box (maxW, maxH) preserving the aspect ratio; the
// result is even-aligned and never below 2x2.
void FitEvenInsideBox(uint32_t w, uint32_t h, uint32_t maxW, uint32_t maxH, uint32_t& outW, uint32_t& outH) {
    if (w < 2 || h < 2) {
        outW = maxW & ~1u;
        outH = maxH & ~1u;
        return;
    }
    double scale = 1.0;
    const double sx = static_cast<double>(maxW) / static_cast<double>(w);
    const double sy = static_cast<double>(maxH) / static_cast<double>(h);
    scale = std::min(1.0, std::min(sx, sy));
    uint32_t fw = static_cast<uint32_t>(std::max<int64_t>(2, std::llround(static_cast<double>(w) * scale))) & ~1u;
    uint32_t fh = static_cast<uint32_t>(std::max<int64_t>(2, std::llround(static_cast<double>(h) * scale))) & ~1u;
    if (fw < 2) fw = 2;
    if (fh < 2) fh = 2;
    outW = fw;
    outH = fh;
}

uint32_t ClampOutputDimension(uint32_t v, uint32_t lo, uint32_t hi) {
    v = std::clamp(v, lo, hi);
    v &= ~1u;
    return std::max(lo, v);
}

} // namespace

struct TimelinePreviewSession::Impl {
    mutable std::mutex mutex;
    std::atomic<bool> openFlag{false};

    std::string packageDirUtf8;
    std::filesystem::path projectDir;
    ProjectManifest manifest{};
    EditTimeline timeline{};
    TimelinePreviewOpenOptions options{};
    uint32_t outW = 0;
    uint32_t outH = 0;
    uint32_t primaryW = 0;
    uint32_t primaryH = 0;
    bool primarySizeProbed = false;
    bool hasCameraTrack = false;
    bool hasOverlays = false;
    bool hasBakedCursor = false;
    bool legacyCaptureMetadataMissing = false;
    bool compositorWarned = false;
    std::vector<std::string> warnings;

    // One decoder per source id, opened lazily by the rendering thread. The
    // signature (path + external flag) lets SetTimeline detect relinks.
    struct ReaderSlot {
        std::string signature;
        std::unique_ptr<export_detail::SourceVideoReader> reader;
        bool openFailed = false;
        ErrorInfo openError{};
    };
    std::map<std::string, ReaderSlot> readers;

    TrackClockModel screenClock{};
    CameraFrameReader cameraReader;
    std::string cameraPathUtf8;
    CameraPosition cameraPipPosition = CameraPosition::BottomRight;
    CameraSizePreset cameraPipSize = CameraSizePreset::Medium;
    bool cameraMirror = false;
    bool cameraOpenFailed = false;
    std::string cameraOpenError;
    bool cameraOpened = false;

    std::vector<MouseEventRecord> mouseEvents;
    std::vector<KeyEventRecord> keyEvents;
    KeyHintTrack keyHintTrack;
    ZeroPhaseSpringTrack cursorTrack;
    CursorSmoothPreset cursorTrackPreset = CursorSmoothPreset::Moderate;
    uint32_t cursorTrackW = 0;
    uint32_t cursorTrackH = 0;
    bool cursorTrackValid = false;
    std::unique_ptr<SharedFrameCompositor> compositor;
    bool compositorReady = false;
    uint32_t compositorW = 0;
    uint32_t compositorH = 0;

    std::vector<uint8_t> nv12;
    std::vector<uint8_t> bgra;
    // v0.9 motion scratch: first non-black picture (poster capture), the
    // discarded composite output of that capture, and the GPU PiP upload.
    std::vector<uint8_t> posterNv12;
    std::vector<uint8_t> posterBgra;
    std::vector<uint8_t> cameraBgra;
    bool motionActive = false;
    bool sceneActive = false;
    bool visualActive = false;      // v0.12 visual track present
    bool scenePathActive = false;   // scene || visual || html -> rendered by CompositeSceneFrame
    bool htmlActive = false;        // v0.14 HTML motion present (transition / overlays)
    bool htmlMissingWarned = false; // guidance for a missing WebView2 runtime added once
    bool posterWanted = false;
    int64_t frameDuration100ns = 333'333;
    scene_pipeline::WallpaperAssetCache wallpaperCache;
    VisualAssetCache visualAssets;  // v0.12 sticker images + B-Roll overlay decoders
    TimelinePreviewStats stats{};

    // Runtime lifetime: the decoders below are COM objects created lazily on
    // whichever thread first renders, but RenderFrame may be called from
    // several threads over a session (worker thread, scrub on the UI thread),
    // and every frame balances its own CoInitializeEx / MFStartup. Holding an
    // MTA usage cookie (thread-independent) plus one MFStartup for the whole
    // session keeps those objects valid between frames and across threads;
    // tearing MF / the apartment down under live readers crashes.
    CO_MTA_USAGE_COOKIE mtaCookie = nullptr;
    bool mfStarted = false;

    void AcquireRuntime() {
        ScopedMfInit guard; // COM + MF usable on this thread for the calls below
        HRESULT hr = CoIncrementMTAUsage(&mtaCookie);
        if (FAILED(hr)) mtaCookie = nullptr;
        mfStarted = SUCCEEDED(MFStartup(MF_VERSION));
    }

    void ReleaseRuntime() {
        {
            // Release every MF / COM object while the runtime is still up.
            ScopedMfInit guard;
            readers.clear();
            compositor.reset();
            cameraReader = CameraFrameReader{};
            wallpaperCache.Clear();
            visualAssets.Clear();
        }
        if (mfStarted) {
            MFShutdown();
            mfStarted = false;
        }
        if (mtaCookie) {
            CoDecrementMTAUsage(mtaCookie);
            mtaCookie = nullptr;
        }
    }

    void Reset() {
        openFlag.store(false);
        readers.clear();
        cameraReader = CameraFrameReader{};
        cameraOpened = false;
        cameraOpenFailed = false;
        cameraOpenError.clear();
        mouseEvents.clear();
        keyEvents.clear();
        keyHintTrack = KeyHintTrack{};
        cursorTrack = ZeroPhaseSpringTrack{};
        cursorTrackW = 0;
        cursorTrackH = 0;
        cursorTrackValid = false;
        compositor.reset();
        compositorReady = false;
        compositorW = 0;
        compositorH = 0;
        outW = outH = 0;
        primaryW = primaryH = 0;
        primarySizeProbed = false;
        hasCameraTrack = false;
        hasOverlays = false;
        hasBakedCursor = false;
        legacyCaptureMetadataMissing = false;
        compositorWarned = false;
        nv12.clear();
        bgra.clear();
        posterNv12.clear();
        posterBgra.clear();
        cameraBgra.clear();
        motionActive = false;
        sceneActive = false;
        visualActive = false;
        scenePathActive = false;
        htmlActive = false;
        htmlMissingWarned = false;
        posterWanted = false;
        wallpaperCache.Clear();
        visualAssets.Clear();
        stats = TimelinePreviewStats{};
        ReleaseRuntime();
    }

    // v0.9/v0.10/v0.12/v0.14: motion, scene, visual & HTML flags of the bound timeline.
    void UpdateMotionFlags() noexcept {
        motionActive = options.motionEnabled && !IsMotionIdentity(timeline.motion);
        sceneActive = !IsSceneIdentity(timeline.scene);
        visualActive = !IsVisualIdentity(timeline.visual);
        htmlActive = !IsHtmlMotionIdentity(timeline);
        scenePathActive = sceneActive || visualActive || htmlActive;
        const OpeningSettings& o = timeline.motion.opening;
        posterWanted = motionActive
            && o.preset != OpeningPreset::None
            && o.duration100ns > 0
            && o.showPoster;
        frameDuration100ns = motion_pipeline::FrameDuration100nsFromDouble(options.fps);
    }

    // Decodes and letterboxes the picture shown at output time `t` into
    // outNv12 (outW x outH). Fills outSrcTime (held frame time for Freeze),
    // outBlack, outPrimary (primary screen segment) and the probed picture
    // size. The per-render cancel flag is applied to the decoder used.
    ErrorInfo RenderPictureAt(
        int64_t t,
        const std::atomic<bool>* cancelFlag,
        std::vector<uint8_t>& outNv12,
        int64_t& outSrcTime,
        bool& outBlack,
        bool& outPrimary,
        uint32_t& outPicW,
        uint32_t& outPicH)
    {
        outBlack = true;
        outPrimary = false;
        outPicW = outW;
        outPicH = outH;
        outSrcTime = 0;
        EditSourceTimeRef ref = MapOutputTimeToSource(timeline, t);
        if (ref.clipIndex < 0 || !ref.clip) {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线位置超出范围。");
        }
        const EditClip& clip = *ref.clip;
        const bool black = (clip.kind == EditClipKind::Black) || !ref.source;
        const size_t frameBytes = static_cast<size_t>(outW) * outH * 3u / 2u;
        outNv12.resize(frameBytes);
        if (black) {
            export_detail::FillNv12Black(outNv12.data(), frameBytes, outW, outH);
            return ErrorInfo::Success();
        }
        ErrorInfo rdErr;
        export_detail::SourceVideoReader* rd = ReaderFor(*ref.source, rdErr);
        if (!rd) return rdErr;
        rd->cancelFlag = cancelFlag;
        const EditMediaSource* primary = timeline.PrimaryScreenSource();
        if (!primarySizeProbed && ref.source == primary) {
            primaryW = rd->frameW;
            primaryH = rd->frameH;
            primarySizeProbed = true;
        }
        const int64_t decodeTime = (clip.kind == EditClipKind::Freeze) ? clip.sourceIn100ns : ref.source100ns;
        const std::vector<uint8_t>* srcFrame = rd->FrameAt(decodeTime);
        if (!srcFrame) {
            if (rd->lastError == "cancelled") {
                return ErrorInfo::Make(ErrorCode::Cancelled, "预览渲染已取消。");
            }
            return ErrorInfo::Make(
                ErrorCode::MediaFoundationError,
                "源视频 " + ref.source->id + " 解码失败：" + rd->lastError);
        }
        if (srcFrame->size() == frameBytes) {
            std::memcpy(outNv12.data(), srcFrame->data(), frameBytes);
        } else if (!export_detail::ScaleNv12Letterbox(
                       srcFrame->data(), rd->frameW, rd->frameH, outNv12.data(), frameBytes, outW, outH)) {
            return ErrorInfo::Make(ErrorCode::RuntimeError, "源视频帧缩放失败。");
        }
        outBlack = false;
        outPrimary = (ref.source == primary);
        outSrcTime = decodeTime;
        outPicW = rd->frameW;
        outPicH = rd->frameH;
        return ErrorInfo::Success();
    }

    static std::string SourceSignature(const EditMediaSource& source) {
        return (source.external ? "E|" : "P|") + source.path;
    }

    // Makes sure a decoder for `source` exists and is open. Returns nullptr
    // (and fills error) when the media cannot be opened; the failure is cached
    // until the source signature changes.
    export_detail::SourceVideoReader* ReaderFor(const EditMediaSource& source, ErrorInfo& error) {
        const std::string sig = SourceSignature(source);
        auto it = readers.find(source.id);
        if (it != readers.end() && it->second.signature != sig) {
            readers.erase(it);
            it = readers.end();
        }
        if (it == readers.end()) {
            ReaderSlot slot;
            slot.signature = sig;
            it = readers.emplace(source.id, std::move(slot)).first;
        }
        ReaderSlot& slot = it->second;
        if (slot.reader) return slot.reader.get();
        if (slot.openFailed) {
            error = slot.openError;
            return nullptr;
        }
        auto sp = ResolveEditSourcePathUtf8(source, packageDirUtf8);
        if (!sp.Ok()) {
            slot.openFailed = true;
            slot.openError = sp.error;
            error = sp.error;
            return nullptr;
        }
        auto reader = std::make_unique<export_detail::SourceVideoReader>();
        reader->sourceId = source.id;
        reader->path = PathFromUtf8(sp.value);
        reader->cancelFlag = nullptr;
        ErrorInfo openErr = reader->Open();
        if (!openErr.Ok()) {
            slot.openFailed = true;
            slot.openError = openErr;
            error = openErr;
            return nullptr;
        }
        slot.reader = std::move(reader);
        return slot.reader.get();
    }

    // Drops readers that are no longer referenced by the bound timeline.
    void PruneReaders() {
        for (auto it = readers.begin(); it != readers.end();) {
            bool used = false;
            for (const auto& src : timeline.sources) {
                if (src.id == it->first) {
                    used = true;
                    break;
                }
            }
            it = used ? std::next(it) : readers.erase(it);
        }
    }

    bool EnsureCameraOpen() {
        if (cameraOpened) return true;
        if (cameraOpenFailed) return false;
        if (!options.includeCamera || cameraPathUtf8.empty()) {
            cameraOpenFailed = true;
            cameraOpenError = "无摄像头轨";
            return false;
        }
        std::error_code ec;
        const std::filesystem::path p = PathFromUtf8(cameraPathUtf8);
        if (!std::filesystem::is_regular_file(p, ec)) {
            cameraOpenFailed = true;
            cameraOpenError = "摄像头轨文件缺失：" + cameraPathUtf8;
            warnings.push_back("摄像头轨文件缺失，预览为无摄像头画面。");
            return false;
        }
        std::string err;
        if (!cameraReader.Open(p, err)) {
            cameraOpenFailed = true;
            cameraOpenError = err;
            warnings.push_back("摄像头轨无法解码，预览为无摄像头画面：" + err);
            return false;
        }
        cameraOpened = true;
        return true;
    }

    // Resolves the output size from the options, v0.10 canvas aspect preset,
    // or the primary source size.
    void ResolveOutputSize() {
        if (outW > 0 && outH > 0) return;
        uint32_t w = primaryW;
        uint32_t h = primaryH;
        if (!IsSceneIdentity(timeline.scene)) {
            const ResolvedCanvasDimensions cDims = scene_pipeline::ResolveTimelineCanvasDimensions(
                timeline, w, h, TimelineExportResolution::Original, VideoCodec::H264);
            FitEvenInsideBox(cDims.width, cDims.height, 1920, 1080, w, h);
        } else if (w < 2 || h < 2) {
            FitEvenInsideBox(1920, 1080, 1920, 1080, w, h);
        } else {
            FitEvenInsideBox(w, h, 1920, 1080, w, h);
        }
        outW = w;
        outH = h;
    }

    bool EnsureCompositor(ErrorInfo& error) {
        if (compositorReady && compositorW == outW && compositorH == outH) return true;
        compositor = std::make_unique<SharedFrameCompositor>();
        ErrorInfo initErr = compositor->Initialize(outW, outH);
        if (!initErr.Ok()) {
            compositorReady = false;
            error = initErr;
            return false;
        }
        compositorReady = true;
        compositorW = outW;
        compositorH = outH;
        return true;
    }

    // v0.9: captures the opening poster decal from the first non-black
    // picture of the timeline (the frame the export captures on its first
    // non-black output frame) with the source-aligned overlays of that
    // moment. The composite output itself is discarded.
    ErrorInfo CaptureOpeningPoster(
        const CompositorSettings& effective,
        bool cursorEvalWanted,
        const std::atomic<bool>* cancelFlag)
    {
        if (!compositor || compositor->HasPoster()) return ErrorInfo::Success();
        int64_t t0 = -1;
        for (const EditClip& c : timeline.clips) {
            if (c.kind != EditClipKind::Black && timeline.FindSource(c.sourceId)) {
                t0 = std::max<int64_t>(0, c.timelineStart100ns);
                break;
            }
        }
        if (t0 < 0) return ErrorInfo::Success();
        int64_t srcTime = 0;
        bool black = true;
        bool primarySeg = false;
        uint32_t picW = 0;
        uint32_t picH = 0;
        ErrorInfo picErr = RenderPictureAt(t0, cancelFlag, posterNv12, srcTime, black, primarySeg, picW, picH);
        if (!picErr.Ok()) return picErr;
        if (black) return ErrorInfo::Success();
        CompositorFrameState st{};
        if (primarySeg && cursorEvalWanted && cursorTrackValid) {
            st.cursor = cursorTrack.Evaluate(static_cast<double>(srcTime) / 1e7, effective);
        }
        MotionCompositeRequest req{};
        req.nv12Data = posterNv12.data();
        req.nv12Bytes = posterNv12.size();
        req.width = outW;
        req.height = outH;
        req.frame = st;
        req.settings = effective;
        req.motion.subframes.push_back(MotionViewState{});
        req.letterbox = export_detail::LetterboxDstRect(picW, picH, outW, outH);
        req.supersample = 1;
        req.capturePoster = true;
        req.writeNv12InPlace = false;
        req.outBgra = &posterBgra;
        return compositor->CompositeMotionFrame(req);
    }
};

TimelinePreviewSession::TimelinePreviewSession() : impl_(std::make_unique<Impl>()) {}
TimelinePreviewSession::~TimelinePreviewSession() = default;

ErrorInfo TimelinePreviewSession::Open(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const TimelinePreviewOpenOptions& options,
    const std::atomic<bool>* cancelFlag) {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    impl_->Reset();

    if (cancelFlag && cancelFlag->load()) {
        return ErrorInfo::Make(ErrorCode::Cancelled, "预览打开已取消。");
    }
    if (timeline.clips.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线没有任何片段，无法打开预览。");
    }
    std::error_code ec;
    const std::filesystem::path projectDir = PathFromUtf8(packageDirUtf8);
    if (!std::filesystem::is_directory(projectDir, ec)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "工程目录不存在：" + packageDirUtf8);
    }
    impl_->packageDirUtf8 = packageDirUtf8;
    impl_->projectDir = projectDir;
    impl_->options = options;
    impl_->AcquireRuntime();

    auto manifestRes = ReadProjectManifest(packageDirUtf8);
    if (!manifestRes.Ok()) {
        impl_->Reset();
        return manifestRes.error;
    }
    impl_->manifest = std::move(manifestRes.value);
    const ProjectManifest& manifest = impl_->manifest;

    // Optional output size (clamped / even-aligned). 0/0 = derived from the
    // primary source when it is first probed.
    if (options.width > 0 && options.height > 0) {
        impl_->outW = ClampOutputDimension(options.width, 16, 3840);
        impl_->outH = ClampOutputDimension(options.height, 16, 2160);
    }

    // Bind the timeline (readers are pruned / created lazily).
    impl_->timeline = timeline;
    const EditMediaSource* primary = impl_->timeline.PrimaryScreenSource();
    if (primary && primary->width > 0 && primary->height > 0) {
        impl_->primaryW = primary->width & ~1u;
        impl_->primaryH = primary->height & ~1u;
        if (impl_->primaryW >= 2 && impl_->primaryH >= 2) {
            impl_->primarySizeProbed = true;
        }
    }

    const ProjectTrack* screenTrack = FindProjectTrack(manifest, ProjectTrackType::Screen);
    if (screenTrack) {
        impl_->screenClock.sourceTimeScale =
            (std::isfinite(screenTrack->sourceTimeScale) && screenTrack->sourceTimeScale > 0.0)
                ? screenTrack->sourceTimeScale : 1.0;
        impl_->screenClock.offset100ns = screenTrack->offset100ns;
    }
    impl_->hasBakedCursor = (screenTrack && screenTrack->cursorMode == "baked");

    // Event tracks of the primary screen source (same files / rules as export).
    if (primary) {
        const ProjectTrack* mouseTrack = FindProjectTrack(manifest, ProjectTrackType::MouseEvents);
        if (!mouseTrack || mouseTrack->enabled) {
            const std::filesystem::path mousePath = projectDir / PathFromUtf8(
                (mouseTrack && !mouseTrack->path.empty()) ? mouseTrack->path : std::string("events/mouse.jsonl"));
            if (std::filesystem::is_regular_file(mousePath, ec)) {
                auto mEvRes = LoadMouseEventsJsonl(PathToUtf8(mousePath), cancelFlag);
                if (mEvRes.Ok()) {
                    impl_->mouseEvents = std::move(mEvRes.value);
                } else if (mEvRes.error.code == ErrorCode::Cancelled) {
                    impl_->Reset();
                    return ErrorInfo::Make(ErrorCode::Cancelled, "预览打开已取消。");
                }
            }
        }
        const ProjectTrack* keyTrack = FindProjectTrack(manifest, ProjectTrackType::KeyEvents);
        if (!keyTrack || keyTrack->enabled) {
            const std::filesystem::path keyPath = projectDir / PathFromUtf8(
                (keyTrack && !keyTrack->path.empty()) ? keyTrack->path : std::string("events/keys.jsonl"));
            if (std::filesystem::is_regular_file(keyPath, ec)) {
                auto kEvRes = LoadKeyEventsJsonl(PathToUtf8(keyPath), cancelFlag);
                if (kEvRes.Ok()) {
                    impl_->keyEvents = std::move(kEvRes.value);
                    impl_->keyHintTrack.Build(impl_->keyEvents);
                } else if (kEvRes.error.code == ErrorCode::Cancelled) {
                    impl_->Reset();
                    return ErrorInfo::Make(ErrorCode::Cancelled, "预览打开已取消。");
                }
            }
        }
    }
    impl_->hasOverlays = !impl_->mouseEvents.empty() || !impl_->keyHintTrack.IsEmpty();

    const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(
        manifest, options.useCompositorOverride ? &options.compositorOverride : nullptr);
    impl_->legacyCaptureMetadataMissing = resolved.legacyCaptureMetadataMissing;
    if (!resolved.notice.empty() && impl_->hasOverlays) {
        impl_->warnings.push_back(resolved.notice);
    }

    // Camera PiP (lazy decode; only the path is resolved here).
    const ProjectTrack* cameraTrack = FindProjectTrack(manifest, ProjectTrackType::Camera);
    if (options.includeCamera && primary && cameraTrack && cameraTrack->enabled) {
        impl_->hasCameraTrack = true;
        impl_->cameraReader.clock.sourceTimeScale =
            (std::isfinite(cameraTrack->sourceTimeScale) && cameraTrack->sourceTimeScale > 0.0)
                ? cameraTrack->sourceTimeScale : 1.0;
        impl_->cameraReader.clock.offset100ns = cameraTrack->offset100ns;
        impl_->cameraPipPosition = ParsePipPosition(cameraTrack->pipPosition);
        impl_->cameraPipSize = ParsePipSize(cameraTrack->pipSize);
        impl_->cameraMirror = cameraTrack->pipMirror;
        impl_->cameraPathUtf8 = PathToUtf8(projectDir / PathFromUtf8(cameraTrack->path));
    }

    impl_->ResolveOutputSize();
    impl_->UpdateMotionFlags();
    impl_->openFlag.store(true);
    return ErrorInfo::Success();
}

void TimelinePreviewSession::Close() {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    impl_->Reset();
}

bool TimelinePreviewSession::IsOpen() const noexcept {
    return impl_->openFlag.load();
}

ErrorInfo TimelinePreviewSession::SetTimeline(const EditTimeline& timeline) {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    if (!impl_->openFlag.load()) {
        return ErrorInfo::Make(ErrorCode::InvalidState, "预览会话尚未打开。");
    }
    if (timeline.clips.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线没有任何片段。");
    }
    impl_->timeline = timeline;
    impl_->PruneReaders();
    impl_->UpdateMotionFlags();
    // The opening poster is the first picture of the timeline: a new
    // snapshot may start with a different frame, so capture it again (the
    // compositor is re-created lazily on the next motion frame).
    if (impl_->posterWanted) {
        impl_->compositor.reset();
        impl_->compositorReady = false;
        impl_->compositorW = 0;
        impl_->compositorH = 0;
    }
    // The cursor spring track is bound to the primary screen source; rebuild
    // it when the primary source id changes (rare: relink of the screen).
    return ErrorInfo::Success();
}

ErrorInfo TimelinePreviewSession::SetOutputSize(uint32_t width, uint32_t height) {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    if (!impl_->openFlag.load()) {
        return ErrorInfo::Make(ErrorCode::InvalidState, "预览会话尚未打开。");
    }
    if (width == 0 || height == 0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "预览尺寸不能为 0。");
    }
    const uint32_t w = ClampOutputDimension(width, 16, 3840);
    const uint32_t h = ClampOutputDimension(height, 16, 2160);
    if (w == impl_->outW && h == impl_->outH) return ErrorInfo::Success();
    impl_->outW = w;
    impl_->outH = h;
    impl_->nv12.clear();
    impl_->bgra.clear();
    impl_->compositor.reset();
    impl_->compositorReady = false;
    impl_->compositorW = 0;
    impl_->compositorH = 0;
    return ErrorInfo::Success();
}

uint32_t TimelinePreviewSession::Width() const noexcept { return impl_->outW; }
uint32_t TimelinePreviewSession::Height() const noexcept { return impl_->outH; }

void TimelinePreviewSession::PrimarySourceSize(uint32_t& outWidth, uint32_t& outHeight) const noexcept {
    outWidth = impl_->primaryW;
    outHeight = impl_->primaryH;
}

int64_t TimelinePreviewSession::Duration100ns() const noexcept {
    return impl_->timeline.Duration100ns();
}

bool TimelinePreviewSession::HasCamera() const noexcept { return impl_->hasCameraTrack; }
bool TimelinePreviewSession::HasOverlays() const noexcept { return impl_->hasOverlays; }
bool TimelinePreviewSession::HasBakedCursorTrack() const noexcept { return impl_->hasBakedCursor; }
bool TimelinePreviewSession::HasMotion() const noexcept { return impl_->motionActive; }
bool TimelinePreviewSession::HasScene() const noexcept { return impl_->sceneActive; }
bool TimelinePreviewSession::HasVisual() const noexcept { return impl_->visualActive; }
bool TimelinePreviewSession::HasSubtitles() const noexcept {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    return impl_->timeline.subtitles.enabled && !impl_->timeline.subtitles.cues.empty();
}
bool TimelinePreviewSession::HasHtml() const noexcept { return impl_->htmlActive; }
bool TimelinePreviewSession::LegacyCaptureMetadataMissing() const noexcept {
    return impl_->legacyCaptureMetadataMissing;
}
std::string TimelinePreviewSession::ProjectName() const { return impl_->manifest.name; }
const std::vector<std::string>& TimelinePreviewSession::Warnings() const noexcept { return impl_->warnings; }

CompositorSettings TimelinePreviewSession::EffectiveCompositorSettings(
    const CompositorSettings* settingsOverride) const {
    const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(
        impl_->manifest,
        settingsOverride ? settingsOverride : (impl_->options.useCompositorOverride ? &impl_->options.compositorOverride : nullptr));
    return resolved.settings;
}

TimelinePreviewStats TimelinePreviewSession::Stats() const {
    std::lock_guard<std::mutex> lk(impl_->mutex);
    TimelinePreviewStats st = impl_->stats;
    st.openReaders = 0;
    st.framesDecoded = 0;
    st.seeks = 0;
    for (const auto& kv : impl_->readers) {
        if (kv.second.reader) {
            ++st.openReaders;
            st.framesDecoded += kv.second.reader->framesDecoded;
            st.seeks += kv.second.reader->seeks;
        }
    }
    return st;
}

TimelinePreviewFrameResult TimelinePreviewSession::RenderFrame(
    int64_t timeline100ns,
    const CompositorSettings* settingsOverride,
    const std::atomic<bool>* cancelFlag)
{
    std::lock_guard<std::mutex> lk(impl_->mutex);
    TimelinePreviewFrameResult res{};
    res.timeline100ns = timeline100ns;
    if (!impl_->openFlag.load()) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidState, "预览会话尚未打开。");
        return res;
    }
    if (cancelFlag && cancelFlag->load()) {
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "预览渲染已取消。");
        return res;
    }

    ScopedMfInit mfGuard;
    if (!mfGuard.MfStarted()) {
        res.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "Media Foundation 初始化失败：" + FormatHResult(mfGuard.MfHresult()));
        return res;
    }

    const EditTimeline& timeline = impl_->timeline;
    const int64_t duration = timeline.Duration100ns();
    const int64_t t = std::clamp<int64_t>(timeline100ns, 0, std::max<int64_t>(0, duration - 1));
    res.timeline100ns = t;

    EditSourceTimeRef ref = MapOutputTimeToSource(timeline, t);
    if (ref.clipIndex < 0 || !ref.clip) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "时间线位置超出范围。");
        return res;
    }
    const EditClip& clip = *ref.clip;
    res.clipIndex = ref.clipIndex;
    res.clipKind = clip.kind;
    res.legacyCaptureMetadataMissing = impl_->legacyCaptureMetadataMissing;

    const EditMediaSource* primary = timeline.PrimaryScreenSource();
    const bool isBlack = (clip.kind == EditClipKind::Black) || !ref.source;

    // Open the primary decoder first when the output size still depends on it.
    if (impl_->outW == 0 || impl_->outH == 0) {
        if (primary) {
            ErrorInfo probeErr;
            export_detail::SourceVideoReader* rd = impl_->ReaderFor(*primary, probeErr);
            if (rd && (rd->frameW != impl_->primaryW || rd->frameH != impl_->primaryH)) {
                impl_->primaryW = rd->frameW;
                impl_->primaryH = rd->frameH;
                impl_->primarySizeProbed = true;
            }
        }
        impl_->ResolveOutputSize();
    }
    res.width = impl_->outW;
    res.height = impl_->outH;

    int64_t srcTime = 0;
    bool blackFrame = true;
    bool primarySegment = false;
    uint32_t picW = impl_->outW;
    uint32_t picH = impl_->outH;
    const std::vector<uint8_t>* rawSrcFrame = nullptr;

    if (impl_->scenePathActive) {
        // v0.10 scene path: decode native source frame directly (lossless crop +
        // card/mockup + optional v0.9 3D/Auto-Zoom run in CompositeSceneFrame).
        if (!isBlack && ref.source) {
            ErrorInfo rdErr;
            export_detail::SourceVideoReader* rd = impl_->ReaderFor(*ref.source, rdErr);
            if (!rd) {
                res.error = rdErr;
                return res;
            }
            rd->cancelFlag = cancelFlag;
            if (!impl_->primarySizeProbed && ref.source == primary) {
                impl_->primaryW = rd->frameW;
                impl_->primaryH = rd->frameH;
                impl_->primarySizeProbed = true;
            }
            srcTime = (clip.kind == EditClipKind::Freeze) ? clip.sourceIn100ns : ref.source100ns;
            rawSrcFrame = rd->FrameAt(srcTime);
            if (!rawSrcFrame) {
                if (rd->lastError == "cancelled") {
                    res.cancelled = true;
                    res.error = ErrorInfo::Make(ErrorCode::Cancelled, "预览渲染已取消。");
                } else {
                    res.error = ErrorInfo::Make(
                        ErrorCode::MediaFoundationError,
                        "源视频 " + ref.source->id + " 解码失败：" + rd->lastError);
                }
                return res;
            }
            blackFrame = false;
            primarySegment = (ref.source == primary);
            picW = rd->frameW;
            picH = rd->frameH;
        }
    } else {
        ErrorInfo picErr = impl_->RenderPictureAt(
            t, cancelFlag, impl_->nv12, srcTime, blackFrame, primarySegment, picW, picH);
        if (!picErr.Ok()) {
            res.cancelled = (picErr.code == ErrorCode::Cancelled);
            res.error = picErr;
            return res;
        }
    }
    const bool isBlackPicture = blackFrame;
    res.blackFrame = isBlackPicture;
    res.source100ns = srcTime;
    const size_t frameBytes = impl_->nv12.size();

    // Camera PiP: the frame matching the mapped source time of the primary
    // screen clip (Freeze clips hold their frozen time), positioned with the
    // export's shared helper. In v0.10 scene mode, ±10s multi-anchor sync
    // offsets are applied before advancing the camera stream.
    const CameraPostLayout legacyCamFallback = scene_pipeline::BuildLegacyCameraPostLayout(
        impl_->cameraPipPosition, impl_->cameraPipSize, impl_->cameraMirror);
    EvaluatedSceneFrameState prelimScene{};
    if (impl_->scenePathActive) {
        prelimScene = EvaluateSceneFrame(
            timeline, t, impl_->outW, impl_->outH,
            impl_->cameraReader.width > 0 ? impl_->cameraReader.width : 1920u,
            impl_->cameraReader.height > 0 ? impl_->cameraReader.height : 1080u,
            nullptr, &legacyCamFallback);
    }

    bool cameraFrameReady = false;
    if (impl_->hasCameraTrack && !isBlackPicture && primarySegment && impl_->EnsureCameraOpen()) {
        const int64_t camTargetTs = impl_->scenePathActive
            ? scene_pipeline::ResolveCameraTargetTimeWithSync100ns(
                  impl_->screenClock, impl_->cameraReader.clock, srcTime, t, prelimScene.cameraSyncCurve)
            : impl_->cameraReader.clock.InverseMapTrackTime100ns(
                  impl_->screenClock.MapTrackTime100ns(srcTime));
        impl_->cameraReader.AdvanceCameraTo(static_cast<LONGLONG>(camTargetTs));
        cameraFrameReady = impl_->cameraReader.latest.valid;
    }
    const PipLayout camPip = ComputePipLayout(
        impl_->outW, impl_->outH, impl_->cameraPipPosition, impl_->cameraPipSize);

    // Overlays at the mapped source time (same evaluation as the export).
    CompositorSettings effective = SanitizeCompositorSettings(EffectiveCompositorSettings(settingsOverride));
    if (impl_->hasBakedCursor && !effective.forceCursorOnBakedTrack && effective.cursorEnabled) {
        effective.cursorEnabled = false;
    }
    CompositorFrameState frameState{};
    bool cursorEvalWanted = false;
    bool keyHintEvalWanted = false;
    const uint32_t cursorMapW = impl_->scenePathActive ? picW : impl_->outW;
    const uint32_t cursorMapH = impl_->scenePathActive ? picH : impl_->outH;
    if (!isBlackPicture && primarySegment && impl_->hasOverlays) {
        cursorEvalWanted =
            !impl_->mouseEvents.empty() && effective.cursorEnabled &&
            effective.cursorShape != CursorShapeOverride::Hidden;
        const bool clickOverlayWanted =
            !impl_->mouseEvents.empty() && effective.clickEffect != ClickEffectStyle::None &&
            effective.clickOpacity > 1e-3f;
        keyHintEvalWanted =
            !impl_->keyHintTrack.IsEmpty() && effective.keyHintsVisible &&
            effective.keyHintOpacity > 1e-3f;
        if (cursorEvalWanted || clickOverlayWanted) {
            cursorEvalWanted = true;
            if (!impl_->cursorTrackValid || impl_->cursorTrackPreset != effective.smoothPreset ||
                impl_->cursorTrackW != cursorMapW || impl_->cursorTrackH != cursorMapH) {
                const ProjectTrack* screenTrack = FindProjectTrack(impl_->manifest, ProjectTrackType::Screen);
                CursorCoordinateMapper mapper{};
                mapper.captureOriginX = screenTrack ? screenTrack->captureOriginX : 0;
                mapper.captureOriginY = screenTrack ? screenTrack->captureOriginY : 0;
                if (screenTrack && screenTrack->captureWidth > 0 && screenTrack->captureHeight > 0) {
                    mapper.captureWidth = screenTrack->captureWidth;
                    mapper.captureHeight = screenTrack->captureHeight;
                } else if (screenTrack && screenTrack->width > 0 && screenTrack->height > 0) {
                    mapper.captureWidth = screenTrack->width;
                    mapper.captureHeight = screenTrack->height;
                } else {
                    mapper.captureWidth = cursorMapW;
                    mapper.captureHeight = cursorMapH;
                }
                mapper.outputWidth = cursorMapW;
                mapper.outputHeight = cursorMapH;
                double sourceDurationSec = impl_->manifest.durationSec;
                if (primary && primary->duration100ns > 0) {
                    sourceDurationSec = std::max(
                        sourceDurationSec, static_cast<double>(primary->duration100ns) / 1e7);
                }
                ErrorInfo buildErr = impl_->cursorTrack.Build(
                    impl_->mouseEvents, mapper, effective.smoothPreset, sourceDurationSec, cancelFlag);
                if (!buildErr.Ok()) {
                    res.cancelled = (buildErr.code == ErrorCode::Cancelled);
                    res.error = res.cancelled ? ErrorInfo::Make(ErrorCode::Cancelled, "预览渲染已取消。") : buildErr;
                    return res;
                }
                impl_->cursorTrackPreset = effective.smoothPreset;
                impl_->cursorTrackW = cursorMapW;
                impl_->cursorTrackH = cursorMapH;
                impl_->cursorTrackValid = true;
            }
        }
        const double frameTimeSec = static_cast<double>(srcTime) / 1e7;
        if (cursorEvalWanted) {
            frameState.cursor = impl_->cursorTrack.Evaluate(frameTimeSec, effective);
        }
        if (keyHintEvalWanted) {
            frameState.keyHints = impl_->keyHintTrack.Evaluate(frameTimeSec, effective);
        }
    }
    const bool hasOverlayToDraw =
        frameState.cursor.visible ||
        !frameState.cursor.activeClicks.empty() ||
        !frameState.keyHints.empty();
    // v0.13: evaluate subtitle cue on output timeline clock (applies to every clip kind).
    frameState.subtitle = EvaluateSubtitleFrame(timeline.subtitles, t);
    const bool hasSubtitleToDraw = frameState.subtitle.visible;
    const bool anyOverlayToDraw = hasOverlayToDraw || hasSubtitleToDraw;

    if (impl_->scenePathActive) {
        ErrorInfo compErr;
        if (!impl_->EnsureCompositor(compErr)) {
            res.error = ErrorInfo::Make(compErr.code, "场景/视觉图层预览需要 GPU 合成器，初始化失败：" + compErr.message);
            return res;
        }
        motion_pipeline::MotionFramePlan plan{};
        if (impl_->motionActive && !isBlackPicture) {
            const FittedRect letterbox = export_detail::LetterboxDstRect(picW, picH, impl_->outW, impl_->outH);
            const EvaluatedCursorState* cursorPtr =
                (primarySegment && frameState.cursor.visible) ? &frameState.cursor : nullptr;
            const PipLayout* pipPtr = cameraFrameReady ? &camPip : nullptr;
            const MotionEvalContext motionCtx = motion_pipeline::BuildMotionEvalContext(
                impl_->outW, impl_->outH, letterbox, cursorPtr, pipPtr);
            plan = motion_pipeline::PlanMotionFrame(
                timeline, *impl_->compositor, t, impl_->frameDuration100ns, motionCtx, true);
        }

        const ScreenFocusRegion focusRegion = scene_pipeline::BuildScreenFocusFromMotion(plan.frame);
        const uint32_t camSrcW = cameraFrameReady ? impl_->cameraReader.latest.width : 1920u;
        const uint32_t camSrcH = cameraFrameReady ? impl_->cameraReader.latest.height : 1080u;
        const EvaluatedSceneFrameState evalScene = EvaluateSceneFrame(
            timeline, t, impl_->outW, impl_->outH, camSrcW, camSrcH,
            plan.motionActive ? &focusRegion : nullptr, &legacyCamFallback);

        const double timelineSec = static_cast<double>(t) / 1e7;
        const uint8_t* wp1 = nullptr;
        uint32_t wp1W = 0, wp1H = 0;
        const uint8_t* wp2 = nullptr;
        uint32_t wp2W = 0, wp2H = 0;
        if (evalScene.backgroundEnabled) {
            impl_->wallpaperCache.Fetch(evalScene.background, timelineSec, wp1, wp1W, wp1H, cancelFlag, &impl_->warnings);
        }
        if (evalScene.hasSecondaryBackground) {
            impl_->wallpaperCache.Fetch(evalScene.secondaryBackground, timelineSec, wp2, wp2W, wp2H, cancelFlag, &impl_->warnings);
        }

        // v0.12 visual overlays (same evaluation / floor-frame decode as the export).
        EvaluatedVisualFrame evalVisual = EvaluateVisualFrame(timeline, t);
        std::vector<VisualBitmapRef> overlayFrames;
        std::vector<VisualBitmapRef> stickerImages;
        if (evalVisual.active) {
            for (const EvaluatedVisualLayer& layer : evalVisual.layers) {
                if (layer.overlay) {
                    const EditMediaSource* src = timeline.FindSource(layer.overlay->sourceId);
                    if (!src) continue;
                    auto sp = ResolveEditSourcePathUtf8(*src, impl_->packageDirUtf8);
                    if (!sp.Ok()) continue;
                    VisualAssetCache::OverlayFrame frame;
                    ErrorInfo fErr = impl_->visualAssets.FetchOverlayFrame(
                        sp.value, layer.overlay->SourceTimeAt(t), frame, cancelFlag);
                    if (!fErr.Ok()) {
                        res.cancelled = (fErr.code == ErrorCode::Cancelled);
                        res.error = fErr;
                        return res;
                    }
                    VisualBitmapRef ref{};
                    ref.id = layer.id;
                    ref.bgra = frame.bgra->data();
                    ref.width = frame.width;
                    ref.height = frame.height;
                    // Co-own the buffer until the composite (same-source layers
                    // decode distinct frames; decoder evictions must not free it).
                    ref.keepAlive = frame.bgra;
                    overlayFrames.push_back(std::move(ref));
                } else if (layer.sticker) {
                    std::shared_ptr<const VisualImage> img;
                    ErrorInfo sErr = impl_->visualAssets.FetchSticker(impl_->packageDirUtf8, layer.sticker->imagePath, img);
                    if (!sErr.Ok()) {
                        res.error = sErr;
                        return res;
                    }
                    VisualBitmapRef ref{};
                    ref.id = layer.id;
                    ref.bgra = img->bgra.data();
                    ref.width = img->width;
                    ref.height = img->height;
                    ref.premultiplied = true;
                    ref.serial = img->serial;
                    ref.keepAlive = std::move(img);
                    stickerImages.push_back(std::move(ref));
                }
            }
        }

        SceneCompositeRequest sreq{};
        sreq.sourceNv12 = (!isBlackPicture && rawSrcFrame) ? rawSrcFrame->data() : nullptr;
        sreq.sourceNv12Bytes = (!isBlackPicture && rawSrcFrame) ? rawSrcFrame->size() : 0u;
        sreq.sourceWidth = picW;
        sreq.sourceHeight = picH;
        sreq.blackFrame = isBlackPicture;
        sreq.canvasWidth = impl_->outW;
        sreq.canvasHeight = impl_->outH;
        sreq.timelineSec = timelineSec;
        sreq.scene = evalScene;
        sreq.wallpaperBgra = wp1;
        sreq.wallpaperWidth = wp1W;
        sreq.wallpaperHeight = wp1H;
        sreq.secondaryWallpaperBgra = wp2;
        sreq.secondaryWallpaperWidth = wp2W;
        sreq.secondaryWallpaperHeight = wp2H;
        sreq.frame = frameState;
        sreq.settings = effective;
        sreq.cursorInSourcePixels = true;
        sreq.motion = plan.frame;
        sreq.supersample = plan.supersample;
        sreq.capturePoster = impl_->posterWanted && !impl_->compositor->HasPoster();
        sreq.drawCamera = cameraFrameReady;
        if (cameraFrameReady) {
            const export_detail::CameraFrameStore& cam = impl_->cameraReader.latest;
            ConvertPlanarNv12ToBgraBt709(cam.y.data(), cam.uv.data(), cam.width, cam.height, impl_->cameraBgra);
            sreq.cameraBgra = impl_->cameraBgra.data();
            sreq.cameraWidth = cam.width;
            sreq.cameraHeight = cam.height;
        }
        sreq.visual = std::move(evalVisual);
        sreq.overlayFrames = std::move(overlayFrames);
        sreq.stickerImages = std::move(stickerImages);

        // v0.14 HTML motion layers, rendered offline at exactly this output
        // time (same engine call as the export; editor mode shows the slot
        // placeholders and asks for the element boxes used by hit testing).
        std::vector<std::shared_ptr<HtmlMotionBitmap>> htmlBitmaps;
        bool htmlGuidanceThisFrame = false;
        if (impl_->htmlActive) {
            HtmlMotionEngine& engine = HtmlMotionEngine::Shared();
            const HtmlMotionEngine::Availability avail = engine.Probe();
            if (avail != HtmlMotionEngine::Availability::Available) {
                // No runtime: the frame renders without the layers (no crash,
                // no download); the guidance is reported once per session (on
                // the frame that first hits the missing runtime).
                if (!impl_->htmlMissingWarned) {
                    impl_->htmlMissingWarned = true;
                    htmlGuidanceThisFrame = true;
                }
            } else {
                const EvaluatedHtmlMotionFrame evalHtml = EvaluateHtmlMotionFrame(timeline, t);
                const bool cameraVisible = cameraFrameReady && evalScene.cameraGeometry.visible;
                bool slotAssigned = false;
                htmlBitmaps.reserve(evalHtml.layers.size());
                for (const EvaluatedHtmlMotionLayer& layer : evalHtml.layers) {
                    if (!layer.data || layer.alpha <= 1e-4) continue;
                    const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(layer.data->templateId);
                    if (!tpl) continue;
                    const bool slotHere = cameraVisible && !slotAssigned && layer.data->showCameraSlot && tpl->hasCameraSlot;
                    auto bitmap = std::make_shared<HtmlMotionBitmap>();
                    std::vector<HtmlMotionElementBox> boxes;
                    const HtmlMotionRenderRequest hreq = MakeHtmlMotionRenderRequest(
                        *layer.data, layer.localSec, impl_->outW, impl_->outH, slotHere, true, impl_->packageDirUtf8);
                    ErrorInfo hErr = engine.RenderFrame(hreq, *bitmap, &boxes);
                    if (!hErr.Ok()) {
                        res.error = hErr;
                        return res;
                    }
                    if (slotHere) {
                        slotAssigned = true;
                        sreq.htmlCameraSlotActive = true;
                        sreq.htmlCameraSlotRect = layer.data->cameraSlotRect;
                        sreq.htmlCameraSlotRadius = layer.data->slotCornerRadius;
                    }
                    HtmlLayerBitmapRef ref{};
                    ref.id = layer.id;
                    ref.bgra = bitmap->bgra.data();
                    ref.width = bitmap->width;
                    ref.height = bitmap->height;
                    ref.alpha = layer.alpha;
                    ref.keepAlive = bitmap;
                    htmlBitmaps.push_back(std::move(bitmap));
                    sreq.htmlLayers.push_back(std::move(ref));
                    HtmlMotionLayerLayout layout{};
                    layout.clipId = layer.id;
                    layout.templateId = layer.templateId;
                    layout.track = layer.track;
                    layout.transition = layer.transition != nullptr;
                    layout.alpha = layer.alpha;
                    layout.elements = std::move(boxes);
                    res.htmlLayers.push_back(std::move(layout));
                }
            }
        }
        sreq.outBgra = &impl_->bgra;

        ErrorInfo sceneErr = impl_->compositor->CompositeSceneFrame(sreq);
        if (!sceneErr.Ok()) {
            res.error = sceneErr;
            return res;
        }
        res.sceneApplied = true;
        res.visualApplied = impl_->visualActive;
        res.htmlApplied = !sreq.htmlLayers.empty();
        // A frame carrying an HTML motion layer is never reported as a black
        // frame (the layer is the picture during a Motion transition).
        if (res.htmlApplied) res.blackFrame = false;
        res.motionApplied = plan.motionActive;
        res.motionSubframes = plan.motionActive ? static_cast<int>(plan.frame.subframes.size()) : 1;
        res.supersample = plan.motionActive ? plan.supersample : 1;
        res.compositorApplied = anyOverlayToDraw;
        res.cameraPipApplied = cameraFrameReady && evalScene.cameraGeometry.visible;
        res.usedHardwareGpu = impl_->compositor->IsHardwareAccelerated();
        if (plan.motionActive) ++impl_->stats.motionFrames;
        if (anyOverlayToDraw) ++impl_->stats.compositedFrames;
        if (res.cameraPipApplied) ++impl_->stats.cameraFrames;

        res.bgraPixels = impl_->bgra;
        res.success = true;
        ++impl_->stats.renderedFrames;
        res.warnings = impl_->warnings;
        if (htmlGuidanceThisFrame) res.warnings.push_back(HtmlMotionEngine::MissingRuntimeGuidance());
        return res;
    }

    if (impl_->motionActive && !isBlackPicture) {
        // v0.9 camera motion: same evaluation and composite call as the
        // export (motion_pipeline.h). The compositor is mandatory here - a
        // degraded frame would not match the exported video.
        ErrorInfo compErr;
        if (!impl_->EnsureCompositor(compErr)) {
            res.error = ErrorInfo::Make(compErr.code, "运镜预览需要 GPU 合成器，初始化失败：" + compErr.message);
            return res;
        }
        if (impl_->posterWanted && !impl_->compositor->HasPoster()) {
            ErrorInfo posterErr = impl_->CaptureOpeningPoster(effective, cursorEvalWanted, cancelFlag);
            if (!posterErr.Ok()) {
                res.cancelled = (posterErr.code == ErrorCode::Cancelled);
                res.error = posterErr;
                return res;
            }
        }
        const FittedRect letterbox = export_detail::LetterboxDstRect(picW, picH, impl_->outW, impl_->outH);
        const EvaluatedCursorState* cursorPtr =
            (primarySegment && frameState.cursor.visible) ? &frameState.cursor : nullptr;
        const PipLayout* pipPtr = cameraFrameReady ? &camPip : nullptr;
        const MotionEvalContext motionCtx = motion_pipeline::BuildMotionEvalContext(
            impl_->outW, impl_->outH, letterbox, cursorPtr, pipPtr);
        const motion_pipeline::MotionFramePlan plan = motion_pipeline::PlanMotionFrame(
            timeline, *impl_->compositor, t, impl_->frameDuration100ns, motionCtx, true);

        MotionCompositeRequest req{};
        req.nv12Data = impl_->nv12.data();
        req.nv12Bytes = frameBytes;
        req.width = impl_->outW;
        req.height = impl_->outH;
        req.frame = frameState;
        req.settings = effective;
        req.motion = plan.frame;
        req.letterbox = letterbox;
        req.supersample = plan.supersample;
        req.capturePoster = impl_->posterWanted && !impl_->compositor->HasPoster();
        req.drawCameraPip = cameraFrameReady;
        if (cameraFrameReady) {
            const export_detail::CameraFrameStore& cam = impl_->cameraReader.latest;
            ConvertPlanarNv12ToBgraBt709(cam.y.data(), cam.uv.data(), cam.width, cam.height, impl_->cameraBgra);
            req.cameraBgra = impl_->cameraBgra.data();
            req.cameraWidth = cam.width;
            req.cameraHeight = cam.height;
            req.pip = camPip;
            req.cameraMirror = impl_->cameraMirror;
        }
        req.writeNv12InPlace = true;
        ErrorInfo motionErr = impl_->compositor->CompositeMotionFrame(req);
        if (!motionErr.Ok()) {
            res.error = motionErr;
            return res;
        }
        res.motionApplied = true;
        res.motionSubframes = static_cast<int>(plan.frame.subframes.size());
        res.supersample = plan.supersample;
        res.compositorApplied = anyOverlayToDraw;
        res.cameraPipApplied = cameraFrameReady;
        res.usedHardwareGpu = impl_->compositor->IsHardwareAccelerated();
        ++impl_->stats.motionFrames;
        if (anyOverlayToDraw) ++impl_->stats.compositedFrames;
        if (cameraFrameReady) ++impl_->stats.cameraFrames;
    } else {
        // v0.8 identity path (byte-identical to the previous release).
        if (cameraFrameReady) {
            if (export_detail::CompositeCameraPipNv12Checked(
                    impl_->nv12.data(), frameBytes, impl_->outW, impl_->outH,
                    impl_->cameraReader.latest, camPip, impl_->cameraMirror)) {
                res.cameraPipApplied = true;
                ++impl_->stats.cameraFrames;
            }
        }
        if ((!isBlackPicture && primarySegment && hasOverlayToDraw) || hasSubtitleToDraw) {
            ErrorInfo compErr;
            if (!impl_->EnsureCompositor(compErr)) {
                if (!impl_->compositorWarned) {
                    impl_->compositorWarned = true;
                    res.warnings.push_back("GPU 共享帧合成器初始化失败，预览跳过光标/特效/字幕：" + compErr.message);
                }
            } else {
                ErrorInfo overlayErr = impl_->compositor->CompositeNv12FrameInPlace(
                    impl_->nv12.data(), frameBytes, impl_->outW, impl_->outH, frameState, effective);
                if (!overlayErr.Ok()) {
                    res.error = overlayErr;
                    return res;
                }
                res.compositorApplied = true;
                res.usedHardwareGpu = impl_->compositor->IsHardwareAccelerated();
                ++impl_->stats.compositedFrames;
            }
        }
    }

    ConvertNv12FrameToBgra(impl_->nv12.data(), impl_->outW, impl_->outH, impl_->bgra);
    if (impl_->bgra.size() != static_cast<size_t>(impl_->outW) * impl_->outH * 4u) {
        res.error = ErrorInfo::Make(ErrorCode::RuntimeError, "预览帧转换失败。");
        return res;
    }
    res.bgraPixels = impl_->bgra;
    res.success = true;
    ++impl_->stats.renderedFrames;
    res.warnings = impl_->warnings;
    return res;
}


} // namespace mortalsc
