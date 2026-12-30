#include "mortalsc/mcp_snapshot.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/logger.h"
#include "mortalsc/timeline_preview.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <vector>

namespace mortalsc {

namespace {

using Microsoft::WRL::ComPtr;

class ScopedComMta {
public:
    ScopedComMta() : hr_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ScopedComMta() { if (SUCCEEDED(hr_)) CoUninitialize(); }
    ScopedComMta(const ScopedComMta&) = delete;
    ScopedComMta& operator=(const ScopedComMta&) = delete;
private:
    HRESULT hr_;
};

// Downsamples a tightly packed BGRA buffer with the WIC bitmap scaler
// (high-quality cubic). Returns the input unchanged when no scaling is needed.
ErrorInfo ScaleBgra(const std::vector<uint8_t>& src, uint32_t srcW, uint32_t srcH,
                    uint32_t maxW, uint32_t maxH,
                    std::vector<uint8_t>& dst, uint32_t& dstW, uint32_t& dstH) {
    dst = src;
    dstW = srcW;
    dstH = srcH;
    if (maxW == 0 && maxH == 0) return ErrorInfo::Success();
    double scale = 1.0;
    if (maxW > 0) scale = std::min(scale, static_cast<double>(maxW) / static_cast<double>(srcW));
    if (maxH > 0) scale = std::min(scale, static_cast<double>(maxH) / static_cast<double>(srcH));
    if (!(scale > 0.0) || scale >= 1.0) return ErrorInfo::Success();
    uint32_t w = std::max(2u, static_cast<uint32_t>(std::floor(static_cast<double>(srcW) * scale + 0.5)));
    uint32_t h = std::max(2u, static_cast<uint32_t>(std::floor(static_cast<double>(srcH) * scale + 0.5)));
    w &= ~1u;
    h &= ~1u;
    if (w < 2 || h < 2 || (w == srcW && h == srcH)) return ErrorInfo::Success();

    ScopedComMta com;
    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr) || !wic) return ErrorInfo::Make(ErrorCode::RuntimeError, "WIC factory unavailable: " + FormatHResult(hr), hr);
    ComPtr<IWICBitmap> bitmap;
    hr = wic->CreateBitmapFromMemory(srcW, srcH, GUID_WICPixelFormat32bppBGRA, srcW * 4u,
                                     static_cast<UINT>(src.size()), const_cast<BYTE*>(src.data()), &bitmap);
    if (FAILED(hr) || !bitmap) return ErrorInfo::Make(ErrorCode::RuntimeError, "WIC source bitmap failed: " + FormatHResult(hr), hr);
    ComPtr<IWICBitmapScaler> scaler;
    hr = wic->CreateBitmapScaler(&scaler);
    if (FAILED(hr) || !scaler) return ErrorInfo::Make(ErrorCode::RuntimeError, "WIC scaler failed: " + FormatHResult(hr), hr);
    hr = scaler->Initialize(bitmap.Get(), w, h, WICBitmapInterpolationModeHighQualityCubic);
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "WIC scale failed: " + FormatHResult(hr), hr);
    std::vector<uint8_t> out(static_cast<size_t>(w) * 4u * h);
    hr = scaler->CopyPixels(nullptr, w * 4u, static_cast<UINT>(out.size()), out.data());
    if (FAILED(hr)) return ErrorInfo::Make(ErrorCode::RuntimeError, "WIC CopyPixels failed: " + FormatHResult(hr), hr);
    dst = std::move(out);
    dstW = w;
    dstH = h;
    return ErrorInfo::Success();
}

std::string FormatSnapshotSeconds(int64_t t100ns) {
    const double sec = static_cast<double>(t100ns) / 10'000'000.0;
    char buf[64];
    snprintf(buf, sizeof(buf), "%.2f", sec);
    std::string s = buf;
    for (char& c : s) { if (c == '.') c = '_'; else if (c == '-') c = 'm'; }
    return s;
}

} // namespace

std::string GetMcpSnapshotDirUtf8(const std::string& profileDirUtf8) {
    const std::string base = profileDirUtf8.empty() ? GetConfigDirUtf8() : profileDirUtf8;
    return PathToUtf8(PathFromUtf8(base) / "assistant" / "snapshots");
}

std::string McpSnapshotDefaultFileName(int64_t at100ns) {
    return "snapshot_" + FormatSnapshotSeconds(at100ns) + "s.png";
}

std::function<Result<McpSnapshotInfo>(const EditTimeline&, int64_t, const std::string&, uint32_t,
                                      const std::atomic<bool>*)>
MakeMcpSnapshotRenderer(const std::string& packageDirUtf8, const std::string& profileDirUtf8) {
    return [packageDirUtf8, profileDirUtf8](const EditTimeline& tl, int64_t at, const std::string& out, uint32_t maxW,
                                            const std::atomic<bool>* cancel)
        -> Result<McpSnapshotInfo> {
        McpSnapshotOptions opt;
        opt.at100ns = at;
        opt.outPathUtf8 = out;
        opt.profileDirUtf8 = profileDirUtf8;
        opt.maxWidth = maxW;
        return RenderTimelineSnapshotPng(packageDirUtf8, tl, opt, cancel);
    };
}

Result<McpSnapshotInfo> RenderTimelineSnapshotPng(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const McpSnapshotOptions& options,
    const std::atomic<bool>* cancelFlag) {
    if (packageDirUtf8.empty()) {
        return Result<McpSnapshotInfo>::Failure(ErrorCode::InvalidState, "no project package is open");
    }
    auto cancelled = [&]() { return cancelFlag && cancelFlag->load(); };

    // 1. Render the frame with a private preview session (same pipeline as the
    //    export: source mapping, letterbox, camera PiP, overlays, motion,
    //    scene, visual track and subtitles).
    TimelinePreviewSession session;
    TimelinePreviewOpenOptions open;
    open.motionEnabled = true;
    open.fps = options.fps > 0.0 ? options.fps : 30.0;
    ErrorInfo opened = session.Open(packageDirUtf8, timeline, open, cancelFlag);
    if (!opened.Ok()) {
        return Result<McpSnapshotInfo>::Failure(opened.code, "preview open failed: " + opened.message, opened.hresult);
    }
    int64_t at = options.at100ns;
    const int64_t duration = session.Duration100ns();
    if (duration > 0) at = std::clamp<int64_t>(at, 0, std::max<int64_t>(0, duration - 1));
    else at = 0;
    TimelinePreviewFrameResult frame = session.RenderFrame(at, nullptr, cancelFlag);
    session.Close();
    if (cancelFlag && cancelFlag->load()) {
        return Result<McpSnapshotInfo>::Failure(ErrorCode::Cancelled, "snapshot cancelled");
    }
    if (!frame.success || frame.bgraPixels.empty() || frame.width == 0 || frame.height == 0) {
        return Result<McpSnapshotInfo>::Failure(frame.error.code != ErrorCode::Ok ? frame.error.code : ErrorCode::RuntimeError,
            "snapshot render failed: " + (frame.error.message.empty() ? std::string("empty frame") : frame.error.message),
            frame.error.hresult);
    }
    if (cancelled()) {
        return Result<McpSnapshotInfo>::Failure(ErrorCode::Cancelled, "snapshot cancelled");
    }

    // 2. Downscale on request.
    uint32_t w = frame.width, h = frame.height;
    std::vector<uint8_t> pixels;
    ErrorInfo scaled = ScaleBgra(frame.bgraPixels, frame.width, frame.height, options.maxWidth, options.maxHeight, pixels, w, h);
    if (!scaled.Ok()) return Result<McpSnapshotInfo>::Failure(scaled);

    // 3. Write the PNG.
    std::string outPath = options.outPathUtf8;
    if (outPath.empty()) {
        outPath = PathToUtf8(PathFromUtf8(GetMcpSnapshotDirUtf8(options.profileDirUtf8)) / McpSnapshotDefaultFileName(frame.timeline100ns));
    }
    ErrorInfo saved = SaveBgraBufferToPng(pixels.data(), w, h, outPath);
    if (!saved.Ok()) {
        return Result<McpSnapshotInfo>::Failure(saved.code, "snapshot write failed: " + saved.message, saved.hresult);
    }
    McpSnapshotInfo info;
    info.pathUtf8 = outPath;
    info.width = w;
    info.height = h;
    info.rendered100ns = frame.timeline100ns;
    LogInfo("[mcp-snapshot] " + outPath + " (" + std::to_string(w) + "x" + std::to_string(h) + ")");
    return Result<McpSnapshotInfo>::Success(std::move(info));
}

} // namespace mortalsc
