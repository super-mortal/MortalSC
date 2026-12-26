#include "mortalsc/audio_mixer.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

static constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14
};

std::wstring ToLowerWide(std::wstring s) {
    for (wchar_t& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

std::string GetDeviceFriendlyName(IMMDevice* dev) {
    if (!dev) {
        return "(unknown)";
    }
    ComPtr<IPropertyStore> props;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(props->GetValue(kPkeyDeviceFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
            std::string s = WideToUtf8(pv.pwszVal);
            PropVariantClear(&pv);
            return s;
        }
        PropVariantClear(&pv);
    }
    return "(unknown)";
}

HRESULT OpenAudioEndpoint(
    IMMDeviceEnumerator* enumerator,
    bool isLoopback,
    const std::string& micDeviceId,
    const std::string& micDeviceNameQuery,
    ComPtr<IMMDevice>& outDevice)
{
    if (isLoopback) {
        return enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &outDevice);
    }

    if (!micDeviceId.empty()) {
        std::wstring wideId = Utf8ToWide(micDeviceId);
        return enumerator->GetDevice(wideId.c_str(), &outDevice);
    }

    if (!micDeviceNameQuery.empty()) {
        ComPtr<IMMDeviceCollection> coll;
        HRESULT hr = enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &coll);
        if (FAILED(hr)) {
            return hr;
        }
        UINT count = 0;
        coll->GetCount(&count);
        const std::wstring needle = ToLowerWide(Utf8ToWide(micDeviceNameQuery));
        for (UINT i = 0; i < count; ++i) {
            ComPtr<IMMDevice> dev;
            if (FAILED(coll->Item(i, &dev))) continue;
            std::wstring name = ToLowerWide(Utf8ToWide(GetDeviceFriendlyName(dev.Get())));
            if (name.find(needle) != std::wstring::npos) {
                outDevice = std::move(dev);
                return S_OK;
            }
        }
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    }

    return enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &outDevice);
}

void ConvertAndResampleToStereo48k(
    const BYTE* data,
    UINT32 numFrames,
    const WAVEFORMATEX* fmt,
    bool silent,
    std::vector<float>& outStereo48k,
    uint64_t& nonSilentCounter,
    float& outPeak)
{
    outPeak = 0.0f;
    const uint32_t inRate = fmt->nSamplesPerSec;
    const uint16_t inCh = fmt->nChannels;
    const uint32_t outFrames = (inRate == AudioCaptureMixer::kOutSampleRate)
        ? numFrames
        : static_cast<uint32_t>(std::llround(static_cast<double>(numFrames) * AudioCaptureMixer::kOutSampleRate / inRate));

    outStereo48k.assign(static_cast<size_t>(outFrames) * 2, 0.0f);
    if (silent || !data || numFrames == 0 || inCh == 0) {
        return;
    }

    bool isFloat = (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        isFloat = (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    }

    std::vector<float> inStereo(static_cast<size_t>(numFrames) * 2, 0.0f);
    for (UINT32 i = 0; i < numFrames; ++i) {
        float l = 0.0f;
        float r = 0.0f;
        if (isFloat && fmt->wBitsPerSample == 32) {
            const float* f = reinterpret_cast<const float*>(data) + static_cast<size_t>(i) * inCh;
            if (inCh == 1) {
                l = r = f[0];
            } else {
                l = f[0];
                r = f[1];
                if (inCh >= 6) {
                    l += 0.707f * f[2] + 0.5f * f[4];
                    r += 0.707f * f[2] + 0.5f * f[5];
                }
            }
        } else if (!isFloat && fmt->wBitsPerSample == 16) {
            const int16_t* s = reinterpret_cast<const int16_t*>(data) + static_cast<size_t>(i) * inCh;
            constexpr float inv = 1.0f / 32768.0f;
            if (inCh == 1) {
                l = r = s[0] * inv;
            } else {
                l = s[0] * inv;
                r = s[1] * inv;
            }
        } else if (!isFloat && fmt->wBitsPerSample == 32) {
            const int32_t* s = reinterpret_cast<const int32_t*>(data) + static_cast<size_t>(i) * inCh;
            constexpr float inv = 1.0f / 2147483648.0f;
            if (inCh == 1) {
                l = r = s[0] * inv;
            } else {
                l = s[0] * inv;
                r = s[1] * inv;
            }
        }

        const float peakSample = std::max(std::fabs(l), std::fabs(r));
        if (peakSample > outPeak) {
            outPeak = peakSample;
        }
        if (peakSample > 1e-4f) {
            nonSilentCounter++;
        }
        inStereo[static_cast<size_t>(i) * 2 + 0] = l;
        inStereo[static_cast<size_t>(i) * 2 + 1] = r;
    }

    outPeak = std::clamp(outPeak, 0.0f, 1.0f);

    if (inRate == AudioCaptureMixer::kOutSampleRate) {
        outStereo48k = std::move(inStereo);
        return;
    }

    const double ratio = static_cast<double>(inRate) / static_cast<double>(AudioCaptureMixer::kOutSampleRate);
    for (uint32_t o = 0; o < outFrames; ++o) {
        const double srcPos = o * ratio;
        uint32_t idx0 = static_cast<uint32_t>(srcPos);
        if (idx0 >= numFrames) idx0 = numFrames - 1;
        const uint32_t idx1 = std::min<uint32_t>(idx0 + 1, numFrames - 1);
        const float frac = static_cast<float>(srcPos - idx0);
        outStereo48k[static_cast<size_t>(o) * 2 + 0] =
            inStereo[static_cast<size_t>(idx0) * 2 + 0] * (1.0f - frac) +
            inStereo[static_cast<size_t>(idx1) * 2 + 0] * frac;
        outStereo48k[static_cast<size_t>(o) * 2 + 1] =
            inStereo[static_cast<size_t>(idx0) * 2 + 1] * (1.0f - frac) +
            inStereo[static_cast<size_t>(idx1) * 2 + 1] * frac;
    }
}

} // namespace

AudioCaptureMixer::AudioCaptureMixer()
    : accumRing_(static_cast<size_t>(kRingFrames * kOutChannels), 0.0f) {}

AudioCaptureMixer::~AudioCaptureMixer() {
    Stop();
}

bool AudioCaptureMixer::Start(
    const RecordingTimeline* timeline,
    const AudioMixerConfig& config,
    ChunkCallback onChunk,
    WarningCallback onWarning)
{
    Stop();
    if (!timeline) {
        return false;
    }

    timeline_ = timeline;
    config_ = config;
    onChunk_ = std::move(onChunk);
    onWarning_ = std::move(onWarning);

    {
        std::lock_guard<std::mutex> lk(mixMutex_);
        std::fill(accumRing_.begin(), accumRing_.end(), 0.0f);
        nextDrainFrame_ = 0;
    }
    {
        std::lock_guard<std::mutex> lk(statsMutex_);
        stats_ = AudioMixerStats{};
        if (!config_.enableLoopback) {
            stats_.loopbackStatus = "disabled";
        }
        if (!config_.enableMic) {
            stats_.micStatus = "disabled";
        }
    }

    systemPeak_.store(0.0f);
    micPeak_.store(0.0f);
    systemActive_.store(false);
    micActive_.store(false);
    running_.store(true);

    std::atomic<bool> loopbackReady{!config_.enableLoopback};
    std::atomic<bool> micReady{!config_.enableMic};

    if (config_.enableLoopback) {
        loopbackThread_ = std::thread(&AudioCaptureMixer::CaptureLoop, this, true, &loopbackReady);
    }
    if (config_.enableMic) {
        micThread_ = std::thread(&AudioCaptureMixer::CaptureLoop, this, false, &micReady);
    }

    // Wait briefly (up to 600ms) for endpoints to initialize so callers immediately observe status/warnings.
    const auto waitStart = std::chrono::steady_clock::now();
    while ((!loopbackReady.load() || !micReady.load()) &&
           std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - waitStart).count() < 600) {
        Sleep(10);
    }

    drainThread_ = std::thread(&AudioCaptureMixer::DrainLoop, this);
    return true;
}

void AudioCaptureMixer::Stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (loopbackThread_.joinable()) loopbackThread_.join();
    if (micThread_.joinable()) micThread_.join();
    if (drainThread_.joinable()) drainThread_.join();
    systemPeak_.store(0.0f);
    micPeak_.store(0.0f);
    systemActive_.store(false);
    micActive_.store(false);
}

AudioMixerStats AudioCaptureMixer::GetStats() const {
    std::lock_guard<std::mutex> lk(statsMutex_);
    return stats_;
}

AudioLevels AudioCaptureMixer::GetLevels() const noexcept {
    AudioLevels levels{};
    levels.systemPeak = systemPeak_.load();
    levels.micPeak = micPeak_.load();
    levels.systemActive = systemActive_.load();
    levels.micActive = micActive_.load();
    return levels;
}

void AudioCaptureMixer::MixResampled(
    const std::vector<float>& stereo48k,
    int64_t packetQpc100ns,
    float gain,
    int64_t& expectedFrame,
    bool& hasExpected)
{
    const int64_t outFrames = static_cast<int64_t>(stereo48k.size() / 2);
    if (outFrames <= 0 || !timeline_) {
        return;
    }

    int64_t qpcFrame = 0;
    if (!timeline_->MapAudioFrameIndex(packetQpc100ns, kOutSampleRate, qpcFrame)) {
        hasExpected = false;
        return;
    }

    int64_t targetFrame = qpcFrame;
    if (hasExpected && std::llabs(qpcFrame - expectedFrame) <= 1440) {
        // Within 30ms jitter window: maintain contiguous stream placement
        targetFrame = expectedFrame;
    }
    expectedFrame = targetFrame + outFrames;
    hasExpected = true;

    std::lock_guard<std::mutex> lk(mixMutex_);
    for (int64_t i = 0; i < outFrames; ++i) {
        const int64_t f = targetFrame + i;
        if (f < 0 || f < nextDrainFrame_ || f >= nextDrainFrame_ + kRingFrames) {
            continue;
        }
        const size_t idx = static_cast<size_t>((f % kRingFrames) * 2);
        accumRing_[idx + 0] += stereo48k[static_cast<size_t>(i) * 2 + 0] * gain;
        accumRing_[idx + 1] += stereo48k[static_cast<size_t>(i) * 2 + 1] * gain;
    }
}

void AudioCaptureMixer::CaptureLoop(bool isLoopback, std::atomic<bool>* initReady) {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(comHr);

    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(hr)) {
        hr = OpenAudioEndpoint(
            enumerator.Get(),
            isLoopback,
            config_.micDeviceId,
            config_.micDeviceNameQuery,
            device);
    }

    auto notifyWarn = [&](const std::string& msg) {
        if (onWarning_) {
            onWarning_(msg);
        }
    };

    if (FAILED(hr) || !device) {
        std::string status = (hr == E_NOTFOUND || hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND))
            ? (isLoopback ? "No system audio output device found" : "No microphone device found")
            : ("Audio endpoint lookup failed: " + FormatHResult(hr));
        {
            std::lock_guard<std::mutex> lk(statsMutex_);
            if (isLoopback) {
                stats_.loopbackOk = false;
                stats_.loopbackStatus = status;
            } else {
                stats_.micOk = false;
                stats_.micStatus = status;
            }
        }
        notifyWarn((isLoopback ? "System audio unavailable: " : "Microphone unavailable: ") + status);
        if (initReady) initReady->store(true);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (comInit) CoUninitialize();
        return;
    }

    const std::string devName = GetDeviceFriendlyName(device.Get());
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client);

    WAVEFORMATEX* mixFmt = nullptr;
    if (SUCCEEDED(hr)) {
        hr = client->GetMixFormat(&mixFmt);
    }

    const DWORD flags = isLoopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
    if (SUCCEEDED(hr)) {
        hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            flags,
            1'000'000, // 100ms shared buffer
            0,
            mixFmt,
            nullptr);
    }
    if (SUCCEEDED(hr)) {
        hr = client->GetService(IID_PPV_ARGS(&capture));
    }
    if (SUCCEEDED(hr)) {
        hr = client->Start();
    }

    if (FAILED(hr) || !mixFmt) {
        std::string status = "WASAPI init failed: " + FormatHResult(hr);
        {
            std::lock_guard<std::mutex> lk(statsMutex_);
            if (isLoopback) {
                stats_.loopbackOk = false;
                stats_.loopbackDevice = devName;
                stats_.loopbackStatus = status;
            } else {
                stats_.micOk = false;
                stats_.micDevice = devName;
                stats_.micStatus = status;
            }
        }
        notifyWarn((isLoopback ? "System audio init failed (" : "Microphone init failed (") + devName + "): " + status);
        if (mixFmt) CoTaskMemFree(mixFmt);
        if (initReady) initReady->store(true);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (comInit) CoUninitialize();
        return;
    }

    {
        std::ostringstream oss;
        oss << mixFmt->nSamplesPerSec << "Hz " << mixFmt->nChannels << "ch " << mixFmt->wBitsPerSample << "bit";
        std::lock_guard<std::mutex> lk(statsMutex_);
        if (isLoopback) {
            stats_.loopbackOk = true;
            stats_.loopbackDevice = devName;
            stats_.loopbackFormat = oss.str();
            stats_.loopbackStatus = "active";
            systemActive_.store(true);
        } else {
            stats_.micOk = true;
            stats_.micDevice = devName;
            stats_.micFormat = oss.str();
            stats_.micStatus = "active";
            micActive_.store(true);
        }
    }

    if (initReady) initReady->store(true);

    int64_t expectedFrame = 0;
    bool hasExpected = false;
    std::vector<float> resampled;
    const float gain = isLoopback ? config_.loopbackGain : config_.micGain;

    while (running_.load()) {
        UINT32 pktLen = 0;
        if (FAILED(capture->GetNextPacketSize(&pktLen))) {
            break;
        }
        if (pktLen == 0) {
            // Smoothly decay peak meter when idle
            if (isLoopback) {
                systemPeak_.store(systemPeak_.load() * 0.90f);
            } else {
                micPeak_.store(micPeak_.load() * 0.90f);
            }
            Sleep(3);
            continue;
        }

        while (pktLen > 0 && running_.load()) {
            BYTE* data = nullptr;
            UINT32 numFrames = 0;
            DWORD bufFlags = 0;
            UINT64 devPos = 0;
            UINT64 qpcPos = 0;
            hr = capture->GetBuffer(&data, &numFrames, &bufFlags, &devPos, &qpcPos);
            if (FAILED(hr)) {
                break;
            }

            const int64_t nowQpc = NowQpc100ns();
            int64_t packetQpc = static_cast<int64_t>(qpcPos);
            if ((bufFlags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) ||
                qpcPos == 0 ||
                std::llabs(packetQpc - nowQpc) > 5'000'000LL) {
                packetQpc = nowQpc - static_cast<int64_t>(numFrames) * 10'000'000LL / mixFmt->nSamplesPerSec;
            }

            const bool isSilent = (bufFlags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            uint64_t nonSilent = 0;
            float packetPeak = 0.0f;
            ConvertAndResampleToStereo48k(data, numFrames, mixFmt, isSilent, resampled, nonSilent, packetPeak);
            capture->ReleaseBuffer(numFrames);

            if (isLoopback) {
                systemPeak_.store(packetPeak);
            } else {
                micPeak_.store(packetPeak);
            }

            if (timeline_ && !timeline_->IsPaused()) {
                MixResampled(resampled, packetQpc, gain, expectedFrame, hasExpected);
                std::lock_guard<std::mutex> lk(statsMutex_);
                if (isLoopback) {
                    stats_.loopbackPackets++;
                    stats_.loopbackFrames += numFrames;
                    stats_.loopbackNonSilentFrames += nonSilent;
                } else {
                    stats_.micPackets++;
                    stats_.micFrames += numFrames;
                }
            } else {
                hasExpected = false;
            }

            if (FAILED(capture->GetNextPacketSize(&pktLen))) {
                break;
            }
        }
    }

    client->Stop();
    CoTaskMemFree(mixFmt);
    if (isLoopback) {
        systemActive_.store(false);
    } else {
        micActive_.store(false);
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    if (comInit) CoUninitialize();
}

void AudioCaptureMixer::DrainLoop() {
    std::vector<int16_t> pcmChunk(kChunkFrames * kOutChannels);
    constexpr int64_t kLookbehindFrames = 2880; // 60ms convergence window for dual streams

    while (running_.load()) {
        if (!timeline_ || timeline_->IsPaused()) {
            Sleep(5);
            continue;
        }

        const int64_t active100ns = timeline_->ActiveDuration100ns(NowQpc100ns());
        const int64_t nowFrame = static_cast<int64_t>(
            std::llround(static_cast<double>(active100ns) * kOutSampleRate / 1e7));

        bool emitted = false;
        while (running_.load() && !timeline_->IsPaused() &&
               (nowFrame - kLookbehindFrames >= nextDrainFrame_ + static_cast<int64_t>(kChunkFrames))) {
            int64_t chunkStart = 0;
            {
                std::lock_guard<std::mutex> lk(mixMutex_);
                chunkStart = nextDrainFrame_;
                for (uint32_t i = 0; i < kChunkFrames; ++i) {
                    const size_t idx = static_cast<size_t>(((chunkStart + i) % kRingFrames) * 2);
                    const float l = std::clamp(accumRing_[idx + 0], -1.0f, 1.0f);
                    const float r = std::clamp(accumRing_[idx + 1], -1.0f, 1.0f);
                    accumRing_[idx + 0] = 0.0f;
                    accumRing_[idx + 1] = 0.0f;
                    pcmChunk[static_cast<size_t>(i) * 2 + 0] = static_cast<int16_t>(std::lrintf(l * 32767.0f));
                    pcmChunk[static_cast<size_t>(i) * 2 + 1] = static_cast<int16_t>(std::lrintf(r * 32767.0f));
                }
                nextDrainFrame_ += kChunkFrames;
            }

            const int64_t ts100ns = (chunkStart * 10'000'000LL) / kOutSampleRate;
            const int64_t dur100ns = (static_cast<int64_t>(kChunkFrames) * 10'000'000LL) / kOutSampleRate;
            if (onChunk_) {
                onChunk_(pcmChunk.data(), kChunkFrames, ts100ns, dur100ns);
            }
            {
                std::lock_guard<std::mutex> lk(statsMutex_);
                stats_.mixedChunksEmitted++;
                stats_.mixedFramesEmitted += kChunkFrames;
            }
            emitted = true;
        }
        if (!emitted) {
            Sleep(5);
        }
    }
}

} // namespace mortalsc
