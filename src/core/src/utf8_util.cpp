#include "mortalsc/types.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdio>

namespace mortalsc {

std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0,
        wide.data(), static_cast<int>(wide.size()),
        nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0,
        wide.data(), static_cast<int>(wide.size()),
        out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8.data(), static_cast<int>(utf8.size()),
        nullptr, 0);
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (needed <= 0) {
        flags = 0;
        needed = MultiByteToWideChar(
            CP_UTF8, 0,
            utf8.data(), static_cast<int>(utf8.size()),
            nullptr, 0);
        if (needed <= 0) {
            return {};
        }
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, flags,
        utf8.data(), static_cast<int>(utf8.size()),
        out.data(), needed);
    return out;
}

std::filesystem::path PathFromUtf8(std::string_view utf8) {
    return std::filesystem::path(Utf8ToWide(utf8));
}

std::string PathToUtf8(const std::filesystem::path& path) {
    return WideToUtf8(path.wstring());
}

std::string FormatHResult(int32_t hr) {
    char hexBuf[32];
    std::snprintf(hexBuf, sizeof(hexBuf), "0x%08X", static_cast<unsigned>(hr));
    wchar_t* msg = nullptr;
    FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        static_cast<DWORD>(hr),
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&msg),
        0,
        nullptr);
    std::string result(hexBuf);
    if (msg) {
        std::wstring ws(msg);
        while (!ws.empty() && (ws.back() == L'\r' || ws.back() == L'\n')) {
            ws.pop_back();
        }
        if (!ws.empty()) {
            result += " (";
            result += WideToUtf8(ws);
            result += ")";
        }
        LocalFree(msg);
    }
    return result;
}

int64_t NowQpc100ns() {
    static const int64_t freq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? f.QuadPart : 10'000'000LL;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const int64_t sec = now.QuadPart / freq;
    const int64_t rem = now.QuadPart % freq;
    return sec * 10'000'000LL + (rem * 10'000'000LL) / freq;
}

const char* ToString(RecorderState state) noexcept {
    switch (state) {
        case RecorderState::Idle: return "idle";
        case RecorderState::Starting: return "starting";
        case RecorderState::Recording: return "recording";
        case RecorderState::Paused: return "paused";
        case RecorderState::Stopping: return "stopping";
        default: return "unknown";
    }
}

const char* ToString(CaptureMode mode) noexcept {
    switch (mode) {
        case CaptureMode::Screen: return "screen";
        case CaptureMode::Window: return "window";
        case CaptureMode::Region: return "region";
        case CaptureMode::Camera: return "camera";
        default: return "unknown";
    }
}

const char* ToString(VideoCodec codec) noexcept {
    switch (codec) {
        case VideoCodec::H264: return "h264";
        case VideoCodec::Hevc: return "hevc";
        default: return "unknown";
    }
}

const char* ToString(QualityPreset quality) noexcept {
    switch (quality) {
        case QualityPreset::Low: return "low";
        case QualityPreset::Medium: return "medium";
        case QualityPreset::High: return "high";
        case QualityPreset::Master: return "master";
        default: return "unknown";
    }
}

const char* ToString(AudioSourceMode source) noexcept {
    switch (source) {
        case AudioSourceMode::System: return "system";
        case AudioSourceMode::SelectedApp: return "selectedApp";
        default: return "unknown";
    }
}

const char* ToString(ResolutionPreset preset) noexcept {
    switch (preset) {
        case ResolutionPreset::Original: return "original";
        case ResolutionPreset::P1080: return "1080p";
        case ResolutionPreset::P1440: return "1440p";
        case ResolutionPreset::P2160: return "4k";
        case ResolutionPreset::Custom: return "custom";
        default: return "unknown";
    }
}

const char* ToString(CameraPosition position) noexcept {
    switch (position) {
        case CameraPosition::BottomRight: return "br";
        case CameraPosition::BottomLeft: return "bl";
        case CameraPosition::TopRight: return "tr";
        case CameraPosition::TopLeft: return "tl";
        default: return "br";
    }
}

const char* ToString(CameraSizePreset sizePreset) noexcept {
    switch (sizePreset) {
        case CameraSizePreset::Small: return "small";
        case CameraSizePreset::Medium: return "medium";
        case CameraSizePreset::Large: return "large";
        default: return "medium";
    }
}

const char* ToString(CameraPreviewShape shape) noexcept {
    switch (shape) {
        case CameraPreviewShape::Circle: return "circle";
        case CameraPreviewShape::RoundedSquare: return "rounded";
        case CameraPreviewShape::Native: return "native";
        default: return "rounded";
    }
}

const char* ToString(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok: return "ok";
        case ErrorCode::InvalidArgument: return "invalid_argument";
        case ErrorCode::InvalidState: return "invalid_state";
        case ErrorCode::DeviceNotFound: return "device_not_found";
        case ErrorCode::WindowNotFound: return "window_not_found";
        case ErrorCode::WindowMinimized: return "window_minimized";
        case ErrorCode::CaptureUnsupported: return "capture_unsupported";
        case ErrorCode::EncoderUnavailable: return "encoder_unavailable";
        case ErrorCode::AudioInitFailed: return "audio_init_failed";
        case ErrorCode::CameraUnavailable: return "camera_unavailable";
        case ErrorCode::MediaFoundationError: return "media_foundation_error";
        case ErrorCode::Direct3DError: return "direct3d_error";
        case ErrorCode::IoError: return "io_error";
        case ErrorCode::RuntimeError: return "runtime_error";
        case ErrorCode::Cancelled: return "cancelled";
        case ErrorCode::SchemaUnsupported: return "schema_unsupported";
        default: return "unknown";
    }
}

} // namespace mortalsc
