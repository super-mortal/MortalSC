#include "mortalsc/app_paths.h"
#include "mortalsc/camera_capture.h"
#include "mortalsc/camera_tiers.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/config.h"
#include "mortalsc/cursor_motion.h"
#include "mortalsc/device_enumerator.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/mp4_verifier.h"
#include "mortalsc/project.h"
#include "mortalsc/recorder.h"
#include "mortalsc/recovery.h"
#include "mortalsc/space_estimate.h"
#include "mortalsc/types.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

using namespace mortalsc;

namespace {

std::atomic<bool> g_stopRequested{false};

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_stopRequested.store(true);
        return TRUE;
    }
    return FALSE;
}

void PrintUsage() {
    std::cout
        << "MortalSC Native Windows Recorder CLI\n\n"
        << "Inspection & Verification Commands:\n"
        << "  mortalsc-cli --list-displays\n"
        << "  mortalsc-cli --list-windows\n"
        << "  mortalsc-cli --list-audio\n"
        << "  mortalsc-cli --list-cameras\n"
        << "  mortalsc-cli --check-encoders [--adapter <idx>]\n"
        << "  mortalsc-cli --verify <path.mp4>\n"
        << "  mortalsc-cli --extract-frame <path.mp4> <out.png> [--at-sec <sec>]\n"
        << "  mortalsc-cli --clip-probe <input.mp4>\n"
        << "  mortalsc-cli --clip <input.mp4> <output.mp4> --start <sec> --end <sec>\n"
        << "  mortalsc-cli --export-project <project.mortalsc> <output.mp4> [compositor options]\n"
        << "  mortalsc-cli --preview-frame <project.mortalsc> <out.png> [--at-sec <sec>] [compositor options]\n"
        << "  mortalsc-cli --project-info <project.mortalsc>\n"
        << "  mortalsc-cli --recover-list [--recovery-dir <dir>]\n"
        << "  mortalsc-cli --recover-session <sessionId> [--recovery-dir <dir>]\n"
        << "  mortalsc-cli --recover-all [--recovery-dir <dir>]\n\n"
        << "v0.7 Post-Production Compositor Options (for --export-project / --preview-frame):\n"
        << "  --cursor-render <0|1>           Enable/disable post-production vector cursor (default: 1)\n"
        << "  --cursor-shape <mode>           auto|hidden|arrow|hand|ibeam|cross|grab|forbidden|touch\n"
        << "  --cursor-scale <0.25-6.0>       Lossless vector cursor scale multiplier (default: 1.0)\n"
        << "  --cursor-smooth <preset>        Zero-phase spring preset: raw|fast|moderate|smooth (default: moderate)\n"
        << "  --cursor-idle-hide <0|1>        Auto-fade cursor after idle timeout (default: 1)\n"
        << "  --cursor-idle-timeout <0.2-8.0> Idle fade-out timeout in seconds (default: 3.0)\n"
        << "  --cursor-tilt <0|1>             Velocity-driven natural inertia tilt (default: 1)\n"
        << "  --cursor-bounce <0|1>           Press-down compression & release bounce (default: 1)\n"
        << "  --click-effect <style>          none|ripple|glow|double-ring|flash (default: ripple)\n"
        << "  --click-color <#RRGGBB|#RRGGBBAA> Click effect RGB hex color (default: #FF6B35; quote in PowerShell)\n"
        << "  --click-opacity <0.0-1.0>       Click effect opacity (default: 0.85)\n"
        << "  --click-size <12-160>           Click effect spread radius in px (default: 36)\n"
        << "  --key-hints <0|1>               Show/hide screen key-hint capsule overlay (default: 1)\n"
        << "  --key-hint-size <12-40>         Key-hint capsule font size in px (default: 18)\n"
        << "  --key-hint-opacity <0.1-1.0>    Key-hint capsule opacity (default: 0.88)\n"
        << "  --key-hint-pos <pos>            bottom-center|bottom-left|bottom-right|top-center\n"
        << "  --force-cursor-on-baked <0|1>   Override baked-cursor ghosting guard (default: 0)\n\n"
        << "Recording Options:\n"
        << "  --project                       Record a v0.6 .mortalsc multi-track project package\n"
        << "  --minimal-mode                  Record only a single MP4 (overrides --project)\n"
        << "  --record-keys [0|1]             Default OFF; record modifier shortcuts only (no typed text)\n"
        << "  --record-mouse [0|1]            Project mouse track (default 1)\n"
        << "  --mode <screen|window|region|camera> Capture source mode (default: screen)\n"
        << "  --display <idx|name>            Target display index or device name\n"
        << "  --window-title <substr>         Target window title substring (UTF-8)\n"
        << "  --window-id <hwnd>              Target window HWND (hex 0x... or decimal)\n"
        << "  --region <x,y,w,h>              Region capture rect in screen pixels\n"
        << "  --region-dip                    Treat --region coordinates as logical DIPs\n"
        << "  --fps <n>                       Target FPS, e.g. 30 or 60 (default: 60)\n"
        << "  --resolution <preset|WxH>       original | 1080p | 1440p | 4k | WxH (default: original)\n"
        << "  --codec <h264|hevc>             Video codec (default: h264)\n"
        << "  --allow-hevc-fallback           Fallback to H.264 if HEVC D3D11 HW MFT unavailable\n"
        << "  --quality <high|medium|low|master> Bitrate quality preset (default: high)\n"
        << "  --bitrate <mbps>                Optional explicit target bitrate in Mbps (1-200; omit for default)\n"
        << "  --system-audio <0|1>            Capture system loopback audio (default: 1)\n"
        << "  --audio-source <system|app>     System mix or selected-app-only loopback (default: system); app requires --audio-app-pid\n"
        << "  --audio-app-pid <pid>           Target process ID for per-app audio (implies --audio-source app; cannot be\n"
        << "                                  combined with --audio-source system or --system-audio 0)\n"
        << "  --mic <0|1>                     Capture microphone audio (default: 0)\n"
        << "  --mic-device <query>            Optional mic device name substring or ID\n"
        << "  --mic-gain <0.0-4.0>            Microphone input gain multiplier (default: 0.85)\n"
        << "  --camera <0|idx|device-id>      Enable camera PiP (off|none disables; 0 or ID enables)\n"
        << "  --camera-tier <tier>            Native camera tier: 720p|1080p|1440p|4k (default: 1080p)\n"
        << "  --camera-position <br|bl|tr|tl> Camera PiP corner position (default: br)\n"
        << "  --camera-size <small|medium|large> Camera PiP size preset (default: medium)\n"
        << "  --camera-mirror <0|1>           Mirror camera horizontally (default: 1)\n"
        << "  --compact-hevc                  HEVC-only compact bitrate (space-saving; requires --codec hevc)\n"
        << "  --cursor <0|1>                  Capture mouse cursor (default: 1)\n"
        << "  --audio-offset-ms <int>         Audio sync offset in ms (default: -21)\n"
        << "  --adapter <idx>                 Override DXGI GPU adapter index (-1 = auto)\n"
        << "  --duration <sec>                Recording duration in seconds, min 0.2 (default: 10)\n"
        << "  --pause-at <sec>                Optional pause start time for automated testing\n"
        << "  --pause-duration <sec>          Optional pause duration in seconds (default: 2)\n"
        << "  --output <path.mp4>             Output MP4 file or directory path\n"
        << "  --help                          Print this help message\n";
}

bool ParseBoolFlag(const std::string& val, bool& out) {
    if (val == "1" || val == "true" || val == "on" || val == "yes") {
        out = true;
        return true;
    }
    if (val == "0" || val == "false" || val == "off" || val == "no") {
        out = false;
        return true;
    }
    return false;
}

bool ParseDoubleStrict(const std::string& val, double& out) {
    if (val.empty()) {
        return false;
    }
    char* endp = nullptr;
    const double parsed = std::strtod(val.c_str(), &endp);
    if (!endp || endp == val.c_str() || *endp != '\0' || !std::isfinite(parsed)) {
        return false;
    }
    out = parsed;
    return true;
}

bool ParseUInt32Strict(const std::string& val, uint32_t& out) {
    if (val.empty()) {
        return false;
    }
    for (char c : val) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    errno = 0;
    char* endp = nullptr;
    const unsigned long long parsed = std::strtoull(val.c_str(), &endp, 10);
    if (errno != 0 || !endp || *endp != '\0' || parsed > 0xFFFFFFFFULL) {
        return false;
    }
    out = static_cast<uint32_t>(parsed);
    return true;
}

int PrintDisplays() {
    auto displays = EnumerateDisplays();
    std::cout << "=== Displays (" << displays.size() << ") ===\n";
    for (const auto& d : displays) {
        std::cout << "  [" << d.index << "] " << d.deviceName
                  << (d.isPrimary ? " *PRIMARY*" : "")
                  << " | " << d.width << "x" << d.height << "@" << d.refreshRateHz << "Hz"
                  << " | Pos=(" << d.left << "," << d.top << ")"
                  << " | DPI=" << d.dpiX << " (" << std::fixed << std::setprecision(0) << (d.scaleFactor * 100.0f) << "%)"
                  << " | GPU[" << d.dxgiAdapterIndex << "]=" << d.dxgiAdapterName << "\n";
    }
    return 0;
}

int PrintWindows() {
    auto windows = EnumerateWindows();
    std::cout << "=== Capturable Windows (" << windows.size() << ") ===\n";
    for (const auto& w : windows) {
        std::cout << "  0x" << std::hex << w.hwnd << std::dec
                  << " | PID=" << w.processId
                  << " | " << w.width << "x" << w.height
                  << (w.isMinimized ? " [MINIMIZED]" : "")
                  << " | " << w.title << "\n";
    }
    return 0;
}

int PrintAudioDevices() {
    auto renders = EnumerateAudioDevices(AudioDeviceRole::RenderLoopback);
    std::cout << "=== System Audio Output / Loopback (" << renders.size() << ") ===\n";
    for (size_t i = 0; i < renders.size(); ++i) {
        const auto& d = renders[i];
        std::cout << "  [" << i << "] " << (d.isDefault ? "*DEFAULT* " : "")
                  << d.name << " (" << d.sampleRate << "Hz " << d.channels << "ch " << d.bitsPerSample << "bit)\n";
    }

    auto mics = EnumerateAudioDevices(AudioDeviceRole::CaptureMic);
    std::cout << "\n=== Microphone / Capture (" << mics.size() << ") ===\n";
    for (size_t i = 0; i < mics.size(); ++i) {
        const auto& d = mics[i];
        std::cout << "  [" << i << "] " << (d.isDefault ? "*DEFAULT* " : "")
                  << d.name << " (" << d.sampleRate << "Hz " << d.channels << "ch " << d.bitsPerSample << "bit)\n";
    }
    return 0;
}

int PrintCameras() {
    auto cameras = EnumerateCameras();
    std::cout << "=== Cameras (" << cameras.size() << ") ===\n";
    for (size_t i = 0; i < cameras.size(); ++i) {
        const auto& c = cameras[i];
        std::cout << "  [" << i << "] " << (c.isDefault ? "*DEFAULT* " : "")
                  << c.name << " | ID=" << c.id;
        std::vector<CameraResolutionTier> tiers;
        ErrorInfo tierErr = CameraCapture::QuerySupportedTiers(c.id, tiers);
        if (tierErr.Ok() && !tiers.empty()) {
            std::cout << " | NativeTiers=";
            for (size_t t = 0; t < tiers.size(); ++t) {
                if (t > 0) std::cout << ",";
                std::cout << ToString(tiers[t]);
            }
        } else {
            std::cout << " | NativeTiers=(unavailable)";
        }
        std::cout << "\n";
    }
    return 0;
}

int PrintEncoders(int32_t adapterIndex) {
    auto caps = QueryEncoderCapabilities(adapterIndex);
    std::cout << "=== Hardware Video Encoder Capabilities ===\n";
    std::cout << "Target GPU Adapter [" << caps.adapterIndex << "]: " << caps.adapterName << "\n";
    std::cout << "H.264 Hardware Available: " << (caps.h264HardwareAvailable ? "YES" : "NO") << "\n";
    for (const auto& name : caps.h264HardwareEncoders) {
        std::cout << "  - " << name << "\n";
    }
    std::cout << "HEVC Hardware Available:  " << (caps.hevcHardwareAvailable ? "YES" : "NO")
              << " | D3D11-Aware on Adapter [" << caps.adapterIndex << "]: "
              << (caps.hevcD3d11AwareOnAdapter ? "YES" : "NO") << "\n";
    for (const auto& name : caps.hevcHardwareEncoders) {
        std::cout << "  - " << name << "\n";
    }
    return 0;
}

int RunVerifyCommand(const std::string& mp4Path) {
    MediaVerificationResult v = VerifyMp4File(mp4Path);
    std::cout << std::fixed << std::setprecision(2);
    std::cout << "=== MortalSC Native Media Foundation MP4 Verifier ===\n";
    std::cout << "File:               " << v.filePath << "\n";
    if (!v.error.Ok() && v.fileSizeBytes == 0) {
        std::cerr << "Error: " << v.error.message << "\n";
        return 1;
    }
    std::cout << "File Size:          " << v.fileSizeBytes << " bytes ("
              << (static_cast<double>(v.fileSizeBytes) / (1024.0 * 1024.0)) << " MB)\n";
    std::cout << "Container Duration: " << v.containerDurationSec << " s | Overall Bitrate: "
              << v.overallBitrateMbps << " Mbps\n";

    if (v.hasVideo) {
        std::cout << "Video Stream:       " << v.videoCodec << " | " << v.videoWidth << "x" << v.videoHeight
                  << " | NominalFPS=" << v.nominalFps << "\n";
        std::cout << "Decoded Video:      " << v.decodedVideoFrames << " frames | Span="
                  << v.decodedVideoSpanSec << " s | EffectiveFPS=" << v.effectiveFps << "\n";
        std::cout << "Frame Delta (ms):   min=" << v.minFrameDeltaMs
                  << " avg=" << v.avgFrameDeltaMs
                  << " max=" << v.maxFrameDeltaMs
                  << " | Gaps >25ms=" << v.frameGapsOver25ms
                  << " >50ms=" << v.frameGapsOver50ms << "\n";
    } else {
        std::cout << "Video Stream:       NONE\n";
    }

    if (v.hasAudio) {
        std::cout << "Audio Stream:       " << v.audioCodec << " | " << v.audioSampleRate
                  << "Hz " << v.audioChannels << "ch | Bitrate=" << v.audioBitrateKbps << " kbps\n";
        std::cout << "Decoded Audio:      " << v.decodedAudioFrames << " frames ("
                  << v.decodedAudioDurationSec << " s) | Peak=" << v.audioPeakAmplitude << "\n";
        std::cout << "Audio Waveform:     Rms=" << v.audioRmsAmplitude
                  << " | BlockDcRatio=" << v.audioBlockDcRatio
                  << " | BlockStdRatio=" << v.audioBlockStdRatio
                  << " | ZeroCross=" << v.audioZeroCrossings
                  << " | Freq=" << v.audioEstimatedFrequencyHz << " Hz\n";
        std::cout << "Audio Duration:     Tkhd=" << v.audioTkhdDurationSec << " s | Mdhd="
                  << v.audioMdhdDurationSec << " s | Deviation=" << v.audioDurationDeviationSec << " s\n";
    } else {
        std::cout << "Audio Stream:       NONE\n";
    }

    if (v.hasVideo || v.hasAudio) {
        std::cout << "Video Duration:     Tkhd=" << v.videoTkhdDurationSec << " s | Mdhd="
                  << v.videoMdhdDurationSec << " s\n";
    }
    std::cout << "Mfra Index:         Present=" << (v.mfraPresent ? "YES" : "NO")
              << " | Status=" << (v.mfraStatus.empty() ? "NotPresent" : v.mfraStatus)
              << " | IndexValid=" << (v.mfraIndexValid ? "YES" : "NO")
              << " | LastTime=" << v.mfraLastTimeSec << " s";
    if (!v.mfraReason.empty()) {
        std::cout << " | Reason=" << v.mfraReason;
    }
    std::cout << "\n";

    std::cout << "Verification:       " << (v.valid ? "PASS" : "FAIL") << "\n";
    if (!v.valid && !v.error.Ok()) {
        std::cerr << "Reason: " << v.error.message << "\n";
    }
    return v.valid ? 0 : 1;
}

int RunClipProbeCommand(const std::string& mp4Path) {
    MediaProbeInfo info = ProbeMp4MediaInfo(mp4Path);
    if (!info.valid) {
        std::cerr << "Clip probe failed [" << ToString(info.error.code) << "]: " << info.error.message << "\n";
        return 1;
    }
    std::cout << std::fixed << std::setprecision(3);
    std::cout << "=== MortalSC Media Probe ===\n";
    std::cout << "File:          " << info.filePath << "\n";
    std::cout << "File Size:     " << info.fileSizeBytes << " bytes\n";
    std::cout << "Duration:      " << info.durationSeconds << " s ("
              << FormatClipTimestampDisplay(info.durationSeconds, true) << ")\n";
    std::cout << "Video:         " << info.videoCodec << " | " << info.videoWidth << "x" << info.videoHeight
              << " | FPS=" << std::setprecision(2) << info.nominalFps
              << " | Rotation=" << info.rotationDegrees << " deg\n";
    if (info.hasAudio) {
        std::cout << "Audio:         " << info.audioCodec << " | " << info.audioSampleRate
                  << "Hz " << info.audioChannels << "ch\n";
    } else {
        std::cout << "Audio:         NONE\n";
    }
    return 0;
}

int RunClipExportCommand(
    const std::string& inputPath,
    const std::string& outputPath,
    double startSec,
    double endSec,
    bool hasStart,
    bool hasEnd)
{
    if (!hasStart || !hasEnd) {
        std::cerr << "Error: --clip requires both --start <sec> and --end <sec>.\n";
        return 1;
    }

    ClipExportRequest req{};
    req.sourcePath = inputPath;
    req.outputPath = outputPath;
    req.startSeconds = startSec;
    req.endSeconds = endSec;

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "=== MortalSC Clip Export ===\n";
    std::cout << "Source:   " << req.sourcePath << "\n";
    std::cout << "Output:   " << req.outputPath << "\n";
    std::cout << "Range:    " << startSec << " s -> " << endSec << " s\n";

    int lastPct = -1;
    ClipExportResult res = ExportClip(
        req,
        [&](double p) {
            int pct = static_cast<int>(std::lround(p * 100.0));
            if (pct >= lastPct + 20 || pct == 100) {
                lastPct = pct;
                std::cout << "Progress: " << pct << "%\n";
            }
        },
        &g_stopRequested);

    if (!res.success) {
        std::cerr << "Clip export " << (res.cancelled ? "cancelled" : "failed")
                  << " [" << ToString(res.error.code) << "]: " << res.error.message << "\n";
        return res.cancelled ? 4 : 2;
    }

    std::cout << "Result:   PASS\n";
    std::cout << "Actual:   " << res.actualStartSeconds << " s -> " << res.actualEndSeconds << " s"
              << (res.endClampedToSource ? " (end clamped to source duration)" : "") << "\n";
    std::cout << "Duration: " << res.exportedDurationSeconds << " s | Size=" << res.fileSizeBytes << " bytes\n";
    std::cout << "Video:    " << res.outputWidth << "x" << res.outputHeight << "@" << res.outputFps
              << "fps | Frames=" << res.videoFramesWritten
              << " | Encoder=" << res.encoderName
              << " (HW=" << (res.hardwareAccelerated ? "yes" : "no") << ")\n";
    std::cout << "Audio:    " << (res.hasAudio ? ("AAC 48000Hz 2ch (samples=" + std::to_string(res.audioSamplesWritten) + ")") : "NONE") << "\n";
    if (!res.warnings.empty()) {
        std::cout << "Warnings (" << res.warnings.size() << "):\n";
        for (const auto& w : res.warnings) {
            std::cout << "  - " << w << "\n";
        }
    }
    return 0;
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    if (argc < 2) {
        PrintUsage();
        return 1;
    }

    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc - 1));
    for (int i = 1; i < argc; ++i) {
        args.push_back(WideToUtf8(argv[i]));
    }

    bool listDisplays = false;
    bool listWindows = false;
    bool listAudio = false;
    bool listCameras = false;
    bool checkEncoders = false;
    std::string verifyPath;
    std::string extractMp4Path;
    std::string extractPngPath;
    double extractAtSec = 1.5;
    std::string clipProbePath;
    std::string clipInputPath;
    std::string clipOutputPath;
    std::string exportProjectPath;
    std::string exportMp4Path;
    std::string previewProjectPath;
    std::string previewPngPath;
    std::string projectInfoPath;
    std::string recoveryDirOverride;
    std::string recoverSessionId;
    bool recoverList = false;
    bool recoverAll = false;
    double clipStartSec = 0.0;
    double clipEndSec = 0.0;
    bool hasClipStart = false;
    bool hasClipEnd = false;

    struct CliCompositorOverrides {
        bool anySet = false;
        std::optional<bool> cursorEnabled;
        std::optional<CursorShapeOverride> cursorShape;
        std::optional<float> cursorScale;
        std::optional<CursorSmoothPreset> smoothPreset;
        std::optional<bool> idleHideEnabled;
        std::optional<float> idleHideTimeoutSec;
        std::optional<bool> motionTiltEnabled;
        std::optional<bool> clickBounceEnabled;
        std::optional<ClickEffectStyle> clickEffect;
        std::optional<uint32_t> clickColorRgba;
        std::optional<float> clickOpacity;
        std::optional<float> clickRadiusPx;
        std::optional<bool> keyHintsVisible;
        std::optional<float> keyHintFontSize;
        std::optional<float> keyHintOpacity;
        std::optional<KeyHintPosition> keyHintPosition;
        std::optional<bool> forceCursorOnBakedTrack;

        CompositorSettings ApplyTo(CompositorSettings base) const {
            if (cursorEnabled) base.cursorEnabled = *cursorEnabled;
            if (cursorShape) base.cursorShape = *cursorShape;
            if (cursorScale) base.cursorScale = *cursorScale;
            if (smoothPreset) base.smoothPreset = *smoothPreset;
            if (idleHideEnabled) base.idleHideEnabled = *idleHideEnabled;
            if (idleHideTimeoutSec) base.idleHideTimeoutSec = *idleHideTimeoutSec;
            if (motionTiltEnabled) base.motionTiltEnabled = *motionTiltEnabled;
            if (clickBounceEnabled) base.clickBounceEnabled = *clickBounceEnabled;
            if (clickEffect) base.clickEffect = *clickEffect;
            if (clickColorRgba) base.clickColorRgba = *clickColorRgba;
            if (clickOpacity) base.clickOpacity = *clickOpacity;
            if (clickRadiusPx) base.clickRadiusPx = *clickRadiusPx;
            if (keyHintsVisible) base.keyHintsVisible = *keyHintsVisible;
            if (keyHintFontSize) base.keyHintFontSize = *keyHintFontSize;
            if (keyHintOpacity) base.keyHintOpacity = *keyHintOpacity;
            if (keyHintPosition) base.keyHintPosition = *keyHintPosition;
            if (forceCursorOnBakedTrack) base.forceCursorOnBakedTrack = *forceCursorOnBakedTrack;
            return SanitizeCompositorSettings(base);
        }
    } compOverrides;

    RecordingConfig cfg{};
    double durationSec = 10.0;
    double pauseAtSec = -1.0;
    double pauseDurSec = 2.0;
    bool hasAudioAppPidArg = false;
    bool explicitAudioSourceSystem = false;
    bool explicitSystemAudioOff = false;

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto needVal = [&](std::string& out) -> bool {
            if (i + 1 >= args.size()) {
                std::cerr << "Missing value for option: " << a << "\n";
                return false;
            }
            out = args[++i];
            return true;
        };

        std::string val;
        if (a == "--help" || a == "-h") {
            PrintUsage();
            return 0;
        } else if (a == "--list-displays") {
            listDisplays = true;
        } else if (a == "--list-windows") {
            listWindows = true;
        } else if (a == "--list-audio") {
            listAudio = true;
        } else if (a == "--list-cameras") {
            listCameras = true;
        } else if (a == "--check-encoders") {
            checkEncoders = true;
        } else if (a == "--verify") {
            if (!needVal(verifyPath)) return 1;
        } else if (a == "--extract-frame") {
            if (!needVal(extractMp4Path) || !needVal(extractPngPath)) return 1;
        } else if (a == "--at-sec") {
            if (!needVal(val)) return 1;
            extractAtSec = std::strtod(val.c_str(), nullptr);
        } else if (a == "--clip-probe") {
            if (!needVal(clipProbePath)) return 1;
        } else if (a == "--clip") {
            if (!needVal(clipInputPath) || !needVal(clipOutputPath)) return 1;
        } else if (a == "--export-project") {
            if (!needVal(exportProjectPath) || !needVal(exportMp4Path)) return 1;
        } else if (a == "--preview-frame") {
            if (!needVal(previewProjectPath) || !needVal(previewPngPath)) return 1;
        } else if (a == "--cursor-render") {
            bool flag = true;
            if (!needVal(val) || !ParseBoolFlag(val, flag)) {
                std::cerr << "Invalid --cursor-render flag (expected 0|1)\n";
                return 1;
            }
            compOverrides.cursorEnabled = flag;
            compOverrides.anySet = true;
        } else if (a == "--cursor-shape") {
            CursorShapeOverride sh{};
            if (!needVal(val) || !ParseCursorShapeOverride(val, sh)) {
                std::cerr << "Invalid --cursor-shape: " << val << "\n";
                return 1;
            }
            compOverrides.cursorShape = sh;
            compOverrides.anySet = true;
        } else if (a == "--cursor-scale") {
            double sc = 0.0;
            if (!needVal(val) || !ParseDoubleStrict(val, sc) || sc < 0.25 || sc > 6.0) {
                std::cerr << "Invalid --cursor-scale (expected 0.25-6.0): " << val << "\n";
                return 1;
            }
            compOverrides.cursorScale = static_cast<float>(sc);
            compOverrides.anySet = true;
        } else if (a == "--cursor-smooth") {
            CursorSmoothPreset pr{};
            if (!needVal(val) || !ParseCursorSmoothPreset(val, pr)) {
                std::cerr << "Invalid --cursor-smooth (expected raw|fast|moderate|smooth): " << val << "\n";
                return 1;
            }
            compOverrides.smoothPreset = pr;
            compOverrides.anySet = true;
        } else if (a == "--cursor-idle-hide") {
            bool flag = true;
            if (!needVal(val) || !ParseBoolFlag(val, flag)) {
                std::cerr << "Invalid --cursor-idle-hide (expected 0|1)\n";
                return 1;
            }
            compOverrides.idleHideEnabled = flag;
            compOverrides.anySet = true;
        } else if (a == "--cursor-idle-timeout") {
            double sec = 0.0;
            if (!needVal(val) || !ParseDoubleStrict(val, sec) || sec < 0.2 || sec > 8.0) {
                std::cerr << "Invalid --cursor-idle-timeout (expected 0.2-8.0): " << val << "\n";
                return 1;
            }
            compOverrides.idleHideTimeoutSec = static_cast<float>(sec);
            compOverrides.anySet = true;
        } else if (a == "--cursor-tilt") {
            bool flag = true;
            if (!needVal(val) || !ParseBoolFlag(val, flag)) {
                std::cerr << "Invalid --cursor-tilt (expected 0|1)\n";
                return 1;
            }
            compOverrides.motionTiltEnabled = flag;
            compOverrides.anySet = true;
        } else if (a == "--cursor-bounce") {
            bool flag = true;
            if (!needVal(val) || !ParseBoolFlag(val, flag)) {
                std::cerr << "Invalid --cursor-bounce (expected 0|1)\n";
                return 1;
            }
            compOverrides.clickBounceEnabled = flag;
            compOverrides.anySet = true;
        } else if (a == "--click-effect") {
            ClickEffectStyle st{};
            if (!needVal(val) || !ParseClickEffectStyle(val, st)) {
                std::cerr << "Invalid --click-effect (expected none|ripple|glow|double-ring|flash): " << val << "\n";
                return 1;
            }
            compOverrides.clickEffect = st;
            compOverrides.anySet = true;
        } else if (a == "--click-color") {
            uint32_t rgba = 0;
            if (!needVal(val) || !ParseRgbHex(val, rgba)) {
                std::cerr << "Invalid --click-color (expected #RRGGBB or #RRGGBBAA): " << val << "\n";
                return 1;
            }
            compOverrides.clickColorRgba = rgba;
            compOverrides.anySet = true;
        } else if (a == "--click-opacity") {
            double op = 0.0;
            if (!needVal(val) || !ParseDoubleStrict(val, op) || op < 0.0 || op > 1.0) {
                std::cerr << "Invalid --click-opacity (expected 0.0-1.0): " << val << "\n";
                return 1;
            }
            compOverrides.clickOpacity = static_cast<float>(op);
            compOverrides.anySet = true;
        } else if (a == "--click-size") {
            double sz = 0.0;
            if (!needVal(val) || !ParseDoubleStrict(val, sz) || sz < 12.0 || sz > 160.0) {
                std::cerr << "Invalid --click-size (expected 12-160): " << val << "\n";
                return 1;
            }
            compOverrides.clickRadiusPx = static_cast<float>(sz);
            compOverrides.anySet = true;
        } else if (a == "--key-hints") {
            bool flag = true;
            if (!needVal(val) || !ParseBoolFlag(val, flag)) {
                std::cerr << "Invalid --key-hints (expected 0|1)\n";
                return 1;
            }
            compOverrides.keyHintsVisible = flag;
            compOverrides.anySet = true;
        } else if (a == "--key-hint-size") {
            double sz = 0.0;
            if (!needVal(val) || !ParseDoubleStrict(val, sz) || sz < 12.0 || sz > 40.0) {
                std::cerr << "Invalid --key-hint-size (expected 12-40): " << val << "\n";
                return 1;
            }
            compOverrides.keyHintFontSize = static_cast<float>(sz);
            compOverrides.anySet = true;
        } else if (a == "--key-hint-opacity") {
            double op = 0.0;
            if (!needVal(val) || !ParseDoubleStrict(val, op) || op < 0.1 || op > 1.0) {
                std::cerr << "Invalid --key-hint-opacity (expected 0.1-1.0): " << val << "\n";
                return 1;
            }
            compOverrides.keyHintOpacity = static_cast<float>(op);
            compOverrides.anySet = true;
        } else if (a == "--key-hint-pos") {
            KeyHintPosition pos{};
            if (!needVal(val) || !ParseKeyHintPosition(val, pos)) {
                std::cerr << "Invalid --key-hint-pos (expected bottom-center|bottom-left|bottom-right|top-center): " << val << "\n";
                return 1;
            }
            compOverrides.keyHintPosition = pos;
            compOverrides.anySet = true;
        } else if (a == "--force-cursor-on-baked") {
            bool flag = false;
            if (!needVal(val) || !ParseBoolFlag(val, flag)) {
                std::cerr << "Invalid --force-cursor-on-baked (expected 0|1)\n";
                return 1;
            }
            compOverrides.forceCursorOnBakedTrack = flag;
            compOverrides.anySet = true;
        } else if (a == "--project-info") {
            if (!needVal(projectInfoPath)) return 1;
        } else if (a == "--recover-list") {
            recoverList = true;
        } else if (a == "--recover-all") {
            recoverAll = true;
        } else if (a == "--recover-session") {
            if (!needVal(recoverSessionId)) return 1;
        } else if (a == "--recovery-dir") {
            if (!needVal(recoveryDirOverride)) return 1;
        } else if (a == "--project") {
            cfg.projectMode = true;
        } else if (a == "--minimal-mode") {
            cfg.minimalMode = true;
            cfg.projectMode = false;
        } else if (a == "--record-keys") {
            bool enabled = true;
            if (i + 1 < args.size() && !args[i + 1].empty() && args[i + 1][0] != '-') {
                if (!ParseBoolFlag(args[++i], enabled)) {
                    std::cerr << "Invalid --record-keys flag (expected 0|1)\n";
                    return 1;
                }
            }
            cfg.recordKeysAndHints = enabled;
        } else if (a == "--record-mouse") {
            bool enabled = true;
            if (i + 1 < args.size() && !args[i + 1].empty() && args[i + 1][0] != '-') {
                if (!ParseBoolFlag(args[++i], enabled)) {
                    std::cerr << "Invalid --record-mouse flag (expected 0|1)\n";
                    return 1;
                }
            }
            cfg.recordMouseEvents = enabled;
        } else if (a == "--start") {
            if (!needVal(val)) return 1;
            char* endp = nullptr;
            clipStartSec = std::strtod(val.c_str(), &endp);
            if (!endp || *endp != '\0') {
                std::cerr << "Invalid --start value: " << val << "\n";
                return 1;
            }
            hasClipStart = true;
        } else if (a == "--end") {
            if (!needVal(val)) return 1;
            char* endp = nullptr;
            clipEndSec = std::strtod(val.c_str(), &endp);
            if (!endp || *endp != '\0') {
                std::cerr << "Invalid --end value: " << val << "\n";
                return 1;
            }
            hasClipEnd = true;
        } else if (a == "--mode") {
            if (!needVal(val)) return 1;
            if (val == "screen") cfg.mode = CaptureMode::Screen;
            else if (val == "window") cfg.mode = CaptureMode::Window;
            else if (val == "region") cfg.mode = CaptureMode::Region;
            else if (val == "camera") cfg.mode = CaptureMode::Camera;
            else {
                std::cerr << "Invalid --mode: " << val << " (expected screen|window|region|camera)\n";
                return 1;
            }
        } else if (a == "--display") {
            if (!needVal(val)) return 1;
            char* endp = nullptr;
            long idx = std::strtol(val.c_str(), &endp, 10);
            if (endp && *endp == '\0') {
                cfg.displayIndex = static_cast<int32_t>(idx);
            } else {
                cfg.displayName = val;
            }
        } else if (a == "--window-title") {
            if (!needVal(cfg.windowTitleQuery)) return 1;
        } else if (a == "--window-id") {
            if (!needVal(val)) return 1;
            cfg.windowHandle = std::strtoull(val.c_str(), nullptr, 0);
        } else if (a == "--region") {
            if (!needVal(val)) return 1;
            int x = 0, y = 0, w = 0, h = 0;
            if (std::sscanf(val.c_str(), "%d,%d,%d,%d", &x, &y, &w, &h) != 4) {
                std::cerr << "Invalid --region format (expected x,y,w,h): " << val << "\n";
                return 1;
            }
            cfg.region = RegionRect{x, y, w, h};
        } else if (a == "--region-dip") {
            cfg.regionInLogicalDips = true;
        } else if (a == "--fps") {
            if (!needVal(val)) return 1;
            cfg.fps = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 10));
        } else if (a == "--resolution") {
            if (!needVal(val)) return 1;
            if (val == "original" || val == "native") cfg.resolutionPreset = ResolutionPreset::Original;
            else if (val == "1080p") cfg.resolutionPreset = ResolutionPreset::P1080;
            else if (val == "1440p") cfg.resolutionPreset = ResolutionPreset::P1440;
            else if (val == "4k" || val == "2160p") cfg.resolutionPreset = ResolutionPreset::P2160;
            else {
                unsigned w = 0, h = 0;
                if (std::sscanf(val.c_str(), "%ux%u", &w, &h) == 2 ||
                    std::sscanf(val.c_str(), "%uX%u", &w, &h) == 2) {
                    cfg.resolutionPreset = ResolutionPreset::Custom;
                    cfg.customWidth = w;
                    cfg.customHeight = h;
                } else {
                    std::cerr << "Invalid --resolution: " << val << "\n";
                    return 1;
                }
            }
        } else if (a == "--codec") {
            if (!needVal(val)) return 1;
            if (val == "h264") cfg.codec = VideoCodec::H264;
            else if (val == "hevc" || val == "h265") cfg.codec = VideoCodec::Hevc;
            else {
                std::cerr << "Invalid --codec: " << val << " (expected h264|hevc)\n";
                return 1;
            }
        } else if (a == "--allow-hevc-fallback") {
            cfg.allowHevcFallbackToH264 = true;
        } else if (a == "--quality") {
            if (!needVal(val)) return 1;
            if (val == "low") cfg.quality = QualityPreset::Low;
            else if (val == "medium") cfg.quality = QualityPreset::Medium;
            else if (val == "high") cfg.quality = QualityPreset::High;
            else if (val == "master") cfg.quality = QualityPreset::Master;
            else {
                std::cerr << "Invalid --quality: " << val << " (expected low|medium|high|master)\n";
                return 1;
            }
        } else if (a == "--bitrate") {
            if (!needVal(val)) return 1;
            uint32_t bitrateMbps = 0;
            if (!ParseUInt32Strict(val, bitrateMbps) || bitrateMbps < 1 || bitrateMbps > 200) {
                std::cerr << "Invalid --bitrate value (expected integer 1-200 Mbps): " << val << "\n";
                return 1;
            }
            cfg.bitrateMbpsOverride = bitrateMbps;
        } else if (a == "--system-audio") {
            bool enabled = false;
            if (!needVal(val) || !ParseBoolFlag(val, enabled)) {
                std::cerr << "Invalid --system-audio flag (expected 0|1)\n";
                return 1;
            }
            cfg.enableSystemAudio = enabled;
            if (!enabled) {
                explicitSystemAudioOff = true;
            }
        } else if (a == "--audio-source") {
            if (!needVal(val)) return 1;
            if (val == "system") {
                cfg.audioSource = AudioSourceMode::System;
                explicitAudioSourceSystem = true;
            } else if (val == "app" || val == "selectedApp") {
                cfg.audioSource = AudioSourceMode::SelectedApp;
            } else {
                std::cerr << "Invalid --audio-source: " << val << " (expected system|app)\n";
                return 1;
            }
        } else if (a == "--audio-app-pid") {
            if (!needVal(val)) return 1;
            uint32_t pid = 0;
            if (!ParseUInt32Strict(val, pid) || pid == 0) {
                std::cerr << "Invalid --audio-app-pid value (expected positive process ID): " << val << "\n";
                return 1;
            }
            cfg.audioAppPid = pid;
            cfg.audioSource = AudioSourceMode::SelectedApp;
            cfg.enableSystemAudio = true;
            hasAudioAppPidArg = true;
        } else if (a == "--mic") {
            if (!needVal(val) || !ParseBoolFlag(val, cfg.enableMicrophone)) {
                std::cerr << "Invalid --mic flag (expected 0|1)\n";
                return 1;
            }
        } else if (a == "--mic-device") {
            if (!needVal(cfg.microphoneDeviceNameQuery)) return 1;
        } else if (a == "--mic-gain") {
            if (!needVal(val)) return 1;
            double gain = 0.0;
            if (!ParseDoubleStrict(val, gain) || gain < 0.0 || gain > 4.0) {
                std::cerr << "Invalid --mic-gain value (expected 0.0-4.0): " << val << "\n";
                return 1;
            }
            cfg.microphoneGain = static_cast<float>(gain);
        } else if (a == "--camera") {
            if (!needVal(val)) return 1;
            if (val == "off" || val == "none" || val == "false") {
                cfg.enableCamera = false;
                cfg.cameraDeviceId.clear();
            } else {
                cfg.enableCamera = true;
                cfg.cameraDeviceId = (val == "default" || val == "on" || val == "true") ? "" : val;
            }
        } else if (a == "--camera-tier") {
            if (!needVal(val)) return 1;
            auto tierParsed = ParseCameraResolutionTier(val);
            if (!tierParsed.Ok()) {
                std::cerr << "Invalid --camera-tier: " << val << " (expected 720p|1080p|1440p|4k)\n";
                return 1;
            }
            cfg.cameraTier = tierParsed.value;
        } else if (a == "--compact-hevc") {
            cfg.compactHevc = true;
        } else if (a == "--camera-position") {
            if (!needVal(val)) return 1;
            if (val == "br" || val == "bottom-right") cfg.cameraPosition = CameraPosition::BottomRight;
            else if (val == "bl" || val == "bottom-left") cfg.cameraPosition = CameraPosition::BottomLeft;
            else if (val == "tr" || val == "top-right") cfg.cameraPosition = CameraPosition::TopRight;
            else if (val == "tl" || val == "top-left") cfg.cameraPosition = CameraPosition::TopLeft;
            else {
                std::cerr << "Invalid --camera-position: " << val << " (expected br|bl|tr|tl)\n";
                return 1;
            }
        } else if (a == "--camera-size") {
            if (!needVal(val)) return 1;
            if (val == "small") cfg.cameraSize = CameraSizePreset::Small;
            else if (val == "medium") cfg.cameraSize = CameraSizePreset::Medium;
            else if (val == "large") cfg.cameraSize = CameraSizePreset::Large;
            else {
                std::cerr << "Invalid --camera-size: " << val << " (expected small|medium|large)\n";
                return 1;
            }
        } else if (a == "--camera-mirror") {
            if (!needVal(val) || !ParseBoolFlag(val, cfg.cameraMirror)) {
                std::cerr << "Invalid --camera-mirror flag (expected 0|1)\n";
                return 1;
            }
        } else if (a == "--cursor") {
            if (!needVal(val) || !ParseBoolFlag(val, cfg.captureCursor)) {
                std::cerr << "Invalid --cursor flag (expected 0|1)\n";
                return 1;
            }
        } else if (a == "--audio-offset-ms") {
            if (!needVal(val)) return 1;
            cfg.audioOffsetMs = static_cast<int32_t>(std::strtol(val.c_str(), nullptr, 10));
        } else if (a == "--adapter") {
            if (!needVal(val)) return 1;
            cfg.adapterIndexOverride = static_cast<int32_t>(std::strtol(val.c_str(), nullptr, 10));
        } else if (a == "--duration") {
            if (!needVal(val)) return 1;
            char* endp = nullptr;
            durationSec = std::strtod(val.c_str(), &endp);
            if (!endp || *endp != '\0') {
                std::cerr << "Invalid --duration value: " << val << "\n";
                return 1;
            }
        } else if (a == "--pause-at") {
            if (!needVal(val)) return 1;
            pauseAtSec = std::strtod(val.c_str(), nullptr);
        } else if (a == "--pause-duration") {
            if (!needVal(val)) return 1;
            pauseDurSec = std::strtod(val.c_str(), nullptr);
        } else if (a == "--output") {
            if (!needVal(cfg.outputPath)) return 1;
        } else {
            std::cerr << "Unknown option: " << a << "\n";
            PrintUsage();
            return 1;
        }
    }

    if (listDisplays) return PrintDisplays();
    if (listWindows) return PrintWindows();
    if (listAudio) return PrintAudioDevices();
    if (listCameras) return PrintCameras();
    if (checkEncoders) return PrintEncoders(cfg.adapterIndexOverride);
    if (!verifyPath.empty()) return RunVerifyCommand(verifyPath);
    if (!clipProbePath.empty()) return RunClipProbeCommand(clipProbePath);
    if (!clipInputPath.empty()) {
        return RunClipExportCommand(clipInputPath, clipOutputPath, clipStartSec, clipEndSec, hasClipStart, hasClipEnd);
    }
    if (!exportProjectPath.empty()) {
        ProjectExportOptions expOpts{};
        expOpts.cancelFlag = &g_stopRequested;
        if (compOverrides.anySet) {
            auto mRes = ReadProjectManifest(exportProjectPath);
            CompositorSettings base = mRes.Ok()
                ? ResolveEffectiveProjectCompositor(mRes.value).settings
                : CompositorSettings{};
            expOpts.useCompositorOverride = true;
            expOpts.compositorOverride = compOverrides.ApplyTo(base);
        }
        ProjectExportResult exp = ExportProjectToMp4(exportProjectPath, exportMp4Path, &expOpts);
        if (!exp.success) {
            std::cerr << "Export project failed [" << ToString(exp.error.code) << "]: " << exp.error.message << "\n";
            return 1;
        }
        std::cout << "EXPORT_MP4 success=1 path=" << exp.outputPath
                  << " size=" << exp.fileSizeBytes
                  << " copiedOnly=" << (exp.videoCopiedOnly ? 1 : 0)
                  << " composited=" << (exp.compositorApplied ? 1 : 0) << "\n";
        for (const auto& w : exp.warnings) {
            std::cout << "EXPORT_WARNING " << w << "\n";
        }
        return 0;
    }
    if (!previewProjectPath.empty()) {
        auto mRes = ReadProjectManifest(previewProjectPath);
        if (!mRes.Ok()) {
            std::cerr << "Preview frame failed [" << ToString(mRes.error.code) << "]: " << mRes.error.message << "\n";
            return 1;
        }
        const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(mRes.value);
        CompositorSettings eff = compOverrides.anySet
            ? compOverrides.ApplyTo(resolved.settings)
            : resolved.settings;
        const CompositorSettings* overridePtr = compOverrides.anySet ? &eff : nullptr;
        ProjectPreviewFrameResult pr = RenderProjectPreviewFrame(
            previewProjectPath, extractAtSec, overridePtr, &g_stopRequested);
        if (!pr.success) {
            std::cerr << "Preview frame failed [" << ToString(pr.error.code) << "]: " << pr.error.message << "\n";
            return 1;
        }
        ErrorInfo saveErr = SaveBgraBufferToPng(pr.bgraPixels.data(), pr.width, pr.height, previewPngPath);
        if (!saveErr.Ok()) {
            std::cerr << "Save preview PNG failed: " << saveErr.message << "\n";
            return 1;
        }
        std::cout << "PREVIEW_FRAME success=1 path=" << previewPngPath
                  << " width=" << pr.width
                  << " height=" << pr.height
                  << " atSec=" << std::fixed << std::setprecision(3) << pr.timestampSec
                  << " hwGpu=" << (pr.usedHardwareGpu ? 1 : 0) << "\n";
        for (const auto& w : pr.warnings) {
            std::cout << "PREVIEW_WARNING " << w << "\n";
        }
        return 0;
    }
    if (!projectInfoPath.empty()) {
        auto openRes = OpenProjectPackage(projectInfoPath);
        if (!openRes.Ok()) {
            std::cerr << "Project info failed [" << ToString(openRes.error.code) << "]: " << openRes.error.message << "\n";
            return 1;
        }
        const ProjectManifest& m = openRes.value;
        const ResolvedProjectCompositor effComp = ResolveEffectiveProjectCompositor(m);
        std::cout << "PROJECT_INFO schema=" << m.schemaVersion
                  << " name=" << m.name
                  << " width=" << m.width
                  << " height=" << m.height
                  << " fps=" << m.fps
                  << " codec=" << m.videoCodec
                  << " tracks=" << m.tracks.size()
                  << " markers=" << m.markers.size()
                  << " recovered=" << (m.recovered ? 1 : 0)
                  << " keyHints=" << ((m.keyHintsEnabled || m.recordKeysAndHints) ? 1 : 0)
                  << " legacyCaptureMissing=" << (effComp.legacyCaptureMetadataMissing ? 1 : 0)
                  << " cursorEnabled=" << (effComp.settings.cursorEnabled ? 1 : 0)
                  << " cursorSmooth=" << ToString(effComp.settings.smoothPreset)
                  << " cursorScale=" << std::fixed << std::setprecision(2) << effComp.settings.cursorScale
                  << " clickEffect=" << ToString(effComp.settings.clickEffect) << "\n";
        if (!effComp.notice.empty()) {
            std::cout << "PROJECT_NOTICE " << effComp.notice << "\n";
        }
        for (const auto& t : m.tracks) {
            std::cout << "PROJECT_TRACK id=" << t.id
                      << " type=" << ToString(t.type)
                      << " path=" << t.path
                      << " codec=" << t.codec
                      << " enabled=" << (t.enabled ? 1 : 0)
                      << " cursorMode=" << t.cursorMode << "\n";
        }
        return 0;
    }
    if (recoverList || recoverAll || !recoverSessionId.empty()) {
        const std::string recoveryDir = recoveryDirOverride.empty()
            ? GetRecoveryDirUtf8()
            : recoveryDirOverride;
        size_t corruptJournalCount = 0;
        std::vector<std::string> corruptDiagnostics;
        auto scanRes = ScanUnfinishedSessions(recoveryDir, &corruptJournalCount, &corruptDiagnostics);
        if (!scanRes.Ok()) {
            std::cerr << "Recovery scan failed [" << ToString(scanRes.error.code) << "]: " << scanRes.error.message << "\n";
            return 1;
        }
        if (corruptJournalCount > 0) {
            std::cerr << "Recovery warning: " << corruptJournalCount
                      << " corrupt/unreadable recovery journal(s) were skipped.\n";
            for (const auto& line : corruptDiagnostics) {
                std::cerr << "RECOVERY_CORRUPT " << line << "\n";
            }
        }
        if (recoverList) {
            std::cout << "RECOVERY_FOUND count=" << scanRes.value.size()
                      << " corrupt=" << corruptJournalCount << "\n";
            for (const auto& j : scanRes.value) {
                std::cout << "RECOVERY_SESSION id=" << j.sessionId
                          << " project=" << (j.projectMode ? 1 : 0)
                          << " state=" << ToString(j.state)
                          << " output=" << j.outputPath << "\n";
            }
            return 0;
        }
        bool anyFailed = false;
        bool foundRequested = recoverSessionId.empty();
        for (const auto& j : scanRes.value) {
            if (!recoverSessionId.empty() && j.sessionId != recoverSessionId) {
                continue;
            }
            foundRequested = true;
            RecoverSessionResult rr = RecoverUnfinishedSession(recoveryDir, j);
            std::cout << "RECOVERY_RESULT id=" << j.sessionId
                      << " success=" << (rr.success ? 1 : 0)
                      << " final=" << rr.finalPath
                      << " truncatedBytes=" << rr.truncatedBytes
                      << " keptBytes=" << rr.keptBytes
                      << " fragments=" << rr.completeFragments;
            if (!rr.success) {
                std::cout << " error=" << rr.error.message;
                anyFailed = true;
            }
            std::cout << "\n";
            for (const auto& warning : rr.warnings) {
                std::cout << "RECOVERY_WARNING id=" << j.sessionId << " " << warning << "\n";
            }
        }
        if (!foundRequested) {
            std::cerr << "Recovery session not found: " << recoverSessionId << "\n";
            return 1;
        }
        return anyFailed ? 1 : 0;
    }
    if (!extractMp4Path.empty()) {
        ErrorInfo err = ExtractMp4FrameToPng(extractMp4Path, extractPngPath, extractAtSec);
        if (!err.Ok()) {
            std::cerr << "Extract frame failed: " << err.message << "\n";
            return 1;
        }
        std::cout << "Extracted frame PNG: " << extractPngPath << "\n";
        return 0;
    }

    // Validate arguments before touching hardware/Media Foundation.
    ErrorInfo durationErr = ValidateRecordDuration(durationSec);
    if (!durationErr.Ok()) {
        std::cerr << "Invalid --duration: " << durationErr.message << "\n";
        return 1;
    }
    if (hasAudioAppPidArg && explicitAudioSourceSystem) {
        std::cerr << "Error: --audio-app-pid cannot be combined with --audio-source system.\n";
        return 1;
    }
    if (hasAudioAppPidArg && explicitSystemAudioOff) {
        std::cerr << "Error: --audio-app-pid cannot be combined with --system-audio 0.\n";
        return 1;
    }
    if (cfg.audioSource == AudioSourceMode::SelectedApp && cfg.audioAppPid == 0) {
        std::cerr << "Error: --audio-source app requires --audio-app-pid <pid>.\n";
        return 1;
    }
    ErrorInfo cfgErr = ValidateRecordingConfig(cfg);
    if (!cfgErr.Ok()) {
        std::cerr << "Invalid arguments [" << ToString(cfgErr.code) << "]: " << cfgErr.message << "\n";
        return 1;
    }
    if (cfg.compactHevc && cfg.codec != VideoCodec::Hevc) {
        std::cerr << "Invalid arguments: --compact-hevc requires --codec hevc.\n";
        return 1;
    }

    // Reject duplicate output paths instead of silently overwriting an existing clip.
    {
        const std::string resolvedOut = IsProjectRecordingMode(cfg)
            ? ResolveProjectOutputPath(cfg.outputPath, "")
            : ResolveOutputFilePath(cfg.outputPath, "");
        ErrorInfo pathErr = ValidateOutputPathAvailable(resolvedOut, false);
        if (!pathErr.Ok()) {
            std::cerr << "Invalid --output: " << pathErr.message << "\n";
            return 1;
        }
    }

    ScreenRecorder recorder;
    std::atomic<bool> sourceClosed{false};

    RecorderCallbacks cbs{};
    cbs.onStateChanged = [](RecorderState s) {
        std::cout << "[State] -> " << ToString(s) << "\n";
    };
    cbs.onWarning = [](const std::string& w) {
        std::cout << "[Warning] " << w << "\n";
    };
    cbs.onError = [](const ErrorInfo& e) {
        std::cerr << "[Error] (" << ToString(e.code) << ") " << e.message << "\n";
    };
    cbs.onSourceClosed = [&](const std::string& reason) {
        std::cout << "[SourceClosed] " << reason << "\n";
        sourceClosed.store(true);
    };
    cbs.onMicDisconnected = [&]() {
        std::cout << "[MicDisconnected] Microphone disconnected during recording.\n";
    };
    recorder.SetCallbacks(std::move(cbs));

    std::cout << "=== Starting MortalSC Recording ===\n";
    ErrorInfo startErr = recorder.Start(cfg);
    if (!startErr.Ok()) {
        std::cerr << "Start failed [" << ToString(startErr.code) << "]: " << startErr.message << "\n";
        return 2;
    }

    const RecordingStats initStats = recorder.GetStats();
    std::cout << "Mode=" << ToString(cfg.mode)
              << " | Output=" << initStats.outputWidth << "x" << initStats.outputHeight << "@" << initStats.fps << "fps"
              << " | Codec=" << ToString(initStats.activeCodec)
              << " (" << initStats.encoderName << ", HW=" << (initStats.hardwareAccelerated ? "yes" : "no") << ")"
              << " | GPU[" << initStats.adapterIndex << "]=" << initStats.adapterName
              << " | Quality=" << ToString(cfg.quality)
              << " | Bitrate=" << initStats.targetBitrateMbps << "Mbps"
              << " | GOP=" << initStats.gopSize << "\n";
    const bool audioFallback = !initStats.loopbackFallbackReason.empty();
    if (audioFallback) {
        std::cout << "Audio: Source=" << ToString(AudioSourceMode::System)
                  << " (fallback from " << ToString(cfg.audioSource) << ")"
                  << " | FallbackReason=" << initStats.loopbackFallbackReason;
    } else {
        std::cout << "Audio: Source=" << ToString(cfg.audioSource);
        if (cfg.audioSource == AudioSourceMode::SelectedApp) {
            std::cout << " (PID=" << initStats.audioTargetPid << ")";
        }
    }
    std::cout << " | System=" << (initStats.loopbackActive ? initStats.loopbackDevice : initStats.loopbackStatus)
              << " | Mic=" << (initStats.micActive ? initStats.micDevice : initStats.micStatus)
              << " | MicGain=" << std::fixed << std::setprecision(2) << cfg.microphoneGain << "\n";
    {
        const double audioMbps = (cfg.enableSystemAudio || cfg.enableMicrophone)
            ? kDefaultAacAudioBitrateMbps : 0.0;
        const bool compactApplied = cfg.compactHevc && initStats.activeCodec == VideoCodec::Hevc;
        const SpaceEstimate est = EstimateRecordingSpace(
            initStats.outputWidth, initStats.outputHeight, initStats.fps,
            cfg.quality, initStats.activeCodec, compactApplied,
            cfg.bitrateMbpsOverride, audioMbps);
        std::cout << "Space Estimate: " << FormatSpaceEstimateText(est)
                  << " (video=" << est.videoBitrateMbps << " Mbps, audio="
                  << std::fixed << std::setprecision(2) << est.audioBitrateMbps
                  << " Mbps, compactHevc=" << (compactApplied ? "on" : "off") << ")\n";
    }
    if (cfg.mode == CaptureMode::Camera) {
        std::cout << "Camera Only: " << (initStats.cameraDevice.empty() ? "(default)" : initStats.cameraDevice)
                  << " | source=" << initStats.cameraSourceWidth << "x" << initStats.cameraSourceHeight
                  << " | requestedTier=" << ToString(cfg.cameraTier)
                  << " | actualTier=" << ToString(initStats.cameraTier)
                  << " | mirror=" << (cfg.cameraMirror ? "on" : "off") << "\n";
    } else if (cfg.enableCamera) {
        std::cout << "Camera PiP: " << (initStats.cameraDevice.empty() ? "(default)" : initStats.cameraDevice)
                  << " | tier=" << ToString(initStats.cameraTier)
                  << " | pos=" << ToString(cfg.cameraPosition)
                  << " size=" << ToString(cfg.cameraSize)
                  << " mirror=" << (cfg.cameraMirror ? "on" : "off") << "\n";
    }

    bool didPause = false;
    bool isPaused = false;
    auto pauseStartWall = std::chrono::steady_clock::now();

    while (!g_stopRequested.load() && !sourceClosed.load()) {
        const RecordingStats cur = recorder.GetStats();
        if (!isPaused && pauseAtSec > 0.0 && !didPause && cur.activeDurationSec >= pauseAtSec) {
            if (recorder.Pause().Ok()) {
                didPause = true;
                isPaused = true;
                pauseStartWall = std::chrono::steady_clock::now();
                std::cout << "Paused at active=" << std::fixed << std::setprecision(2)
                          << cur.activeDurationSec << "s for " << pauseDurSec << "s...\n";
            }
        }
        if (isPaused) {
            const double pausedElapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - pauseStartWall).count();
            if (pausedElapsed >= pauseDurSec) {
                if (recorder.Resume().Ok()) {
                    isPaused = false;
                    std::cout << "Resumed recording.\n";
                }
            }
        }
        if (!isPaused && cur.activeDurationSec >= durationSec) {
            break;
        }
        Sleep(40);
    }

    RecordingResult res = recorder.Stop();

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "\n=== Recording Summary ===\n";
    std::cout << "Success:          " << (res.success ? "YES" : "NO") << "\n";
    if (!res.error.Ok()) {
        std::cout << "Error:            [" << ToString(res.error.code) << "] " << res.error.message << "\n";
    }
    std::cout << "Output File:      " << res.outputPath << "\n";
    std::cout << "File Size:        " << res.fileSizeBytes << " bytes ("
              << (static_cast<double>(res.fileSizeBytes) / (1024.0 * 1024.0)) << " MB)\n";
    std::cout << "Recording Mode:   project=" << (res.projectMode ? 1 : 0)
              << " minimal=" << (res.minimalMode ? 1 : 0)
              << " journal=" << res.recoveryJournalId << "\n";
    if (res.projectMode) {
        std::cout << "Project Path:     " << res.projectPath << "\n";
        std::cout << "Screen Track:     " << res.screenTrackPath << "\n";
        std::cout << "Mouse Events:     " << res.mouseEventsPath << "\n";
        std::cout << "Key Events:       " << (res.keyEventsPath.empty() ? "(disabled)" : res.keyEventsPath) << "\n";
    } else if (!res.primaryMp4Path.empty()) {
        std::cout << "Primary MP4:      " << res.primaryMp4Path << "\n";
    }
    std::cout << "Frame Intervals:  samples=" << res.stats.frameIntervalSamples
              << " P50=" << res.stats.frameIntervalP50Ms << "ms"
              << " P90=" << res.stats.frameIntervalP90Ms << "ms"
              << " P95=" << res.stats.frameIntervalP95Ms << "ms"
              << " P99=" << res.stats.frameIntervalP99Ms << "ms"
              << " max=" << res.stats.frameIntervalMaxMs << "ms\n";
    std::cout << "Input Events:     mouse=" << res.stats.mouseEventsWritten
              << " keys=" << res.stats.keyEventsWritten
              << " suppressed=" << res.stats.keyEventsSuppressed
              << " keyHints=" << (res.stats.keyHintsEnabled ? 1 : 0) << "\n";
    std::cout << "Active Duration:  " << res.stats.activeDurationSec << " s (Wall: " << res.stats.wallDurationSec << " s)\n";
    std::cout << "Video Frames:     arrived=" << res.stats.framesArrived
              << " encoded=" << res.stats.framesEncoded
              << " duplicated=" << res.stats.framesDuplicated
              << " dropped=" << res.stats.framesDropped
              << " skippedPaused=" << res.stats.framesSkippedPaused
              << " writeErrors=" << res.stats.writeErrors << "\n";
    if (res.stats.activeDurationSec > 0.0) {
        std::cout << "Encoded Avg FPS:  " << (static_cast<double>(res.stats.framesEncoded) / res.stats.activeDurationSec) << "\n";
    }
    std::cout << "Quality:          " << ToString(cfg.quality)
              << " | GOP=" << res.stats.gopSize
              << " | AudioSource=";
    if (!res.stats.loopbackFallbackReason.empty()) {
        std::cout << ToString(AudioSourceMode::System)
                  << " (fallback from " << ToString(res.stats.audioSource) << ")";
    } else {
        std::cout << ToString(res.stats.audioSource);
    }
    std::cout << " | TargetPID=" << res.stats.audioTargetPid
              << " | TargetExited=" << (res.stats.audioTargetExited ? "yes" : "no") << "\n";
    std::cout << "Audio Written:    chunks=" << res.stats.audioChunksWritten
              << " frames=" << res.stats.audioFramesWritten
              << " | LoopbackStatus=" << res.stats.loopbackStatus
              << " | MicStatus=" << res.stats.micStatus;
    if (!res.stats.loopbackFallbackReason.empty()) {
        std::cout << " | FallbackReason=" << res.stats.loopbackFallbackReason;
    }
    std::cout << "\n";
    if (cfg.mode == CaptureMode::Camera) {
        std::cout << "Camera Only:      device=" << res.stats.cameraDevice
                  << " source=" << res.stats.cameraSourceWidth << "x" << res.stats.cameraSourceHeight
                  << " tier=" << ToString(res.stats.cameraTier)
                  << " captured=" << res.stats.cameraFramesCaptured
                  << " dropped=" << res.stats.cameraFramesDropped
                  << " fps=" << res.stats.cameraFps << "\n";
    } else if (cfg.enableCamera) {
        std::cout << "Camera PiP:       device=" << res.stats.cameraDevice
                  << " tier=" << ToString(res.stats.cameraTier)
                  << " captured=" << res.stats.cameraFramesCaptured
                  << " dropped=" << res.stats.cameraFramesDropped
                  << " fps=" << res.stats.cameraFps << "\n";
    }
    if (!res.warnings.empty()) {
        std::cout << "Warnings (" << res.warnings.size() << "):\n";
        for (const auto& w : res.warnings) {
            std::cout << "  - " << w << "\n";
        }
    }

    return res.success ? 0 : 3;
}
