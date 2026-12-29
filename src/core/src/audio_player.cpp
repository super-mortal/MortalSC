#include "mortalsc/audio_player.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "mortalsc/audio_mix_engine.h"

#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

constexpr uint32_t kPlayerMinBufferFrames = 4800;
// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT / KSDATAFORMAT_SUBTYPE_PCM (defined inline
// so the file does not depend on ksmedia.h being pulled in transitively).
constexpr GUID kSubFormatIeeeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kSubFormatPcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

} // namespace

PcmPlayer::PcmPlayer() = default;

PcmPlayer::~PcmPlayer() {
    Stop();
}

void PcmPlayer::SetErrorLocked(const std::string& msg) {
    lastError_ = msg;
}

ErrorInfo PcmPlayer::Start(uint32_t sampleRate, uint16_t channels, uint32_t bufferFrames) {
    Stop();
    if (sampleRate < 8000 || sampleRate > 192000) sampleRate = 48000;
    if (channels != 2) channels = 2; // stereo push buffer (mono is up-mixed by the producer)
    bufferFrames = std::max<uint32_t>(bufferFrames, kPlayerMinBufferFrames);
    {
        std::lock_guard<std::mutex> lk(mutex_);
        sampleRate_ = sampleRate;
        channels_ = 2;
        capacity_ = bufferFrames;
        ring_.assign(static_cast<size_t>(capacity_) * 2, 0);
        head_ = tail_ = buffered_ = 0;
        initDone_ = false;
        initResult_ = ErrorInfo::Success();
        lastError_.clear();
        consumed_ = 0;
        latencyFrames_ = 0;
        underruns_ = 0;
        flushGen_.store(0);
    }
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event_) {
        return ErrorInfo::Make(ErrorCode::RuntimeError, "无法创建音频渲染事件。");
    }
    stopFlag_ = false;
    running_ = true;
    thread_ = std::thread(&PcmPlayer::RenderLoop, this);
    // Wait for the device initialization so Start() reports errors synchronously.
    {
        std::unique_lock<std::mutex> lk(mutex_);
        initCv_.wait(lk, [&] { return initDone_; });
        ErrorInfo result = initResult_;
        return result;
    }
}

void PcmPlayer::Stop() {
    if (thread_.joinable()) {
        stopFlag_ = true;
        if (event_) SetEvent(static_cast<HANDLE>(event_));
        thread_.join();
    }
    running_ = false;
    if (event_) {
        CloseHandle(static_cast<HANDLE>(event_));
        event_ = nullptr;
    }
    std::lock_guard<std::mutex> lk(mutex_);
    head_ = tail_ = buffered_ = 0;
    spaceCv_.notify_all();
}

bool PcmPlayer::IsRunning() const noexcept {
    return running_;
}

uint32_t PcmPlayer::Write(const int16_t* interleaved, uint32_t frames, int timeoutMs) {
    if (!interleaved || frames == 0) return 0;
    uint32_t written = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));
    std::unique_lock<std::mutex> lk(mutex_);
    for (;;) {
        if (!running_ || capacity_ == 0) break;
        const uint32_t free = capacity_ - buffered_;
        if (free == 0) {
            if (std::chrono::steady_clock::now() >= deadline) break;
            spaceCv_.wait_until(lk, deadline);
            continue;
        }
        const uint32_t n = std::min(free, frames - written);
        for (uint32_t i = 0; i < n; ++i) {
            const size_t dst = static_cast<size_t>(head_) * 2;
            ring_[dst] = interleaved[static_cast<size_t>(written + i) * 2];
            ring_[dst + 1] = interleaved[static_cast<size_t>(written + i) * 2 + 1];
            head_ = (head_ + 1) % capacity_;
        }
        buffered_ += n;
        written += n;
        if (written >= frames) break;
    }
    return written;
}

void PcmPlayer::Flush() {
    std::lock_guard<std::mutex> lk(mutex_);
    head_ = tail_ = buffered_ = 0;
    // The render loop resets its resampler on the next pass (it holds the
    // lock while consuming, so the generation is observed together with the
    // emptied ring).
    flushGen_.fetch_add(1);
    spaceCv_.notify_all();
}

uint32_t PcmPlayer::BufferedFrames() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return buffered_;
}

int64_t PcmPlayer::PlayedFrames() const noexcept {
    const int64_t latency = latencyFrames_.load();
    return std::max<int64_t>(0, consumed_.load() - latency);
}

uint64_t PcmPlayer::Underruns() const noexcept {
    return underruns_.load();
}

void PcmPlayer::SetVolume(double linear) noexcept {
    if (!std::isfinite(linear) || linear < 0.0) linear = 0.0;
    volume_ = std::min(linear, 4.0);
}

double PcmPlayer::Volume() const noexcept {
    return volume_.load();
}

void PcmPlayer::SetMuted(bool muted) noexcept {
    muted_ = muted;
}

bool PcmPlayer::Muted() const noexcept {
    return muted_.load();
}

const std::string& PcmPlayer::LastError() const noexcept {
    return lastError_;
}

void PcmPlayer::RenderLoop() {
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(comHr);
    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
    auto cleanup = [&]() {
        if (mmcss) {
            AvRevertMmThreadCharacteristics(mmcss);
            mmcss = nullptr;
        }
        if (comInit) CoUninitialize();
    };
    auto finishInit = [&](const ErrorInfo& result) {
        std::lock_guard<std::mutex> lk(mutex_);
        initResult_ = result;
        if (!result.Ok()) {
            SetErrorLocked(result.message);
            running_ = false;
        }
        initDone_ = true;
        spaceCv_.notify_all();
        initCv_.notify_all();
    };

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    WAVEFORMATEX* mix = nullptr;

    auto fail = [&](const char* what, HRESULT hr) {
        if (mix) {
            CoTaskMemFree(mix);
            mix = nullptr;
        }
        if (client) client.Reset();
        finishInit(ErrorInfo::Make(
            ErrorCode::AudioInitFailed, std::string(what) + "：" + FormatHResult(hr), static_cast<int32_t>(hr)));
        cleanup();
    };

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator), &enumerator);
    if (FAILED(hr)) {
        fail("无法创建音频设备枚举器", hr);
        return;
    }
    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr)) {
        fail("没有可用的音频输出设备", hr);
        return;
    }
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
    if (FAILED(hr)) {
        fail("无法激活音频输出设备", hr);
        return;
    }
    hr = client->GetMixFormat(&mix);
    if (FAILED(hr) || !mix) {
        fail("无法读取音频输出格式", hr);
        return;
    }
    bool isFloat = false;
    uint32_t mixBits = 16;
    if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mix);
        isFloat = IsEqualGUID(ext->SubFormat, kSubFormatIeeeFloat);
        mixBits = mix->wBitsPerSample;
        if (!isFloat && !IsEqualGUID(ext->SubFormat, kSubFormatPcm)) {
            fail("音频输出格式不受支持（需要 PCM 或 float）", E_FAIL);
            return;
        }
    } else if (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        isFloat = true;
        mixBits = 32;
    } else if (mix->wFormatTag == WAVE_FORMAT_PCM) {
        isFloat = false;
        mixBits = mix->wBitsPerSample;
    } else {
        fail("音频输出格式不受支持", E_FAIL);
        return;
    }
    if (!isFloat && mixBits != 16) {
        fail("音频输出位深不受支持（仅支持 16 位 PCM 或 float）", E_FAIL);
        return;
    }
    const uint32_t mixRate = std::max<uint32_t>(1, mix->nSamplesPerSec);
    const uint32_t mixChannels = std::max<uint32_t>(1, mix->nChannels);
    const uint32_t srcRate = sampleRate_;
    const double step = static_cast<double>(srcRate) / static_cast<double>(mixRate); // src frames per mix frame

    // 30 ms endpoint buffer; the push ring decouples the producer.
    const REFERENCE_TIME bufferDuration = 30 * 10000;
    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                           bufferDuration, 0, mix, nullptr);
    if (FAILED(hr)) {
        fail("音频输出设备初始化失败", hr);
        return;
    }
    UINT32 endpointFrames = 0;
    client->GetBufferSize(&endpointFrames);
    hr = client->SetEventHandle(static_cast<HANDLE>(event_));
    if (FAILED(hr)) {
        fail("音频输出事件绑定失败", hr);
        return;
    }
    hr = client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(render.GetAddressOf()));
    if (FAILED(hr)) {
        fail("无法创建音频渲染客户端", hr);
        return;
    }
    hr = client->Start();
    if (FAILED(hr)) {
        fail("音频输出设备启动失败", hr);
        return;
    }
    finishInit(ErrorInfo::Success());

    // Source-rate resampler state (identity when mixRate == srcRate). The
    // output sample interpolates between the last popped frame (prev) and the
    // next queued frame at the fractional position srcPos; a drained queue
    // resets it, so idle periods between plays never build up position debt.
    PcmResampler resampler(step);
    uint64_t seenFlushGen = flushGen_.load();
    const size_t bytesPerFrame = static_cast<size_t>(mixChannels) * ((isFloat ? 32u : mixBits) / 8u);
    const uint32_t minQueued = static_cast<uint32_t>(std::ceil(step));

    while (!stopFlag_.load()) {
        const DWORD wait = WaitForSingleObject(static_cast<HANDLE>(event_), 1000);
        if (stopFlag_.load()) break;
        if (wait != WAIT_OBJECT_0) continue;
        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding)) || !render) break;
        const UINT32 toWrite = padding < endpointFrames ? endpointFrames - padding : 0;
        latencyFrames_.store(static_cast<int64_t>(std::llround(static_cast<double>(padding) * step)));
        if (toWrite == 0) continue;
        BYTE* data = nullptr;
        if (FAILED(render->GetBuffer(toWrite, &data)) || !data) break;
        const double vol = muted_.load() ? 0.0 : volume_.load();
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (flushGen_.load() != seenFlushGen) {
                // Flushed while frames were in flight: start the next burst
                // from a clean state instead of blending into dropped audio.
                seenFlushGen = flushGen_.load();
                resampler.Reset();
            }
            const bool flowing = buffered_ > 0;
            if (flowing && buffered_ < minQueued) underruns_.fetch_add(1);
            int64_t usedTotal = 0;
            auto pop = [&](double& l, double& r) -> bool {
                if (buffered_ == 0) return false;
                l = static_cast<double>(ring_[static_cast<size_t>(tail_) * 2]);
                r = static_cast<double>(ring_[static_cast<size_t>(tail_) * 2 + 1]);
                tail_ = (tail_ + 1) % capacity_;
                --buffered_;
                return true;
            };
            auto peek = [&](double& l, double& r) -> bool {
                if (buffered_ == 0) return false;
                l = static_cast<double>(ring_[static_cast<size_t>(tail_) * 2]);
                r = static_cast<double>(ring_[static_cast<size_t>(tail_) * 2 + 1]);
                return true;
            };
            for (UINT32 n = 0; n < toWrite; ++n) {
                double l = 0.0;
                double r = 0.0;
                usedTotal += resampler.Next(pop, peek, l, r);
                l *= vol;
                r *= vol;
                BYTE* frame = data + static_cast<size_t>(n) * bytesPerFrame;
                if (isFloat) {
                    float* o = reinterpret_cast<float*>(frame);
                    for (uint32_t c = 0; c < mixChannels; ++c) {
                        const double v = (c == 0) ? l : (c == 1 ? r : 0.5 * (l + r));
                        o[c] = static_cast<float>(v / 32768.0);
                    }
                } else {
                    int16_t* o = reinterpret_cast<int16_t*>(frame);
                    for (uint32_t c = 0; c < mixChannels; ++c) {
                        const double v = (c == 0) ? l : (c == 1 ? r : 0.5 * (l + r));
                        o[c] = static_cast<int16_t>(std::clamp<long>(std::lround(v), -32768L, 32767L));
                    }
                }
            }
            // Only frames actually taken from the queue count as presented:
            // the playhead follows the audio, not the device clock, so an idle
            // device between plays does not advance the position.
            consumed_.fetch_add(usedTotal);
            if (flowing && buffered_ == 0) underruns_.fetch_add(1);
        }
        spaceCv_.notify_all();
        if (FAILED(render->ReleaseBuffer(toWrite, 0))) break;
    }
    client->Stop();
    {
        std::lock_guard<std::mutex> lk2(mutex_);
        running_ = false;
        spaceCv_.notify_all();
    }
    if (mix) CoTaskMemFree(mix);
    cleanup();
}

} // namespace mortalsc
