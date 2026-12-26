#include "mortalsc/clip_exporter.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/config.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

constexpr int64_t kHnsPerSecond = 10'000'000LL;
constexpr uint32_t kOutAudioSampleRate = 48000;
constexpr uint32_t kOutAudioChannels = 2;
constexpr uint32_t kOutAudioBitsPerSample = 16;
constexpr uint32_t kOutAudioBlockAlign = kOutAudioChannels * (kOutAudioBitsPerSample / 8);

std::string GuidToCodecLabel(const GUID& g) {
    if (g == MFVideoFormat_H264) return "H.264 (AVC)";
    if (g == MFVideoFormat_HEVC) return "HEVC (H.265)";
    if (g == MFVideoFormat_NV12) return "NV12";
    if (g == MFVideoFormat_RGB32) return "RGB32";
    if (g == MFAudioFormat_AAC) return "AAC";
    if (g == MFAudioFormat_PCM) return "PCM";
    if (g == MFAudioFormat_Float) return "PCM Float";
    wchar_t buf[64]{};
    StringFromGUID2(g, buf, 64);
    return WideToUtf8(buf);
}

struct DecodedAudioFormat {
    uint32_t sampleRate = kOutAudioSampleRate;
    uint32_t channels = kOutAudioChannels;
    uint32_t bitsPerSample = kOutAudioBitsPerSample;
    bool isFloat = false;

    bool IsValid() const noexcept {
        if (sampleRate < 8000u || sampleRate > 384000u) return false;
        if (channels < 1u || channels > 8u) return false;
        if (isFloat) return bitsPerSample == 32u;
        return bitsPerSample == 8u || bitsPerSample == 16u || bitsPerSample == 24u || bitsPerSample == 32u;
    }

    bool NeedsConversion() const noexcept {
        return !(sampleRate == kOutAudioSampleRate &&
                 channels == kOutAudioChannels &&
                 bitsPerSample == kOutAudioBitsPerSample &&
                 !isFloat);
    }

    uint32_t BlockAlign() const noexcept {
        return channels * (bitsPerSample / 8u);
    }
};

bool InspectAudioMediaType(IMFMediaType* mt, DecodedAudioFormat& outFmt) {
    if (!mt) return false;
    GUID sub{};
    if (FAILED(mt->GetGUID(MF_MT_SUBTYPE, &sub))) return false;
    if (sub == MFAudioFormat_Float) {
        outFmt.isFloat = true;
    } else if (sub == MFAudioFormat_PCM) {
        outFmt.isFloat = false;
    } else {
        return false;
    }

    UINT32 sr = 0, ch = 0, bps = 0;
    if (FAILED(mt->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr)) ||
        FAILED(mt->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch)) ||
        FAILED(mt->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bps))) {
        return false;
    }
    outFmt.sampleRate = sr;
    outFmt.channels = ch;
    outFmt.bitsPerSample = bps;
    return outFmt.IsValid();
}

inline float ReadNormalizedSample(const uint8_t* ptr, uint32_t bitsPerSample, bool isFloat) noexcept {
    if (isFloat && bitsPerSample == 32u) {
        float v = 0.0f;
        std::memcpy(&v, ptr, sizeof(float));
        return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
    }
    if (bitsPerSample == 16u) {
        int16_t v = 0;
        std::memcpy(&v, ptr, sizeof(int16_t));
        return std::clamp(static_cast<float>(v) / 32768.0f, -1.0f, 1.0f);
    }
    if (bitsPerSample == 32u) {
        int32_t v = 0;
        std::memcpy(&v, ptr, sizeof(int32_t));
        return std::clamp(static_cast<float>(static_cast<double>(v) / 2147483648.0), -1.0f, 1.0f);
    }
    if (bitsPerSample == 24u) {
        int32_t v = static_cast<int32_t>(ptr[0]) |
                    (static_cast<int32_t>(ptr[1]) << 8) |
                    (static_cast<int32_t>(ptr[2]) << 16);
        if (v & 0x800000) {
            v |= ~0xFFFFFF;
        }
        return std::clamp(static_cast<float>(v) / 8388608.0f, -1.0f, 1.0f);
    }
    if (bitsPerSample == 8u) {
        const int32_t centered = static_cast<int32_t>(ptr[0]) - 128;
        return std::clamp(static_cast<float>(centered) / 128.0f, -1.0f, 1.0f);
    }
    return 0.0f;
}

inline void DownmixFrameToStereo(
    const uint8_t* framePtr,
    uint32_t channels,
    uint32_t bytesPerSample,
    uint32_t bitsPerSample,
    bool isFloat,
    float& outL,
    float& outR) noexcept
{
    auto chAt = [&](uint32_t c) noexcept -> float {
        return ReadNormalizedSample(framePtr + static_cast<size_t>(c) * bytesPerSample, bitsPerSample, isFloat);
    };

    if (channels == 1u) {
        const float mono = chAt(0);
        outL = mono;
        outR = mono;
        return;
    }
    if (channels == 2u) {
        outL = chAt(0);
        outR = chAt(1);
        return;
    }

    float l = chAt(0);
    float r = chAt(1);
    if (channels >= 6u) {
        // Standard 5.1+ layout: FL, FR, FC, LFE, BL, BR (+ optional SL, SR)
        const float fc = chAt(2);
        const float bl = chAt(4);
        const float br = chAt(5);
        l += 0.70710678f * fc + 0.5f * bl;
        r += 0.70710678f * fc + 0.5f * br;
        if (channels >= 8u) {
            l += 0.5f * chAt(6);
            r += 0.5f * chAt(7);
        }
    } else if (channels == 3u) {
        const float fc = chAt(2);
        l += 0.70710678f * fc;
        r += 0.70710678f * fc;
    } else if (channels == 4u) {
        l += 0.5f * chAt(2);
        r += 0.5f * chAt(3);
    } else {
        // 5-channel layout: FL, FR, FC, BL, BR
        const float fc = chAt(2);
        l += 0.70710678f * fc + 0.5f * chAt(3);
        r += 0.70710678f * fc + 0.5f * chAt(4);
    }
    outL = std::clamp(l, -1.0f, 1.0f);
    outR = std::clamp(r, -1.0f, 1.0f);
}

inline int16_t FloatToInt16Pcm(float v) noexcept {
    const float clamped = std::clamp(v, -1.0f, 1.0f);
    if (clamped <= -1.0f) {
        return -32768;
    }
    if (clamped >= 1.0f) {
        return 32767;
    }
    const int32_t scaled = static_cast<int32_t>(std::lround(clamped * 32767.0f));
    return static_cast<int16_t>(std::clamp(scaled, -32768, 32767));
}

struct ScopedComMf {
    bool comInit = false;
    bool mfInit = false;

    ErrorInfo Initialize() {
        HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        comInit = SUCCEEDED(comHr);
        HRESULT hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) {
            if (comInit) {
                CoUninitialize();
                comInit = false;
            }
            return ErrorInfo::Make(
                ErrorCode::MediaFoundationError,
                "Media Foundation 初始化失败：" + FormatHResult(hr),
                hr);
        }
        mfInit = true;
        return ErrorInfo::Success();
    }

    ~ScopedComMf() {
        if (mfInit) {
            MFShutdown();
        }
        if (comInit) {
            CoUninitialize();
        }
    }
};

struct ClipSinkBundle {
    ComPtr<IMFSinkWriter> writer;
    DWORD videoStreamIdx = 0;
    DWORD audioStreamIdx = 0;
    bool hasAudio = false;
    std::string encoderName;
    bool hardwareAccelerated = false;
};

struct VideoStreamSpec {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fpsNum = 30;
    uint32_t fpsDen = 1;
    uint32_t parNum = 1;
    uint32_t parDen = 1;
    uint32_t rotationDegrees = 0;
    uint32_t bitrateMbps = 8;
};

ErrorInfo TryCreateClipSinkWriter(
    const std::wstring& wideOutPath,
    const VideoStreamSpec& vspec,
    bool hasAudio,
    bool enableHardwareTransforms,
    ClipSinkBundle& outBundle)
{
    outBundle = ClipSinkBundle{};

    ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 4);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "创建编码器属性失败：" + FormatHResult(hr), hr);
    }
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, enableHardwareTransforms ? TRUE : FALSE);
    attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);

    hr = MFCreateSinkWriterFromURL(wideOutPath.c_str(), nullptr, attrs.Get(), &outBundle.writer);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "创建输出 MP4 写入器失败：" + FormatHResult(hr), hr);
    }

    // Video output type: H.264 High Profile
    ComPtr<IMFMediaType> videoOutType;
    MFCreateMediaType(&videoOutType);
    videoOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoOutType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    videoOutType->SetUINT32(MF_MT_AVG_BITRATE, vspec.bitrateMbps * 1'000'000u);
    videoOutType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(videoOutType.Get(), MF_MT_FRAME_SIZE, vspec.width, vspec.height);
    MFSetAttributeRatio(videoOutType.Get(), MF_MT_FRAME_RATE, vspec.fpsNum, vspec.fpsDen);
    MFSetAttributeRatio(videoOutType.Get(), MF_MT_PIXEL_ASPECT_RATIO, vspec.parNum, vspec.parDen);
    videoOutType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    videoOutType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    videoOutType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    videoOutType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    videoOutType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    if (vspec.rotationDegrees != 0) {
        videoOutType->SetUINT32(MF_MT_VIDEO_ROTATION, vspec.rotationDegrees);
    }

    hr = outBundle.writer->AddStream(videoOutType.Get(), &outBundle.videoStreamIdx);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::EncoderUnavailable, "添加 H.264 视频输出流失败：" + FormatHResult(hr), hr);
    }

    // Video input type: tightly-packed NV12
    ComPtr<IMFMediaType> videoInType;
    MFCreateMediaType(&videoInType);
    videoInType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoInType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    videoInType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(videoInType.Get(), MF_MT_FRAME_SIZE, vspec.width, vspec.height);
    MFSetAttributeRatio(videoInType.Get(), MF_MT_FRAME_RATE, vspec.fpsNum, vspec.fpsDen);
    MFSetAttributeRatio(videoInType.Get(), MF_MT_PIXEL_ASPECT_RATIO, vspec.parNum, vspec.parDen);
    videoInType->SetUINT32(MF_MT_DEFAULT_STRIDE, vspec.width);
    videoInType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    videoInType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    videoInType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    videoInType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    hr = outBundle.writer->SetInputMediaType(outBundle.videoStreamIdx, videoInType.Get(), nullptr);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::EncoderUnavailable, "配置 NV12 视频输入格式失败：" + FormatHResult(hr), hr);
    }

    if (hasAudio) {
        ComPtr<IMFMediaType> audioOutType;
        MFCreateMediaType(&audioOutType);
        audioOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        audioOutType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        audioOutType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kOutAudioBitsPerSample);
        audioOutType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kOutAudioSampleRate);
        audioOutType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kOutAudioChannels);
        audioOutType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000); // 192 kbps
        audioOutType->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        audioOutType->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);

        hr = outBundle.writer->AddStream(audioOutType.Get(), &outBundle.audioStreamIdx);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::MediaFoundationError, "添加 AAC 音频输出流失败：" + FormatHResult(hr), hr);
        }

        ComPtr<IMFMediaType> audioInType;
        MFCreateMediaType(&audioInType);
        audioInType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        audioInType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        audioInType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kOutAudioBitsPerSample);
        audioInType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kOutAudioSampleRate);
        audioInType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kOutAudioChannels);
        audioInType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kOutAudioBlockAlign);
        audioInType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kOutAudioSampleRate * kOutAudioBlockAlign);

        hr = outBundle.writer->SetInputMediaType(outBundle.audioStreamIdx, audioInType.Get(), nullptr);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::MediaFoundationError, "配置 PCM 音频输入格式失败：" + FormatHResult(hr), hr);
        }
        outBundle.hasAudio = true;
    }

    // Best-effort encoder tuning (VBR + 2-second GOP)
    {
        ComPtr<ICodecAPI> codecApi;
        if (SUCCEEDED(outBundle.writer->GetServiceForStream(outBundle.videoStreamIdx, GUID_NULL, IID_PPV_ARGS(&codecApi)))) {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = eAVEncCommonRateControlMode_UnconstrainedVBR;
            codecApi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
            v.ulVal = vspec.bitrateMbps * 1'000'000u;
            codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            const uint32_t fpsInt = std::max(1u, static_cast<uint32_t>(std::lround(
                static_cast<double>(vspec.fpsNum) / std::max(1u, vspec.fpsDen))));
            v.ulVal = fpsInt * 2u;
            codecApi->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
        }
    }

    // Inspect instantiated video encoder MFT for diagnostics
    {
        ComPtr<IMFTransform> mft;
        if (SUCCEEDED(outBundle.writer->GetServiceForStream(outBundle.videoStreamIdx, GUID_NULL, IID_PPV_ARGS(&mft)))) {
            ComPtr<IMFAttributes> mftAttrs;
            if (SUCCEEDED(mft->GetAttributes(&mftAttrs))) {
                UINT32 d3dAware = 0;
                mftAttrs->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware);
                WCHAR* hwUrl = nullptr;
                UINT32 hwLen = 0;
                const bool hasHwUrl = SUCCEEDED(mftAttrs->GetAllocatedString(MFT_ENUM_HARDWARE_URL_Attribute, &hwUrl, &hwLen)) && hwUrl != nullptr;
                outBundle.hardwareAccelerated = enableHardwareTransforms && (d3dAware != 0 || hasHwUrl);

                WCHAR* friendly = nullptr;
                UINT32 len = 0;
                if (SUCCEEDED(mftAttrs->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendly, &len)) && friendly) {
                    outBundle.encoderName = WideToUtf8(friendly);
                    CoTaskMemFree(friendly);
                } else if (hasHwUrl) {
                    outBundle.encoderName = "Hardware H.264 MFT (" + WideToUtf8(hwUrl) + ")";
                } else {
                    outBundle.encoderName = outBundle.hardwareAccelerated ? "Hardware H.264 MFT" : "Software H.264 MFT";
                }
                if (hwUrl) {
                    CoTaskMemFree(hwUrl);
                }
            }
        }
    }

    hr = outBundle.writer->BeginWriting();
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "启动 MP4 写入会话失败：" + FormatHResult(hr), hr);
    }

    return ErrorInfo::Success();
}

// Copies decoded NV12 sample data into a clean tightly-packed IMFSample so SinkWriter
// never inherits stale SourceReader attributes or non-matching row strides.
HRESULT BuildCleanNv12Sample(
    IMFSample* srcSample,
    uint32_t outW,
    uint32_t outH,
    uint32_t decodedW,
    uint32_t decodedH,
    LONG srcStride,
    int64_t newTs100ns,
    int64_t newDur100ns,
    ComPtr<IMFSample>& outSample)
{
    if (!srcSample || outW < 2 || outH < 2) {
        return E_INVALIDARG;
    }

    ComPtr<IMFMediaBuffer> srcBuf;
    HRESULT hr = srcSample->ConvertToContiguousBuffer(&srcBuf);
    if (FAILED(hr) || !srcBuf) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    BYTE* srcData = nullptr;
    DWORD srcLen = 0;
    hr = srcBuf->Lock(&srcData, nullptr, &srcLen);
    if (FAILED(hr) || !srcData) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    const size_t yPlaneBytes = static_cast<size_t>(outW) * outH;
    const size_t uvPlaneBytes = static_cast<size_t>(outW) * (outH / 2);
    const size_t dstTotalBytes = yPlaneBytes + uvPlaneBytes;

    ComPtr<IMFMediaBuffer> dstBuf;
    hr = MFCreateMemoryBuffer(static_cast<DWORD>(dstTotalBytes), &dstBuf);
    if (FAILED(hr)) {
        srcBuf->Unlock();
        return hr;
    }

    BYTE* dstData = nullptr;
    hr = dstBuf->Lock(&dstData, nullptr, nullptr);
    if (FAILED(hr) || !dstData) {
        srcBuf->Unlock();
        return FAILED(hr) ? hr : E_FAIL;
    }

    const size_t absStride = (srcStride > 0) ? static_cast<size_t>(srcStride) : static_cast<size_t>(decodedW);
    const size_t srcPlaneH = std::max<size_t>(decodedH, outH);
    const size_t requiredSrcBytes = absStride * srcPlaneH + absStride * (outH / 2);

    if (absStride == outW && srcPlaneH == outH && srcLen >= dstTotalBytes) {
        std::memcpy(dstData, srcData, dstTotalBytes);
    } else if (srcLen >= requiredSrcBytes) {
        const size_t copyRow = std::min<size_t>(outW, absStride);
        for (uint32_t y = 0; y < outH; ++y) {
            std::memcpy(dstData + static_cast<size_t>(y) * outW, srcData + static_cast<size_t>(y) * absStride, copyRow);
        }
        const BYTE* srcUv = srcData + absStride * srcPlaneH;
        BYTE* dstUv = dstData + yPlaneBytes;
        for (uint32_t y = 0; y < outH / 2; ++y) {
            std::memcpy(dstUv + static_cast<size_t>(y) * outW, srcUv + static_cast<size_t>(y) * absStride, copyRow);
        }
    } else {
        // Best-effort fallback when SourceReader reports a compact buffer smaller than padded height
        const size_t copyLen = std::min<size_t>(dstTotalBytes, srcLen);
        std::memcpy(dstData, srcData, copyLen);
        if (copyLen < dstTotalBytes) {
            std::memset(dstData + copyLen, 0x80, dstTotalBytes - copyLen);
        }
    }

    dstBuf->Unlock();
    srcBuf->Unlock();
    dstBuf->SetCurrentLength(static_cast<DWORD>(dstTotalBytes));

    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (FAILED(hr)) {
        return hr;
    }
    hr = sample->AddBuffer(dstBuf.Get());
    if (FAILED(hr)) {
        return hr;
    }
    sample->SetSampleTime(newTs100ns);
    if (newDur100ns > 0) {
        sample->SetSampleDuration(newDur100ns);
    }
    outSample = std::move(sample);
    return S_OK;
}

HRESULT BuildCleanPcmSample(
    const BYTE* pcmBytes,
    size_t byteCount,
    int64_t newTs100ns,
    int64_t newDur100ns,
    ComPtr<IMFSample>& outSample)
{
    if (!pcmBytes || byteCount == 0) {
        return E_INVALIDARG;
    }
    ComPtr<IMFMediaBuffer> dstBuf;
    HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(byteCount), &dstBuf);
    if (FAILED(hr)) {
        return hr;
    }
    BYTE* dstData = nullptr;
    hr = dstBuf->Lock(&dstData, nullptr, nullptr);
    if (FAILED(hr) || !dstData) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    std::memcpy(dstData, pcmBytes, byteCount);
    dstBuf->Unlock();
    dstBuf->SetCurrentLength(static_cast<DWORD>(byteCount));

    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (FAILED(hr)) {
        return hr;
    }
    hr = sample->AddBuffer(dstBuf.Get());
    if (FAILED(hr)) {
        return hr;
    }
    sample->SetSampleTime(newTs100ns);
    if (newDur100ns > 0) {
        sample->SetSampleDuration(newDur100ns);
    }
    outSample = std::move(sample);
    return S_OK;
}

} // namespace

ClipRangeValidation ValidateAndNormalizeClipRange(
    double startSeconds,
    double endSeconds,
    double sourceDurationSeconds,
    double minDurationSeconds) noexcept
{
    ClipRangeValidation res{};
    constexpr double kEps = 1e-6;

    if (!std::isfinite(startSeconds) || !std::isfinite(endSeconds)) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "裁剪起止时间必须为有效数值。");
        return res;
    }
    if (!std::isfinite(minDurationSeconds) || minDurationSeconds <= 0.0) {
        minDurationSeconds = kMinClipDurationSeconds;
    }
    if (startSeconds < -kEps) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "入点时间不能小于 0 秒。");
        return res;
    }
    const double normStart = std::max(0.0, startSeconds);

    if (sourceDurationSeconds >= 0.0) {
        if (!std::isfinite(sourceDurationSeconds) || sourceDurationSeconds <= 0.0) {
            res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "源视频时长无效，无法裁剪。");
            return res;
        }
        if (normStart >= sourceDurationSeconds - kEps) {
            res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "入点时间已超出源视频总时长。");
            return res;
        }
    }

    if (endSeconds <= normStart + kEps) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "出点时间必须大于入点时间。");
        return res;
    }

    double normEnd = endSeconds;
    if (sourceDurationSeconds > 0.0 && normEnd > sourceDurationSeconds) {
        normEnd = sourceDurationSeconds;
        res.endClampedToSource = true;
    }

    const double dur = normEnd - normStart;
    if (dur + kEps < minDurationSeconds) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "片段时长过短，至少需要 %.1f 秒。", minDurationSeconds);
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, buf);
        return res;
    }

    res.valid = true;
    res.startSeconds = normStart;
    res.endSeconds = normEnd;
    res.durationSeconds = dur;
    res.error = ErrorInfo::Success();
    return res;
}

std::string SanitizeFilenameStem(const std::string& rawStemUtf8) {
    std::string out;
    out.reserve(rawStemUtf8.size());
    for (unsigned char c : rawStemUtf8) {
        if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '\"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
        out.pop_back();
    }
    while (!out.empty() && out.front() == ' ') {
        out.erase(out.begin());
    }
    if (out.empty()) {
        return "MortalSC";
    }
    return out;
}

std::string FormatClipTimeCompact(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.0) {
        seconds = 0.0;
    }
    const int64_t totalSec = static_cast<int64_t>(std::floor(seconds + 1e-6));
    const int64_t hrs = totalSec / 3600;
    const int64_t mins = (totalSec % 3600) / 60;
    const int64_t secs = totalSec % 60;
    char buf[32];
    if (hrs > 0) {
        std::snprintf(buf, sizeof(buf), "%02lld%02lld%02lld",
            static_cast<long long>(hrs), static_cast<long long>(mins), static_cast<long long>(secs));
    } else {
        std::snprintf(buf, sizeof(buf), "%02lld%02lld",
            static_cast<long long>(mins), static_cast<long long>(secs));
    }
    return std::string(buf);
}

std::string FormatClipTimestampDisplay(double seconds, bool includeTenths) {
    if (!std::isfinite(seconds) || seconds < 0.0) {
        seconds = 0.0;
    }
    char buf[48];
    if (includeTenths) {
        const int64_t totalTenths = static_cast<int64_t>(std::llround(seconds * 10.0));
        const int64_t tenths = totalTenths % 10;
        const int64_t totalSec = totalTenths / 10;
        const int64_t hrs = totalSec / 3600;
        const int64_t mins = (totalSec % 3600) / 60;
        const int64_t secs = totalSec % 60;
        if (hrs > 0) {
            std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld.%lld",
                static_cast<long long>(hrs), static_cast<long long>(mins),
                static_cast<long long>(secs), static_cast<long long>(tenths));
        } else {
            std::snprintf(buf, sizeof(buf), "%02lld:%02lld.%lld",
                static_cast<long long>(mins), static_cast<long long>(secs), static_cast<long long>(tenths));
        }
    } else {
        const int64_t totalSec = static_cast<int64_t>(std::floor(seconds + 0.05));
        const int64_t hrs = totalSec / 3600;
        const int64_t mins = (totalSec % 3600) / 60;
        const int64_t secs = totalSec % 60;
        if (hrs > 0) {
            std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld",
                static_cast<long long>(hrs), static_cast<long long>(mins), static_cast<long long>(secs));
        } else {
            std::snprintf(buf, sizeof(buf), "%02lld:%02lld",
                static_cast<long long>(mins), static_cast<long long>(secs));
        }
    }
    return std::string(buf);
}

std::string BuildClipOutputFilename(
    const std::string& sourceFilePathUtf8,
    double startSeconds,
    double endSeconds)
{
    const std::filesystem::path srcPath = PathFromUtf8(sourceFilePathUtf8);
    const std::string stem = SanitizeFilenameStem(PathToUtf8(srcPath.stem()));
    const std::string startTag = FormatClipTimeCompact(startSeconds);
    const std::string endTag = FormatClipTimeCompact(endSeconds);
    return stem + "_clip_" + startTag + "-" + endTag + ".mp4";
}

std::string BuildUniqueClipOutputPath(
    const std::string& sourceFilePathUtf8,
    const std::string& exportDirUtf8,
    double startSeconds,
    double endSeconds)
{
    const std::filesystem::path dirPath = exportDirUtf8.empty()
        ? PathFromUtf8(GetDefaultVideosDirUtf8())
        : PathFromUtf8(exportDirUtf8);

    const std::string baseName = BuildClipOutputFilename(sourceFilePathUtf8, startSeconds, endSeconds);
    std::filesystem::path candidate = dirPath / PathFromUtf8(baseName);
    std::error_code ec;
    if (!std::filesystem::exists(candidate, ec)) {
        return PathToUtf8(candidate);
    }

    const std::wstring stem = candidate.stem().wstring();
    const std::wstring ext = candidate.extension().wstring();
    for (int suffix = 2; suffix <= 9999; ++suffix) {
        std::filesystem::path nextCandidate = dirPath / (stem + L"_" + std::to_wstring(suffix) + ext);
        if (!std::filesystem::exists(nextCandidate, ec)) {
            return PathToUtf8(nextCandidate);
        }
    }
    return PathToUtf8(candidate);
}

double ComputeClipExportProgress(
    int64_t currentTimestamp100ns,
    int64_t start100ns,
    int64_t end100ns) noexcept
{
    if (end100ns <= start100ns) {
        return 0.0;
    }
    if (currentTimestamp100ns <= start100ns) {
        return 0.0;
    }
    const double ratio = static_cast<double>(currentTimestamp100ns - start100ns) /
                         static_cast<double>(end100ns - start100ns);
    return std::clamp(ratio * 0.99, 0.0, 0.99);
}

uint32_t ResolveOutputVideoRotation(
    uint32_t nativeRotationDegrees,
    uint32_t nativeWidth,
    uint32_t nativeHeight,
    uint32_t decodedWidth,
    uint32_t decodedHeight,
    bool hasCurrentRotationAttr,
    uint32_t currentRotationDegrees) noexcept
{
    const uint32_t normNative = nativeRotationDegrees % 360u;
    if (normNative == 0u) {
        return 0u;
    }

    const bool isQuarterTurn = (normNative == 90u || normNative == 270u);
    const bool dimsSwapped =
        isQuarterTurn &&
        nativeWidth > 0u && nativeHeight > 0u &&
        nativeWidth != nativeHeight &&
        decodedWidth == nativeHeight && decodedHeight == nativeWidth;
    if (dimsSwapped) {
        return 0u;
    }

    if (hasCurrentRotationAttr) {
        const uint32_t normCur = currentRotationDegrees % 360u;
        if (normCur == 0u) {
            return 0u;
        }
        return normCur;
    }

    return normNative;
}

void PcmStereoResampler::Reset(
    uint32_t inSampleRate,
    uint32_t inChannels,
    uint32_t inBitsPerSample,
    bool isFloat,
    uint32_t outSampleRate)
{
    m_inSampleRate = inSampleRate;
    m_inChannels = inChannels;
    m_inBitsPerSample = inBitsPerSample;
    m_isFloat = isFloat;
    m_outSampleRate = outSampleRate;
    m_baseInFrame = 0;
    m_nextOutFrameIndex = 0;
    m_hasPrev = false;
    m_prevL = 0.0f;
    m_prevR = 0.0f;

    bool bitsValid = false;
    if (isFloat) {
        bitsValid = (inBitsPerSample == 32u);
    } else {
        bitsValid = (inBitsPerSample == 8u || inBitsPerSample == 16u ||
                     inBitsPerSample == 24u || inBitsPerSample == 32u);
    }
    m_configured = inSampleRate != 0 && outSampleRate != 0 &&
                   inChannels >= 1u && inChannels <= 8u && bitsValid;
    if (!m_configured) {
        m_inSampleRate = 0;
        m_outSampleRate = 0;
        m_inChannels = 0;
        m_inBitsPerSample = 0;
        m_isFloat = false;
    }
}

std::vector<int16_t> PcmStereoResampler::Process(const uint8_t* inputData, size_t inputBytes) {
    std::vector<int16_t> output;
    if (!m_configured || !inputData || inputBytes == 0) {
        return output;
    }

    const uint32_t bytesPerSample = m_inBitsPerSample / 8u;
    const size_t blockAlign = static_cast<size_t>(m_inChannels) * bytesPerSample;
    if (blockAlign == 0 || inputBytes < blockAlign) {
        return output;
    }

    const size_t inFrames = inputBytes / blockAlign;
    std::vector<float> stereoIn(inFrames * 2u);
    for (size_t i = 0; i < inFrames; ++i) {
        const uint8_t* framePtr = inputData + i * blockAlign;
        DownmixFrameToStereo(
            framePtr, m_inChannels, bytesPerSample, m_inBitsPerSample, m_isFloat,
            stereoIn[i * 2u], stereoIn[i * 2u + 1u]);
    }

    const uint64_t blockStart = m_baseInFrame;
    const uint64_t blockEnd = blockStart + static_cast<uint64_t>(inFrames) - 1u;
    const double step = static_cast<double>(m_inSampleRate) / static_cast<double>(m_outSampleRate);

    while (true) {
        const double globalPos = static_cast<double>(m_nextOutFrameIndex) * step;
        const double floored = std::floor(globalPos);
        const int64_t idx0Global = static_cast<int64_t>(floored);
        const float frac = static_cast<float>(globalPos - floored);

        if (idx0Global < 0) {
            break;
        }
        if (static_cast<uint64_t>(idx0Global) > blockEnd) {
            break;
        }
        if (static_cast<uint64_t>(idx0Global) == blockEnd && frac > 0.0f) {
            // Interpolation needs the first frame of the next buffer.
            break;
        }

        float l = 0.0f;
        float r = 0.0f;
        if (static_cast<uint64_t>(idx0Global) < blockStart) {
            // Interpolate between the previous block's last frame and this block's first frame.
            if (!m_hasPrev || inFrames == 0) {
                break;
            }
            const float prevL = m_prevL;
            const float prevR = m_prevR;
            l = prevL * (1.0f - frac) + stereoIn[0] * frac;
            r = prevR * (1.0f - frac) + stereoIn[1] * frac;
        } else {
            const size_t local0 = static_cast<size_t>(static_cast<uint64_t>(idx0Global) - blockStart);
            const size_t local1 = std::min<size_t>(local0 + 1u, inFrames - 1u);
            l = stereoIn[local0 * 2u] * (1.0f - frac) + stereoIn[local1 * 2u] * frac;
            r = stereoIn[local0 * 2u + 1u] * (1.0f - frac) + stereoIn[local1 * 2u + 1u] * frac;
        }

        output.push_back(FloatToInt16Pcm(l));
        output.push_back(FloatToInt16Pcm(r));
        ++m_nextOutFrameIndex;
    }

    m_baseInFrame += static_cast<uint64_t>(inFrames);
    m_prevL = stereoIn[(inFrames - 1u) * 2u];
    m_prevR = stereoIn[(inFrames - 1u) * 2u + 1u];
    m_hasPrev = true;
    return output;
}

std::vector<int16_t> PcmStereoResampler::Flush() {
    std::vector<int16_t> output;
    if (!m_configured || m_baseInFrame == 0 || !m_hasPrev) {
        return output;
    }

    const uint64_t totalOutFrames = static_cast<uint64_t>(std::llround(
        static_cast<double>(m_baseInFrame) * static_cast<double>(m_outSampleRate) /
        static_cast<double>(m_inSampleRate)));
    while (m_nextOutFrameIndex < totalOutFrames) {
        // Remaining frames only depend on the final input frame; hold it to keep the tail continuous.
        output.push_back(FloatToInt16Pcm(m_prevL));
        output.push_back(FloatToInt16Pcm(m_prevR));
        ++m_nextOutFrameIndex;
    }
    return output;
}

std::vector<int16_t> ConvertPcmToStereoInt16(
    const uint8_t* inputData,
    size_t inputBytes,
    uint32_t inSampleRate,
    uint32_t inChannels,
    uint32_t inBitsPerSample,
    bool isFloat,
    uint32_t outSampleRate)
{
    PcmStereoResampler resampler;
    resampler.Reset(inSampleRate, inChannels, inBitsPerSample, isFloat, outSampleRate);
    std::vector<int16_t> output = resampler.Process(inputData, inputBytes);
    std::vector<int16_t> tail = resampler.Flush();
    output.insert(output.end(), tail.begin(), tail.end());
    return output;
}

MediaProbeInfo ProbeMp4MediaInfo(const std::string& mp4PathUtf8) {
    return ProbeMp4MediaInfo(mp4PathUtf8, nullptr);
}

MediaProbeInfo ProbeMp4MediaInfo(
    const std::string& mp4PathUtf8,
    const std::atomic<bool>* cancelFlag)
{
    MediaProbeInfo info{};
    info.filePath = mp4PathUtf8;
    auto isCancelled = [cancelFlag]() noexcept -> bool {
        return cancelFlag != nullptr && cancelFlag->load(std::memory_order_relaxed);
    };
    auto cancelledInfo = [&]() {
        info.error = ErrorInfo::Make(ErrorCode::Cancelled, "媒体信息探测已取消。");
        return info;
    };

    if (isCancelled()) {
        return cancelledInfo();
    }
    if (mp4PathUtf8.empty()) {
        info.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "视频文件路径为空。");
        return info;
    }

    const std::filesystem::path fsPath = PathFromUtf8(mp4PathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(fsPath, ec) || !std::filesystem::is_regular_file(fsPath, ec)) {
        info.error = ErrorInfo::Make(ErrorCode::IoError, "视频文件不存在：" + mp4PathUtf8);
        return info;
    }
    info.fileSizeBytes = std::filesystem::file_size(fsPath, ec);
    if (info.fileSizeBytes == 0) {
        info.error = ErrorInfo::Make(ErrorCode::IoError, "视频文件为空：" + mp4PathUtf8);
        return info;
    }

    ScopedComMf mfGuard;
    ErrorInfo mfErr = mfGuard.Initialize();
    if (!mfErr.Ok()) {
        info.error = mfErr;
        return info;
    }

    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(fsPath.wstring().c_str(), nullptr, &reader);
    if (FAILED(hr)) {
        info.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "无法解析 MP4 媒体文件：" + FormatHResult(hr),
            hr);
        return info;
    }
    if (isCancelled()) {
        reader.Reset();
        return cancelledInfo();
    }

    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv))) {
        if (pv.vt == VT_UI8) {
            info.durationSeconds = static_cast<double>(pv.uhVal.QuadPart) / static_cast<double>(kHnsPerSecond);
        }
    }
    PropVariantClear(&pv);
    if (isCancelled()) {
        reader.Reset();
        return cancelledInfo();
    }

    {
        ComPtr<IMFMediaType> nativeVid;
        if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nativeVid)) && nativeVid) {
            info.hasVideo = true;
            GUID sub{};
            if (SUCCEEDED(nativeVid->GetGUID(MF_MT_SUBTYPE, &sub))) {
                info.videoCodec = GuidToCodecLabel(sub);
            }
            MFGetAttributeSize(nativeVid.Get(), MF_MT_FRAME_SIZE, &info.videoWidth, &info.videoHeight);
            UINT32 num = 0, den = 0;
            if (SUCCEEDED(MFGetAttributeRatio(nativeVid.Get(), MF_MT_FRAME_RATE, &num, &den)) && num > 0 && den > 0) {
                info.fpsNum = num;
                info.fpsDen = den;
                info.nominalFps = static_cast<double>(num) / static_cast<double>(den);
            }
            UINT32 rot = 0;
            if (SUCCEEDED(nativeVid->GetUINT32(MF_MT_VIDEO_ROTATION, &rot))) {
                info.rotationDegrees = rot;
            }
        }
    }

    {
        ComPtr<IMFMediaType> nativeAud;
        if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &nativeAud)) && nativeAud) {
            info.hasAudio = true;
            GUID sub{};
            if (SUCCEEDED(nativeAud->GetGUID(MF_MT_SUBTYPE, &sub))) {
                info.audioCodec = GuidToCodecLabel(sub);
            }
            nativeAud->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &info.audioSampleRate);
            nativeAud->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &info.audioChannels);
        }
    }

    reader.Reset();
    if (isCancelled()) {
        return cancelledInfo();
    }

    if (!info.hasVideo || info.videoWidth == 0 || info.videoHeight == 0 || info.durationSeconds <= 0.0) {
        info.error = ErrorInfo::Make(ErrorCode::RuntimeError, "无法读取有效的视频流或时长信息。");
        return info;
    }

    info.valid = true;
    info.error = ErrorInfo::Success();
    return info;
}

ClipExportResult ExportClip(
    const ClipExportRequest& request,
    ClipProgressCallback onProgress,
    const std::atomic<bool>* cancelFlag)
{
    ClipExportResult res{};
    res.outputPath = request.outputPath;

    auto isCancelled = [&]() -> bool {
        return cancelFlag != nullptr && cancelFlag->load(std::memory_order_relaxed);
    };

    if (isCancelled()) {
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "片段导出已取消。");
        return res;
    }

    if (request.sourcePath.empty()) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "源视频路径为空，无法导出片段。");
        return res;
    }
    if (request.outputPath.empty()) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "输出文件路径为空，无法导出片段。");
        return res;
    }

    // Preliminary range check before touching Media Foundation
    const ClipRangeValidation preCheck = ValidateAndNormalizeClipRange(request.startSeconds, request.endSeconds, -1.0);
    if (!preCheck.valid) {
        res.error = preCheck.error;
        return res;
    }

    const std::filesystem::path srcFsPath = PathFromUtf8(request.sourcePath);
    const std::filesystem::path dstFsPath = PathFromUtf8(request.outputPath);
    std::error_code ec;
    if (!std::filesystem::exists(srcFsPath, ec) || !std::filesystem::is_regular_file(srcFsPath, ec)) {
        res.error = ErrorInfo::Make(ErrorCode::IoError, "源视频文件不存在：" + request.sourcePath);
        return res;
    }
    if (AreSameFilePath(request.sourcePath, request.outputPath)) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "输出路径不能与源视频文件相同。");
        return res;
    }

    if (dstFsPath.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(dstFsPath.parent_path()));
        if (!dirErr.Ok()) {
            res.error = ErrorInfo::Make(ErrorCode::IoError, "无法创建输出目录：" + dirErr.message);
            return res;
        }
    }

    ScopedComMf mfGuard;
    ErrorInfo mfErr = mfGuard.Initialize();
    if (!mfErr.Ok()) {
        res.error = mfErr;
        return res;
    }

    // Open source MP4 with video processing enabled (supports H.264/HEVC decode -> NV12)
    ComPtr<IMFAttributes> readerAttrs;
    MFCreateAttributes(&readerAttrs, 2);
    readerAttrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(srcFsPath.wstring().c_str(), readerAttrs.Get(), &reader);
    if (FAILED(hr)) {
        res.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "无法打开源视频文件（文件可能已损坏或格式不受支持）：" + FormatHResult(hr),
            hr);
        return res;
    }

    // Read container duration
    double sourceDurationSec = 0.0;
    {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv))) {
            if (pv.vt == VT_UI8) {
                sourceDurationSec = static_cast<double>(pv.uhVal.QuadPart) / static_cast<double>(kHnsPerSecond);
            }
        }
        PropVariantClear(&pv);
    }
    res.sourceDurationSeconds = sourceDurationSec;

    const ClipRangeValidation range = ValidateAndNormalizeClipRange(
        request.startSeconds, request.endSeconds, sourceDurationSec);
    if (!range.valid) {
        reader.Reset();
        res.error = range.error;
        return res;
    }
    res.actualStartSeconds = range.startSeconds;
    res.actualEndSeconds = range.endSeconds;
    res.endClampedToSource = range.endClampedToSource;

    // Inspect native video stream & select video
    VideoStreamSpec vspec{};
    ComPtr<IMFMediaType> nativeVid;
    hr = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nativeVid);
    if (FAILED(hr) || !nativeVid) {
        reader.Reset();
        res.error = ErrorInfo::Make(ErrorCode::RuntimeError, "源文件中未检测到可解码的视频流。");
        return res;
    }

    UINT32 rawW = 0, rawH = 0;
    MFGetAttributeSize(nativeVid.Get(), MF_MT_FRAME_SIZE, &rawW, &rawH);
    if (rawW < 2 || rawH < 2) {
        reader.Reset();
        res.error = ErrorInfo::Make(ErrorCode::RuntimeError, "源视频分辨率无效，无法裁剪导出。");
        return res;
    }
    const Dimensions aligned = AlignEvenDimensions(rawW, rawH);
    vspec.width = aligned.width;
    vspec.height = aligned.height;

    UINT32 fpsNum = 0, fpsDen = 0;
    if (SUCCEEDED(MFGetAttributeRatio(nativeVid.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) &&
        fpsNum > 0 && fpsDen > 0) {
        const double fpsVal = static_cast<double>(fpsNum) / static_cast<double>(fpsDen);
        if (fpsVal >= 1.0 && fpsVal <= 240.0) {
            vspec.fpsNum = fpsNum;
            vspec.fpsDen = fpsDen;
        }
    }
    UINT32 parNum = 0, parDen = 0;
    if (SUCCEEDED(MFGetAttributeRatio(nativeVid.Get(), MF_MT_PIXEL_ASPECT_RATIO, &parNum, &parDen)) &&
        parNum > 0 && parDen > 0) {
        vspec.parNum = parNum;
        vspec.parDen = parDen;
    }
    UINT32 rot = 0;
    if (SUCCEEDED(nativeVid->GetUINT32(MF_MT_VIDEO_ROTATION, &rot))) {
        vspec.rotationDegrees = rot;
    }

    const uint32_t approxFps = std::clamp(
        static_cast<uint32_t>(std::lround(static_cast<double>(vspec.fpsNum) / std::max(1u, vspec.fpsDen))),
        1u, 120u);
    vspec.bitrateMbps = ComputeTargetBitrateMbps(
        vspec.width, vspec.height, approxFps, QualityPreset::High, VideoCodec::H264, request.videoBitrateMbps);

    // Deselect all streams, then enable only video (and audio if present)
    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);

    // Configure decoded video output to NV12
    ComPtr<IMFMediaType> decVidType;
    MFCreateMediaType(&decVidType);
    decVidType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    decVidType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, decVidType.Get());
    if (FAILED(hr)) {
        reader.Reset();
        res.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "无法将源视频解码为 NV12 格式：" + FormatHResult(hr),
            hr);
        return res;
    }

    UINT32 decodedW = vspec.width;
    UINT32 decodedH = vspec.height;
    LONG decodedStride = static_cast<LONG>(vspec.width);
    {
        ComPtr<IMFMediaType> curVidType;
        if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curVidType)) && curVidType) {
            MFGetAttributeSize(curVidType.Get(), MF_MT_FRAME_SIZE, &decodedW, &decodedH);
            UINT32 rawStride = 0;
            if (SUCCEEDED(curVidType->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
                decodedStride = static_cast<LONG>(rawStride);
            } else {
                decodedStride = static_cast<LONG>(decodedW);
            }
            const Dimensions decAligned = AlignEvenDimensions(decodedW, decodedH);
            vspec.width = decAligned.width;
            vspec.height = decAligned.height;

            UINT32 curRot = 0;
            const bool hasCurRot = SUCCEEDED(curVidType->GetUINT32(MF_MT_VIDEO_ROTATION, &curRot));
            vspec.rotationDegrees = ResolveOutputVideoRotation(
                vspec.rotationDegrees, rawW, rawH, decodedW, decodedH, hasCurRot, curRot);
        }
    }

    // Detect and configure audio stream if present.
    // Fast path: negotiate 48kHz stereo 16-bit PCM directly.
    // Fallback path: decode native sample rate/channels as PCM/Float and convert to 48kHz stereo PCM16.
    bool hasAudio = false;
    DecodedAudioFormat audioFmt{};
    DWORD actualVideoStreamIdx = 0;
    DWORD actualAudioStreamIdx = 1;
    {
        ComPtr<IMFMediaType> nativeAud;
        if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &nativeAud)) && nativeAud) {
            reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);

            ComPtr<IMFMediaType> decAudType;
            MFCreateMediaType(&decAudType);
            decAudType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            decAudType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            decAudType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kOutAudioBitsPerSample);
            decAudType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kOutAudioSampleRate);
            decAudType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kOutAudioChannels);
            decAudType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kOutAudioBlockAlign);
            decAudType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kOutAudioSampleRate * kOutAudioBlockAlign);

            if (SUCCEEDED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, decAudType.Get()))) {
                hasAudio = true;
                audioFmt = DecodedAudioFormat{};
            } else {
                // Try decoding to native PCM16, 32-bit Float, or unconstrained PCM and resample/downmix in software
                auto tryFallbackAudio = [&](const GUID& subType, uint32_t bitsHint) -> bool {
                    ComPtr<IMFMediaType> fbType;
                    MFCreateMediaType(&fbType);
                    fbType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                    fbType->SetGUID(MF_MT_SUBTYPE, subType);
                    if (bitsHint > 0) {
                        fbType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, bitsHint);
                    }
                    if (FAILED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, fbType.Get()))) {
                        return false;
                    }
                    ComPtr<IMFMediaType> curAudType;
                    if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &curAudType)) || !curAudType) {
                        return false;
                    }
                    DecodedAudioFormat parsed{};
                    if (!InspectAudioMediaType(curAudType.Get(), parsed)) {
                        return false;
                    }
                    audioFmt = parsed;
                    return true;
                };

                if (tryFallbackAudio(MFAudioFormat_PCM, 16u) ||
                    tryFallbackAudio(MFAudioFormat_Float, 32u) ||
                    tryFallbackAudio(MFAudioFormat_PCM, 0u)) {
                    hasAudio = true;
                } else {
                    reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, FALSE);
                    res.warnings.push_back(
                        "源视频音轨无法协商为可解码 PCM 格式，本次片段导出已降级为纯视频。");
                }
            }
        }
    }

    // Resolve concrete stream indices so MF_SOURCE_READER_ANY_STREAM routing is exact
    {
        for (DWORD idx = 0; idx < 16; ++idx) {
            ComPtr<IMFMediaType> mt;
            HRESULT mtHr = reader->GetNativeMediaType(idx, 0, &mt);
            if (mtHr == MF_E_INVALIDSTREAMNUMBER) break;
            if (FAILED(mtHr) || !mt) continue;
            GUID major{};
            if (SUCCEEDED(mt->GetGUID(MF_MT_MAJOR_TYPE, &major))) {
                if (major == MFMediaType_Video) {
                    actualVideoStreamIdx = idx;
                    break;
                }
            }
        }
        if (hasAudio) {
            for (DWORD idx = 0; idx < 16; ++idx) {
                ComPtr<IMFMediaType> mt;
                HRESULT mtHr = reader->GetNativeMediaType(idx, 0, &mt);
                if (mtHr == MF_E_INVALIDSTREAMNUMBER) break;
                if (FAILED(mtHr) || !mt) continue;
                GUID major{};
                if (SUCCEEDED(mt->GetGUID(MF_MT_MAJOR_TYPE, &major))) {
                    if (major == MFMediaType_Audio) {
                        actualAudioStreamIdx = idx;
                        break;
                    }
                }
            }
        }
    }

    if (isCancelled()) {
        reader.Reset();
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "片段导出已取消。");
        return res;
    }

    // Create IMFSinkWriter: try hardware MFT first, fall back to software H.264 MFT on failure
    const std::wstring wideOutPath = dstFsPath.wstring();
    ClipSinkBundle sink{};
    ErrorInfo sinkErr = TryCreateClipSinkWriter(wideOutPath, vspec, hasAudio, true, sink);
    if (!sinkErr.Ok()) {
        sink.writer.Reset();
        std::error_code rmEc;
        std::filesystem::remove(dstFsPath, rmEc);
        sinkErr = TryCreateClipSinkWriter(wideOutPath, vspec, hasAudio, false, sink);
    }
    if (!sinkErr.Ok()) {
        sink.writer.Reset();
        reader.Reset();
        std::error_code rmEc;
        std::filesystem::remove(dstFsPath, rmEc);
        res.error = sinkErr;
        return res;
    }

    auto removePartialOutput = [&]() {
        sink.writer.Reset();
        reader.Reset();
        std::error_code rmEc;
        std::filesystem::remove(dstFsPath, rmEc);
    };

    const int64_t start100ns = static_cast<int64_t>(std::llround(range.startSeconds * static_cast<double>(kHnsPerSecond)));
    const int64_t end100ns = static_cast<int64_t>(std::llround(range.endSeconds * static_cast<double>(kHnsPerSecond)));
    const int64_t targetClipDur100ns = std::max<int64_t>(1, end100ns - start100ns);
    const int64_t nominalFrameDur100ns = static_cast<int64_t>(std::llround(
        static_cast<double>(kHnsPerSecond) * static_cast<double>(vspec.fpsDen) / static_cast<double>(std::max(1u, vspec.fpsNum))));

    // Seek close to start100ns (SourceReader lands on the preceding keyframe and decodes forward)
    if (start100ns > 0) {
        PROPVARIANT seekPos;
        PropVariantInit(&seekPos);
        seekPos.vt = VT_I8;
        seekPos.hVal.QuadPart = start100ns;
        // If seeking fails on a non-seekable container, continue sequentially from 0
        reader->SetCurrentPosition(GUID_NULL, seekPos);
        PropVariantClear(&seekPos);
    }

    if (onProgress) {
        onProgress(0.0);
    }

    bool videoDone = false;
    bool audioDone = !hasAudio;
    int64_t lastVideoOutTs = -1;
    int64_t lastVideoEndTs = 0;
    int64_t nextAudioOutTs = 0;
    uint64_t videoFramesWritten = 0;
    uint64_t audioFramesWritten = 0;
    double lastReportedProgress = 0.0;
    PcmStereoResampler softwareAudioResampler;

    while (!videoDone || !audioDone) {
        if (isCancelled()) {
            removePartialOutput();
            res.cancelled = true;
            res.error = ErrorInfo::Make(ErrorCode::Cancelled, "片段导出已取消。");
            return res;
        }

        DWORD streamQuery = MF_SOURCE_READER_ANY_STREAM;
        if (videoDone) {
            streamQuery = actualAudioStreamIdx;
        } else if (audioDone) {
            streamQuery = actualVideoStreamIdx;
        }

        DWORD streamIdx = 0;
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(streamQuery, 0, &streamIdx, &flags, &ts, &sample);
        if (FAILED(hr)) {
            removePartialOutput();
            res.error = ErrorInfo::Make(
                ErrorCode::MediaFoundationError,
                "读取源视频数据时出错：" + FormatHResult(hr),
                hr);
            return res;
        }

        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (streamIdx == actualVideoStreamIdx) {
                videoDone = true;
            } else if (hasAudio && streamIdx == actualAudioStreamIdx) {
                audioDone = true;
            } else {
                videoDone = true;
                audioDone = true;
            }
            continue;
        }

        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && streamIdx == actualVideoStreamIdx) {
            ComPtr<IMFMediaType> curVidType;
            if (SUCCEEDED(reader->GetCurrentMediaType(actualVideoStreamIdx, &curVidType)) && curVidType) {
                MFGetAttributeSize(curVidType.Get(), MF_MT_FRAME_SIZE, &decodedW, &decodedH);
                UINT32 rawStride = 0;
                if (SUCCEEDED(curVidType->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
                    decodedStride = static_cast<LONG>(rawStride);
                } else {
                    decodedStride = static_cast<LONG>(decodedW);
                }
            }
        } else if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && hasAudio && streamIdx == actualAudioStreamIdx) {
            ComPtr<IMFMediaType> curAudType;
            if (SUCCEEDED(reader->GetCurrentMediaType(actualAudioStreamIdx, &curAudType)) && curAudType) {
                DecodedAudioFormat updated{};
                if (InspectAudioMediaType(curAudType.Get(), updated)) {
                    audioFmt = updated;
                }
            }
        }

        if (!sample) {
            continue;
        }

        if (streamIdx == actualVideoStreamIdx && !videoDone) {
            LONGLONG sampleDur = 0;
            if (FAILED(sample->GetSampleDuration(&sampleDur)) || sampleDur <= 0) {
                sampleDur = nominalFrameDur100ns;
            }

            // Skip frames before the requested start timestamp (allow half-frame tolerance for frame accuracy)
            if (ts + nominalFrameDur100ns / 2 < start100ns) {
                continue;
            }
            if (ts >= end100ns) {
                videoDone = true;
                continue;
            }

            int64_t outTs = std::max<int64_t>(0, ts - start100ns);
            if (videoFramesWritten == 0 && outTs < nominalFrameDur100ns) {
                outTs = 0;
            }
            if (lastVideoOutTs >= 0 && outTs <= lastVideoOutTs) {
                outTs = lastVideoOutTs + 10'000LL; // 1ms monotonic guard
            }
            if (outTs >= targetClipDur100ns) {
                videoDone = true;
                continue;
            }
            const int64_t outDur = std::min<int64_t>(sampleDur, std::max<int64_t>(1, targetClipDur100ns - outTs));

            ComPtr<IMFSample> cleanSample;
            hr = BuildCleanNv12Sample(
                sample.Get(), vspec.width, vspec.height, decodedW, decodedH, decodedStride,
                outTs, outDur, cleanSample);
            if (FAILED(hr) || !cleanSample) {
                removePartialOutput();
                res.error = ErrorInfo::Make(
                    ErrorCode::MediaFoundationError,
                    "准备视频编码帧失败：" + FormatHResult(hr),
                    hr);
                return res;
            }

            hr = sink.writer->WriteSample(sink.videoStreamIdx, cleanSample.Get());
            if (FAILED(hr)) {
                removePartialOutput();
                res.error = ErrorInfo::Make(
                    ErrorCode::MediaFoundationError,
                    "写入视频编码帧失败：" + FormatHResult(hr),
                    hr);
                return res;
            }

            lastVideoOutTs = outTs;
            lastVideoEndTs = std::max(lastVideoEndTs, outTs + outDur);
            ++videoFramesWritten;

            if (onProgress) {
                const double p = ComputeClipExportProgress(ts, start100ns, end100ns);
                if (p - lastReportedProgress >= 0.01) {
                    lastReportedProgress = p;
                    onProgress(p);
                }
            }
        } else if (hasAudio && streamIdx == actualAudioStreamIdx && !audioDone) {
            ComPtr<IMFMediaBuffer> buf;
            hr = sample->ConvertToContiguousBuffer(&buf);
            if (FAILED(hr) || !buf) {
                continue;
            }
            BYTE* ptr = nullptr;
            DWORD curLen = 0;
            hr = buf->Lock(&ptr, nullptr, &curLen);
            const uint32_t inBlockAlign = audioFmt.BlockAlign();
            if (FAILED(hr) || !ptr || inBlockAlign == 0 || curLen < inBlockAlign) {
                if (SUCCEEDED(hr)) buf->Unlock();
                continue;
            }

            std::vector<int16_t> convertedStorage;
            const BYTE* pcmData = ptr;
            size_t pcmBytes = static_cast<size_t>(curLen);
            if (audioFmt.NeedsConversion()) {
                const bool formatChanged =
                    !softwareAudioResampler.Configured() ||
                    softwareAudioResampler.InputSampleRate() != audioFmt.sampleRate ||
                    softwareAudioResampler.InputChannels() != audioFmt.channels ||
                    softwareAudioResampler.InputBitsPerSample() != audioFmt.bitsPerSample ||
                    softwareAudioResampler.InputIsFloat() != audioFmt.isFloat ||
                    softwareAudioResampler.OutputSampleRate() != kOutAudioSampleRate;
                if (formatChanged) {
                    softwareAudioResampler.Reset(
                        audioFmt.sampleRate,
                        audioFmt.channels,
                        audioFmt.bitsPerSample,
                        audioFmt.isFloat,
                        kOutAudioSampleRate);
                }
                convertedStorage = softwareAudioResampler.Process(ptr, static_cast<size_t>(curLen));
                buf->Unlock();
                ptr = nullptr;
                if (convertedStorage.empty()) {
                    continue;
                }
                pcmData = reinterpret_cast<const BYTE*>(convertedStorage.data());
                pcmBytes = convertedStorage.size() * sizeof(int16_t);
            }

            auto unlockIfLocked = [&]() {
                if (ptr != nullptr) {
                    buf->Unlock();
                    ptr = nullptr;
                }
            };

            const int64_t totalPcmFrames = static_cast<int64_t>(pcmBytes / kOutAudioBlockAlign);
            const int64_t sampleDur100ns = (totalPcmFrames * kHnsPerSecond) / kOutAudioSampleRate;
            const int64_t sampleEnd100ns = ts + sampleDur100ns;

            if (sampleEnd100ns <= start100ns) {
                unlockIfLocked();
                continue;
            }
            if (ts >= end100ns) {
                unlockIfLocked();
                audioDone = true;
                continue;
            }

            int64_t trimFrontFrames = 0;
            int64_t clippedStartTs = ts;
            if (ts < start100ns) {
                trimFrontFrames = ((start100ns - ts) * kOutAudioSampleRate) / kHnsPerSecond;
                trimFrontFrames = std::clamp<int64_t>(trimFrontFrames, 0, totalPcmFrames);
                clippedStartTs = start100ns;
            }

            int64_t keepFrames = totalPcmFrames - trimFrontFrames;
            if (sampleEnd100ns > end100ns) {
                const int64_t maxFrames = ((end100ns - clippedStartTs) * kOutAudioSampleRate) / kHnsPerSecond;
                keepFrames = std::min<int64_t>(keepFrames, std::max<int64_t>(0, maxFrames));
                audioDone = true;
            }

            if (keepFrames > 0) {
                int64_t outTs = std::max<int64_t>(0, clippedStartTs - start100ns);
                if (outTs < nextAudioOutTs) {
                    outTs = nextAudioOutTs;
                }
                const int64_t outDur = (keepFrames * kHnsPerSecond) / kOutAudioSampleRate;
                const BYTE* slicePtr = pcmData + static_cast<size_t>(trimFrontFrames) * kOutAudioBlockAlign;
                const size_t sliceBytes = static_cast<size_t>(keepFrames) * kOutAudioBlockAlign;

                ComPtr<IMFSample> cleanAudio;
                hr = BuildCleanPcmSample(slicePtr, sliceBytes, outTs, outDur, cleanAudio);
                unlockIfLocked();

                if (FAILED(hr) || !cleanAudio) {
                    removePartialOutput();
                    res.error = ErrorInfo::Make(
                        ErrorCode::MediaFoundationError,
                        "准备音频编码数据失败：" + FormatHResult(hr),
                        hr);
                    return res;
                }

                hr = sink.writer->WriteSample(sink.audioStreamIdx, cleanAudio.Get());
                if (FAILED(hr)) {
                    removePartialOutput();
                    res.error = ErrorInfo::Make(
                        ErrorCode::MediaFoundationError,
                        "写入音频编码数据失败：" + FormatHResult(hr),
                        hr);
                    return res;
                }

                nextAudioOutTs = outTs + outDur;
                audioFramesWritten += static_cast<uint64_t>(keepFrames);
            } else {
                unlockIfLocked();
            }
        }
    }

    if (isCancelled()) {
        removePartialOutput();
        res.cancelled = true;
        res.error = ErrorInfo::Make(ErrorCode::Cancelled, "片段导出已取消。");
        return res;
    }

    // Emit any trailing converted frames retained for interpolation across buffer boundaries.
    if (hasAudio && softwareAudioResampler.Configured() &&
        nextAudioOutTs < targetClipDur100ns)
    {
        const std::vector<int16_t> tailPcm = softwareAudioResampler.Flush();
        if (!tailPcm.empty()) {
            const int64_t tailFrames = static_cast<int64_t>(tailPcm.size() / kOutAudioChannels);
            const int64_t remainingDur100ns = targetClipDur100ns - nextAudioOutTs;
            const int64_t maxTailFrames = std::max<int64_t>(
                0, (remainingDur100ns * kOutAudioSampleRate) / kHnsPerSecond);
            const int64_t writeFrames = std::min(tailFrames, maxTailFrames);
            if (writeFrames > 0) {
                const int64_t outTs = nextAudioOutTs;
                const int64_t outDur = (writeFrames * kHnsPerSecond) / kOutAudioSampleRate;
                ComPtr<IMFSample> tailSample;
                hr = BuildCleanPcmSample(
                    reinterpret_cast<const BYTE*>(tailPcm.data()),
                    static_cast<size_t>(writeFrames) * kOutAudioBlockAlign,
                    outTs,
                    outDur,
                    tailSample);
                if (FAILED(hr) || !tailSample) {
                    removePartialOutput();
                    res.error = ErrorInfo::Make(
                        ErrorCode::MediaFoundationError,
                        "准备音频编码数据失败：" + FormatHResult(hr),
                        hr);
                    return res;
                }
                hr = sink.writer->WriteSample(sink.audioStreamIdx, tailSample.Get());
                if (FAILED(hr)) {
                    removePartialOutput();
                    res.error = ErrorInfo::Make(
                        ErrorCode::MediaFoundationError,
                        "写入音频编码数据失败：" + FormatHResult(hr),
                        hr);
                    return res;
                }
                nextAudioOutTs = outTs + outDur;
                audioFramesWritten += static_cast<uint64_t>(writeFrames);
            }
        }
    }

    if (videoFramesWritten == 0) {
        removePartialOutput();
        res.error = ErrorInfo::Make(ErrorCode::RuntimeError, "所选时间区间内未解码到任何视频帧，请调整入点与出点后重试。");
        return res;
    }

    hr = sink.writer->Finalize();
    if (FAILED(hr)) {
        removePartialOutput();
        res.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "封口保存 MP4 文件失败：" + FormatHResult(hr),
            hr);
        return res;
    }

    // Release all MF handles before inspecting output file
    sink.writer.Reset();
    reader.Reset();

    res.success = true;
    res.cancelled = false;
    res.error = ErrorInfo::Success();
    res.fileSizeBytes = std::filesystem::file_size(dstFsPath, ec);
    res.exportedDurationSeconds = static_cast<double>(lastVideoEndTs) / static_cast<double>(kHnsPerSecond);
    res.outputWidth = vspec.width;
    res.outputHeight = vspec.height;
    res.outputFps = static_cast<double>(vspec.fpsNum) / static_cast<double>(std::max(1u, vspec.fpsDen));
    res.hasAudio = hasAudio;
    res.videoFramesWritten = videoFramesWritten;
    res.audioSamplesWritten = audioFramesWritten;
    res.encoderName = sink.encoderName;
    res.hardwareAccelerated = sink.hardwareAccelerated;

    if (onProgress) {
        onProgress(1.0);
    }
    return res;
}

} // namespace mortalsc
