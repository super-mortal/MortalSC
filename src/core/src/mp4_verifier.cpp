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

AudioWaveformAnalyzer::AudioWaveformAnalyzer(uint32_t sampleRate, uint32_t channels)
    : sampleRate_(sampleRate),
      channels_(channels),
      freqWindowFrames_(sampleRate > 0 ? std::clamp<uint32_t>(sampleRate / 20u, 256u, 8192u) : 2048u),
      minFreqWindowFrames_(std::max<uint32_t>(64u, freqWindowFrames_ / 2u))
{
    freqWinBuf_.reserve(freqWindowFrames_);
}

void AudioWaveformAnalyzer::FinalizeStatsBlock()
{
    if (blockCount_ == 0) return;
    const double mean = blockSum_ / static_cast<double>(blockCount_);
    const double var = std::max(0.0, blockSumSq_ / static_cast<double>(blockCount_) - mean * mean);
    sumBlockStd_ += std::sqrt(var);
    sumAbsBlockMean_ += std::fabs(mean);
    ++numBlocks_;
    blockCount_ = 0;
    blockSum_ = 0.0;
    blockSumSq_ = 0.0;
}

void AudioWaveformAnalyzer::FinalizeFreqWindow()
{
    const size_t n = freqWinBuf_.size();
    if (n == 0) return;

    double sum = 0.0;
    double sumSq = 0.0;
    for (double v : freqWinBuf_) {
        sum += v;
        sumSq += v * v;
    }
    const double mean = sum / static_cast<double>(n);
    const double rms = std::sqrt(sumSq / static_cast<double>(n));

    constexpr double kAbsSilenceRmsFloor = 0.002;
    constexpr double kMinHysteresis = 0.003;
    const double hyst = std::max(kMinHysteresis, 0.10 * rms);

    uint64_t crossings = 0;
    double tFirst = 0.0;
    double tLast = 0.0;
    int firstArmedSign = 0;
    int state = 0;
    if (rms >= kAbsSilenceRmsFloor && sampleRate_ > 0) {
        double prevCentered = 0.0;
        for (size_t i = 0; i < n; ++i) {
            const double x = freqWinBuf_[i] - mean;
            if (state == 0) {
                if (x >= hyst) {
                    state = 1;
                    firstArmedSign = 1;
                } else if (x <= -hyst) {
                    state = -1;
                    firstArmedSign = -1;
                }
            } else if (state == -1 && x >= hyst) {
                const double denom = x - prevCentered;
                const double frac = (denom > 1e-12)
                    ? std::clamp((hyst - prevCentered) / denom, 0.0, 1.0)
                    : 1.0;
                const double tCross = static_cast<double>(i - 1) + frac;
                if (crossings == 0) tFirst = tCross;
                tLast = tCross;
                ++crossings;
                state = 1;
            } else if (state == 1 && x <= -hyst) {
                const double denom = prevCentered - x;
                const double frac = (denom > 1e-12)
                    ? std::clamp((prevCentered + hyst) / denom, 0.0, 1.0)
                    : 1.0;
                const double tCross = static_cast<double>(i - 1) + frac;
                if (crossings == 0) tFirst = tCross;
                tLast = tCross;
                ++crossings;
                state = -1;
            }
            prevCentered = x;
        }
    }

    double winFreqHz = 0.0;
    if (crossings >= 2 && tLast > tFirst && sampleRate_ > 0) {
        winFreqHz = (static_cast<double>(crossings - 1) * static_cast<double>(sampleRate_)) /
                    (2.0 * (tLast - tFirst));
    }

    WindowSummary ws{};
    ws.rms = rms;
    ws.freqHz = winFreqHz;
    ws.crossings = crossings;
    ws.frameCount = static_cast<uint32_t>(n);
    ws.firstArmedSign = firstArmedSign;
    ws.lastArmedSign = state;
    freqWindows_.push_back(ws);
    freqWinBuf_.clear();
}

void AudioWaveformAnalyzer::FeedPcm16(const int16_t* interleavedPcm, uint32_t frameCount)
{
    if (!interleavedPcm || frameCount == 0 || channels_ == 0) return;
    constexpr uint64_t kStatsBlockFrames = 4096;

    for (uint32_t i = 0; i < frameCount; ++i) {
        double mono = 0.0;
        for (uint32_t c = 0; c < channels_; ++c) {
            const double s = interleavedPcm[static_cast<size_t>(i) * channels_ + c] / 32768.0;
            const double a = std::fabs(s);
            if (a > peakAmplitude_) {
                peakAmplitude_ = a;
            }
            mono += s;
        }
        mono /= static_cast<double>(channels_);
        globalSumSq_ += mono * mono;
        ++decodedFrames_;

        blockSum_ += mono;
        blockSumSq_ += mono * mono;
        ++blockCount_;
        if (blockCount_ >= kStatsBlockFrames) {
            FinalizeStatsBlock();
        }

        freqWinBuf_.push_back(mono);
        if (freqWinBuf_.size() >= freqWindowFrames_) {
            FinalizeFreqWindow();
        }
    }
}

AudioWaveformDiagnostics AudioWaveformAnalyzer::Finish()
{
    FinalizeStatsBlock();
    FinalizeFreqWindow();

    AudioWaveformDiagnostics out{};
    out.decodedFrames = decodedFrames_;
    out.peakAmplitude = peakAmplitude_;
    out.durationSec = (sampleRate_ > 0)
        ? static_cast<double>(decodedFrames_) / static_cast<double>(sampleRate_)
        : 0.0;
    out.rmsAmplitude = (decodedFrames_ > 0)
        ? std::sqrt(globalSumSq_ / static_cast<double>(decodedFrames_))
        : 0.0;
    if (out.rmsAmplitude > 1e-9 && numBlocks_ > 0) {
        out.blockStdRatio =
            (sumBlockStd_ / static_cast<double>(numBlocks_)) / out.rmsAmplitude;
        out.blockDcRatio =
            (sumAbsBlockMean_ / static_cast<double>(numBlocks_)) / out.rmsAmplitude;
    }

    constexpr double kAbsSilenceRmsFloor = 0.002;
    double maxWinRms = 0.0;
    bool hasFullOrHalfWindow = false;
    for (const auto& w : freqWindows_) {
        if (w.rms > maxWinRms) maxWinRms = w.rms;
        if (w.frameCount >= minFreqWindowFrames_) hasFullOrHalfWindow = true;
    }

    if (maxWinRms >= kAbsSilenceRmsFloor && sampleRate_ > 0) {
        // Count active zero crossings across non-silent windows (excludes AAC
        // priming/padding near-zero dither and leading/trailing silence) and
        // stitch sign transitions across contiguous active windows.
        const double activeCountFloor = std::max(kAbsSilenceRmsFloor, 0.10 * maxWinRms);
        // Use higher-energy active windows for the median frequency estimate so
        // tiny edge slivers at silence transitions cannot bias the median,
        // while full DC/staircase windows (high RMS, 0 crossings -> 0 Hz) remain
        // included and flagged.
        const double activeFreqFloor = std::max(kAbsSilenceRmsFloor, 0.30 * maxWinRms);

        uint64_t totalCrossings = 0;
        int prevEndSign = 0;
        std::vector<double> activeFreqs;
        activeFreqs.reserve(freqWindows_.size());

        for (const auto& w : freqWindows_) {
            if (w.rms >= activeCountFloor) {
                totalCrossings += w.crossings;
                if (prevEndSign != 0 && w.firstArmedSign != 0 && prevEndSign != w.firstArmedSign) {
                    ++totalCrossings;
                }
                prevEndSign = w.lastArmedSign;
            } else {
                prevEndSign = 0;
            }

            const bool lengthEligible = hasFullOrHalfWindow
                ? (w.frameCount >= minFreqWindowFrames_)
                : (w.frameCount >= 8u);
            if (lengthEligible && w.rms >= activeFreqFloor) {
                activeFreqs.push_back(w.freqHz);
            }
        }

        out.zeroCrossings = totalCrossings;
        if (!activeFreqs.empty()) {
            std::sort(activeFreqs.begin(), activeFreqs.end());
            const size_t mid = activeFreqs.size() / 2;
            if ((activeFreqs.size() & 1u) != 0u) {
                out.estimatedFrequencyHz = activeFreqs[mid];
            } else {
                out.estimatedFrequencyHz = 0.5 * (activeFreqs[mid - 1] + activeFreqs[mid]);
            }
        }
    }

    return out;
}

AudioWaveformDiagnostics AnalyzePcm16AudioWaveform(
    const int16_t* interleavedPcm,
    uint64_t frameCount,
    uint32_t sampleRate,
    uint32_t channels)
{
    AudioWaveformAnalyzer analyzer(sampleRate, channels);
    uint64_t offset = 0;
    while (offset < frameCount) {
        const uint32_t chunk = static_cast<uint32_t>(
            std::min<uint64_t>(frameCount - offset, 65536ull));
        analyzer.FeedPcm16(
            interleavedPcm + static_cast<size_t>(offset) * channels,
            chunk);
        offset += chunk;
    }
    return analyzer.Finish();
}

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
            // Encoded streams with a coded (padded) height — e.g. HEVC 320x184 —
            // carry the visible size as the minimum display aperture; report
            // the visible size so callers see the same dimensions they requested.
            MFVideoArea displayArea{};
            if (SUCCEEDED(nativeVid->GetBlob(
                    MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&displayArea), sizeof(displayArea), nullptr))) {
                if (displayArea.Area.cx >= 2 && displayArea.Area.cy >= 2) {
                    res.videoWidth = std::min<uint32_t>(res.videoWidth, displayArea.Area.cx);
                    res.videoHeight = std::min<uint32_t>(res.videoHeight, displayArea.Area.cy);
                }
            }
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
        AudioWaveformAnalyzer analyzer(res.audioSampleRate, res.audioChannels);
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
                    analyzer.FeedPcm16(pcm, nFrames);
                    buf->Unlock();
                }
            }
        }
        const AudioWaveformDiagnostics diag = analyzer.Finish();
        res.decodedAudioFrames = diag.decodedFrames;
        res.decodedAudioDurationSec = diag.durationSec;
        res.audioPeakAmplitude = diag.peakAmplitude;
        res.audioRmsAmplitude = diag.rmsAmplitude;
        res.audioBlockStdRatio = diag.blockStdRatio;
        res.audioBlockDcRatio = diag.blockDcRatio;
        res.audioZeroCrossings = diag.zeroCrossings;
        res.audioEstimatedFrequencyHz = diag.estimatedFrequencyHz;
    }

    reader.Reset();
    cleanup();

    // Per-track container durations from moov.
    {
        const Mp4DurationInfo di = InspectMp4Durations(mp4PathUtf8);
        double moovDurationSec = -1.0;
        if (di.hasMvhd && di.movieTimescale > 0) {
            if (di.movieDurationTicks > 0) {
                moovDurationSec =
                    static_cast<double>(di.movieDurationTicks) /
                    static_cast<double>(di.movieTimescale);
            }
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

        const double expectedMfraSec = moovDurationSec > 0.0
            ? moovDurationSec
            : (res.containerDurationSec > 0.0 ? res.containerDurationSec : -1.0);
        const Mp4MfraAnalysis mfra = AnalyzeMp4TrailingMfra(mp4PathUtf8, expectedMfraSec);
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

    // v0.11: an audio-only export (.m4a = AAC in an MP4 container) is valid
    // when it decodes audio frames and has a container duration; every file
    // with a video stream still needs decodable video frames.
    res.audioOnly = !res.hasVideo && res.hasAudio;
    if (res.audioOnly) {
        res.valid = res.decodedAudioFrames > 0 && res.containerDurationSec > 0.0;
    } else {
        res.valid = res.hasVideo && res.decodedVideoFrames > 0 && res.containerDurationSec > 0.0;
    }
    if (res.valid) {
        const ErrorInfo consistency = ValidateMp4DurationConsistency(res, robustVideoSpanSec);
        if (!consistency.Ok()) {
            res.valid = false;
            res.error = consistency;
            return res;
        }
    }
    if (!res.valid) {
        res.error = ErrorInfo::Make(
            ErrorCode::RuntimeError,
            res.audioOnly ? "MP4 verification failed: no decodable audio frames."
                          : "MP4 verification failed: no decodable video frames.");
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
