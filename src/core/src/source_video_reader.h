#pragma once

// Private core header: the per-source NV12 video decoder shared by the v0.8
// multi-clip timeline export (timeline_export.cpp) and the interactive editor
// preview (timeline_preview.cpp). Both paths must apply the exact same "floor"
// frame selection rule (the frame shown at source time t is the decoded frame
// with the greatest timestamp <= t) so what the monitor shows is what the MP4
// gets. Extracted verbatim from timeline_export.cpp.
// Not part of the public mortalsc API; include after export_shared.h /
// nv12_normalize.h.

#include "mortalsc/edit_timeline.h"

#include "nv12_normalize.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mortalsc {
namespace export_detail {

// Forward source gaps longer than this are handled by seeking instead of
// decoding every frame in between.
inline constexpr int64_t kVideoSeekGapThreshold100ns = 2 * kHnsPerSecond;

struct SourceVideoReader {
    std::string sourceId;
    std::filesystem::path path;
    const std::atomic<bool>* cancelFlag = nullptr;
    ComPtr<IMFSourceReader> reader;
    uint32_t codedW = 0;
    uint32_t codedH = 0;
    LONG stride = 0;
    uint32_t cropX = 0;
    uint32_t cropY = 0;
    uint32_t frameW = 0; // even-aligned visible size of the tight NV12 frames
    uint32_t frameH = 0;
    int64_t nominalFrameDur100ns = kHnsPerSecond / 30;
    bool readerNeedsSeek = true;
    bool readerAtEos = false;
    bool haveCurrent = false;
    int64_t currentTs = 0;
    std::vector<uint8_t> currentNv12;
    // Incremented whenever currentNv12 receives another frame. The buffer is
    // updated in place (FrameAt returns the same address every time), so
    // consumers that cache a conversion of it key on this serial, not the pointer.
    uint64_t currentSerial = 0;
    bool haveNext = false;
    int64_t nextTs = 0;
    std::vector<uint8_t> nextNv12;
    uint64_t framesDecoded = 0;
    uint64_t seeks = 0;
    std::string lastError;

    ErrorInfo Open() {
        ComPtr<IMFAttributes> attrs;
        MFCreateAttributes(&attrs, 1);
        // Identical reader attributes to the v0.7 export decode path (software NV12).
        attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        HRESULT hr = MFCreateSourceReaderFromURL(path.wstring().c_str(), attrs.Get(), &reader);
        if (FAILED(hr) || !reader) {
            return ErrorInfo::Make(
                ErrorCode::MediaFoundationError,
                "无法打开源视频：" + PathToUtf8(path) + "：" + FormatHResult(hr),
                hr);
        }
        ComPtr<IMFMediaType> nativeType;
        hr = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nativeType);
        if (FAILED(hr) || !nativeType) {
            return ErrorInfo::Make(ErrorCode::RuntimeError, "源视频缺少可解码视频流：" + PathToUtf8(path));
        }
        MFGetAttributeSize(nativeType.Get(), MF_MT_FRAME_SIZE, &frameW, &frameH);
        MFVideoArea natArea{};
        UINT32 natAreaSize = 0;
        if (SUCCEEDED(nativeType->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&natArea), sizeof(natArea), &natAreaSize)) &&
            natAreaSize == sizeof(natArea) && natArea.Area.cx >= 2 && natArea.Area.cy >= 2) {
            cropX = static_cast<UINT32>(std::max<INT32>(0, natArea.OffsetX.value)) & ~1u;
            cropY = static_cast<UINT32>(std::max<INT32>(0, natArea.OffsetY.value)) & ~1u;
            frameW = static_cast<UINT32>(natArea.Area.cx);
            frameH = static_cast<UINT32>(natArea.Area.cy);
        }
        UINT32 fpsNum = 0, fpsDen = 1;
        if (SUCCEEDED(MFGetAttributeRatio(nativeType.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) &&
            fpsNum > 0 && fpsDen > 0) {
            nominalFrameDur100ns = static_cast<int64_t>(
                static_cast<double>(kHnsPerSecond) * fpsDen / fpsNum);
        }
        nativeType.Reset();

        reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        ComPtr<IMFMediaType> reqType;
        MFCreateMediaType(&reqType);
        reqType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        reqType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, reqType.Get());
        if (FAILED(hr)) {
            return ErrorInfo::Make(
                ErrorCode::MediaFoundationError,
                "无法将源视频解码为 NV12：" + PathToUtf8(path) + "：" + FormatHResult(hr),
                hr);
        }
        InspectCurrentType();
        const Dimensions aligned = AlignEvenDimensions(frameW, frameH);
        frameW = aligned.width;
        frameH = aligned.height;
        if (frameW < 2 || frameH < 2) {
            return ErrorInfo::Make(ErrorCode::RuntimeError, "源视频分辨率无效：" + PathToUtf8(path));
        }
        return ErrorInfo::Success();
    }

    void InspectCurrentType() {
        ComPtr<IMFMediaType> cur;
        if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) && cur) {
            InspectMfVideoType(cur.Get(), codedW, codedH, stride, cropX, cropY, frameW, frameH);
        }
    }

    bool DecodeSample(IMFSample* sample, std::vector<uint8_t>& outNv12) {
        if (!sample) return false;
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return false;
        BYTE* data = nullptr;
        DWORD len = 0;
        if (FAILED(buf->Lock(&data, nullptr, &len)) || !data) return false;
        const size_t total = static_cast<size_t>(frameW) * frameH * 3u / 2u;
        outNv12.resize(total);
        const bool ok = NormalizeNv12Buffer(
            data, static_cast<size_t>(len), frameW, frameH, codedW, codedH, stride, cropX, cropY,
            outNv12.data(), total);
        buf->Unlock();
        return ok;
    }

    void Seek(int64_t srcTime100ns) {
        PROPVARIANT pos;
        PropVariantInit(&pos);
        pos.vt = VT_I8;
        pos.hVal.QuadPart = std::max<int64_t>(0, srcTime100ns);
        reader->SetCurrentPosition(GUID_NULL, pos);
        PropVariantClear(&pos);
        readerAtEos = false;
        haveCurrent = false;
        haveNext = false;
        readerNeedsSeek = false;
        ++seeks;
    }

    // Returns the tight NV12 frame (frameW*frameH*3/2) displayed at
    // srcTime100ns: the decoded frame with the greatest timestamp <= srcTime.
    // Returns nullptr on decoder failure (lastError set) or when the source
    // never produced a frame. At the end of the source the last frame is held.
    const std::vector<uint8_t>* FrameAt(int64_t srcTime100ns) {
        if (!reader) {
            lastError = "源视频尚未打开。";
            return nullptr;
        }
        // A position inside the last frame's display interval but past the
        // end time of the last sample (the manifest / container duration of a
        // recording is longer than its last encoded frame) seeks to EOS
        // without a frame. That is not a decode failure: the last frame is
        // held exactly as the sequential path holds it. Recovery seeks: two
        // seconds back, then the start of the file.
        int backoff = 0;
        for (;;) {
            if (readerNeedsSeek || (haveCurrent && srcTime100ns < currentTs) ||
                (haveNext && haveCurrent && srcTime100ns - nextTs > kVideoSeekGapThreshold100ns)) {
                Seek(srcTime100ns);
            }
            if (haveNext && haveCurrent && nextTs <= srcTime100ns) {
                currentNv12.swap(nextNv12);
                ++currentSerial;
                currentTs = nextTs;
                haveNext = false;
            }
            std::vector<uint8_t> decoded;
            while (!(haveNext && nextTs > srcTime100ns)) {
                if (readerAtEos) break;
                if (cancelFlag && cancelFlag->load()) {
                    lastError = "cancelled";
                    return nullptr;
                }
                DWORD streamIdx = 0;
                DWORD flags = 0;
                LONGLONG ts = 0;
                ComPtr<IMFSample> sample;
                const HRESULT hr = reader->ReadSample(
                    MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &streamIdx, &flags, &ts, &sample);
                if (FAILED(hr)) {
                    readerNeedsSeek = true;
                    lastError = "读取源视频帧失败：" + FormatHResult(hr);
                    return nullptr;
                }
                if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                    InspectCurrentType();
                }
                if (flags & MF_SOURCE_READERF_ERROR) {
                    readerNeedsSeek = true;
                    lastError = "源视频解码器报告错误：" + PathToUtf8(path);
                    return nullptr;
                }
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                    readerAtEos = true;
                    break;
                }
                if (!sample) continue;
                if (!DecodeSample(sample.Get(), decoded)) {
                    readerNeedsSeek = true;
                    lastError = "解码帧缓冲布局无效：" + PathToUtf8(path);
                    return nullptr;
                }
                ++framesDecoded;
                if (!haveCurrent) {
                    if (ts > srcTime100ns) {
                        nextNv12 = std::move(decoded);
                        nextTs = ts;
                        haveNext = true;
                    } else {
                        currentNv12 = std::move(decoded);
                        ++currentSerial;
                        currentTs = ts;
                        haveCurrent = true;
                    }
                } else if (ts <= srcTime100ns) {
                    currentNv12 = std::move(decoded);
                    ++currentSerial;
                    currentTs = ts;
                } else {
                    nextNv12 = std::move(decoded);
                    nextTs = ts;
                    haveNext = true;
                }
            }
            if (!haveCurrent && haveNext) {
                // Requested time lies before the first frame: show the first frame.
                currentNv12.swap(nextNv12);
                ++currentSerial;
                currentTs = nextTs;
                haveCurrent = true;
                haveNext = false;
            }
            if (haveCurrent) {
                lastError.clear();
                return &currentNv12;
            }
            if (!readerAtEos || readerNeedsSeek || srcTime100ns <= 0 || backoff >= 2) {
                lastError = "源视频未解码出任何视频帧：" + PathToUtf8(path);
                return nullptr;
            }
            // Two-step backoff: two seconds back (covers any gap shorter than
            // that in one pass), then the start of the file; never the same
            // position twice.
            if (backoff == 0 && srcTime100ns > kVideoSeekGapThreshold100ns) {
                Seek(srcTime100ns - kVideoSeekGapThreshold100ns);
                backoff = 1;
            } else {
                Seek(0);
                backoff = 2;
            }
        }
    }
};

} // namespace export_detail
} // namespace mortalsc
