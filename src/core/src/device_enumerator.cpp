#include "mortalsc/device_enumerator.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <shellscalingapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace mortalsc {

namespace {

static constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14
};

class ScopedComInit {
public:
    ScopedComInit() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        shouldUninit_ = SUCCEEDED(hr);
    }
    ~ScopedComInit() {
        if (shouldUninit_) {
            CoUninitialize();
        }
    }
private:
    bool shouldUninit_ = false;
};

class ScopedMfInit {
public:
    ScopedMfInit() {
        started_ = SUCCEEDED(MFStartup(MF_VERSION));
    }
    ~ScopedMfInit() {
        if (started_) {
            MFShutdown();
        }
    }
    bool Ok() const noexcept { return started_; }
private:
    bool started_ = false;
};

std::wstring ToLowerWide(std::wstring s) {
    for (wchar_t& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

BOOL CALLBACK CollectMonitorsProc(HMONITOR hMon, HDC, LPRECT, LPARAM lp) {
    auto* list = reinterpret_cast<std::vector<HMONITOR>*>(lp);
    list->push_back(hMon);
    return TRUE;
}

bool IsWindowCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
    }
    return false;
}

std::vector<std::string> EnumHardwareEncodersForSubtype(const GUID& subtype) {
    std::vector<std::string> result;
    MFT_REGISTER_TYPE_INFO outType{MFMediaType_Video, subtype};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
        nullptr,
        &outType,
        &activates,
        &count);
    if (FAILED(hr) || !activates) {
        return result;
    }
    for (UINT32 i = 0; i < count; ++i) {
        WCHAR* friendly = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(activates[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &friendly, &len)) && friendly) {
            result.push_back(WideToUtf8(friendly));
            CoTaskMemFree(friendly);
        } else {
            result.push_back("(unnamed hardware encoder)");
        }
        activates[i]->Release();
    }
    CoTaskMemFree(activates);
    return result;
}

// Probes whether a D3D11-aware hardware HEVC MFT is engaged on the specific DXGI adapter.
bool ProbeHevcD3d11AwareOnAdapter(IDXGIAdapter1* adapter) {
    if (!adapter) {
        return false;
    }
    UINT devFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    D3D_FEATURE_LEVEL flOut{};
    const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<ID3D11DeviceContext> d3dContext;
    if (FAILED(D3D11CreateDevice(
            adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, devFlags,
            fls, ARRAYSIZE(fls), D3D11_SDK_VERSION,
            &d3dDevice, &flOut, &d3dContext))) {
        return false;
    }

    UINT resetToken = 0;
    ComPtr<IMFDXGIDeviceManager> dxgiMgr;
    if (FAILED(MFCreateDXGIDeviceManager(&resetToken, &dxgiMgr)) ||
        FAILED(dxgiMgr->ResetDevice(d3dDevice.Get(), resetToken))) {
        return false;
    }

    // Create an in-memory byte stream to instantiate a probe SinkWriter without touching disk.
    ComPtr<IStream> memStream;
    ComPtr<IMFByteStream> mfByteStream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &memStream)) ||
        FAILED(MFCreateMFByteStreamOnStream(memStream.Get(), &mfByteStream))) {
        return false;
    }

    ComPtr<IMFAttributes> swAttrs;
    MFCreateAttributes(&swAttrs, 4);
    swAttrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dxgiMgr.Get());
    swAttrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    swAttrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);

    ComPtr<IMFSinkWriter> sinkWriter;
    if (FAILED(MFCreateSinkWriterFromURL(L"probe.mp4", mfByteStream.Get(), swAttrs.Get(), &sinkWriter))) {
        return false;
    }

    ComPtr<IMFMediaType> outType;
    MFCreateMediaType(&outType);
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_HEVC);
    outType->SetUINT32(MF_MT_AVG_BITRATE, 8'000'000);
    outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, 1920, 1080);
    MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    DWORD streamIdx = 0;
    if (FAILED(sinkWriter->AddStream(outType.Get(), &streamIdx))) {
        return false;
    }

    ComPtr<IMFMediaType> inType;
    MFCreateMediaType(&inType);
    inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, 1920, 1080);
    MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, 60, 1);
    MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    if (FAILED(sinkWriter->SetInputMediaType(streamIdx, inType.Get(), nullptr))) {
        return false;
    }

    ComPtr<IMFTransform> mft;
    if (SUCCEEDED(sinkWriter->GetServiceForStream(streamIdx, GUID_NULL, IID_PPV_ARGS(&mft)))) {
        ComPtr<IMFAttributes> mftAttrs;
        if (SUCCEEDED(mft->GetAttributes(&mftAttrs))) {
            UINT32 d3dAware = 0;
            mftAttrs->GetUINT32(MF_SA_D3D11_AWARE, &d3dAware);
            return d3dAware != 0;
        }
    }
    return false;
}

} // namespace

int32_t FindDxgiAdapterForMonitor(uint64_t monitorHandle, std::string* outAdapterName) {
    HMONITOR targetMon = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(monitorHandle));
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        if (outAdapterName) *outAdapterName = "(DXGI unavailable)";
        return 0;
    }

    std::string fallbackName;
    for (UINT a = 0;; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 adDesc{};
        adapter->GetDesc1(&adDesc);
        std::string adName = WideToUtf8(adDesc.Description);
        if (a == 0) {
            fallbackName = adName;
        }
        for (UINT o = 0;; ++o) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_OUTPUT_DESC od{};
            if (SUCCEEDED(output->GetDesc(&od)) && od.Monitor == targetMon) {
                if (outAdapterName) *outAdapterName = adName;
                return static_cast<int32_t>(a);
            }
        }
    }

    if (outAdapterName) *outAdapterName = fallbackName;
    return 0;
}

std::vector<DisplayInfo> EnumerateDisplays() {
    std::vector<HMONITOR> monitors;
    EnumDisplayMonitors(nullptr, nullptr, CollectMonitorsProc, reinterpret_cast<LPARAM>(&monitors));

    std::vector<DisplayInfo> displays;
    displays.reserve(monitors.size());

    for (size_t i = 0; i < monitors.size(); ++i) {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(monitors[i], &mi)) {
            continue;
        }

        DisplayInfo info{};
        info.index = static_cast<uint32_t>(displays.size());
        info.deviceName = WideToUtf8(mi.szDevice);
        info.left = mi.rcMonitor.left;
        info.top = mi.rcMonitor.top;
        info.width = mi.rcMonitor.right - mi.rcMonitor.left;
        info.height = mi.rcMonitor.bottom - mi.rcMonitor.top;
        info.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        info.monitorHandle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(monitors[i]));

        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsExW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm, 0)) {
            if (dm.dmDisplayFrequency > 0) {
                info.refreshRateHz = dm.dmDisplayFrequency;
            }
        }

        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        if (EnumDisplayDevicesW(mi.szDevice, 0, &dd, 0) && dd.DeviceString[0] != L'\0') {
            info.friendlyName = WideToUtf8(dd.DeviceString);
        } else {
            info.friendlyName = info.deviceName;
        }

        UINT dpiX = 96, dpiY = 96;
        if (SUCCEEDED(GetDpiForMonitor(monitors[i], MDT_EFFECTIVE_DPI, &dpiX, &dpiY))) {
            info.dpiX = dpiX;
            info.dpiY = dpiY;
            info.scaleFactor = static_cast<float>(dpiX) / 96.0f;
        }

        info.dxgiAdapterIndex = FindDxgiAdapterForMonitor(info.monitorHandle, &info.dxgiAdapterName);
        displays.push_back(std::move(info));
    }

    return displays;
}

std::vector<WindowInfo> EnumerateWindows() {
    std::vector<WindowInfo> windows;
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* out = reinterpret_cast<std::vector<WindowInfo>*>(lp);
        if (!IsWindowVisible(hwnd) || IsWindowCloaked(hwnd)) {
            return TRUE;
        }
        LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if (exStyle & WS_EX_TOOLWINDOW) {
            return TRUE;
        }

        wchar_t titleBuf[512]{};
        int titleLen = GetWindowTextW(hwnd, titleBuf, static_cast<int>(std::size(titleBuf)));
        if (titleLen <= 0) {
            return TRUE;
        }

        RECT rc{};
        if (!GetWindowRect(hwnd, &rc)) {
            return TRUE;
        }
        int32_t w = rc.right - rc.left;
        int32_t h = rc.bottom - rc.top;
        bool minimized = IsIconic(hwnd) != FALSE;
        if (!minimized && (w < 16 || h < 16)) {
            return TRUE;
        }

        wchar_t clsBuf[256]{};
        GetClassNameW(hwnd, clsBuf, static_cast<int>(std::size(clsBuf)));

        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);

        WindowInfo info{};
        info.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
        info.title = WideToUtf8(std::wstring_view(titleBuf, static_cast<size_t>(titleLen)));
        info.className = WideToUtf8(clsBuf);
        info.processId = pid;
        info.width = w;
        info.height = h;
        info.isMinimized = minimized;
        out->push_back(std::move(info));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&windows));

    return windows;
}

std::vector<AudioDeviceInfo> EnumerateAudioDevices(AudioDeviceRole role) {
    ScopedComInit com;
    std::vector<AudioDeviceInfo> devices;

    const EDataFlow flow = (role == AudioDeviceRole::RenderLoopback) ? eRender : eCapture;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        return devices;
    }

    std::wstring defaultId;
    {
        ComPtr<IMMDevice> defDev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, &defDev))) {
            LPWSTR id = nullptr;
            if (SUCCEEDED(defDev->GetId(&id)) && id) {
                defaultId = id;
                CoTaskMemFree(id);
            }
        }
    }

    ComPtr<IMMDeviceCollection> coll;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &coll))) {
        return devices;
    }

    UINT count = 0;
    coll->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(coll->Item(i, &dev))) {
            continue;
        }
        AudioDeviceInfo info{};
        info.role = role;

        LPWSTR id = nullptr;
        if (SUCCEEDED(dev->GetId(&id)) && id) {
            info.id = WideToUtf8(id);
            info.isDefault = (!defaultId.empty() && defaultId == id);
            CoTaskMemFree(id);
        }

        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(props->GetValue(kPkeyDeviceFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                info.name = WideToUtf8(pv.pwszVal);
            }
            PropVariantClear(&pv);
        }
        if (info.name.empty()) {
            info.name = "(unknown audio device)";
        }

        ComPtr<IAudioClient> ac;
        if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &ac))) {
            WAVEFORMATEX* wf = nullptr;
            if (SUCCEEDED(ac->GetMixFormat(&wf)) && wf) {
                info.sampleRate = wf->nSamplesPerSec;
                info.channels = wf->nChannels;
                info.bitsPerSample = wf->wBitsPerSample;
                CoTaskMemFree(wf);
            }
        }

        devices.push_back(std::move(info));
    }

    return devices;
}

std::vector<CameraDeviceInfo> EnumerateCameras() {
    ScopedComInit com;
    ScopedMfInit mf;
    std::vector<CameraDeviceInfo> cameras;
    if (!mf.Ok()) {
        return cameras;
    }

    ComPtr<IMFAttributes> attrs;
    if (FAILED(MFCreateAttributes(&attrs, 1))) {
        return cameras;
    }
    if (FAILED(attrs->SetGUID(
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID))) {
        return cameras;
    }

    IMFActivate** rawDevices = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFEnumDeviceSources(attrs.Get(), &rawDevices, &count);
    if (FAILED(hr) || !rawDevices) {
        return cameras;
    }

    cameras.reserve(count);
    for (UINT32 i = 0; i < count; ++i) {
        CameraDeviceInfo info{};
        WCHAR* friendly = nullptr;
        UINT32 friendlyLen = 0;
        if (SUCCEEDED(rawDevices[i]->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &friendly, &friendlyLen)) && friendly) {
            info.name = WideToUtf8(friendly);
            CoTaskMemFree(friendly);
        }

        WCHAR* symLink = nullptr;
        UINT32 symLen = 0;
        if (SUCCEEDED(rawDevices[i]->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &symLink, &symLen)) && symLink) {
            info.id = WideToUtf8(symLink);
            CoTaskMemFree(symLink);
        }

        if (info.name.empty()) {
            info.name = "Camera " + std::to_string(i + 1);
        }
        info.isDefault = cameras.empty();
        if (!info.id.empty()) {
            cameras.push_back(std::move(info));
        }
        rawDevices[i]->Release();
    }
    CoTaskMemFree(rawDevices);
    return cameras;
}

EncoderCapabilities QueryEncoderCapabilities(int32_t adapterIndex) {
    ScopedComInit com;
    ScopedMfInit mf;

    EncoderCapabilities caps{};
    if (adapterIndex < 0) {
        HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        adapterIndex = FindDxgiAdapterForMonitor(
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(primary)),
            &caps.adapterName);
    }
    caps.adapterIndex = adapterIndex;

    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        if (SUCCEEDED(factory->EnumAdapters1(static_cast<UINT>(adapterIndex), &adapter))) {
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            caps.adapterName = WideToUtf8(desc.Description);
        }
    }

    if (!mf.Ok()) {
        return caps;
    }

    caps.h264HardwareEncoders = EnumHardwareEncodersForSubtype(MFVideoFormat_H264);
    caps.h264HardwareAvailable = !caps.h264HardwareEncoders.empty();

    caps.hevcHardwareEncoders = EnumHardwareEncodersForSubtype(MFVideoFormat_HEVC);
    caps.hevcHardwareAvailable = !caps.hevcHardwareEncoders.empty();

    if (caps.hevcHardwareAvailable && adapter) {
        caps.hevcD3d11AwareOnAdapter = ProbeHevcD3d11AwareOnAdapter(adapter.Get());
    }
    return caps;
}

Result<DisplayInfo> ResolveTargetDisplay(int32_t displayIndex, const std::string& displayName) {
    auto displays = EnumerateDisplays();
    if (displays.empty()) {
        return Result<DisplayInfo>::Failure(ErrorCode::DeviceNotFound, "No active displays detected.");
    }

    if (!displayName.empty()) {
        std::wstring needle = ToLowerWide(Utf8ToWide(displayName));
        for (const auto& d : displays) {
            if (ToLowerWide(Utf8ToWide(d.deviceName)) == needle ||
                ToLowerWide(Utf8ToWide(d.friendlyName)).find(needle) != std::wstring::npos) {
                return Result<DisplayInfo>::Success(d);
            }
        }
        return Result<DisplayInfo>::Failure(
            ErrorCode::DeviceNotFound,
            "Display not found: " + displayName);
    }

    if (displayIndex < 0) {
        for (const auto& d : displays) {
            if (d.isPrimary) {
                return Result<DisplayInfo>::Success(d);
            }
        }
        return Result<DisplayInfo>::Success(displays.front());
    }

    if (static_cast<size_t>(displayIndex) >= displays.size()) {
        return Result<DisplayInfo>::Failure(
            ErrorCode::DeviceNotFound,
            "Display index out of range: " + std::to_string(displayIndex));
    }
    return Result<DisplayInfo>::Success(displays[static_cast<size_t>(displayIndex)]);
}

Result<DisplayInfo> ResolveDisplayForRegion(const RegionRect& virtualRegion) {
    auto displays = EnumerateDisplays();
    if (displays.empty()) {
        return Result<DisplayInfo>::Failure(ErrorCode::DeviceNotFound, "No active displays detected.");
    }

    POINT center{
        virtualRegion.x + virtualRegion.width / 2,
        virtualRegion.y + virtualRegion.height / 2
    };
    HMONITOR hMon = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    const uint64_t handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hMon));
    for (const auto& d : displays) {
        if (d.monitorHandle == handle) {
            return Result<DisplayInfo>::Success(d);
        }
    }
    return Result<DisplayInfo>::Success(displays.front());
}

Result<WindowInfo> ResolveTargetWindow(uint64_t hwndValue, const std::string& titleQuery) {
    if (hwndValue != 0) {
        HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(hwndValue));
        if (!IsWindow(hwnd)) {
            return Result<WindowInfo>::Failure(ErrorCode::WindowNotFound, "Specified window handle is invalid.");
        }
        if (IsIconic(hwnd)) {
            return Result<WindowInfo>::Failure(
                ErrorCode::WindowMinimized,
                "Target window is minimized. Restore the window before recording.");
        }
        wchar_t titleBuf[512]{};
        int len = GetWindowTextW(hwnd, titleBuf, static_cast<int>(std::size(titleBuf)));
        wchar_t clsBuf[256]{};
        GetClassNameW(hwnd, clsBuf, static_cast<int>(std::size(clsBuf)));
        RECT rc{};
        GetWindowRect(hwnd, &rc);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);

        WindowInfo info{};
        info.hwnd = hwndValue;
        info.title = WideToUtf8(std::wstring_view(titleBuf, len > 0 ? static_cast<size_t>(len) : 0));
        info.className = WideToUtf8(clsBuf);
        info.processId = pid;
        info.width = rc.right - rc.left;
        info.height = rc.bottom - rc.top;
        info.isMinimized = false;
        return Result<WindowInfo>::Success(std::move(info));
    }

    if (titleQuery.empty()) {
        return Result<WindowInfo>::Failure(ErrorCode::InvalidArgument, "Window title query is empty.");
    }

    auto windows = EnumerateWindows();
    const std::wstring needle = ToLowerWide(Utf8ToWide(titleQuery));
    for (const auto& w : windows) {
        if (ToLowerWide(Utf8ToWide(w.title)).find(needle) != std::wstring::npos) {
            if (w.isMinimized) {
                return Result<WindowInfo>::Failure(
                    ErrorCode::WindowMinimized,
                    "Matched window '" + w.title + "' is minimized. Restore it before recording.");
            }
            return Result<WindowInfo>::Success(w);
        }
    }

    return Result<WindowInfo>::Failure(
        ErrorCode::WindowNotFound,
        "No visible window matching title: " + titleQuery);
}

} // namespace mortalsc
