#include "mortalsc/app_config.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/camera_tiers.h"
#include "mortalsc/logger.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <locale>
#include <sstream>
#include <unordered_map>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#include <winhttp.h>

namespace mortalsc {

namespace {

constexpr char kDpapiPrefix[] = "dpapi:";
constexpr char kDpapiEntropy[] = "MortalSC.LocalSpeechApiKey.v1";

std::string Base64EncodeBytes(const uint8_t* data, size_t len) {
    if (!data || len == 0) return {};
    DWORD outChars = 0;
    if (!CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &outChars) || outChars == 0) {
        return {};
    }
    std::string out(outChars, '\0');
    if (!CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &outChars)) {
        return {};
    }
    out.resize(outChars);
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

bool Base64DecodeBytes(const std::string& b64, std::vector<uint8_t>& out) {
    out.clear();
    if (b64.empty()) return false;
    DWORD outLen = 0;
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, nullptr, &outLen, nullptr, nullptr) || outLen == 0) {
        return false;
    }
    out.resize(outLen);
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, out.data(), &outLen, nullptr, nullptr)) {
        out.clear();
        return false;
    }
    out.resize(outLen);
    return true;
}

std::string EscapeJsonString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

void AppendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool ParseHex4(const std::string& src, size_t pos, uint32_t& outVal) {
    if (pos + 4 > src.size()) return false;
    uint32_t val = 0;
    for (size_t i = 0; i < 4; ++i) {
        char ch = src[pos + i];
        val <<= 4;
        if (ch >= '0' && ch <= '9') val |= static_cast<uint32_t>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') val |= static_cast<uint32_t>(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') val |= static_cast<uint32_t>(ch - 'A' + 10);
        else return false;
    }
    outVal = val;
    return true;
}

void SkipWs(const std::string& s, size_t& i) {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) {
        ++i;
    }
}

bool ParseJsonString(const std::string& s, size_t& i, std::string& out) {
    SkipWs(s, i);
    if (i >= s.size() || s[i] != '\"') return false;
    ++i;
    out.clear();
    while (i < s.size()) {
        char c = s[i++];
        if (c == '\"') {
            return true;
        }
        if (c == '\\') {
            if (i >= s.size()) return false;
            char esc = s[i++];
            switch (esc) {
                case '\"': out.push_back('\"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!ParseHex4(s, i, cp)) return false;
                    i += 4;
                    AppendUtf8Codepoint(out, cp);
                    break;
                }
                default:
                    out.push_back(esc);
                    break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

struct JsonFlatValue {
    enum class Kind { String, Number, Bool, Null } kind = Kind::Null;
    std::string strVal;
    int64_t intVal = 0;
    double doubleVal = 0.0;
    bool boolVal = false;
};

void SkipJsonComposite(const std::string& s, size_t& i) {
    if (i >= s.size()) return;
    char open = s[i];
    char close = (open == '{') ? '}' : ']';
    int depth = 0;
    bool inStr = false;
    while (i < s.size()) {
        char c = s[i++];
        if (inStr) {
            if (c == '\\' && i < s.size()) {
                ++i;
            } else if (c == '\"') {
                inStr = false;
            }
        } else {
            if (c == '\"') inStr = true;
            else if (c == open) ++depth;
            else if (c == close) {
                --depth;
                if (depth <= 0) return;
            }
        }
    }
}

std::unordered_map<std::string, JsonFlatValue> ParseTopLevelObject(const std::string& json) {
    std::unordered_map<std::string, JsonFlatValue> map;
    size_t i = 0;
    // Strip UTF-8 BOM if present
    if (json.size() >= 3 &&
        static_cast<unsigned char>(json[0]) == 0xEF &&
        static_cast<unsigned char>(json[1]) == 0xBB &&
        static_cast<unsigned char>(json[2]) == 0xBF) {
        i = 3;
    }

    SkipWs(json, i);
    if (i >= json.size() || json[i] != '{') return map;
    ++i;

    while (i < json.size()) {
        SkipWs(json, i);
        if (i >= json.size() || json[i] == '}') break;

        std::string key;
        if (!ParseJsonString(json, i, key)) break;

        SkipWs(json, i);
        if (i >= json.size() || json[i] != ':') break;
        ++i;

        SkipWs(json, i);
        if (i >= json.size()) break;

        JsonFlatValue val{};
        if (json[i] == '\"') {
            val.kind = JsonFlatValue::Kind::String;
            if (!ParseJsonString(json, i, val.strVal)) break;
            map[key] = std::move(val);
        } else if (json[i] == '{' || json[i] == '[') {
            SkipJsonComposite(json, i);
        } else if (json.compare(i, 4, "true") == 0) {
            val.kind = JsonFlatValue::Kind::Bool;
            val.boolVal = true;
            i += 4;
            map[key] = std::move(val);
        } else if (json.compare(i, 5, "false") == 0) {
            val.kind = JsonFlatValue::Kind::Bool;
            val.boolVal = false;
            i += 5;
            map[key] = std::move(val);
        } else if (json.compare(i, 4, "null") == 0) {
            val.kind = JsonFlatValue::Kind::Null;
            i += 4;
            map[key] = std::move(val);
        } else if (json[i] == '-' || std::isdigit(static_cast<unsigned char>(json[i]))) {
            size_t start = i;
            if (json[i] == '-') ++i;
            while (i < json.size() && (std::isdigit(static_cast<unsigned char>(json[i])) || json[i] == '.' ||
                                       json[i] == 'e' || json[i] == 'E' || json[i] == '+' || json[i] == '-')) {
                ++i;
            }
            val.kind = JsonFlatValue::Kind::Number;
            val.strVal = json.substr(start, i - start);
            try {
                val.intVal = std::stoll(val.strVal);
            } catch (...) {
                val.intVal = 0;
            }
            try {
                val.doubleVal = std::stod(val.strVal);
            } catch (...) {
                val.doubleVal = 0.0;
            }
            map[key] = std::move(val);
        } else {
            break;
        }

        SkipWs(json, i);
        if (i < json.size() && json[i] == ',') {
            ++i;
        } else if (i < json.size() && json[i] == '}') {
            break;
        }
    }
    return map;
}

std::string QualityToString(QualityPreset q) {
    switch (q) {
        case QualityPreset::Low: return "low";
        case QualityPreset::Medium: return "medium";
        case QualityPreset::High: return "high";
        case QualityPreset::Master: return "master";
    }
    return "high";
}

QualityPreset QualityFromString(const std::string& s, QualityPreset fallback) {
    if (s == "low") return QualityPreset::Low;
    if (s == "medium") return QualityPreset::Medium;
    if (s == "high") return QualityPreset::High;
    if (s == "master") return QualityPreset::Master;
    return fallback;
}

std::string AudioSourceToString(AudioSourceMode source) {
    return (source == AudioSourceMode::SelectedApp) ? "selectedApp" : "system";
}

AudioSourceMode AudioSourceFromString(const std::string& s, AudioSourceMode fallback) {
    if (s == "system") return AudioSourceMode::System;
    if (s == "selectedApp" || s == "app" || s == "selected-app") return AudioSourceMode::SelectedApp;
    return fallback;
}

std::string CodecToString(VideoCodec c) {
    return (c == VideoCodec::Hevc) ? "hevc" : "h264";
}

VideoCodec CodecFromString(const std::string& s, VideoCodec fallback) {
    if (s == "h264") return VideoCodec::H264;
    if (s == "hevc") return VideoCodec::Hevc;
    return fallback;
}

std::string ResolutionToString(ResolutionPreset r) {
    switch (r) {
        case ResolutionPreset::Original: return "original";
        case ResolutionPreset::P1080: return "1080p";
        case ResolutionPreset::P1440: return "1440p";
        case ResolutionPreset::P2160: return "4k";
        case ResolutionPreset::Custom: return "custom";
    }
    return "original";
}

ResolutionPreset ResolutionFromString(const std::string& s, ResolutionPreset fallback) {
    if (s == "original") return ResolutionPreset::Original;
    if (s == "1080p") return ResolutionPreset::P1080;
    if (s == "1440p") return ResolutionPreset::P1440;
    if (s == "4k") return ResolutionPreset::P2160;
    return fallback;
}

CameraPosition CameraPositionFromString(const std::string& s, CameraPosition fallback) {
    if (s == "br" || s == "bottom-right") return CameraPosition::BottomRight;
    if (s == "bl" || s == "bottom-left") return CameraPosition::BottomLeft;
    if (s == "tr" || s == "top-right") return CameraPosition::TopRight;
    if (s == "tl" || s == "top-left") return CameraPosition::TopLeft;
    return fallback;
}

CameraSizePreset CameraSizeFromString(const std::string& s, CameraSizePreset fallback) {
    if (s == "small") return CameraSizePreset::Small;
    if (s == "medium") return CameraSizePreset::Medium;
    if (s == "large") return CameraSizePreset::Large;
    return fallback;
}

CameraPreviewShape CameraPreviewShapeFromString(const std::string& s, CameraPreviewShape fallback) {
    if (s == "circle") return CameraPreviewShape::Circle;
    if (s == "rounded" || s == "rounded-square") return CameraPreviewShape::RoundedSquare;
    if (s == "native" || s == "original") return CameraPreviewShape::Native;
    return fallback;
}

std::string SanitizeHotkeyString(const std::string& text, HotkeyAction action) {
    const auto parsed = ParseHotkey(text);
    if (parsed.Ok()) {
        return SerializeHotkey(parsed.value);
    }
    return SerializeHotkey(DefaultHotkeySettings()[action]);
}

} // namespace

AppConfig MakeDefaultAppConfig() {
    AppConfig cfg{};
    const std::string defaultVideos = GetDefaultVideosDirUtf8();
    cfg.recordingDir = defaultVideos;
    cfg.exportDir = defaultVideos;
    cfg.theme = "dark";
    cfg.fps = 60;
    cfg.quality = QualityPreset::High;
    cfg.codec = VideoCodec::H264;
    cfg.resolutionPreset = ResolutionPreset::Original;
    cfg.enableSystemAudio = true;
    cfg.enableMicrophone = false;
    cfg.audioSource = AudioSourceMode::System;
    cfg.audioAppPid = 0;
    cfg.microphoneDeviceId.clear();
    cfg.microphoneGain = 0.85f;
    cfg.enableCamera = false;
    cfg.cameraDeviceId.clear();
    cfg.cameraPosition = CameraPosition::BottomRight;
    cfg.cameraSize = CameraSizePreset::Medium;
    cfg.cameraMirror = true;
    cfg.cameraTier = CameraResolutionTier::P1080;
    cfg.compactHevc = false;
    cfg.cameraPreviewShape = CameraPreviewShape::RoundedSquare;
    cfg.cameraPreviewVisible = true;
    cfg.cameraPreviewShowWhileRecording = true;
    cfg.cameraPreviewX = -1;
    cfg.cameraPreviewY = -1;
    cfg.countdownSeconds = 3;
    cfg.captureCursor = true;
    cfg.projectMode = true;
    cfg.minimalMode = false;
    cfg.recordKeysAndHints = false;
    cfg.floatingBarX = -1;
    cfg.floatingBarY = -1;
    cfg.minimizeToTrayHintShown = false;
    const HotkeySettings defaults = DefaultHotkeySettings();
    cfg.hotkeyStartStop = SerializeHotkey(defaults[HotkeyAction::StartStopRecording]);
    cfg.hotkeyPauseResume = SerializeHotkey(defaults[HotkeyAction::PauseResume]);
    cfg.hotkeyAddMarker = SerializeHotkey(defaults[HotkeyAction::AddMarker]);
    cfg.hotkeyToggleMainWindow = SerializeHotkey(defaults[HotkeyAction::ToggleMainWindow]);
    cfg.hideDesktopIcons = false;
    cfg.experimentalAutoHideTaskbar = false;
    cfg.prompterFontSize = 28.0f;
    cfg.prompterOpacity = 0.86f;
    cfg.prompterVisibleLines = 3;
    cfg.prompterScrollSpeed = 45;
    cfg.prompterSpeechFollow = false;
    cfg.memoX = -1;
    cfg.memoY = -1;
    cfg.memoWidth = 420;
    cfg.memoHeight = 260;
    cfg.compositorDefaults = SanitizeCompositorSettings(CompositorSettings{});
    cfg.editor = MakeDefaultEditorLayout();
    return cfg;
}

EditorLayoutConfig MakeDefaultEditorLayout() noexcept {
    return EditorLayoutConfig{};
}

EditorLayoutConfig SanitizeEditorLayout(const EditorLayoutConfig& in) noexcept {
    EditorLayoutConfig out = in;
    if (!std::isfinite(out.zoomPxPerSec)) out.zoomPxPerSec = EditorLayoutConfig{}.zoomPxPerSec;
    out.zoomPxPerSec = std::clamp(out.zoomPxPerSec, 4.0, 2000.0);
    if (!std::isfinite(out.playheadSec) || out.playheadSec < 0.0) out.playheadSec = 0.0;
    if (out.playheadSec > 12.0 * 3600.0) out.playheadSec = 12.0 * 3600.0;
    out.mediaBinWidth = std::clamp(out.mediaBinWidth, 200, 480);
    out.inspectorWidth = std::clamp(out.inspectorWidth, 240, 520);
    out.timelineHeight = std::clamp(out.timelineHeight, 160, 640);
    out.stickerEnterAnimation = std::clamp(out.stickerEnterAnimation, 0, 11);
    out.stickerExitAnimation = std::clamp(out.stickerExitAnimation, 0, 11);
    auto clampCoord = [](int32_t v) {
        return static_cast<int32_t>(std::clamp<int64_t>(v, -32000, 32000));
    };
    out.windowX = clampCoord(out.windowX);
    out.windowY = clampCoord(out.windowY);
    out.windowWidth = out.windowWidth <= 0 ? 0 : static_cast<int32_t>(std::clamp<int64_t>(out.windowWidth, 640, 16384));
    out.windowHeight = out.windowHeight <= 0 ? 0 : static_cast<int32_t>(std::clamp<int64_t>(out.windowHeight, 480, 16384));
    return out;
}

std::string AudioAppImageNameFromPath(const std::string& pathUtf8) {
    const size_t slash = pathUtf8.find_last_of("\\/");
    return slash == std::string::npos ? pathUtf8 : pathUtf8.substr(slash + 1);
}

namespace {

bool EqualsIgnoreCaseAscii(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        const unsigned char la = (ca >= 'A' && ca <= 'Z') ? static_cast<unsigned char>(ca - 'A' + 'a') : ca;
        const unsigned char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<unsigned char>(cb - 'A' + 'a') : cb;
        if (la != lb) {
            return false;
        }
    }
    return true;
}

} // namespace

AudioAppIdentityMatch CompareAudioAppIdentity(
    const std::string& expectedPath,
    const std::string& expectedImageName,
    const std::string& expectedCreateTime,
    const std::string& currentPath,
    const std::string& currentImageName,
    const std::string& currentCreateTime)
{
    const bool hasExpected = !expectedPath.empty() || !expectedImageName.empty() || !expectedCreateTime.empty();
    if (!hasExpected) {
        return AudioAppIdentityMatch::LegacyUnverified;
    }
    if (!expectedPath.empty()) {
        if (currentPath.empty() || !EqualsIgnoreCaseAscii(expectedPath, currentPath)) {
            return AudioAppIdentityMatch::Mismatch;
        }
    }
    if (!expectedImageName.empty()) {
        if (currentImageName.empty() || !EqualsIgnoreCaseAscii(expectedImageName, currentImageName)) {
            return AudioAppIdentityMatch::Mismatch;
        }
    }
    if (!expectedCreateTime.empty()) {
        if (currentCreateTime != expectedCreateTime) {
            return AudioAppIdentityMatch::Mismatch;
        }
    }
    return AudioAppIdentityMatch::Verified;
}

std::string SerializeAppConfigToJson(const AppConfig& config) {
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"version\": 1,\n";
    oss << "  \"recordingDir\": \"" << EscapeJsonString(config.recordingDir) << "\",\n";
    oss << "  \"exportDir\": \"" << EscapeJsonString(config.exportDir) << "\",\n";
    oss << "  \"theme\": \"" << EscapeJsonString(config.theme) << "\",\n";
    oss << "  \"fps\": " << config.fps << ",\n";
    oss << "  \"quality\": \"" << QualityToString(config.quality) << "\",\n";
    oss << "  \"codec\": \"" << CodecToString(config.codec) << "\",\n";
    oss << "  \"resolutionPreset\": \"" << ResolutionToString(config.resolutionPreset) << "\",\n";
    oss << "  \"enableSystemAudio\": " << (config.enableSystemAudio ? "true" : "false") << ",\n";
    oss << "  \"enableMicrophone\": " << (config.enableMicrophone ? "true" : "false") << ",\n";
    oss << "  \"audioSource\": \"" << AudioSourceToString(config.audioSource) << "\",\n";
    oss << "  \"audioAppPid\": " << config.audioAppPid << ",\n";
    oss << "  \"audioAppPath\": \"" << EscapeJsonString(config.audioAppPath) << "\",\n";
    oss << "  \"audioAppImageName\": \"" << EscapeJsonString(config.audioAppImageName) << "\",\n";
    oss << "  \"audioAppCreateTime\": \"" << EscapeJsonString(config.audioAppCreateTime) << "\",\n";
    oss << "  \"microphoneDeviceId\": \"" << EscapeJsonString(config.microphoneDeviceId) << "\",\n";
    oss << "  \"microphoneGain\": " << std::setprecision(6) << config.microphoneGain << ",\n";
    oss << "  \"enableCamera\": " << (config.enableCamera ? "true" : "false") << ",\n";
    oss << "  \"cameraDeviceId\": \"" << EscapeJsonString(config.cameraDeviceId) << "\",\n";
    oss << "  \"cameraPosition\": \"" << ToString(config.cameraPosition) << "\",\n";
    oss << "  \"cameraSize\": \"" << ToString(config.cameraSize) << "\",\n";
    oss << "  \"cameraMirror\": " << (config.cameraMirror ? "true" : "false") << ",\n";
    oss << "  \"cameraTier\": \"" << ToString(config.cameraTier) << "\",\n";
    oss << "  \"compactHevc\": " << (config.compactHevc ? "true" : "false") << ",\n";
    oss << "  \"cameraPreviewShape\": \"" << ToString(config.cameraPreviewShape) << "\",\n";
    oss << "  \"cameraPreviewVisible\": " << (config.cameraPreviewVisible ? "true" : "false") << ",\n";
    oss << "  \"cameraPreviewShowWhileRecording\": " << (config.cameraPreviewShowWhileRecording ? "true" : "false") << ",\n";
    oss << "  \"cameraPreviewX\": " << config.cameraPreviewX << ",\n";
    oss << "  \"cameraPreviewY\": " << config.cameraPreviewY << ",\n";
    oss << "  \"countdownSeconds\": " << config.countdownSeconds << ",\n";
    oss << "  \"captureCursor\": " << (config.captureCursor ? "true" : "false") << ",\n";
    oss << "  \"projectMode\": " << (config.projectMode ? "true" : "false") << ",\n";
    oss << "  \"minimalMode\": " << (config.minimalMode ? "true" : "false") << ",\n";
    oss << "  \"recordKeysAndHints\": " << (config.recordKeysAndHints ? "true" : "false") << ",\n";
    oss << "  \"floatingBarX\": " << config.floatingBarX << ",\n";
    oss << "  \"floatingBarY\": " << config.floatingBarY << ",\n";
    oss << "  \"minimizeToTrayHintShown\": " << (config.minimizeToTrayHintShown ? "true" : "false") << ",\n";
    oss << "  \"hotkeyStartStop\": \"" << EscapeJsonString(SanitizeHotkeyString(config.hotkeyStartStop, HotkeyAction::StartStopRecording)) << "\",\n";
    oss << "  \"hotkeyPauseResume\": \"" << EscapeJsonString(SanitizeHotkeyString(config.hotkeyPauseResume, HotkeyAction::PauseResume)) << "\",\n";
    oss << "  \"hotkeyAddMarker\": \"" << EscapeJsonString(SanitizeHotkeyString(config.hotkeyAddMarker, HotkeyAction::AddMarker)) << "\",\n";
    oss << "  \"hotkeyToggleMainWindow\": \"" << EscapeJsonString(SanitizeHotkeyString(config.hotkeyToggleMainWindow, HotkeyAction::ToggleMainWindow)) << "\",\n";
    oss << "  \"hideDesktopIcons\": " << (config.hideDesktopIcons ? "true" : "false") << ",\n";
    oss << "  \"experimentalAutoHideTaskbar\": " << (config.experimentalAutoHideTaskbar ? "true" : "false") << ",\n";
    oss << "  \"prompterFontSize\": " << std::setprecision(6) << config.prompterFontSize << ",\n";
    oss << "  \"prompterOpacity\": " << std::setprecision(6) << config.prompterOpacity << ",\n";
    oss << "  \"prompterVisibleLines\": " << config.prompterVisibleLines << ",\n";
    oss << "  \"prompterScrollSpeed\": " << config.prompterScrollSpeed << ",\n";
    oss << "  \"prompterSpeechFollow\": " << (config.prompterSpeechFollow ? "true" : "false") << ",\n";
    oss << "  \"memoX\": " << config.memoX << ",\n";
    oss << "  \"memoY\": " << config.memoY << ",\n";
    oss << "  \"memoWidth\": " << config.memoWidth << ",\n";
    oss << "  \"memoHeight\": " << config.memoHeight << ",\n";
    {
        const CompositorSettings cs = SanitizeCompositorSettings(config.compositorDefaults);
        oss << "  \"compositorCursorEnabled\": " << (cs.cursorEnabled ? "true" : "false") << ",\n";
        oss << "  \"compositorCursorShape\": \"" << ToString(cs.cursorShape) << "\",\n";
        oss << "  \"compositorCursorScale\": " << std::setprecision(6) << cs.cursorScale << ",\n";
        oss << "  \"compositorSmoothPreset\": \"" << ToString(cs.smoothPreset) << "\",\n";
        oss << "  \"compositorIdleHideEnabled\": " << (cs.idleHideEnabled ? "true" : "false") << ",\n";
        oss << "  \"compositorIdleHideTimeoutSec\": " << std::setprecision(6) << cs.idleHideTimeoutSec << ",\n";
        oss << "  \"compositorIdleFadeDurationSec\": " << std::setprecision(6) << cs.idleFadeDurationSec << ",\n";
        oss << "  \"compositorMotionTiltEnabled\": " << (cs.motionTiltEnabled ? "true" : "false") << ",\n";
        oss << "  \"compositorClickBounceEnabled\": " << (cs.clickBounceEnabled ? "true" : "false") << ",\n";
        oss << "  \"compositorClickEffect\": \"" << ToString(cs.clickEffect) << "\",\n";
        oss << "  \"compositorClickColor\": \"" << FormatRgbHex(cs.clickColorRgba) << "\",\n";
        oss << "  \"compositorClickOpacity\": " << std::setprecision(6) << cs.clickOpacity << ",\n";
        oss << "  \"compositorClickRadiusPx\": " << std::setprecision(6) << cs.clickRadiusPx << ",\n";
        oss << "  \"compositorKeyHintsVisible\": " << (cs.keyHintsVisible ? "true" : "false") << ",\n";
        oss << "  \"compositorKeyHintFontSize\": " << std::setprecision(6) << cs.keyHintFontSize << ",\n";
        oss << "  \"compositorKeyHintOpacity\": " << std::setprecision(6) << cs.keyHintOpacity << ",\n";
        oss << "  \"compositorKeyHintPosition\": \"" << ToString(cs.keyHintPosition) << "\",\n";
        oss << "  \"compositorForceCursorOnBakedTrack\": " << (cs.forceCursorOnBakedTrack ? "true" : "false") << ",\n";
    }
    {
        const EditorLayoutConfig ed = SanitizeEditorLayout(config.editor);
        oss << "  \"editorMediaBinVisible\": " << (ed.mediaBinVisible ? "true" : "false") << ",\n";
        oss << "  \"editorInspectorVisible\": " << (ed.inspectorVisible ? "true" : "false") << ",\n";
        oss << "  \"editorLowResPreview\": " << (ed.lowResPreview ? "true" : "false") << ",\n";
        oss << "  \"editorSnapEnabled\": " << (ed.snapEnabled ? "true" : "false") << ",\n";
        oss << "  \"editorPrerenderCacheEnabled\": " << (ed.prerenderCacheEnabled ? "true" : "false") << ",\n";
        oss << "  \"editorWindowX\": " << ed.windowX << ",\n";
        oss << "  \"editorWindowY\": " << ed.windowY << ",\n";
        oss << "  \"editorWindowWidth\": " << ed.windowWidth << ",\n";
        oss << "  \"editorWindowHeight\": " << ed.windowHeight << ",\n";
        oss << "  \"editorMediaBinWidth\": " << ed.mediaBinWidth << ",\n";
        oss << "  \"editorInspectorWidth\": " << ed.inspectorWidth << ",\n";
        oss << "  \"editorTimelineHeight\": " << ed.timelineHeight << ",\n";
        oss << "  \"editorZoomPxPerSec\": " << std::setprecision(6) << ed.zoomPxPerSec << ",\n";
        oss << "  \"editorPlayheadSec\": " << std::setprecision(6) << ed.playheadSec << ",\n";
        oss << "  \"editorVisualLanesPinned\": " << (ed.visualLanesPinned ? "true" : "false") << ",\n";
        oss << "  \"editorStickerEnterAnimation\": " << ed.stickerEnterAnimation << ",\n";
        oss << "  \"editorStickerExitAnimation\": " << ed.stickerExitAnimation << ",\n";
        oss << "  \"editorStickerHideBelow\": " << (ed.stickerHideBelow ? "true" : "false") << ",\n";
    }
    oss << "  \"speechChannel\": \"" << EscapeJsonString(config.speechChannel) << "\",\n";
    oss << "  \"speechLanguage\": \"" << EscapeJsonString(config.speechLanguage) << "\",\n";
    oss << "  \"speechApiEnabled\": " << (config.speechApiEnabled ? "true" : "false") << ",\n";
    oss << "  \"speechApiEndpoint\": \"" << EscapeJsonString(config.speechApiEndpoint) << "\",\n";
    const std::string protectedKey = config.speechApiKey.empty()
        ? std::string{}
        : ProtectLocalSecretDpapi(config.speechApiKey);
    oss << "  \"speechApiKeyProtected\": \"" << EscapeJsonString(protectedKey) << "\",\n";
    oss << "  \"speechApiModel\": \"" << EscapeJsonString(config.speechApiModel) << "\",\n";
    // v0.15 editing assistant (off by default: no background process, pipe or
    // network activity until the user configures a provider).
    oss << "  \"assistantEnabled\": " << (config.assistantEnabled ? "true" : "false") << ",\n";
    oss << "  \"assistantProvider\": \"" << EscapeJsonString(config.assistantProvider) << "\",\n";
    oss << "  \"assistantCliCommand\": \"" << EscapeJsonString(config.assistantCliCommand) << "\",\n";
    oss << "  \"assistantApiBaseUrl\": \"" << EscapeJsonString(config.assistantApiBaseUrl) << "\",\n";
    oss << "  \"assistantApiModel\": \"" << EscapeJsonString(config.assistantApiModel) << "\",\n";
    const std::string protectedAssistantKey = config.assistantApiKey.empty()
        ? std::string{}
        : ProtectLocalSecretDpapi(config.assistantApiKey);
    oss << "  \"assistantApiKeyProtected\": \"" << EscapeJsonString(protectedAssistantKey) << "\",\n";
    oss << "  \"assistantTimeoutMs\": " << config.assistantTimeoutMs << ",\n";
    // v0.16 resident / localization / update settings (flat keys, all optional on load)
    oss << "  \"language\": \"" << EscapeJsonString(config.language) << "\",\n";
    oss << "  \"closeBehavior\": \"" << EscapeJsonString(config.closeBehavior) << "\",\n";
    oss << "  \"onboardingCompleted\": " << (config.onboardingCompleted ? "true" : "false") << ",\n";
    oss << "  \"updateChannel\": \"" << EscapeJsonString(config.updateChannel) << "\",\n";
    oss << "  \"updateCheckEnabled\": " << (config.updateCheckEnabled ? "true" : "false") << ",\n";
    oss << "  \"updateManifestUrl\": \"" << EscapeJsonString(config.updateManifestUrl) << "\",\n";
    oss << "  \"updateLastCheckedUtc\": \"" << EscapeJsonString(config.updateLastCheckedUtc) << "\"\n";
    oss << "}\n";
    return oss.str();
}

AppConfig ParseAppConfigFromJson(const std::string& jsonText, const AppConfig& defaults) {
    AppConfig cfg = defaults;
    auto kv = ParseTopLevelObject(jsonText);

    auto getStr = [&](const char* key, std::string& target, bool allowEmpty) {
        auto it = kv.find(key);
        if (it != kv.end() && it->second.kind == JsonFlatValue::Kind::String) {
            if (allowEmpty || !it->second.strVal.empty()) {
                target = it->second.strVal;
            }
        }
    };
    auto getBool = [&](const char* key, bool& target) {
        auto it = kv.find(key);
        if (it != kv.end() && it->second.kind == JsonFlatValue::Kind::Bool) {
            target = it->second.boolVal;
        }
    };
    auto getInt = [&](const char* key, int64_t& out) -> bool {
        auto it = kv.find(key);
        if (it != kv.end() && it->second.kind == JsonFlatValue::Kind::Number) {
            out = it->second.intVal;
            return true;
        }
        return false;
    };
    auto getDouble = [&](const char* key, double& out) -> bool {
        auto it = kv.find(key);
        if (it != kv.end() && it->second.kind == JsonFlatValue::Kind::Number) {
            out = it->second.doubleVal;
            return true;
        }
        return false;
    };

    getStr("recordingDir", cfg.recordingDir, false);
    getStr("exportDir", cfg.exportDir, false);

    std::string theme = cfg.theme;
    getStr("theme", theme, false);
    if (theme == "dark" || theme == "light" || theme == "system") {
        cfg.theme = theme;
    }

    int64_t num = 0;
    if (getInt("fps", num) && (num == 30 || num == 60)) {
        cfg.fps = static_cast<uint32_t>(num);
    }

    std::string qualityStr;
    getStr("quality", qualityStr, false);
    cfg.quality = QualityFromString(qualityStr, cfg.quality);

    std::string codecStr;
    getStr("codec", codecStr, false);
    cfg.codec = CodecFromString(codecStr, cfg.codec);

    std::string resStr;
    getStr("resolutionPreset", resStr, false);
    cfg.resolutionPreset = ResolutionFromString(resStr, cfg.resolutionPreset);

    getBool("enableSystemAudio", cfg.enableSystemAudio);
    getBool("enableMicrophone", cfg.enableMicrophone);
    std::string audioSourceStr;
    getStr("audioSource", audioSourceStr, false);
    cfg.audioSource = AudioSourceFromString(audioSourceStr, cfg.audioSource);
    if (getInt("audioAppPid", num) && num >= 0 && num <= 0xFFFFFFFFLL) {
        cfg.audioAppPid = static_cast<uint32_t>(num);
    }
    getStr("audioAppPath", cfg.audioAppPath, true);
    getStr("audioAppImageName", cfg.audioAppImageName, true);
    getStr("audioAppCreateTime", cfg.audioAppCreateTime, true);
    getStr("microphoneDeviceId", cfg.microphoneDeviceId, true);
    double dbl = 0.0;
    if (getDouble("microphoneGain", dbl) && std::isfinite(dbl)) {
        cfg.microphoneGain = static_cast<float>(std::clamp(dbl, 0.0, 4.0));
    }

    getBool("enableCamera", cfg.enableCamera);
    getStr("cameraDeviceId", cfg.cameraDeviceId, true);
    std::string camPosStr;
    getStr("cameraPosition", camPosStr, false);
    cfg.cameraPosition = CameraPositionFromString(camPosStr, cfg.cameraPosition);
    std::string camSizeStr;
    getStr("cameraSize", camSizeStr, false);
    cfg.cameraSize = CameraSizeFromString(camSizeStr, cfg.cameraSize);
    getBool("cameraMirror", cfg.cameraMirror);
    std::string camTierStr;
    getStr("cameraTier", camTierStr, false);
    if (!camTierStr.empty()) {
        auto tierParsed = ParseCameraResolutionTier(camTierStr);
        if (tierParsed.Ok()) {
            cfg.cameraTier = tierParsed.value;
        }
    }
    getBool("compactHevc", cfg.compactHevc);
    std::string previewShapeStr;
    getStr("cameraPreviewShape", previewShapeStr, false);
    cfg.cameraPreviewShape = CameraPreviewShapeFromString(previewShapeStr, cfg.cameraPreviewShape);
    getBool("cameraPreviewVisible", cfg.cameraPreviewVisible);
    getBool("cameraPreviewShowWhileRecording", cfg.cameraPreviewShowWhileRecording);
    if (getInt("cameraPreviewX", num)) {
        cfg.cameraPreviewX = static_cast<int32_t>(num);
    }
    if (getInt("cameraPreviewY", num)) {
        cfg.cameraPreviewY = static_cast<int32_t>(num);
    }

    if (getInt("countdownSeconds", num) && (num == 0 || num == 3)) {
        cfg.countdownSeconds = static_cast<int32_t>(num);
    }

    getBool("captureCursor", cfg.captureCursor);
    getBool("projectMode", cfg.projectMode);
    getBool("minimalMode", cfg.minimalMode);
    getBool("recordKeysAndHints", cfg.recordKeysAndHints);
    // Older configs have no new fields: defaults above keep projectMode=true,
    // minimalMode=false, recordKeysAndHints=false for forward-compatible migration.
    if (cfg.minimalMode) {
        // Minimal mode is a single direct MP4 and never enables key hints implicitly.
        cfg.projectMode = false;
    }

    if (getInt("floatingBarX", num)) {
        cfg.floatingBarX = static_cast<int32_t>(num);
    }
    if (getInt("floatingBarY", num)) {
        cfg.floatingBarY = static_cast<int32_t>(num);
    }
    getBool("minimizeToTrayHintShown", cfg.minimizeToTrayHintShown);

    auto getHotkey = [&](const char* key, std::string& target, HotkeyAction action) {
        std::string raw;
        getStr(key, raw, false);
        if (raw.empty()) {
            return;
        }
        const auto parsed = ParseHotkey(raw);
        if (parsed.Ok()) {
            target = SerializeHotkey(parsed.value);
        } else {
            target = SerializeHotkey(DefaultHotkeySettings()[action]);
        }
    };
    getHotkey("hotkeyStartStop", cfg.hotkeyStartStop, HotkeyAction::StartStopRecording);
    getHotkey("hotkeyPauseResume", cfg.hotkeyPauseResume, HotkeyAction::PauseResume);
    getHotkey("hotkeyAddMarker", cfg.hotkeyAddMarker, HotkeyAction::AddMarker);
    getHotkey("hotkeyToggleMainWindow", cfg.hotkeyToggleMainWindow, HotkeyAction::ToggleMainWindow);

    getBool("hideDesktopIcons", cfg.hideDesktopIcons);
    getBool("experimentalAutoHideTaskbar", cfg.experimentalAutoHideTaskbar);

    if (getDouble("prompterFontSize", dbl) && std::isfinite(dbl)) {
        cfg.prompterFontSize = static_cast<float>(std::clamp(dbl, 16.0, 40.0));
    }
    if (getDouble("prompterOpacity", dbl) && std::isfinite(dbl)) {
        cfg.prompterOpacity = static_cast<float>(std::clamp(dbl, 0.25, 1.0));
    }
    if (getInt("prompterVisibleLines", num)) {
        cfg.prompterVisibleLines = static_cast<int32_t>(std::clamp<int64_t>(num, 1, 3));
    }
    if (getInt("prompterScrollSpeed", num)) {
        cfg.prompterScrollSpeed = static_cast<int32_t>(std::clamp<int64_t>(num, 10, 180));
    }
    getBool("prompterSpeechFollow", cfg.prompterSpeechFollow);
    if (getInt("memoX", num) && num >= -32000 && num <= 32000) {
        cfg.memoX = static_cast<int32_t>(num);
    }
    if (getInt("memoY", num) && num >= -32000 && num <= 32000) {
        cfg.memoY = static_cast<int32_t>(num);
    }
    if (getInt("memoWidth", num)) {
        cfg.memoWidth = static_cast<int32_t>(std::clamp<int64_t>(num, 220, 1600));
    }
    if (getInt("memoHeight", num)) {
        cfg.memoHeight = static_cast<int32_t>(std::clamp<int64_t>(num, 120, 1200));
    }

    // v0.7 compositor defaults (missing in older configs -> safe defaults).
    {
        CompositorSettings cs = cfg.compositorDefaults;
        getBool("compositorCursorEnabled", cs.cursorEnabled);
        std::string tmpStr;
        getStr("compositorCursorShape", tmpStr, false);
        if (!tmpStr.empty()) ParseCursorShapeOverride(tmpStr, cs.cursorShape);
        if (getDouble("compositorCursorScale", dbl) && std::isfinite(dbl)) {
            cs.cursorScale = static_cast<float>(dbl);
        }
        tmpStr.clear();
        getStr("compositorSmoothPreset", tmpStr, false);
        if (!tmpStr.empty()) ParseCursorSmoothPreset(tmpStr, cs.smoothPreset);
        getBool("compositorIdleHideEnabled", cs.idleHideEnabled);
        if (getDouble("compositorIdleHideTimeoutSec", dbl) && std::isfinite(dbl)) {
            cs.idleHideTimeoutSec = static_cast<float>(dbl);
        }
        if (getDouble("compositorIdleFadeDurationSec", dbl) && std::isfinite(dbl)) {
            cs.idleFadeDurationSec = static_cast<float>(dbl);
        }
        getBool("compositorMotionTiltEnabled", cs.motionTiltEnabled);
        getBool("compositorClickBounceEnabled", cs.clickBounceEnabled);
        tmpStr.clear();
        getStr("compositorClickEffect", tmpStr, false);
        if (!tmpStr.empty()) ParseClickEffectStyle(tmpStr, cs.clickEffect);
        tmpStr.clear();
        getStr("compositorClickColor", tmpStr, false);
        if (!tmpStr.empty()) ParseRgbHex(tmpStr, cs.clickColorRgba);
        if (getDouble("compositorClickOpacity", dbl) && std::isfinite(dbl)) {
            cs.clickOpacity = static_cast<float>(dbl);
        }
        if (getDouble("compositorClickRadiusPx", dbl) && std::isfinite(dbl)) {
            cs.clickRadiusPx = static_cast<float>(dbl);
        }
        getBool("compositorKeyHintsVisible", cs.keyHintsVisible);
        if (getDouble("compositorKeyHintFontSize", dbl) && std::isfinite(dbl)) {
            cs.keyHintFontSize = static_cast<float>(dbl);
        }
        if (getDouble("compositorKeyHintOpacity", dbl) && std::isfinite(dbl)) {
            cs.keyHintOpacity = static_cast<float>(dbl);
        }
        tmpStr.clear();
        getStr("compositorKeyHintPosition", tmpStr, false);
        if (!tmpStr.empty()) ParseKeyHintPosition(tmpStr, cs.keyHintPosition);
        getBool("compositorForceCursorOnBakedTrack", cs.forceCursorOnBakedTrack);
        cfg.compositorDefaults = SanitizeCompositorSettings(cs);
    }

    // v0.8 editor layout memory (missing in older configs -> defaults).
    {
        EditorLayoutConfig ed = cfg.editor;
        getBool("editorMediaBinVisible", ed.mediaBinVisible);
        getBool("editorInspectorVisible", ed.inspectorVisible);
        getBool("editorLowResPreview", ed.lowResPreview);
        getBool("editorSnapEnabled", ed.snapEnabled);
        getBool("editorPrerenderCacheEnabled", ed.prerenderCacheEnabled);   // v0.14 (missing -> default)
        if (getInt("editorWindowX", num)) ed.windowX = static_cast<int32_t>(num);
        if (getInt("editorWindowY", num)) ed.windowY = static_cast<int32_t>(num);
        if (getInt("editorWindowWidth", num)) ed.windowWidth = static_cast<int32_t>(num);
        if (getInt("editorWindowHeight", num)) ed.windowHeight = static_cast<int32_t>(num);
        if (getInt("editorMediaBinWidth", num)) ed.mediaBinWidth = static_cast<int32_t>(num);
        if (getInt("editorInspectorWidth", num)) ed.inspectorWidth = static_cast<int32_t>(num);
        if (getInt("editorTimelineHeight", num)) ed.timelineHeight = static_cast<int32_t>(num);
        if (getDouble("editorZoomPxPerSec", dbl)) ed.zoomPxPerSec = dbl;
        if (getDouble("editorPlayheadSec", dbl)) ed.playheadSec = dbl;
        getBool("editorVisualLanesPinned", ed.visualLanesPinned);
        if (getInt("editorStickerEnterAnimation", num)) ed.stickerEnterAnimation = static_cast<int32_t>(num);
        if (getInt("editorStickerExitAnimation", num)) ed.stickerExitAnimation = static_cast<int32_t>(num);
        getBool("editorStickerHideBelow", ed.stickerHideBelow);
        cfg.editor = SanitizeEditorLayout(ed);
    }

    // v0.13 local speech recognition & optional compatible API settings
    {
        std::string ch = cfg.speechChannel;
        getStr("speechChannel", ch, false);
        if (ch == "windows" || ch == "api") cfg.speechChannel = ch;
        getStr("speechLanguage", cfg.speechLanguage, false);
        getBool("speechApiEnabled", cfg.speechApiEnabled);
        getStr("speechApiEndpoint", cfg.speechApiEndpoint, true);
        std::string protectedKey;
        getStr("speechApiKeyProtected", protectedKey, true);
        if (!protectedKey.empty()) {
            std::string plain;
            if (UnprotectLocalSecretDpapi(protectedKey, plain)) {
                cfg.speechApiKey = std::move(plain);
            } else {
                LogWarn("[app_config] Failed to decrypt speechApiKeyProtected via Windows DPAPI; ignoring stored key.");
            }
        } else {
            // Backward compatibility: migrate legacy plaintext speechApiKey on load
            // (LoadAppConfig immediately re-saves encrypted via DPAPI and drops plaintext).
            getStr("speechApiKey", cfg.speechApiKey, true);
        }
        getStr("speechApiModel", cfg.speechApiModel, false);
    }

    // v0.15 editing assistant: provider, optional local CLI agent command,
    // optional compatible Tool-Calling endpoint (key via DPAPI only).
    {
        getBool("assistantEnabled", cfg.assistantEnabled);
        std::string provider = cfg.assistantProvider;
        getStr("assistantProvider", provider, false);
        if (provider == "local" || provider == "cli" || provider == "api") cfg.assistantProvider = provider;
        getStr("assistantCliCommand", cfg.assistantCliCommand, true);
        getStr("assistantApiBaseUrl", cfg.assistantApiBaseUrl, true);
        getStr("assistantApiModel", cfg.assistantApiModel, true);
        std::string protectedKey;
        getStr("assistantApiKeyProtected", protectedKey, true);
        if (!protectedKey.empty()) {
            std::string plain;
            if (UnprotectLocalSecretDpapi(protectedKey, plain)) {
                cfg.assistantApiKey = std::move(plain);
            } else {
                LogWarn("[app_config] Failed to decrypt assistantApiKeyProtected via Windows DPAPI; ignoring stored key.");
            }
        }
        // The saved per-round timeout must be read back explicitly; without
        // this the user's choice fell back to the default on every round
        // (LoadAssistantConfig re-reads the file each time).
        int64_t timeoutVal = 0;
        if (getInt("assistantTimeoutMs", timeoutVal) && timeoutVal >= 0 && timeoutVal <= 0xFFFFFFFFLL) {
            cfg.assistantTimeoutMs = static_cast<uint32_t>(timeoutVal);
        }
        if (cfg.assistantTimeoutMs < kAssistantTimeoutMinMs || cfg.assistantTimeoutMs > kAssistantTimeoutMaxMs) {
            cfg.assistantTimeoutMs = kAssistantTimeoutDefaultMs;
        }
    }

    // v0.16 resident / localization / update settings: validate enumerated values,
    // accept the URL only when it is https:// (blank means "default address").
    {
        std::string lang = cfg.language;
        getStr("language", lang, false);
        if (lang == "system" || lang == "zh" || lang == "en") cfg.language = lang;

        std::string close = cfg.closeBehavior;
        getStr("closeBehavior", close, false);
        if (close == "tray" || close == "exit") cfg.closeBehavior = close;

        getBool("onboardingCompleted", cfg.onboardingCompleted);

        std::string channel = cfg.updateChannel;
        getStr("updateChannel", channel, false);
        if (channel == "stable" || channel == "dev") cfg.updateChannel = channel;

        getBool("updateCheckEnabled", cfg.updateCheckEnabled);

        std::string url;
        getStr("updateManifestUrl", url, true);
        std::string lowerUrl = url;
        std::transform(lowerUrl.begin(), lowerUrl.end(), lowerUrl.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (!lowerUrl.empty() && lowerUrl.rfind("https://", 0) != 0) {
            LogWarn("[app_config] Ignoring non-https updateManifestUrl; falling back to the default address.");
            url.clear();
        }
        cfg.updateManifestUrl = url;

        getStr("updateLastCheckedUtc", cfg.updateLastCheckedUtc, true);
    }

    // Compact HEVC only applies to HEVC; ignore stale true value saved with H.264.
    if (cfg.codec != VideoCodec::Hevc) {
        cfg.compactHevc = false;
    }

    return cfg;
}

HotkeySettings ResolveHotkeySettings(const AppConfig& config) {
    HotkeySettings settings = DefaultHotkeySettings();
    const std::string* raw[kHotkeyActionCount] = {
        &config.hotkeyStartStop,
        &config.hotkeyPauseResume,
        &config.hotkeyAddMarker,
        &config.hotkeyToggleMainWindow
    };
    for (size_t i = 0; i < kHotkeyActionCount; ++i) {
        const auto action = static_cast<HotkeyAction>(i);
        const auto parsed = ParseHotkey(*raw[i]);
        if (parsed.Ok()) {
            settings[action] = parsed.value;
        } else {
            settings[action] = DefaultHotkeySettings()[action];
        }
    }
    return settings;
}

void ApplyHotkeySettingsToAppConfig(AppConfig& config, const HotkeySettings& settings) {
    config.hotkeyStartStop = SerializeHotkey(settings[HotkeyAction::StartStopRecording]);
    config.hotkeyPauseResume = SerializeHotkey(settings[HotkeyAction::PauseResume]);
    config.hotkeyAddMarker = SerializeHotkey(settings[HotkeyAction::AddMarker]);
    config.hotkeyToggleMainWindow = SerializeHotkey(settings[HotkeyAction::ToggleMainWindow]);
}

std::string ProtectLocalSecretDpapi(const std::string& plaintext) {
    if (plaintext.empty()) return {};
    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plaintext.data()));
    inBlob.cbData = static_cast<DWORD>(plaintext.size());

    DATA_BLOB entropyBlob{};
    entropyBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(kDpapiEntropy));
    entropyBlob.cbData = static_cast<DWORD>(sizeof(kDpapiEntropy) - 1);

    DATA_BLOB outBlob{};
    if (!CryptProtectData(
            &inBlob,
            L"MortalSC Speech API Key",
            &entropyBlob,
            nullptr,
            nullptr,
            CRYPTPROTECT_UI_FORBIDDEN,
            &outBlob)) {
        return {};
    }
    const std::string b64 = Base64EncodeBytes(outBlob.pbData, outBlob.cbData);
    SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);
    if (b64.empty()) return {};
    return std::string(kDpapiPrefix) + b64;
}

bool UnprotectLocalSecretDpapi(const std::string& protectedBlob, std::string& outPlaintext) {
    outPlaintext.clear();
    const size_t prefixLen = sizeof(kDpapiPrefix) - 1;
    if (protectedBlob.size() <= prefixLen || protectedBlob.compare(0, prefixLen, kDpapiPrefix) != 0) {
        return false;
    }
    std::vector<uint8_t> cipher;
    if (!Base64DecodeBytes(protectedBlob.substr(prefixLen), cipher) || cipher.empty()) {
        return false;
    }

    DATA_BLOB inBlob{};
    inBlob.pbData = cipher.data();
    inBlob.cbData = static_cast<DWORD>(cipher.size());

    DATA_BLOB entropyBlob{};
    entropyBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(kDpapiEntropy));
    entropyBlob.cbData = static_cast<DWORD>(sizeof(kDpapiEntropy) - 1);

    DATA_BLOB outBlob{};
    if (!CryptUnprotectData(
            &inBlob,
            nullptr,
            &entropyBlob,
            nullptr,
            nullptr,
            CRYPTPROTECT_UI_FORBIDDEN,
            &outBlob)) {
        return false;
    }
    outPlaintext.assign(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
    SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);
    return true;
}

Result<AppConfig> LoadAppConfig(
    const std::string& configFilePathUtf8,
    bool autoMigrateLegacySecrets)
{
    const AppConfig defaults = MakeDefaultAppConfig();
    const std::string pathUtf8 = configFilePathUtf8.empty() ? GetConfigFilePathUtf8() : configFilePathUtf8;
    const std::filesystem::path filePath = PathFromUtf8(pathUtf8);

    std::error_code ec;
    if (!std::filesystem::exists(filePath, ec)) {
        return Result<AppConfig>::Success(defaults);
    }

    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<AppConfig>::Success(defaults);
    }

    std::ostringstream buffer;
    buffer << ifs.rdbuf();
    ifs.close();
    const std::string rawJson = buffer.str();
    AppConfig parsed = ParseAppConfigFromJson(rawJson, defaults);

    // Auto-migrate legacy plaintext "speechApiKey" to DPAPI ciphertext on disk (skipped in read-only / dry-run mode).
    if (autoMigrateLegacySecrets && rawJson.find("\"speechApiKey\"") != std::string::npos) {
        ErrorInfo migErr = SaveAppConfig(parsed, pathUtf8);
        if (!migErr.Ok()) {
            LogWarn("[app_config] Legacy plaintext speechApiKey DPAPI migration failed: " + migErr.message);
        }
    }
    return Result<AppConfig>::Success(std::move(parsed));
}

ErrorInfo SaveAppConfig(const AppConfig& config, const std::string& configFilePathUtf8) {
    const std::string pathUtf8 = configFilePathUtf8.empty() ? GetConfigFilePathUtf8() : configFilePathUtf8;
    const std::filesystem::path filePath = PathFromUtf8(pathUtf8);
    const std::filesystem::path parentDir = filePath.parent_path();

    // Refuse to silently drop/corrupt a non-empty API key if DPAPI encryption fails.
    if (!config.speechApiKey.empty() && ProtectLocalSecretDpapi(config.speechApiKey).empty()) {
        return ErrorInfo::Make(
            ErrorCode::RuntimeError,
            "Windows DPAPI 加密本机语音转写 API 密钥失败，已中止保存配置。");
    }
    if (!config.assistantApiKey.empty() && ProtectLocalSecretDpapi(config.assistantApiKey).empty()) {
        return ErrorInfo::Make(
            ErrorCode::RuntimeError,
            "Windows DPAPI 加密智能助手 API 密钥失败，已中止保存配置。");
    }

    if (!parentDir.empty()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(parentDir));
        if (!dirErr.Ok()) {
            return dirErr;
        }
    }

    const std::string jsonText = SerializeAppConfigToJson(config);
    const std::filesystem::path tmpPath = filePath.wstring() + L".tmp";

    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return ErrorInfo::Make(ErrorCode::IoError, "Failed to open temporary config file for writing: " + pathUtf8);
        }
        ofs.write(jsonText.data(), static_cast<std::streamsize>(jsonText.size()));
        ofs.flush();
        if (!ofs.good()) {
            return ErrorInfo::Make(ErrorCode::IoError, "Failed while writing config file: " + pathUtf8);
        }
    }

    std::error_code ec;
    std::filesystem::rename(tmpPath, filePath, ec);
    if (ec) {
        // Fallback overwrite on Windows if rename onto existing file fails
        std::filesystem::copy_file(tmpPath, filePath, std::filesystem::copy_options::overwrite_existing, ec);
        std::error_code rmEc;
        std::filesystem::remove(tmpPath, rmEc);
        if (ec) {
            return ErrorInfo::Make(ErrorCode::IoError, "Failed to replace config file: " + pathUtf8 + " (" + ec.message() + ")");
        }
    }

    return ErrorInfo::Success();
}

ErrorInfo ValidateAssistantApiConfig(const std::string& baseUrl, const std::string& model, const std::string& apiKey) {
    auto trim = [](const std::string& s) {
        size_t a = 0, b = s.size();
        while (a < b && static_cast<unsigned char>(s[a]) <= ' ') ++a;
        while (b > a && static_cast<unsigned char>(s[b - 1]) <= ' ') --b;
        return s.substr(a, b - a);
    };
    auto lower = [](std::string s) {
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    auto hasControlOrSpace = [](const std::string& s) {
        for (unsigned char ch : s) {
            if (ch <= 0x20 || ch == 0x7F) return true;
        }
        return false;
    };

    const std::string url = trim(baseUrl);
    if (url.empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "智能助手 API 地址不能为空。");
    }
    if (hasControlOrSpace(url)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "智能助手 API 地址包含非法空白或控制字符。");
    }
    if (!apiKey.empty() && hasControlOrSpace(apiKey)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "智能助手 API 密钥包含非法空白或控制字符。");
    }
    if (trim(model).empty()) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "智能助手 API 模型名称不能为空。");
    }

    const std::wstring wUrl = Utf8ToWide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t schemeBuf[32]{};
    wchar_t hostBuf[256]{};
    wchar_t userBuf[128]{};
    wchar_t passBuf[128]{};
    wchar_t pathBuf[2048]{};
    uc.lpszScheme = schemeBuf;
    uc.dwSchemeLength = static_cast<DWORD>(std::size(schemeBuf));
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    uc.lpszUserName = userBuf;
    uc.dwUserNameLength = static_cast<DWORD>(std::size(userBuf));
    uc.lpszPassword = passBuf;
    uc.dwPasswordLength = static_cast<DWORD>(std::size(passBuf));
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));

    if (!WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.size()), 0, &uc)) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "智能助手 API 地址格式无效，无法解析（需为 https://host/path 形式）。");
    }
    if (uc.dwUserNameLength > 0 || uc.dwPasswordLength > 0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "智能助手 API 地址禁止包含用户名或密码（userinfo）。");
    }
    if (uc.dwHostNameLength == 0 || uc.nPort == 0) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "智能助手 API 地址缺少有效主机名或端口。");
    }
    const std::string host = lower(WideToUtf8(std::wstring(hostBuf, uc.dwHostNameLength)));
    if (host.empty() || host.find('@') != std::string::npos || host.find('/') != std::string::npos) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "智能助手 API 主机名非法。");
    }
    const bool isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    const bool isHttpExactLoopback = (uc.nScheme == INTERNET_SCHEME_HTTP) &&
                                     (host == "localhost" || host == "127.0.0.1" || host == "::1" || host == "[::1]");
    if (!isHttps && !isHttpExactLoopback) {
        return ErrorInfo::Make(
            ErrorCode::InvalidArgument,
            "智能助手 API 地址必须使用 https://（仅精确本机环回 localhost / 127.0.0.1 / [::1] 允许 http://）。");
    }
    return ErrorInfo::Success();
}

void MergeEditorOwnedAppConfigFields(AppConfig& target, const AppConfig& disk) noexcept {
    // v0.13 speech settings (subtitle workbench) and v0.15 editing assistant
    // settings are owned by the timeline editor, which saves them through a
    // load-modify-save cycle on the shared config.json. The main window's
    // cached copy must take them from disk before it writes the file back.
    target.speechChannel = disk.speechChannel;
    target.speechLanguage = disk.speechLanguage;
    target.speechApiEnabled = disk.speechApiEnabled;
    target.speechApiEndpoint = disk.speechApiEndpoint;
    target.speechApiKey = disk.speechApiKey;
    target.speechApiModel = disk.speechApiModel;
    target.assistantEnabled = disk.assistantEnabled;
    target.assistantProvider = disk.assistantProvider;
    target.assistantCliCommand = disk.assistantCliCommand;
    target.assistantApiBaseUrl = disk.assistantApiBaseUrl;
    target.assistantApiModel = disk.assistantApiModel;
    target.assistantApiKey = disk.assistantApiKey;
    target.assistantTimeoutMs = disk.assistantTimeoutMs;
}

} // namespace mortalsc
