#include "mortalsc/mp4_verifier.h"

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
    if (res.hasVideo) {
        int64_t firstTs = -1;
        int64_t lastTs = -1;
        int64_t prevTs = -1;
        double minDelta = 1e9;
        double maxDelta = 0.0;
        double sumDelta = 0.0;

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
                        for (uint32_t c = 0; c < res.audioChannels; ++c) {
                            const double a = std::fabs(pcm[static_cast<size_t>(i) * res.audioChannels + c] / 32768.0);
                            if (a > res.audioPeakAmplitude) {
                                res.audioPeakAmplitude = a;
                            }
                        }
                    }
                    res.decodedAudioFrames += nFrames;
                    buf->Unlock();
                }
            }
        }
        res.decodedAudioDurationSec = static_cast<double>(res.decodedAudioFrames) / res.audioSampleRate;
    }

    reader.Reset();
    cleanup();

    res.valid = res.hasVideo && res.decodedVideoFrames > 0 && res.containerDurationSec > 0.0;
    if (res.valid && res.decodedVideoFrames > 1 && res.decodedVideoSpanSec > 0.0) {
        // Guard against container metadata that disagrees with the decoded
        // video timeline (e.g. a 1.5s clip reported as a 0.02s container).
        const double toleranceSec = std::max(0.25, res.decodedVideoSpanSec * 0.10);
        if (std::fabs(res.containerDurationSec - res.decodedVideoSpanSec) > toleranceSec) {
            res.valid = false;
            res.error = ErrorInfo::Make(
                ErrorCode::RuntimeError,
                "MP4 verification failed: container duration does not match decoded video span.");
            return res;
        }
    }
    if (!res.valid) {
        res.error = ErrorInfo::Make(ErrorCode::RuntimeError, "MP4 verification failed: no decodable video frames.");
    }
    return res;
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
