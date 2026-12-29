#include "mortalsc/app_paths.h"
#include "mortalsc/camera_capture.h"
#include "mortalsc/camera_tiers.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/config.h"
#include "mortalsc/cursor_motion.h"
#include "mortalsc/device_enumerator.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/media_cache.h"
#include "mortalsc/mp4_verifier.h"
#include "mortalsc/project.h"
#include "mortalsc/recorder.h"
#include "mortalsc/recovery.h"
#include "mortalsc/space_estimate.h"
#include "mortalsc/timeline_export.h"
#include "mortalsc/types.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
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

        << "v0.8 Timeline Editing (edits edit_timeline.json inside the package; project.json is never touched):\n"
        << "  mortalsc-cli --timeline-info <project.mortalsc>\n"
        << "      exit 0 = loadable, structurally valid, every media file present; 1 = package / edit_timeline.json unreadable;\n"
        << "      2 = loaded but invalid (TIMELINE_INFO valid=0) or media missing (missingFiles>0). The TIMELINE_INFO line\n"
        << "      appended by --project-info is informational only (exit 0 unless the package itself cannot be opened).\n"
        << "  mortalsc-cli --timeline-split <project.mortalsc> --clip-id <id> --at-sec <sec>\n"
        << "  mortalsc-cli --timeline-trim <project.mortalsc> --clip-id <id> --side <before|after> --at-sec <sec>\n"
        << "  mortalsc-cli --timeline-delete <project.mortalsc> (--clip-id <id> | --range <start>-<end>)\n"
        << "  mortalsc-cli --timeline-merge <project.mortalsc> [--clip-id <id>]   (no id: merge every mergeable pair)\n"
        << "  mortalsc-cli --timeline-freeze <project.mortalsc> --clip-id <id> --at-sec <sec> --duration <sec>\n"
        << "  mortalsc-cli --timeline-black <project.mortalsc> --at-sec <sec> --duration <sec>\n"
        << "  mortalsc-cli --timeline-speed <project.mortalsc> --clip-id <id> --speed <1-100>\n"
        << "  mortalsc-cli --timeline-import <project.mortalsc> --media <path.mp4|pkg.mortalsc> [--import-mode copy|reference] [--at-sec <sec>]\n"
        << "  mortalsc-cli --timeline-relink <project.mortalsc> --source-id <id> --media <path.mp4>\n"
        << "  --clip-id <id>                  Target clip id (see --timeline-info)\n"
        << "  --source-id <id>                Target source id (see --timeline-info)\n"
        << "  --side <before|after>           Ripple-trim side: remove [start, at) or [at, end)\n"
        << "  --at-sec <sec>                  Output-timeline position in seconds (default: end for --timeline-import)\n"
        << "  --duration <sec>                Freeze / black segment length in seconds\n"
        << "  --speed <1-100>                 Clip playback speed multiplier\n"
        << "  --range [<start>]-[<end>]       Output range in seconds; either end may be omitted (1- = from 1 s to the end)\n"
        << "  --import-mode <copy|reference>  Copy media into the package (default: copy) or reference it in place\n"
        << "  --media <path>                  Media file (or .mortalsc package) to import / relink to\n"
        << "  --dry-run                       Apply the edit and print the result without saving edit_timeline.json\n"
        << "  Time values accept seconds (1.5), mm:ss (01:30.5) or hh:mm:ss (01:02:03.5).\n\n"

        << "v0.9 Camera Motion (edits edit_timeline.json like the v0.8 commands; --dry-run applies):\n"
        << "  mortalsc-cli --timeline-auto-zoom <project.mortalsc> [options]\n"
        << "      Replaces the automatic zoom clips with clips generated from the recorded left clicks of\n"
        << "      the primary screen (clusters of clicks, dead-zone debounce, hold after the last click).\n"
        << "      Manual zoom clips are kept. exit 0 = applied / saved; 1 = invalid arguments or failure.\n"
        << "  --auto-zoom-clear                Remove every automatic zoom clip instead of generating\n"
        << "  --auto-zoom-zoom <1-6>           Zoom factor of the generated clips (default: 2.5)\n"
        << "  --auto-zoom-gap <ms>             Cluster gap: a later click starts a new cluster (default: 800)\n"
        << "  --auto-zoom-deadzone <px>        Canvas pixels below which a click is absorbed as debounce (default: 48)\n"
        << "  --auto-zoom-hold <ms>            How long the zoom holds after the last click (default: 1200)\n"
        << "  --auto-zoom-easing <easing>      linear | quad | cubic | quint | spring | bezier (default: spring)\n"
        << "  --auto-zoom-hold-mode <mode>     hold | slowpush (default: hold)\n"
        << "  mortalsc-cli --timeline-motion <project.mortalsc> (--motion-add-zoom | --motion-add-3d |\n"
        << "      --motion-remove <id> | --motion-copy <zoom|3d>:<id> (--motion-paste-at <sec> | --motion-paste-attrs <zoom|3d>:<id>) |\n"
        << "      --motion-settings) [options] [--dry-run]\n"
        << "  --motion-add-zoom                Add a manual zoom clip at --at-sec (default: 0) with --duration (default: 2 s)\n"
        << "  --motion-add-3d                  Add a 3D perspective clip (flat -> pose) at --at-sec with --duration\n"
        << "  --motion-zoom <1-6 | 0.5-4>      Zoom factor (Auto-Zoom clip / 3D clip, see the command)\n"
        << "  --motion-focus <x,y>             Focus anchor in source-normalized coordinates 0..1 (default: 0.5,0.5)\n"
        << "  --motion-easing <easing>         linear | quad | cubic | quint | spring | bezier\n"
        << "  --motion-hold-mode <mode>        hold | slowpush (zoom clips)\n"
        << "  --motion-push-zoom <1-1.5>       SlowPush end multiplier (default: 1.12)\n"
        << "  --motion-pitch <deg>             3D pitch, -45..45 (positive: top edge tilts away)\n"
        << "  --motion-yaw <deg>               3D yaw, -45..45 (positive: right edge tilts away)\n"
        << "  --motion-roll <deg>              3D roll, -45..45 (positive: clockwise)\n"
        << "  --motion-perspective <0-1>       3D perspective strength (0 = orthographic, default: 0.5)\n"
        << "  --motion-offset <x,y>            3D viewport offset, -1..1 of the viewport size (default: 0,0)\n"
        << "  --motion-settings                Apply the track-wide effect options given on the command line\n"
        << "  --motion-parallax <0|1>          Mouse-follow micro-parallax on/off\n"
        << "  --motion-parallax-strength <deg> Maximum parallax tilt at the picture corners, 0-15 (default: 6)\n"
        << "  --motion-vignette <0|1>          Vignette on/off\n"
        << "  --motion-vignette-strength <0-1> Vignette strength (default: 0.35)\n"
        << "  --motion-blur <0|1>              Multi-subframe motion blur on/off\n"
        << "  --motion-blur-subframes <2-8>    Motion blur samples per frame (default: 4; bounded by the GPU tier)\n"
        << "  --motion-blur-shutter <0-1>      Shutter: fraction of the frame interval (default: 0.5)\n"
        << "  --motion-dof <0|1>               Shallow depth of field on/off (hardware GPU only)\n"
        << "  --motion-dof-strength <0-1>      Depth of field strength (default: 0.5)\n"
        << "  --motion-edge-inset <0-0.25>     Edge-safe focus inset of min(source w, h) (default: 0.02)\n"
        << "  mortalsc-cli --timeline-opening <project.mortalsc> (--opening-preset | --opening-duration | --opening-stagger |\n"
        << "      --opening-screen | --opening-camera | --opening-poster) [options] [--dry-run]\n"
        << "  --opening-preset <preset>        none | gather | slide | light3d (default: keep; none = no opening)\n"
        << "  --opening-duration <sec>         Total opening duration, 0-10 s (0 = no opening)\n"
        << "  --opening-stagger <sec>          Camera delay after the screen, 0-10 s (default: keep)\n"
        << "  --opening-screen <0|1>           Animate the screen picture (default: 1)\n"
        << "  --opening-camera <0|1>           Animate the camera picture-in-picture (default: 1)\n"
        << "  --opening-poster <0|1>           First-frame poster decal of the screen (default: 0)\n"
        << "  Output lines: TIMELINE_AUTO_ZOOM / TIMELINE_MOTION / TIMELINE_OPENING ok=1 saved=<0|1> ...\n\n"

        << "v0.8 Timeline Export (--timeline-export <project.mortalsc> <output.mp4> [options]; compositor options apply):\n"
        << "  --export-resolution <preset>    original | 1080p | 1440p | 4k (default: original)\n"
        << "  --export-fps <30|60>            Output frame rate (default: 30)\n"
        << "  --export-codec <h264|hevc>      Output video codec (default: h264)\n"
        << "  --export-quality <tier>         compact | high | master (default: high)\n"
        << "  --export-bitrate <mbps>         Explicit video bitrate in Mbps, integer 1-200 (omit for automatic)\n"
        << "  --export-range <start>-<end>    Export only this output range in seconds (either end may be omitted)\n"
        << "  --export-audio <0|1>            Include audio (default: 1)\n"
        << "  --export-camera <0|1>           Include camera picture-in-picture (default: 1)\n"
        << "  --export-motion <0|1>           Render the v0.9 camera motion track; 0 exports the flat v0.8 look (default: 1)\n"
        << "  --estimate-only                 Print the size estimate only; no media is opened or written\n\n"

        << "v0.8 Media Analysis (waveform / thumbnails, cached under <profile>\\.mortalsc\\cache):\n"
        << "  mortalsc-cli --waveform <media> (--waveform-out <png> | --waveform-csv <csv>)\n"
        << "  --waveform-out <png>            Render the peak envelope to a PNG\n"
        << "  --waveform-csv <csv>            Write index,timeSec,min,max,rms rows\n"
        << "  --waveform-width <px>           PNG width (default: 1200)\n"
        << "  --waveform-height <px>          PNG height (default: 200)\n"
        << "  --waveform-bins <n>             Envelope bins per second of media (default: 50)\n"
        << "  mortalsc-cli --thumbnails <media> --thumbnails-out <dir>\n"
        << "  --thumbnails-out <dir>          Write thumb_NNN.png files into this directory\n"
        << "  --thumbnails-width <px>         Thumbnail width (default: 160)\n"
        << "  --thumbnails-count <n>          Number of evenly spaced thumbnails (default: 20)\n\n"

        << "Exit codes: 0 success | 1 invalid arguments or failure | 2 clip export failure | 3 recording failure | 4 cancelled\n\n"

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

// "x,y" with two strict finite decimals (e.g. "--motion-focus 0.5,0.5").
bool ParseDoublePair(const std::string& val, double& outX, double& outY) {
    const size_t comma = val.find(',');
    if (comma == std::string::npos) {
        return false;
    }
    return ParseDoubleStrict(val.substr(0, comma), outX) && ParseDoubleStrict(val.substr(comma + 1), outY);
}

// Accepts seconds ("90", "1.5"), mm:ss ("01:30.5") or hh:mm:ss ("01:02:03.5").
bool ParseTimestampSec(const std::string& val, double& out) {
    std::vector<std::string> fields;
    size_t start = 0;
    for (size_t i = 0; i <= val.size(); ++i) {
        if (i == val.size() || val[i] == ':') {
            fields.push_back(val.substr(start, i - start));
            start = i + 1;
        }
    }
    if (fields.empty() || fields.size() > 3) {
        return false;
    }
    double total = 0.0;
    for (size_t f = 0; f + 1 < fields.size(); ++f) {
        uint32_t part = 0;
        if (!ParseUInt32Strict(fields[f], part)) {
            return false;
        }
        total = (total + static_cast<double>(part)) * 60.0;
    }
    double sec = 0.0;
    if (!ParseDoubleStrict(fields.back(), sec) || sec < 0.0 || (fields.size() > 1 && sec >= 60.0)) {
        return false;
    }
    out = total + sec;
    return std::isfinite(out) && out >= 0.0;
}

// "[start]-[end]" in seconds; either side may be omitted (0 / open end).
bool ParseRangeSec(const std::string& val, double& startSec, double& endSec, bool& hasEnd) {
    const size_t dash = val.find('-');
    if (dash == std::string::npos || val.empty()) {
        return false;
    }
    const std::string startText = val.substr(0, dash);
    const std::string endText = val.substr(dash + 1);
    if (startText.empty() && endText.empty()) {
        return false;
    }
    startSec = 0.0;
    endSec = 0.0;
    hasEnd = !endText.empty();
    if (!startText.empty() && !ParseTimestampSec(startText, startSec)) {
        return false;
    }
    if (hasEnd && !ParseTimestampSec(endText, endSec)) {
        return false;
    }
    return !hasEnd || endSec >= startSec;
}

int64_t SecTo100ns(double sec) {
    return static_cast<int64_t>(std::llround(sec * 1e7));
}

// A .mortalsc package directory, also accepted when project.json is given directly.
std::string ResolvePackageDirUtf8(const std::string& pathUtf8) {
    std::error_code ec;
    const std::filesystem::path p = PathFromUtf8(pathUtf8);
    if (std::filesystem::is_regular_file(p, ec)) {
        return PathToUtf8(p.parent_path());
    }
    return pathUtf8;
}

std::string FormatSec3(double sec) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(3) << sec;
    return os.str();
}

// Compact number for CLI messages / detail lines (3 decimals, trailing zeros trimmed).
std::string FormatNum(double v) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(3) << v;
    std::string s = os.str();
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return s;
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

// ---------------------------------------------------------------------------
// v0.8 timeline editing / export / media analysis commands
// ---------------------------------------------------------------------------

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
};

// Machine-readable summary line (also appended by --project-info). `filePresent`
// describes the state the caller is reporting (an edit that is about to be saved
// already counts as persisted).
std::string TimelineInfoLine(const EditTimeline& tl, const std::vector<ErrorInfo>& problems,
                             const std::vector<ErrorInfo>& fileProblems, bool filePresent) {
    std::ostringstream os;
    os << "TIMELINE_INFO clips=" << tl.clips.size()
       << " sources=" << tl.sources.size()
       << " markers=" << tl.markers.size()
       << " durationSec=" << FormatSec3(static_cast<double>(tl.Duration100ns()) / 1e7)
       << " derivedFromProject=" << (tl.derivedFromLegacyProject ? 1 : 0)
       << " editTimelineFile=" << (filePresent ? 1 : 0)
       << " valid=" << (problems.empty() ? 1 : 0)
       << " missingFiles=" << fileProblems.size()
       // v0.9 camera motion (appended; earlier fields keep their positions)
       << " motionZooms=" << tl.motion.zooms.size()
       << " motionAuto=" << [&] {
              size_t n = 0;
              for (const auto& z : tl.motion.zooms) n += z.automatic ? 1 : 0;
              return n;
          }()
       << " motion3d=" << tl.motion.clips3d.size()
       << " opening=" << ToString(tl.motion.opening.preset)
       << " motionActive=" << (IsMotionIdentity(tl.motion) ? 0 : 1);
    return os.str();
}

// Human-readable timeline listing plus one machine-readable TIMELINE_INFO line.
// `filePresent` = auto-detect when omitted (see TimelineInfoLine).
// Returns false when the timeline is structurally invalid or a source is missing.
bool PrintTimelineInfo(const std::string& packageDirUtf8, const EditTimeline& tl, int filePresent = -1) {
    const std::vector<ErrorInfo> problems = ValidateEditTimeline(tl);
    const std::vector<ErrorInfo> fileProblems = ValidateEditSourceFiles(tl, packageDirUtf8);
    const bool persisted = filePresent < 0 ? HasEditTimelineFile(packageDirUtf8) : (filePresent != 0);
    std::cout << std::fixed << std::setprecision(3);
    std::cout << "=== MortalSC Edit Timeline ===\n";
    std::cout << "Package:        " << packageDirUtf8 << "\n";
    std::cout << "Timeline File:  " << (persisted
              ? std::string(kEditTimelineFileName) : std::string("(none; derived from project.json as a single clip)")) << "\n";
    std::cout << "Duration:       " << FormatSec3(static_cast<double>(tl.Duration100ns()) / 1e7)
              << " s | Clips: " << tl.clips.size() << " | Sources: " << tl.sources.size()
              << " | Markers: " << tl.markers.size() << "\n";
    std::cout << "Validation:     " << (problems.empty() ? "PASS" : "FAIL") << "\n";
    for (const auto& p : problems) {
        std::cout << "  - " << p.message << "\n";
    }
    std::cout << "Sources:\n";
    for (const auto& s : tl.sources) {
        std::cout << "  " << s.id << " [" << ToString(s.kind) << "] " << s.path
                  << " | " << s.width << "x" << s.height << "@" << s.fps
                  << " | " << FormatSec3(static_cast<double>(s.duration100ns) / 1e7) << " s"
                  << " | video=" << (s.videoCodec.empty() ? "-" : s.videoCodec)
                  << " audio=" << (s.hasAudio ? (s.audioCodec.empty() ? "yes" : s.audioCodec) : "none")
                  << " | " << (s.external ? "external" : "in-package")
                  << (s.displayName.empty() ? "" : " | '" + s.displayName + "'") << "\n";
    }
    std::cout << "Clips:\n";
    for (size_t i = 0; i < tl.clips.size(); ++i) {
        const EditClip& c = tl.clips[i];
        std::cout << "  #" << i << " [" << ToString(c.kind) << "] " << c.id
                  << " " << FormatSec3(static_cast<double>(c.timelineStart100ns) / 1e7) << " - "
                  << FormatSec3(static_cast<double>(c.TimelineEnd100ns()) / 1e7)
                  << " (" << FormatSec3(static_cast<double>(c.duration100ns) / 1e7) << " s)";
        if (c.kind != EditClipKind::Black) {
            std::cout << " | " << c.sourceId << " in " << FormatSec3(static_cast<double>(c.sourceIn100ns) / 1e7);
            if (c.kind == EditClipKind::Media) {
                std::cout << " out " << FormatSec3(static_cast<double>(c.sourceOut100ns) / 1e7)
                          << " speed " << std::setprecision(2) << c.speed << "x" << std::setprecision(3);
            } else {
                std::cout << " (frozen)";
            }
        }
        if (!c.label.empty()) std::cout << " | '" << c.label << "'";
        std::cout << "\n";
    }
    if (!tl.markers.empty()) {
        std::cout << "Markers:\n";
        for (const auto& m : tl.markers) {
            std::cout << "  " << m.id << " @ " << FormatSec3(static_cast<double>(m.timeline100ns) / 1e7) << " s"
                      << (m.label.empty() ? "" : " '" + m.label + "'")
                      << (m.color.empty() ? "" : " " + m.color) << "\n";
        }
    }
    // v0.9 camera motion track
    std::cout << "Motion:         " << FormatMotionSummary(tl.motion) << "\n";
    if (!tl.motion.zooms.empty()) {
        std::cout << "Zoom Clips:\n";
        for (const auto& z : tl.motion.zooms) {
            std::cout << "  " << z.id << " " << FormatSec3(static_cast<double>(z.start100ns) / 1e7) << " - "
                      << FormatSec3(static_cast<double>(z.End100ns()) / 1e7)
                      << " (" << FormatSec3(static_cast<double>(z.duration100ns) / 1e7) << " s)"
                      << std::setprecision(2)
                      << " | zoom " << z.zoom << "x focus (" << z.focusX << ", " << z.focusY << ")"
                      << " | " << ToString(z.easing)
                      << (z.easing == MotionEasing::Spring
                          ? " d=" + std::to_string(z.easingParams.springDampingRatio)
                          : (z.easing == MotionEasing::Bezier
                              ? " (" + std::to_string(z.easingParams.bezierX1) + "," + std::to_string(z.easingParams.bezierY1) +
                                "," + std::to_string(z.easingParams.bezierX2) + "," + std::to_string(z.easingParams.bezierY2) + ")"
                              : std::string()))
                      << " | " << ToString(z.holdMode)
                      << (z.holdMode == ZoomHoldMode::SlowPush ? " x" + std::to_string(z.pushZoom) : std::string())
                      << " | in " << FormatSec3(static_cast<double>(z.transitionIn100ns) / 1e7)
                      << " s out " << FormatSec3(static_cast<double>(z.transitionOut100ns) / 1e7) << " s"
                      << (z.automatic ? " | automatic" : " | manual")
                      << (z.label.empty() ? "" : " | '" + z.label + "'") << std::setprecision(3) << "\n";
        }
    }
    if (!tl.motion.clips3d.empty()) {
        std::cout << "3D Clips:\n";
        for (const auto& c : tl.motion.clips3d) {
            std::cout << "  " << c.id << " " << FormatSec3(static_cast<double>(c.start100ns) / 1e7) << " - "
                      << FormatSec3(static_cast<double>(c.End100ns()) / 1e7)
                      << " (" << FormatSec3(static_cast<double>(c.duration100ns) / 1e7) << " s)"
                      << " | " << c.keyframes.size() << " keyframes"
                      << " | in " << FormatSec3(static_cast<double>(c.transitionIn100ns) / 1e7)
                      << " s out " << FormatSec3(static_cast<double>(c.transitionOut100ns) / 1e7) << " s";
            for (const auto& k : c.keyframes) {
                std::cout << std::setprecision(1)
                          << "\n      @" << FormatSec3(static_cast<double>(k.time100ns) / 1e7) << " s"
                          << " pitch " << k.values.pitchDeg << " yaw " << k.values.yawDeg
                          << " roll " << k.values.rollDeg << " persp " << k.values.perspective
                          << " zoom " << k.values.zoom
                          << " offset (" << k.values.offsetX << ", " << k.values.offsetY << ")"
                          << " -> " << ToString(k.easing);
            }
            std::cout << std::setprecision(3) << (c.label.empty() ? "" : " | '" + c.label + "'") << "\n";
        }
    }
    if (IsMotionIdentity(tl.motion)) {
        std::cout << "              (none; v0.8 flat look)\n";
    }
    if (!fileProblems.empty()) {
        std::cout << "Source Files:\n";
        for (const auto& p : fileProblems) {
            std::cout << "  MISSING " << p.message << "\n";
        }
    }
    std::cout << TimelineInfoLine(tl, problems, fileProblems, persisted) << "\n";
    return problems.empty() && fileProblems.empty();
}

int RunTimelineInfoCommand(const std::string& packagePath) {
    const std::string dir = ResolvePackageDirUtf8(packagePath);
    Result<EditTimeline> tl = LoadEditTimeline(dir);
    if (!tl.Ok()) {
        std::cerr << "Timeline info failed [" << ToString(tl.error.code) << "]: " << tl.error.message << "\n";
        return 1;
    }
    // Exit contract: 0 = valid and complete, 2 = loaded but structurally invalid
    // or with missing media (details are in the listing / TIMELINE_INFO line),
    // 1 = the package or edit_timeline.json could not be read at all.
    if (!PrintTimelineInfo(dir, tl.value)) {
        std::cerr << "Timeline info: timeline is invalid or media is missing (see TIMELINE_INFO valid= / missingFiles= above).\n";
        return 2;
    }
    return 0;
}

struct TimelineEditArgs {
    std::string op;             // split | trim | delete | merge | freeze | black | speed | import | relink
    std::string packagePath;
    std::string clipId;
    bool hasClipId = false;
    std::string sourceId;
    std::string mediaPath;
    ImportMediaMode importMode = ImportMediaMode::Copy;
    bool hasAt = false;
    double atSec = 0.0;
    bool hasDuration = false;
    double durationSec = 0.0;
    bool hasSpeed = false;
    double speed = 0.0;
    EditTrimSide side = EditTrimSide::Before;
    bool hasSide = false;
    bool hasRange = false;
    double rangeStartSec = 0.0;
    double rangeEndSec = 0.0;
    bool hasRangeEnd = false;   // false = open end (delete through the timeline end)
    bool dryRun = false;
};

int RunTimelineEditCommand(const TimelineEditArgs& ed) {
    auto require = [](bool ok, const std::string& message) {
        if (!ok) std::cerr << "Error: " << message << "\n";
        return ok;
    };
    if (ed.op == "split" && !require(ed.hasClipId && ed.hasAt, "--timeline-split requires --clip-id <id> and --at-sec <sec>.")) return 1;
    if (ed.op == "trim" && !require(ed.hasClipId && ed.hasSide && ed.hasAt, "--timeline-trim requires --clip-id <id>, --side before|after and --at-sec <sec>.")) return 1;
    if (ed.op == "delete" && !require(ed.hasClipId != ed.hasRange, "--timeline-delete requires either --clip-id <id> or --range <start>-<end>.")) return 1;
    if (ed.op == "freeze" && !require(ed.hasClipId && ed.hasAt && ed.hasDuration, "--timeline-freeze requires --clip-id <id>, --at-sec <sec> and --duration <sec>.")) return 1;
    if (ed.op == "black" && !require(ed.hasAt && ed.hasDuration, "--timeline-black requires --at-sec <sec> and --duration <sec>.")) return 1;
    if ((ed.op == "freeze" || ed.op == "black") &&
        !require(std::isfinite(ed.durationSec) && ed.durationSec > 0.0 &&
                 SecTo100ns(ed.durationSec) >= kEditMinClipDuration100ns &&
                 SecTo100ns(ed.durationSec) <= kEditMaxClipDuration100ns,
                 "Invalid --duration for --timeline-" + ed.op + " (expected a positive length up to 12 h): " + FormatSec3(ed.durationSec))) {
        return 1;
    }
    if (ed.op == "speed" && !require(ed.hasClipId && ed.hasSpeed, "--timeline-speed requires --clip-id <id> and --speed <1-100>.")) return 1;
    if (ed.op == "import" && !require(!ed.mediaPath.empty(), "--timeline-import requires --media <path>.")) return 1;
    if (ed.op == "relink" && !require(!ed.sourceId.empty() && !ed.mediaPath.empty(), "--timeline-relink requires --source-id <id> and --media <path>.")) return 1;

    const std::string dir = ResolvePackageDirUtf8(ed.packagePath);
    Result<EditTimeline> loaded = LoadEditTimeline(dir);
    if (!loaded.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(loaded.error.code) << "]: " << loaded.error.message << "\n";
        return 1;
    }
    const EditTimeline& tl = loaded.value;
    Result<EditTimeline> next = Result<EditTimeline>::Failure(ErrorCode::RuntimeError, "unhandled edit operation");
    std::string detail;

    if (ed.op == "split") {
        next = SplitClip(tl, ed.clipId, SecTo100ns(ed.atSec));
    } else if (ed.op == "trim") {
        next = RippleTrimClip(tl, ed.clipId, ed.side, SecTo100ns(ed.atSec));
    } else if (ed.op == "delete") {
        // An open-ended --range (<start>-) deletes through the timeline end.
        const int64_t rangeStart = SecTo100ns(ed.rangeStartSec);
        const int64_t rangeEnd = ed.hasRangeEnd ? SecTo100ns(ed.rangeEndSec) : tl.Duration100ns();
        next = ed.hasClipId
            ? RippleDeleteClip(tl, ed.clipId)
            : RippleDeleteRange(tl, rangeStart, rangeEnd);
        if (!ed.hasClipId) {
            detail = " deletedRange=" + FormatSec3(static_cast<double>(rangeStart) / 1e7) + "-" +
                     FormatSec3(static_cast<double>(rangeEnd) / 1e7) + (ed.hasRangeEnd ? "" : " (open end)");
        }
    } else if (ed.op == "merge") {
        if (ed.hasClipId) {
            auto it = std::find_if(tl.clips.begin(), tl.clips.end(),
                [&](const EditClip& c) { return c.id == ed.clipId; });
            if (it == tl.clips.end()) {
                std::cerr << "Error: --timeline-merge: clip id not found: " << ed.clipId << "\n";
                return 1;
            }
            if (it + 1 == tl.clips.end()) {
                std::cerr << "Error: --timeline-merge: clip " << ed.clipId << " is the last clip; there is no following clip to merge with.\n";
                return 1;
            }
            next = MergeClips(tl, ed.clipId, (it + 1)->id);
        } else {
            size_t merged = 0;
            next = MergeAllAdjacentClips(tl, &merged);
            detail = " merged=" + std::to_string(merged);
        }
    } else if (ed.op == "freeze") {
        next = InsertFreezeFrame(tl, ed.clipId, SecTo100ns(ed.atSec), SecTo100ns(ed.durationSec));
    } else if (ed.op == "black") {
        next = InsertBlack(tl, SecTo100ns(ed.atSec), SecTo100ns(ed.durationSec));
    } else if (ed.op == "speed") {
        next = SetClipSpeed(tl, ed.clipId, ed.speed);
    } else if (ed.op == "import") {
        ImportMediaRequest req;
        req.packageDirUtf8 = dir;
        req.mediaPathUtf8 = ed.mediaPath;
        req.mode = ed.importMode;
        req.atTimeline100ns = ed.hasAt ? SecTo100ns(ed.atSec) : -1;
        Result<ImportMediaOutcome> imp = ImportMedia(tl, req, &g_stopRequested);
        if (!imp.Ok()) {
            std::cerr << "Timeline import failed [" << ToString(imp.error.code) << "]: " << imp.error.message << "\n";
            return imp.error.code == ErrorCode::Cancelled ? 4 : 1;
        }
        next = Result<EditTimeline>::Success(imp.value.timeline);
        detail = " newSource=" + imp.value.sourceId + " newClip=" + imp.value.clipId +
                 " copied=" + std::to_string(imp.value.copied ? 1 : 0) + " storedPath=" + imp.value.storedPathUtf8;
    } else if (ed.op == "relink") {
        next = RelinkSource(tl, ed.sourceId, ed.mediaPath, dir, &g_stopRequested);
        detail = " relinked=" + ed.sourceId;
    }

    if (!next.Ok()) {
        std::cerr << "Timeline edit (--timeline-" << ed.op << ") failed [" << ToString(next.error.code) << "]: "
                  << next.error.message << "\n";
        return next.error.code == ErrorCode::Cancelled ? 4 : 1;
    }

    // The listing reflects the state after the edit; when the edit is saved the
    // timeline is no longer the derived single-clip view of a legacy project.
    EditTimeline result = next.value;
    if (!ed.dryRun) result.derivedFromLegacyProject = false;
    PrintTimelineInfo(dir, result, ed.dryRun ? -1 : 1);

    if (ed.dryRun) {
        std::cout << "TIMELINE_EDIT op=" << ed.op << " ok=1 saved=0 (dry run)" << detail << "\n";
        return 0;
    }
    ErrorInfo saveErr = SaveEditTimeline(dir, result);
    if (!saveErr.Ok()) {
        std::cerr << "Save edit_timeline.json failed [" << ToString(saveErr.code) << "]: " << saveErr.message << "\n";
        return 1;
    }
    std::cout << "TIMELINE_EDIT op=" << ed.op << " ok=1 saved=1 file=" << EditTimelinePathUtf8(dir) << detail << "\n";
    return 0;
}

// ---------------------------------------------------------------------------
// v0.9 camera motion commands: Auto-Zoom from the recorded clicks, motion clip
// copy / paste / remove / settings and the opening sequence. All of them edit
// edit_timeline.json with the same contract as the v0.8 edit commands (pure
// core operation -> listing -> atomic save, or --dry-run).
// ---------------------------------------------------------------------------

struct AutoZoomArgs {
    std::string packagePath;
    bool clear = false;
    double zoom = 2.5;
    double gapMs = 800.0;
    double deadzonePx = 48.0;
    double holdMs = 1200.0;
    MotionEasing easing = MotionEasing::Spring;
    ZoomHoldMode holdMode = ZoomHoldMode::Hold;
    bool dryRun = false;
};

// Loads the mouse event track of the package and remaps it onto the output
// clock (the same events the exporter's click overlay uses). A missing track
// or file yields no events; false only when the file cannot be read.
bool LoadOutputClockMouseEvents(
    const std::string& dir,
    const ProjectManifest& manifest,
    const EditTimeline& tl,
    std::vector<MouseEventRecord>& out)
{
    const ProjectTrack* mouseTrack = FindProjectTrack(manifest, ProjectTrackType::MouseEvents);
    if (mouseTrack && !mouseTrack->enabled) return true;
    const std::filesystem::path mousePath = PathFromUtf8(dir) / PathFromUtf8(
        (mouseTrack && !mouseTrack->path.empty()) ? mouseTrack->path : std::string("events/mouse.jsonl"));
    std::error_code ec;
    if (!std::filesystem::is_regular_file(mousePath, ec)) return true;
    Result<std::vector<MouseEventRecord>> ev = LoadMouseEventsJsonl(PathToUtf8(mousePath), &g_stopRequested);
    if (!ev.Ok()) {
        std::cerr << "Mouse events load failed [" << ToString(ev.error.code) << "]: " << ev.error.message << "\n";
        return false;
    }
    out = RemapMouseEventsToOutputClock(tl, ev.value);
    return true;
}

// Validates the edited timeline and prints the listing. Returns 0 when the
// result may be saved, otherwise 1 (problems already reported).
int ReportEditedTimeline(const std::string& dir, const EditTimeline& result) {
    const std::vector<ErrorInfo> problems = ValidateEditTimeline(result);
    for (const auto& p : problems) {
        std::cerr << "Error: edit result is invalid [" << ToString(p.code) << "]: " << p.message << "\n";
    }
    if (!problems.empty()) return 1;
    PrintTimelineInfo(dir, result);
    return 0;
}

int RunTimelineAutoZoomCommand(const AutoZoomArgs& az) {
    const std::string dir = ResolvePackageDirUtf8(az.packagePath);
    Result<EditTimeline> loaded = LoadEditTimeline(dir);
    if (!loaded.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(loaded.error.code) << "]: " << loaded.error.message << "\n";
        return 1;
    }
    EditTimeline result = loaded.value;
    std::string detail;

    if (az.clear) {
        size_t removed = 0;
        std::vector<ZoomClip> kept;
        kept.reserve(result.motion.zooms.size());
        for (const ZoomClip& z : result.motion.zooms) {
            if (z.automatic) ++removed;
            else kept.push_back(z);
        }
        result.motion.zooms = std::move(kept);
        detail = " cleared=" + std::to_string(removed);
    } else {
        const EditMediaSource* primary = result.PrimaryScreenSource();
        if (!primary) {
            std::cerr << "Error: --timeline-auto-zoom: the timeline has no screen source to focus on.\n";
            return 1;
        }
        // Focus anchors are canvas -> source-normalized through the geometry of
        // the default export (original resolution, exporter letterbox rule).
        const Dimensions dims = ResolveTimelineExportDimensions(
            primary->width, primary->height, TimelineExportResolution::Original);
        const FittedRect letterbox = TimelineExportLetterboxRect(
            primary->width, primary->height, dims.width, dims.height);
        CursorCoordinateMapper mapper{};
        Result<ProjectManifest> m = ReadProjectManifest(dir);
        if (!m.Ok()) {
            std::cerr << "Project manifest read failed [" << ToString(m.error.code) << "]: " << m.error.message << "\n";
            return 1;
        }
        const ProjectTrack* screenTrack = FindProjectTrack(m.value, ProjectTrackType::Screen);
        if (screenTrack && screenTrack->hasCaptureMetadata) {
            mapper.captureOriginX = screenTrack->captureOriginX;
            mapper.captureOriginY = screenTrack->captureOriginY;
            mapper.captureWidth = screenTrack->captureWidth;
            mapper.captureHeight = screenTrack->captureHeight;
        } else if (screenTrack && screenTrack->width > 0 && screenTrack->height > 0) {
            mapper.captureWidth = screenTrack->width;
            mapper.captureHeight = screenTrack->height;
        } else {
            mapper.captureWidth = primary->width;
            mapper.captureHeight = primary->height;
        }
        mapper.outputWidth = dims.width;
        mapper.outputHeight = dims.height;

        std::vector<MouseEventRecord> events;
        if (!LoadOutputClockMouseEvents(dir, m.value, result, events)) return 1;

        AutoZoomOptions options{};
        options.zoom = az.zoom;
        options.clusterGap100ns = static_cast<int64_t>(std::llround(az.gapMs * 10'000.0));
        options.deadzonePx = az.deadzonePx;
        options.hold100ns = static_cast<int64_t>(std::llround(az.holdMs * 10'000.0));
        options.easing = az.easing;
        options.holdMode = az.holdMode;
        AutoZoomStats stats{};
        Result<EditTimeline> gen = GenerateAutoZoomClips(result, events, options, mapper, letterbox, &stats);
        if (!gen.Ok()) {
            std::cerr << "Auto-Zoom generation failed [" << ToString(gen.error.code) << "]: " << gen.error.message << "\n";
            return 1;
        }
        result = gen.value;
        detail = " clicks=" + std::to_string(stats.clicks) + " clusters=" + std::to_string(stats.clusters) +
                 " added=" + std::to_string(stats.clipsAdded) + " dropped=" + std::to_string(stats.clipsDropped) +
                 " outputClockEvents=" + std::to_string(events.size());
    }

    if (!az.dryRun) result.derivedFromLegacyProject = false;
    if (ReportEditedTimeline(dir, result) != 0) return 1;
    if (az.dryRun) {
        std::cout << "TIMELINE_AUTO_ZOOM ok=1 saved=0 (dry run)" << detail << "\n";
        return 0;
    }
    ErrorInfo saveErr = SaveEditTimeline(dir, result);
    if (!saveErr.Ok()) {
        std::cerr << "Save edit_timeline.json failed [" << ToString(saveErr.code) << "]: " << saveErr.message << "\n";
        return 1;
    }
    std::cout << "TIMELINE_AUTO_ZOOM ok=1 saved=1 file=" << EditTimelinePathUtf8(dir) << detail << "\n";
    return 0;
}

struct MotionArgs {
    std::string packagePath;
    std::string op;                 // add-zoom | add-3d | remove | copy | settings
    std::string pasteOp;            // paste-at | paste-attrs (together with --motion-copy)
    std::string removeId;
    std::string copyRef;            // "<zoom|3d>:<id>"
    std::string pasteAttrsRef;      // "<zoom|3d>:<id>"
    bool hasAt = false;
    double atSec = 0.0;
    bool hasDuration = false;
    double durationSec = 2.0;
    bool hasZoom = false;
    double zoom = 2.0;              // Auto-Zoom clip factor, or the 3D clip zoom
    bool hasFocus = false;
    double focusX = 0.5;
    double focusY = 0.5;
    MotionEasing easing = MotionEasing::Spring;
    bool hasHoldMode = false;
    ZoomHoldMode holdMode = ZoomHoldMode::Hold;
    double pushZoom = 1.12;
    double pitchDeg = 0.0;
    double yawDeg = 0.0;
    double rollDeg = 0.0;
    double perspective = 0.5;
    bool hasOffset = false;
    double offsetX = 0.0;
    double offsetY = 0.0;
    // --motion-settings: unset = keep the stored value
    std::optional<bool> parallax;
    std::optional<double> parallaxStrength;
    std::optional<bool> vignette;
    std::optional<double> vignetteStrength;
    std::optional<bool> blur;
    std::optional<int> blurSubframes;
    std::optional<double> blurShutter;
    std::optional<bool> dof;
    std::optional<double> dofStrength;
    std::optional<double> edgeInset;
    bool dryRun = false;
};

// Splits "<zoom|3d>:<id>" into its parts.
bool ParseMotionClipRef(const std::string& ref, MotionClipKind& kind, std::string& id) {
    const size_t colon = ref.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= ref.size()) {
        std::cerr << "Error: expected <zoom|3d>:<id> but got '" << ref << "'.\n";
        return false;
    }
    if (!ParseMotionClipKind(ref.substr(0, colon), kind)) {
        std::cerr << "Error: unknown motion clip kind in '" << ref << "' (expected zoom|3d).\n";
        return false;
    }
    id = ref.substr(colon + 1);
    return true;
}

// The clip of `kind` that starts at `at100ns` in `tl` (the clip a paste created).
std::string MotionClipIdAt(const EditTimeline& tl, MotionClipKind kind, int64_t at100ns) {
    if (kind == MotionClipKind::Zoom) {
        for (auto it = tl.motion.zooms.rbegin(); it != tl.motion.zooms.rend(); ++it) {
            if (it->start100ns == at100ns) return it->id;
        }
    } else {
        for (auto it = tl.motion.clips3d.rbegin(); it != tl.motion.clips3d.rend(); ++it) {
            if (it->start100ns == at100ns) return it->id;
        }
    }
    return std::string();
}

int RunTimelineMotionCommand(const MotionArgs& ma) {
    auto require = [](bool ok, const std::string& message) {
        if (!ok) std::cerr << "Error: " << message << "\n";
        return ok;
    };
    const int64_t duration100ns = SecTo100ns(ma.durationSec);
    if ((ma.op == "add-zoom" || ma.op == "add-3d") &&
        !require(std::isfinite(ma.durationSec) && duration100ns >= kMotionMinClipDuration100ns &&
                 duration100ns <= kMotionMaxClipDuration100ns,
                 "Invalid --duration for --motion-" + ma.op + " (expected a positive length up to 12 h): " + FormatSec3(ma.durationSec))) {
        return 1;
    }
    if (ma.op == "add-zoom") {
        if (ma.hasZoom && !require(ma.zoom >= kMotionMinZoom && ma.zoom <= kMotionMaxZoom,
                                   "Invalid --motion-zoom for a zoom clip (expected 1-6): " + FormatNum(ma.zoom))) return 1;
        if (!require(ma.pushZoom >= 1.0 && ma.pushZoom <= 1.5, "Invalid --motion-push-zoom (expected 1-1.5).")) return 1;
        if (!require(ma.focusX >= 0.0 && ma.focusX <= 1.0 && ma.focusY >= 0.0 && ma.focusY <= 1.0,
                     "Invalid --motion-focus (expected x,y in 0..1).")) return 1;
    }
    if (ma.op == "add-3d") {
        if (ma.hasZoom && !require(ma.zoom >= kMotionMin3dZoom && ma.zoom <= kMotionMax3dZoom,
                                   "Invalid --motion-zoom for a 3D clip (expected 0.5-4): " + FormatNum(ma.zoom))) return 1;
        const bool anglesOk = std::abs(ma.pitchDeg) <= kMotionMaxAngleDeg && std::abs(ma.yawDeg) <= kMotionMaxAngleDeg &&
                              std::abs(ma.rollDeg) <= kMotionMaxAngleDeg;
        if (!require(anglesOk && ma.perspective >= 0.0 && ma.perspective <= 1.0 &&
                     std::abs(ma.offsetX) <= kMotionMaxOffset && std::abs(ma.offsetY) <= kMotionMaxOffset,
                     "Invalid 3D pose (pitch/yaw/roll -45..45, --motion-perspective 0-1, --motion-offset -1..1).")) return 1;
    }
    if (!require(!ma.op.empty(),
                  "--timeline-motion requires one operation: --motion-add-zoom | --motion-add-3d | --motion-remove <id> | "
                  "--motion-copy <zoom|3d>:<id> | --motion-settings.")) {
        return 1;
    }
    if (ma.op == "remove" && !require(!ma.removeId.empty(), "--motion-remove requires <id>.")) return 1;
    if (ma.pasteOp == "paste-at" && !require(ma.hasAt, "--motion-paste-at requires <sec>.")) return 1;
    if (ma.pasteOp == "paste-attrs" && !require(!ma.pasteAttrsRef.empty(), "--motion-paste-attrs requires <zoom|3d>:<id>.")) return 1;
    if (ma.op == "copy") {
        if (!require(!ma.copyRef.empty(), "--motion-copy requires <zoom|3d>:<id>.")) return 1;
        if (!require(!ma.pasteOp.empty(), "--motion-copy needs --motion-paste-at <sec> or --motion-paste-attrs <zoom|3d>:<id>.")) return 1;
    } else if (!ma.pasteOp.empty()) {
        if (!require(false, "--motion-" + ma.pasteOp + " requires --motion-copy <zoom|3d>:<id>.")) return 1;
    }

    const std::string dir = ResolvePackageDirUtf8(ma.packagePath);
    Result<EditTimeline> loaded = LoadEditTimeline(dir);
    if (!loaded.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(loaded.error.code) << "]: " << loaded.error.message << "\n";
        return 1;
    }
    EditTimeline result = loaded.value;
    std::string detail;
    auto fail = [&](const Result<EditTimeline>& r) {
        std::cerr << "Motion edit (--motion-" << ma.op << ") failed [" << ToString(r.error.code) << "]: " << r.error.message << "\n";
        return 1;
    };

    if (ma.op == "add-zoom") {
        // A new manual clip = pasting a default clip with the requested look at
        // the requested position (the paste API assigns the fresh id).
        MotionClipboard cb{};
        cb.kind = MotionClipKind::Zoom;
        cb.zoom.id = "zoom-new";
        cb.zoom.zoom = ma.hasZoom ? ma.zoom : 2.0;
        cb.zoom.focusX = ma.focusX;
        cb.zoom.focusY = ma.focusY;
        cb.zoom.easing = ma.easing;
        cb.zoom.holdMode = ma.holdMode;
        cb.zoom.pushZoom = ma.pushZoom;
        cb.zoom.duration100ns = duration100ns;
        Result<EditTimeline> p = PasteMotionClip(result, cb, SecTo100ns(ma.atSec));
        if (!p.Ok()) return fail(p);
        detail = " newClip=" + MotionClipIdAt(p.value, MotionClipKind::Zoom, SecTo100ns(ma.atSec)) + " at=" + FormatSec3(ma.atSec);
        result = p.value;
    } else if (ma.op == "add-3d") {
        MotionClipboard cb{};
        cb.kind = MotionClipKind::ThreeD;
        Motion3dClip c{};
        c.id = "clip3d-new";
        c.duration100ns = duration100ns;
        c.transitionOut100ns = kMotionDefaultTransitionOut100ns;
        Motion3dKeyframe k0{};   // flat at the clip start
        k0.time100ns = 0;
        k0.easing = ma.easing;
        Motion3dKeyframe k1{};   // the requested pose at the clip end
        k1.time100ns = duration100ns;
        k1.values.pitchDeg = ma.pitchDeg;
        k1.values.yawDeg = ma.yawDeg;
        k1.values.rollDeg = ma.rollDeg;
        k1.values.perspective = ma.perspective;
        k1.values.zoom = ma.hasZoom ? ma.zoom : 1.0;
        k1.values.offsetX = ma.offsetX;
        k1.values.offsetY = ma.offsetY;
        k1.easing = ma.easing;
        c.keyframes = {k0, k1};
        cb.clip3d = c;
        Result<EditTimeline> p = PasteMotionClip(result, cb, SecTo100ns(ma.atSec));
        if (!p.Ok()) return fail(p);
        detail = " newClip=" + MotionClipIdAt(p.value, MotionClipKind::ThreeD, SecTo100ns(ma.atSec)) + " at=" + FormatSec3(ma.atSec);
        result = p.value;
    } else if (ma.op == "remove") {
        Result<EditTimeline> r = RemoveMotionClip(result, ma.removeId);
        if (!r.Ok()) return fail(r);
        result = r.value;
        detail = " removed=" + ma.removeId;
    } else if (ma.op == "copy") {
        MotionClipKind kind = MotionClipKind::Zoom;
        std::string srcId;
        if (!ParseMotionClipRef(ma.copyRef, kind, srcId)) return 1;
        Result<MotionClipboard> cb = CopyMotionClip(result, kind, srcId);
        if (!cb.Ok()) {
            std::cerr << "Motion copy failed [" << ToString(cb.error.code) << "]: " << cb.error.message << "\n";
            return 1;
        }
        if (ma.pasteOp == "paste-at") {
            Result<EditTimeline> p = PasteMotionClip(result, cb.value, SecTo100ns(ma.atSec));
            if (!p.Ok()) return fail(p);
            detail = " copied=" + ma.copyRef + " pasted=" + MotionClipIdAt(p.value, kind, SecTo100ns(ma.atSec)) +
                     " at=" + FormatSec3(ma.atSec);
            result = p.value;
        } else {
            MotionClipKind targetKind = MotionClipKind::Zoom;
            std::string targetId;
            if (!ParseMotionClipRef(ma.pasteAttrsRef, targetKind, targetId)) return 1;
            Result<EditTimeline> p = PasteMotionAttributesOnly(result, cb.value, targetKind, targetId);
            if (!p.Ok()) return fail(p);
            result = p.value;
            detail = " copied=" + ma.copyRef + " attributesTo=" + ma.pasteAttrsRef;
        }
    } else if (ma.op == "settings") {
        MotionTrack& mt = result.motion;
        std::vector<std::string> applied;
        auto applyFlag = [&](const char* name, bool& member, const std::optional<bool>& v) {
            if (!v) return;
            member = *v;
            applied.push_back(std::string(name) + "=" + (*v ? "1" : "0"));
        };
        auto applyNum = [&](const char* name, double& member, const std::optional<double>& v) {
            if (!v) return;
            member = *v;
            applied.push_back(std::string(name) + "=" + FormatNum(*v));
        };
        applyFlag("parallax", mt.parallax.enabled, ma.parallax);
        applyNum("parallaxStrength", mt.parallax.strengthDeg, ma.parallaxStrength);
        applyFlag("vignette", mt.vignette.enabled, ma.vignette);
        applyNum("vignetteStrength", mt.vignette.strength, ma.vignetteStrength);
        applyFlag("blur", mt.motionBlur.enabled, ma.blur);
        if (ma.blurSubframes) {
            mt.motionBlur.subframes = *ma.blurSubframes;
            applied.push_back("blurSubframes=" + std::to_string(*ma.blurSubframes));
        }
        applyNum("blurShutter", mt.motionBlur.shutter, ma.blurShutter);
        applyFlag("dof", mt.dof.enabled, ma.dof);
        applyNum("dofStrength", mt.dof.strength, ma.dofStrength);
        applyNum("edgeInset", mt.edgeSafeInset, ma.edgeInset);
        if (!require(!applied.empty(), "--motion-settings requires at least one --motion-parallax / -vignette / -blur / -dof / -edge-inset option.")) return 1;
        for (const std::string& a : applied) detail += " " + a;
    }

    if (!ma.dryRun) result.derivedFromLegacyProject = false;
    if (ReportEditedTimeline(dir, result) != 0) return 1;
    if (ma.dryRun) {
        std::cout << "TIMELINE_MOTION op=" << ma.op << (ma.pasteOp.empty() ? "" : "+" + ma.pasteOp)
                  << " ok=1 saved=0 (dry run)" << detail << "\n";
        return 0;
    }
    ErrorInfo saveErr = SaveEditTimeline(dir, result);
    if (!saveErr.Ok()) {
        std::cerr << "Save edit_timeline.json failed [" << ToString(saveErr.code) << "]: " << saveErr.message << "\n";
        return 1;
    }
    std::cout << "TIMELINE_MOTION op=" << ma.op << (ma.pasteOp.empty() ? "" : "+" + ma.pasteOp)
              << " ok=1 saved=1" << detail << " file=" << EditTimelinePathUtf8(dir) << "\n";
    return 0;
}

struct OpeningArgs {
    std::string packagePath;
    bool hasPreset = false;
    OpeningPreset preset = OpeningPreset::None;
    bool hasDuration = false;
    double durationSec = 0.0;
    bool hasStagger = false;
    double staggerSec = 0.0;
    std::optional<bool> animateScreen;
    std::optional<bool> animateCamera;
    std::optional<bool> showPoster;
    bool dryRun = false;
};

int RunTimelineOpeningCommand(const OpeningArgs& oa) {
    auto require = [](bool ok, const std::string& message) {
        if (!ok) std::cerr << "Error: " << message << "\n";
        return ok;
    };
    // Like --timeline-motion, the command needs an explicit change: without
    // any --opening-* option it would only rewrite edit_timeline.json with
    // the loaded (unchanged) settings.
    const bool anyOption = oa.hasPreset || oa.hasDuration || oa.hasStagger ||
        oa.animateScreen.has_value() || oa.animateCamera.has_value() || oa.showPoster.has_value();
    if (!require(anyOption,
                  "--timeline-opening requires at least one of --opening-preset | --opening-duration | --opening-stagger | "
                  "--opening-screen | --opening-camera | --opening-poster.")) return 1;
    const int64_t duration100ns = SecTo100ns(oa.durationSec);
    const int64_t stagger100ns = SecTo100ns(oa.staggerSec);
    if (oa.hasDuration &&
        !require(std::isfinite(oa.durationSec) && oa.durationSec >= 0.0 && duration100ns <= kMotionMaxOpeningDuration100ns,
                 "Invalid --opening-duration (expected 0-10 s): " + FormatSec3(oa.durationSec))) return 1;
    if (oa.hasStagger &&
        !require(std::isfinite(oa.staggerSec) && oa.staggerSec >= 0.0 && stagger100ns <= kMotionMaxOpeningDuration100ns,
                 "Invalid --opening-stagger (expected 0-10 s): " + FormatSec3(oa.staggerSec))) return 1;

    const std::string dir = ResolvePackageDirUtf8(oa.packagePath);
    Result<EditTimeline> loaded = LoadEditTimeline(dir);
    if (!loaded.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(loaded.error.code) << "]: " << loaded.error.message << "\n";
        return 1;
    }
    EditTimeline result = loaded.value;
    OpeningSettings& o = result.motion.opening;
    if (oa.hasPreset) o.preset = oa.preset;
    if (oa.hasDuration) o.duration100ns = duration100ns;
    if (oa.hasStagger) o.stagger100ns = stagger100ns;
    if (oa.animateScreen) o.animateScreen = *oa.animateScreen;
    if (oa.animateCamera) o.animateCamera = *oa.animateCamera;
    if (oa.showPoster) o.showPoster = *oa.showPoster;
    // Preset none / duration 0 means "no opening": nothing else is animated.
    if (o.preset == OpeningPreset::None || o.duration100ns == 0) {
        o.stagger100ns = 0;
        o.showPoster = false;
    }

    if (!oa.dryRun) result.derivedFromLegacyProject = false;
    if (ReportEditedTimeline(dir, result) != 0) return 1;
    std::ostringstream os;
    os << " preset=" << ToString(o.preset) << " durationSec=" << FormatSec3(static_cast<double>(o.duration100ns) / 1e7)
       << " staggerSec=" << FormatSec3(static_cast<double>(o.stagger100ns) / 1e7)
       << " screen=" << (o.animateScreen ? 1 : 0) << " camera=" << (o.animateCamera ? 1 : 0)
       << " poster=" << (o.showPoster ? 1 : 0);
    const std::string state = os.str();
    if (oa.dryRun) {
        std::cout << "TIMELINE_OPENING ok=1 saved=0 (dry run)" << state << "\n";
        return 0;
    }
    ErrorInfo saveErr = SaveEditTimeline(dir, result);
    if (!saveErr.Ok()) {
        std::cerr << "Save edit_timeline.json failed [" << ToString(saveErr.code) << "]: " << saveErr.message << "\n";
        return 1;
    }
    std::cout << "TIMELINE_OPENING ok=1 saved=1" << state << " file=" << EditTimelinePathUtf8(dir) << "\n";
    return 0;
}

enum class ArgParse { NotHandled, Ok, Error };

// v0.9 camera motion command-line options: the three commands, their
// sub-options and --export-motion. A separate parser (called from the main
// argument loop) so the loop's option chain stays within the compiler's
// nesting limit. `i` advances past consumed values.
ArgParse ParseMotionArgs(
    const std::string& a,
    const std::vector<std::string>& args,
    size_t& i,
    AutoZoomArgs& az,
    MotionArgs& ma,
    OpeningArgs& oa,
    std::vector<std::string>& autoZoomOnlyOptions,
    std::vector<std::string>& motionOnlyOptions,
    std::vector<std::string>& openingOnlyOptions,
    TimelineExportOptions& exportOpts,
    bool& exportOptsSet,
    std::vector<std::string>& exportOnlyOptions)
{
    std::string val;
    auto needVal = [&](std::string& out) -> bool {
        if (i + 1 >= args.size()) {
            std::cerr << "Missing value for option: " << a << "\n";
            return false;
        }
        out = args[++i];
        return true;
    };
    auto needValTmp = [&]() -> bool { return needVal(val); };
    auto boolFlag = [&](bool& out) -> bool {
        if (!needValTmp() || !ParseBoolFlag(val, out)) {
            std::cerr << "Invalid " << a << " flag (expected 0|1)\n";
            return false;
        }
        return true;
    };
    auto motionOp = [&](const char* op) -> bool {
        if (!ma.op.empty() && ma.op != op) {
            std::cerr << "Error: only one --timeline-motion operation per invocation (already have --motion-"
                      << ma.op << ").\n";
            return false;
        }
        ma.op = op;
        return true;
    };

    if (a == "--timeline-auto-zoom") {
        return needVal(az.packagePath) ? ArgParse::Ok : ArgParse::Error;
    }
    if (a == "--timeline-motion") {
        return needVal(ma.packagePath) ? ArgParse::Ok : ArgParse::Error;
    }
    if (a == "--timeline-opening") {
        return needVal(oa.packagePath) ? ArgParse::Ok : ArgParse::Error;
    }
    if (a == "--export-motion") {
        bool flag = true;
        if (!boolFlag(flag)) return ArgParse::Error;
        exportOpts.disableMotion = !flag;
        exportOptsSet = true;
        exportOnlyOptions.push_back(a);
        return ArgParse::Ok;
    }

    // ---- Auto-Zoom sub-options ----
    if (a.rfind("--auto-zoom-", 0) == 0) {
        const std::string sub = a.substr(std::string("--auto-zoom-").size());
        if (sub == "clear") {
            az.clear = true;
        } else if (sub == "zoom") {
            if (!needValTmp() || !ParseDoubleStrict(val, az.zoom) || az.zoom < kMotionMinZoom || az.zoom > kMotionMaxZoom) {
                std::cerr << "Invalid --auto-zoom-zoom value (expected 1-6): " << val << "\n";
                return ArgParse::Error;
            }
        } else if (sub == "gap") {
            if (!needValTmp() || !ParseDoubleStrict(val, az.gapMs) || az.gapMs < 0.0 || az.gapMs > 60000.0) {
                std::cerr << "Invalid --auto-zoom-gap value (expected 0-60000 ms): " << val << "\n";
                return ArgParse::Error;
            }
        } else if (sub == "deadzone") {
            if (!needValTmp() || !ParseDoubleStrict(val, az.deadzonePx) || az.deadzonePx < 0.0 || az.deadzonePx > 10000.0) {
                std::cerr << "Invalid --auto-zoom-deadzone value (expected 0-10000 px): " << val << "\n";
                return ArgParse::Error;
            }
        } else if (sub == "hold") {
            if (!needValTmp() || !ParseDoubleStrict(val, az.holdMs) || az.holdMs < 0.0 || az.holdMs > 60000.0) {
                std::cerr << "Invalid --auto-zoom-hold value (expected 0-60000 ms): " << val << "\n";
                return ArgParse::Error;
            }
        } else if (sub == "hold-mode") {
            if (!needValTmp() || !ParseZoomHoldMode(val, az.holdMode)) {
                std::cerr << "Invalid --auto-zoom-hold-mode (expected hold|slowpush): " << val << "\n";
                return ArgParse::Error;
            }
        } else if (sub == "easing") {
            if (!needValTmp() || !ParseMotionEasing(val, az.easing)) {
                std::cerr << "Invalid --auto-zoom-easing (expected linear|quad|cubic|quint|spring|bezier): " << val << "\n";
                return ArgParse::Error;
            }
        } else {
            return ArgParse::NotHandled;
        }
        autoZoomOnlyOptions.push_back(a);
        return ArgParse::Ok;
    }

    // ---- opening sub-options ----
    if (a.rfind("--opening-", 0) == 0) {
        const std::string sub = a.substr(std::string("--opening-").size());
        if (sub == "preset") {
            if (!needValTmp() || !ParseOpeningPreset(val, oa.preset)) {
                std::cerr << "Invalid --opening-preset (expected none|gather|slide|light3d): " << val << "\n";
                return ArgParse::Error;
            }
            oa.hasPreset = true;
        } else if (sub == "duration" || sub == "stagger") {
            double sec = 0.0;
            if (!needValTmp() || !ParseDoubleStrict(val, sec) || sec < 0.0 ||
                SecTo100ns(sec) > kMotionMaxOpeningDuration100ns) {
                std::cerr << "Invalid " << a << " value (expected 0-10 s): " << val << "\n";
                return ArgParse::Error;
            }
            if (sub == "duration") {
                oa.durationSec = sec;
                oa.hasDuration = true;
            } else {
                oa.staggerSec = sec;
                oa.hasStagger = true;
            }
        } else if (sub == "screen" || sub == "camera" || sub == "poster") {
            bool flag = true;
            if (!boolFlag(flag)) return ArgParse::Error;
            if (sub == "screen") oa.animateScreen = flag;
            else if (sub == "camera") oa.animateCamera = flag;
            else oa.showPoster = flag;
        } else {
            return ArgParse::NotHandled;
        }
        openingOnlyOptions.push_back(a);
        return ArgParse::Ok;
    }

    // ---- motion clip / settings sub-options ----
    if (a.rfind("--motion-", 0) != 0) return ArgParse::NotHandled;
    const std::string sub = a.substr(std::string("--motion-").size());

    if (sub == "add-zoom" || sub == "add-3d" || sub == "settings") {
        if (!motionOp(sub.c_str())) return ArgParse::Error;
    } else if (sub == "remove") {
        if (!motionOp("remove") || !needVal(ma.removeId)) return ArgParse::Error;
    } else if (sub == "copy") {
        if (!motionOp("copy") || !needVal(ma.copyRef)) return ArgParse::Error;
    } else if (sub == "paste-at" || sub == "paste-attrs") {
        if (sub == "paste-at") {
            if (!needValTmp() || !ParseTimestampSec(val, ma.atSec)) {
                std::cerr << "Invalid --motion-paste-at value (expected seconds, mm:ss or hh:mm:ss): " << val << "\n";
                return ArgParse::Error;
            }
            ma.hasAt = true;
        } else if (!needVal(ma.pasteAttrsRef)) {
            return ArgParse::Error;
        }
        if (!ma.pasteOp.empty() && ma.pasteOp != sub) {
            std::cerr << "Error: --motion-" << sub << " cannot be combined with --motion-" << ma.pasteOp << ".\n";
            return ArgParse::Error;
        }
        ma.pasteOp = sub;
    } else if (sub == "zoom") {
        if (!needValTmp() || !ParseDoubleStrict(val, ma.zoom) || !(ma.zoom > 0.0) || !std::isfinite(ma.zoom)) {
            std::cerr << "Invalid --motion-zoom value (expected a positive number): " << val << "\n";
            return ArgParse::Error;
        }
        ma.hasZoom = true;
    } else if (sub == "focus" || sub == "offset") {
        double x = 0.0;
        double y = 0.0;
        // Focus is source-normalized [0, 1] on both axes (negative values are
        // refused here, not only by the add-zoom command); 3D offset is ±1.
        const double lo = (sub == "focus") ? 0.0 : -kMotionMaxOffset;
        const double hi = (sub == "focus") ? 1.0 : kMotionMaxOffset;
        if (!needValTmp() || !ParseDoublePair(val, x, y) || x < lo || x > hi || y < lo || y > hi) {
            std::cerr << "Invalid " << a << " value (expected x,y in " << (sub == "focus" ? "0..1" : "-1..1") << "): " << val << "\n";
            return ArgParse::Error;
        }
        if (sub == "focus") {
            ma.focusX = x;
            ma.focusY = y;
            ma.hasFocus = true;
        } else {
            ma.offsetX = x;
            ma.offsetY = y;
            ma.hasOffset = true;
        }
    } else if (sub == "easing") {
        if (!needValTmp() || !ParseMotionEasing(val, ma.easing)) {
            std::cerr << "Invalid --motion-easing (expected linear|quad|cubic|quint|spring|bezier): " << val << "\n";
            return ArgParse::Error;
        }
    } else if (sub == "hold-mode") {
        if (!needValTmp() || !ParseZoomHoldMode(val, ma.holdMode)) {
            std::cerr << "Invalid --motion-hold-mode (expected hold|slowpush): " << val << "\n";
            return ArgParse::Error;
        }
        ma.hasHoldMode = true;
    } else if (sub == "push-zoom") {
        if (!needValTmp() || !ParseDoubleStrict(val, ma.pushZoom) || ma.pushZoom < 1.0 || ma.pushZoom > 1.5) {
            std::cerr << "Invalid --motion-push-zoom value (expected 1-1.5): " << val << "\n";
            return ArgParse::Error;
        }
    } else if (sub == "pitch" || sub == "yaw" || sub == "roll") {
        double deg = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, deg) || std::abs(deg) > kMotionMaxAngleDeg) {
            std::cerr << "Invalid " << a << " value (expected -45..45 degrees): " << val << "\n";
            return ArgParse::Error;
        }
        if (sub == "pitch") ma.pitchDeg = deg;
        else if (sub == "yaw") ma.yawDeg = deg;
        else ma.rollDeg = deg;
    } else if (sub == "perspective") {
        if (!needValTmp() || !ParseDoubleStrict(val, ma.perspective) || ma.perspective < 0.0 || ma.perspective > 1.0) {
            std::cerr << "Invalid --motion-perspective value (expected 0-1): " << val << "\n";
            return ArgParse::Error;
        }
    } else if (sub == "parallax" || sub == "vignette" || sub == "blur" || sub == "dof") {
        bool flag = true;
        if (!boolFlag(flag)) return ArgParse::Error;
        if (sub == "parallax") ma.parallax = flag;
        else if (sub == "vignette") ma.vignette = flag;
        else if (sub == "blur") ma.blur = flag;
        else ma.dof = flag;
    } else if (sub == "parallax-strength" || sub == "vignette-strength" || sub == "blur-shutter" ||
               sub == "dof-strength" || sub == "edge-inset") {
        double num = 0.0;
        bool ok = needValTmp() && ParseDoubleStrict(val, num) && num >= 0.0;
        if (ok) {
            if (sub == "parallax-strength") ok = num <= kMotionMaxParallaxDeg;
            else if (sub == "blur-shutter") ok = num > 0.0 && num <= 1.0;
            else if (sub == "dof-strength") ok = num > 0.0 && num <= 1.0;
            else if (sub == "edge-inset") ok = num <= kMotionMaxEdgeSafeInset;
            else ok = num <= 1.0; // vignette strength
        }
        if (!ok) {
            std::cerr << "Invalid " << a << " value: " << val << "\n";
            return ArgParse::Error;
        }
        if (sub == "parallax-strength") ma.parallaxStrength = num;
        else if (sub == "vignette-strength") ma.vignetteStrength = num;
        else if (sub == "blur-shutter") ma.blurShutter = num;
        else if (sub == "dof-strength") ma.dofStrength = num;
        else ma.edgeInset = num;
    } else if (sub == "blur-subframes") {
        uint32_t n = 0;
        if (!needValTmp() || !ParseUInt32Strict(val, n) ||
            n < static_cast<uint32_t>(kMotionMinMotionBlurSubframes) ||
            n > static_cast<uint32_t>(kMotionMaxMotionBlurSubframes)) {
            std::cerr << "Invalid --motion-blur-subframes value (expected 2-8): " << val << "\n";
            return ArgParse::Error;
        }
        ma.blurSubframes = static_cast<int>(n);
    } else {
        return ArgParse::NotHandled;
    }
    motionOnlyOptions.push_back(a);
    return ArgParse::Ok;
}

int RunTimelineExportCommand(
    const std::string& packagePath,
    const std::string& outputPath,
    TimelineExportOptions opts,
    bool estimateOnly,
    const CliCompositorOverrides& comp)
{
    if (outputPath.empty() && !estimateOnly) {
        std::cerr << "Error: --timeline-export requires <output.mp4> (or use --estimate-only).\n";
        return 1;
    }
    const std::string dir = ResolvePackageDirUtf8(packagePath);
    Result<EditTimeline> tl = LoadEditTimeline(dir);
    if (!tl.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(tl.error.code) << "]: " << tl.error.message << "\n";
        return 1;
    }
    if (comp.anySet) {
        Result<ProjectManifest> m = ReadProjectManifest(dir);
        CompositorSettings base = m.Ok() ? ResolveEffectiveProjectCompositor(m.value).settings : CompositorSettings{};
        opts.useCompositorOverride = true;
        opts.compositorOverride = comp.ApplyTo(base);
    }
    ErrorInfo optErr = ValidateTimelineExportOptions(opts, tl.value);
    const int64_t total100ns = tl.value.Duration100ns();
    if (!optErr.Ok() && (opts.rangeStart100ns >= total100ns ||
                         (opts.rangeEnd100ns >= 0 && opts.rangeEnd100ns > total100ns))) {
        // The core reports 100 ns units; rephrase the common case in seconds.
        std::cerr << "Invalid --export-range: " << FormatSec3(static_cast<double>(opts.rangeStart100ns) / 1e7) << " - "
                  << (opts.rangeEnd100ns >= 0 ? FormatSec3(static_cast<double>(opts.rangeEnd100ns) / 1e7) : std::string("end"))
                  << " s lies beyond the timeline (total " << FormatSec3(static_cast<double>(total100ns) / 1e7) << " s).\n";
        return 1;
    }
    if (!optErr.Ok()) {
        std::cerr << "Invalid export options [" << ToString(optErr.code) << "]: " << optErr.message << "\n";
        return 1;
    }
    const TimelineExportRange range = ResolveTimelineExportRange(tl.value, opts);
    std::cout << std::fixed << std::setprecision(3);

    if (estimateOnly) {
        Result<TimelineExportEstimate> est = EstimateTimelineExport(tl.value, opts);
        if (!est.Ok()) {
            std::cerr << "Export estimate failed [" << ToString(est.error.code) << "]: " << est.error.message << "\n";
            return 1;
        }
        const TimelineExportEstimate& e = est.value;
        std::cout << "=== MortalSC Timeline Export Estimate ===\n";
        std::cout << "Package:     " << dir << "\n";
        std::cout << "Range:       " << FormatSec3(static_cast<double>(range.start100ns) / 1e7) << " - "
                  << FormatSec3(static_cast<double>(range.end100ns) / 1e7) << " s\n";
        std::cout << "Output:      " << e.width << "x" << e.height << "@" << e.fps << " | " << ToString(e.codec)
                  << " | quality=" << ToString(e.quality) << "\n";
        std::cout << "Bitrate:     video=" << e.videoBitrateMbps << " Mbps | audio=" << e.audioKbps << " kbps"
                  << (e.hevcSpaceSaving ? " | HEVC space-saving" : "") << "\n";
        std::cout << "Size:        " << e.estimatedSizeBytes << " bytes ("
                  << (static_cast<double>(e.estimatedSizeBytes) / (1024.0 * 1024.0)) << " MB)\n";
        std::cout << "TIMELINE_ESTIMATE durationSec=" << FormatSec3(static_cast<double>(e.duration100ns) / 1e7)
                  << " width=" << e.width << " height=" << e.height << " fps=" << e.fps
                  << " codec=" << ToString(e.codec) << " quality=" << ToString(e.quality)
                  << " videoBitrateMbps=" << e.videoBitrateMbps << " audioKbps=" << e.audioKbps
                  << " estimatedSizeBytes=" << e.estimatedSizeBytes
                  << " hevcSpaceSaving=" << (e.hevcSpaceSaving ? 1 : 0)
                   << " motion=" << ((!opts.disableMotion && !IsMotionIdentity(tl.value.motion)) ? 1 : 0) << "\n";
        return 0;
    }

    std::cout << "=== MortalSC Timeline Export ===\n";
    std::cout << "Package:   " << dir << "\n";
    std::cout << "Output:    " << outputPath << "\n";
    std::cout << "Settings:  " << ToString(opts.resolution) << " " << opts.fps << " fps | " << ToString(opts.codec)
              << " | quality=" << ToString(opts.quality) << " | range " << FormatSec3(static_cast<double>(range.start100ns) / 1e7)
              << " - " << FormatSec3(static_cast<double>(range.end100ns) / 1e7) << " s\n";
    int lastPct = -1;
    opts.cancelFlag = &g_stopRequested;
    opts.progressCallback = [&](double p) {
        int pct = static_cast<int>(std::lround(p * 100.0));
        if (pct >= lastPct + 20 || pct == 100) {
            lastPct = pct;
            std::cout << "Progress: " << pct << "%\n";
        }
    };
    TimelineExportResult r = ExportEditTimelineToMp4(dir, tl.value, outputPath, &opts);
    for (const auto& w : r.warnings) {
        std::cout << "EXPORT_WARNING " << w << "\n";
    }
    if (!r.success) {
        std::cerr << "Timeline export " << (r.cancelled ? "cancelled" : "failed")
                  << " [" << ToString(r.error.code) << "]: " << r.error.message << "\n";
        return r.cancelled ? 4 : 1;
    }
    std::cout << "Result:    PASS\n";
    std::cout << "Size:      " << r.fileSizeBytes << " bytes ("
              << (static_cast<double>(r.fileSizeBytes) / (1024.0 * 1024.0)) << " MB)\n";
    std::cout << "Video:     " << r.estimate.width << "x" << r.estimate.height << "@" << r.estimate.fps
              << " | " << ToString(r.estimate.codec) << " | quality=" << ToString(r.estimate.quality)
              << " | " << r.estimate.videoBitrateMbps << " Mbps\n";
    std::cout << "Frames:    video=" << r.videoFramesWritten << " audio=" << r.audioFramesWritten
              << " | fastPath=" << (r.usedFastPath ? 1 : 0)
              << " | composited=" << (r.compositorApplied ? 1 : 0) << "\n";
    if (r.motionApplied) {
        std::cout << "Motion:    applied=1 frames=" << r.motionFrames
                  << " | supersample=" << r.motionSupersample << "x"
                  << " | maxSubframes=" << r.motionMaxSubframes
                  << " | poster=" << (r.posterCaptured ? 1 : 0) << "\n";
    }
    std::cout << "TIMELINE_EXPORT success=1 path=" << r.outputPath
              << " size=" << r.fileSizeBytes
              << " durationSec=" << FormatSec3(static_cast<double>(r.estimate.duration100ns) / 1e7)
              << " width=" << r.estimate.width << " height=" << r.estimate.height
              << " fps=" << r.estimate.fps << " codec=" << ToString(r.estimate.codec)
              << " quality=" << ToString(r.estimate.quality)
              << " videoBitrateMbps=" << r.estimate.videoBitrateMbps
              << " videoFrames=" << r.videoFramesWritten << " audioFrames=" << r.audioFramesWritten
              << " fastPath=" << (r.usedFastPath ? 1 : 0)
              << " composited=" << (r.compositorApplied ? 1 : 0)
              << " motion=" << (r.motionApplied ? 1 : 0)
              << " motionFrames=" << r.motionFrames
              << " supersample=" << r.motionSupersample
              << " maxSubframes=" << r.motionMaxSubframes
              << " poster=" << (r.posterCaptured ? 1 : 0) << "\n";
    return 0;
}

int RunWaveformCommand(
    const std::string& mediaPath,
    const std::string& outPng,
    const std::string& csvPath,
    uint32_t width,
    uint32_t height,
    uint32_t binsPerSecond)
{
    if (outPng.empty() && csvPath.empty()) {
        std::cerr << "Error: --waveform requires --waveform-out <png> and/or --waveform-csv <csv>.\n";
        return 1;
    }
    WaveformRequest req;
    req.pathUtf8 = mediaPath;
    req.binsPerSecond = binsPerSecond;
    MediaCache& cache = MediaCache::Shared();
    Result<WaveformEnvelope> env = cache.GetWaveform(req, &g_stopRequested);
    if (!env.Ok()) {
        std::cerr << "Waveform analysis failed [" << ToString(env.error.code) << "]: " << env.error.message << "\n";
        return env.error.code == ErrorCode::Cancelled ? 4 : 1;
    }
    const WaveformEnvelope& e = env.value;
    std::cout << std::fixed << std::setprecision(3);
    std::cout << "=== MortalSC Waveform Analysis ===\n";
    std::cout << "Media:      " << e.pathUtf8 << "\n";
    std::cout << "Audio:      " << e.sampleRate << " Hz " << e.channels << " ch | frames=" << e.decodedFrames
              << " | duration=" << FormatSec3(static_cast<double>(e.duration100ns) / 1e7) << " s\n";
    std::cout << "Envelope:   bins=" << e.BinCount() << " | binsPerSecond=" << e.binsPerSecond;
    if (e.binGroup > 1) {
        std::cout << " (merged " << e.binGroup << " -> " << static_cast<double>(e.binsPerSecond) / e.binGroup << "/s)";
    }
    std::cout << " | binDuration=" << FormatSec3(static_cast<double>(e.BinDuration100ns()) / 1e7)
              << " s | cache=" << (e.fromMemoryCache ? "memory" : (e.fromDiskCache ? "disk" : "extracted")) << "\n";
    if (!csvPath.empty()) {
        std::ofstream csv(PathFromUtf8(csvPath), std::ios::binary | std::ios::trunc);
        if (!csv) {
            std::cerr << "Error: cannot write --waveform-csv file: " << csvPath << "\n";
            return 1;
        }
        csv << "index,timeSec,min,max,rms\n";
        csv << std::fixed << std::setprecision(6);
        for (uint32_t i = 0; i < e.BinCount(); ++i) {
            csv << i << ',' << (static_cast<double>(e.BinStart100ns(i)) / 1e7) << ','
                << e.minValues[i] << ',' << e.maxValues[i] << ',' << e.rmsValues[i] << '\n';
        }
        csv.close();
        if (!csv) {
            std::cerr << "Error: writing --waveform-csv file failed: " << csvPath << "\n";
            return 1;
        }
    }
    if (!outPng.empty()) {
        std::vector<uint8_t> bgra = MediaCache::RenderWaveformBgra(e, width, height);
        if (bgra.empty()) {
            std::cerr << "Error: waveform rendering produced no image.\n";
            return 1;
        }
        ErrorInfo err = MediaCache::SaveBgraPng(bgra.data(), width, height, outPng);
        if (!err.Ok()) {
            std::cerr << "Save waveform PNG failed: " << err.message << "\n";
            return 1;
        }
    }
    std::cout << "WAVEFORM success=1 media=" << e.pathUtf8 << " bins=" << e.BinCount()
              << " durationSec=" << FormatSec3(static_cast<double>(e.duration100ns) / 1e7)
              << " sampleRate=" << e.sampleRate << " channels=" << e.channels
              << " fromCache=" << ((e.fromMemoryCache || e.fromDiskCache) ? 1 : 0)
              << " cacheDir=" << cache.CacheDirUtf8()
              << " png=" << outPng << " csv=" << csvPath << "\n";
    return 0;
}

int RunThumbnailsCommand(const std::string& mediaPath, const std::string& outDir, uint32_t width, uint32_t count) {
    if (outDir.empty()) {
        std::cerr << "Error: --thumbnails requires --thumbnails-out <dir>.\n";
        return 1;
    }
    ThumbnailRequest req;
    req.pathUtf8 = mediaPath;
    req.width = width;
    req.count = count;
    MediaCache& cache = MediaCache::Shared();
    Result<ThumbnailStrip> strip = cache.GetThumbnails(req, &g_stopRequested);
    if (!strip.Ok()) {
        std::cerr << "Thumbnail extraction failed [" << ToString(strip.error.code) << "]: " << strip.error.message << "\n";
        return strip.error.code == ErrorCode::Cancelled ? 4 : 1;
    }
    const ThumbnailStrip& s = strip.value;
    std::error_code ec;
    std::filesystem::create_directories(PathFromUtf8(outDir), ec);
    if (ec) {
        std::cerr << "Error: cannot create --thumbnails-out directory: " << outDir << " (" << ec.message() << ")\n";
        return 1;
    }
    std::cout << std::fixed << std::setprecision(3);
    std::cout << "=== MortalSC Thumbnail Extraction ===\n";
    std::cout << "Media:      " << s.pathUtf8 << "\n";
    std::cout << "Source:     " << s.sourceWidth << "x" << s.sourceHeight
              << " | duration=" << FormatSec3(static_cast<double>(s.duration100ns) / 1e7) << " s\n";
    std::cout << "Thumbnails: " << s.thumbs.size() << " x " << s.width << "x" << s.height
              << " | cache=" << (s.fromMemoryCache ? "memory" : (s.fromDiskCache ? "disk" : "extracted")) << "\n";
    for (size_t i = 0; i < s.thumbs.size(); ++i) {
        const ThumbnailImage& t = s.thumbs[i];
        std::ostringstream name;
        name << "thumb_" << std::setw(3) << std::setfill('0') << i << ".png";
        const std::string file = PathToUtf8(PathFromUtf8(outDir) / name.str());
        ErrorInfo err = MediaCache::SaveBgraPng(t.bgra.data(), t.width, t.height, file);
        if (!err.Ok()) {
            std::cerr << "Save thumbnail failed: " << err.message << "\n";
            return 1;
        }
        std::cout << "THUMBNAIL index=" << i << " timeSec=" << FormatSec3(static_cast<double>(t.time100ns) / 1e7)
                  << " width=" << t.width << " height=" << t.height << " file=" << file << "\n";
    }
    std::cout << "THUMBNAILS success=1 media=" << s.pathUtf8 << " count=" << s.thumbs.size()
              << " width=" << s.width << " height=" << s.height
              << " durationSec=" << FormatSec3(static_cast<double>(s.duration100ns) / 1e7)
              << " fromCache=" << ((s.fromMemoryCache || s.fromDiskCache) ? 1 : 0)
              << " cacheDir=" << cache.CacheDirUtf8() << " outDir=" << outDir << "\n";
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

    // v0.8 timeline / export / media analysis arguments
    std::string timelineInfoPath;
    TimelineEditArgs editArgs;
    // v0.9 camera motion arguments (Auto-Zoom / motion clips / opening)
    AutoZoomArgs autoZoomArgs;
    MotionArgs motionArgs;
    OpeningArgs openingArgs;
    std::vector<std::string> autoZoomOnlyOptions;  // given without --timeline-auto-zoom
    std::vector<std::string> motionOnlyOptions;    // given without --timeline-motion
    std::vector<std::string> openingOnlyOptions;   // given without --timeline-opening
    bool dryRunSeen = false;
    std::string timelineExportPath;
    std::string timelineExportMp4;
    TimelineExportOptions exportOpts{};
    bool exportOptsSet = false;
    bool estimateOnly = false;
    bool hasExportRange = false;
    double exportRangeStartSec = 0.0;
    double exportRangeEndSec = 0.0;
    bool hasExportRangeEnd = false;
    std::string waveformMedia;
    std::string waveformOut;
    std::string waveformCsv;
    uint32_t waveformWidth = 1200;
    uint32_t waveformHeight = 200;
    uint32_t waveformBins = 50;
    std::string thumbnailsMedia;
    std::string thumbnailsOut;
    uint32_t thumbnailsWidth = 160;
    uint32_t thumbnailsCount = 20;
    std::vector<std::string> editOnlyOptions;   // given without a --timeline-* edit command
    std::vector<std::string> exportOnlyOptions; // given without --timeline-export
    std::vector<std::string> waveformOnlyOptions;
    std::vector<std::string> thumbnailsOnlyOptions;
    double atSec = 1.5; // --at-sec (frame extraction / preview / timeline edits)
    bool hasAtSec = false;
    bool hasDurationArg = false;
    CliCompositorOverrides compOverrides;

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
            if (!needVal(val) || !ParseTimestampSec(val, atSec)) {
                std::cerr << "Invalid --at-sec value (expected seconds, mm:ss or hh:mm:ss): " << val << "\n";
                return 1;
            }
            hasAtSec = true;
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
        } else if (a == "--timeline-info") {
            if (!needVal(timelineInfoPath)) return 1;
        } else if (a == "--timeline-split" || a == "--timeline-trim" || a == "--timeline-delete" ||
                   a == "--timeline-merge" || a == "--timeline-freeze" || a == "--timeline-black" ||
                   a == "--timeline-speed" || a == "--timeline-import" || a == "--timeline-relink") {
            if (!editArgs.op.empty()) {
                std::cerr << "Error: only one --timeline-* edit operation per invocation (already have --timeline-"
                          << editArgs.op << ").\n";
                return 1;
            }
            editArgs.op = a.substr(std::string("--timeline-").size());
            if (!needVal(editArgs.packagePath)) return 1;
        } else if (a == "--clip-id") {
            if (!needVal(editArgs.clipId)) return 1;
            editArgs.hasClipId = true;
            editOnlyOptions.push_back(a);
        } else if (a == "--source-id") {
            if (!needVal(editArgs.sourceId)) return 1;
            editOnlyOptions.push_back(a);
        } else if (a == "--media") {
            if (!needVal(editArgs.mediaPath)) return 1;
            editOnlyOptions.push_back(a);
        } else if (a == "--import-mode") {
            if (!needVal(val) || !ParseImportMediaMode(val, editArgs.importMode)) {
                std::cerr << "Invalid --import-mode (expected copy|reference): " << val << "\n";
                return 1;
            }
            editOnlyOptions.push_back(a);
        } else if (a == "--side") {
            if (!needVal(val) || !ParseEditTrimSide(val, editArgs.side)) {
                std::cerr << "Invalid --side (expected before|after): " << val << "\n";
                return 1;
            }
            editArgs.hasSide = true;
            editOnlyOptions.push_back(a);
        } else if (a == "--speed") {
            if (!needVal(val) || !ParseDoubleStrict(val, editArgs.speed) ||
                editArgs.speed < kEditMinClipSpeed || editArgs.speed > kEditMaxClipSpeed) {
                std::cerr << "Invalid --speed value (expected 1-100): " << val << "\n";
                return 1;
            }
            editArgs.hasSpeed = true;
            editOnlyOptions.push_back(a);
        } else if (a == "--range") {
            bool rangeHasEnd = false;
            if (!needVal(val) || !ParseRangeSec(val, editArgs.rangeStartSec, editArgs.rangeEndSec, rangeHasEnd)) {
                std::cerr << "Invalid --range value (expected [<start>]-[<end>] in seconds, e.g. 1.5- or -2 or 1-2): " << val << "\n";
                return 1;
            }
            editArgs.hasRange = true;
            editArgs.hasRangeEnd = rangeHasEnd;
            editOnlyOptions.push_back(a);
        } else if (a == "--dry-run") {
            editArgs.dryRun = true;
            autoZoomArgs.dryRun = true;
            motionArgs.dryRun = true;
            openingArgs.dryRun = true;
            dryRunSeen = true;
        } else if (a == "--timeline-auto-zoom" || a == "--timeline-motion" || a == "--timeline-opening" ||
                   a == "--export-motion" || a.rfind("--auto-zoom-", 0) == 0 ||
                   a.rfind("--motion-", 0) == 0 || a.rfind("--opening-", 0) == 0) {
            // v0.9 camera motion options live in their own parser so this
            // chain stays within the compiler's nesting limit. An unknown
            // sub-option is refused like any other unknown option instead of
            // being dropped (a dropped option would fall through to the
            // default recording).
            const ArgParse r = ParseMotionArgs(a, args, i, autoZoomArgs, motionArgs, openingArgs,
                                               autoZoomOnlyOptions, motionOnlyOptions, openingOnlyOptions,
                                               exportOpts, exportOptsSet, exportOnlyOptions);
            if (r == ArgParse::Error) return 1;
            if (r == ArgParse::NotHandled) {
                std::cerr << "Unknown option: " << a << "\n";
                PrintUsage();
                return 1;
            }
        } else if (a == "--timeline-export") {
            if (!needVal(timelineExportPath)) return 1;
            // The output path is optional with --estimate-only (it may follow later on the command line).
            if (i + 1 < args.size() && !args[i + 1].empty() && args[i + 1][0] != '-') {
                timelineExportMp4 = args[++i];
            }
        } else if (a == "--export-resolution") {
            if (!needVal(val) || !ParseTimelineExportResolution(val, exportOpts.resolution)) {
                std::cerr << "Invalid --export-resolution (expected original|1080p|1440p|4k): " << val << "\n";
                return 1;
            }
            exportOptsSet = true;
            exportOnlyOptions.push_back(a);
        } else if (a == "--export-fps") {
            if (!needVal(val) || (val != "30" && val != "60")) {
                std::cerr << "Invalid --export-fps (expected 30|60): " << val << "\n";
                return 1;
            }
            exportOpts.fps = val == "30" ? 30u : 60u;
            exportOptsSet = true;
            exportOnlyOptions.push_back(a);
        } else if (a == "--export-codec") {
            if (!needVal(val) || !ParseVideoCodec(val, exportOpts.codec)) {
                std::cerr << "Invalid --export-codec (expected h264|hevc): " << val << "\n";
                return 1;
            }
            exportOptsSet = true;
            exportOnlyOptions.push_back(a);
        } else if (a == "--export-quality") {
            if (!needVal(val) || !ParseTimelineExportQuality(val, exportOpts.quality)) {
                std::cerr << "Invalid --export-quality (expected compact|high|master): " << val << "\n";
                return 1;
            }
            exportOptsSet = true;
            exportOnlyOptions.push_back(a);
        } else if (a == "--export-bitrate") {
            if (!needVal(val)) return 1;
            uint32_t bitrateMbps = 0;
            if (!ParseUInt32Strict(val, bitrateMbps) || bitrateMbps < 1 || bitrateMbps > 200) {
                std::cerr << "Invalid --export-bitrate value (expected integer 1-200 Mbps): " << val << "\n";
                return 1;
            }
            exportOpts.bitrateMbpsOverride = bitrateMbps;
            exportOptsSet = true;
            exportOnlyOptions.push_back(a);
        } else if (a == "--export-range") {
            if (!needVal(val) || !ParseRangeSec(val, exportRangeStartSec, exportRangeEndSec, hasExportRangeEnd)) {
                std::cerr << "Invalid --export-range value (expected <start>-<end> in seconds): " << val << "\n";
                return 1;
            }
            hasExportRange = true;
            exportOnlyOptions.push_back(a);
        } else if (a == "--export-audio" || a == "--export-camera") {
            bool flag = true;
            if (!needVal(val) || !ParseBoolFlag(val, flag)) {
                std::cerr << "Invalid " << a << " flag (expected 0|1)\n";
                return 1;
            }
            (a == "--export-audio" ? exportOpts.includeAudio : exportOpts.includeCamera) = flag;
            exportOptsSet = true;
            exportOnlyOptions.push_back(a);
        } else if (a == "--estimate-only") {
            estimateOnly = true;
            exportOnlyOptions.push_back(a);
        } else if (a == "--waveform") {
            if (!needVal(waveformMedia)) return 1;
        } else if (a == "--waveform-out") {
            if (!needVal(waveformOut)) return 1;
            waveformOnlyOptions.push_back(a);
        } else if (a == "--waveform-csv") {
            if (!needVal(waveformCsv)) return 1;
            waveformOnlyOptions.push_back(a);
        } else if (a == "--waveform-width" || a == "--waveform-height" || a == "--waveform-bins") {
            if (!needVal(val)) return 1;
            uint32_t num = 0;
            const uint32_t upper = a == "--waveform-bins" ? 1000u : 16384u;
            if (!ParseUInt32Strict(val, num) || num < (a == "--waveform-bins" ? 1u : 16u) || num > upper) {
                std::cerr << "Invalid " << a << " value: " << val << "\n";
                return 1;
            }
            if (a == "--waveform-width") waveformWidth = num;
            else if (a == "--waveform-height") waveformHeight = num;
            else waveformBins = num;
            waveformOnlyOptions.push_back(a);
        } else if (a == "--thumbnails") {
            if (!needVal(thumbnailsMedia)) return 1;
        } else if (a == "--thumbnails-out") {
            if (!needVal(thumbnailsOut)) return 1;
            thumbnailsOnlyOptions.push_back(a);
        } else if (a == "--thumbnails-width" || a == "--thumbnails-count") {
            if (!needVal(val)) return 1;
            uint32_t num = 0;
            const bool isCount = a == "--thumbnails-count";
            if (!ParseUInt32Strict(val, num) || num < (isCount ? 1u : 16u) || num > (isCount ? 1000u : 4096u)) {
                std::cerr << "Invalid " << a << " value (expected " << (isCount ? "1-1000" : "16-4096") << "): " << val << "\n";
                return 1;
            }
            (isCount ? thumbnailsCount : thumbnailsWidth) = num;
            thumbnailsOnlyOptions.push_back(a);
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
            if (!needVal(val) || !ParseTimestampSec(val, durationSec)) {
                std::cerr << "Invalid --duration value (expected seconds, mm:ss or hh:mm:ss): " << val << "\n";
                return 1;
            }
            hasDurationArg = true;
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
    // v0.8 timeline / export / media analysis commands
    auto reportOrphans = [](const std::vector<std::string>& opts, const char* command) {
        if (opts.empty()) return false;
        std::cerr << "Error: " << opts[0] << " requires " << command << ".\n";
        return true;
    };
    if (editArgs.op.empty() && autoZoomArgs.packagePath.empty() && motionArgs.packagePath.empty() &&
        openingArgs.packagePath.empty() && reportOrphans(editOnlyOptions, "a --timeline-* edit command")) return 1;
    if (autoZoomArgs.packagePath.empty() && reportOrphans(autoZoomOnlyOptions, "--timeline-auto-zoom")) return 1;
    if (motionArgs.packagePath.empty() && reportOrphans(motionOnlyOptions, "--timeline-motion")) return 1;
    if (openingArgs.packagePath.empty() && reportOrphans(openingOnlyOptions, "--timeline-opening")) return 1;
    if (dryRunSeen && editArgs.op.empty() && autoZoomArgs.packagePath.empty() &&
        motionArgs.packagePath.empty() && openingArgs.packagePath.empty()) {
        std::cerr << "Error: --dry-run requires a --timeline-* edit command.\n";
        return 1;
    }
    if (timelineExportPath.empty() && reportOrphans(exportOnlyOptions, "--timeline-export")) return 1;
    if (waveformMedia.empty() && reportOrphans(waveformOnlyOptions, "--waveform")) return 1;
    if (thumbnailsMedia.empty() && reportOrphans(thumbnailsOnlyOptions, "--thumbnails")) return 1;
    if (!timelineInfoPath.empty()) return RunTimelineInfoCommand(timelineInfoPath);
    if (!autoZoomArgs.packagePath.empty()) return RunTimelineAutoZoomCommand(autoZoomArgs);
    if (!motionArgs.packagePath.empty()) {
        // --at-sec positions add-zoom / add-3d; --motion-paste-at carries its
        // own position (already stored in motionArgs) and wins when both are given.
        if (hasAtSec && motionArgs.pasteOp != "paste-at") {
            motionArgs.hasAt = true;
            motionArgs.atSec = atSec;
        }
        motionArgs.hasDuration = hasDurationArg;
        motionArgs.durationSec = hasDurationArg ? durationSec : 2.0;
        return RunTimelineMotionCommand(motionArgs);
    }
    if (!openingArgs.packagePath.empty()) return RunTimelineOpeningCommand(openingArgs);
    if (!editArgs.op.empty()) {
        editArgs.hasAt = hasAtSec;
        editArgs.atSec = atSec;
        editArgs.hasDuration = hasDurationArg;
        editArgs.durationSec = durationSec;
        return RunTimelineEditCommand(editArgs);
    }
    if (!timelineExportPath.empty()) {
        if (hasExportRange) {
            exportOpts.rangeStart100ns = SecTo100ns(exportRangeStartSec);
            exportOpts.rangeEnd100ns = hasExportRangeEnd ? SecTo100ns(exportRangeEndSec) : -1;
        }
        exportOpts.estimateOnly = estimateOnly;
        return RunTimelineExportCommand(timelineExportPath, timelineExportMp4, exportOpts, estimateOnly, compOverrides);
    }
    if (!waveformMedia.empty()) {
        return RunWaveformCommand(waveformMedia, waveformOut, waveformCsv, waveformWidth, waveformHeight, waveformBins);
    }
    if (!thumbnailsMedia.empty()) {
        return RunThumbnailsCommand(thumbnailsMedia, thumbnailsOut, thumbnailsWidth, thumbnailsCount);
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
            previewProjectPath, atSec, overridePtr, &g_stopRequested);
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
        // v0.8: edit timeline of the package (a derived single clip for v0.6/v0.7 packages)
        {
            const std::string packageDir = ResolvePackageDirUtf8(projectInfoPath);
            Result<EditTimeline> tl = LoadEditTimeline(packageDir);
            if (tl.Ok()) {
                const std::vector<ErrorInfo> fileProblems = ValidateEditSourceFiles(tl.value, packageDir);
                std::cout << TimelineInfoLine(tl.value, ValidateEditTimeline(tl.value), fileProblems,
                                              HasEditTimelineFile(packageDir)) << "\n";
            } else {
                std::cout << "TIMELINE_INFO error=" << ToString(tl.error.code) << " message=" << tl.error.message << "\n";
            }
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
        ErrorInfo err = ExtractMp4FrameToPng(extractMp4Path, extractPngPath, atSec);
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
