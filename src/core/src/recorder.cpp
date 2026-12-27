#include "mortalsc/app_paths.h"
#include "mortalsc/recorder.h"
#include "mortalsc/audio_mixer.h"
#include "mortalsc/camera_capture.h"
#include "mortalsc/camera_tiers.h"
#include "mortalsc/config.h"
#include "mortalsc/device_enumerator.h"
#include "mortalsc/mp4_duration.h"
#include "mortalsc/project.h"
#include "mortalsc/recording_events.h"
#include "mortalsc/recovery.h"
#include "mortalsc/state_machine.h"
#include "mortalsc/timeline.h"
#include "mortalsc/wav_writer.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>
#include <codecapi.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <icodecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgdx = winrt::Windows::Graphics::DirectX;
namespace wgd3d = winrt::Windows::Graphics::DirectX::Direct3D11;

namespace mortalsc {

namespace {

int64_t NowUnixSec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string UtcNowIso8601() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_s(&tm, &now);
    char buf[40];
    std::snprintf(
        buf,
        sizeof(buf),
        "%04d-%02d-%02dT%02d:%02d:%02dZ",
        tm.tm_year + 1900,
        tm.tm_mon + 1,
        tm.tm_mday,
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec);
    return std::string(buf);
}

struct __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1")) IDirect3DDxgiInterfaceAccess : ::IUnknown {
    virtual HRESULT __stdcall GetInterface(REFIID iid, void** object) = 0;
};

class Nv12SurfacePool {
public:
    void Initialize(ID3D11Device* dev, uint32_t w, uint32_t h) {
        std::lock_guard<std::mutex> lk(mutex_);
        device_ = dev;
        width_ = w;
        height_ = h;
        pool_.clear();
    }

    void Clear() {
        std::lock_guard<std::mutex> lk(mutex_);
        pool_.clear();
        device_ = nullptr;
    }

    ComPtr<ID3D11Texture2D> Acquire() {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!device_) return nullptr;
        for (auto& tex : pool_) {
            tex->AddRef();
            ULONG rc = tex->Release();
            if (rc == 1) {
                return tex;
            }
        }
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width_;
        desc.Height = height_;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &tex))) {
            return nullptr;
        }
        if (pool_.size() < 24) {
            pool_.push_back(tex);
        }
        return tex;
    }

private:
    mutable std::mutex mutex_;
    ID3D11Device* device_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    std::vector<ComPtr<ID3D11Texture2D>> pool_;
};

struct QueuedVideoFrame {
    ComPtr<ID3D11Texture2D> nv12Tex;
    int64_t timestamp100ns = 0;
};

struct SinkWriterBundle {
    ComPtr<IMFSinkWriter> sinkWriter;
    DWORD videoStreamIdx = 0;
    DWORD audioStreamIdx = 0;
    bool hasAudioStream = false;
    std::string encoderName;
    bool d3d11Aware = false;
    bool asyncMft = false;
};

ErrorInfo CreateSinkWriterPipeline(
    const std::wstring& wideOutputPath,
    IMFDXGIDeviceManager* dxgiMgr,
    uint32_t outW,
    uint32_t outH,
    uint32_t fps,
    VideoCodec codec,
    uint32_t bitrateMbps,
    uint32_t gopSize,
    bool enableAudioStream,
    bool fragmentedMp4,
    SinkWriterBundle& outBundle)
{
    outBundle = SinkWriterBundle{};

    ComPtr<IMFAttributes> swAttrs;
    MFCreateAttributes(&swAttrs, 8);
    swAttrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dxgiMgr);
    swAttrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    swAttrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    if (fragmentedMp4) {
        swAttrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_FMPEG4);
        // Write moov before fragments so a truncated tail remains playable after crash recovery.
        swAttrs->SetUINT32(MF_MPEG4SINK_MOOV_BEFORE_MDAT, TRUE);
        // Emit ~1s fragments for bounded recovery loss.
        swAttrs->SetUINT64(MF_MPEG4SINK_MIN_FRAGMENT_DURATION, 10'000'000ULL);
    } else {
        swAttrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    }

    HRESULT hr = MFCreateSinkWriterFromURL(wideOutputPath.c_str(), nullptr, swAttrs.Get(), &outBundle.sinkWriter);
    if (FAILED(hr)) {
        return ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "MFCreateSinkWriterFromURL failed: " + FormatHResult(hr),
            hr);
    }

    const GUID videoSubtype = (codec == VideoCodec::Hevc) ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    ComPtr<IMFMediaType> videoOutType;
    MFCreateMediaType(&videoOutType);
    videoOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoOutType->SetGUID(MF_MT_SUBTYPE, videoSubtype);
    videoOutType->SetUINT32(MF_MT_AVG_BITRATE, bitrateMbps * 1'000'000u);
    videoOutType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(videoOutType.Get(), MF_MT_FRAME_SIZE, outW, outH);
    MFSetAttributeRatio(videoOutType.Get(), MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(videoOutType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (codec == VideoCodec::H264) {
        videoOutType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    }
    videoOutType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    videoOutType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    videoOutType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    videoOutType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    hr = outBundle.sinkWriter->AddStream(videoOutType.Get(), &outBundle.videoStreamIdx);
    if (FAILED(hr)) {
        return ErrorInfo::Make(
            ErrorCode::EncoderUnavailable,
            "AddStream(video) failed for " + std::string(ToString(codec)) + ": " + FormatHResult(hr),
            hr);
    }

    ComPtr<IMFMediaType> videoInType;
    MFCreateMediaType(&videoInType);
    videoInType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    videoInType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    videoInType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(videoInType.Get(), MF_MT_FRAME_SIZE, outW, outH);
    MFSetAttributeRatio(videoInType.Get(), MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(videoInType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    videoInType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    videoInType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    videoInType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    videoInType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

    hr = outBundle.sinkWriter->SetInputMediaType(outBundle.videoStreamIdx, videoInType.Get(), nullptr);
    if (FAILED(hr)) {
        return ErrorInfo::Make(
            ErrorCode::EncoderUnavailable,
            "SetInputMediaType(NV12) failed: " + FormatHResult(hr),
            hr);
    }

    if (enableAudioStream) {
        ComPtr<IMFMediaType> audioOutType;
        MFCreateMediaType(&audioOutType);
        audioOutType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        audioOutType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        audioOutType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        audioOutType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, AudioCaptureMixer::kOutSampleRate);
        audioOutType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, AudioCaptureMixer::kOutChannels);
        audioOutType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000); // 192 kbps
        audioOutType->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        audioOutType->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);

        hr = outBundle.sinkWriter->AddStream(audioOutType.Get(), &outBundle.audioStreamIdx);
        if (FAILED(hr)) {
            return ErrorInfo::Make(
                ErrorCode::MediaFoundationError,
                "AddStream(audio AAC) failed: " + FormatHResult(hr),
                hr);
        }

        ComPtr<IMFMediaType> audioInType;
        MFCreateMediaType(&audioInType);
        audioInType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        audioInType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        audioInType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        audioInType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, AudioCaptureMixer::kOutSampleRate);
        audioInType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, AudioCaptureMixer::kOutChannels);
        audioInType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        audioInType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, AudioCaptureMixer::kOutSampleRate * 4);

        hr = outBundle.sinkWriter->SetInputMediaType(outBundle.audioStreamIdx, audioInType.Get(), nullptr);
        if (FAILED(hr)) {
            return ErrorInfo::Make(
                ErrorCode::MediaFoundationError,
                "SetInputMediaType(audio PCM) failed: " + FormatHResult(hr),
                hr);
        }
        outBundle.hasAudioStream = true;
    }

    // Configure VBR / GOP via ICodecAPI if exposed by MFT
    {
        ComPtr<ICodecAPI> codecApi;
        if (SUCCEEDED(outBundle.sinkWriter->GetServiceForStream(outBundle.videoStreamIdx, GUID_NULL, IID_PPV_ARGS(&codecApi)))) {
            VARIANT v{};
            v.vt = VT_UI4;
            v.ulVal = eAVEncCommonRateControlMode_UnconstrainedVBR;
            codecApi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
            v.ulVal = bitrateMbps * 1'000'000u;
            codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            v.ulVal = std::max<uint32_t>(1u, gopSize); // short 0.5s GOP for Master, 2s otherwise
            codecApi->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
        }
    }

    // Inspect instantiated video encoder MFT attributes
    {
        ComPtr<IMFTransform> mft;
        if (SUCCEEDED(outBundle.sinkWriter->GetServiceForStream(outBundle.videoStreamIdx, GUID_NULL, IID_PPV_ARGS(&mft)))) {
            ComPtr<IMFAttributes> mftAttrs;
            if (SUCCEEDED(mft->GetAttributes(&mftAttrs))) {
                UINT32 d3dAware = 0;
                UINT32 asyncMft = 0;
                mftAttrs->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware);
                mftAttrs->GetUINT32(MF_TRANSFORM_ASYNC, &asyncMft);
                outBundle.d3d11Aware = (d3dAware != 0);
                outBundle.asyncMft = (asyncMft != 0);

                WCHAR* friendly = nullptr;
                UINT32 len = 0;
                if (SUCCEEDED(mftAttrs->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendly, &len)) && friendly) {
                    outBundle.encoderName = WideToUtf8(friendly);
                    CoTaskMemFree(friendly);
                } else {
                    WCHAR* hwUrl = nullptr;
                    if (SUCCEEDED(mftAttrs->GetAllocatedString(MFT_ENUM_HARDWARE_URL_Attribute, &hwUrl, &len)) && hwUrl) {
                        outBundle.encoderName = "Hardware MFT (" + WideToUtf8(hwUrl) + ")";
                        CoTaskMemFree(hwUrl);
                    } else {
                        outBundle.encoderName = outBundle.d3d11Aware ? "Hardware D3D11 MFT" : "Software/Fallback MFT";
                    }
                }
            }
        }
    }

    return ErrorInfo::Success();
}

} // namespace

struct ScreenRecorder::Impl {
    RecorderStateMachine stateMachine;
    RecordingTimeline timeline;

    mutable std::mutex callbackMutex;
    RecorderCallbacks callbacks;

    mutable std::mutex warningsMutex;
    std::vector<std::string> warnings;

    // Active recording metadata
    RecordingConfig activeConfig{};
    std::string resolvedOutputPath;
    uint32_t outW = 0;
    uint32_t outH = 0;
    uint32_t targetBitrateMbps = 0;
    uint32_t gopSize = 0;
    VideoCodec activeCodec = VideoCodec::H264;
    std::string encoderName;
    bool hardwareAccelerated = false;
    int32_t adapterIndex = 0;
    std::string adapterName;

    // D3D11 / VideoProcessor / MF resources
    bool mfStarted = false;
    bool comInitialized = false;
    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<ID3D11DeviceContext> d3dContext;
    ComPtr<ID3D11VideoDevice> videoDevice;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    ComPtr<ID3D11VideoProcessor> vp;
    ComPtr<IMFDXGIDeviceManager> dxgiMgr;
    ComPtr<IMFSinkWriter> sinkWriter;
    DWORD videoStreamIdx = 0;
    DWORD audioStreamIdx = 0;
    bool hasAudioStream = false;

    // WGC resources
    wgd3d::IDirect3DDevice winrtDevice{nullptr};
    wgc::GraphicsCaptureItem captureItem{nullptr};
    wgc::Direct3D11CaptureFramePool framePool{nullptr};
    wgc::GraphicsCaptureSession captureSession{nullptr};
    winrt::event_token frameArrivedToken{};
    winrt::event_token itemClosedToken{};
    bool hasFrameToken = false;
    bool hasClosedToken = false;
    winrt::Windows::Graphics::SizeInt32 lastContentSize{0, 0};
    bool isRegionMode = false;
    RegionRect localCropRect{};

    // Threading & synchronization
    std::mutex vpMutex;
    std::mutex sinkMutex;
    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::deque<QueuedVideoFrame> videoQueue;
    static constexpr size_t kMaxQueue = 8;

    Nv12SurfacePool nv12Pool;
    AudioCaptureMixer audioMixer;
    CameraCapture cameraCapture;
    bool cameraEnabled = false;
    bool cameraOnly = false;
    std::thread videoWriterThread;

    // v0.6 independent camera track (project mode): second fragmented SinkWriter
    // + dedicated camera writer thread + separate VP/D2D pipeline state.
    std::string cameraTrackStagingPath;
    std::string cameraTrackFinalPath;
    ComPtr<IMFSinkWriter> cameraSinkWriter;
    DWORD cameraVideoStreamIdx = 0;
    std::thread cameraWriterThread;
    std::atomic<uint64_t> cameraTrackFramesEncoded{0};
    std::atomic<int64_t> cameraFirstWrittenTs100ns{-1};
    std::atomic<int64_t> cameraLastWrittenEndTs100ns{0};
    int64_t cameraFrameDur100ns = 0;
    HRESULT cameraFinalizeHr = S_OK;
    bool cameraFinalizeCalled = false;
    std::atomic<bool> cameraWriterErrorReported{false};
    ComPtr<ID3D11VideoProcessorEnumerator> camVpEnum;
    ComPtr<ID3D11VideoProcessor> camVp;

    // v0.6 project timeline markers (thread-safe; persisted on Stop).
    mutable std::mutex markersMutex;
    std::vector<RecorderMarker> projectMarkers;

    // v0.6 project package / fragmented MP4 / crash recovery state
    bool projectRecording = false;
    bool minimalRecording = false;
    std::string sessionId;
    std::string stagingPath;
    std::string recoveryDir;
    ProjectManifest projectManifest{};
    bool systemWavReady = false;
    bool micWavReady = false;
    std::string screenTrackFinalPath;
    std::string screenTrackStagingPath;
    std::string systemWavStagingPath;
    std::string micWavStagingPath;
    std::string mouseEventsStagingPath;
    std::string keyEventsStagingPath;
    WavWriter systemWav;
    WavWriter micWav;
    // Tracks the actual first written sample of each separated audio tap so the
    // manifest can record a real per-track offset and measured clock ratio.
    struct AudioTapState {
        bool started = false;
        int64_t firstWritten100ns = 0;
        uint64_t framesWritten = 0;
    };
    AudioTapState systemTap{};
    AudioTapState micTap{};
    InputEventCapture eventCapture;
    std::mutex journalMutex;
    RecoveryJournal journal{};
    std::atomic<bool> journalStop{false};
    std::thread journalThread;
    mutable std::mutex diagnosticsMutex;
    FrameIntervalHistogram frameIntervals;
    int64_t lastEncodedFrameTs = -1; // videoWriterThread only

    void RefreshJournalSnapshot() {
        const int64_t nowSec = NowUnixSec();
        const int64_t active100ns = timeline.IsStarted()
            ? timeline.ActiveDuration100ns(NowQpc100ns())
            : 0;
        FrameIntervalSummary fi{};
        {
            std::lock_guard<std::mutex> dlk(diagnosticsMutex);
            fi = frameIntervals.Summarize();
        }
        std::lock_guard<std::mutex> jlk(journalMutex);
        journal.updatedUnixSec = nowSec;
        journal.heartbeatUnixSec = nowSec;
        journal.activeDuration100ns = active100ns;
        journal.framesArrived = framesArrived.load();
        journal.framesEncoded = framesEncoded.load();
        journal.framesDropped = framesDropped.load();
        journal.frameIntervals = fi;
    }

    void WriteJournalSnapshot() {
        RecoveryJournal copy{};
        {
            std::lock_guard<std::mutex> jlk(journalMutex);
            copy = journal;
        }
        if (!recoveryDir.empty() && !copy.sessionId.empty()) {
            WriteRecoveryJournal(recoveryDir, copy);
        }
    }

    void JournalLoop() {
        while (!journalStop.load()) {
            for (int i = 0; i < 5 && !journalStop.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (journalStop.load()) break;
            RefreshJournalSnapshot();
            WriteJournalSnapshot();
        }
    }

    // Direct2D GPU compositor resources (only allocated when cameraEnabled == true)
    ComPtr<ID2D1Factory1> d2dFactory;
    ComPtr<ID2D1Device> d2dDevice;
    ComPtr<ID2D1DeviceContext> d2dContext;
    ComPtr<ID3D11Texture2D> compositeBgraTex;
    ComPtr<ID2D1Bitmap1> compositeTargetBitmap;
    ComPtr<ID3D11Texture2D> lastScreenCopyTex;
    ComPtr<ID2D1Bitmap1> lastScreenBitmap;
    uint32_t lastScreenW = 0;
    uint32_t lastScreenH = 0;
    ComPtr<ID2D1Bitmap1> cameraBitmap;
    ComPtr<ID2D1BitmapBrush1> cameraBrush;
    ComPtr<ID2D1SolidColorBrush> pipShadowBrush;
    ComPtr<ID2D1SolidColorBrush> pipOuterRimBrush;
    ComPtr<ID2D1SolidColorBrush> pipInnerRimBrush;
    CameraFrameSnapshot camScratch;
    uint64_t lastCompositedCamSeq = 0;
    uint32_t camBitmapW = 0;
    uint32_t camBitmapH = 0;

    std::atomic<bool> capturing{false};
    std::atomic<bool> checkedEpoch{false};
    std::atomic<bool> useSysRelTime{true};
    std::atomic<uint64_t> framesArrived{0};
    std::atomic<uint64_t> framesEncoded{0};
    std::atomic<uint64_t> framesDuplicated{0};
    std::atomic<uint64_t> framesDropped{0};
    std::atomic<uint64_t> framesSkippedPaused{0};
    std::atomic<uint64_t> writeErrors{0};
    std::atomic<uint64_t> audioChunksWritten{0};
    std::atomic<uint64_t> audioFramesWritten{0};

    void EmitState(RecorderState s) {
        std::function<void(RecorderState)> cb;
        {
            std::lock_guard<std::mutex> lk(callbackMutex);
            cb = callbacks.onStateChanged;
        }
        if (cb) cb(s);
    }

    void EmitWarning(const std::string& msg) {
        {
            std::lock_guard<std::mutex> lk(warningsMutex);
            warnings.push_back(msg);
        }
        std::function<void(const std::string&)> cb;
        {
            std::lock_guard<std::mutex> lk(callbackMutex);
            cb = callbacks.onWarning;
        }
        if (cb) cb(msg);
    }

    void EmitError(const ErrorInfo& err) {
        std::function<void(const ErrorInfo&)> cb;
        {
            std::lock_guard<std::mutex> lk(callbackMutex);
            cb = callbacks.onError;
        }
        if (cb) cb(err);
    }

    void EmitSourceClosed(const std::string& reason) {
        std::function<void(const std::string&)> cb;
        {
            std::lock_guard<std::mutex> lk(callbackMutex);
            cb = callbacks.onSourceClosed;
        }
        if (cb) cb(reason);
    }

    void EmitMicDisconnected() {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lk(callbackMutex);
            cb = callbacks.onMicDisconnected;
        }
        if (cb) cb();
    }

    bool SetupVideoProcessorLocked(uint32_t inputW, uint32_t inputH) {
        vp.Reset();
        vpEnum.Reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpDesc{};
        vpDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        vpDesc.InputFrameRate = {activeConfig.fps, 1};
        vpDesc.InputWidth = inputW;
        vpDesc.InputHeight = inputH;
        vpDesc.OutputFrameRate = {activeConfig.fps, 1};
        vpDesc.OutputWidth = outW;
        vpDesc.OutputHeight = outH;
        vpDesc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;

        HRESULT hr = videoDevice->CreateVideoProcessorEnumerator(&vpDesc, &vpEnum);
        if (SUCCEEDED(hr)) {
            hr = videoDevice->CreateVideoProcessor(vpEnum.Get(), 0, &vp);
        }
        if (FAILED(hr)) {
            return false;
        }

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCS{};
        inCS.Usage = 0;
        inCS.RGB_Range = 0; // Full range 0-255 RGB
        inCS.YCbCr_Matrix = 1; // BT.709
        inCS.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        videoContext->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &inCS);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCS{};
        outCS.Usage = 0;
        outCS.RGB_Range = 1; // Studio 16-235
        outCS.YCbCr_Matrix = 1; // BT.709
        outCS.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext->VideoProcessorSetOutputColorSpace(vp.Get(), &outCS);

        D3D11_VIDEO_COLOR bgColor{};
        bgColor.RGBA.R = 0.0f;
        bgColor.RGBA.G = 0.0f;
        bgColor.RGBA.B = 0.0f;
        bgColor.RGBA.A = 1.0f;
        videoContext->VideoProcessorSetOutputBackgroundColor(vp.Get(), FALSE, &bgColor);

        RECT srcRect{0, 0, static_cast<LONG>(inputW), static_cast<LONG>(inputH)};
        RECT streamDstRect{0, 0, static_cast<LONG>(outW), static_cast<LONG>(outH)};
        if (!cameraEnabled || projectRecording) {
            uint32_t effectiveSrcW = inputW;
            uint32_t effectiveSrcH = inputH;
            if (isRegionMode) {
                RegionRect clamped = ClampRegionToBounds(localCropRect, static_cast<int32_t>(inputW), static_cast<int32_t>(inputH));
                srcRect.left = clamped.x;
                srcRect.top = clamped.y;
                srcRect.right = clamped.x + clamped.width;
                srcRect.bottom = clamped.y + clamped.height;
                effectiveSrcW = static_cast<uint32_t>(clamped.width);
                effectiveSrcH = static_cast<uint32_t>(clamped.height);
            }

            const FittedRect fit = ComputeVideoDestRect(
                effectiveSrcW, effectiveSrcH, outW, outH, activeConfig.preserveAspectRatio);
            streamDstRect = RECT{fit.left, fit.top, fit.right, fit.bottom};
        }
        RECT targetRect{0, 0, static_cast<LONG>(outW), static_cast<LONG>(outH)};

        videoContext->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &srcRect);
        videoContext->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &streamDstRect);
        videoContext->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &targetRect);
        return true;
    }

    bool SetupD2DCompositorLocked() {
        D2D1_FACTORY_OPTIONS opts{};
        HRESULT hr = D2D1CreateFactory(
            D2D1_FACTORY_TYPE_MULTI_THREADED,
            __uuidof(ID2D1Factory1),
            &opts,
            &d2dFactory);
        if (FAILED(hr)) return false;

        ComPtr<IDXGIDevice> dxgiDev;
        hr = d3dDevice.As(&dxgiDev);
        if (FAILED(hr)) return false;

        hr = d2dFactory->CreateDevice(dxgiDev.Get(), &d2dDevice);
        if (FAILED(hr)) return false;

        hr = d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dContext);
        if (FAILED(hr)) return false;

        d2dContext->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        D3D11_TEXTURE2D_DESC cDesc{};
        cDesc.Width = outW;
        cDesc.Height = outH;
        cDesc.MipLevels = 1;
        cDesc.ArraySize = 1;
        cDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        cDesc.SampleDesc.Count = 1;
        cDesc.Usage = D3D11_USAGE_DEFAULT;
        cDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        hr = d3dDevice->CreateTexture2D(&cDesc, nullptr, &compositeBgraTex);
        if (FAILED(hr)) return false;

        ComPtr<IDXGISurface> compSurface;
        hr = compositeBgraTex.As(&compSurface);
        if (FAILED(hr)) return false;

        D2D1_BITMAP_PROPERTIES1 targetProps = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        hr = d2dContext->CreateBitmapFromDxgiSurface(compSurface.Get(), &targetProps, &compositeTargetBitmap);
        if (FAILED(hr)) return false;

        d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f), &pipShadowBrush);
        d2dContext->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.06f, 0.09f, 0.45f), &pipOuterRimBrush);
        d2dContext->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.90f), &pipInnerRimBrush);
        return true;
    }

    bool UpdateScreenCopyLocked(ID3D11Texture2D* srcTex) {
        if (!srcTex || !d2dContext) return false;
        D3D11_TEXTURE2D_DESC sd{};
        srcTex->GetDesc(&sd);
        if (sd.Width < 2 || sd.Height < 2) return false;

        if (!lastScreenCopyTex || lastScreenW != sd.Width || lastScreenH != sd.Height) {
            lastScreenBitmap.Reset();
            lastScreenCopyTex.Reset();

            D3D11_TEXTURE2D_DESC copyDesc{};
            copyDesc.Width = sd.Width;
            copyDesc.Height = sd.Height;
            copyDesc.MipLevels = 1;
            copyDesc.ArraySize = 1;
            copyDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            copyDesc.SampleDesc.Count = 1;
            copyDesc.Usage = D3D11_USAGE_DEFAULT;
            copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(d3dDevice->CreateTexture2D(&copyDesc, nullptr, &lastScreenCopyTex))) {
                return false;
            }

            ComPtr<IDXGISurface> surf;
            if (FAILED(lastScreenCopyTex.As(&surf))) {
                lastScreenCopyTex.Reset();
                return false;
            }
            D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
            if (FAILED(d2dContext->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &lastScreenBitmap))) {
                lastScreenCopyTex.Reset();
                return false;
            }
            lastScreenW = sd.Width;
            lastScreenH = sd.Height;
        }

        d3dContext->CopyResource(lastScreenCopyTex.Get(), srcTex);
        return true;
    }

    bool UpdateCameraBitmapLocked() {
        if (!d2dContext) return false;
        if (!cameraCapture.CopyLatestFrameIfNewer(lastCompositedCamSeq, camScratch)) {
            return false;
        }
        if (camScratch.width == 0 || camScratch.height == 0 || camScratch.bgra.empty()) {
            return false;
        }
        if (!cameraBitmap || camBitmapW != camScratch.width || camBitmapH != camScratch.height) {
            cameraBitmap.Reset();
            cameraBrush.Reset();
            D2D1_BITMAP_PROPERTIES1 cbp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
            if (FAILED(d2dContext->CreateBitmap(
                    D2D1::SizeU(camScratch.width, camScratch.height),
                    camScratch.bgra.data(),
                    camScratch.width * 4,
                    &cbp,
                    &cameraBitmap))) {
                return false;
            }
            camBitmapW = camScratch.width;
            camBitmapH = camScratch.height;
            D2D1_BITMAP_BRUSH_PROPERTIES1 bbp{};
            bbp.extendModeX = D2D1_EXTEND_MODE_CLAMP;
            bbp.extendModeY = D2D1_EXTEND_MODE_CLAMP;
            bbp.interpolationMode = D2D1_INTERPOLATION_MODE_LINEAR;
            d2dContext->CreateBitmapBrush(cameraBitmap.Get(), &bbp, nullptr, &cameraBrush);
        } else {
            D2D1_RECT_U dstRect = D2D1::RectU(0, 0, camScratch.width, camScratch.height);
            cameraBitmap->CopyFromMemory(&dstRect, camScratch.bgra.data(), camScratch.width * 4);
        }
        lastCompositedCamSeq = camScratch.seq;
        return true;
    }

    ComPtr<ID3D11Texture2D> ConvertCompositeToNv12Locked() {
        ComPtr<ID3D11Texture2D> nv12Tex = nv12Pool.Acquire();
        if (!nv12Tex) return nullptr;

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivDesc{};
        ivDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> inView;
        HRESULT vhr = videoDevice->CreateVideoProcessorInputView(
            compositeBgraTex.Get(), vpEnum.Get(), &ivDesc, &inView);

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovDesc{};
        ovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorOutputView> outView;
        if (SUCCEEDED(vhr)) {
            vhr = videoDevice->CreateVideoProcessorOutputView(
                nv12Tex.Get(), vpEnum.Get(), &ovDesc, &outView);
        }
        if (SUCCEEDED(vhr)) {
            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = inView.Get();
            vhr = videoContext->VideoProcessorBlt(vp.Get(), outView.Get(), 0, 1, &stream);
            d3dContext->Flush();
        }
        if (FAILED(vhr)) {
            return nullptr;
        }
        return nv12Tex;
    }

    // Camera-only mode: draws the latest camera frame (mirrored if requested) into the
    // intermediate BGRA surface and converts to NV12 for the encoder without any WGC objects.
    ComPtr<ID3D11Texture2D> RenderCameraOnlyToNv12Locked() {
        if (!compositeTargetBitmap || !d2dContext || !vp || !vpEnum || !compositeBgraTex) {
            return nullptr;
        }
        UpdateCameraBitmapLocked();
        if (!cameraBitmap || camBitmapW == 0 || camBitmapH == 0) {
            return nullptr;
        }

        d2dContext->SetTarget(compositeTargetBitmap.Get());
        d2dContext->BeginDraw();
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));

        const FittedRect fit = ComputeVideoDestRect(
            camBitmapW, camBitmapH, outW, outH, activeConfig.preserveAspectRatio);
        const D2D1_RECT_F dstRect = D2D1::RectF(
            static_cast<float>(fit.left),
            static_cast<float>(fit.top),
            static_cast<float>(fit.right),
            static_cast<float>(fit.bottom));
        if (activeConfig.cameraMirror) {
            const float mirrorTx = static_cast<float>(fit.left + fit.right);
            d2dContext->SetTransform(
                D2D1::Matrix3x2F::Scale(-1.0f, 1.0f) *
                D2D1::Matrix3x2F::Translation(mirrorTx, 0.0f));
            d2dContext->DrawBitmap(
                cameraBitmap.Get(), dstRect, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
            d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        } else {
            d2dContext->DrawBitmap(
                cameraBitmap.Get(), dstRect, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR);
        }

        HRESULT d2dHr = d2dContext->EndDraw();
        d2dContext->SetTarget(nullptr);
        if (FAILED(d2dHr)) {
            return nullptr;
        }
        return ConvertCompositeToNv12Locked();
    }

    bool SetupCameraTrackPipelineLocked() {
        if (!SetupD2DCompositorLocked()) return false;
        camVp.Reset();
        camVpEnum.Reset();
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpDesc{};
        vpDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        vpDesc.InputFrameRate = {activeConfig.fps, 1};
        vpDesc.InputWidth = outW;
        vpDesc.InputHeight = outH;
        vpDesc.OutputFrameRate = {activeConfig.fps, 1};
        vpDesc.OutputWidth = outW;
        vpDesc.OutputHeight = outH;
        vpDesc.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        HRESULT hr = videoDevice->CreateVideoProcessorEnumerator(&vpDesc, &camVpEnum);
        if (SUCCEEDED(hr)) {
            hr = videoDevice->CreateVideoProcessor(camVpEnum.Get(), 0, &camVp);
        }
        if (FAILED(hr)) {
            return false;
        }
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCS{};
        inCS.Usage = 0;
        inCS.RGB_Range = 0;
        inCS.YCbCr_Matrix = 1;
        inCS.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        videoContext->VideoProcessorSetStreamColorSpace(camVp.Get(), 0, &inCS);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCS{};
        outCS.Usage = 0;
        outCS.RGB_Range = 1;
        outCS.YCbCr_Matrix = 1;
        outCS.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext->VideoProcessorSetOutputColorSpace(camVp.Get(), &outCS);
        D3D11_VIDEO_COLOR bgColor{};
        bgColor.RGBA.R = 0.0f;
        bgColor.RGBA.G = 0.0f;
        bgColor.RGBA.B = 0.0f;
        bgColor.RGBA.A = 1.0f;
        videoContext->VideoProcessorSetOutputBackgroundColor(camVp.Get(), FALSE, &bgColor);
        RECT fullRect{0, 0, static_cast<LONG>(outW), static_cast<LONG>(outH)};
        videoContext->VideoProcessorSetStreamSourceRect(camVp.Get(), 0, TRUE, &fullRect);
        videoContext->VideoProcessorSetStreamDestRect(camVp.Get(), 0, TRUE, &fullRect);
        videoContext->VideoProcessorSetOutputTargetRect(camVp.Get(), TRUE, &fullRect);
        return true;
    }

    // Project-mode independent camera track: draws the latest camera frame
    // cover-cropped (unmirrored; export applies the manifest pipMirror flag) into
    // the full output frame, then converts BGRA -> NV12 through camVp.
    ComPtr<ID3D11Texture2D> RenderCameraTrackToNv12Locked() {
        if (!compositeTargetBitmap || !d2dContext || !camVp || !camVpEnum || !compositeBgraTex) {
            return nullptr;
        }
        UpdateCameraBitmapLocked();
        if (!cameraBitmap || camBitmapW == 0 || camBitmapH == 0) {
            return nullptr;
        }
        d2dContext->SetTarget(compositeTargetBitmap.Get());
        d2dContext->BeginDraw();
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
        const CropRectF cover = ComputeCoverCropRect(camBitmapW, camBitmapH, outW, outH);
        const D2D1_RECT_F dstRect = D2D1::RectF(
            0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH));
        const D2D1_RECT_F srcRect = D2D1::RectF(
            cover.x, cover.y, cover.x + cover.width, cover.y + cover.height);
        d2dContext->DrawBitmap(
            cameraBitmap.Get(), dstRect, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, srcRect);
        HRESULT d2dHr = d2dContext->EndDraw();
        d2dContext->SetTarget(nullptr);
        if (FAILED(d2dHr)) {
            return nullptr;
        }
        ComPtr<ID3D11Texture2D> nv12Tex = nv12Pool.Acquire();
        if (!nv12Tex) return nullptr;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivDesc{};
        ivDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> inView;
        HRESULT vhr = videoDevice->CreateVideoProcessorInputView(
            compositeBgraTex.Get(), camVpEnum.Get(), &ivDesc, &inView);
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovDesc{};
        ovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorOutputView> outView;
        if (SUCCEEDED(vhr)) {
            vhr = videoDevice->CreateVideoProcessorOutputView(
                nv12Tex.Get(), camVpEnum.Get(), &ovDesc, &outView);
        }
        if (SUCCEEDED(vhr)) {
            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = inView.Get();
            vhr = videoContext->VideoProcessorBlt(camVp.Get(), outView.Get(), 0, 1, &stream);
            d3dContext->Flush();
        }
        if (FAILED(vhr)) {
            return nullptr;
        }
        return nv12Tex;
    }

    ComPtr<ID3D11Texture2D> RenderCompositeToNv12Locked() {
        if (!lastScreenBitmap || !compositeTargetBitmap || !d2dContext || !vp || !vpEnum || !compositeBgraTex) {
            return nullptr;
        }

        UpdateCameraBitmapLocked();

        d2dContext->SetTarget(compositeTargetBitmap.Get());
        d2dContext->BeginDraw();
        d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
        d2dContext->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));

        D2D1_RECT_F srcRect = D2D1::RectF(0.0f, 0.0f, static_cast<float>(lastScreenW), static_cast<float>(lastScreenH));
        uint32_t effSrcW = lastScreenW;
        uint32_t effSrcH = lastScreenH;
        if (isRegionMode) {
            RegionRect clamped = ClampRegionToBounds(localCropRect, static_cast<int32_t>(lastScreenW), static_cast<int32_t>(lastScreenH));
            srcRect = D2D1::RectF(
                static_cast<float>(clamped.x),
                static_cast<float>(clamped.y),
                static_cast<float>(clamped.x + clamped.width),
                static_cast<float>(clamped.y + clamped.height));
            effSrcW = static_cast<uint32_t>(clamped.width);
            effSrcH = static_cast<uint32_t>(clamped.height);
        }

        const FittedRect fit = ComputeVideoDestRect(effSrcW, effSrcH, outW, outH, activeConfig.preserveAspectRatio);
        D2D1_RECT_F dstRect = D2D1::RectF(
            static_cast<float>(fit.left),
            static_cast<float>(fit.top),
            static_cast<float>(fit.right),
            static_cast<float>(fit.bottom));
        d2dContext->DrawBitmap(
            lastScreenBitmap.Get(),
            dstRect,
            1.0f,
            D2D1_INTERPOLATION_MODE_LINEAR,
            srcRect);

        // Composite circular camera PiP in selected corner
        if (cameraBitmap && cameraBrush && camBitmapW > 0 && camBitmapH > 0) {
            const PipLayout pip = ComputePipLayout(outW, outH, activeConfig.cameraPosition, activeConfig.cameraSize);
            if (pip.width >= 16 && pip.height >= 16) {
                const float cx = static_cast<float>(pip.x) + static_cast<float>(pip.width) * 0.5f;
                const float cy = static_cast<float>(pip.y) + static_cast<float>(pip.height) * 0.5f;
                const float r = pip.cornerRadius;

                if (pipShadowBrush) {
                    const float shadowY = std::max(2.0f, r * 0.045f);
                    pipShadowBrush->SetOpacity(0.10f);
                    d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + shadowY * 1.4f), r + 7.0f, r + 7.0f), pipShadowBrush.Get());
                    pipShadowBrush->SetOpacity(0.16f);
                    d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + shadowY), r + 4.0f, r + 4.0f), pipShadowBrush.Get());
                    pipShadowBrush->SetOpacity(0.24f);
                    d2dContext->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + shadowY * 0.5f), r + 1.5f, r + 1.5f), pipShadowBrush.Get());
                }

                const CropRectF cover = ComputeCoverCropRect(
                    camBitmapW, camBitmapH,
                    static_cast<uint32_t>(pip.width), static_cast<uint32_t>(pip.height));
                const float sx = static_cast<float>(pip.width) / std::max(1.0f, cover.width);
                const float sy = static_cast<float>(pip.height) / std::max(1.0f, cover.height);

                D2D1::Matrix3x2F xform = activeConfig.cameraMirror
                    ? (D2D1::Matrix3x2F::Translation(-cover.x, -cover.y) *
                       D2D1::Matrix3x2F::Scale(-sx, sy) *
                       D2D1::Matrix3x2F::Translation(static_cast<float>(pip.x + pip.width), static_cast<float>(pip.y)))
                    : (D2D1::Matrix3x2F::Translation(-cover.x, -cover.y) *
                       D2D1::Matrix3x2F::Scale(sx, sy) *
                       D2D1::Matrix3x2F::Translation(static_cast<float>(pip.x), static_cast<float>(pip.y)));
                cameraBrush->SetTransform(xform);

                const D2D1_ELLIPSE pipEllipse = D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r);
                d2dContext->FillEllipse(pipEllipse, cameraBrush.Get());

                if (pipOuterRimBrush) {
                    d2dContext->DrawEllipse(
                        D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 0.5f, r + 0.5f),
                        pipOuterRimBrush.Get(),
                        pip.borderWidth + 1.5f);
                }
                if (pipInnerRimBrush) {
                    d2dContext->DrawEllipse(
                        D2D1::Ellipse(D2D1::Point2F(cx, cy), r - pip.borderWidth * 0.5f, r - pip.borderWidth * 0.5f),
                        pipInnerRimBrush.Get(),
                        pip.borderWidth);
                }
            }
        }

        HRESULT d2dHr = d2dContext->EndDraw();
        d2dContext->SetTarget(nullptr);
        if (FAILED(d2dHr)) {
            return nullptr;
        }
        return ConvertCompositeToNv12Locked();
    }

    void CleanupResources(bool finalizeWriter, HRESULT* outFinalizeHr = nullptr) {
        capturing.store(false);
        journalStop.store(true);
        if (journalThread.joinable()) {
            journalThread.join();
        }
        eventCapture.Stop();

        if (framePool && hasFrameToken) {
            try { framePool.FrameArrived(frameArrivedToken); } catch (...) {}
            hasFrameToken = false;
        }
        if (captureItem && hasClosedToken) {
            try { captureItem.Closed(itemClosedToken); } catch (...) {}
            hasClosedToken = false;
        }
        if (captureSession) {
            try { captureSession.Close(); } catch (...) {}
            captureSession = nullptr;
        }
        if (framePool) {
            try { framePool.Close(); } catch (...) {}
            framePool = nullptr;
        }
        captureItem = nullptr;
        winrtDevice = nullptr;

        audioMixer.Stop();
        systemWav.Finalize();
        micWav.Finalize();
        if (projectRecording) {
            const std::string wavPaths[2] = {systemWavStagingPath, micWavStagingPath};
            for (const std::string& wavPath : wavPaths) {
                if (wavPath.empty()) continue;
                std::error_code wEc;
                if (!std::filesystem::is_regular_file(PathFromUtf8(wavPath), wEc) || wEc) continue;
                ErrorInfo repErr = RepairWavFile(wavPath);
                if (!repErr.Ok()) {
                    EmitWarning("WAV 音轨封口修补失败（" +
                        PathToUtf8(PathFromUtf8(wavPath).filename()) + "）：" + repErr.message);
                }
            }
        }

        queueCv.notify_all();
        if (videoWriterThread.joinable()) {
            videoWriterThread.join();
        }
        if (cameraWriterThread.joinable()) {
            cameraWriterThread.join();
        }
        {
            std::lock_guard<std::mutex> lk(queueMutex);
            videoQueue.clear();
        }

        cameraCapture.Stop();

        if (sinkWriter) {
            if (finalizeWriter) {
                std::lock_guard<std::mutex> slk(sinkMutex);
                HRESULT fhr = sinkWriter->Finalize();
                if (outFinalizeHr) *outFinalizeHr = fhr;
            }
            sinkWriter.Reset();
        }
        if (cameraSinkWriter) {
            if (finalizeWriter) {
                std::lock_guard<std::mutex> slk(sinkMutex);
                cameraFinalizeHr = cameraSinkWriter->Finalize();
                cameraFinalizeCalled = true;
            }
            cameraSinkWriter.Reset();
        }

        {
            std::lock_guard<std::mutex> vlk(vpMutex);
            camVp.Reset();
            camVpEnum.Reset();
            pipInnerRimBrush.Reset();
            pipOuterRimBrush.Reset();
            pipShadowBrush.Reset();
            cameraBrush.Reset();
            cameraBitmap.Reset();
            lastScreenBitmap.Reset();
            lastScreenCopyTex.Reset();
            compositeTargetBitmap.Reset();
            compositeBgraTex.Reset();
            d2dContext.Reset();
            d2dDevice.Reset();
            d2dFactory.Reset();
            lastScreenW = 0;
            lastScreenH = 0;
            camBitmapW = 0;
            camBitmapH = 0;
            lastCompositedCamSeq = 0;
            camScratch = CameraFrameSnapshot{};
            cameraEnabled = false;
            cameraOnly = false;
        }

        nv12Pool.Clear();
        vp.Reset();
        vpEnum.Reset();
        videoContext.Reset();
        videoDevice.Reset();
        dxgiMgr.Reset();
        d3dContext.Reset();
        d3dDevice.Reset();

        if (mfStarted) {
            MFShutdown();
            mfStarted = false;
        }
        if (comInitialized) {
            CoUninitialize();
            comInitialized = false;
        }
    }

    RecordingStats BuildStatsSnapshot() const {
        RecordingStats s{};
        s.state = stateMachine.Current();
        const int64_t nowQpc = NowQpc100ns();
        s.activeDurationSec = static_cast<double>(timeline.ActiveDuration100ns(nowQpc)) / 1e7;
        s.wallDurationSec = static_cast<double>(timeline.WallDuration100ns(nowQpc)) / 1e7;

        s.framesArrived = framesArrived.load();
        s.framesEncoded = framesEncoded.load();
        s.framesDuplicated = framesDuplicated.load();
        s.framesDropped = framesDropped.load();
        s.framesSkippedPaused = framesSkippedPaused.load();
        s.writeErrors = writeErrors.load();
        s.audioChunksWritten = audioChunksWritten.load();
        s.audioFramesWritten = audioFramesWritten.load();

        const AudioMixerStats as = audioMixer.GetStats();
        s.loopbackActive = as.loopbackOk;
        s.loopbackDevice = as.loopbackDevice;
        s.loopbackStatus = as.loopbackStatus;
        s.loopbackFallbackReason = as.loopbackFallbackReason;
        s.audioSource = activeConfig.audioSource;
        s.audioTargetPid = as.loopbackIsProcessScoped ? as.loopbackTargetPid : 0;
        s.audioTargetExited = as.loopbackTargetExited;
        s.micActive = as.micOk;
        s.micDevice = as.micDevice;
        s.micStatus = as.micStatus;

        const CameraCaptureStats cs = cameraCapture.GetStats();
        const bool camInUse = activeConfig.enableCamera || activeConfig.mode == CaptureMode::Camera;
        s.cameraActive = cs.active;
        s.cameraDevice = cs.deviceName;
        s.cameraStatus = camInUse ? cs.status : "disabled";
        s.cameraFramesCaptured = cs.framesCaptured;
        s.cameraFramesDropped = cs.framesDropped;
        s.cameraFps = cs.actualFps;
        s.cameraSourceWidth = cs.width;
        s.cameraSourceHeight = cs.height;
        s.cameraTier = cs.actualTier;

        s.outputWidth = outW;
        s.outputHeight = outH;
        s.fps = activeConfig.fps;
        s.targetBitrateMbps = targetBitrateMbps;
        s.gopSize = gopSize;
        s.activeCodec = activeCodec;
        s.encoderName = encoderName;
        s.hardwareAccelerated = hardwareAccelerated;
        s.adapterIndex = adapterIndex;
        s.adapterName = adapterName;

        {
            std::lock_guard<std::mutex> dlk(diagnosticsMutex);
            const FrameIntervalSummary fi = frameIntervals.Summarize();
            s.frameIntervalSamples = fi.sampleCount;
            s.frameIntervalP50Ms = fi.p50Ms;
            s.frameIntervalP90Ms = fi.p90Ms;
            s.frameIntervalP95Ms = fi.p95Ms;
            s.frameIntervalP99Ms = fi.p99Ms;
            s.frameIntervalMaxMs = fi.maxMs;
        }
        s.projectMode = projectRecording;
        s.minimalMode = minimalRecording;
        s.keyHintsEnabled = activeConfig.recordKeysAndHints;
        const EventCaptureStats es = eventCapture.GetStats();
        s.mouseEventsWritten = es.mouseEventsWritten;
        s.keyEventsWritten = es.keyEventsWritten;
        s.keyEventsSuppressed = es.keyEventsSuppressed;
        return s;
    }
};

ScreenRecorder::ScreenRecorder() : impl_(std::make_unique<Impl>()) {}

ScreenRecorder::~ScreenRecorder() {
    const RecorderState st = impl_->stateMachine.Current();
    if (st != RecorderState::Idle) {
        Stop();
    }
}

void ScreenRecorder::SetCallbacks(RecorderCallbacks callbacks) {
    std::lock_guard<std::mutex> lk(impl_->callbackMutex);
    impl_->callbacks = std::move(callbacks);
}

ErrorInfo ScreenRecorder::Start(const RecordingConfig& config) {
    ErrorInfo validErr = ValidateRecordingConfig(config);
    if (!validErr.Ok()) {
        return validErr;
    }

    ErrorInfo transErr = impl_->stateMachine.TransitionTo(RecorderState::Starting);
    if (!transErr.Ok()) {
        return transErr;
    }
    impl_->EmitState(RecorderState::Starting);

    auto failAndRollback = [&](ErrorInfo err) -> ErrorInfo {
        impl_->CleanupResources(false);
        if (!impl_->sessionId.empty() && !impl_->recoveryDir.empty()) {
            RemoveRecoveryJournal(impl_->recoveryDir, impl_->sessionId);
        }
        if (!impl_->stagingPath.empty()) {
            std::error_code recEc;
            if (impl_->projectRecording) {
                std::filesystem::remove_all(PathFromUtf8(impl_->stagingPath), recEc);
            } else {
                std::filesystem::remove(PathFromUtf8(impl_->stagingPath), recEc);
            }
        }
        impl_->sessionId.clear();
        impl_->stagingPath.clear();
        impl_->systemWavReady = false;
        impl_->micWavReady = false;
        impl_->timeline.Reset();
        impl_->stateMachine.Reset();
        impl_->EmitState(RecorderState::Idle);
        impl_->EmitError(err);
        return err;
    };

    // Reset per-session counters and warnings
    {
        std::lock_guard<std::mutex> lk(impl_->warningsMutex);
        impl_->warnings.clear();
    }
    impl_->activeConfig = config;
    impl_->framesArrived.store(0);
    impl_->framesEncoded.store(0);
    impl_->framesDuplicated.store(0);
    impl_->framesDropped.store(0);
    impl_->framesSkippedPaused.store(0);
    impl_->writeErrors.store(0);
    impl_->audioChunksWritten.store(0);
    impl_->audioFramesWritten.store(0);
    impl_->checkedEpoch.store(false);
    impl_->useSysRelTime.store(true);
    impl_->isRegionMode = (config.mode == CaptureMode::Region);
    impl_->localCropRect = RegionRect{};
    impl_->cameraOnly = (config.mode == CaptureMode::Camera);
    impl_->cameraEnabled = config.enableCamera && !impl_->cameraOnly;
    const bool cameraOnly = impl_->cameraOnly;

    impl_->projectRecording = IsProjectRecordingMode(config);
    impl_->minimalRecording = config.minimalMode;
    impl_->journalStop.store(false);
    impl_->lastEncodedFrameTs = -1;
    {
        std::lock_guard<std::mutex> dlk(impl_->diagnosticsMutex);
        impl_->frameIntervals.Reset();
    }
    impl_->projectManifest = ProjectManifest{};
    impl_->systemWavReady = false;
    impl_->micWavReady = false;
    impl_->sessionId.clear();
    impl_->stagingPath.clear();
    impl_->screenTrackFinalPath.clear();
    impl_->screenTrackStagingPath.clear();
    impl_->systemWavStagingPath.clear();
    impl_->micWavStagingPath.clear();
    impl_->mouseEventsStagingPath.clear();
    impl_->keyEventsStagingPath.clear();
    impl_->systemTap = Impl::AudioTapState{};
    impl_->micTap = Impl::AudioTapState{};
    impl_->cameraTrackStagingPath.clear();
    impl_->cameraTrackFinalPath.clear();
    impl_->cameraSinkWriter.Reset();
    impl_->cameraVideoStreamIdx = 0;
    impl_->cameraTrackFramesEncoded.store(0);
    impl_->cameraFirstWrittenTs100ns.store(-1);
    impl_->cameraLastWrittenEndTs100ns.store(0);
    impl_->cameraFrameDur100ns = 0;
    impl_->cameraFinalizeHr = S_OK;
    impl_->cameraFinalizeCalled = false;
    impl_->cameraWriterErrorReported.store(false);
    {
        std::lock_guard<std::mutex> mlk(impl_->markersMutex);
        impl_->projectMarkers.clear();
    }

    // In v0.6 project mode the screen track stays pure screen (no PiP baked in,
    // no hardware cursor); camera frames are recorded independently to
    // tracks/camera.mp4 by a dedicated camera writer thread.

    // Initialize COM (tolerate existing STA on UI thread) & Media Foundation
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    impl_->comInitialized = SUCCEEDED(comHr);

    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        return failAndRollback(ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "MFStartup failed: " + FormatHResult(hr),
            hr));
    }
    impl_->mfStarted = true;

    if (!cameraOnly && !wgc::GraphicsCaptureSession::IsSupported()) {
        return failAndRollback(ErrorInfo::Make(
            ErrorCode::CaptureUnsupported,
            "Windows Graphics Capture is not supported on this system."));
    }

    // 1. Resolve capture target & owning monitor for same-adapter GPU affinity
    HMONITOR targetMonitor = nullptr;
    HWND targetWindow = nullptr;
    DisplayInfo targetDisplay{};

    if (cameraOnly) {
        // Camera-only mode never touches WGC or display/window targets.
    } else if (config.mode == CaptureMode::Screen) {
        auto dispRes = ResolveTargetDisplay(config.displayIndex, config.displayName);
        if (!dispRes.Ok()) {
            return failAndRollback(dispRes.error);
        }
        targetDisplay = dispRes.value;
        targetMonitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(targetDisplay.monitorHandle));
    } else if (config.mode == CaptureMode::Region) {
        auto dispRes = ResolveDisplayForRegion(config.region);
        if (!dispRes.Ok()) {
            return failAndRollback(dispRes.error);
        }
        targetDisplay = dispRes.value;
        targetMonitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(targetDisplay.monitorHandle));

        RegionRect physRegion = config.regionInLogicalDips
            ? ScaleRegionByDpi(config.region, targetDisplay.scaleFactor)
            : config.region;
        RegionRect local{
            physRegion.x - targetDisplay.left,
            physRegion.y - targetDisplay.top,
            physRegion.width,
            physRegion.height
        };
        impl_->localCropRect = ClampRegionToBounds(local, targetDisplay.width, targetDisplay.height);
        if (!impl_->localCropRect.IsValid()) {
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::InvalidArgument,
                "Specified region lies outside the target display bounds."));
        }
    } else if (config.mode == CaptureMode::Window) {
        auto winRes = ResolveTargetWindow(config.windowHandle, config.windowTitleQuery);
        if (!winRes.Ok()) {
            return failAndRollback(winRes.error);
        }
        targetWindow = reinterpret_cast<HWND>(static_cast<uintptr_t>(winRes.value.hwnd));
        targetMonitor = MonitorFromWindow(targetWindow, MONITOR_DEFAULTTONEAREST);
    }

    // 2. Select DXGI adapter (same-adapter affinity unless explicitly overridden)
    impl_->adapterIndex = (config.adapterIndexOverride >= 0)
        ? config.adapterIndexOverride
        : (cameraOnly ? 0
             : FindDxgiAdapterForMonitor(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(targetMonitor)), &impl_->adapterName));

    ComPtr<IDXGIFactory6> dxgiFactory;
    hr = CreateDXGIFactory1(IID_PPV_ARGS(&dxgiFactory));
    if (FAILED(hr)) {
        return failAndRollback(ErrorInfo::Make(
            ErrorCode::Direct3DError, "CreateDXGIFactory1 failed: " + FormatHResult(hr), hr));
    }

    ComPtr<IDXGIAdapter1> adapter;
    hr = dxgiFactory->EnumAdapters1(static_cast<UINT>(impl_->adapterIndex), &adapter);
    if (FAILED(hr)) {
        return failAndRollback(ErrorInfo::Make(
            ErrorCode::DeviceNotFound,
            "DXGI adapter index " + std::to_string(impl_->adapterIndex) + " not found: " + FormatHResult(hr),
            hr));
    }
    DXGI_ADAPTER_DESC1 adDesc{};
    adapter->GetDesc1(&adDesc);
    impl_->adapterName = WideToUtf8(adDesc.Description);

    UINT devFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL flOut{};
    const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    hr = D3D11CreateDevice(
        adapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        devFlags,
        fls,
        ARRAYSIZE(fls),
        D3D11_SDK_VERSION,
        &impl_->d3dDevice,
        &flOut,
        &impl_->d3dContext);
    if (FAILED(hr)) {
        return failAndRollback(ErrorInfo::Make(
            ErrorCode::Direct3DError, "D3D11CreateDevice failed: " + FormatHResult(hr), hr));
    }

    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(impl_->d3dDevice.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    hr = impl_->d3dDevice.As(&impl_->videoDevice);
    if (SUCCEEDED(hr)) hr = impl_->d3dContext.As(&impl_->videoContext);
    if (FAILED(hr)) {
        return failAndRollback(ErrorInfo::Make(
            ErrorCode::Direct3DError,
            "ID3D11VideoDevice/Context unavailable on selected adapter: " + FormatHResult(hr),
            hr));
    }

    // 3. Create capture source. Camera-only mode bypasses WGC entirely.
    if (cameraOnly) {
        ErrorInfo camErr = impl_->cameraCapture.Start(config.cameraDeviceId, config.cameraTier);
        if (!camErr.Ok()) {
            return failAndRollback(camErr);
        }
        CameraCaptureStats cs = impl_->cameraCapture.GetStats();
        if (cs.width < 2 || cs.height < 2) {
            for (int i = 0; i < 50 && (cs.width < 2 || cs.height < 2); ++i) {
                Sleep(20);
                cs = impl_->cameraCapture.GetStats();
            }
        }
        if (cs.width < 2 || cs.height < 2) {
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::CameraUnavailable,
                "摄像头未返回有效的画面尺寸，请检查设备是否被占用或断开。"));
        }
        if (cs.tierFallback) {
            impl_->EmitWarning(FormatCameraTierFallbackWarning(
                config.cameraTier, cs.actualTier, cs.width, cs.height, false));
        }
        const Dimensions outDims = ResolveOutputDimensions(
            cs.width, cs.height,
            config.resolutionPreset,
            config.customWidth,
            config.customHeight);
        impl_->outW = outDims.width;
        impl_->outH = outDims.height;

        if (!impl_->SetupD2DCompositorLocked()) {
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::Direct3DError, "初始化摄像头画面合成器（Direct2D）失败。"));
        }
        if (!impl_->SetupVideoProcessorLocked(impl_->outW, impl_->outH)) {
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::Direct3DError, "Failed to initialize D3D11 VideoProcessor for camera output."));
        }
    } else {
        try {
            auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            if (config.mode == CaptureMode::Window) {
                hr = interop->CreateForWindow(
                    targetWindow,
                    winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                    winrt::put_abi(impl_->captureItem));
            } else {
                hr = interop->CreateForMonitor(
                    targetMonitor,
                    winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                    winrt::put_abi(impl_->captureItem));
            }
            if (FAILED(hr) || !impl_->captureItem) {
                return failAndRollback(ErrorInfo::Make(
                    ErrorCode::CaptureUnsupported,
                    "Failed to create WGC capture item: " + FormatHResult(hr),
                    hr));
            }
        } catch (const winrt::hresult_error& ex) {
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::CaptureUnsupported,
                "WGC capture item exception: " + WideToUtf8(ex.message().c_str()),
                static_cast<int32_t>(ex.code())));
        }

        const auto srcSize = impl_->captureItem.Size();
        if (srcSize.Width < 2 || srcSize.Height < 2) {
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::RuntimeError,
                "Capture source reported empty dimensions (window may be minimized or hidden)."));
        }
        impl_->lastContentSize = srcSize;

        // Determine effective source dimensions (crop size for region mode, item size otherwise)
        uint32_t effectiveSrcW = static_cast<uint32_t>(srcSize.Width);
        uint32_t effectiveSrcH = static_cast<uint32_t>(srcSize.Height);
        if (impl_->isRegionMode) {
            impl_->localCropRect = ClampRegionToBounds(impl_->localCropRect, srcSize.Width, srcSize.Height);
            effectiveSrcW = static_cast<uint32_t>(impl_->localCropRect.width);
            effectiveSrcH = static_cast<uint32_t>(impl_->localCropRect.height);
        }

        const Dimensions outDims = ResolveOutputDimensions(
            effectiveSrcW, effectiveSrcH,
            config.resolutionPreset,
            config.customWidth,
            config.customHeight);
        impl_->outW = outDims.width;
        impl_->outH = outDims.height;

        bool cameraReady = impl_->cameraEnabled;
        if (cameraReady) {
            ErrorInfo camErr = impl_->cameraCapture.Start(config.cameraDeviceId, config.cameraTier);
            if (!camErr.Ok()) {
                if (impl_->projectRecording) {
                    impl_->EmitWarning("摄像头轨初始化失败，将仅录制屏幕轨：" + camErr.message);
                    impl_->cameraEnabled = false;
                    cameraReady = false;
                } else {
                    return failAndRollback(camErr);
                }
            } else {
                const CameraCaptureStats cs = impl_->cameraCapture.GetStats();
                if (cs.tierFallback) {
                    impl_->EmitWarning(FormatCameraTierFallbackWarning(
                        config.cameraTier, cs.actualTier, cs.width, cs.height, true));
                }
            }
        }
        if (impl_->projectRecording) {
            // Pure screen track: normal fit/letterbox conversion, no PiP compositing.
            if (!impl_->SetupVideoProcessorLocked(static_cast<uint32_t>(srcSize.Width), static_cast<uint32_t>(srcSize.Height))) {
                return failAndRollback(ErrorInfo::Make(
                    ErrorCode::Direct3DError, "Failed to initialize D3D11 VideoProcessor."));
            }
            if (cameraReady && !impl_->SetupCameraTrackPipelineLocked()) {
                impl_->EmitWarning("摄像头轨渲染管线初始化失败，将仅录制屏幕轨。");
                impl_->cameraEnabled = false;
                cameraReady = false;
                impl_->cameraCapture.Stop();
            }
        } else if (cameraReady) {
            if (!impl_->SetupD2DCompositorLocked()) {
                return failAndRollback(ErrorInfo::Make(
                    ErrorCode::Direct3DError, "初始化摄像头画中画合成器（Direct2D）失败。"));
            }
            if (!impl_->SetupVideoProcessorLocked(impl_->outW, impl_->outH)) {
                return failAndRollback(ErrorInfo::Make(
                    ErrorCode::Direct3DError, "Failed to initialize D3D11 VideoProcessor for PiP output."));
            }
        } else {
            if (!impl_->SetupVideoProcessorLocked(static_cast<uint32_t>(srcSize.Width), static_cast<uint32_t>(srcSize.Height))) {
                return failAndRollback(ErrorInfo::Make(
                    ErrorCode::Direct3DError, "Failed to initialize D3D11 VideoProcessor."));
            }
        }
    }

    // 4. Resolve final output path, staging path, project layout & recovery journal
    impl_->resolvedOutputPath = impl_->projectRecording
        ? ResolveProjectOutputPath(config.outputPath, "")
        : ResolveOutputFilePath(config.outputPath, "");
    const std::filesystem::path outFsPath = PathFromUtf8(impl_->resolvedOutputPath);
    std::error_code fsEc;
    if (outFsPath.has_parent_path()) {
        std::filesystem::create_directories(outFsPath.parent_path(), fsEc);
        if (fsEc) {
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::IoError,
                "Failed to create output directory: " + PathToUtf8(outFsPath.parent_path())));
        }
    }

    impl_->recoveryDir = GetRecoveryDirUtf8();
    {
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &now);
        char sid[96];
        std::snprintf(
            sid,
            sizeof(sid),
            "%04d%02d%02d_%02d%02d%02d_%lu_%llu",
            tm.tm_year + 1900,
            tm.tm_mon + 1,
            tm.tm_mday,
            tm.tm_hour,
            tm.tm_min,
            tm.tm_sec,
            static_cast<unsigned long>(GetCurrentProcessId()),
            static_cast<unsigned long long>(GetTickCount64()));
        impl_->sessionId = sid;
    }
    impl_->stagingPath = impl_->resolvedOutputPath + ".partial";
    const std::filesystem::path stagingFs = PathFromUtf8(impl_->stagingPath);
    if (impl_->projectRecording) {
        std::filesystem::remove_all(stagingFs, fsEc);
        ErrorInfo layoutErr = CreateProjectLayout(impl_->stagingPath);
        if (!layoutErr.Ok()) {
            return failAndRollback(layoutErr);
        }
        const std::filesystem::path tracksDir = stagingFs / L"tracks";
        const std::filesystem::path eventsDir = stagingFs / L"events";
        impl_->screenTrackStagingPath = PathToUtf8(tracksDir / L"screen.mp4");
        impl_->screenTrackFinalPath = PathToUtf8(outFsPath / L"tracks" / L"screen.mp4");
        impl_->systemWavStagingPath = PathToUtf8(tracksDir / L"system_audio.wav");
        impl_->micWavStagingPath = PathToUtf8(tracksDir / L"microphone.wav");
        impl_->mouseEventsStagingPath = PathToUtf8(eventsDir / L"mouse.jsonl");
        impl_->keyEventsStagingPath = PathToUtf8(eventsDir / L"keys.jsonl");
    } else {
        std::filesystem::remove(stagingFs, fsEc);
    }
    const std::string& writerOutputPath = impl_->projectRecording
        ? impl_->screenTrackStagingPath
        : impl_->stagingPath;
    const std::filesystem::path writerFsPath = PathFromUtf8(writerOutputPath);
    if (writerFsPath.has_parent_path()) {
        std::filesystem::create_directories(writerFsPath.parent_path(), fsEc);
        if (fsEc) {
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::IoError,
                "Failed to create staging directory: " + PathToUtf8(writerFsPath.parent_path())));
        }
    }

    // Open independent project WAV tracks before starting WASAPI taps.
    if (impl_->projectRecording) {
        if (config.enableSystemAudio) {
            ErrorInfo wErr = impl_->systemWav.Open(impl_->systemWavStagingPath);
            if (wErr.Ok()) {
                impl_->systemWavReady = true;
            } else {
                impl_->EmitWarning("系统音频轨初始化失败：" + wErr.message);
            }
        }
        if (config.enableMicrophone) {
            ErrorInfo wErr = impl_->micWav.Open(impl_->micWavStagingPath);
            if (wErr.Ok()) {
                impl_->micWavReady = true;
            } else {
                impl_->EmitWarning("麦克风轨初始化失败：" + wErr.message);
            }
        }
        // Ensure event track files exist even if no events are observed.
        if (config.recordMouseEvents) {
            std::ofstream mf(PathFromUtf8(impl_->mouseEventsStagingPath), std::ios::binary | std::ios::trunc);
        }
        if (config.recordKeysAndHints) {
            std::ofstream kf(PathFromUtf8(impl_->keyEventsStagingPath), std::ios::binary | std::ios::trunc);
        }
    }

    // 5. Setup MF DXGI Device Manager & SinkWriter with HEVC D3D11_AWARE policy
    UINT resetToken = 0;
    hr = MFCreateDXGIDeviceManager(&resetToken, &impl_->dxgiMgr);
    if (SUCCEEDED(hr)) {
        hr = impl_->dxgiMgr->ResetDevice(impl_->d3dDevice.Get(), resetToken);
    }
    if (FAILED(hr)) {
        return failAndRollback(ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "MFCreateDXGIDeviceManager failed: " + FormatHResult(hr),
            hr));
    }

    const bool wantAudio = config.enableSystemAudio || config.enableMicrophone;
    // Project screen track is pure video-only; system/mic audio live in separate WAV tracks.
    const bool wantAudioInSink = wantAudio && !impl_->projectRecording;
    impl_->activeCodec = config.codec;
    impl_->gopSize = ComputeGopSize(config.fps, config.quality);
    impl_->targetBitrateMbps = ComputeTargetBitrateMbps(
        impl_->outW, impl_->outH, config.fps, config.quality, impl_->activeCodec, config.bitrateMbpsOverride, config.compactHevc);

    SinkWriterBundle swBundle;
    ErrorInfo swErr = CreateSinkWriterPipeline(
        writerFsPath.wstring(),
        impl_->dxgiMgr.Get(),
        impl_->outW,
        impl_->outH,
        config.fps,
        impl_->activeCodec,
        impl_->targetBitrateMbps,
        impl_->gopSize,
        wantAudioInSink,
        true,
        swBundle);

    if (!swErr.Ok() && impl_->activeCodec == VideoCodec::Hevc && config.allowHevcFallbackToH264) {
        impl_->EmitWarning("HEVC encoder init failed; falling back to H.264: " + swErr.message);
        impl_->activeCodec = VideoCodec::H264;
        impl_->targetBitrateMbps = ComputeTargetBitrateMbps(
            impl_->outW, impl_->outH, config.fps, config.quality, impl_->activeCodec, config.bitrateMbpsOverride, config.compactHevc);
        swErr = CreateSinkWriterPipeline(
            writerFsPath.wstring(),
            impl_->dxgiMgr.Get(),
            impl_->outW,
            impl_->outH,
            config.fps,
            impl_->activeCodec,
            impl_->targetBitrateMbps,
            impl_->gopSize,
            wantAudioInSink,
            true,
            swBundle);
    }
    if (!swErr.Ok()) {
        return failAndRollback(swErr);
    }

    // Enforce HEVC hardware D3D11_AWARE policy
    if (impl_->activeCodec == VideoCodec::Hevc && !swBundle.d3d11Aware) {
        if (config.allowHevcFallbackToH264) {
            impl_->EmitWarning(
                "HEVC hardware D3D11-aware encoder unavailable on adapter '" + impl_->adapterName +
                "'; falling back to H.264.");
            swBundle.sinkWriter.Reset();
            impl_->activeCodec = VideoCodec::H264;
            impl_->targetBitrateMbps = ComputeTargetBitrateMbps(
                impl_->outW, impl_->outH, config.fps, config.quality, impl_->activeCodec, config.bitrateMbpsOverride, config.compactHevc);
            swErr = CreateSinkWriterPipeline(
                writerFsPath.wstring(),
                impl_->dxgiMgr.Get(),
                impl_->outW,
                impl_->outH,
                config.fps,
                impl_->activeCodec,
                impl_->targetBitrateMbps,
                impl_->gopSize,
                wantAudioInSink,
                true,
                swBundle);
            if (!swErr.Ok()) {
                return failAndRollback(swErr);
            }
        } else {
            swBundle.sinkWriter.Reset();
            std::filesystem::remove(writerFsPath, fsEc);
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::EncoderUnavailable,
                "HEVC hardware D3D11-aware encoder is not available on GPU '" + impl_->adapterName +
                "'. Use H.264 or enable allowHevcFallbackToH264."));
        }
    }

    impl_->sinkWriter = std::move(swBundle.sinkWriter);
    impl_->videoStreamIdx = swBundle.videoStreamIdx;
    impl_->audioStreamIdx = swBundle.audioStreamIdx;
    impl_->hasAudioStream = swBundle.hasAudioStream;
    impl_->encoderName = swBundle.encoderName;
    impl_->hardwareAccelerated = swBundle.d3d11Aware;

    if (!impl_->hardwareAccelerated) {
        impl_->EmitWarning("Hardware D3D11-aware video encoder was not engaged; encoding may use higher CPU.");
    }

    hr = impl_->sinkWriter->BeginWriting();
    if (FAILED(hr)) {
        return failAndRollback(ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "IMFSinkWriter::BeginWriting failed: " + FormatHResult(hr),
            hr));
    }

    // 5a. Project mode independent camera track: second fragmented SinkWriter.
    // Any failure here degrades gracefully to screen-only recording with a warning.
    if (impl_->projectRecording && impl_->cameraEnabled) {
        impl_->cameraTrackStagingPath = PathToUtf8(stagingFs / L"tracks" / L"camera.mp4");
        impl_->cameraTrackFinalPath = PathToUtf8(outFsPath / L"tracks" / L"camera.mp4");
        const std::filesystem::path camStagingFs = PathFromUtf8(impl_->cameraTrackStagingPath);
        if (camStagingFs.has_parent_path()) {
            std::filesystem::create_directories(camStagingFs.parent_path(), fsEc);
        }
        SinkWriterBundle camBundle;
        ErrorInfo camSwErr = CreateSinkWriterPipeline(
            camStagingFs.wstring(),
            impl_->dxgiMgr.Get(),
            impl_->outW,
            impl_->outH,
            config.fps,
            impl_->activeCodec,
            impl_->targetBitrateMbps,
            impl_->gopSize,
            false,
            true,
            camBundle);
        if (camSwErr.Ok() && impl_->activeCodec == VideoCodec::Hevc && !camBundle.d3d11Aware) {
            camBundle.sinkWriter.Reset();
            camSwErr = ErrorInfo::Make(
                ErrorCode::EncoderUnavailable,
                "HEVC hardware D3D11-aware encoder unavailable for camera track.");
        }
        if (camSwErr.Ok()) {
            HRESULT camBeginHr = camBundle.sinkWriter->BeginWriting();
            if (FAILED(camBeginHr)) {
                camSwErr = ErrorInfo::Make(
                    ErrorCode::MediaFoundationError,
                    "Camera track IMFSinkWriter::BeginWriting failed: " + FormatHResult(camBeginHr),
                    camBeginHr);
                camBundle.sinkWriter.Reset();
            }
        }
        if (!camSwErr.Ok()) {
            impl_->EmitWarning("独立摄像头轨初始化失败，将仅录制屏幕轨：" + camSwErr.message);
            impl_->cameraEnabled = false;
            impl_->cameraTrackStagingPath.clear();
            impl_->cameraTrackFinalPath.clear();
            impl_->cameraCapture.Stop();
            std::error_code rmCamEc;
            std::filesystem::remove(camStagingFs, rmCamEc);
        } else {
            impl_->cameraSinkWriter = std::move(camBundle.sinkWriter);
            impl_->cameraVideoStreamIdx = camBundle.videoStreamIdx;
        }
    }

    // 5b. Project manifest + initial recovery journal (before capture starts)
    if (impl_->projectRecording) {
        ProjectManifest& m = impl_->projectManifest;
        m = ProjectManifest{};
        m.schemaVersion = kCurrentProjectSchemaVersion;
        m.projectId = impl_->sessionId;
        m.name = PathToUtf8(outFsPath.stem());
        m.createdAtUtc = UtcNowIso8601();
        m.createdAtUnixSec = NowUnixSec();
        m.durationSec = 0.0;
        m.width = impl_->outW;
        m.height = impl_->outH;
        m.fps = config.fps;
        m.videoCodec = ToString(impl_->activeCodec);
        m.recovered = false;
        m.minimalMode = false;
        m.keyHintsEnabled = config.recordKeysAndHints;
        m.recordKeysAndHints = config.recordKeysAndHints;
        m.mouseTrackEnabled = config.recordMouseEvents;
        m.sourceClientVersion = "0.7.0";
        // New v0.7 recordings always persist their compositor block (starting from
        // the CompositorSettings{} defaults). Manifest serialization is conditional
        // on this flag, so it must be set explicitly for freshly created projects.
        m.hasCompositorSettings = true;

        ProjectTrack screen{};
        screen.id = "screen";
        screen.type = ProjectTrackType::Screen;
        screen.path = "tracks/screen.mp4";
        screen.codec = ToString(impl_->activeCodec);
        screen.width = impl_->outW;
        screen.height = impl_->outH;
        screen.fps = static_cast<double>(config.fps);
        screen.cursorMode = "none";
        if (config.mode == CaptureMode::Screen) {
            screen.captureOriginX = targetDisplay.left;
            screen.captureOriginY = targetDisplay.top;
            screen.captureWidth = static_cast<uint32_t>(std::max(0, targetDisplay.width));
            screen.captureHeight = static_cast<uint32_t>(std::max(0, targetDisplay.height));
            screen.hasCaptureMetadata = (screen.captureWidth > 0 && screen.captureHeight > 0);
        } else if (config.mode == CaptureMode::Region) {
            screen.captureOriginX = targetDisplay.left + impl_->localCropRect.x;
            screen.captureOriginY = targetDisplay.top + impl_->localCropRect.y;
            screen.captureWidth = static_cast<uint32_t>(std::max(0, impl_->localCropRect.width));
            screen.captureHeight = static_cast<uint32_t>(std::max(0, impl_->localCropRect.height));
            screen.hasCaptureMetadata = (screen.captureWidth > 0 && screen.captureHeight > 0);
        } else if (config.mode == CaptureMode::Window && targetWindow) {
            RECT rc{};
            if (FAILED(DwmGetWindowAttribute(targetWindow, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
                GetWindowRect(targetWindow, &rc);
            }
            screen.captureOriginX = rc.left;
            screen.captureOriginY = rc.top;
            screen.captureWidth = static_cast<uint32_t>(std::max<LONG>(0, rc.right - rc.left));
            screen.captureHeight = static_cast<uint32_t>(std::max<LONG>(0, rc.bottom - rc.top));
            screen.hasCaptureMetadata = (screen.captureWidth > 0 && screen.captureHeight > 0);
        }
        screen.enabled = true;
        m.tracks.push_back(screen);

        auto addAudioTrack = [&](const char* id, ProjectTrackType type, const std::string& relPath, const char* codec) {
            ProjectTrack t{};
            t.id = id;
            t.type = type;
            t.path = relPath;
            t.codec = codec;
            t.sampleRate = AudioCaptureMixer::kOutSampleRate;
            t.channels = AudioCaptureMixer::kOutChannels;
            t.sourceTimeScale = 1.0;
            t.offset100ns = 0;
            t.enabled = true;
            m.tracks.push_back(t);
        };
        if (impl_->systemWavReady) {
            addAudioTrack("system_audio", ProjectTrackType::SystemAudio, "tracks/system_audio.wav", "pcm_s16le");
        }
        if (impl_->micWavReady) {
            addAudioTrack("microphone", ProjectTrackType::Microphone, "tracks/microphone.wav", "pcm_s16le");
        }
        if (impl_->cameraSinkWriter) {
            ProjectTrack cam{};
            cam.id = "camera";
            cam.type = ProjectTrackType::Camera;
            cam.path = "tracks/camera.mp4";
            cam.codec = ToString(impl_->activeCodec);
            cam.width = impl_->outW;
            cam.height = impl_->outH;
            cam.fps = static_cast<double>(config.fps);
            cam.sourceTimeScale = 1.0;
            cam.offset100ns = 0;
            switch (config.cameraPosition) {
                case CameraPosition::BottomLeft: cam.pipPosition = "bottom_left"; break;
                case CameraPosition::TopRight: cam.pipPosition = "top_right"; break;
                case CameraPosition::TopLeft: cam.pipPosition = "top_left"; break;
                default: cam.pipPosition = "bottom_right"; break;
            }
            cam.pipSize = ToString(config.cameraSize);
            cam.pipMirror = config.cameraMirror;
            cam.enabled = true;
            m.tracks.push_back(cam);
        }
        if (config.recordMouseEvents) {
            ProjectTrack t{};
            t.id = "mouse_events";
            t.type = ProjectTrackType::MouseEvents;
            t.path = "events/mouse.jsonl";
            t.codec = "jsonl";
            t.enabled = true;
            m.tracks.push_back(t);
        }
        if (config.recordKeysAndHints) {
            ProjectTrack t{};
            t.id = "key_events";
            t.type = ProjectTrackType::KeyEvents;
            t.path = "events/keys.jsonl";
            t.codec = "jsonl";
            t.enabled = true;
            m.tracks.push_back(t);
        }
        ErrorInfo manifestErr = SaveProjectManifest(impl_->stagingPath, m, true);
        if (!manifestErr.Ok()) {
            return failAndRollback(manifestErr);
        }
    }

    {
        const int64_t nowSec = NowUnixSec();
        std::lock_guard<std::mutex> jlk(impl_->journalMutex);
        impl_->journal = RecoveryJournal{};
        impl_->journal.schemaVersion = 1;
        impl_->journal.sessionId = impl_->sessionId;
        impl_->journal.state = RecoveryJournalState::Recording;
        impl_->journal.projectMode = impl_->projectRecording;
        impl_->journal.minimalMode = impl_->minimalRecording;
        impl_->journal.outputPath = impl_->resolvedOutputPath;
        impl_->journal.stagingPath = impl_->stagingPath;
        impl_->journal.startedUnixSec = nowSec;
        impl_->journal.updatedUnixSec = nowSec;
        impl_->journal.heartbeatUnixSec = nowSec;
        impl_->journal.width = impl_->outW;
        impl_->journal.height = impl_->outH;
        impl_->journal.fps = config.fps;
        impl_->journal.codec = ToString(impl_->activeCodec);
    }
    impl_->RefreshJournalSnapshot();
    impl_->WriteJournalSnapshot();

    // 6. Setup WGC Direct3D11CaptureFramePool & Session (screen/window/region modes only)
    if (!cameraOnly) {
        ComPtr<IDXGIDevice> dxgiDevice;
        impl_->d3dDevice.As(&dxgiDevice);
        winrt::com_ptr<IInspectable> inspectableDevice;
        hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), inspectableDevice.put());
        if (FAILED(hr)) {
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::Direct3DError,
                "CreateDirect3D11DeviceFromDXGIDevice failed: " + FormatHResult(hr),
                hr));
        }
        impl_->winrtDevice = inspectableDevice.as<wgd3d::IDirect3DDevice>();

        const auto srcSize = impl_->captureItem.Size();
        try {
            impl_->framePool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
                impl_->winrtDevice,
                wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                2,
                srcSize);
            impl_->captureSession = impl_->framePool.CreateCaptureSession(impl_->captureItem);

            try {
                // Project mode: pure screen track, disable WGC hardware cursor to avoid ghosting.
                impl_->captureSession.IsCursorCaptureEnabled(
                    impl_->projectRecording ? false : config.captureCursor);
            } catch (...) {
                impl_->EmitWarning("Unable to configure WGC cursor capture property on this Windows build.");
            }

            if (config.disableCaptureBorder) {
                try {
                    if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                            L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired")) {
                        impl_->captureSession.IsBorderRequired(false);
                    }
                } catch (...) {
                    // Optional on older builds or restricted sessions
                }
            }
        } catch (const winrt::hresult_error& ex) {
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::CaptureUnsupported,
                "Failed to initialize WGC capture session: " + WideToUtf8(ex.message().c_str()),
                static_cast<int32_t>(ex.code())));
        }
    }

    impl_->nv12Pool.Initialize(impl_->d3dDevice.Get(), impl_->outW, impl_->outH);

    // 7. Start timeline, video writer thread, WGC callbacks, and WASAPI audio mixer
    const int64_t frameDur100ns = 10'000'000LL / static_cast<int64_t>(config.fps);
    impl_->cameraFrameDur100ns = frameDur100ns;
    impl_->timeline.Start(NowQpc100ns(), config.audioOffsetMs);
    if (impl_->projectRecording) {
        EventCaptureConfig ecfg{};
        ecfg.eventsDirUtf8 = PathToUtf8(stagingFs / L"events");
        ecfg.timeline = &impl_->timeline;
        ecfg.captureMouse = config.recordMouseEvents;
        ecfg.captureKeys = config.recordKeysAndHints;
        ErrorInfo evErr = impl_->eventCapture.Start(ecfg);
        if (!evErr.Ok()) {
            impl_->EmitWarning("输入事件轨初始化失败：" + evErr.message);
        }
    }
    impl_->journalStop.store(false);
    impl_->RefreshJournalSnapshot();
    impl_->WriteJournalSnapshot();
    impl_->journalThread = std::thread([self = impl_.get()]() { self->JournalLoop(); });
    impl_->capturing.store(true);

    Impl* self = impl_.get();
    impl_->videoWriterThread = std::thread([self, frameDur100ns, cameraOnly]() {
        HRESULT tCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool tComInit = SUCCEEDED(tCom);

        ComPtr<ID3D11Texture2D> lastTex;
        int64_t lastEmittedTs = -1;
        const int64_t idleThreshold100ns = frameDur100ns + (frameDur100ns / 2);
        const auto waitInterval = std::chrono::microseconds(std::max<int64_t>(2000, frameDur100ns / 20));

        auto submitTexture = [&](ID3D11Texture2D* tex, int64_t ts100ns, bool isDup) {
            if (ts100ns < 0) ts100ns = 0;
            if (lastEmittedTs >= 0 && ts100ns <= lastEmittedTs) {
                ts100ns = lastEmittedTs + 10'000LL;
            }
            ComPtr<IMFMediaBuffer> buf;
            HRESULT whr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), tex, 0, FALSE, &buf);
            if (SUCCEEDED(whr)) {
                ComPtr<IMF2DBuffer> buf2d;
                if (SUCCEEDED(buf.As(&buf2d))) {
                    DWORD len = 0;
                    if (SUCCEEDED(buf2d->GetContiguousLength(&len))) {
                        buf->SetCurrentLength(len);
                    }
                }
                ComPtr<IMFSample> sample;
                MFCreateSample(&sample);
                sample->AddBuffer(buf.Get());
                sample->SetSampleTime(ts100ns);
                sample->SetSampleDuration(frameDur100ns);

                std::lock_guard<std::mutex> slk(self->sinkMutex);
                if (self->sinkWriter) {
                    whr = self->sinkWriter->WriteSample(self->videoStreamIdx, sample.Get());
                } else {
                    whr = E_ABORT;
                }
            }
            if (SUCCEEDED(whr)) {
                if (self->lastEncodedFrameTs >= 0 && ts100ns > self->lastEncodedFrameTs) {
                    const double intervalMs =
                        static_cast<double>(ts100ns - self->lastEncodedFrameTs) / 10000.0;
                    std::lock_guard<std::mutex> dlk(self->diagnosticsMutex);
                    self->frameIntervals.AddIntervalMs(intervalMs);
                }
                self->lastEncodedFrameTs = ts100ns;
                lastEmittedTs = ts100ns;
                self->framesEncoded.fetch_add(1);
                if (isDup) {
                    self->framesDuplicated.fetch_add(1);
                }
            } else {
                const uint64_t errs = self->writeErrors.fetch_add(1) + 1;
                if (errs == 1) {
                    self->EmitError(ErrorInfo::Make(
                        ErrorCode::MediaFoundationError,
                        "Video WriteSample failed: " + FormatHResult(whr),
                        whr));
                }
            }
        };

        if (cameraOnly) {
            // Camera-only CFR producer: renders the latest camera frame (mirrored) directly to
            // NV12 on the timeline cadence, with no WGC involvement.
            ComPtr<ID3D11Texture2D> lastCamTex;
            const int64_t maxLag100ns = frameDur100ns * 4;
            while (self->capturing.load()) {
                if (self->timeline.IsPaused()) {
                    self->framesSkippedPaused.fetch_add(1);
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    continue;
                }
                const int64_t activeNow = self->timeline.ActiveDuration100ns(NowQpc100ns());
                int64_t targetTs = (lastEmittedTs < 0) ? 0 : lastEmittedTs + frameDur100ns;
                if (activeNow < targetTs) {
                    const int64_t waitUs = std::clamp<int64_t>((targetTs - activeNow) / 10, 500, 15000);
                    std::this_thread::sleep_for(std::chrono::microseconds(waitUs));
                    continue;
                }
                if (lastEmittedTs >= 0 && activeNow - targetTs > maxLag100ns) {
                    targetTs = activeNow - frameDur100ns;
                    if (targetTs <= lastEmittedTs) {
                        targetTs = lastEmittedTs + 10'000LL;
                    }
                }

                bool newFrame = false;
                if (!lastCamTex ||
                    self->cameraCapture.LatestFrameSeq() > self->lastCompositedCamSeq) {
                    ComPtr<ID3D11Texture2D> nv12Tex;
                    {
                        std::lock_guard<std::mutex> vlk(self->vpMutex);
                        nv12Tex = self->RenderCameraOnlyToNv12Locked();
                        newFrame = true;
                    }
                    if (nv12Tex) {
                        lastCamTex = nv12Tex;
                    }
                }
                if (lastCamTex) {
                    self->framesArrived.fetch_add(1);
                    submitTexture(lastCamTex.Get(), targetTs, !newFrame);
                } else {
                    // Camera has not delivered its first frame yet; retry shortly.
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            }
            lastCamTex.Reset();
            if (tComInit) CoUninitialize();
            return;
        }

        while (true) {
            QueuedVideoFrame qf;
            bool hasFresh = false;
            {
                std::unique_lock<std::mutex> lk(self->queueMutex);
                self->queueCv.wait_for(lk, waitInterval, [&]() {
                    return !self->videoQueue.empty() || !self->capturing.load();
                });
                if (!self->videoQueue.empty()) {
                    qf = std::move(self->videoQueue.front());
                    self->videoQueue.pop_front();
                    hasFresh = true;
                } else if (!self->capturing.load()) {
                    break;
                }
            }

            if (hasFresh) {
                lastTex = qf.nv12Tex;
                submitTexture(qf.nv12Tex.Get(), qf.timestamp100ns, false);
                continue;
            }

            // Static-screen CFR keepalive: when WGC emits no dirty frames on an idle screen,
            // refresh PiP if a newer camera frame arrived, otherwise repeat last NV12 surface.
            if (lastTex && self->capturing.load() && !self->timeline.IsPaused() && lastEmittedTs >= 0) {
                const int64_t activeNow = self->timeline.ActiveDuration100ns(NowQpc100ns());
                const bool hasNewCameraFrame = self->cameraEnabled && !self->projectRecording &&
                    (self->cameraCapture.LatestFrameSeq() > self->lastCompositedCamSeq);

                if (hasNewCameraFrame && (activeNow - lastEmittedTs >= frameDur100ns)) {
                    ComPtr<ID3D11Texture2D> refreshedNv12;
                    {
                        std::lock_guard<std::mutex> vlk(self->vpMutex);
                        refreshedNv12 = self->RenderCompositeToNv12Locked();
                    }
                    if (refreshedNv12) {
                        lastTex = refreshedNv12;
                        const int64_t nextTs = lastEmittedTs + frameDur100ns;
                        submitTexture(lastTex.Get(), nextTs <= activeNow ? nextTs : activeNow, false);
                        continue;
                    }
                }

                if (activeNow - lastEmittedTs >= idleThreshold100ns) {
                    const int64_t nextTs = lastEmittedTs + frameDur100ns;
                    if (nextTs <= activeNow) {
                        submitTexture(lastTex.Get(), nextTs, true);
                    }
                }
            }
        }
        lastTex.Reset();
        if (tComInit) CoUninitialize();
    });

    if (impl_->projectRecording && impl_->cameraSinkWriter) {
        impl_->cameraWriterThread = std::thread([self, frameDur100ns]() {
            HRESULT tCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const bool tComInit = SUCCEEDED(tCom);
            ComPtr<ID3D11Texture2D> lastCamTex;
            const int64_t maxLag100ns = frameDur100ns * 4;
            int64_t lastCamTs = -1;
            auto submitCameraTexture = [&](ID3D11Texture2D* tex, int64_t ts100ns) {
                if (!tex) return;
                if (ts100ns < 0) ts100ns = 0;
                if (lastCamTs >= 0 && ts100ns <= lastCamTs) ts100ns = lastCamTs + 10'000LL;
                ComPtr<IMFMediaBuffer> buf;
                HRESULT whr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), tex, 0, FALSE, &buf);
                if (SUCCEEDED(whr)) {
                    ComPtr<IMF2DBuffer> buf2d;
                    if (SUCCEEDED(buf.As(&buf2d))) {
                        DWORD len = 0;
                        if (SUCCEEDED(buf2d->GetContiguousLength(&len))) {
                            buf->SetCurrentLength(len);
                        }
                    }
                    ComPtr<IMFSample> sample;
                    MFCreateSample(&sample);
                    sample->AddBuffer(buf.Get());
                    sample->SetSampleTime(ts100ns);
                    sample->SetSampleDuration(frameDur100ns);
                    std::lock_guard<std::mutex> slk(self->sinkMutex);
                    if (self->cameraSinkWriter) {
                        whr = self->cameraSinkWriter->WriteSample(self->cameraVideoStreamIdx, sample.Get());
                    } else {
                        whr = E_ABORT;
                    }
                }
                if (SUCCEEDED(whr)) {
                    lastCamTs = ts100ns;
                    self->cameraTrackFramesEncoded.fetch_add(1);
                    if (self->cameraFirstWrittenTs100ns.load(std::memory_order_relaxed) < 0) {
                        self->cameraFirstWrittenTs100ns.store(ts100ns, std::memory_order_relaxed);
                    }
                    self->cameraLastWrittenEndTs100ns.store(
                        ts100ns + frameDur100ns, std::memory_order_relaxed);
                } else if (!self->cameraWriterErrorReported.exchange(true)) {
                    self->EmitWarning("摄像头轨写入失败，后续不再写入摄像头轨帧：" + FormatHResult(whr));
                }
            };
            while (self->capturing.load()) {
                if (self->timeline.IsPaused()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    continue;
                }
                const int64_t activeNow = self->timeline.ActiveDuration100ns(NowQpc100ns());
                int64_t targetTs = (lastCamTs < 0) ? 0 : lastCamTs + frameDur100ns;
                if (activeNow < targetTs) {
                    const int64_t waitUs = std::clamp<int64_t>((targetTs - activeNow) / 10, 500, 15000);
                    std::this_thread::sleep_for(std::chrono::microseconds(waitUs));
                    continue;
                }
                if (lastCamTs >= 0 && activeNow - targetTs > maxLag100ns) {
                    targetTs = activeNow - frameDur100ns;
                    if (targetTs <= lastCamTs) {
                        targetTs = lastCamTs + 10'000LL;
                    }
                }
                if (!lastCamTex ||
                    self->cameraCapture.LatestFrameSeq() > self->lastCompositedCamSeq) {
                    ComPtr<ID3D11Texture2D> nv12Tex;
                    {
                        std::lock_guard<std::mutex> vlk(self->vpMutex);
                        nv12Tex = self->RenderCameraTrackToNv12Locked();
                    }
                    if (nv12Tex) {
                        lastCamTex = nv12Tex;
                    }
                }
                if (lastCamTex) {
                    submitCameraTexture(lastCamTex.Get(), targetTs);
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            }
            lastCamTex.Reset();
            if (tComInit) CoUninitialize();
        });
    }

    if (!cameraOnly) {
    impl_->itemClosedToken = impl_->captureItem.Closed([self](wgc::GraphicsCaptureItem const&, winrt::Windows::Foundation::IInspectable const&) {
        self->EmitWarning("Capture target closed while recording.");
        self->EmitSourceClosed("Capture target closed.");
    });
    impl_->hasClosedToken = true;

    impl_->frameArrivedToken = impl_->framePool.FrameArrived([self](wgc::Direct3D11CaptureFramePool const& sender, winrt::Windows::Foundation::IInspectable const&) {
        auto frame = sender.TryGetNextFrame();
        if (!frame) return;
        if (!self->capturing.load()) {
            frame.Close();
            return;
        }

        self->framesArrived.fetch_add(1);

        if (self->timeline.IsPaused()) {
            self->framesSkippedPaused.fetch_add(1);
            frame.Close();
            return;
        }

        const int64_t nowQpc = NowQpc100ns();
        const int64_t sysRel = frame.SystemRelativeTime().count();
        if (!self->checkedEpoch.exchange(true)) {
            if (std::llabs(sysRel - nowQpc) > 10'000'000LL) {
                self->useSysRelTime.store(false);
            }
        }
        const int64_t sampleQpc = self->useSysRelTime.load() ? sysRel : nowQpc;
        const int64_t ts100ns = self->timeline.MapVideoTimestamp100ns(sampleQpc);
        if (ts100ns < 0) {
            self->framesSkippedPaused.fetch_add(1);
            frame.Close();
            return;
        }

        const auto contentSize = frame.ContentSize();
        auto access = frame.Surface().as<IDirect3DDxgiInterfaceAccess>();
        ComPtr<ID3D11Texture2D> srcTex;
        if (FAILED(access->GetInterface(IID_PPV_ARGS(&srcTex))) || !srcTex) {
            frame.Close();
            return;
        }

        ComPtr<ID3D11Texture2D> nv12Tex;
        bool needRecreatePool = false;
        {
            std::lock_guard<std::mutex> vlk(self->vpMutex);
            if (contentSize.Width > 1 && contentSize.Height > 1 &&
                (contentSize.Width != self->lastContentSize.Width || contentSize.Height != self->lastContentSize.Height)) {
                self->lastContentSize = contentSize;
                needRecreatePool = true;
            }

            if (self->cameraEnabled && !self->projectRecording) {
                if (self->UpdateScreenCopyLocked(srcTex.Get())) {
                    nv12Tex = self->RenderCompositeToNv12Locked();
                }
            } else {
                D3D11_TEXTURE2D_DESC srcDesc{};
                srcTex->GetDesc(&srcDesc);
                if (srcDesc.Width >= 2 && srcDesc.Height >= 2) {
                    D3D11_VIDEO_PROCESSOR_CONTENT_DESC curVpDesc{};
                    if (self->vpEnum) {
                        self->vpEnum->GetVideoProcessorContentDesc(&curVpDesc);
                    }
                    if (!self->vp || curVpDesc.InputWidth != srcDesc.Width || curVpDesc.InputHeight != srcDesc.Height) {
                        self->SetupVideoProcessorLocked(srcDesc.Width, srcDesc.Height);
                    }
                }

                nv12Tex = self->nv12Pool.Acquire();
                if (nv12Tex && self->vp && self->vpEnum) {
                    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivDesc{};
                    ivDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                    ComPtr<ID3D11VideoProcessorInputView> inView;
                    HRESULT vhr = self->videoDevice->CreateVideoProcessorInputView(
                        srcTex.Get(), self->vpEnum.Get(), &ivDesc, &inView);

                    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovDesc{};
                    ovDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                    ComPtr<ID3D11VideoProcessorOutputView> outView;
                    if (SUCCEEDED(vhr)) {
                        vhr = self->videoDevice->CreateVideoProcessorOutputView(
                            nv12Tex.Get(), self->vpEnum.Get(), &ovDesc, &outView);
                    }
                    if (SUCCEEDED(vhr)) {
                        D3D11_VIDEO_PROCESSOR_STREAM stream{};
                        stream.Enable = TRUE;
                        stream.pInputSurface = inView.Get();
                        vhr = self->videoContext->VideoProcessorBlt(self->vp.Get(), outView.Get(), 0, 1, &stream);
                        self->d3dContext->Flush();
                    }
                    if (FAILED(vhr)) {
                        nv12Tex.Reset();
                    }
                }
            }
        }
        frame.Close();

        if (needRecreatePool && self->capturing.load()) {
            try {
                self->framePool.Recreate(
                    self->winrtDevice,
                    wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                    2,
                    self->lastContentSize);
            } catch (...) {}
        }

        if (!nv12Tex) return;

        {
            std::lock_guard<std::mutex> lk(self->queueMutex);
            if (self->videoQueue.size() >= Impl::kMaxQueue) {
                self->framesDropped.fetch_add(1);
                return;
            }
            self->videoQueue.push_back(QueuedVideoFrame{std::move(nv12Tex), ts100ns});
        }
        self->queueCv.notify_one();
    });
    impl_->hasFrameToken = true;
    }

    if (wantAudio && (impl_->hasAudioStream || impl_->projectRecording)) {
        AudioMixerConfig acfg{};
        acfg.enableLoopback = config.enableSystemAudio;
        acfg.enableMic = config.enableMicrophone;
        acfg.audioSource = config.enableSystemAudio ? config.audioSource : AudioSourceMode::System;
        acfg.appProcessId = config.audioAppPid;
        acfg.micDeviceId = config.microphoneDeviceId;
        acfg.micDeviceNameQuery = config.microphoneDeviceNameQuery;
        acfg.loopbackGain = config.systemAudioGain;
        acfg.micGain = config.microphoneGain;
        if (impl_->projectRecording) {
            acfg.sourceTapCallback = [self](
                bool isLoopback,
                const int16_t* pcm,
                uint32_t frameCount,
                int64_t ts100ns,
                int64_t /*dur100ns*/) {
                if (!pcm || frameCount == 0) return;
                WavWriter& wav = isLoopback ? self->systemWav : self->micWav;
                if (!wav.IsOpen()) return;
                Impl::AudioTapState& tap = isLoopback ? self->systemTap : self->micTap;
                int64_t firstPlaced = -1;
                if (!self->audioMixer.GetFirstPlacedFrame(isLoopback, firstPlaced)) {
                    // No decoded source audio has been placed on the reference
                    // timeline yet: drop leading silence instead of writing it.
                    return;
                }
                const int64_t chunkStartFrame = static_cast<int64_t>(
                    std::llround(static_cast<double>(ts100ns) *
                                 static_cast<double>(AudioCaptureMixer::kOutSampleRate) / 1e7));
                const int64_t chunkEndFrame = chunkStartFrame + static_cast<int64_t>(frameCount);
                if (firstPlaced >= chunkEndFrame) return;
                uint32_t skip = 0;
                if (firstPlaced > chunkStartFrame) {
                    const int64_t delta = firstPlaced - chunkStartFrame;
                    if (delta >= static_cast<int64_t>(frameCount)) return;
                    skip = static_cast<uint32_t>(delta);
                }
                if (!tap.started) {
                    tap.started = true;
                    tap.firstWritten100ns = ts100ns + static_cast<int64_t>(std::llround(
                        static_cast<double>(skip) * 1e7 /
                        static_cast<double>(AudioCaptureMixer::kOutSampleRate)));
                }
                const uint32_t toWrite = frameCount - skip;
                if (toWrite > 0) {
                    wav.WritePcm16(
                        pcm + static_cast<size_t>(skip) * AudioCaptureMixer::kOutChannels,
                        toWrite);
                    tap.framesWritten += toWrite;
                }
            };
        }

        impl_->audioMixer.Start(
            &impl_->timeline,
            acfg,
            [self](const int16_t* pcm, uint32_t frameCount, int64_t ts100ns, int64_t dur100ns) {
                if (!self->capturing.load()) return;
                if (!self->hasAudioStream) return;
                const DWORD byteLen = frameCount * AudioCaptureMixer::kOutChannels * sizeof(int16_t);
                ComPtr<IMFMediaBuffer> buf;
                if (FAILED(MFCreateMemoryBuffer(byteLen, &buf))) return;
                BYTE* dst = nullptr;
                if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr))) {
                    std::memcpy(dst, pcm, byteLen);
                    buf->Unlock();
                    buf->SetCurrentLength(byteLen);
                }
                ComPtr<IMFSample> sample;
                MFCreateSample(&sample);
                sample->AddBuffer(buf.Get());
                sample->SetSampleTime(ts100ns);
                sample->SetSampleDuration(dur100ns);

                std::lock_guard<std::mutex> slk(self->sinkMutex);
                if (self->sinkWriter && SUCCEEDED(self->sinkWriter->WriteSample(self->audioStreamIdx, sample.Get()))) {
                    self->audioChunksWritten.fetch_add(1);
                    self->audioFramesWritten.fetch_add(frameCount);
                }
            },
            [self](const std::string& warn) {
                self->EmitWarning(warn);
            },
            [self]() {
                self->EmitMicDisconnected();
            });
    }

    if (!cameraOnly) {
        try {
            impl_->captureSession.StartCapture();
        } catch (const winrt::hresult_error& ex) {
            return failAndRollback(ErrorInfo::Make(
                ErrorCode::CaptureUnsupported,
                "GraphicsCaptureSession::StartCapture failed: " + WideToUtf8(ex.message().c_str()),
                static_cast<int32_t>(ex.code())));
        }
    }

    impl_->stateMachine.TransitionTo(RecorderState::Recording);
    impl_->EmitState(RecorderState::Recording);
    return ErrorInfo::Success();
}

ErrorInfo ScreenRecorder::Pause() {
    ErrorInfo err = impl_->stateMachine.TransitionTo(RecorderState::Paused);
    if (!err.Ok()) {
        return err;
    }
    impl_->timeline.Pause(NowQpc100ns());
    impl_->EmitState(RecorderState::Paused);
    return ErrorInfo::Success();
}

ErrorInfo ScreenRecorder::Resume() {
    ErrorInfo err = impl_->stateMachine.TransitionTo(RecorderState::Recording);
    if (!err.Ok()) {
        return err;
    }
    impl_->timeline.Resume(NowQpc100ns());
    impl_->EmitState(RecorderState::Recording);
    return ErrorInfo::Success();
}

RecordingResult ScreenRecorder::Stop() {
    RecordingResult result{};
    const RecorderState cur = impl_->stateMachine.Current();
    if (cur == RecorderState::Idle) {
        result.error = ErrorInfo::Make(ErrorCode::InvalidState, "Recorder is not running.");
        return result;
    }

    if (cur != RecorderState::Stopping) {
        impl_->stateMachine.TransitionTo(RecorderState::Stopping);
        impl_->EmitState(RecorderState::Stopping);
    }

    // Snapshot duration, audio & camera stats before stopping threads/devices
    const int64_t stopQpc = NowQpc100ns();
    const double finalActiveSec = static_cast<double>(impl_->timeline.ActiveDuration100ns(stopQpc)) / 1e7;
    const double finalWallSec = static_cast<double>(impl_->timeline.WallDuration100ns(stopQpc)) / 1e7;
    const CameraCaptureStats finalCamStats = impl_->cameraCapture.GetStats();
    const bool wasCamEnabled =
        impl_->activeConfig.enableCamera || impl_->activeConfig.mode == CaptureMode::Camera;

    HRESULT finalizeHr = S_OK;
    impl_->CleanupResources(true, &finalizeHr);

    bool cameraTrackUsable = false;
    if (impl_->projectRecording && !impl_->cameraTrackFinalPath.empty()) {
        cameraTrackUsable = impl_->cameraFinalizeCalled &&
            SUCCEEDED(impl_->cameraFinalizeHr) &&
            impl_->cameraTrackFramesEncoded.load() > 0;
        if (!cameraTrackUsable) {
            impl_->EmitWarning("摄像头轨未产生可用视频帧或封装失败，已移除摄像头轨，仅保存屏幕轨。");
            std::error_code camEc;
            std::filesystem::remove(PathFromUtf8(impl_->cameraTrackStagingPath), camEc);
        }
    }

    result.outputPath = impl_->resolvedOutputPath;
    result.stats = impl_->BuildStatsSnapshot();
    result.stats.state = RecorderState::Idle;
    result.stats.activeDurationSec = finalActiveSec;
    result.stats.wallDurationSec = finalWallSec;
    result.stats.cameraActive = wasCamEnabled && finalCamStats.framesCaptured > 0;
    result.stats.cameraDevice = finalCamStats.deviceName;
    result.stats.cameraStatus = wasCamEnabled ? finalCamStats.status : "disabled";
    result.stats.cameraFramesCaptured = finalCamStats.framesCaptured;
    result.stats.cameraFramesDropped = finalCamStats.framesDropped;
    result.stats.cameraFps = finalCamStats.actualFps;
    result.stats.cameraSourceWidth = finalCamStats.width;
    result.stats.cameraSourceHeight = finalCamStats.height;
    result.stats.cameraTier = finalCamStats.actualTier;
    result.stats.projectMode = impl_->projectRecording;
    result.stats.minimalMode = impl_->minimalRecording;
    result.projectMode = impl_->projectRecording;
    result.minimalMode = impl_->minimalRecording;
    result.recoveryJournalId = impl_->sessionId;

    {
        std::lock_guard<std::mutex> lk(impl_->warningsMutex);
        result.warnings = impl_->warnings;
    }
    {
        std::lock_guard<std::mutex> mlk(impl_->markersMutex);
        result.markers = impl_->projectMarkers;
    }

    const std::filesystem::path outPath = PathFromUtf8(impl_->resolvedOutputPath);
    const std::filesystem::path stagingPath = PathFromUtf8(impl_->stagingPath);
    std::error_code ec;

    auto directorySizeBytes = [](const std::filesystem::path& dir) -> uint64_t {
        uint64_t total = 0;
        std::error_code dEc;
        std::filesystem::recursive_directory_iterator it(
            dir, std::filesystem::directory_options::skip_permission_denied, dEc);
        if (dEc) return 0;
        std::filesystem::recursive_directory_iterator end;
        for (; it != end; it.increment(dEc)) {
            if (dEc) { dEc.clear(); continue; }
            std::error_code fEc;
            if (!it->is_regular_file(fEc) || fEc) continue;
            const auto sz = std::filesystem::file_size(it->path(), fEc);
            if (!fEc) total += static_cast<uint64_t>(sz);
        }
        return total;
    };

    bool finalizeOk = SUCCEEDED(finalizeHr);
    if (!finalizeOk) {
        result.success = false;
        result.error = ErrorInfo::Make(
            ErrorCode::MediaFoundationError,
            "IMFSinkWriter::Finalize failed: " + FormatHResult(finalizeHr),
            finalizeHr);
    } else if (result.stats.framesEncoded == 0) {
        result.success = false;
        result.error = ErrorInfo::Make(
            ErrorCode::RuntimeError,
            "Recording completed with 0 encoded video frames.");
        // Clean stop with no frames: discard staging and journal.
        if (impl_->projectRecording) {
            std::filesystem::remove_all(stagingPath, ec);
        } else {
            std::filesystem::remove(stagingPath, ec);
        }
        if (!impl_->recoveryDir.empty() && !impl_->sessionId.empty()) {
            RemoveRecoveryJournal(impl_->recoveryDir, impl_->sessionId);
        }
    } else if (impl_->projectRecording) {
        ProjectManifest& m = impl_->projectManifest;
        m.durationSec = finalActiveSec;
        m.recovered = false;
        m.keyHintsEnabled = impl_->activeConfig.recordKeysAndHints;
        m.recordKeysAndHints = impl_->activeConfig.recordKeysAndHints;
        m.mouseTrackEnabled = impl_->activeConfig.recordMouseEvents;
        if (!impl_->cameraTrackFinalPath.empty() && !cameraTrackUsable) {
            m.tracks.erase(
                std::remove_if(m.tracks.begin(), m.tracks.end(), [](const ProjectTrack& t) {
                    return t.type == ProjectTrackType::Camera;
                }),
                m.tracks.end());
        }
        // P1-2: timeline markers are persisted inside project.json on every stop path.
        m.markers.clear();
        {
            std::lock_guard<std::mutex> mlk(impl_->markersMutex);
            for (const auto& mk : impl_->projectMarkers) {
                ProjectMarker pm{};
                pm.timeMs = std::max<int64_t>(0, mk.timeMs);
                pm.label = mk.label;
                m.markers.push_back(std::move(pm));
            }
        }
        // P2-E: persist measured per-track clock alignment (real first written
        // sample offset and device/reference elapsed ratio) instead of
        // hard-coded 1.0/0. When a device clock cannot be measured the values
        // fall back to scale=1.0 / the tap's first written offset.
        {
            const AudioMixerStats finalAudioStats = impl_->audioMixer.GetStats();
            for (auto& t : m.tracks) {
                if (t.type == ProjectTrackType::SystemAudio ||
                    t.type == ProjectTrackType::Microphone) {
                    const bool loopback = (t.type == ProjectTrackType::SystemAudio);
                    const AudioStreamClock& clk =
                        loopback ? finalAudioStats.loopbackClock : finalAudioStats.micClock;
                    const Impl::AudioTapState& tap =
                        loopback ? impl_->systemTap : impl_->micTap;
                    int64_t offset = tap.started ? tap.firstWritten100ns : 0;
                    double scale = 1.0;
                    if (clk.valid && clk.deviceFrames > 0 && clk.deviceSampleRate > 0) {
                        const int64_t deviceElapsed100ns = static_cast<int64_t>(std::llround(
                            static_cast<double>(clk.deviceFrames) * 1e7 /
                            static_cast<double>(clk.deviceSampleRate)));
                        const int64_t activeElapsed100ns = std::max<int64_t>(
                            0, clk.lastPacketEndQpc100ns - clk.firstPacketQpc100ns);
                        scale = ComputeBoundedTrackTimeScale(deviceElapsed100ns, activeElapsed100ns);
                    }
                    t.offset100ns = offset;
                    t.sourceTimeScale = scale;
                }
            }
            if (cameraTrackUsable) {
                const int64_t first = impl_->cameraFirstWrittenTs100ns.load();
                const int64_t lastEnd = impl_->cameraLastWrittenEndTs100ns.load();
                const uint64_t frames = impl_->cameraTrackFramesEncoded.load();
                const int64_t frameDur = impl_->cameraFrameDur100ns > 0
                    ? impl_->cameraFrameDur100ns
                    : 333'333LL;
                const int64_t camOffset = first >= 0 ? first : 0;
                const int64_t sourceDur = static_cast<int64_t>(frames) * frameDur;
                const int64_t refDur = std::max<int64_t>(0, lastEnd - camOffset);
                const double camScale = ComputeBoundedTrackTimeScale(sourceDur, refDur);
                for (auto& t : m.tracks) {
                    if (t.type == ProjectTrackType::Camera) {
                        t.offset100ns = camOffset;
                        t.sourceTimeScale = camScale;
                    }
                }
            }
        }
        // P1-5: normalize mvhd/tkhd/mdhd/mehd durations on every recorded MP4 track
        // so container duration matches decoded content on all output paths.
        double trackDurationSec = finalActiveSec;
        if (!(trackDurationSec > 0.0) && impl_->activeConfig.fps > 0) {
            trackDurationSec = static_cast<double>(result.stats.framesEncoded) /
                static_cast<double>(impl_->activeConfig.fps);
        }
        auto finalizeTrackDuration = [&](const std::string& trackPath) {
            if (trackPath.empty()) return;
            std::error_code fEc;
            if (!std::filesystem::is_regular_file(PathFromUtf8(trackPath), fEc) || fEc) return;
            Mp4DurationFinalizeResult fin =
                FinalizeMp4ContainerDurations(trackPath, trackDurationSec, false);
            if (!fin.success) {
                result.warnings.push_back("视频轨容器时长规范化失败（" +
                    PathToUtf8(PathFromUtf8(trackPath).filename()) + "）：" +
                    (fin.error.empty() ? std::string("未知错误") : fin.error));
            }
        };
        finalizeTrackDuration(impl_->screenTrackStagingPath);
        if (cameraTrackUsable) {
            finalizeTrackDuration(impl_->cameraTrackStagingPath);
        }
        ErrorInfo manifestErr = SaveProjectManifest(impl_->stagingPath, m, true);
        ErrorInfo packErr = manifestErr.Ok()
            ? PackProjectPackage(impl_->stagingPath, impl_->resolvedOutputPath)
            : ErrorInfo::Success();
        if (!manifestErr.Ok()) {
            result.success = false;
            result.error = manifestErr;
        } else if (!packErr.Ok()) {
            result.success = false;
            result.error = packErr;
        } else {
            result.success = true;
            result.error = ErrorInfo::Success();
            result.outputPath = impl_->resolvedOutputPath;
            result.projectPath = impl_->resolvedOutputPath;
            result.primaryMp4Path = "";
            result.screenTrackPath = PathToUtf8(outPath / L"tracks" / L"screen.mp4");
            if (cameraTrackUsable && !impl_->cameraTrackFinalPath.empty()) {
                result.cameraTrackPath = PathToUtf8(outPath / L"tracks" / L"camera.mp4");
            }
            if (impl_->activeConfig.recordMouseEvents) {
                result.mouseEventsPath = PathToUtf8(outPath / L"events" / L"mouse.jsonl");
            }
            if (impl_->activeConfig.recordKeysAndHints) {
                result.keyEventsPath = PathToUtf8(outPath / L"events" / L"keys.jsonl");
            }
            result.projectSizeBytes = directorySizeBytes(outPath);
            result.fileSizeBytes = result.projectSizeBytes;
            if (!impl_->recoveryDir.empty() && !impl_->sessionId.empty()) {
                RemoveRecoveryJournal(impl_->recoveryDir, impl_->sessionId);
            }
        }
    } else {
        // Legacy / minimal single-MP4 delivery: promote the truncated-safe fMP4 staging file.
        std::error_code mvEc;
        std::filesystem::remove(outPath, mvEc);
        mvEc.clear();
        std::filesystem::rename(stagingPath, outPath, mvEc);
        if (mvEc) {
            result.success = false;
            result.error = ErrorInfo::Make(
                ErrorCode::IoError,
                "Failed to finalize MP4 output: " + mvEc.message());
        } else {
            result.success = true;
            result.error = ErrorInfo::Success();
            result.outputPath = impl_->resolvedOutputPath;
            result.primaryMp4Path = impl_->resolvedOutputPath;
            {
                double durationSec = finalActiveSec;
                if (!(durationSec > 0.0) && impl_->activeConfig.fps > 0) {
                    durationSec = static_cast<double>(result.stats.framesEncoded) /
                        static_cast<double>(impl_->activeConfig.fps);
                }
                Mp4DurationFinalizeResult fin = FinalizeMp4ContainerDurations(
                    impl_->resolvedOutputPath, durationSec, false);
                if (!fin.success) {
                    result.warnings.push_back("MP4 容器时长规范化失败：" +
                        (fin.error.empty() ? std::string("未知错误") : fin.error));
                }
            }
            const auto sz = std::filesystem::file_size(outPath, ec);
            if (!ec) result.fileSizeBytes = static_cast<uint64_t>(sz);
            if (!impl_->recoveryDir.empty() && !impl_->sessionId.empty()) {
                RemoveRecoveryJournal(impl_->recoveryDir, impl_->sessionId);
            }
        }
    }

    if (!result.success && SUCCEEDED(finalizeHr) && result.stats.framesEncoded > 0) {
        // Keep journal + staging on pack/rename failure so next launch can recover.
        result.error.message += "（未完成的暂存文件已保留，可在下次启动时恢复）";
    }

    impl_->timeline.Reset();
    impl_->stateMachine.TransitionTo(RecorderState::Idle);
    impl_->EmitState(RecorderState::Idle);
    return result;
}

RecorderState ScreenRecorder::GetState() const noexcept {
    return impl_->stateMachine.Current();
}

RecordingStats ScreenRecorder::GetStats() const {
    return impl_->BuildStatsSnapshot();
}

AudioLevels ScreenRecorder::GetAudioLevels() const noexcept {
    return impl_->audioMixer.GetLevels();
}

double ScreenRecorder::GetCurrentDurationSeconds() const noexcept {
    if (!impl_->timeline.IsStarted()) {
        return 0.0;
    }
    return static_cast<double>(impl_->timeline.ActiveDuration100ns(NowQpc100ns())) / 1e7;
}

bool ScreenRecorder::CopyLatestCameraFrameIfNewer(uint64_t lastSeq, CameraFrameSnapshot& out) {
    return impl_->cameraCapture.CopyLatestFrameIfNewer(lastSeq, out);
}

void ScreenRecorder::AddProjectMarker(int64_t timeMs, const std::string& label) {
    RecorderMarker mk{};
    mk.timeMs = std::max<int64_t>(0, timeMs);
    mk.label = label;
    std::lock_guard<std::mutex> lk(impl_->markersMutex);
    if (impl_->projectMarkers.size() >= 10000) {
        return;
    }
    impl_->projectMarkers.push_back(std::move(mk));
}

size_t ScreenRecorder::GetProjectMarkerCount() const {
    std::lock_guard<std::mutex> lk(impl_->markersMutex);
    return impl_->projectMarkers.size();
}

} // namespace mortalsc
