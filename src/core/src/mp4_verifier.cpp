#include "mortalsc/mp4_verifier.h"
#include "mortalsc/mp4_duration.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <filesystem>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

std::string GuidToCodecName(const GUID& g) {
    if (g == MFVideoFormat_H264) return "H.264 (AVC)";
    if (g == MFVideoFormat_HEVC) return "HEVC (H.265)";
    if (g == MFVideoFormat_NV12) return "NV12";
    if (g == MFVideoFormat_RGB32) return "RGB32";
    if (g == MFAudioFormat_AAC) return "AAC";
    if (g == MFAudioFormat_PCM) return "PCM";
    wchar_t buf[64]{};
    StringFromGUID2(g, buf, 64);
    return WideToUtf8(buf);
}

} // namespace

MediaVerificationResult VerifyMp4File(const std::string& mp4PathUtf8) {
    MediaVerificationResult res{};
    res.filePath = mp4PathUtf8;

    const std::filesystem::path fsPath = PathFromUtf8(mp4PathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(fsPath, ec)) {
        res.error = ErrorInfo::Make(ErrorCode::IoError, "MP4 file does not exist: " + mp4PathUtf8);
        return res;
    }
    res.fileSizeBytes = std::filesystem::file_size(fsPath, ec);
    if (res.fileSizeBytes == 0) {
        res.error = ErrorInfo::Make(ErrorCode::IoError, "MP4 file is empty: " + mp4PathUtf8);
        return res;
    }

    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(comHr);

    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        if (comInit) CoUninitialize();
        res.error = ErrorInfo::Make(ErrorCode::MediaFoundationError, "MFStartup failed: " + FormatHResult(hr), hr);
        return res;
    }

    auto cleanup = [&]() {
        MFShutdown();
        if (comInit) CoUninitialize();
    };

    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 2);
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    const std::wstring widePath = fsPath.wstring();
    ComPtr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromURL(widePath.c_str(), attrs.Get(), &reader);
    if (FAILED(hr)) {
        cleanup();
        res.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "Failed to open MP4 via IMFSourceReader: " + FormatHResult(hr),
            hr);
        return res;
    }

    // Container duration
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv))) {
        if (pv.vt == VT_UI8) {
            res.containerDurationSec = static_cast<double>(pv.uhVal.QuadPart) / 1e7;
        }
    }
    PropVariantClear(&pv);
    if (res.containerDurationSec > 0.0) {
        res.overallBitrateMbps = (static_cast<double>(res.fileSizeBytes) * 8.0) / (res.containerDurationSec * 1e6);
    }

    // Inspect video stream
    {
        ComPtr<IMFMediaType> nativeVid;
        if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nativeVid))) {
            res.hasVideo = true;
            GUID sub{};
            nativeVid->GetGUID(MF_MT_SUBTYPE, &sub);
            res.videoCodec = GuidToCodecName(sub);
            MFGetAttributeSize(nativeVid.Get(), MF_MT_FRAME_SIZE, &res.videoWidth, &res.videoHeight);
            UINT32 fpsNum = 0, fpsDen = 1;
            MFGetAttributeRatio(nativeVid.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen);
            res.nominalFps = (fpsDen > 0) ? (static_cast<double>(fpsNum) / fpsDen) : 0.0;

            ComPtr<IMFMediaType> decVid;
            MFCreateMediaType(&decVid);
            decVid->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            decVid->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, decVid.Get());
        }
    }

    // Inspect audio stream
    {
        ComPtr<IMFMediaType> nativeAud;
        if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &nativeAud))) {
            res.hasAudio = true;
            GUID sub{};
            nativeAud->GetGUID(MF_MT_SUBTYPE, &sub);
            res.audioCodec = GuidToCodecName(sub);
            nativeAud->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &res.audioSampleRate);
            nativeAud->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &res.audioChannels);
            UINT32 avgBps = 0;
            nativeAud->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &avgBps);
            res.audioBitrateKbps = static_cast<double>(avgBps) * 8.0 / 1000.0;

            ComPtr<IMFMediaType> decAud;
            MFCreateMediaType(&decAud);
            decAud->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            decAud->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            decAud->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, decAud.Get());

            ComPtr<IMFMediaType> curAud;
            if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &curAud))) {
                curAud->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &res.audioSampleRate);
                curAud->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &res.audioChannels);
            }
        }
    }

    // Decode all video frames to verify cadence & stream integrity
    double robustVideoSpanSec = 0.0;
    if (res.hasVideo) {
        int64_t firstTs = -1;
        int64_t lastTs = -1;
        int64_t prevTs = -1;
        double minDelta = 1e9;
        double maxDelta = 0.0;
        double sumDelta = 0.0;
        double clampedDeltaSpanSec = 0.0;

        while (true) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                break;
            }
            if (!sample) continue;

            if (firstTs < 0) firstTs = ts;
            if (prevTs >= 0) {
                const double dMs = static_cast<double>(ts - prevTs) / 10'000.0;
                minDelta = std::min(minDelta, dMs);
                maxDelta = std::max(maxDelta, dMs);
                sumDelta += dMs;
                // Ignore isolated decoder timestamp spikes when estimating the
                // continuous presentation span (Media Foundation occasionally
                // emits a large single-step discontinuity on fragmented MP4).
                if (dMs > 0.0) clampedDeltaSpanSec += std::min(dMs, 150.0) / 1000.0;
                if (dMs > 25.0) res.frameGapsOver25ms++;
                if (dMs > 50.0) res.frameGapsOver50ms++;
            }
            prevTs = ts;
            lastTs = ts;
            res.decodedVideoFrames++;
        }

        res.decodedVideoSpanSec = (lastTs > firstTs)
            ? static_cast<double>(lastTs - firstTs) / 1e7
            : res.containerDurationSec;
        robustVideoSpanSec = res.decodedVideoFrames > 1
            ? clampedDeltaSpanSec
            : res.decodedVideoSpanSec;
        if (res.decodedVideoFrames > 1) {
            res.minFrameDeltaMs = minDelta;
            res.maxFrameDeltaMs = maxDelta;
            res.avgFrameDeltaMs = sumDelta / static_cast<double>(res.decodedVideoFrames - 1);
            if (res.decodedVideoSpanSec > 0.0) {
                res.effectiveFps = static_cast<double>(res.decodedVideoFrames - 1) / res.decodedVideoSpanSec;
            }
        }
    }

    // Decode audio frames
    if (res.hasAudio && res.audioSampleRate > 0 && res.audioChannels > 0) {
        // Waveform diagnostics are computed online from a mono mix downmix
        // (average of channel amplitudes normalized to [-1, 1]).
        constexpr uint64_t kBlockFrames = 4096;
        double globalSumSq = 0.0;
        uint64_t globalMonoSamples = 0;
        uint64_t zeroCrossings = 0;
        bool havePrev = false;
        double prevMono = 0.0;
        uint64_t blockCount = 0;
        double blockSum = 0.0;
        double blockSumSq = 0.0;
        uint64_t numBlocks = 0;
        double sumBlockStd = 0.0;
        double sumAbsBlockMean = 0.0;
        auto finalizeBlock = [&]() {
            if (blockCount == 0) return;
            const double mean = blockSum / static_cast<double>(blockCount);
            const double var = std::max(0.0, blockSumSq / static_cast<double>(blockCount) - mean * mean);
            sumBlockStd += std::sqrt(var);
            sumAbsBlockMean += std::fabs(mean);
            ++numBlocks;
            blockCount = 0;
            blockSum = 0.0;
            blockSumSq = 0.0;
        };
        while (true) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            hr = reader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                break;
            }
            if (!sample) continue;

            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf))) {
                BYTE* ptr = nullptr;
                DWORD curLen = 0;
                if (SUCCEEDED(buf->Lock(&ptr, nullptr, &curLen)) && ptr) {
                    const auto* pcm = reinterpret_cast<const int16_t*>(ptr);
                    const uint32_t nFrames = curLen / (res.audioChannels * sizeof(int16_t));
                    for (uint32_t i = 0; i < nFrames; ++i) {
                        double mono = 0.0;
                        for (uint32_t c = 0; c < res.audioChannels; ++c) {
                            const double s = pcm[static_cast<size_t>(i) * res.audioChannels + c] / 32768.0;
                            const double a = std::fabs(s);
                            if (a > res.audioPeakAmplitude) {
                                res.audioPeakAmplitude = a;
                            }
                            mono += s;
                        }
                        mono /= static_cast<double>(res.audioChannels);
                        globalSumSq += mono * mono;
                        ++globalMonoSamples;
                        if (havePrev) {
                            if ((prevMono <= 0.0 && mono > 0.0) || (prevMono >= 0.0 && mono < 0.0)) {
                                ++zeroCrossings;
                            }
                        }
                        prevMono = mono;
                        havePrev = true;
                        blockSum += mono;
                        blockSumSq += mono * mono;
                        ++blockCount;
                        if (blockCount >= kBlockFrames) finalizeBlock();
                    }
                    res.decodedAudioFrames += nFrames;
                    buf->Unlock();
                }
            }
        }
        finalizeBlock();
        res.decodedAudioDurationSec = static_cast<double>(res.decodedAudioFrames) / res.audioSampleRate;
        res.audioRmsAmplitude = globalMonoSamples > 0
            ? std::sqrt(globalSumSq / static_cast<double>(globalMonoSamples))
            : 0.0;
        if (res.audioRmsAmplitude > 1e-9 && numBlocks > 0) {
            res.audioBlockStdRatio =
                (sumBlockStd / static_cast<double>(numBlocks)) / res.audioRmsAmplitude;
            res.audioBlockDcRatio =
                (sumAbsBlockMean / static_cast<double>(numBlocks)) / res.audioRmsAmplitude;
        }
        res.audioZeroCrossings = zeroCrossings;
        if (res.decodedAudioDurationSec > 0.0) {
            res.audioEstimatedFrequencyHz =
                static_cast<double>(zeroCrossings) / (2.0 * res.decodedAudioDurationSec);
        }
    }

    reader.Reset();
    cleanup();

    // Per-track container durations from moov.
    {
        const Mp4DurationInfo di = InspectMp4Durations(mp4PathUtf8);
        if (di.hasMvhd && di.movieTimescale > 0) {
            for (const auto& t : di.tracks) {
                if (t.handlerType == "vide" && !res.hasVideoTrackDuration && t.hasTkhd) {
                    res.hasVideoTrackDuration = true;
                    res.videoTkhdDurationSec =
                        static_cast<double>(t.tkhdDurationTicks) /
                        static_cast<double>(di.movieTimescale);
                    if (t.hasMdhd && t.mdhdTimescale > 0) {
                        res.videoMdhdDurationSec =
                            static_cast<double>(t.mdhdDurationTicks) /
                            static_cast<double>(t.mdhdTimescale);
                    }
                } else if (t.handlerType == "soun" && !res.hasAudioTrackDuration && t.hasTkhd) {
                    res.hasAudioTrackDuration = true;
                    res.audioTkhdDurationSec =
                        static_cast<double>(t.tkhdDurationTicks) /
                        static_cast<double>(di.movieTimescale);
                    if (t.hasMdhd && t.mdhdTimescale > 0) {
                        res.audioMdhdDurationSec =
                            static_cast<double>(t.mdhdDurationTicks) /
                            static_cast<double>(t.mdhdTimescale);
                    }
                }
            }
        }

        const Mp4MfraAnalysis mfra = AnalyzeMp4TrailingMfra(
            mp4PathUtf8, res.containerDurationSec > 0.0 ? res.containerDurationSec : -1.0);
        res.mfraPresent = mfra.present;
        res.mfraIndexValid = mfra.indexValid;
        res.mfraLastTimeSec = mfra.lastIndexTimeSec;
        res.mfraReason = mfra.reason;
        switch (mfra.status) {
            case Mp4MfraStatus::NotPresent: res.mfraStatus = "NotPresent"; break;
            case Mp4MfraStatus::Valid: res.mfraStatus = "Valid"; break;
            case Mp4MfraStatus::InvalidStructure: res.mfraStatus = "InvalidStructure"; break;
            case Mp4MfraStatus::StaleIndex: res.mfraStatus = "StaleIndex"; break;
        }
    }

    res.valid = res.hasVideo && res.decodedVideoFrames > 0 && res.containerDurationSec > 0.0;
    if (res.valid) {
        const ErrorInfo consistency = ValidateMp4DurationConsistency(res, robustVideoSpanSec);
        if (!consistency.Ok()) {
            res.valid = false;
            res.error = consistency;
            return res;
        }
    }
    if (!res.valid) {
        res.error = ErrorInfo::Make(ErrorCode::RuntimeError, "MP4 verification failed: no decodable video frames.");
    }
    return res;
}

ErrorInfo ValidateMp4DurationConsistency(MediaVerificationResult& res, double robustVideoSpanSec)
{
    if (!res.valid) {
        return ErrorInfo::Success();
    }
    if (res.decodedVideoFrames > 1 && res.decodedVideoSpanSec > 0.0) {
        // Guard against container metadata that disagrees with the decoded
        // media timeline (e.g. a 1.5s clip reported as a 0.02s container, or a
        // container cut short relative to decoded audio). The video span
        // ignores isolated decoder timestamp spikes; the per-track checks
        // below validate the decoded video span and audio duration.
        const double expectedMediaSec = std::max(robustVideoSpanSec, res.decodedAudioDurationSec);
        const double containerTolerance = std::max(0.25, expectedMediaSec * 0.10);
        if (std::fabs(res.containerDurationSec - expectedMediaSec) > containerTolerance) {
            return ErrorInfo::Make(
                ErrorCode::RuntimeError,
                "MP4 verification failed: container duration does not match decoded media duration.");
        }
    }
    // Per-track consistency: audio tkhd/mdhd must match the decoded audio
    // duration (catches an audio track overwritten with the video length), and
    // video track durations must match the decoded video span.
    if (res.hasAudio && res.decodedAudioDurationSec > 0.0 && res.hasAudioTrackDuration) {
        const double tolerance = std::max(0.25, res.decodedAudioDurationSec * 0.10);
        const double tkhdDev = std::fabs(res.audioTkhdDurationSec - res.decodedAudioDurationSec);
        const double mdhdDev = res.audioMdhdDurationSec > 0.0
            ? std::fabs(res.audioMdhdDurationSec - res.decodedAudioDurationSec)
            : 0.0;
        res.audioDurationDeviationSec = std::max(tkhdDev, mdhdDev);
        if (res.audioDurationDeviationSec > tolerance) {
            return ErrorInfo::Make(
                ErrorCode::RuntimeError,
                "MP4 verification failed: audio track duration does not match decoded audio duration.");
        }
    }
    if (res.hasVideo && res.decodedVideoFrames > 1 && res.decodedVideoSpanSec > 0.0 &&
        res.hasVideoTrackDuration) {
        const double videoTrackTolSec = std::max(0.30, robustVideoSpanSec * 0.15);
        if (res.videoTkhdDurationSec > 0.0 &&
            std::fabs(res.videoTkhdDurationSec - robustVideoSpanSec) > videoTrackTolSec) {
            return ErrorInfo::Make(
                ErrorCode::RuntimeError,
                "MP4 verification failed: video track duration does not match decoded video span.");
        }
        if (res.videoMdhdDurationSec > 0.0 &&
            std::fabs(res.videoMdhdDurationSec - robustVideoSpanSec) > videoTrackTolSec) {
            return ErrorInfo::Make(
                ErrorCode::RuntimeError,
                "MP4 verification failed: video track duration does not match decoded video span.");
        }
    }
    return ErrorInfo::Success();
}

ErrorInfo ExtractMp4FrameToPng(
    const std::string& mp4PathUtf8,
    const std::string& outPngPathUtf8,
    double timestampSec)
{
    const std::filesystem::path srcPath = PathFromUtf8(mp4PathUtf8);
    const std::filesystem::path dstPath = PathFromUtf8(outPngPathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(srcPath, ec)) {
        return ErrorInfo::Make(ErrorCode::IoError, "MP4 file does not exist: " + mp4PathUtf8);
    }
    if (dstPath.has_parent_path()) {
        std::filesystem::create_directories(dstPath.parent_path(), ec);
    }

    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(comHr);
    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        if (comInit) CoUninitialize();
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "MFStartup failed: " + FormatHResult(hr), hr);
    }

    auto cleanup = [&]() {
        MFShutdown();
        if (comInit) CoUninitialize();
    };

    ComPtr<IMFAttributes> attrs;
    MFCreateAttributes(&attrs, 2);
    attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

    ComPtr<IMFSourceReader> reader;
    hr = MFCreateSourceReaderFromURL(srcPath.wstring().c_str(), attrs.Get(), &reader);
    if (FAILED(hr)) {
        cleanup();
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "Failed to open MP4: " + FormatHResult(hr), hr);
    }

    ComPtr<IMFMediaType> rgbType;
    MFCreateMediaType(&rgbType);
    rgbType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    rgbType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, rgbType.Get());
    if (FAILED(hr)) {
        reader.Reset();
        cleanup();
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "SetCurrentMediaType(RGB32) failed: " + FormatHResult(hr), hr);
    }

    ComPtr<IMFMediaType> curType;
    UINT32 w = 0, h = 0;
    LONG stride = 0;
    if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curType)) && curType) {
        MFGetAttributeSize(curType.Get(), MF_MT_FRAME_SIZE, &w, &h);
        UINT32 rawStride = 0;
        if (SUCCEEDED(curType->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride))) {
            stride = static_cast<LONG>(rawStride);
        } else {
            stride = static_cast<LONG>(w * 4);
        }
    }
    if (w == 0 || h == 0) {
        reader.Reset();
        cleanup();
        return ErrorInfo::Make(ErrorCode::RuntimeError, "Invalid video frame dimensions.");
    }

    const int64_t targetTs = static_cast<int64_t>(std::max(0.0, timestampSec) * 1e7);
    ComPtr<IMFSample> chosenSample;
    while (true) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
            break;
        }
        if (sample) {
            chosenSample = sample;
            if (ts >= targetTs) {
                break;
            }
        }
    }

    if (!chosenSample) {
        reader.Reset();
        cleanup();
        return ErrorInfo::Make(ErrorCode::RuntimeError, "No video frame could be decoded from MP4.");
    }

    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4u);
    ComPtr<IMFMediaBuffer> buf;
    hr = chosenSample->ConvertToContiguousBuffer(&buf);
    if (FAILED(hr) || !buf) {
        reader.Reset();
        cleanup();
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "ConvertToContiguousBuffer failed.", hr);
    }

    BYTE* data = nullptr;
    DWORD curLen = 0;
    hr = buf->Lock(&data, nullptr, &curLen);
    if (FAILED(hr) || !data) {
        reader.Reset();
        cleanup();
        return ErrorInfo::Make(ErrorCode::MediaFoundationError, "Failed to lock decoded frame buffer.", hr);
    }

    const bool bottomUp = (stride < 0);
    const size_t absStride = static_cast<size_t>(bottomUp ? -stride : (stride > 0 ? stride : static_cast<LONG>(w * 4)));
    const size_t rowBytes = static_cast<size_t>(w) * 4u;
    for (UINT32 y = 0; y < h; ++y) {
        const UINT32 srcY = bottomUp ? (h - 1u - y) : y;
        const uint8_t* srcRow = data + static_cast<size_t>(srcY) * absStride;
        uint8_t* dstRow = bgra.data() + static_cast<size_t>(y) * rowBytes;
        std::memcpy(dstRow, srcRow, rowBytes);
        for (size_t px = 3; px < rowBytes; px += 4) {
            dstRow[px] = 0xFF;
        }
    }
    buf->Unlock();
    chosenSample.Reset();
    reader.Reset();

    // Save BGRA buffer as PNG via native Windows Imaging Component (WIC)
    ComPtr<IWICImagingFactory> wicFactory;
    hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory));
    if (FAILED(hr)) {
        cleanup();
        return ErrorInfo::Make(ErrorCode::RuntimeError, "CoCreateInstance(WICImagingFactory) failed: " + FormatHResult(hr), hr);
    }

    ComPtr<IWICStream> stream;
    hr = wicFactory->CreateStream(&stream);
    if (SUCCEEDED(hr)) {
        hr = stream->InitializeFromFilename(dstPath.wstring().c_str(), GENERIC_WRITE);
    }
    ComPtr<IWICBitmapEncoder> encoder;
    if (SUCCEEDED(hr)) {
        hr = wicFactory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    }
    if (SUCCEEDED(hr)) {
        hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    }
    ComPtr<IWICBitmapFrameEncode> frameEnc;
    if (SUCCEEDED(hr)) {
        hr = encoder->CreateNewFrame(&frameEnc, nullptr);
    }
    if (SUCCEEDED(hr)) {
        hr = frameEnc->Initialize(nullptr);
    }
    if (SUCCEEDED(hr)) {
        hr = frameEnc->SetSize(w, h);
    }
    WICPixelFormatGUID pixFmt = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(hr)) {
        hr = frameEnc->SetPixelFormat(&pixFmt);
    }
    if (SUCCEEDED(hr)) {
        hr = frameEnc->WritePixels(h, static_cast<UINT>(rowBytes), static_cast<UINT>(bgra.size()), bgra.data());
    }
    if (SUCCEEDED(hr)) {
        hr = frameEnc->Commit();
    }
    if (SUCCEEDED(hr)) {
        hr = encoder->Commit();
    }

    frameEnc.Reset();
    encoder.Reset();
    stream.Reset();
    wicFactory.Reset();
    cleanup();

    if (FAILED(hr)) {
        return ErrorInfo::Make(ErrorCode::IoError, "WIC PNG encoding failed: " + FormatHResult(hr), hr);
    }
    return ErrorInfo::Success();
}

} // namespace mortalsc
