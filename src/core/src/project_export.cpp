#include "mortalsc/project.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/config.h"
#include "mortalsc/mp4_duration.h"
#include "mortalsc/wav_writer.h"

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
#include <fstream>
#include <limits>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

constexpr uint32_t kOutAudioSampleRate = 48000;
constexpr uint32_t kOutAudioChannels = 2;
constexpr uint32_t kOutAudioBitsPerSample = 16;
constexpr uint32_t kOutAudioBlockAlign = kOutAudioChannels * (kOutAudioBitsPerSample / 8);
constexpr int64_t kHnsPerSecond = 10'000'000LL;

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

struct VideoStreamSpec {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fpsNum = 30;
    uint32_t fpsDen = 1;
    uint32_t bitrateMbps = 8;
};

struct ExportSink {
    ComPtr<IMFSinkWriter> writer;
    DWORD videoStreamIdx = 0;
    DWORD audioStreamIdx = 0;
    bool hasAudio = false;
};

ErrorInfo TryCreateExportSink(
    const std::wstring& wideOutPath,
    const VideoStreamSpec& vspec,
    bool hasAudio,
    bool enableHardwareTransforms,
    ExportSink& out)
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

    ComPtr<IMFMediaType> videoOutType;
    MFCreateMediaType(&videoOutType);
    videoOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoOutType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    videoOutType->SetUINT32(MF_MT_AVG_BITRATE, vspec.bitrateMbps * 1'000'000u);
    videoOutType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(videoOutType.Get(), MF_MT_FRAME_SIZE, vspec.width, vspec.height);
    MFSetAttributeRatio(videoOutType.Get(), MF_MT_FRAME_RATE, vspec.fpsNum, vspec.fpsDen);
    MFSetAttributeRatio(videoOutType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    videoOutType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    videoOutType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    videoOutType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    videoOutType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    videoOutType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    hr = out.writer->AddStream(videoOutType.Get(), &out.videoStreamIdx);
    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::EncoderUnavailable, "添加 H.264 视频输出流失败：" + FormatHResult(hr), hr);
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

        hr = out.writer->AddStream(audioOutType.Get(), &out.audioStreamIdx);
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

        hr = out.writer->SetInputMediaType(out.audioStreamIdx, audioInType.Get(), nullptr);
        if (FAILED(hr)) {
            return ErrorInfo::Make(ErrorCode::MediaFoundationError, "配置 PCM 音频输入格式失败：" + FormatHResult(hr), hr);
        }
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

// Chunk-aware WAV PCM reader that converts arbitrary PCM/float WAV sources to
// 48 kHz stereo 16-bit and applies manifest clock alignment:
//   projectTime = (trackTime - offset100ns) / sourceTimeScale
// so at output frame n: sourceFrame = (n/48000 * scale + offsetSec) * srcRate.
struct WavPcmReader {
    std::ifstream ifs;
    uint16_t formatTag = 0;
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;
    uint16_t blockAlign = 0;
    uint64_t dataOffset = 0;
    uint64_t srcFrames = 0;
    double sourceTimeScale = 1.0;
    int64_t offset100ns = 0;

    std::vector<int16_t> cache; // interleaved stereo frames starting at cacheBaseFrame
    uint64_t cacheBaseFrame = 0;
    double nextSrcPos = 0.0;
    double stepPerOutFrame = 1.0;
    uint64_t outFramesProduced = 0;
    bool exhausted = false;
    std::string error;

    bool Open(const std::filesystem::path& p, double scale, int64_t offset) {
        const WavInfo info = ParseWavFileInfo(PathToUtf8(p));
        if (!info.valid) {
            error = info.error.empty() ? "无法解析 WAV 文件" : info.error;
            return false;
        }
        if (info.formatTag != 1 && info.formatTag != 3) {
            error = "不支持的 WAV 编码格式（仅支持 PCM/float）";
            return false;
        }
        if (info.formatTag == 3 && info.bitsPerSample != 32) {
            error = "不支持的 WAV 浮点位深";
            return false;
        }
        if (info.formatTag == 1 &&
            info.bitsPerSample != 8 && info.bitsPerSample != 16 &&
            info.bitsPerSample != 24 && info.bitsPerSample != 32) {
            error = "不支持的 WAV PCM 位深";
            return false;
        }
        if (info.channels == 0 || info.sampleRate == 0 || info.blockAlign == 0) {
            error = "WAV 音频参数无效";
            return false;
        }
        const uint64_t effective = info.effectiveDataSize;
        if (effective == 0) {
            error = "WAV 音频轨为空（0 帧）";
            return false;
        }
        formatTag = info.formatTag;
        channels = info.channels;
        sampleRate = info.sampleRate;
        bitsPerSample = info.bitsPerSample;
        blockAlign = info.blockAlign;
        dataOffset = info.dataOffset;
        srcFrames = effective / blockAlign;
        if (srcFrames == 0) {
            error = "WAV 音频轨为空（0 帧）";
            return false;
        }
        sourceTimeScale = (std::isfinite(scale) && scale > 0.0) ? scale : 1.0;
        offset100ns = offset;
        ifs.open(p, std::ios::binary);
        if (!ifs.is_open()) {
            error = "无法打开 WAV 文件";
            return false;
        }
        stepPerOutFrame = sourceTimeScale * static_cast<double>(sampleRate) / 48000.0;
        const double offsetSec = static_cast<double>(offset100ns) / 1e7;
        nextSrcPos = offsetSec * static_cast<double>(sampleRate);
        outFramesProduced = 0;
        cache.clear();
        cacheBaseFrame = 0;
        exhausted = false;
        return true;
    }

    bool IsExhausted() const { return exhausted; }
    uint64_t SourceFrames() const { return srcFrames; }
    double SourceDurationSec() const {
        return sampleRate > 0 ? static_cast<double>(srcFrames) / static_cast<double>(sampleRate) : 0.0;
    }

    void ConvertFrame(const uint8_t* p, int16_t* outL, int16_t* outR) const {
        auto readChannel = [&](uint16_t c) -> double {
            const uint8_t* q = p + static_cast<size_t>(c) * (bitsPerSample / 8);
            if (formatTag == 3) {
                float f = 0.0f;
                std::memcpy(&f, q, 4);
                if (!std::isfinite(f)) f = 0.0f;
                return std::clamp(static_cast<double>(f), -1.0, 1.0);
            }
            switch (bitsPerSample) {
                case 8:
                    return (static_cast<double>(q[0]) - 128.0) / 128.0;
                case 16: {
                    int16_t s = 0;
                    std::memcpy(&s, q, 2);
                    return static_cast<double>(s) / 32768.0;
                }
                case 24: {
                    int32_t s = static_cast<int32_t>(q[0]) |
                                (static_cast<int32_t>(q[1]) << 8) |
                                (static_cast<int32_t>(q[2]) << 16);
                    if (s & 0x800000) s |= ~0xFFFFFF;
                    return static_cast<double>(s) / 8388608.0;
                }
                case 32: {
                    int32_t s = 0;
                    std::memcpy(&s, q, 4);
                    return static_cast<double>(s) / 2147483648.0;
                }
                default:
                    return 0.0;
            }
        };
        double l = 0.0;
        double r = 0.0;
        if (channels == 1) {
            l = r = readChannel(0);
        } else {
            l = readChannel(0);
            r = readChannel(1);
        }
        *outL = static_cast<int16_t>(std::clamp<long>(std::lround(l * 32767.0), -32768, 32767));
        *outR = static_cast<int16_t>(std::clamp<long>(std::lround(r * 32767.0), -32768, 32767));
    }

    bool EnsureRange(uint64_t first, uint64_t needFrames) {
        const uint64_t have = static_cast<uint64_t>(cache.size() / kOutAudioChannels);
        if (first >= cacheBaseFrame && first + needFrames <= cacheBaseFrame + have) {
            return true;
        }
        if (first >= srcFrames) return false;
        cacheBaseFrame = first;
        cache.clear();
        uint64_t want = std::max<uint64_t>(needFrames, 4096);
        if (want > srcFrames - first) want = srcFrames - first;
        if (blockAlign == 0) return false;
        std::vector<uint8_t> raw(static_cast<size_t>(want) * blockAlign);
        ifs.clear();
        const uint64_t byteOffset = dataOffset + first * blockAlign;
        ifs.seekg(static_cast<std::streamoff>(byteOffset));
        ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
        const std::streamsize got = ifs.gcount();
        if (got <= 0) return false;
        const uint64_t frames = static_cast<uint64_t>(got) / blockAlign;
        cache.resize(static_cast<size_t>(frames) * kOutAudioChannels);
        for (uint64_t i = 0; i < frames; ++i) {
            ConvertFrame(
                raw.data() + static_cast<size_t>(i) * blockAlign,
                &cache[static_cast<size_t>(i) * kOutAudioChannels],
                &cache[static_cast<size_t>(i) * kOutAudioChannels + 1]);
        }
        return frames > 0;
    }

    // Produces the next maxFrames output frames (48 kHz stereo 16-bit) on the
    // project timeline, applying offset100ns and sourceTimeScale.
    uint32_t ReadFrames(int16_t* out, uint32_t maxFrames) {
        if (!ifs.is_open() || maxFrames == 0) return 0;
        std::memset(out, 0, static_cast<size_t>(maxFrames) * kOutAudioChannels * sizeof(int16_t));
        if (exhausted) return 0;
        const double srcRate = static_cast<double>(sampleRate);
        for (uint32_t n = 0; n < maxFrames; ++n) {
            const double sp = nextSrcPos;
            if (sp >= 0.0) {
                if (static_cast<uint64_t>(std::floor(sp)) < srcFrames) {
                    const uint64_t i0 = static_cast<uint64_t>(std::floor(sp));
                    const double frac = sp - static_cast<double>(i0);
                    uint64_t i1 = i0;
                    double f = 0.0;
                    if (frac > 1e-9 && i0 + 1 < srcFrames) {
                        i1 = i0 + 1;
                        f = frac;
                    }
                    const uint64_t count = i1 - i0 + 1;
                    if (EnsureRange(i0, count)) {
                        const uint64_t availFrames = static_cast<uint64_t>(cache.size() / kOutAudioChannels);
                        const int16_t l0 = cache[0];
                        const int16_t r0 = cache[1];
                        int16_t l1 = l0;
                        int16_t r1 = r0;
                        if (i1 != i0 && availFrames > 1) {
                            l1 = cache[2];
                            r1 = cache[3];
                        }
                        const double l = static_cast<double>(l0) * (1.0 - f) + static_cast<double>(l1) * f;
                        const double r = static_cast<double>(r0) * (1.0 - f) + static_cast<double>(r1) * f;
                        out[n * kOutAudioChannels] =
                            static_cast<int16_t>(std::clamp<long>(std::lround(l), -32768, 32767));
                        out[n * kOutAudioChannels + 1] =
                            static_cast<int16_t>(std::clamp<long>(std::lround(r), -32768, 32767));
                    }
                }
            }
            nextSrcPos += stepPerOutFrame;
            ++outFramesProduced;
        }
        if (nextSrcPos >= static_cast<double>(srcFrames)) {
            exhausted = true;
        }
        return maxFrames;
    }
};

// ---------------------------------------------------------------------------
// Camera PiP compositing for one-click project export (CPU NV12 patch).
// ---------------------------------------------------------------------------
struct CameraFrameStore {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> y;  // width*height
    std::vector<uint8_t> uv; // width*height/2 (interleaved CbCr)
    bool valid = false;
};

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

void CompositeCameraPipNv12(
    uint8_t* dst, uint32_t outW, uint32_t outH,
    const CameraFrameStore& cam,
    const PipLayout& pip,
    bool mirror)
{
    if (!dst || !cam.valid || cam.width < 2 || cam.height < 2 || pip.width < 8 || pip.height < 8) return;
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
    uint8_t* dstUv = dst + static_cast<size_t>(outW) * outH;

    const int32_t x0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(cx - r - 1.0)));
    const int32_t x1 = std::min<int32_t>(static_cast<int32_t>(outW) - 1, static_cast<int32_t>(std::ceil(cx + r + 1.0)));
    const int32_t y0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(cy - r - 1.0)));
    const int32_t y1 = std::min<int32_t>(static_cast<int32_t>(outH) - 1, static_cast<int32_t>(std::ceil(cy + r + 1.0)));

    for (int32_t dy = y0; dy <= y1; ++dy) {
        for (int32_t dx = x0; dx <= x1; ++dx) {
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
            const double camUv = SamplePlaneBilinear(uvPlane, uvW, uvH, uvStride,
                std::max(0.0, camX * 0.5 - 0.5), std::max(0.0, camY * 0.5 - 0.5));
            const double camU = SamplePlaneBilinear(uvPlane + 1, uvW, uvH, uvStride,
                std::max(0.0, camX * 0.5 - 0.5), std::max(0.0, camY * 0.5 - 0.5));

            // Blend in RGB against the current screen pixel.
            const size_t yi = static_cast<size_t>(dy) * outW + dx;
            const size_t uvi = static_cast<size_t>(outW) * outH +
                static_cast<size_t>(dy / 2) * outW + static_cast<size_t>(dx / 2) * 2;
            double cr = 0, cg = 0, cb = 0;
            YuvToRgb(camYv, camUv, camU, cr, cg, cb);
            double sr = 0, sg = 0, sb = 0;
            YuvToRgb(dstY[yi], dstUv[uvi], dstUv[uvi + 1], sr, sg, sb);
            const double rOut = sr * (1.0 - alpha) + cr * alpha;
            const double gOut = sg * (1.0 - alpha) + cg * alpha;
            const double bOut = sb * (1.0 - alpha) + cb * alpha;
            double yo = 0, uo = 0, vo = 0;
            RgbToYuv(rOut, gOut, bOut, yo, uo, vo);
            dstY[yi] = static_cast<uint8_t>(std::lround(yo));
            if ((dx & 1) == 0 && (dy & 1) == 0) {
                dstUv[uvi] = static_cast<uint8_t>(std::lround(uo));
                dstUv[uvi + 1] = static_cast<uint8_t>(std::lround(vo));
            }
        }
    }
}

struct CameraFrameReader {
    ComPtr<IMFSourceReader> reader;
    uint32_t width = 0;
    uint32_t height = 0;
    LONG stride = 0;
    LONGLONG nominalFrameDur = 0;
    bool eos = false;
    ComPtr<IMFSample> pending;
    LONGLONG pendingTs = 0;
    CameraFrameStore latest;

    bool Open(const std::filesystem::path& p, std::string& error) {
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
        ComPtr<IMFMediaType> cur;
        if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) && cur) {
            MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &width, &height);
            UINT32 rawStride = 0;
            if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
                stride = static_cast<LONG>(rawStride);
            }
            UINT32 fpsNum = 30, fpsDen = 1;
            if (SUCCEEDED(MFGetAttributeRatio(cur.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) &&
                fpsNum > 0 && fpsDen > 0) {
                nominalFrameDur = static_cast<LONGLONG>(
                    static_cast<double>(kHnsPerSecond) * fpsDen / fpsNum);
            }
        }
        if (width < 2 || height < 2) {
            error = "摄像头轨分辨率无效";
            return false;
        }
        if (nominalFrameDur <= 0) nominalFrameDur = kHnsPerSecond / 30;
        return true;
    }

    bool ReadNext() {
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
                ComPtr<IMFMediaType> cur;
                if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) && cur) {
                    UINT32 nw = 0, nh = 0;
                    MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &nw, &nh);
                    if (nw >= 2 && nh >= 2) {
                        width = nw;
                        height = nh;
                    }
                    UINT32 rawStride = 0;
                    if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
                        stride = static_cast<LONG>(rawStride);
                    }
                }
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

    bool StoreSample(IMFSample* sample) {
        if (!sample || width < 2 || height < 2) return false;
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) return false;
        BYTE* data = nullptr;
        DWORD len = 0;
        if (FAILED(buf->Lock(&data, nullptr, &len)) || !data) return false;
        const size_t absStride = (stride != 0 ? static_cast<size_t>(std::abs(stride)) : width);
        const size_t yBytes = static_cast<size_t>(width) * height;
        const size_t uvBytes = static_cast<size_t>(width) * (height / 2);
        bool ok = false;
        if (len >= absStride * height + absStride * (height / 2)) {
            latest.y.resize(yBytes);
            latest.uv.resize(uvBytes);
            for (uint32_t y = 0; y < height; ++y) {
                std::memcpy(latest.y.data() + static_cast<size_t>(y) * width,
                            data + static_cast<size_t>(y) * absStride, width);
            }
            const uint8_t* srcUv = data + absStride * height;
            for (uint32_t y = 0; y < height / 2; ++y) {
                std::memcpy(latest.uv.data() + static_cast<size_t>(y) * width,
                            srcUv + static_cast<size_t>(y) * absStride, width);
            }
            ok = true;
        } else if (len >= yBytes + uvBytes) {
            latest.y.assign(data, data + yBytes);
            latest.uv.assign(data + yBytes, data + yBytes + uvBytes);
            ok = true;
        }
        buf->Unlock();
        if (ok) {
            latest.width = width;
            latest.height = height;
            latest.valid = true;
        }
        return ok;
    }

    // Advances the camera stream so the latest stored frame is the newest one
    // with timestamp <= targetTs + tolerance.
    bool AdvanceTo(LONGLONG targetTs) {
        if (!pending && !eos) ReadNext();
        bool updated = false;
        while (pending && pendingTs <= targetTs + nominalFrameDur / 2) {
            if (StoreSample(pending.Get())) updated = true;
            pending.Reset();
            if (!ReadNext()) break;
        }
        return updated;
    }
};

// Returns true when the pending/latest camera frame is aligned enough to draw.
bool HasCameraFrame(const CameraFrameReader& cam) { return cam.latest.valid; }

Result<std::string> ResolveExportOutputPath(
    const std::string& projectDirUtf8,
    const std::string& manifestName,
    const std::string& requestedPathUtf8)
{
    std::filesystem::path target;
    if (requestedPathUtf8.empty()) {
        const std::filesystem::path projectPath = PathFromUtf8(projectDirUtf8);
        std::string stem = manifestName.empty() ? PathToUtf8(projectPath.stem()) : manifestName;
        if (stem.empty()) stem = "MortalSC_Export";
        target = projectPath.parent_path() / PathFromUtf8(stem + ".mp4");
    } else {
        const bool trailingSep = requestedPathUtf8.back() == '/' || requestedPathUtf8.back() == '\\';
        std::filesystem::path p = PathFromUtf8(requestedPathUtf8);
        std::error_code ec;
        if (trailingSep || std::filesystem::is_directory(p, ec)) {
            const std::filesystem::path projectPath = PathFromUtf8(projectDirUtf8);
            std::string stem = manifestName.empty() ? PathToUtf8(projectPath.stem()) : manifestName;
            if (stem.empty()) stem = "MortalSC_Export";
            target = p / PathFromUtf8(stem + ".mp4");
        } else {
            target = p;
            std::wstring ext = target.extension().wstring();
            for (auto& c : ext) {
                if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
            }
            if (ext != L".mp4") {
                target.replace_extension(L".mp4");
            }
        }
    }
    return Result<std::string>::Success(PathToUtf8(target));
}

} // namespace

ProjectExportResult ExportProjectToMp4(
    const std::string& projectDirUtf8,
    const std::string& outputPathUtf8)
{
    ProjectExportResult res{};
    auto manifestRes = OpenProjectPackage(projectDirUtf8);
    if (!manifestRes.Ok()) {
        res.error = manifestRes.error;
        return res;
    }
    const ProjectManifest& manifest = manifestRes.value;
    const std::filesystem::path projectDir = PathFromUtf8(projectDirUtf8);
    const ProjectTrack* screenTrack = FindProjectTrack(manifest, ProjectTrackType::Screen);
    std::string screenRel = screenTrack ? screenTrack->path : std::string("tracks/screen.mp4");
    const std::filesystem::path screenPath = projectDir / PathFromUtf8(screenRel);
    std::error_code ec;
    if (!std::filesystem::exists(screenPath, ec) || !std::filesystem::is_regular_file(screenPath, ec)) {
        res.error = ErrorInfo::Make(ErrorCode::IoError, "工程缺少屏幕视频轨：" + PathToUtf8(screenPath));
        return res;
    }

    auto outRes = ResolveExportOutputPath(projectDirUtf8, manifest.name, outputPathUtf8);
    if (!outRes.Ok()) {
        res.error = outRes.error;
        return res;
    }
    const std::filesystem::path outputPath = PathFromUtf8(outRes.value);
    if (AreSameFilePath(PathToUtf8(screenPath), PathToUtf8(outputPath))) {
        res.error = ErrorInfo::Make(ErrorCode::InvalidArgument, "导出 MP4 路径不能与工程内视频轨相同。");
        return res;
    }
    if (outputPath.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(outputPath.parent_path()));
        if (!dirErr.Ok()) {
            res.error = dirErr;
            return res;
        }
    }

    struct AudioTrackEntry {
        std::filesystem::path path;
        double sourceTimeScale = 1.0;
        int64_t offset100ns = 0;
        std::string relPath;
    };
    std::vector<AudioTrackEntry> audioEntries;
    for (const auto& t : manifest.tracks) {
        if (!t.enabled) continue;
        if (t.type == ProjectTrackType::SystemAudio || t.type == ProjectTrackType::Microphone) {
            const std::filesystem::path ap = projectDir / PathFromUtf8(t.path);
            if (std::filesystem::exists(ap, ec) && std::filesystem::is_regular_file(ap, ec)) {
                AudioTrackEntry e{};
                e.path = ap;
                e.sourceTimeScale = t.sourceTimeScale;
                e.offset100ns = t.offset100ns;
                e.relPath = t.path;
                audioEntries.push_back(std::move(e));
            } else {
                res.warnings.push_back("音频轨文件缺失，已跳过：" + t.path);
            }
        }
    }

    const ProjectTrack* cameraTrack = FindProjectTrack(manifest, ProjectTrackType::Camera);
    std::filesystem::path cameraPath;
    bool cameraFileExists = false;
    if (cameraTrack && cameraTrack->enabled) {
        cameraPath = projectDir / PathFromUtf8(cameraTrack->path);
        cameraFileExists = std::filesystem::exists(cameraPath, ec) && std::filesystem::is_regular_file(cameraPath, ec);
        if (!cameraFileExists) {
            res.warnings.push_back("摄像头轨文件缺失，导出为无摄像头画面：" + cameraTrack->path);
        }
    }

    const std::filesystem::path tempPath = PathFromUtf8(outRes.value + ".partial.mp4");
    std::filesystem::remove(tempPath, ec);

    auto finalizeContainerDuration = [&](double durationSec) {
        Mp4DurationFinalizeResult fin = FinalizeMp4ContainerDurations(
            PathToUtf8(outputPath), durationSec, false);
        if (!fin.success) {
            res.warnings.push_back(
                "导出 MP4 容器时长规范化失败：" +
                (fin.error.empty() ? std::string("未知错误") : fin.error));
        }
    };

    auto finishAtomicReplace = [&]() -> bool {
        ErrorInfo repErr = ReplaceFileAtomically(PathToUtf8(tempPath), PathToUtf8(outputPath));
        if (!repErr.Ok()) {
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
            res.error = ErrorInfo::Make(ErrorCode::IoError, "写入导出 MP4 失败：" + repErr.message);
            return false;
        }
        return true;
    };

    auto doFastCopy = [&](bool hadAudioTracks) -> ProjectExportResult {
        std::filesystem::copy_file(screenPath, tempPath, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            res.error = ErrorInfo::Make(ErrorCode::IoError, "复制屏幕视频轨失败：" + ec.message());
            std::error_code rmEc;
            std::filesystem::remove(tempPath, rmEc);
            return res;
        }
        if (!finishAtomicReplace()) return res;
        {
            const Mp4DurationInfo copiedInfo = InspectMp4Durations(PathToUtf8(outputPath));
            double copiedDuration = 0.0;
            if (copiedInfo.hasMvhd && copiedInfo.movieTimescale > 0 && copiedInfo.movieDurationTicks > 0) {
                copiedDuration =
                    static_cast<double>(copiedInfo.movieDurationTicks) /
                    static_cast<double>(copiedInfo.movieTimescale);
            }
            finalizeContainerDuration(copiedDuration);
        }
        res.success = true;
        res.outputPath = PathToUtf8(outputPath);
        res.fileSizeBytes = std::filesystem::file_size(outputPath, ec);
        res.videoCopiedOnly = true;
        if (hadAudioTracks) {
            res.warnings.push_back("音频轨均为空或不可读取，已降级为直接复制纯视频 MP4。");
        } else {
            res.warnings.push_back("工程未包含系统音频/麦克风轨，已直接复制为纯视频 MP4。");
        }
        return res;
    };

    // Fast path: no audio/camera tracks -> copy the fragmented screen track directly as a
    // playable standard MP4 (fMP4 with moov before fragments).
    if (audioEntries.empty() && !cameraFileExists) {
        return doFastCopy(false);
    }

    // Full mux path: decode screen track -> H.264/AAC MP4, mixing WAV tracks on the fly.
    ScopedComMf mfGuard;
    ErrorInfo mfErr = mfGuard.Initialize();
    if (!mfErr.Ok()) {
        res.error = mfErr;
        return res;
    }

    ComPtr<IMFAttributes> readerAttrs;
    MFCreateAttributes(&readerAttrs, 2);
    readerAttrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(screenPath.wstring().c_str(), readerAttrs.Get(), &reader);
    if (FAILED(hr)) {
        res.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "无法打开工程屏幕视频轨：" + FormatHResult(hr),
            hr);
        return res;
    }

    ComPtr<IMFMediaType> nativeVid;
    hr = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nativeVid);
    if (FAILED(hr) || !nativeVid) {
        res.error = ErrorInfo::Make(ErrorCode::RuntimeError, "工程屏幕视频轨缺少可解码视频流。");
        return res;
    }
    UINT32 rawW = 0, rawH = 0;
    MFGetAttributeSize(nativeVid.Get(), MF_MT_FRAME_SIZE, &rawW, &rawH);
    if (rawW < 2 || rawH < 2) {
        res.error = ErrorInfo::Make(ErrorCode::RuntimeError, "工程屏幕视频轨分辨率无效。");
        return res;
    }
    VideoStreamSpec vspec{};
    const Dimensions aligned = AlignEvenDimensions(rawW, rawH);
    vspec.width = aligned.width;
    vspec.height = aligned.height;
    UINT32 fpsNum = 30, fpsDen = 1;
    if (SUCCEEDED(MFGetAttributeRatio(nativeVid.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen)) &&
        fpsNum > 0 && fpsDen > 0) {
        vspec.fpsNum = fpsNum;
        vspec.fpsDen = fpsDen;
    }
    const uint32_t approxFps = std::clamp(
        static_cast<uint32_t>(std::lround(static_cast<double>(vspec.fpsNum) / std::max(1u, vspec.fpsDen))),
        1u, 120u);
    vspec.bitrateMbps = ComputeTargetBitrateMbps(
        vspec.width, vspec.height, approxFps, QualityPreset::High, VideoCodec::H264, 0, false);

    reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    reader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    ComPtr<IMFMediaType> decVidType;
    MFCreateMediaType(&decVidType);
    decVidType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    decVidType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, decVidType.Get());
    if (FAILED(hr)) {
        res.error = ErrorInfo::Make(ErrorCode::MediaFoundationError, "无法将屏幕视频轨解码为 NV12：" + FormatHResult(hr), hr);
        return res;
    }
    UINT32 decodedW = vspec.width, decodedH = vspec.height;
    LONG decodedStride = static_cast<LONG>(vspec.width);
    {
        ComPtr<IMFMediaType> curVidType;
        if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curVidType)) && curVidType) {
            MFGetAttributeSize(curVidType.Get(), MF_MT_FRAME_SIZE, &decodedW, &decodedH);
            UINT32 rawStride = 0;
            if (SUCCEEDED(curVidType->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
                decodedStride = static_cast<LONG>(rawStride);
            }
            const Dimensions decAligned = AlignEvenDimensions(decodedW, decodedH);
            vspec.width = decAligned.width;
            vspec.height = decAligned.height;
        }
    }

    std::vector<WavPcmReader> readers;
    for (const auto& e : audioEntries) {
        WavPcmReader r;
        if (r.Open(e.path, e.sourceTimeScale, e.offset100ns)) {
            readers.push_back(std::move(r));
        } else {
            res.warnings.push_back("音频轨已跳过（" + r.error + "）：" + e.relPath);
        }
    }
    const bool hasAudio = !readers.empty();
    if (!hasAudio && !audioEntries.empty()) {
        res.warnings.push_back("所有音频轨均为空或不可读取，导出为纯视频。");
    }

    CameraFrameReader cameraReader;
    bool hasCamera = false;
    if (cameraFileExists) {
        std::string camOpenErr;
        if (cameraReader.Open(cameraPath, camOpenErr)) {
            hasCamera = true;
        } else {
            res.warnings.push_back(camOpenErr + "，导出为无摄像头画面。");
        }
    }
    if (!hasAudio && !hasCamera) {
        reader.Reset();
        return doFastCopy(!audioEntries.empty());
    }

    const PipLayout camPip = ComputePipLayout(
        vspec.width, vspec.height,
        ParsePipPosition(cameraTrack ? cameraTrack->pipPosition : std::string()),
        ParsePipSize(cameraTrack ? cameraTrack->pipSize : std::string()));
    const bool camMirror = cameraTrack ? cameraTrack->pipMirror : false;
    uint64_t cameraPipFrames = 0;

    ExportSink sink{};
    ErrorInfo sinkErr = TryCreateExportSink(tempPath.wstring(), vspec, hasAudio, true, sink);
    if (!sinkErr.Ok()) {
        sink.writer.Reset();
        std::filesystem::remove(tempPath, ec);
        sinkErr = TryCreateExportSink(tempPath.wstring(), vspec, hasAudio, false, sink);
    }
    if (!sinkErr.Ok()) {
        res.error = sinkErr;
        return res;
    }

    auto failExport = [&](ErrorInfo err) -> ProjectExportResult {
        sink.writer.Reset();
        reader.Reset();
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        res.error = std::move(err);
        return res;
    };

    const int64_t nominalFrameDur100ns = static_cast<int64_t>(std::llround(
        static_cast<double>(kHnsPerSecond) * static_cast<double>(vspec.fpsDen) /
        static_cast<double>(std::max(1u, vspec.fpsNum))));
    constexpr uint32_t kAudioChunkFrames = 960;
    std::vector<int16_t> audioChunk(kAudioChunkFrames * kOutAudioChannels);
    uint64_t audioFramesFed = 0;
    bool audioDone = !hasAudio;
    uint64_t videoFramesWritten = 0;
    int64_t lastVideoOutTs = -1;
    int64_t lastVideoEndTs = 0;

    auto feedAudioFor = [&](int64_t upToTs100ns) -> HRESULT {
        if (!hasAudio) return S_OK;
        while (true) {
            const int64_t chunkTs = static_cast<int64_t>(
                (audioFramesFed * kHnsPerSecond) / kOutAudioSampleRate);
            if (upToTs100ns >= 0 && chunkTs >= upToTs100ns) break;
            bool anyActive = false;
            for (const auto& r : readers) {
                if (!r.IsExhausted()) {
                    anyActive = true;
                    break;
                }
            }
            if (!anyActive) {
                audioDone = true;
                break;
            }
            std::fill(audioChunk.begin(), audioChunk.end(), 0);
            bool anyAudio = false;
            for (auto& r : readers) {
                if (r.IsExhausted()) continue;
                std::vector<int16_t> tmp(kAudioChunkFrames * kOutAudioChannels, 0);
                const uint32_t got = r.ReadFrames(tmp.data(), kAudioChunkFrames);
                if (got > 0) {
                    anyAudio = true;
                    for (size_t i = 0; i < static_cast<size_t>(got) * kOutAudioChannels; ++i) {
                        const int32_t sum = static_cast<int32_t>(audioChunk[i]) + static_cast<int32_t>(tmp[i]);
                        audioChunk[i] = static_cast<int16_t>(std::clamp(sum, -32768, 32767));
                    }
                }
            }
            if (!anyAudio) {
                audioDone = true;
                break;
            }
            const int64_t dur = static_cast<int64_t>(
                (static_cast<int64_t>(kAudioChunkFrames) * kHnsPerSecond) / kOutAudioSampleRate);
            ComPtr<IMFSample> aSample;
            HRESULT ahr = BuildPcmSample(audioChunk.data(), kAudioChunkFrames, chunkTs, dur, aSample);
            if (FAILED(ahr)) return ahr;
            ahr = sink.writer->WriteSample(sink.audioStreamIdx, aSample.Get());
            if (FAILED(ahr)) return ahr;
            audioFramesFed += kAudioChunkFrames;
        }
        return S_OK;
    };

    int64_t videoDurationTs = 0;
    bool videoDone = false;
    while (!videoDone) {
        DWORD streamIdx = 0;
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &streamIdx, &flags, &ts, &sample);
        if (FAILED(hr)) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "读取屏幕视频帧失败：" + FormatHResult(hr), hr));
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            videoDone = true;
            break;
        }
        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)) {
            ComPtr<IMFMediaType> curVidType;
            if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curVidType)) && curVidType) {
                MFGetAttributeSize(curVidType.Get(), MF_MT_FRAME_SIZE, &decodedW, &decodedH);
                UINT32 rawStride = 0;
                if (SUCCEEDED(curVidType->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
                    decodedStride = static_cast<LONG>(rawStride);
                }
            }
        }
        if (!sample) continue;

        LONGLONG sampleDur = 0;
        if (FAILED(sample->GetSampleDuration(&sampleDur)) || sampleDur <= 0) {
            sampleDur = nominalFrameDur100ns;
        }
        int64_t outTs = std::max<int64_t>(0, ts);
        if (lastVideoOutTs >= 0 && outTs <= lastVideoOutTs) {
            outTs = lastVideoOutTs + 10'000LL;
        }
        if (hasAudio) {
            hr = feedAudioFor(outTs + sampleDur);
            if (FAILED(hr)) {
                return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "写入音频采样失败：" + FormatHResult(hr), hr));
            }
        }
        ComPtr<IMFSample> cleanSample;
        hr = BuildCleanNv12Sample(sample.Get(), vspec.width, vspec.height, decodedW, decodedH, decodedStride,
            outTs, sampleDur, cleanSample);
        if (FAILED(hr) || !cleanSample) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "准备导出视频帧失败：" + FormatHResult(hr), hr));
        }
        if (hasCamera) {
            cameraReader.AdvanceTo(outTs);
            if (cameraReader.latest.valid) {
                ComPtr<IMFMediaBuffer> cleanBuf;
                if (SUCCEEDED(cleanSample->GetBufferByIndex(0, &cleanBuf)) && cleanBuf) {
                    BYTE* dstData = nullptr;
                    if (SUCCEEDED(cleanBuf->Lock(&dstData, nullptr, nullptr)) && dstData) {
                        CompositeCameraPipNv12(
                            dstData, vspec.width, vspec.height,
                            cameraReader.latest, camPip, camMirror);
                        cleanBuf->Unlock();
                        ++cameraPipFrames;
                    }
                }
            }
        }
        hr = sink.writer->WriteSample(sink.videoStreamIdx, cleanSample.Get());
        if (FAILED(hr)) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "写入导出视频帧失败：" + FormatHResult(hr), hr));
        }
        lastVideoOutTs = outTs;
        lastVideoEndTs = outTs + sampleDur;
        videoDurationTs = lastVideoEndTs;
        ++videoFramesWritten;
    }

    if (hasAudio && videoDurationTs > 0) {
        hr = feedAudioFor(std::numeric_limits<int64_t>::max());
        if (FAILED(hr)) {
            return failExport(ErrorInfo::Make(ErrorCode::MediaFoundationError, "写入尾部音频采样失败：" + FormatHResult(hr), hr));
        }
    }

    if (videoFramesWritten == 0) {
        return failExport(ErrorInfo::Make(ErrorCode::RuntimeError, "工程屏幕视频轨未解码出任何视频帧。"));
    }

    hr = sink.writer->Finalize();
    sink.writer.Reset();
    reader.Reset();
    if (FAILED(hr)) {
        std::filesystem::remove(tempPath, ec);
        res.error = ErrorInfo::Make(ErrorCode::MediaFoundationError, "导出 MP4 收尾失败：" + FormatHResult(hr), hr);
        return res;
    }

    if (hasCamera && cameraPipFrames == 0) {
        res.warnings.push_back("摄像头轨未解码出任何可对齐的视频帧，已仅导出屏幕轨。");
    }
    if (hasAudio && audioFramesFed == 0) {
        res.warnings.push_back("音频轨未产生任何可写入的采样，导出结果不含音轨。");
    }

    if (!finishAtomicReplace()) return res;
    if (videoDurationTs > 0) {
        finalizeContainerDuration(static_cast<double>(videoDurationTs) / 1e7);
    }

    res.success = true;
    res.outputPath = PathToUtf8(outputPath);
    res.fileSizeBytes = std::filesystem::file_size(outputPath, ec);
    res.videoCopiedOnly = false;
    return res;
}

} // namespace mortalsc
