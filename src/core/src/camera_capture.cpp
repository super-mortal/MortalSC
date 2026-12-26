#include "mortalsc/camera_capture.h"
#include "mortalsc/camera_tiers.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

std::string FormatCameraErrorChinese(HRESULT hr, const std::string& context) {
    if (hr == E_ACCESSDENIED || hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)) {
        return "无法访问摄像头：系统权限被拒绝。请在 Windows「设置 → 隐私和安全性 → 摄像头」中允许桌面应用访问摄像头。";
    }
    if (hr == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) ||
        hr == HRESULT_FROM_WIN32(ERROR_BUSY) ||
        hr == MF_E_HW_MFT_FAILED_START_STREAMING ||
        hr == MF_E_VIDEO_RECORDING_DEVICE_INVALIDATED ||
        hr == MF_E_NOT_AVAILABLE) {
        return "无法打开摄像头：设备可能正被其他应用占用或已断开连接，请关闭占用摄像头的程序后重试。";
    }
    return context + "（" + FormatHResult(hr) + "）";
}

bool IsPreferredColorSubtype(const GUID& sub) {
    return sub == MFVideoFormat_NV12 ||
           sub == MFVideoFormat_YUY2 ||
           sub == MFVideoFormat_MJPG ||
           sub == MFVideoFormat_RGB32 ||
           sub == MFVideoFormat_RGB24 ||
           sub == MFVideoFormat_I420 ||
           sub == MFVideoFormat_IYUV ||
           sub == MFVideoFormat_UYVY;
}

bool IsIrOrDepthSubtype(const GUID& sub) {
    return sub == MFVideoFormat_L8 ||
           sub == MFVideoFormat_L16 ||
           sub == MFVideoFormat_D16;
}

int32_t FormatPreferenceForSubtype(const GUID& sub) {
    if (sub == MFVideoFormat_NV12) return 0;
    if (sub == MFVideoFormat_YUY2) return 1;
    if (sub == MFVideoFormat_RGB32) return 2;
    if (sub == MFVideoFormat_RGB24) return 3;
    if (sub == MFVideoFormat_I420) return 4;
    if (sub == MFVideoFormat_IYUV) return 5;
    if (sub == MFVideoFormat_UYVY) return 6;
    if (sub == MFVideoFormat_MJPG) return 7;
    if (IsPreferredColorSubtype(sub)) return 8;
    return 50;
}

struct NativeFormatEntry {
    CameraFormatCandidate candidate;
    ComPtr<IMFMediaType> mediaType;
    UINT32 fpsNum = 30;
    UINT32 fpsDen = 1;
};

std::vector<NativeFormatEntry> EnumerateNativeCameraFormats(IMFSourceReader* reader) {
    std::vector<NativeFormatEntry> entries;
    for (DWORD idx = 0; idx < 256; ++idx) {
        ComPtr<IMFMediaType> mt;
        HRESULT hr = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, idx, &mt);
        if (hr == MF_E_NO_MORE_TYPES || FAILED(hr) || !mt) {
            break;
        }

        GUID sub{};
        if (FAILED(mt->GetGUID(MF_MT_SUBTYPE, &sub))) {
            continue;
        }
        if (IsIrOrDepthSubtype(sub)) {
            continue;
        }

        UINT32 w = 0, h = 0;
        if (FAILED(MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w < 160 || h < 120) {
            continue;
        }

        UINT32 fpsNum = 30, fpsDen = 1;
        if (FAILED(MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) || fpsDen == 0 || fpsNum == 0) {
            fpsNum = 30;
            fpsDen = 1;
        }
        const double fps = static_cast<double>(fpsNum) / static_cast<double>(fpsDen);
        if (fps < 10.0) {
            continue;
        }

        NativeFormatEntry entry{};
        entry.candidate.width = w;
        entry.candidate.height = h;
        entry.candidate.fps = fps;
        entry.candidate.mediaSubtype = sub.Data1;
        entry.candidate.formatPreference = FormatPreferenceForSubtype(sub);
        entry.mediaType = mt;
        entry.fpsNum = fpsNum;
        entry.fpsDen = fpsDen;
        entries.push_back(std::move(entry));
    }
    return entries;
}

const NativeFormatEntry* FindEntryForSelection(
    const std::vector<NativeFormatEntry>& entries,
    const CameraFormatCandidate& selected)
{
    for (const auto& entry : entries) {
        if (entry.candidate.width == selected.width &&
            entry.candidate.height == selected.height &&
            entry.candidate.mediaSubtype == selected.mediaSubtype &&
            std::fabs(entry.candidate.fps - selected.fps) < 0.05) {
            return &entry;
        }
    }
    return nullptr;
}

bool QueryCurrentVideoLayout(IMFSourceReader* reader, uint32_t& outW, uint32_t& outH, int32_t& outStride) {
    ComPtr<IMFMediaType> cur;
    if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) || !cur) {
        return false;
    }
    UINT32 w = 0, h = 0;
    if (FAILED(MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w == 0 || h == 0) {
        return false;
    }
    UINT32 rawStride = 0;
    LONG stride = static_cast<LONG>(w * 4);
    if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
        stride = static_cast<LONG>(rawStride);
    } else {
        GUID sub{};
        if (SUCCEEDED(cur->GetGUID(MF_MT_SUBTYPE, &sub))) {
            LONG calcStride = 0;
            if (SUCCEEDED(MFGetStrideForBitmapInfoHeader(sub.Data1, w, &calcStride)) && calcStride != 0) {
                stride = calcStride;
            }
        }
    }
    outW = w;
    outH = h;
    outStride = static_cast<int32_t>(stride);
    return true;
}

void CopyRgb32ToTopDownBgra(
    const uint8_t* srcBase,
    int32_t srcStride,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& dst)
{
    const size_t rowBytes = static_cast<size_t>(width) * 4u;
    dst.resize(rowBytes * static_cast<size_t>(height));

    const bool bottomUp = (srcStride < 0);
    const ptrdiff_t absStride = bottomUp ? -static_cast<ptrdiff_t>(srcStride) : static_cast<ptrdiff_t>(srcStride);

    for (uint32_t y = 0; y < height; ++y) {
        const uint32_t srcRowIdx = bottomUp ? (height - 1u - y) : y;
        const uint8_t* srcRow = srcBase + static_cast<size_t>(srcRowIdx) * static_cast<size_t>(absStride);
        uint8_t* dstRow = dst.data() + static_cast<size_t>(y) * rowBytes;
        std::memcpy(dstRow, srcRow, rowBytes);
        for (size_t px = 3; px < rowBytes; px += 4) {
            dstRow[px] = 0xFF;
        }
    }
}

struct SharedCaptureState {
    std::mutex readerMutex;
    ComPtr<IMFSourceReader> reader;

    std::atomic<bool> running{false};
    std::atomic<bool> active{false};
    std::atomic<uint32_t> width{0};
    std::atomic<uint32_t> height{0};
    std::atomic<int32_t> defaultStride{0};

    std::atomic<uint64_t> framesCaptured{0};
    std::atomic<uint64_t> framesDropped{0};
    std::atomic<uint64_t> latestSeq{0};
    std::atomic<uint64_t> lastConsumedSeq{0};
    int64_t startQpc100ns = 0;

    mutable std::mutex statusMutex;
    std::string status = "disabled";

    std::mutex startupMutex;
    std::condition_variable startupCv;
    bool startupDecided = false;
    ErrorInfo startupError{};

    std::mutex stopMutex;
    std::condition_variable stopCv;
    bool readInFlight = false;

    std::mutex frameMutex;
    CameraFrameSnapshot latestFrame;
    std::vector<uint8_t> staging;

    void SetStatus(const std::string& s) {
        std::lock_guard<std::mutex> lk(statusMutex);
        status = s;
    }

    void NotifyStartup(const ErrorInfo& err) {
        {
            std::lock_guard<std::mutex> lk(startupMutex);
            if (startupDecided) return;
            startupDecided = true;
            startupError = err;
        }
        startupCv.notify_all();
    }

    void MarkReadIdle() {
        {
            std::lock_guard<std::mutex> lk(stopMutex);
            readInFlight = false;
        }
        stopCv.notify_all();
    }
};

class CameraReaderCallback final : public IMFSourceReaderCallback {
public:
    explicit CameraReaderCallback(std::shared_ptr<SharedCaptureState> state)
        : state_(std::move(state)) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFSourceReaderCallback)) {
            *ppv = static_cast<IMFSourceReaderCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    STDMETHODIMP_(ULONG) Release() override {
        ULONG c = static_cast<ULONG>(refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (c == 0) {
            delete this;
        }
        return c;
    }

    STDMETHODIMP OnReadSample(
        HRESULT hrStatus,
        DWORD /*dwStreamIndex*/,
        DWORD dwStreamFlags,
        LONGLONG /*llTimestamp*/,
        IMFSample* pSample) override
    {
        auto st = state_;
        if (!st || !st->running.load()) {
            if (st) st->MarkReadIdle();
            return S_OK;
        }

        if (FAILED(hrStatus)) {
            const std::string errMsg = FormatCameraErrorChinese(hrStatus, "读取摄像头画面失败");
            st->SetStatus("error: " + errMsg);
            st->active.store(false);
            st->NotifyStartup(ErrorInfo::Make(ErrorCode::CameraUnavailable, errMsg, hrStatus));
            st->MarkReadIdle();
            return S_OK;
        }

        if (dwStreamFlags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            ComPtr<IMFSourceReader> r;
            {
                std::lock_guard<std::mutex> lk(st->readerMutex);
                r = st->reader;
            }
            if (r) {
                uint32_t nw = 0, nh = 0;
                int32_t nstride = 0;
                if (QueryCurrentVideoLayout(r.Get(), nw, nh, nstride)) {
                    st->width.store(nw);
                    st->height.store(nh);
                    st->defaultStride.store(nstride);
                }
            }
        }

        if (dwStreamFlags & MF_SOURCE_READERF_ENDOFSTREAM) {
            st->SetStatus("ended");
            st->active.store(false);
            st->NotifyStartup(ErrorInfo::Make(
                ErrorCode::CameraUnavailable,
                "摄像头视频流意外结束，请检查摄像头状态。"));
            st->MarkReadIdle();
            return S_OK;
        }

        if (dwStreamFlags & MF_SOURCE_READERF_STREAMTICK) {
            st->framesDropped.fetch_add(1);
        } else if (pSample) {
            const uint32_t curW = st->width.load();
            const uint32_t curH = st->height.load();
            const int32_t curStride = st->defaultStride.load();
            if (curW > 0 && curH > 0) {
                bool copied = false;
                ComPtr<IMFMediaBuffer> buf;
                if (SUCCEEDED(pSample->GetBufferByIndex(0, &buf)) && buf) {
                    ComPtr<IMF2DBuffer> buf2d;
                    if (SUCCEEDED(buf.As(&buf2d)) && buf2d) {
                        BYTE* scan0 = nullptr;
                        LONG pitch = 0;
                        if (SUCCEEDED(buf2d->Lock2D(&scan0, &pitch)) && scan0 && pitch != 0) {
                            if (pitch < 0) {
                                const size_t rowBytes = static_cast<size_t>(curW) * 4u;
                                st->staging.resize(rowBytes * static_cast<size_t>(curH));
                                for (uint32_t y = 0; y < curH; ++y) {
                                    const uint8_t* srcRow = scan0 + static_cast<ptrdiff_t>(y) * static_cast<ptrdiff_t>(pitch);
                                    uint8_t* dstRow = st->staging.data() + static_cast<size_t>(y) * rowBytes;
                                    std::memcpy(dstRow, srcRow, rowBytes);
                                    for (size_t px = 3; px < rowBytes; px += 4) {
                                        dstRow[px] = 0xFF;
                                    }
                                }
                            } else {
                                CopyRgb32ToTopDownBgra(scan0, static_cast<int32_t>(pitch), curW, curH, st->staging);
                            }
                            buf2d->Unlock2D();
                            copied = true;
                        }
                    }
                }

                if (!copied) {
                    ComPtr<IMFMediaBuffer> contig;
                    if (SUCCEEDED(pSample->ConvertToContiguousBuffer(&contig)) && contig) {
                        BYTE* data = nullptr;
                        DWORD curLen = 0;
                        if (SUCCEEDED(contig->Lock(&data, nullptr, &curLen)) && data) {
                            const uint32_t absStride = static_cast<uint32_t>(
                                curStride < 0 ? -curStride : (curStride > 0 ? curStride : static_cast<int32_t>(curW * 4)));
                            if (curLen >= static_cast<DWORD>(absStride) * curH) {
                                CopyRgb32ToTopDownBgra(data, curStride, curW, curH, st->staging);
                                copied = true;
                            }
                            contig->Unlock();
                        }
                    }
                }

                if (copied) {
                    const uint64_t prevSeq = st->latestSeq.load();
                    const uint64_t consumed = st->lastConsumedSeq.load();
                    if (prevSeq > 0 && prevSeq > consumed) {
                        st->framesDropped.fetch_add(1);
                    }

                    {
                        std::lock_guard<std::mutex> flk(st->frameMutex);
                        st->latestFrame.width = curW;
                        st->latestFrame.height = curH;
                        st->latestFrame.seq = prevSeq + 1;
                        st->latestFrame.bgra.swap(st->staging);
                    }

                    st->latestSeq.store(prevSeq + 1);
                    st->framesCaptured.fetch_add(1);
                    st->SetStatus("active");
                    st->NotifyStartup(ErrorInfo::Success());
                }
            }
        }

        // Request next frame if still running
        if (!st->running.load()) {
            st->MarkReadIdle();
            return S_OK;
        }

        ComPtr<IMFSourceReader> r;
        {
            std::lock_guard<std::mutex> lk(st->readerMutex);
            r = st->reader;
        }
        if (!r) {
            st->MarkReadIdle();
            return S_OK;
        }

        HRESULT nextHr = r->ReadSample(
            MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, nullptr, nullptr, nullptr);
        if (FAILED(nextHr)) {
            if (st->running.load()) {
                const std::string errMsg = FormatCameraErrorChinese(nextHr, "继续采集摄像头帧失败");
                st->SetStatus("error: " + errMsg);
                st->active.store(false);
                st->NotifyStartup(ErrorInfo::Make(ErrorCode::CameraUnavailable, errMsg, nextHr));
            }
            st->MarkReadIdle();
        }
        return S_OK;
    }

    STDMETHODIMP OnFlush(DWORD /*dwStreamIndex*/) override {
        if (state_) {
            state_->MarkReadIdle();
        }
        return S_OK;
    }

    STDMETHODIMP OnEvent(DWORD /*dwStreamIndex*/, IMFMediaEvent* /*pEvent*/) override {
        return S_OK;
    }

private:
    std::atomic<long> refCount_{1};
    std::shared_ptr<SharedCaptureState> state_;
};

} // namespace

struct CameraCapture::Impl {
    bool mfStarted = false;
    bool comInitialized = false;

    ComPtr<IMFMediaSource> mediaSource;
    ComPtr<CameraReaderCallback> callback;
    std::shared_ptr<SharedCaptureState> state;

    std::string deviceId;
    std::string deviceName;
    std::vector<CameraResolutionTier> supportedTiers;
    CameraResolutionTier requestedTier = CameraResolutionTier::P1080;
    CameraResolutionTier actualTier = CameraResolutionTier::P1080;
    bool tierFallback = false;

    void ReleaseComResources() {
        if (state) {
            std::lock_guard<std::mutex> lk(state->readerMutex);
            state->reader.Reset();
        }
        callback.Reset();
        if (mediaSource) {
            mediaSource->Shutdown();
            mediaSource.Reset();
        }
        if (mfStarted) {
            MFShutdown();
            mfStarted = false;
        }
        if (comInitialized) {
            CoUninitialize();
            comInitialized = false;
        }
    }
};

CameraCapture::CameraCapture() : impl_(std::make_unique<Impl>()) {}

CameraCapture::~CameraCapture() {
    Stop();
}

ErrorInfo CameraCapture::Start(const std::string& requestedDeviceId, CameraResolutionTier tier) {
    return StartInternal(requestedDeviceId, tier, false, nullptr);
}

ErrorInfo CameraCapture::QuerySupportedTiers(
    const std::string& requestedDeviceId,
    std::vector<CameraResolutionTier>& outTiers)
{
    outTiers.clear();
    CameraCapture probe;
    std::vector<CameraResolutionTier> tiers;
    ErrorInfo err = probe.StartInternal(requestedDeviceId, CameraResolutionTier::P1080, true, &tiers);
    if (err.Ok()) {
        outTiers = std::move(tiers);
    }
    probe.Stop();
    return err;
}

ErrorInfo CameraCapture::StartInternal(
    const std::string& requestedDeviceId,
    CameraResolutionTier tier,
    bool formatsOnly,
    std::vector<CameraResolutionTier>* outTiers)
{
    Stop();
    impl_->supportedTiers.clear();
    impl_->requestedTier = tier;
    impl_->actualTier = tier;
    impl_->tierFallback = false;

    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    impl_->comInitialized = SUCCEEDED(comHr);

    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        impl_->ReleaseComResources();
        return ErrorInfo::Make(
            ErrorCode::CameraUnavailable,
            FormatCameraErrorChinese(hr, "初始化摄像头媒体框架失败"),
            hr);
    }
    impl_->mfStarted = true;

    ComPtr<IMFAttributes> enumAttrs;
    hr = MFCreateAttributes(&enumAttrs, 1);
    if (SUCCEEDED(hr)) {
        hr = enumAttrs->SetGUID(
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    }
    if (FAILED(hr)) {
        impl_->ReleaseComResources();
        return ErrorInfo::Make(
            ErrorCode::CameraUnavailable,
            FormatCameraErrorChinese(hr, "创建摄像头枚举参数失败"),
            hr);
    }

    IMFActivate** rawDevices = nullptr;
    UINT32 count = 0;
    hr = MFEnumDeviceSources(enumAttrs.Get(), &rawDevices, &count);
    if (FAILED(hr) || !rawDevices || count == 0) {
        if (rawDevices) {
            for (UINT32 i = 0; i < count; ++i) rawDevices[i]->Release();
            CoTaskMemFree(rawDevices);
        }
        impl_->ReleaseComResources();
        return ErrorInfo::Make(
            ErrorCode::CameraUnavailable,
            "未检测到可用的摄像头设备，请检查摄像头连接或系统权限后重试。",
            hr);
    }

    ComPtr<IMFActivate> selectedActivate;
    std::string chosenId;
    std::string chosenName;

    int numericIndex = -1;
    if (!requestedDeviceId.empty()) {
        bool allDigits = true;
        for (char c : requestedDeviceId) {
            if (c < '0' || c > '9') {
                allDigits = false;
                break;
            }
        }
        if (allDigits) {
            try { numericIndex = std::stoi(requestedDeviceId); } catch (...) { numericIndex = -1; }
        }
    }

    for (UINT32 i = 0; i < count; ++i) {
        std::string devId;
        std::string devName;
        WCHAR* sLink = nullptr;
        UINT32 sLen = 0;
        if (SUCCEEDED(rawDevices[i]->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &sLink, &sLen)) && sLink) {
            devId = WideToUtf8(sLink);
            CoTaskMemFree(sLink);
        }
        WCHAR* fName = nullptr;
        UINT32 fLen = 0;
        if (SUCCEEDED(rawDevices[i]->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &fName, &fLen)) && fName) {
            devName = WideToUtf8(fName);
            CoTaskMemFree(fName);
        }
        if (devName.empty()) {
            devName = "Camera " + std::to_string(i + 1);
        }

        bool match = false;
        if (requestedDeviceId.empty() && i == 0) {
            match = true;
        } else if (numericIndex >= 0 && static_cast<UINT32>(numericIndex) == i) {
            match = true;
        } else if (!requestedDeviceId.empty() && devId == requestedDeviceId) {
            match = true;
        }

        if (match && !selectedActivate) {
            selectedActivate = rawDevices[i];
            chosenId = devId;
            chosenName = devName;
        }
        rawDevices[i]->Release();
    }
    CoTaskMemFree(rawDevices);

    if (!selectedActivate) {
        impl_->ReleaseComResources();
        return ErrorInfo::Make(
            ErrorCode::CameraUnavailable,
            "未找到所选摄像头设备（可能已断开连接），请刷新摄像头列表后重试。");
    }

    hr = selectedActivate->ActivateObject(IID_PPV_ARGS(&impl_->mediaSource));
    if (FAILED(hr) || !impl_->mediaSource) {
        impl_->ReleaseComResources();
        return ErrorInfo::Make(
            ErrorCode::CameraUnavailable,
            FormatCameraErrorChinese(hr, "激活摄像头设备失败"),
            hr);
    }

    impl_->state = std::make_shared<SharedCaptureState>();
    impl_->callback.Attach(new CameraReaderCallback(impl_->state));

    ComPtr<IMFAttributes> readerAttrs;
    MFCreateAttributes(&readerAttrs, 3);
    readerAttrs->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, impl_->callback.Get());
    readerAttrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    readerAttrs->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE);

    ComPtr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromMediaSource(
        impl_->mediaSource.Get(),
        readerAttrs.Get(),
        &reader);
    if (FAILED(hr) || !reader) {
        impl_->ReleaseComResources();
        return ErrorInfo::Make(
            ErrorCode::CameraUnavailable,
            FormatCameraErrorChinese(hr, "初始化摄像头采集流失败"),
            hr);
    }

    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    if (FAILED(hr)) {
        reader.Reset();
        impl_->ReleaseComResources();
        return ErrorInfo::Make(
            ErrorCode::CameraUnavailable,
            FormatCameraErrorChinese(hr, "启用摄像头视频流失败"),
            hr);
    }

    const std::vector<NativeFormatEntry> entries = EnumerateNativeCameraFormats(reader.Get());
    std::vector<CameraFormatCandidate> candidates;
    candidates.reserve(entries.size());
    for (const auto& entry : entries) {
        candidates.push_back(entry.candidate);
    }
    impl_->supportedTiers = ListSupportedCameraTiers(candidates);

    if (formatsOnly) {
        if (outTiers) {
            *outTiers = impl_->supportedTiers;
        }
        reader.Reset();
        impl_->ReleaseComResources();
        return ErrorInfo::Success();
    }

    const CameraFormatSelection selection =
        SelectCameraFormatForTier(candidates, tier, 30.0);
    const NativeFormatEntry* chosenEntry = nullptr;
    if (selection.found) {
        chosenEntry = FindEntryForSelection(entries, selection.format);
        if (!chosenEntry && !entries.empty()) {
            chosenEntry = &entries.front();
        }
    }
    impl_->requestedTier = tier;
    impl_->actualTier = selection.found ? selection.actualTier : tier;
    impl_->tierFallback = selection.found ? selection.usedFallback : true;

    if (chosenEntry && chosenEntry->mediaType) {
        reader->SetCurrentMediaType(
            MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, chosenEntry->mediaType.Get());
    }

    ComPtr<IMFMediaType> rgbType;
    MFCreateMediaType(&rgbType);
    rgbType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    rgbType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (chosenEntry) {
        MFSetAttributeSize(rgbType.Get(), MF_MT_FRAME_SIZE,
            chosenEntry->candidate.width, chosenEntry->candidate.height);
        MFSetAttributeRatio(rgbType.Get(), MF_MT_FRAME_RATE, chosenEntry->fpsNum, chosenEntry->fpsDen);
    }

    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, rgbType.Get());
    if (FAILED(hr)) {
        ComPtr<IMFMediaType> fallbackRgb;
        MFCreateMediaType(&fallbackRgb);
        fallbackRgb->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        fallbackRgb->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, fallbackRgb.Get());
    }
    if (FAILED(hr)) {
        reader.Reset();
        impl_->ReleaseComResources();
        return ErrorInfo::Make(
            ErrorCode::CameraUnavailable,
            FormatCameraErrorChinese(hr, "无法协商摄像头视频格式（RGB32）"),
            hr);
    }

    uint32_t w = 0, h = 0;
    int32_t stride = 0;
    if (!QueryCurrentVideoLayout(reader.Get(), w, h, stride)) {
        reader.Reset();
        impl_->ReleaseComResources();
        return ErrorInfo::Make(
            ErrorCode::CameraUnavailable,
            "无法读取摄像头输出画面分辨率。");
    }

    impl_->deviceId = chosenId;
    impl_->deviceName = chosenName;
    if (selection.found) {
        impl_->actualTier = TierForResolution(w, h);
        impl_->tierFallback = (impl_->actualTier != tier) ||
                              !IsExactTierResolution(tier, w, h);
    } else {
        impl_->actualTier = TierForResolution(w, h);
        impl_->tierFallback = true;
    }
    impl_->state->width.store(w);
    impl_->state->height.store(h);
    impl_->state->defaultStride.store(stride);
    impl_->state->startQpc100ns = NowQpc100ns();
    impl_->state->SetStatus("starting");
    impl_->state->running.store(true);
    impl_->state->active.store(true);
    {
        std::lock_guard<std::mutex> lk(impl_->state->readerMutex);
        impl_->state->reader = reader;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->state->stopMutex);
        impl_->state->readInFlight = true;
    }

    hr = reader->ReadSample(
        MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, nullptr, nullptr, nullptr);
    if (FAILED(hr)) {
        impl_->state->MarkReadIdle();
        Stop();
        return ErrorInfo::Make(
            ErrorCode::CameraUnavailable,
            FormatCameraErrorChinese(hr, "启动摄像头采集失败"),
            hr);
    }

    // Wait briefly for first frame or immediate startup failure (permission denied / device busy)
    {
        std::unique_lock<std::mutex> lk(impl_->state->startupMutex);
        impl_->state->startupCv.wait_for(lk, std::chrono::milliseconds(2500), [&]() {
            return impl_->state->startupDecided;
        });
        if (impl_->state->startupDecided && !impl_->state->startupError.Ok()) {
            ErrorInfo err = impl_->state->startupError;
            lk.unlock();
            Stop();
            return err;
        }
    }

    if (!impl_->state->active.load()) {
        Stop();
        return ErrorInfo::Make(
            ErrorCode::CameraUnavailable,
            "摄像头启动失败，请检查设备连接和系统隐私权限。");
    }

    impl_->state->SetStatus("active");
    return ErrorInfo::Success();
}

void CameraCapture::Stop() {
    if (impl_->state) {
        impl_->state->running.store(false);
        impl_->state->active.store(false);

        // Wait briefly for any single in-flight async OnReadSample callback to observe running==false
        {
            std::unique_lock<std::mutex> lk(impl_->state->stopMutex);
            bool idle = impl_->state->stopCv.wait_for(lk, std::chrono::milliseconds(400), [&]() {
                return !impl_->state->readInFlight;
            });
            if (!idle) {
                ComPtr<IMFSourceReader> r;
                {
                    std::lock_guard<std::mutex> rlk(impl_->state->readerMutex);
                    r = impl_->state->reader;
                }
                if (r) {
                    lk.unlock();
                    r->Flush(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
                    lk.lock();
                    impl_->state->stopCv.wait_for(lk, std::chrono::milliseconds(400), [&]() {
                        return !impl_->state->readInFlight;
                    });
                }
            }
        }
        impl_->state->SetStatus("stopped");
    }

    impl_->ReleaseComResources();
}

bool CameraCapture::IsActive() const noexcept {
    return impl_->state && impl_->state->active.load();
}

uint64_t CameraCapture::LatestFrameSeq() const noexcept {
    return impl_->state ? impl_->state->latestSeq.load() : 0;
}

bool CameraCapture::CopyLatestFrameIfNewer(uint64_t lastSeq, CameraFrameSnapshot& out) {
    if (!impl_->state || impl_->state->latestSeq.load() <= lastSeq) {
        return false;
    }
    std::lock_guard<std::mutex> lk(impl_->state->frameMutex);
    if (impl_->state->latestFrame.seq <= lastSeq || impl_->state->latestFrame.bgra.empty()) {
        return false;
    }
    out = impl_->state->latestFrame;
    impl_->state->lastConsumedSeq.store(impl_->state->latestFrame.seq);
    return true;
}

CameraCaptureStats CameraCapture::GetStats() const {
    CameraCaptureStats s{};
    s.deviceId = impl_->deviceId;
    s.deviceName = impl_->deviceName;
    if (!impl_->state) {
        s.status = "disabled";
        return s;
    }
    s.active = impl_->state->active.load();
    {
        std::lock_guard<std::mutex> lk(impl_->state->statusMutex);
        s.status = impl_->state->status;
    }
    s.width = impl_->state->width.load();
    s.height = impl_->state->height.load();
    s.framesCaptured = impl_->state->framesCaptured.load();
    s.framesDropped = impl_->state->framesDropped.load();
    s.requestedTier = impl_->requestedTier;
    s.actualTier = impl_->actualTier;
    s.tierFallback = impl_->tierFallback;

    if (impl_->state->startQpc100ns > 0 && s.framesCaptured > 0) {
        const double elapsedSec = static_cast<double>(NowQpc100ns() - impl_->state->startQpc100ns) / 1e7;
        if (elapsedSec > 0.05) {
            s.actualFps = static_cast<double>(s.framesCaptured) / elapsedSec;
        }
    }
    return s;
}

std::vector<CameraResolutionTier> CameraCapture::GetSupportedTiers() const {
    return impl_->supportedTiers;
}

} // namespace mortalsc
