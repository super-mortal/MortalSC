#include "export_shared.h"

#include "mortalsc/app_paths.h"
#include "nv12_normalize.h"

#include <windows.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>

namespace mortalsc {
namespace export_detail {

namespace {

// AAC-LC 48 kHz stereo output stream fed by 16-bit PCM (the one audio stream
// configuration shared by the MP4 export and the v0.11 audio-only export, so
// both produce the same encoded audio for the same mix).
ErrorInfo AddAacAudioStream(IMFSinkWriter* writer, DWORD& streamIndex) {
    ComPtr<IMFMediaType> audioOutType;
    MFCreateMediaType(&audioOutType);
    audioOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    audioOutType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    audioOutType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, kOutAudioBitsPerSample);
    audioOutType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kOutAudioSampleRate);
    audioOutType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kOutAudioChannels);
    audioOutType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);
    audioOutType->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    audioOutType->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);

    HRESULT hr = writer->AddStream(audioOutType.Get(), &streamIndex);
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

    hr = writer->SetInputMediaType(streamIndex, audioInType.Get(), nullptr);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "配置 PCM 音频输入格式失败：" + FormatHResult(hr), hr);
    }
    return ErrorInfo::Success();
}

} // namespace

ErrorInfo TryCreateExportSink(
    const std::wstring& wideOutPath,
    const VideoStreamSpec& vspec,
    bool hasAudio,
    bool enableHardwareTransforms,
    ExportSink& out,
    ExportVideoCodec codec)
{
    out = ExportSink{};

    ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 4);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "创建编码器属性失败：" + FormatHResult(hr), hr);
    }
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, enableHardwareTransforms ? TRUE : FALSE);
    attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);

    hr = MFCreateSinkWriterFromURL(wideOutPath.c_str(), nullptr, attrs.Get(), &out.writer);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "创建输出 MP4 写入器失败：" + FormatHResult(hr), hr);
    }

    const bool hevc = (codec == ExportVideoCodec::HEVC);
    ComPtr<IMFMediaType> videoOutType;
    MFCreateMediaType(&videoOutType);
    videoOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoOutType->SetGUID(MF_MT_SUBTYPE, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
    videoOutType->SetUINT32(MF_MT_AVG_BITRATE, vspec.bitrateMbps * 1'000'000u);
    videoOutType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(videoOutType.Get(), MF_MT_FRAME_SIZE, vspec.width, vspec.height);
    MFSetAttributeRatio(videoOutType.Get(), MF_MT_FRAME_RATE, vspec.fpsNum, vspec.fpsDen);
    MFSetAttributeRatio(videoOutType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    videoOutType->SetUINT32(MF_MT_MPEG2_PROFILE, hevc ? static_cast<UINT32>(eAVEncH265VProfile_Main_420_8)
                                                       : static_cast<UINT32>(eAVEncH264VProfile_High));
    videoOutType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    videoOutType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    videoOutType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    videoOutType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    hr = out.writer->AddStream(videoOutType.Get(), &out.videoStreamIdx);
    if (FAILED(hr)) {
        return ErrorInfo::Make(
            ErrorCode::EncoderUnavailable,
            std::string(hevc ? "添加 HEVC 视频输出流失败（本机可能没有 HEVC 编码器）：" : "添加 H.264 视频输出流失败：") +
                FormatHResult(hr),
            hr);
    }

    ComPtr<IMFMediaType> videoInType;
    MFCreateMediaType(&videoInType);
    videoInType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoInType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    videoInType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(videoInType.Get(), MF_MT_FRAME_SIZE, vspec.width, vspec.height);
    MFSetAttributeRatio(videoInType.Get(), MF_MT_FRAME_RATE, vspec.fpsNum, vspec.fpsDen);
    MFSetAttributeRatio(videoInType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    videoInType->SetUINT32(MF_MT_DEFAULT_STRIDE, vspec.width);
    videoInType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    videoInType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    videoInType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    videoInType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    hr = out.writer->SetInputMediaType(out.videoStreamIdx, videoInType.Get(), nullptr);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::EncoderUnavailable, "配置 NV12 视频输入格式失败：" + FormatHResult(hr), hr);
    }

    if (hasAudio) {
        ErrorInfo audioErr = AddAacAudioStream(out.writer.Get(), out.audioStreamIdx);
        if (!audioErr.Ok()) return audioErr;
        out.hasAudio = true;
    }

    {
        ComPtr<ICodecAPI> codecApi;
        if (SUCCEEDED(out.writer->GetServiceForStream(out.videoStreamIdx, GUID_NULL, IID_PPV_ARGS(&codecApi)))) {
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

    hr = out.writer->BeginWriting();
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "启动 MP4 写入会话失败：" + FormatHResult(hr), hr);
    }
    return ErrorInfo::Success();
}

ErrorInfo TryCreateAudioOnlySink(
    const std::wstring& wideOutPath,
    bool enableHardwareTransforms,
    ExportSink& out)
{
    out = ExportSink{};

    ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 3);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "创建编码器属性失败：" + FormatHResult(hr), hr);
    }
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, enableHardwareTransforms ? TRUE : FALSE);
    attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);

    hr = MFCreateSinkWriterFromURL(wideOutPath.c_str(), nullptr, attrs.Get(), &out.writer);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "创建输出 M4A 写入器失败：" + FormatHResult(hr), hr);
    }
    ErrorInfo audioErr = AddAacAudioStream(out.writer.Get(), out.audioStreamIdx);
    if (!audioErr.Ok()) return audioErr;
    out.hasAudio = true;

    hr = out.writer->BeginWriting();
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "启动 M4A 写入会话失败：" + FormatHResult(hr), hr);
    }
    return ErrorInfo::Success();
}

HRESULT BuildCleanNv12Sample(
    IMFSample* srcSample,
    uint32_t outW,
    uint32_t outH,
    uint32_t decodedW,
    uint32_t decodedH,
    LONG srcStride,
    uint32_t cropX,
    uint32_t cropY,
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

    const bool normalized = NormalizeNv12Buffer(
        srcData, srcLen, outW, outH, decodedW, decodedH, srcStride, cropX, cropY, dstData, dstTotalBytes);

    dstBuf->Unlock();
    srcBuf->Unlock();
    if (!normalized) {
        // N-R2: never hand the encoder a raw / un-normalized (unflipped, uncropped or
        // undersized) source buffer; surface an explicit error instead so the export
        // fails cleanly rather than emitting corrupted frames.
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    dstBuf->SetCurrentLength(static_cast<DWORD>(dstTotalBytes));

    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (FAILED(hr)) return hr;
    hr = sample->AddBuffer(dstBuf.Get());
    if (FAILED(hr)) return hr;
    sample->SetSampleTime(newTs100ns);
    if (newDur100ns > 0) sample->SetSampleDuration(newDur100ns);
    outSample = std::move(sample);
    return S_OK;
}

HRESULT BuildPcmSample(
    const int16_t* pcmStereo,
    uint32_t frameCount,
    int64_t ts100ns,
    int64_t dur100ns,
    ComPtr<IMFSample>& outSample)
{
    if (!pcmStereo || frameCount == 0) return E_INVALIDARG;
    const DWORD bytes = frameCount * kOutAudioChannels * sizeof(int16_t);
    ComPtr<IMFMediaBuffer> buf;
    HRESULT hr = MFCreateMemoryBuffer(bytes, &buf);
    if (FAILED(hr)) return hr;
    BYTE* dst = nullptr;
    hr = buf->Lock(&dst, nullptr, nullptr);
    if (FAILED(hr) || !dst) return FAILED(hr) ? hr : E_FAIL;
    std::memcpy(dst, pcmStereo, bytes);
    buf->Unlock();
    buf->SetCurrentLength(bytes);
    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (FAILED(hr)) return hr;
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(ts100ns);
    sample->SetSampleDuration(dur100ns);
    outSample = std::move(sample);
    return S_OK;
}

HRESULT BuildNv12SampleFromBuffer(
    const uint8_t* nv12,
    uint32_t width,
    uint32_t height,
    int64_t ts100ns,
    int64_t dur100ns,
    ComPtr<IMFSample>& outSample)
{
    if (!nv12 || width < 2 || height < 2) return E_INVALIDARG;
    const size_t total = static_cast<size_t>(width) * height * 3u / 2u;
    ComPtr<IMFMediaBuffer> buf;
    HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(total), &buf);
    if (FAILED(hr)) return hr;
    BYTE* dst = nullptr;
    hr = buf->Lock(&dst, nullptr, nullptr);
    if (FAILED(hr) || !dst) return FAILED(hr) ? hr : E_FAIL;
    std::memcpy(dst, nv12, total);
    buf->Unlock();
    buf->SetCurrentLength(static_cast<DWORD>(total));
    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (FAILED(hr)) return hr;
    hr = sample->AddBuffer(buf.Get());
    if (FAILED(hr)) return hr;
    sample->SetSampleTime(ts100ns);
    if (dur100ns > 0) sample->SetSampleDuration(dur100ns);
    outSample = std::move(sample);
    return S_OK;
}

// ---------------------------------------------------------------------------
// Camera PiP compositing
// ---------------------------------------------------------------------------

namespace {

double Clamp01(double v) { return std::clamp(v, 0.0, 1.0); }

void YuvToRgb(double y, double u, double v, double& r, double& g, double& b) {
    const double yy = (y - 16.0) / 219.0;
    const double cb = (u - 128.0) / 224.0;
    const double cr = (v - 128.0) / 224.0;
    r = Clamp01(yy + 1.5748 * cr);
    g = Clamp01(yy - 0.1873 * cb - 0.4681 * cr);
    b = Clamp01(yy + 1.8556 * cb);
}

void RgbToYuv(double r, double g, double b, double& y, double& u, double& v) {
    y = 16.0 + 219.0 * (0.2126 * r + 0.7152 * g + 0.0722 * b);
    u = 128.0 + 224.0 * (-0.1146 * r - 0.3854 * g + 0.5 * b);
    v = 128.0 + 224.0 * (0.5 * r - 0.4542 * g - 0.0458 * b);
    y = std::clamp(y, 16.0, 235.0);
    u = std::clamp(u, 16.0, 240.0);
    v = std::clamp(v, 16.0, 240.0);
}

double SamplePlaneBilinear(
    const uint8_t* plane, uint32_t pw, uint32_t ph, uint32_t stride, double x, double y)
{
    if (pw == 0 || ph == 0) return 0.0;
    const double cx = std::clamp(x, 0.0, static_cast<double>(pw) - 1.0);
    const double cy = std::clamp(y, 0.0, static_cast<double>(ph) - 1.0);
    const uint32_t x0 = static_cast<uint32_t>(std::floor(cx));
    const uint32_t y0 = static_cast<uint32_t>(std::floor(cy));
    const uint32_t x1 = std::min<uint32_t>(x0 + 1, pw - 1);
    const uint32_t y1 = std::min<uint32_t>(y0 + 1, ph - 1);
    const double fx = cx - static_cast<double>(x0);
    const double fy = cy - static_cast<double>(y0);
    const double p00 = plane[static_cast<size_t>(y0) * stride + x0];
    const double p10 = plane[static_cast<size_t>(y0) * stride + x1];
    const double p01 = plane[static_cast<size_t>(y1) * stride + x0];
    const double p11 = plane[static_cast<size_t>(y1) * stride + x1];
    return (p00 * (1.0 - fx) + p10 * fx) * (1.0 - fy) + (p01 * (1.0 - fx) + p11 * fx) * fy;
}

// Bilinear sample of one component of an interleaved NV12 chroma plane
// (component 0 = Cb at even byte offsets, 1 = Cr at odd). (x, y) are chroma
// PIXEL coordinates (half-resolution grid); `stride` is the byte stride of the
// interleaved rows, so chroma pixel (x, y) lives at byte y*stride + 2*x +
// component. Shared with the v0.8 letterbox scaler below.
inline double SampleNv12ChromaBilinear(
    const uint8_t* uv, uint32_t cw, uint32_t ch, uint32_t stride, int component, double x, double y) {
    const double cx = std::clamp(x, 0.0, static_cast<double>(cw) - 1.0);
    const double cy = std::clamp(y, 0.0, static_cast<double>(ch) - 1.0);
    const uint32_t x0 = static_cast<uint32_t>(cx);
    const uint32_t y0 = static_cast<uint32_t>(cy);
    const uint32_t x1 = std::min<uint32_t>(x0 + 1, cw - 1);
    const uint32_t y1 = std::min<uint32_t>(y0 + 1, ch - 1);
    const double fx = cx - static_cast<double>(x0);
    const double fy = cy - static_cast<double>(y0);
    const uint8_t* row0 = uv + static_cast<size_t>(y0) * stride + component;
    const uint8_t* row1 = uv + static_cast<size_t>(y1) * stride + component;
    const double p00 = row0[2 * x0];
    const double p10 = row0[2 * x1];
    const double p01 = row1[2 * x0];
    const double p11 = row1[2 * x1];
    return (p00 * (1.0 - fx) + p10 * fx) * (1.0 - fy) + (p01 * (1.0 - fx) + p11 * fx) * fy;
}

} // namespace

// Checked PiP compositing: validates every dimension/buffer bound before any
// write and composites in 2x2 chroma blocks so odd coordinates share the
// block's chroma instead of leaving 1px color fringes. dstBytes is the total
// NV12 destination capacity (Y plane + UV plane).
bool CompositeCameraPipNv12Checked(
    uint8_t* dst, size_t dstBytes, uint32_t outW, uint32_t outH,
    const CameraFrameStore& cam,
    const PipLayout& pip,
    bool mirror)
{
    if (!dst) return false;
    if (outW < 2 || outH < 2 || (outW & 1u) != 0 || (outH & 1u) != 0) return false;
    if (!cam.valid || cam.width < 2 || cam.height < 2) return false;
    if ((cam.width & 1u) != 0 || (cam.height & 1u) != 0) return false;
    if (pip.width < 8 || pip.height < 8) return false;
    const uint64_t yBytes = static_cast<uint64_t>(outW) * static_cast<uint64_t>(outH);
    const uint64_t uvBytes = static_cast<uint64_t>(outW) * static_cast<uint64_t>(outH / 2);
    const uint64_t dstNeeded = yBytes + uvBytes;
    if (dstNeeded > static_cast<uint64_t>(dstBytes)) return false;
    const uint64_t camYBytes = static_cast<uint64_t>(cam.width) * static_cast<uint64_t>(cam.height);
    const uint64_t camUvBytes = static_cast<uint64_t>(cam.width) * static_cast<uint64_t>(cam.height / 2);
    if (cam.y.size() < camYBytes || cam.uv.size() < camUvBytes) return false;

    const double cx = static_cast<double>(pip.x) + static_cast<double>(pip.width) * 0.5;
    const double cy = static_cast<double>(pip.y) + static_cast<double>(pip.height) * 0.5;
    const double r = std::min(static_cast<double>(pip.width), static_cast<double>(pip.height)) * 0.5;
    const CropRectF cover = ComputeCoverCropRect(cam.width, cam.height, pip.width, pip.height);
    const uint8_t* yPlane = cam.y.data();
    const uint8_t* uvPlane = cam.uv.data();
    const uint32_t yStride = cam.width;
    const uint32_t uvStride = cam.width;
    const uint32_t uvW = cam.width / 2;
    const uint32_t uvH = cam.height / 2;
    uint8_t* dstY = dst;
    uint8_t* dstUv = dst + static_cast<size_t>(yBytes);
    const int32_t maxX = static_cast<int32_t>(outW) - 1;
    const int32_t maxY = static_cast<int32_t>(outH) - 1;

    const int32_t x0 = static_cast<int32_t>(std::clamp(std::floor(cx - r - 1.0), 0.0, static_cast<double>(maxX)));
    const int32_t x1 = static_cast<int32_t>(std::clamp(std::ceil(cx + r + 1.0), 0.0, static_cast<double>(maxX)));
    const int32_t y0 = static_cast<int32_t>(std::clamp(std::floor(cy - r - 1.0), 0.0, static_cast<double>(maxY)));
    const int32_t y1 = static_cast<int32_t>(std::clamp(std::ceil(cy + r + 1.0), 0.0, static_cast<double>(maxY)));
    if (x0 > x1 || y0 > y1) return true;

    const int32_t bxStart = x0 & ~1;
    const int32_t byStart = y0 & ~1;
    for (int32_t by = byStart; by <= y1; by += 2) {
        const size_t uvRowBase = static_cast<size_t>(by / 2) * static_cast<size_t>(outW);
        for (int32_t bx = bxStart; bx <= x1; bx += 2) {
            if (bx < 0 || bx > maxX || by < 0 || by > maxY) return false;
            const size_t uvOff = uvRowBase + static_cast<size_t>((bx / 2) * 2);
            // Read the block's existing screen chroma once; all four pixels and
            // the final chroma write share this single corrected offset.
            const uint8_t screenU = dstUv[uvOff];
            const uint8_t screenV = dstUv[uvOff + 1];
            double sumU = 0.0;
            double sumV = 0.0;
            double sumAlpha = 0.0;
            for (int32_t oy = 0; oy < 2; ++oy) {
                const int32_t dy = by + oy;
                if (dy > maxY) break;
                for (int32_t ox = 0; ox < 2; ++ox) {
                    const int32_t dx = bx + ox;
                    if (dx > maxX) break;
                    const double ddx = (static_cast<double>(dx) + 0.5) - cx;
                    const double ddy = (static_cast<double>(dy) + 0.5) - cy;
                    const double dist = std::sqrt(ddx * ddx + ddy * ddy);
                    const double alpha = Clamp01((r - dist) + 0.5);
                    if (alpha <= 0.0) continue;

                    double px = (static_cast<double>(dx) + 0.5) - static_cast<double>(pip.x);
                    const double py = (static_cast<double>(dy) + 0.5) - static_cast<double>(pip.y);
                    if (mirror) px = static_cast<double>(pip.width) - px;
                    const double camX = cover.x + px * cover.width / static_cast<double>(pip.width);
                    const double camY = cover.y + py * cover.height / static_cast<double>(pip.height);

                    const double camYv = SamplePlaneBilinear(yPlane, cam.width, cam.height, yStride, camX - 0.5, camY - 0.5);
                    // Camera chroma lives on a half-resolution grid inside the
                    // interleaved UV plane (Cb at even byte offsets, Cr at odd).
                    // Sample it by chroma PIXEL coordinate + component; using
                    // the chroma x as a byte offset would read the wrong half
                    // of the picture and mix Cb/Cr of neighbouring pixels.
                    const double camCx = std::max(0.0, camX * 0.5 - 0.5);
                    const double camCy = std::max(0.0, camY * 0.5 - 0.5);
                    const double camU = SampleNv12ChromaBilinear(uvPlane, uvW, uvH, uvStride, 0, camCx, camCy);
                    const double camV = SampleNv12ChromaBilinear(uvPlane, uvW, uvH, uvStride, 1, camCx, camCy);

                    // Blend in RGB against the current screen pixel.
                    const size_t yi = static_cast<size_t>(dy) * outW + static_cast<size_t>(dx);
                    double cr = 0, cg = 0, cb = 0;
                    YuvToRgb(camYv, camU, camV, cr, cg, cb);
                    double sr = 0, sg = 0, sb = 0;
                    YuvToRgb(dstY[yi], screenU, screenV, sr, sg, sb);
                    const double rOut = sr * (1.0 - alpha) + cr * alpha;
                    const double gOut = sg * (1.0 - alpha) + cg * alpha;
                    const double bOut = sb * (1.0 - alpha) + cb * alpha;
                    double yo = 0, uo = 0, vo = 0;
                    RgbToYuv(rOut, gOut, bOut, yo, uo, vo);
                    dstY[yi] = static_cast<uint8_t>(std::clamp<long>(std::lround(yo), 0, 255));
                    sumU += uo * alpha;
                    sumV += vo * alpha;
                    sumAlpha += alpha;
                }
            }
            if (sumAlpha > 0.0) {
                dstUv[uvOff] = static_cast<uint8_t>(std::clamp<long>(std::lround(sumU / sumAlpha), 0, 255));
                dstUv[uvOff + 1] = static_cast<uint8_t>(std::clamp<long>(std::lround(sumV / sumAlpha), 0, 255));
            }
        }
    }
    return true;
}

void CompositeCameraPipNv12(
    uint8_t* dst, uint32_t outW, uint32_t outH,
    const CameraFrameStore& cam,
    const PipLayout& pip,
    bool mirror)
{
    if (!dst || outW < 2 || outH < 2 || (outW & 1u) != 0 || (outH & 1u) != 0) return;
    const uint64_t bytes = static_cast<uint64_t>(outW) * static_cast<uint64_t>(outH) +
        static_cast<uint64_t>(outW) * static_cast<uint64_t>(outH / 2);
    if (bytes > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) return;
    CompositeCameraPipNv12Checked(dst, static_cast<size_t>(bytes), outW, outH, cam, pip, mirror);
}

bool StoreNv12PlanesFromSample(
    const uint8_t* data,
    size_t len,
    uint32_t width,
    uint32_t height,
    int32_t stride,
    CameraFrameStore& out)
{
    if (!data || width < 2 || height < 2) return false;
    if ((width & 1u) != 0 || (height & 1u) != 0) return false;
    const int64_t absStrideI = stride != 0
        ? (stride < 0 ? -static_cast<int64_t>(stride) : static_cast<int64_t>(stride))
        : static_cast<int64_t>(width);
    if (absStrideI < static_cast<int64_t>(width)) return false;
    const uint64_t absStride = static_cast<uint64_t>(absStrideI);
    const uint64_t yTotal = absStride * static_cast<uint64_t>(height);
    const uint64_t uvTotal = absStride * static_cast<uint64_t>(height / 2);
    if (yTotal > static_cast<uint64_t>(len)) return false;
    if (uvTotal > static_cast<uint64_t>(len) - yTotal) return false;
    const size_t yBytes = static_cast<size_t>(width) * height;
    const size_t uvBytes = static_cast<size_t>(width) * (height / 2);
    out.y.resize(yBytes);
    out.uv.resize(uvBytes);
    const bool bottomUp = stride < 0;
    for (uint32_t y = 0; y < height; ++y) {
        const uint32_t srcRow = bottomUp ? (height - 1u - y) : y;
        std::memcpy(out.y.data() + static_cast<size_t>(y) * width,
                    data + static_cast<size_t>(srcRow) * absStride, width);
    }
    const uint8_t* srcUv = data + static_cast<size_t>(yTotal);
    for (uint32_t y = 0; y < height / 2; ++y) {
        const uint32_t srcRow = bottomUp ? (height / 2 - 1u - y) : y;
        std::memcpy(out.uv.data() + static_cast<size_t>(y) * width,
                    srcUv + static_cast<size_t>(srcRow) * absStride, width);
    }
    out.width = width;
    out.height = height;
    out.valid = true;
    return true;
}

bool StoreNv12PlanesFromApertureSample(
    const uint8_t* data,
    size_t len,
    uint32_t visW,
    uint32_t visH,
    uint32_t codedW,
    uint32_t codedH,
    int32_t stride,
    uint32_t cropX,
    uint32_t cropY,
    CameraFrameStore& out,
    std::vector<uint8_t>* scratchNv12)
{
    if (!data || visW < 2 || visH < 2) return false;
    if ((visW & 1u) != 0 || (visH & 1u) != 0) return false;
    const uint32_t evenCropX = cropX & ~1u;
    const uint32_t evenCropY = cropY & ~1u;
    const uint32_t effCodedW = std::max<uint32_t>(codedW, evenCropX + visW);
    uint32_t effCodedH = std::max<uint32_t>(codedH, evenCropY + visH);
    const int64_t absStrideI = stride != 0
        ? (stride < 0 ? -static_cast<int64_t>(stride) : static_cast<int64_t>(stride))
        : static_cast<int64_t>(effCodedW);
    if (absStrideI < static_cast<int64_t>(evenCropX) + static_cast<int64_t>(visW)) return false;
    const uint64_t absStride = static_cast<uint64_t>(absStrideI);

    // If a decoder emits a macroblock-padded buffer before signaling
    // MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED, infer the padded Y-plane
    // height when the sample length matches the exact 16-row macroblock size.
    if (effCodedH == visH && evenCropY == 0 && (visH % 16u) != 0 &&
        (static_cast<uint64_t>(len) * 2u) % (absStride * 3u) == 0) {
        const uint64_t storageH = (static_cast<uint64_t>(len) * 2u) / (absStride * 3u);
        const uint64_t mbAlignedH = (static_cast<uint64_t>(visH) + 15u) & ~15u;
        if (storageH == mbAlignedH) {
            effCodedH = static_cast<uint32_t>(storageH);
        }
    }

    const bool bottomUp = stride < 0;
    const uint64_t srcUvH = static_cast<uint64_t>(effCodedH) / 2u;
    const uint64_t uvCropY = static_cast<uint64_t>(evenCropY) / 2u;
    const uint64_t neededUvRows = bottomUp ? (srcUvH - uvCropY) : (uvCropY + static_cast<uint64_t>(visH) / 2u);
    const uint64_t yTotal = absStride * static_cast<uint64_t>(effCodedH);
    const uint64_t uvTotal = absStride * neededUvRows;
    if (yTotal > static_cast<uint64_t>(len) || uvTotal > static_cast<uint64_t>(len) - yTotal) {
        return false;
    }

    const size_t yBytes = static_cast<size_t>(visW) * visH;
    const size_t uvBytes = static_cast<size_t>(visW) * (visH / 2u);
    const size_t totalBytes = yBytes + uvBytes;
    std::vector<uint8_t> localScratch;
    std::vector<uint8_t>& tight = scratchNv12 ? *scratchNv12 : localScratch;
    tight.resize(totalBytes);
    if (!NormalizeNv12Buffer(
            data, len, visW, visH, effCodedW, effCodedH, static_cast<LONG>(stride),
            evenCropX, evenCropY, tight.data(), totalBytes)) {
        return false;
    }

    out.y.resize(yBytes);
    out.uv.resize(uvBytes);
    std::memcpy(out.y.data(), tight.data(), yBytes);
    std::memcpy(out.uv.data(), tight.data() + yBytes, uvBytes);
    out.width = visW;
    out.height = visH;
    out.valid = true;
    return true;
}

void CameraFrameReader::InspectCurrentType() {
    if (!reader) return;
    ComPtr<IMFMediaType> cur;
    if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) && cur) {
        UINT32 visW = width;
        UINT32 visH = height;
        InspectMfVideoType(cur.Get(), codedW, codedH, stride, cropX, cropY, visW, visH);
        const UINT32 alignedW = visW & ~1u;
        const UINT32 alignedH = visH & ~1u;
        if (alignedW >= 2 && alignedH >= 2) {
            width = alignedW;
            height = alignedH;
        }
        UINT32 fpsNum = 0, fpsDen = 1;
        if (SUCCEEDED(MFGetAttributeRatio(cur.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) &&
            fpsNum > 0 && fpsDen > 0) {
            nominalFrameDur = static_cast<LONGLONG>(
                static_cast<double>(kHnsPerSecond) * fpsDen / fpsNum);
        }
    }
}

bool CameraFrameReader::Open(const std::filesystem::path& p, std::string& error) {
    reader.Reset();
    pending.Reset();
    latest = CameraFrameStore{};
    width = height = codedW = codedH = cropX = cropY = 0;
    stride = 0;
    nominalFrameDur = 0;
    eos = false;

    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 2);
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    HRESULT hr = MFCreateSourceReaderFromURL(p.wstring().c_str(), attrs.Get(), &reader);
    if (FAILED(hr) || !reader) {
        error = "无法打开摄像头轨：" + FormatHResult(hr);
        return false;
    }
    ComPtr<IMFMediaType> nativeVid;
    if (FAILED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nativeVid)) || !nativeVid) {
        error = "摄像头轨缺少可解码视频流";
        return false;
    }
    MFGetAttributeSize(nativeVid.Get(), MF_MT_FRAME_SIZE, &width, &height);
    MFVideoArea natArea{};
    UINT32 natAreaSize = 0;
    if (SUCCEEDED(nativeVid->GetBlob(
            MF_MT_MINIMUM_DISPLAY_APERTURE,
            reinterpret_cast<UINT8*>(&natArea), sizeof(natArea), &natAreaSize)) &&
        natAreaSize == sizeof(natArea) && natArea.Area.cx >= 2 && natArea.Area.cy >= 2) {
        cropX = static_cast<UINT32>(std::max<INT32>(0, natArea.OffsetX.value)) & ~1u;
        cropY = static_cast<UINT32>(std::max<INT32>(0, natArea.OffsetY.value)) & ~1u;
        width = static_cast<UINT32>(natArea.Area.cx);
        height = static_cast<UINT32>(natArea.Area.cy);
    }
    UINT32 natFpsNum = 0, natFpsDen = 1;
    if (SUCCEEDED(MFGetAttributeRatio(nativeVid.Get(), MF_MT_FRAME_RATE, &natFpsNum, &natFpsDen)) &&
        natFpsNum > 0 && natFpsDen > 0) {
        nominalFrameDur = static_cast<LONGLONG>(
            static_cast<double>(kHnsPerSecond) * natFpsDen / natFpsNum);
    }
    nativeVid.Reset();

    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    ComPtr<IMFMediaType> decType;
    MFCreateMediaType(&decType);
    decType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    decType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, decType.Get());
    if (FAILED(hr)) {
        error = "无法将摄像头轨解码为 NV12：" + FormatHResult(hr);
        return false;
    }
    InspectCurrentType();
    width &= ~1u;
    height &= ~1u;
    if (width < 2 || height < 2) {
        error = "摄像头轨分辨率无效";
        return false;
    }
    if (nominalFrameDur <= 0) nominalFrameDur = kHnsPerSecond / 30;
    lastTargetTs = -1;
    primed = false;
    return true;
}

bool CameraFrameReader::ReadNext() {
    if (eos || !reader) {
        pending.Reset();
        return false;
    }
    while (true) {
        DWORD streamIdx = 0;
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        const HRESULT hr = reader->ReadSample(
            MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &streamIdx, &flags, &ts, &sample);
        if (FAILED(hr)) {
            eos = true;
            pending.Reset();
            return false;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            InspectCurrentType();
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            eos = true;
            pending.Reset();
            return false;
        }
        if (!sample) continue;
        pending = sample;
        pendingTs = ts;
        return true;
    }
}

bool CameraFrameReader::StoreSample(IMFSample* sample) {
    if (!sample || width < 2 || height < 2) return false;
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return false;
    BYTE* data = nullptr;
    DWORD len = 0;
    if (FAILED(buf->Lock(&data, nullptr, &len)) || !data) return false;
    const bool ok = StoreNv12PlanesFromApertureSample(
        data, static_cast<size_t>(len),
        width, height, codedW, codedH, static_cast<int32_t>(stride), cropX, cropY,
        latest, &scratchNv12);
    buf->Unlock();
    return ok;
}

bool CameraFrameReader::AdvanceTo(LONGLONG targetTs) {
    if (!pending && !eos) ReadNext();
    bool updated = false;
    // First frame after opening or seeking: software encoders stamp the first
    // frame of a file one frame late, so a target at the start of the track
    // lies before it. Show that frame anyway -- SourceVideoReader::FrameAt
    // does the same for the screen picture -- instead of no picture at all
    // (or, after a jump back, the frame from before the jump) while the
    // screen already shows its first frame.
    if (pending && !primed) {
        primed = true;
        if (StoreSample(pending.Get())) updated = true;
        pending.Reset();
        ReadNext();
    }
    while (pending && pendingTs <= targetTs + nominalFrameDur / 2) {
        if (StoreSample(pending.Get())) updated = true;
        pending.Reset();
        if (!ReadNext()) break;
    }
    return updated;
}

bool CameraFrameReader::AdvanceCameraTo(LONGLONG targetTs) {
    const LONGLONG tolerance = nominalFrameDur > 0 ? nominalFrameDur : kHnsPerSecond / 30;
    // Backward target: reposition one frame ahead of the wanted one, so the
    // following forward pass lands on the newest frame <= target + tolerance
    // exactly like a stream that never moved past it.
    if (lastTargetTs >= 0 && targetTs < lastTargetTs - tolerance) {
        SeekTo(std::max<LONGLONG>(0, targetTs - tolerance));
    }
    lastTargetTs = targetTs;
    return AdvanceTo(targetTs);
}

void CameraFrameReader::SeekTo(LONGLONG targetTs) {
    if (!reader) return;
    PROPVARIANT pos;
    PropVariantInit(&pos);
    pos.vt = VT_I8;
    pos.hVal.QuadPart = std::max<LONGLONG>(0, targetTs);
    reader->SetCurrentPosition(GUID_NULL, pos);
    PropVariantClear(&pos);
    pending.Reset();
    eos = false;
    lastTargetTs = -1;
    primed = false;
}

bool HasCameraFrame(const CameraFrameReader& cam) { return cam.latest.valid; }

// ---------------------------------------------------------------------------
// Output naming
// ---------------------------------------------------------------------------

std::string SanitizeExportStem(const std::string& rawName) {
    std::string filtered;
    filtered.reserve(rawName.size());
    for (unsigned char c : rawName) {
        if (c < 0x20u || c == 0x7Fu) {
            filtered.push_back('_');
            continue;
        }
        switch (c) {
            case '/': case '\\': case ':': case '*': case '?':
            case '"': case '<': case '>': case '|':
                filtered.push_back('_');
                break;
            default:
                filtered.push_back(static_cast<char>(c));
                break;
        }
    }
    // Collapse dot runs of length >= 2 ("..", "...") so the stem can never be
    // a relative traversal segment or resolve to a parent directory.
    std::string collapsed;
    collapsed.reserve(filtered.size());
    for (size_t i = 0; i < filtered.size();) {
        if (filtered[i] == '.') {
            size_t j = i;
            while (j < filtered.size() && filtered[j] == '.') ++j;
            if (j - i >= 2) {
                collapsed.push_back('_');
            } else {
                collapsed.push_back('.');
            }
            i = j;
        } else {
            collapsed.push_back(filtered[i]);
            ++i;
        }
    }
    auto trimEnds = [](std::string& s) {
        size_t b = 0;
        while (b < s.size() && (s[b] == '.' || s[b] == ' ')) ++b;
        size_t e = s.size();
        while (e > b && (s[e - 1] == '.' || s[e - 1] == ' ')) --e;
        s = s.substr(b, e - b);
    };
    trimEnds(collapsed);
    // Truncate to ~120 bytes without splitting a UTF-8 code point.
    constexpr size_t kMaxStemBytes = 120;
    if (collapsed.size() > kMaxStemBytes) {
        size_t cut = 0;
        while (cut < collapsed.size()) {
            const unsigned char lead = static_cast<unsigned char>(collapsed[cut]);
            size_t len = 1;
            if ((lead & 0xE0u) == 0xC0u) len = 2;
            else if ((lead & 0xF0u) == 0xE0u) len = 3;
            else if ((lead & 0xF8u) == 0xF0u) len = 4;
            if (cut + len > kMaxStemBytes) break;
            cut += len;
        }
        collapsed.resize(cut);
        trimEnds(collapsed);
    }
    if (collapsed.empty()) return "MortalSC_Export";
    return collapsed;
}

Result<std::string> ResolveExportOutputPath(
    const std::string& projectDirUtf8,
    const std::string& manifestName,
    const std::string& requestedPathUtf8,
    const wchar_t* extension)
{
    std::filesystem::path target;
    const std::wstring ext = extension && *extension ? extension : L".mp4";
    auto exportStem = [&]() -> std::string {
        const std::filesystem::path projectPath = PathFromUtf8(projectDirUtf8);
        std::string raw = manifestName.empty() ? PathToUtf8(projectPath.stem()) : manifestName;
        return SanitizeExportStem(raw);
    };
    auto stemPath = [&]() {
        std::filesystem::path stem(PathFromUtf8(exportStem()));
        stem += ext;
        return stem;
    };
    if (requestedPathUtf8.empty()) {
        const std::filesystem::path projectPath = PathFromUtf8(projectDirUtf8);
        target = projectPath.parent_path() / stemPath();
    } else {
        const bool trailingSep = requestedPathUtf8.back() == '/' || requestedPathUtf8.back() == '\\';
        std::filesystem::path p = PathFromUtf8(requestedPathUtf8);
        std::error_code ec;
        if (trailingSep || std::filesystem::is_directory(p, ec)) {
            target = p / stemPath();
        } else {
            target = p;
            std::wstring have = target.extension().wstring();
            for (auto& c : have) {
                if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
            }
            if (have != ext) {
                target.replace_extension(ext);
            }
        }
    }
    return Result<std::string>::Success(PathToUtf8(target));
}

// ---------------------------------------------------------------------------
// v0.8: CPU NV12 letterbox scaler
// ---------------------------------------------------------------------------

namespace {

inline double SampleBilinear(const uint8_t* plane, uint32_t pw, uint32_t ph, double x, double y) {
    const double cx = std::clamp(x, 0.0, static_cast<double>(pw) - 1.0);
    const double cy = std::clamp(y, 0.0, static_cast<double>(ph) - 1.0);
    const uint32_t x0 = static_cast<uint32_t>(cx);
    const uint32_t y0 = static_cast<uint32_t>(cy);
    const uint32_t x1 = std::min<uint32_t>(x0 + 1, pw - 1);
    const uint32_t y1 = std::min<uint32_t>(y0 + 1, ph - 1);
    const double fx = cx - static_cast<double>(x0);
    const double fy = cy - static_cast<double>(y0);
    const double p00 = plane[static_cast<size_t>(y0) * pw + x0];
    const double p10 = plane[static_cast<size_t>(y0) * pw + x1];
    const double p01 = plane[static_cast<size_t>(y1) * pw + x0];
    const double p11 = plane[static_cast<size_t>(y1) * pw + x1];
    return (p00 * (1.0 - fx) + p10 * fx) * (1.0 - fy) + (p01 * (1.0 - fx) + p11 * fx) * fy;
}

// Precomputed source -> destination mapping for one letterboxed plane pair.
struct LetterboxMap {
    // Destination rectangle (even-aligned so chroma stays 2x2 coherent).
    uint32_t dstX = 0;
    uint32_t dstY = 0;
    uint32_t dstW = 0;
    uint32_t dstH = 0;
    // Per destination column/row: source center coordinate.
    std::vector<double> sx;
    std::vector<double> sy;
    bool identity = false;
};

// The destination rectangle rule shared by ScaleNv12Letterbox and
// LetterboxDstRect(): aspect-fit, even-aligned, centred, never below 2x2.
void ComputeLetterboxDst(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh,
                         uint32_t& dstX, uint32_t& dstY, uint32_t& dstW, uint32_t& dstH) {
    if (sw == dw && sh == dh) {
        dstX = 0;
        dstY = 0;
        dstW = dw;
        dstH = dh;
        return;
    }
    const double srcAspect = static_cast<double>(sw) / static_cast<double>(sh);
    const double dstAspect = static_cast<double>(dw) / static_cast<double>(dh);
    uint32_t fitW = dw;
    uint32_t fitH = dh;
    if (srcAspect > dstAspect) {
        fitH = static_cast<uint32_t>(std::clamp<long long>(
            std::llround(static_cast<double>(dw) / srcAspect), 2, static_cast<long long>(dh)));
        fitW = dw;
    } else {
        fitW = static_cast<uint32_t>(std::clamp<long long>(
            std::llround(static_cast<double>(dh) * srcAspect), 2, static_cast<long long>(dw)));
        fitH = dh;
    }
    fitW &= ~1u;
    fitH &= ~1u;
    if (fitW < 2) fitW = 2;
    if (fitH < 2) fitH = 2;
    dstW = fitW;
    dstH = fitH;
    dstX = (dw - fitW) / 2u & ~1u;
    dstY = (dh - fitH) / 2u & ~1u;
}

LetterboxMap BuildLetterboxMap(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) {
    LetterboxMap m{};
    ComputeLetterboxDst(sw, sh, dw, dh, m.dstX, m.dstY, m.dstW, m.dstH);
    if (sw == dw && sh == dh) {
        m.identity = true;
        return m;
    }
    m.sx.resize(m.dstW);
    m.sy.resize(m.dstH);
    for (uint32_t x = 0; x < m.dstW; ++x) {
        m.sx[x] = (static_cast<double>(x) + 0.5) * static_cast<double>(sw) / static_cast<double>(m.dstW) - 0.5;
    }
    for (uint32_t y = 0; y < m.dstH; ++y) {
        m.sy[y] = (static_cast<double>(y) + 0.5) * static_cast<double>(sh) / static_cast<double>(m.dstH) - 0.5;
    }
    return m;
}

} // namespace

FittedRect LetterboxDstRect(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) noexcept {
    FittedRect r{};
    if (sw < 2 || sh < 2 || dw < 2 || dh < 2) return r;
    uint32_t x = 0;
    uint32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    ComputeLetterboxDst(sw, sh, dw, dh, x, y, w, h);
    r.left = static_cast<int32_t>(x);
    r.top = static_cast<int32_t>(y);
    r.right = static_cast<int32_t>(x + w);
    r.bottom = static_cast<int32_t>(y + h);
    return r;
}

void FillNv12Black(uint8_t* dst, size_t dstBytes, uint32_t width, uint32_t height) {
    if (!dst || width < 2 || height < 2) return;
    const size_t yBytes = static_cast<size_t>(width) * height;
    const size_t uvBytes = static_cast<size_t>(width) * (height / 2);
    if (dstBytes < yBytes + uvBytes) return;
    std::memset(dst, 16, yBytes);
    std::memset(dst + yBytes, 128, uvBytes);
}

bool ScaleNv12Letterbox(
    const uint8_t* src,
    uint32_t sw,
    uint32_t sh,
    uint8_t* dst,
    size_t dstBytes,
    uint32_t dw,
    uint32_t dh)
{
    if (!src || !dst || sw < 2 || sh < 2 || dw < 2 || dh < 2) return false;
    if ((sw & 1u) || (sh & 1u) || (dw & 1u) || (dh & 1u)) return false;
    const size_t dstTotal = static_cast<size_t>(dw) * dh * 3u / 2u;
    if (dstBytes < dstTotal) return false;

    const LetterboxMap m = BuildLetterboxMap(sw, sh, dw, dh);
    if (m.identity) {
        std::memcpy(dst, src, static_cast<size_t>(sw) * sh * 3u / 2u);
        return true;
    }

    FillNv12Black(dst, dstBytes, dw, dh);

    const size_t dstYBytes = static_cast<size_t>(dw) * dh;
    uint8_t* dstY = dst;
    uint8_t* dstUv = dst + dstYBytes;
    const uint8_t* srcUv = src + static_cast<size_t>(sw) * sh;
    const uint32_t suvW = sw / 2;
    const uint32_t suvH = sh / 2;

    // Luma: bilinear.
    for (uint32_t y = 0; y < m.dstH; ++y) {
        const double sy = m.sy[y];
        uint8_t* row = dstY + static_cast<size_t>(m.dstY + y) * dw + m.dstX;
        for (uint32_t x = 0; x < m.dstW; ++x) {
            row[x] = static_cast<uint8_t>(std::clamp<long>(std::lround(
                SampleBilinear(src, sw, sh, m.sx[x], sy)), 0, 255));
        }
    }
    // Chroma: bilinear on the half-resolution interleaved plane (row stride = sw
    // bytes; Cb at even byte offsets, Cr at odd).
    const uint32_t duvW = m.dstW / 2;
    const uint32_t duvH = m.dstH / 2;
    for (uint32_t y = 0; y < duvH; ++y) {
        const double sy = (static_cast<double>(y) + 0.5) * static_cast<double>(suvH) /
            static_cast<double>(duvH) - 0.5;
        uint8_t* row = dstUv + static_cast<size_t>(m.dstY / 2 + y) * dw + m.dstX;
        for (uint32_t x = 0; x < duvW; ++x) {
            const double sx = (static_cast<double>(x) + 0.5) * static_cast<double>(suvW) /
                static_cast<double>(duvW) - 0.5;
            row[2 * x] = static_cast<uint8_t>(std::clamp<long>(std::lround(
                SampleNv12ChromaBilinear(srcUv, suvW, suvH, sw, 0, sx, sy)), 0, 255));
            row[2 * x + 1] = static_cast<uint8_t>(std::clamp<long>(std::lround(
                SampleNv12ChromaBilinear(srcUv, suvW, suvH, sw, 1, sx, sy)), 0, 255));
        }
    }
    return true;
}

} // namespace export_detail
} // namespace mortalsc
