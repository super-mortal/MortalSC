#include "mortalsc/visual_timeline.h"

#include "mortalsc/frame_compositor.h"

#include "export_shared.h"
#include "mf_scope.h"
#include "source_video_reader.h"

#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace mortalsc {

namespace {

using Microsoft::WRL::ComPtr;

struct ScopedComInit {
    HRESULT hr = S_OK;
    bool inited = false;
    ScopedComInit() {
        hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        inited = SUCCEEDED(hr);
    }
    ~ScopedComInit() {
        if (inited) CoUninitialize();
    }
};

// Decodes frame 0 of a PNG / JPEG / WebP / GIF file into premultiplied BGRA.
ErrorInfo LoadStickerImagePremultiplied(const std::filesystem::path& path, VisualImage& out) {
    out = VisualImage{};
    ScopedComInit com;
    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr) || !wic) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 WIC 工厂失败。", hr);
    }
    ComPtr<IWICBitmapDecoder> decoder;
    hr = wic->CreateDecoderFromFilename(
        path.wstring().c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr) || !decoder) {
        return ErrorInfo::Make(ErrorCode::IoError,
            "打开贴纸图片失败（支持 PNG / JPG / WebP / GIF）：" + PathToUtf8(path) + "：" + FormatHResult(hr), hr);
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "读取贴纸图片帧失败：" + PathToUtf8(path), hr);
    }
    UINT w = 0, h = 0;
    hr = frame->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0 || w > 16384u || h > 16384u) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "贴纸图片尺寸无效：" + PathToUtf8(path), hr);
    }
    ComPtr<IWICFormatConverter> conv;
    hr = wic->CreateFormatConverter(&conv);
    if (FAILED(hr) || !conv) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "创建 WIC 转换器失败。", hr);
    }
    bool premultiplied = true;
    hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
        WICBitmapPaletteTypeMedianCut);
    if (FAILED(hr)) {
        premultiplied = false;
        conv.Reset();
        hr = wic->CreateFormatConverter(&conv);
        if (SUCCEEDED(hr)) {
            hr = conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                WICBitmapPaletteTypeMedianCut);
        }
        if (FAILED(hr) || !conv) {
            return ErrorInfo::Make(ErrorCode::RuntimeError, "转换贴纸图片为 BGRA32 失败：" + PathToUtf8(path), hr);
        }
    }
    const UINT stride = w * 4u;
    out.bgra.resize(static_cast<size_t>(stride) * h);
    hr = conv->CopyPixels(nullptr, stride, static_cast<UINT>(out.bgra.size()), out.bgra.data());
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "复制贴纸图片像素失败：" + PathToUtf8(path), hr);
    }
    if (!premultiplied) {
        for (size_t i = 0; i + 3 < out.bgra.size(); i += 4u) {
            const uint32_t a = out.bgra[i + 3];
            out.bgra[i + 0] = static_cast<uint8_t>((out.bgra[i + 0] * a + 127) / 255u);
            out.bgra[i + 1] = static_cast<uint8_t>((out.bgra[i + 1] * a + 127) / 255u);
            out.bgra[i + 2] = static_cast<uint8_t>((out.bgra[i + 2] * a + 127) / 255u);
        }
    }
    out.width = w;
    out.height = h;
    return ErrorInfo::Success();
}

// True when `child` is `parent` itself or lies below it (component-wise, so
// "pkg2" is never mistaken for a child of "pkg"; Windows paths compare
// case-insensitively).
bool IsPathInside(const std::filesystem::path& parent, const std::filesystem::path& child) noexcept {
    auto elemEq = [](const std::filesystem::path& a, const std::filesystem::path& b) {
        const std::wstring& x = a.native();
        const std::wstring& y = b.native();
        if (x.size() != y.size()) return false;
        for (size_t i = 0; i < x.size(); ++i) {
            if (towlower(x[i]) != towlower(y[i])) return false;
        }
        return true;
    };
    auto pIt = parent.begin();
    const auto pEnd = parent.end();
    auto cIt = child.begin();
    const auto cEnd = child.end();
    for (; pIt != pEnd; ++pIt) {
        if (*pIt == L".") continue;               // ignore a "." element in the parent
        if (cIt == cEnd || !elemEq(*pIt, *cIt)) return false;
        ++cIt;
    }
    return true;
}

} // namespace

struct VisualAssetCache::Impl {
    mutable std::mutex mutex;

    struct StickerSlot {
        std::filesystem::path path;
        std::shared_ptr<const VisualImage> image;   // co-owned by every caller that fetched it
        bool valid = false;
        ErrorInfo error{};
        uint64_t lastUse = 0;
    };
    struct OverlaySlot {
        std::string pathUtf8;
        std::filesystem::path path;
        std::unique_ptr<export_detail::SourceVideoReader> reader;
        bool openFailed = false;
        ErrorInfo openError{};
        // Last converted frame. Every new decode gets its own buffer, so
        // frames handed out earlier stay valid (co-owned via shared_ptr).
        std::shared_ptr<const std::vector<uint8_t>> frame;
        uint32_t frameW = 0;
        uint32_t frameH = 0;
        uint64_t frameSerial = 0;           // cache-wide identity of `frame`'s pixels
        uint64_t lastReaderSerial = 0;      // reader->currentSerial the frame was converted from
        uint64_t lastUse = 0;
    };

    std::map<std::string, std::unique_ptr<StickerSlot>> stickers;   // key: canonical path utf8
    std::map<std::string, std::unique_ptr<OverlaySlot>> overlays;    // key: source path utf8
    size_t stickerBytes = 0;
    size_t stickerByteCap = kDefaultStickerByteCap;
    size_t maxOverlayDecoders = kDefaultMaxOverlayDecoders;
    uint64_t stickerEvictions = 0;
    uint64_t overlayEvictions = 0;
    uint64_t useCounter = 1;
    uint64_t imageSerial = 1;            // monotonic VisualImage::serial
    uint64_t frameSerialCounter = 1;     // monotonic overlay frame identity
    const std::atomic<bool>* cancelFlag = nullptr;

    uint64_t NextUse() noexcept { return ++useCounter; }

    void EvictOverlaysLocked() {
        while (overlays.size() > maxOverlayDecoders && overlays.size() > 1) {
            auto lru = overlays.begin();
            for (auto it = overlays.begin(); it != overlays.end(); ++it) {
                if (it->second->lastUse < lru->second->lastUse) lru = it;
            }
            overlays.erase(lru);
            ++overlayEvictions;
        }
    }

    void EvictStickersLocked(const std::string& keepKey) {
        while (stickerBytes > stickerByteCap && stickers.size() > 1) {
            auto lru = stickers.end();
            for (auto it = stickers.begin(); it != stickers.end(); ++it) {
                if (it->first == keepKey) continue;
                if (lru == stickers.end() || it->second->lastUse < lru->second->lastUse) lru = it;
            }
            if (lru == stickers.end()) break;
            if (lru->second->image) stickerBytes -= lru->second->image->bgra.size();
            stickers.erase(lru);
            ++stickerEvictions;
        }
    }
};

VisualAssetCache::VisualAssetCache() : impl_(std::make_unique<Impl>()) {}
VisualAssetCache::~VisualAssetCache() = default;

void VisualAssetCache::SetStickerByteCap(size_t bytes) noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stickerByteCap = bytes;
    impl_->EvictStickersLocked(std::string());
}

void VisualAssetCache::SetMaxOverlayDecoders(size_t count) noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->maxOverlayDecoders = (count == 0) ? 1 : count;
    impl_->EvictOverlaysLocked();
}

void VisualAssetCache::Clear() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stickers.clear();
    impl_->overlays.clear();
    impl_->stickerBytes = 0;
}

VisualAssetCache::Stats VisualAssetCache::GetStats() const noexcept {
    Stats s{};
    std::lock_guard<std::mutex> lock(impl_->mutex);
    s.stickerCount = impl_->stickers.size();
    s.stickerBytes = impl_->stickerBytes;
    s.stickerByteCap = impl_->stickerByteCap;
    s.overlayCount = impl_->overlays.size();
    s.maxOverlayDecoders = impl_->maxOverlayDecoders;
    s.stickerEvictions = impl_->stickerEvictions;
    s.overlayEvictions = impl_->overlayEvictions;
    return s;
}

ErrorInfo VisualAssetCache::FetchSticker(
    const std::string& packageDirUtf8,
    const std::string& imagePathUtf8,
    std::shared_ptr<const VisualImage>& out)
{
    out.reset();
    if (packageDirUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "工程目录为空，无法读取贴纸图片。");
    }
    const std::filesystem::path pkg = PathFromUtf8(packageDirUtf8);
    const std::filesystem::path rel = PathFromUtf8(imagePathUtf8);
    if (imagePathUtf8.empty() || rel.is_absolute() || rel.has_root_name() || rel.has_root_directory()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "贴纸图片路径必须为工程包内相对路径：" + imagePathUtf8);
    }
    for (const auto& part : rel) {
        if (part == L"..") {
            return ErrorInfo::Make(ErrorCode::InvalidArgument, "贴纸图片路径不得包含 ..：" + imagePathUtf8);
        }
    }
    // Resolve both sides canonically (symlinks / junctions followed) and
    // require the image to live inside the package.
    std::error_code ec;
    const std::filesystem::path pkgCanonical = std::filesystem::weakly_canonical(pkg, ec);
    const std::filesystem::path abs = std::filesystem::weakly_canonical(pkg / rel, ec);
    const std::filesystem::path resolved = abs.empty() ? (pkg / rel).lexically_normal() : abs;
    const std::filesystem::path base = pkgCanonical.empty() ? pkg.lexically_normal() : pkgCanonical;
    if (!IsPathInside(base, resolved)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument,
            "贴纸图片必须位于工程目录内：" + PathToUtf8(resolved));
    }
    const std::string key = PathToUtf8(resolved);

    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->stickers.find(key);
    if (it == impl_->stickers.end()) {
        auto slot = std::make_unique<Impl::StickerSlot>();
        slot->path = resolved;
        auto image = std::make_shared<VisualImage>();
        slot->error = LoadStickerImagePremultiplied(slot->path, *image);
        image->serial = impl_->imageSerial++;
        slot->valid = slot->error.Ok() && image->width >= 1u && image->height >= 1u;
        if (slot->valid) {
            slot->image = std::move(image);
            impl_->stickerBytes += slot->image->bgra.size();
        }
        it = impl_->stickers.emplace(key, std::move(slot)).first;
    }
    Impl::StickerSlot& slot = *it->second;
    slot.lastUse = impl_->NextUse();
    if (slot.valid) {
        impl_->EvictStickersLocked(key);
        out = slot.image;
        return ErrorInfo::Success();
    }
    return slot.error;
}

bool VisualAssetCache::HasOverlay(const std::string& sourcePathUtf8) const noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->overlays.find(sourcePathUtf8) != impl_->overlays.end();
}

ErrorInfo VisualAssetCache::FetchOverlayFrame(
    const std::string& sourcePathUtf8,
    int64_t sourceTime100ns,
    OverlayFrame& out,
    const std::atomic<bool>* cancelFlag)
{
    out = OverlayFrame{};
    if (sourcePathUtf8.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "画中画视频路径为空。");
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->overlays.find(sourcePathUtf8);
    if (it == impl_->overlays.end()) {
        auto slot = std::make_unique<Impl::OverlaySlot>();
        slot->pathUtf8 = sourcePathUtf8;
        slot->path = PathFromUtf8(sourcePathUtf8);
        slot->reader = std::make_unique<export_detail::SourceVideoReader>();
        slot->reader->sourceId = "broll";
        slot->reader->path = slot->path;
        slot->reader->cancelFlag = cancelFlag;
        slot->openError = slot->reader->Open();
        slot->openFailed = !slot->openError.Ok();
        it = impl_->overlays.emplace(sourcePathUtf8, std::move(slot)).first;
    }
    Impl::OverlaySlot& slot = *it->second;
    slot.lastUse = impl_->NextUse();
    impl_->EvictOverlaysLocked();
    if (slot.openFailed || !slot.reader) {
        return slot.openError;
    }
    slot.reader->cancelFlag = cancelFlag;
    const std::vector<uint8_t>* nv12 = slot.reader->FrameAt(std::max<int64_t>(0, sourceTime100ns));
    if (!nv12 || nv12->empty()) {
        if (cancelFlag && cancelFlag->load()) {
            return ErrorInfo::Make(ErrorCode::Cancelled, "画中画视频解码已取消。");
        }
        return ErrorInfo::Make(ErrorCode::MediaFoundationError,
            "画中画视频解码失败：" + sourcePathUtf8 + "：" + slot.reader->lastError);
    }
    // FrameAt() decodes in place, so a new frame keeps the reader's buffer
    // address: detect a change by the reader's serial. Every new decode gets
    // its own buffer (previous handouts keep theirs); an unchanged frame is
    // handed out again with the same cache serial.
    if (slot.lastReaderSerial != slot.reader->currentSerial || !slot.frame ||
        slot.frame->size() != static_cast<size_t>(slot.reader->frameW) * slot.reader->frameH * 4u) {
        auto fresh = std::make_shared<std::vector<uint8_t>>();
        ConvertNv12FrameToBgra(nv12->data(), slot.reader->frameW, slot.reader->frameH, *fresh);
        slot.frame = std::move(fresh);
        slot.frameW = slot.reader->frameW;
        slot.frameH = slot.reader->frameH;
        slot.frameSerial = impl_->frameSerialCounter++;
        slot.lastReaderSerial = slot.reader->currentSerial;
    }
    out.bgra = slot.frame;
    out.width = slot.frameW;
    out.height = slot.frameH;
    out.serial = slot.frameSerial;
    return ErrorInfo::Success();
}

} // namespace mortalsc
