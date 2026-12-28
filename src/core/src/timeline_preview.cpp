#include "mortalsc/timeline_preview.h"

#include "mortalsc/config.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/project.h"
#include "export_shared.h"
#include "mf_scope.h"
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
    int64_t cameraLastTargetTs = -1;

    std::vector<MouseEventRecord> mouseEvents;
    std::vector<KeyEventRecord> keyEvents;
    KeyHintTrack keyHintTrack;
    ZeroPhaseSpringTrack cursorTrack;
    CursorSmoothPreset cursorTrackPreset = CursorSmoothPreset::Moderate;
    bool cursorTrackValid = false;
    std::unique_ptr<SharedFrameCompositor> compositor;
    bool compositorReady = false;
    uint32_t compositorW = 0;
    uint32_t compositorH = 0;

    std::vector<uint8_t> nv12;
    std::vector<uint8_t> bgra;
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
        cameraLastTargetTs = -1;
        mouseEvents.clear();
        keyEvents.clear();
        keyHintTrack = KeyHintTrack{};
        cursorTrack = ZeroPhaseSpringTrack{};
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
        stats = TimelinePreviewStats{};
        ReleaseRuntime();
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

    // Resolves the output size from the options or the primary source size.
    void ResolveOutputSize() {
        if (outW > 0 && outH > 0) return;
        uint32_t w = primaryW;
        uint32_t h = primaryH;
        if (w < 2 || h < 2) {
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
    const std::atomic<bool>* cancelFlag) {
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

    // Set the per-render cancel flag on the decoders we may touch.
    auto scopedCancel = [&](export_detail::SourceVideoReader* rd) {
        if (rd) rd->cancelFlag = cancelFlag;
    };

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

    const size_t frameBytes = static_cast<size_t>(impl_->outW) * impl_->outH * 3u / 2u;
    impl_->nv12.resize(frameBytes);

    int64_t srcTime = ref.source100ns;
    bool primarySegment = false;
    if (!isBlack) {
        ErrorInfo rdErr;
        export_detail::SourceVideoReader* rd = impl_->ReaderFor(*ref.source, rdErr);
        if (!rd) {
            res.error = rdErr;
            return res;
        }
        scopedCancel(rd);
        if (!impl_->primarySizeProbed && ref.source == primary) {
            impl_->primaryW = rd->frameW;
            impl_->primaryH = rd->frameH;
            impl_->primarySizeProbed = true;
        }
        const int64_t decodeTime = (clip.kind == EditClipKind::Freeze) ? clip.sourceIn100ns : srcTime;
        const std::vector<uint8_t>* srcFrame = rd->FrameAt(decodeTime);
        if (!srcFrame) {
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
        res.source100ns = decodeTime;
        if (srcFrame->size() == frameBytes) {
            std::memcpy(impl_->nv12.data(), srcFrame->data(), frameBytes);
        } else if (!export_detail::ScaleNv12Letterbox(
                       srcFrame->data(), rd->frameW, rd->frameH, impl_->nv12.data(), frameBytes,
                       impl_->outW, impl_->outH)) {
            res.error = ErrorInfo::Make(ErrorCode::RuntimeError, "源视频帧缩放失败。");
            return res;
        }
        primarySegment = (ref.source == primary);
    } else {
        export_detail::FillNv12Black(impl_->nv12.data(), frameBytes, impl_->outW, impl_->outH);
        res.blackFrame = true;
    }

    // Camera PiP: the frame matching the mapped source time of the primary
    // screen clip (Freeze clips hold the frozen time). Random access: seek
    // the camera stream backwards when the playhead moved back.
    if (impl_->hasCameraTrack && !isBlack && primarySegment && impl_->EnsureCameraOpen()) {
        const int64_t camTargetTs = impl_->cameraReader.clock.InverseMapTrackTime100ns(
            impl_->screenClock.MapTrackTime100ns(srcTime));
        const int64_t tolerance = impl_->cameraReader.nominalFrameDur > 0
            ? impl_->cameraReader.nominalFrameDur : (export_detail::kHnsPerSecond / 30);
        if (impl_->cameraLastTargetTs >= 0 && camTargetTs < impl_->cameraLastTargetTs - tolerance) {
            impl_->cameraReader.SeekTo(static_cast<LONGLONG>(std::max<int64_t>(0, camTargetTs - tolerance)));
        }
        impl_->cameraReader.AdvanceTo(static_cast<LONGLONG>(camTargetTs));
        impl_->cameraLastTargetTs = camTargetTs;
        if (impl_->cameraReader.latest.valid) {
            const PipLayout camPip = ComputePipLayout(
                impl_->outW, impl_->outH,
                impl_->cameraPipPosition, impl_->cameraPipSize);
            if (export_detail::CompositeCameraPipNv12Checked(
                    impl_->nv12.data(), frameBytes, impl_->outW, impl_->outH,
                    impl_->cameraReader.latest, camPip, impl_->cameraMirror)) {
                res.cameraPipApplied = true;
                ++impl_->stats.cameraFrames;
            }
        }
    }

    // Overlays at the mapped source time (same evaluation as the export).
    if (!isBlack && primarySegment && impl_->hasOverlays) {
        CompositorSettings effective = SanitizeCompositorSettings(EffectiveCompositorSettings(settingsOverride));
        if (impl_->hasBakedCursor && !effective.forceCursorOnBakedTrack && effective.cursorEnabled) {
            effective.cursorEnabled = false;
        }
        const bool cursorOverlayWanted =
            !impl_->mouseEvents.empty() && effective.cursorEnabled &&
            effective.cursorShape != CursorShapeOverride::Hidden;
        const bool clickOverlayWanted =
            !impl_->mouseEvents.empty() && effective.clickEffect != ClickEffectStyle::None &&
            effective.clickOpacity > 1e-3f;
        const bool keyHintOverlayWanted =
            !impl_->keyHintTrack.IsEmpty() && effective.keyHintsVisible &&
            effective.keyHintOpacity > 1e-3f;
        if (cursorOverlayWanted || clickOverlayWanted || keyHintOverlayWanted) {
            if (cursorOverlayWanted || clickOverlayWanted) {
                if (!impl_->cursorTrackValid || impl_->cursorTrackPreset != effective.smoothPreset) {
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
                        mapper.captureWidth = impl_->outW;
                        mapper.captureHeight = impl_->outH;
                    }
                    mapper.outputWidth = impl_->outW;
                    mapper.outputHeight = impl_->outH;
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
                    impl_->cursorTrackValid = true;
                }
            }
            ErrorInfo compErr;
            if (!impl_->EnsureCompositor(compErr)) {
                if (!impl_->compositorWarned) {
                    impl_->compositorWarned = true;
                    res.warnings.push_back("GPU 共享帧合成器初始化失败，预览跳过光标与特效：" + compErr.message);
                }
            } else {
                const double frameTimeSec = static_cast<double>(srcTime) / 1e7;
                CompositorFrameState frameState{};
                if (cursorOverlayWanted || clickOverlayWanted) {
                    frameState.cursor = impl_->cursorTrack.Evaluate(frameTimeSec, effective);
                }
                if (keyHintOverlayWanted) {
                    frameState.keyHints = impl_->keyHintTrack.Evaluate(frameTimeSec, effective);
                }
                const bool hasOverlayToDraw =
                    frameState.cursor.visible ||
                    !frameState.cursor.activeClicks.empty() ||
                    !frameState.keyHints.empty();
                if (hasOverlayToDraw) {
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
