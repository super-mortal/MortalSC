#include "mortalsc/project.h"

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

struct WavPcmReader {
    std::ifstream ifs;
    uint64_t dataBytes = 0;
    uint64_t bytesRead = 0;

    bool Open(const std::filesystem::path& p) {
        ifs.open(p, std::ios::binary);
        if (!ifs.is_open()) return false;
        char hdr[44]{};
        ifs.read(hdr, 44);
        if (ifs.gcount() != 44) return false;
        if (std::memcmp(hdr, "RIFF", 4) != 0 || std::memcmp(hdr + 8, "WAVE", 4) != 0) return false;
        uint32_t dataSize = 0;
        std::memcpy(&dataSize, hdr + 40, 4);
        dataBytes = dataSize;
        return true;
    }

    uint32_t ReadFrames(int16_t* out, uint32_t maxFrames) {
        if (!ifs.is_open()) return 0;
        const uint64_t remaining = dataBytes > bytesRead ? (dataBytes - bytesRead) : 0;
        const uint32_t maxBytes = maxFrames * kOutAudioChannels * sizeof(int16_t);
        const uint32_t toRead = static_cast<uint32_t>(std::min<uint64_t>(remaining, maxBytes));
        const uint32_t aligned = toRead - (toRead % (kOutAudioChannels * sizeof(int16_t)));
        if (aligned == 0) return 0;
        ifs.read(reinterpret_cast<char*>(out), aligned);
        const std::streamsize got = ifs.gcount();
        if (got <= 0) return 0;
        bytesRead += static_cast<uint64_t>(got);
        return static_cast<uint32_t>(got) / (kOutAudioChannels * sizeof(int16_t));
    }
};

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

    std::vector<std::filesystem::path> audioPaths;
    for (const auto& t : manifest.tracks) {
        if (t.type == ProjectTrackType::SystemAudio || t.type == ProjectTrackType::Microphone) {
            const std::filesystem::path ap = projectDir / PathFromUtf8(t.path);
            if (std::filesystem::exists(ap, ec) && std::filesystem::is_regular_file(ap, ec)) {
                audioPaths.push_back(ap);
            }
        }
    }

    const std::filesystem::path tempPath = PathFromUtf8(outRes.value + ".partial.mp4");
    std::filesystem::remove(tempPath, ec);

    // Fast path: no audio tracks -> copy the fragmented screen track directly as a
    // playable standard MP4 (fMP4 with moov before fragments).
    if (audioPaths.empty()) {
        std::filesystem::copy_file(screenPath, tempPath, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            res.error = ErrorInfo::Make(ErrorCode::IoError, "复制屏幕视频轨失败：" + ec.message());
            return res;
        }
        std::filesystem::remove(outputPath, ec);
        ec.clear();
        std::filesystem::rename(tempPath, outputPath, ec);
        if (ec) {
            res.error = ErrorInfo::Make(ErrorCode::IoError, "写入导出 MP4 失败：" + ec.message());
            return res;
        }
        res.success = true;
        res.outputPath = PathToUtf8(outputPath);
        res.fileSizeBytes = std::filesystem::file_size(outputPath, ec);
        res.videoCopiedOnly = true;
        res.warnings.push_back("工程未包含系统音频/麦克风轨，已直接复制为纯视频 MP4。");
        return res;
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
    for (const auto& ap : audioPaths) {
        WavPcmReader r;
        if (r.Open(ap)) {
            readers.push_back(std::move(r));
        } else {
            res.warnings.push_back("音频轨无法读取，已跳过：" + PathToUtf8(ap));
        }
    }
    const bool hasAudio = !readers.empty();
    if (!hasAudio) {
        res.warnings.push_back("所有音频轨均不可读取，导出为纯视频。");
    }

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
            std::fill(audioChunk.begin(), audioChunk.end(), 0);
            bool anyAudio = false;
            for (auto& r : readers) {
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

    std::filesystem::remove(outputPath, ec);
    ec.clear();
    std::filesystem::rename(tempPath, outputPath, ec);
    if (ec) {
        res.error = ErrorInfo::Make(ErrorCode::IoError, "写入导出 MP4 失败：" + ec.message());
        return res;
    }

    res.success = true;
    res.outputPath = PathToUtf8(outputPath);
    res.fileSizeBytes = std::filesystem::file_size(outputPath, ec);
    res.videoCopiedOnly = false;
    return res;
}

} // namespace mortalsc
