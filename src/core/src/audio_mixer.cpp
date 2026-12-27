#include "mortalsc/audio_mixer.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "mortalsc/feature_support.h"

#include <windows.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <filesystem>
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

std::string QueryProcessDisplayName(DWORD pid) {
    std::string label;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) {
        wchar_t path[1024]{};
        DWORD size = static_cast<DWORD>(std::size(path));
        if (QueryFullProcessImageNameW(h, 0, path, &size) && size > 0) {
            label = WideToUtf8(std::filesystem::path(path).filename().wstring());
        }
        CloseHandle(h);
    }
    if (label.empty()) {
        return "Process " + std::to_string(pid);
    }
    return label + " (PID " + std::to_string(pid) + ")";
}

bool IsProcessStillAlive(HANDLE processHandle) {
    if (!processHandle) {
        return true;
    }
    return WaitForSingleObject(processHandle, 0) != WAIT_OBJECT_0;
}

#if defined(NTDDI_VERSION) && (NTDDI_VERSION >= NTDDI_WIN10_FE)
// FtmBase implements IAgileObject; without an agile handler ActivateAudioInterfaceAsync
// rejects the call synchronously with E_ILLEGAL_METHOD_CALL on an MTA capture thread.
class ProcessLoopbackActivationHandler
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          IActivateAudioInterfaceCompletionHandler,
          Microsoft::WRL::FtmBase> {
public:
    ProcessLoopbackActivationHandler() {
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    ~ProcessLoopbackActivationHandler() {
        if (event_) {
            CloseHandle(event_);
            event_ = nullptr;
        }
    }

    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation* operation) override {
        HRESULT activateResult = E_FAIL;
        ComPtr<IUnknown> activated;
        if (operation) {
            HRESULT hrActivate = E_FAIL;
            const HRESULT hrCall = operation->GetActivateResult(&hrActivate, &activated);
            if (SUCCEEDED(hrCall) && SUCCEEDED(hrActivate) && activated) {
                ComPtr<IAudioClient> client;
                if (SUCCEEDED(activated.As(&client)) && client) {
                    client_ = std::move(client);
                    activateResult = S_OK;
                } else {
                    activateResult = E_NOINTERFACE;
                }
            } else {
                activateResult = FAILED(hrCall) ? hrCall : hrActivate;
            }
        }
        resultHr_ = activateResult;
        if (event_) {
            SetEvent(event_);
        }
        return S_OK;
    }

    HRESULT WaitForClient(DWORD timeoutMs, ComPtr<IAudioClient>& outClient) {
        if (!event_) {
            return E_FAIL;
        }
        const DWORD waitResult = WaitForSingleObject(event_, timeoutMs);
        if (waitResult != WAIT_OBJECT_0) {
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        if (SUCCEEDED(resultHr_)) {
            outClient = client_;
        }
        return resultHr_;
    }

private:
    HANDLE event_ = nullptr;
    HRESULT resultHr_ = E_FAIL;
    ComPtr<IAudioClient> client_;
};

HRESULT ActivateProcessLoopbackClient(DWORD targetPid, ComPtr<IAudioClient>& outClient) {
    outClient.Reset();
    AUDIOCLIENT_ACTIVATION_PARAMS activationParams{};
    activationParams.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    activationParams.ProcessLoopbackParams.TargetProcessId = targetPid;
    activationParams.ProcessLoopbackParams.ProcessLoopbackMode =
        PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT propParams{};
    propParams.vt = VT_BLOB;
    propParams.blob.cbSize = sizeof(activationParams);
    propParams.blob.pBlobData = reinterpret_cast<BYTE*>(&activationParams);

    auto handler = Microsoft::WRL::Make<ProcessLoopbackActivationHandler>();
    if (!handler) {
        return E_OUTOFMEMORY;
    }

    ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    HRESULT hr = ActivateAudioInterfaceAsync(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
        __uuidof(IAudioClient),
        &propParams,
        handler.Get(),
        &operation);
    if (FAILED(hr)) {
        return hr;
    }
    return handler->WaitForClient(2500, outClient);
}
#else
HRESULT ActivateProcessLoopbackClient(DWORD, ComPtr<IAudioClient>& outClient) {
    outClient.Reset();
    return E_NOTIMPL;
}
#endif

} // namespace

ProcessLoopbackFailureDecision DecideProcessLoopbackFailure(
    ProcessLoopbackFailureStage stage,
    uint32_t targetPid,
    const std::string& detail,
    const std::string& targetName)
{
    ProcessLoopbackFailureDecision d{};
    const std::string label = targetName.empty()
        ? ("PID " + std::to_string(targetPid))
        : targetName;
    const std::string suffix = detail.empty() ? std::string() : (" (" + detail + ")");
    switch (stage) {
        case ProcessLoopbackFailureStage::InvalidTargetPid:
            d.fallbackToSystem = true;
            d.loopbackStatus = "fallback (system loopback)";
            d.fallbackReason = "invalid target process id";
            d.warning = "Selected-app audio unavailable: invalid target process ID; fell back to full system audio capture.";
            break;
        case ProcessLoopbackFailureStage::UnsupportedBuild:
            d.fallbackToSystem = true;
            d.loopbackStatus = "fallback (system loopback)";
            d.fallbackReason = "unsupported Windows build (requires Windows 10 build 20348 or Windows 11)" + suffix;
            d.warning = "Selected-app audio is not supported on this Windows build; fell back to full system audio capture.";
            break;
        case ProcessLoopbackFailureStage::ActivationFailed:
            d.fallbackToSystem = true;
            d.loopbackStatus = "fallback (system loopback)";
            d.fallbackReason = "WASAPI process loopback activation failed: " + detail;
            d.warning = "Selected-app audio activation failed for " + label + suffix +
                "; fell back to full system audio capture.";
            break;
        case ProcessLoopbackFailureStage::InitializeFailed:
            d.fallbackToSystem = true;
            d.loopbackStatus = "fallback (system loopback)";
            d.fallbackReason = "WASAPI process loopback initialization failed: " + detail;
            d.warning = "Selected-app audio init failed for " + label + suffix +
                "; fell back to full system audio capture.";
            break;
        case ProcessLoopbackFailureStage::StartFailed:
            d.fallbackToSystem = true;
            d.loopbackStatus = "fallback (system loopback)";
            d.fallbackReason = "WASAPI process loopback start failed: " + detail;
            d.warning = "Selected-app audio start failed for " + label + suffix +
                "; fell back to full system audio capture.";
            break;
        case ProcessLoopbackFailureStage::TargetExitedBeforeStart:
            d.targetExited = true;
            d.loopbackStatus = "target process exited";
            d.warning = "Selected-app audio unavailable: target process already exited.";
            break;
        case ProcessLoopbackFailureStage::TargetExitedDuringCapture:
            d.targetExited = true;
            d.loopbackStatus = "target process exited";
            d.warning = "Selected-app audio stopped: target process exited; continuing video-only capture.";
            break;
    }
    return d;
}

AudioCaptureMixer::AudioCaptureMixer()
    : accumRing_(static_cast<size_t>(kRingFrames * kOutChannels), 0.0f),
      systemTapRing_(static_cast<size_t>(kRingFrames * kOutChannels), 0.0f),
      micTapRing_(static_cast<size_t>(kRingFrames * kOutChannels), 0.0f) {}

AudioCaptureMixer::~AudioCaptureMixer() {
    Stop();
}

bool AudioCaptureMixer::Start(
    const RecordingTimeline* timeline,
    const AudioMixerConfig& config,
    ChunkCallback onChunk,
    WarningCallback onWarning,
    MicDisconnectedCallback onMicDisconnected)
{
    Stop();
    if (!timeline) {
        return false;
    }

    timeline_ = timeline;
    config_ = config;
    onChunk_ = std::move(onChunk);
    onWarning_ = std::move(onWarning);
    onMicDisconnected_ = std::move(onMicDisconnected);

    {
        std::lock_guard<std::mutex> lk(mixMutex_);
        std::fill(accumRing_.begin(), accumRing_.end(), 0.0f);
        std::fill(systemTapRing_.begin(), systemTapRing_.end(), 0.0f);
        std::fill(micTapRing_.begin(), micTapRing_.end(), 0.0f);
        nextDrainFrame_ = 0;
        firstPlacedSystemFrame_ = -1;
        firstPlacedMicFrame_ = -1;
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

bool AudioCaptureMixer::GetFirstPlacedFrame(bool loopback, int64_t& outFrame) const {
    std::lock_guard<std::mutex> lk(mixMutex_);
    const int64_t v = loopback ? firstPlacedSystemFrame_ : firstPlacedMicFrame_;
    if (v < 0) return false;
    outFrame = v;
    return true;
}

void AudioCaptureMixer::MixResampled(
    const std::vector<float>& stereo48k,
    int64_t packetQpc100ns,
    float gain,
    int64_t& expectedFrame,
    bool& hasExpected,
    bool isLoopback)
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
    const bool hasTap = static_cast<bool>(config_.sourceTapCallback);
    std::vector<float>& tapRing = isLoopback ? systemTapRing_ : micTapRing_;
    int64_t& firstPlaced = isLoopback ? firstPlacedSystemFrame_ : firstPlacedMicFrame_;
    for (int64_t i = 0; i < outFrames; ++i) {
        const int64_t f = targetFrame + i;
        if (f < 0 || f < nextDrainFrame_ || f >= nextDrainFrame_ + kRingFrames) {
            continue;
        }
        if (firstPlaced < 0) {
            firstPlaced = f;
        }
        const size_t idx = static_cast<size_t>((f % kRingFrames) * 2);
        const float l = stereo48k[static_cast<size_t>(i) * 2 + 0] * gain;
        const float r = stereo48k[static_cast<size_t>(i) * 2 + 1] * gain;
        accumRing_[idx + 0] += l;
        accumRing_[idx + 1] += r;
        if (hasTap) {
            tapRing[idx + 0] += l;
            tapRing[idx + 1] += r;
        }
    }
}

void AudioCaptureMixer::CaptureLoop(bool isLoopback, std::atomic<bool>* initReady) {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(comHr);

    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    auto cleanupThread = [&]() {
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (comInit) CoUninitialize();
    };

    auto notifyWarn = [&](const std::string& msg) {
        if (onWarning_) {
            onWarning_(msg);
        }
    };

    bool processLoopback = isLoopback && config_.audioSource == AudioSourceMode::SelectedApp;
    const DWORD targetPid = config_.appProcessId;
    bool fellBackToSystem = false;
    std::string fallbackReason;

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    WAVEFORMATEX processFormat{};
    WAVEFORMATEX* mixFmtAllocated = nullptr;
    const WAVEFORMATEX* mixFmt = nullptr;
    HANDLE targetProcess = nullptr;
    std::string devName;
    std::string micEndpointId;

    auto failInit = [&](bool forLoopback, const std::string& status, const std::string& warnMsg, bool targetExited) {
        {
            std::lock_guard<std::mutex> lk(statsMutex_);
            if (forLoopback) {
                stats_.loopbackOk = false;
                stats_.loopbackDevice = devName;
                stats_.loopbackStatus = status;
                stats_.loopbackIsProcessScoped = processLoopback;
                stats_.loopbackTargetPid = processLoopback ? targetPid : 0;
                stats_.loopbackFallbackReason = fellBackToSystem ? fallbackReason : std::string();
                if (targetExited) {
                    stats_.loopbackTargetExited = true;
                }
            } else {
                stats_.micOk = false;
                stats_.micDevice = devName;
                stats_.micStatus = status;
            }
        }
        if (!warnMsg.empty()) {
            notifyWarn(warnMsg);
        }
        if (initReady) initReady->store(true);
        if (targetProcess) {
            CloseHandle(targetProcess);
            targetProcess = nullptr;
        }
        if (mixFmtAllocated) {
            CoTaskMemFree(mixFmtAllocated);
            mixFmtAllocated = nullptr;
        }
        cleanupThread();
    };

    HRESULT hr = S_OK;

    if (processLoopback) {
        auto applyFailure = [&](ProcessLoopbackFailureStage stage, const std::string& detail) {
            const ProcessLoopbackFailureDecision decision =
                DecideProcessLoopbackFailure(stage, targetPid, detail, devName);
            if (!decision.fallbackToSystem) {
                failInit(true, decision.loopbackStatus, decision.warning, decision.targetExited);
                return;
            }
            // Release partially-created process-loopback resources, then re-enter
            // the full system loopback path with an explicit fallback status.
            if (client) {
                client->Stop();
            }
            capture.Reset();
            client.Reset();
            enumerator.Reset();
            device.Reset();
            if (targetProcess) {
                CloseHandle(targetProcess);
                targetProcess = nullptr;
            }
            processFormat = WAVEFORMATEX{};
            mixFmt = nullptr;
            processLoopback = false;
            fellBackToSystem = true;
            fallbackReason = decision.fallbackReason;
            if (!decision.warning.empty()) {
                notifyWarn(decision.warning);
            }
        };

        if (targetPid == 0) {
            applyFailure(ProcessLoopbackFailureStage::InvalidTargetPid, {});
        } else {
            bool supported = false;
            if (config_.processLoopbackSupportedHook) {
                supported = config_.processLoopbackSupportedHook();
            } else {
                // Test-only seam used by the isolated CLI/script gate to simulate
                // an unsupported Windows build without touching the OS or UI.
                wchar_t forceValue[8]{};
                const DWORD forceLen = GetEnvironmentVariableW(
                    L"MORTALSC_TEST_FORCE_NO_PROCESS_LOOPBACK", forceValue, 8);
                const bool forceUnsupported = forceLen > 0 && forceLen < 8 && forceValue[0] == L'1';
                supported = !forceUnsupported && IsProcessLoopbackSupported();
            }
            if (!supported) {
                applyFailure(ProcessLoopbackFailureStage::UnsupportedBuild, {});
            } else {
                devName = QueryProcessDisplayName(targetPid);
                targetProcess = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, targetPid);
                bool targetExitedBeforeStart = false;
                if (!targetProcess) {
                    const DWORD openErr = GetLastError();
                    if (openErr == ERROR_INVALID_PARAMETER) {
                        targetExitedBeforeStart = true;
                    }
                    // Access-denied targets can still be captured; exit detection falls back to WASAPI status.
                } else if (!IsProcessStillAlive(targetProcess)) {
                    CloseHandle(targetProcess);
                    targetProcess = nullptr;
                    targetExitedBeforeStart = true;
                }

                if (targetExitedBeforeStart) {
                    applyFailure(ProcessLoopbackFailureStage::TargetExitedBeforeStart, {});
                } else {
                    HRESULT activateHr = E_FAIL;
                    if (config_.processLoopbackActivateResultHook) {
                        activateHr = config_.processLoopbackActivateResultHook(targetPid);
                    } else {
                        activateHr = ActivateProcessLoopbackClient(targetPid, client);
                    }
                    if (FAILED(activateHr) || !client) {
                        applyFailure(
                            ProcessLoopbackFailureStage::ActivationFailed,
                            FormatHResult(FAILED(activateHr) ? activateHr : E_NOINTERFACE));
                    } else {
                        processFormat.wFormatTag = WAVE_FORMAT_PCM;
                        processFormat.nChannels = 2;
                        processFormat.nSamplesPerSec = kOutSampleRate;
                        processFormat.wBitsPerSample = 16;
                        processFormat.nBlockAlign = static_cast<WORD>(processFormat.nChannels * processFormat.wBitsPerSample / 8);
                        processFormat.nAvgBytesPerSec = processFormat.nSamplesPerSec * processFormat.nBlockAlign;
                        processFormat.cbSize = 0;
                        mixFmt = &processFormat;

                        hr = client->Initialize(
                            AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_LOOPBACK,
                            1'000'000,
                            0,
                            &processFormat,
                            nullptr);
                        if (FAILED(hr)) {
                            applyFailure(ProcessLoopbackFailureStage::InitializeFailed, FormatHResult(hr));
                        } else {
                            hr = client->GetService(IID_PPV_ARGS(&capture));
                            if (FAILED(hr)) {
                                applyFailure(ProcessLoopbackFailureStage::InitializeFailed, FormatHResult(hr));
                            } else {
                                hr = client->Start();
                                if (FAILED(hr)) {
                                    applyFailure(ProcessLoopbackFailureStage::StartFailed, FormatHResult(hr));
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (!processLoopback) {
        hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
        if (SUCCEEDED(hr)) {
            hr = OpenAudioEndpoint(
                enumerator.Get(),
                isLoopback,
                config_.micDeviceId,
                config_.micDeviceNameQuery,
                device);
        }

        if (FAILED(hr) || !device) {
            const std::string baseStatus = (hr == E_NOTFOUND || hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND))
                ? (isLoopback ? "No system audio output device found" : "No microphone device found")
                : ("Audio endpoint lookup failed: " + FormatHResult(hr));
            const std::string status = fellBackToSystem
                ? ("fallback (system loopback) failed: " + baseStatus)
                : baseStatus;
            failInit(
                isLoopback,
                status,
                (isLoopback ? "System audio unavailable: " : "Microphone unavailable: ") + baseStatus +
                    (fellBackToSystem ? " (after selected-app audio fallback)" : ""),
                false);
            return;
        }

        devName = GetDeviceFriendlyName(device.Get());
        if (!isLoopback) {
            LPWSTR wideId = nullptr;
            if (SUCCEEDED(device->GetId(&wideId)) && wideId) {
                micEndpointId = WideToUtf8(wideId);
                CoTaskMemFree(wideId);
            }
        }

        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client);
        if (SUCCEEDED(hr)) {
            hr = client->GetMixFormat(&mixFmtAllocated);
            if (SUCCEEDED(hr)) {
                mixFmt = mixFmtAllocated;
            }
        }

        const DWORD flags = isLoopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        if (SUCCEEDED(hr) && mixFmt) {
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
            const std::string baseStatus = "WASAPI init failed: " + FormatHResult(hr);
            const std::string status = fellBackToSystem
                ? ("fallback (system loopback) failed: " + baseStatus)
                : baseStatus;
            failInit(
                isLoopback,
                status,
                (isLoopback ? "System audio init failed (" : "Microphone init failed (") + devName + "): " + baseStatus +
                    (fellBackToSystem ? " (after selected-app audio fallback)" : ""),
                false);
            return;
        }
    }

    {
        std::ostringstream oss;
        oss << mixFmt->nSamplesPerSec << "Hz " << mixFmt->nChannels << "ch " << mixFmt->wBitsPerSample << "bit";
        std::lock_guard<std::mutex> lk(statsMutex_);
        if (isLoopback) {
            stats_.loopbackOk = true;
            stats_.loopbackDevice = devName;
            stats_.loopbackFormat = oss.str();
            stats_.loopbackStatus = processLoopback
                ? "active (process loopback)"
                : (fellBackToSystem ? "fallback (system loopback)" : "active");
            stats_.loopbackIsProcessScoped = processLoopback;
            stats_.loopbackTargetPid = processLoopback ? targetPid : 0;
            stats_.loopbackTargetExited = false;
            stats_.loopbackFallbackReason = fellBackToSystem ? fallbackReason : std::string();
            systemActive_.store(true);
            systemPeak_.store(0.0f);
        } else {
            stats_.micOk = true;
            stats_.micDevice = devName;
            stats_.micFormat = oss.str();
            stats_.micStatus = "active";
            micActive_.store(true);
            micPeak_.store(0.0f);
        }
    }

    if (initReady) initReady->store(true);

    int64_t expectedFrame = 0;
    bool hasExpected = false;
    std::vector<float> resampled;
    const float gain = std::clamp(isLoopback ? config_.loopbackGain : config_.micGain, 0.0f, 4.0f);
    auto lastMicDeviceCheck = std::chrono::steady_clock::now();

    auto markDisconnected = [&](const std::string& status, const std::string& warnMsg, bool targetExited) {
        if (isLoopback) {
            {
                std::lock_guard<std::mutex> lk(statsMutex_);
                stats_.loopbackOk = false;
                stats_.loopbackStatus = status;
                if (targetExited) {
                    stats_.loopbackTargetExited = true;
                }
            }
            systemActive_.store(false);
            systemPeak_.store(0.0f);
            notifyWarn(warnMsg);
        } else {
            {
                std::lock_guard<std::mutex> lk(statsMutex_);
                stats_.micOk = false;
                stats_.micStatus = status;
            }
            micActive_.store(false);
            micPeak_.store(0.0f);
            notifyWarn(warnMsg);
            if (onMicDisconnected_) {
                onMicDisconnected_();
            }
        }
    };

    while (running_.load()) {
        // Per-app capture: stop cleanly when target process exits.
        if (processLoopback && targetProcess && !IsProcessStillAlive(targetProcess)) {
            markDisconnected(
                "target process exited",
                "Selected-app audio stopped: target process exited; continuing video-only capture.",
                true);
            break;
        }

        // Mic capture: poll endpoint state every ~500ms to surface unexpected disconnects.
        if (!isLoopback && !micEndpointId.empty()) {
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastMicDeviceCheck).count() >= 500) {
                lastMicDeviceCheck = now;
                DWORD devState = DEVICE_STATE_ACTIVE;
                ComPtr<IMMDevice> checkDevice;
                const std::wstring wideId = Utf8ToWide(micEndpointId);
                HRESULT stateHr = enumerator
                    ? enumerator->GetDevice(wideId.c_str(), &checkDevice)
                    : E_FAIL;
                if (SUCCEEDED(stateHr) && checkDevice) {
                    stateHr = checkDevice->GetState(&devState);
                }
                if (FAILED(stateHr) || devState != DEVICE_STATE_ACTIVE) {
                    markDisconnected(
                        "microphone disconnected",
                        "Microphone disconnected during recording; continuing without microphone audio.",
                        false);
                    break;
                }
            }
        }

        UINT32 pktLen = 0;
        hr = capture->GetNextPacketSize(&pktLen);
        if (FAILED(hr)) {
            if (isLoopback) {
                if (processLoopback && targetProcess && !IsProcessStillAlive(targetProcess)) {
                    markDisconnected(
                        "target process exited",
                        "Selected-app audio stopped: target process exited; continuing video-only capture.",
                        true);
                } else {
                    markDisconnected(
                        "WASAPI loopback stopped: " + FormatHResult(hr),
                        "System audio capture stopped: " + FormatHResult(hr),
                        false);
                }
            } else {
                markDisconnected(
                    "microphone disconnected",
                    "Microphone disconnected during recording; continuing without microphone audio.",
                    false);
            }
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

        bool captureFailed = false;
        HRESULT captureFailHr = S_OK;

        while (pktLen > 0 && running_.load()) {
            BYTE* data = nullptr;
            UINT32 numFrames = 0;
            DWORD bufFlags = 0;
            UINT64 devPos = 0;
            UINT64 qpcPos = 0;
            hr = capture->GetBuffer(&data, &numFrames, &bufFlags, &devPos, &qpcPos);
            if (FAILED(hr)) {
                captureFailed = true;
                captureFailHr = hr;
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
                MixResampled(resampled, packetQpc, gain, expectedFrame, hasExpected, isLoopback);
                const int64_t activeStart100ns = timeline_->ActiveDuration100ns(packetQpc);
                const int64_t pktDur100ns = mixFmt->nSamplesPerSec > 0
                    ? static_cast<int64_t>(std::llround(
                          static_cast<double>(numFrames) * 1e7 / static_cast<double>(mixFmt->nSamplesPerSec)))
                    : 0;
                const int64_t pktEnd100ns = activeStart100ns + std::max<int64_t>(0, pktDur100ns);
                std::lock_guard<std::mutex> lk(statsMutex_);
                AudioStreamClock& clock = isLoopback ? stats_.loopbackClock : stats_.micClock;
                if (!clock.valid) {
                    clock.valid = true;
                    clock.firstPacketQpc100ns = activeStart100ns;
                    clock.lastPacketEndQpc100ns = pktEnd100ns;
                    clock.deviceSampleRate = mixFmt->nSamplesPerSec;
                } else if (pktEnd100ns > clock.lastPacketEndQpc100ns) {
                    clock.lastPacketEndQpc100ns = pktEnd100ns;
                }
                clock.deviceFrames += numFrames;
                clock.packets++;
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

            hr = capture->GetNextPacketSize(&pktLen);
            if (FAILED(hr)) {
                captureFailed = true;
                captureFailHr = hr;
                break;
            }
        }

        if (captureFailed) {
            if (isLoopback) {
                if (processLoopback && targetProcess && !IsProcessStillAlive(targetProcess)) {
                    markDisconnected(
                        "target process exited",
                        "Selected-app audio stopped: target process exited; continuing video-only capture.",
                        true);
                } else {
                    markDisconnected(
                        "WASAPI loopback stopped: " + FormatHResult(captureFailHr),
                        "System audio capture stopped: " + FormatHResult(captureFailHr),
                        false);
                }
            } else {
                markDisconnected(
                    "microphone disconnected",
                    "Microphone disconnected during recording; continuing without microphone audio.",
                    false);
            }
            break;
        }
    }

    if (client) {
        client->Stop();
    }
    if (mixFmtAllocated) {
        CoTaskMemFree(mixFmtAllocated);
    }
    if (targetProcess) {
        CloseHandle(targetProcess);
    }
    if (isLoopback) {
        systemActive_.store(false);
    } else {
        micActive_.store(false);
    }
    cleanupThread();
}

void AudioCaptureMixer::DrainLoop() {
    std::vector<int16_t> pcmChunk(kChunkFrames * kOutChannels);
    std::vector<int16_t> systemTapChunk(kChunkFrames * kOutChannels);
    std::vector<int16_t> micTapChunk(kChunkFrames * kOutChannels);
    constexpr int64_t kLookbehindFrames = 2880; // 60ms convergence window for dual streams

    while (running_.load()) {
        if (!timeline_ || timeline_->IsPaused()) {
            Sleep(5);
            continue;
        }

        const int64_t active100ns = timeline_->ActiveDuration100ns(NowQpc100ns());
        const int64_t nowFrame = static_cast<int64_t>(
            std::llround(static_cast<double>(active100ns) * kOutSampleRate / 1e7));
        const bool hasTap = static_cast<bool>(config_.sourceTapCallback);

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
                    if (hasTap) {
                        const float sl = std::clamp(systemTapRing_[idx + 0], -1.0f, 1.0f);
                        const float sr = std::clamp(systemTapRing_[idx + 1], -1.0f, 1.0f);
                        const float ml = std::clamp(micTapRing_[idx + 0], -1.0f, 1.0f);
                        const float mr = std::clamp(micTapRing_[idx + 1], -1.0f, 1.0f);
                        systemTapRing_[idx + 0] = 0.0f;
                        systemTapRing_[idx + 1] = 0.0f;
                        micTapRing_[idx + 0] = 0.0f;
                        micTapRing_[idx + 1] = 0.0f;
                        systemTapChunk[static_cast<size_t>(i) * 2 + 0] = static_cast<int16_t>(std::lrintf(sl * 32767.0f));
                        systemTapChunk[static_cast<size_t>(i) * 2 + 1] = static_cast<int16_t>(std::lrintf(sr * 32767.0f));
                        micTapChunk[static_cast<size_t>(i) * 2 + 0] = static_cast<int16_t>(std::lrintf(ml * 32767.0f));
                        micTapChunk[static_cast<size_t>(i) * 2 + 1] = static_cast<int16_t>(std::lrintf(mr * 32767.0f));
                    }
                }
                nextDrainFrame_ += kChunkFrames;
            }

            const int64_t ts100ns = (chunkStart * 10'000'000LL) / kOutSampleRate;
            const int64_t dur100ns = (static_cast<int64_t>(kChunkFrames) * 10'000'000LL) / kOutSampleRate;
            if (onChunk_) {
                onChunk_(pcmChunk.data(), kChunkFrames, ts100ns, dur100ns);
            }
            if (hasTap && config_.sourceTapCallback) {
                if (config_.enableLoopback) {
                    config_.sourceTapCallback(true, systemTapChunk.data(), kChunkFrames, ts100ns, dur100ns);
                }
                if (config_.enableMic) {
                    config_.sourceTapCallback(false, micTapChunk.data(), kChunkFrames, ts100ns, dur100ns);
                }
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
