#include "mortalsc/acoustic_pause.h"
#include "mortalsc/app_config.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/audio_loudness_cache.h"
#include "mortalsc/audio_mix_engine.h"
#include "mortalsc/camera_capture.h"
#include "mortalsc/camera_tiers.h"
#include "mortalsc/clip_exporter.h"
#include "mortalsc/config.h"
#include "mortalsc/cursor_motion.h"
#include "mortalsc/device_enumerator.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/html_motion_engine.h"
#include "mortalsc/html_motion_templates.h"
#include "mortalsc/html_motion_timeline.h"
#include "mortalsc/media_cache.h"
#include "mortalsc/mp4_verifier.h"
#include "mortalsc/prerender_cache.h"
#include "mortalsc/project.h"
#include "mortalsc/recorder.h"
#include "mortalsc/recovery.h"
#include "mortalsc/scene_preset.h"
#include "mortalsc/scene_timeline.h"
#include "mortalsc/space_estimate.h"
#include "mortalsc/sound_synth.h"
#include "mortalsc/speech_transcriber.h"
#include "mortalsc/subtitle_track.h"
#include "mortalsc/timeline_export.h"
#include "mortalsc/transcript_audio_source.h"
#include "mortalsc/types.h"
#include "mortalsc/wav_writer.h"
#include "mortalsc/visual_timeline.h"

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

        << "v0.10 Canvas, Background, Mockup, Camera Post & Scene Presets (edits edit_timeline.json; --dry-run applies):\n"
        << "  mortalsc-cli --timeline-canvas <project.mortalsc> [options] [--dry-run]\n"
        << "  --canvas-aspect <preset>        adaptive|16:9|9:16|4:3|3:4|1:1|2.39:1|1:2.39|custom\n"
        << "  --canvas-size <WxH>             Explicit custom canvas pixel dimensions (implies custom)\n"
        << "  --canvas-ratio <W:H>            Custom canvas aspect ratio (implies custom)\n"
        << "  --crop-rect <l,t,w,h>           Normalized [0,1] lossless crop (source-wide, or per-clip with --clip-id)\n"
        << "  --crop-clear                    Reset source crop (or clear --clip-id crop override)\n"
        << "  --bg-enable <0|1>               Enable/disable canvas background layer\n"
        << "  --bg-kind <kind>                solid|gradient|pattern|dynamic|image|video|windows_wallpaper\n"
        << "  --bg-color <#RRGGBB|#RRGGBBAA>  Solid background color\n"
        << "  --bg-pattern <type>             light_grid|dark_grid|light_dots|dark_dots|isometric_grid\n"
        << "  --bg-pattern-density <0.25-4>   Geometric pattern density\n"
        << "  --bg-pattern-opacity <0-1>      Geometric pattern opacity\n"
        << "  --bg-dynamic <type>             flowing_grid|flowing_dots|fluid_gradient\n"
        << "  --bg-dynamic-speed <0-4>        Dynamic shader animation speed\n"
        << "  --bg-media <path>               Local image or looping video wallpaper file path\n"
        << "  --bg-fit <mode>                 cover|contain|stretch|tile|center\n"
        << "  --bg-loop <0|1>                 Loop video wallpaper (default: 1)\n"
        << "  --bg-windows-wallpaper <path>   Read-only Windows system wallpaper path reference\n"
        << "  --card-padding <0-0.40>         Main card padding ratio of canvas short edge\n"
        << "  --card-scale <0.25-2.0>         Main card scale multiplier\n"
        << "  --card-offset <x,y>             Main card normalized offset in [-1,1]\n"
        << "  --card-radius <0-120>           Card corner radius in px\n"
        << "  --card-border <0-24>            Card border width in px\n"
        << "  --card-border-color <hex>       Card border color (#RRGGBB or #RRGGBBAA)\n"
        << "  --card-shadow <0-1>             Card shadow intensity\n"
        << "  --card-blur <0-80>              Background blur radius in px\n"
        << "  --mockup-preset <preset>        none|desktop_window_light|desktop_window_dark|browser_light|browser_dark|phone_auto|tablet_auto\n"
        << "  --mockup-title <text>           Window/tab title text rendered in vector mockup\n"
        << "  --mockup-url <text>             Address bar text rendered in browser mockup\n"
        << "  --mockup-follow-3d <0|1>        Warp mockup frame together with v0.9 3D perspective (default: 1)\n"
        << "  --mockup-orientation <mode>     auto|portrait|landscape (phone/tablet mockup)\n"
        << "  --camera-post-enable <0|1>      Enable/disable post-production camera layout override\n"
        << "  --camera-post-shape <shape>     rounded_square|landscape|portrait|original|circle|fullscreen\n"
        << "  --camera-post-radius <0-0.5>    Continuous corner radius ratio\n"
        << "  --camera-post-pos <x,y>         Normalized camera center position in [0,1]\n"
        << "  --camera-post-size <0.08-1.0>   Camera size ratio of canvas short edge\n"
        << "  --camera-post-opacity <0-1>     Camera layer opacity\n"
        << "  --camera-post-mirror <0|1>      Mirror camera horizontally\n"
        << "  --camera-post-zoom <1-4>        In-mask camera framing zoom\n"
        << "  --camera-post-pan <x,y>         In-mask camera framing pan in [-1,1]\n"
        << "  --camera-post-avoid <0|1>       Auto-shrink camera during screen Auto-Zoom\n"
        << "  --camera-post-avoid-scale <0.3-1> Minimum avoidance shrink scale\n"
        << "  --camera-post-sync <t:offset>   Upsert camera sync anchor (timelineSec:offsetSec, offset in -10..10)\n"
        << "  --camera-post-sync-clear        Clear all camera sync anchors\n"
        << "  --camera-beauty <0|1>           Enable/disable HLSL lightweight camera beauty filter\n"
        << "  --camera-beauty-smooth <0-1>    Bilateral edge-preserving smoothing strength\n"
        << "  --camera-beauty-brighten <0-1>  Soft skin-tone luminance lift strength\n"
        << "  --camera-motion-add             Add a camera motion clip at --at-sec with --duration using --camera-post-*\n"
        << "  --camera-motion-in <sec>        Camera motion ease-in duration (default: 0.4 s)\n"
        << "  --camera-motion-out <sec>       Camera motion ease-out duration (default: 0.4 s)\n"
        << "  --camera-motion-remove <id>     Remove a camera motion clip by id\n"
        << "  --cut-transition <0-5>          Cross-cut scene style transition duration in seconds\n"
        << "  --cut-easing <easing>           linear|smoothstep|cubic_in_out|quintic_in_out\n"
        << "  mortalsc-cli --scene-preset-list [--scene-preset-dir <dir>]\n"
        << "  mortalsc-cli --scene-preset-save <project.mortalsc> --scene-preset-id <id> [--scene-preset-name <name>] [--scene-preset-default <0|1>] [--scene-preset-dir <dir>]\n"
        << "  mortalsc-cli --scene-preset-apply <project.mortalsc> --scene-preset-id <id> [--clip-id <id>] [--scene-preset-dir <dir>] [--dry-run]\n"
        << "  mortalsc-cli --scene-preset-delete <id> [--scene-preset-dir <dir>]\n\n"

        << "v0.11 Audio Mix (edits the optional audio block of edit_timeline.json; --dry-run applies):\n"
        << "  mortalsc-cli --timeline-audio <project.mortalsc> (--audio-system-* | --audio-mic-* | --audio-duck* |\n"
        << "      --audio-loudness* | --audio-limiter* | --audio-synth*) [--dry-run]\n"
        << "  --audio-system-gain <db>        System (loopback) bus gain, -60..12 dB\n"
        << "  --audio-system-mute <0|1>       Mute the system bus\n"
        << "  --audio-mic-gain <db>           Microphone bus gain, -60..12 dB\n"
        << "  --audio-mic-mute <0|1>          Mute the microphone bus\n"
        << "  --audio-mic-denoise <mode>      off | light | standard | strong (spectral subtraction)\n"
        << "  --audio-duck <0|1>              Voice ducking of music / sfx / synth under the microphone bus\n"
        << "  --audio-duck-attack <ms>        Ducking attack, 1-500 ms (default: 20)\n"
        << "  --audio-duck-release <ms>       Ducking release, 10-5000 ms (default: 300)\n"
        << "  --audio-duck-depth <db>         Ducking depth, 0-24 dB (default: 12)\n"
        << "  --audio-duck-threshold <db>     Voice threshold, -80..0 dB (default: -40)\n"
        << "  --audio-loudness <0|1>          Whole-timeline EBU R128 loudness normalization\n"
        << "  --audio-loudness-target <lufs>  Target integrated loudness, -30..-6 LUFS (default: -16)\n"
        << "  --audio-limiter <0|1>           Master peak soft limiter\n"
        << "  --audio-limiter-ceiling <db>    Limiter ceiling, -24..0 dBFS (default: -1)\n"
        << "  --audio-synth <0|1>             Procedural operation sounds on the recorded key / click / zoom events\n"
        << "  --audio-synth-typing <0|1>      Typing sounds on key events (default: 1)\n"
        << "  --audio-synth-click <0|1>       Click sounds on mouse button presses (default: 1)\n"
        << "  --audio-synth-whoosh <0|1>      Whoosh sounds on zoom segments (default: 0)\n"
        << "  --audio-synth-typing-sound <s>  mechanical | membrane | soft | typewriter\n"
        << "  --audio-synth-click-sound <s>   crisp | soft | deep\n"
        << "  --audio-synth-whoosh-sound <s>  airy | cinematic\n"
        << "  --audio-synth-typing-gain <db>  Typing gain, -60..6 dB (default: -14)\n"
        << "  --audio-synth-click-gain <db>   Click gain, -60..6 dB (default: -12)\n"
        << "  --audio-synth-whoosh-gain <db>  Whoosh gain, -60..6 dB (default: -16)\n"
        << "  --audio-synth-pitch <0.5-2.0>   Pitch scale of every synthesized sound (default: 1)\n"
        << "  --audio-synth-gap <ms>          Minimum spacing of typing sounds, 0-1000 ms (default: 60)\n"
        << "  mortalsc-cli --timeline-audio-import <project.mortalsc> --media <audio> [--import-mode copy|reference]\n"
        << "      [--at-sec <sec>] [--duration <sec>] [--audio-kind music|sfx|voiceover] [--audio-lane <0-7>]\n"
        << "  mortalsc-cli --timeline-audio-clip <project.mortalsc> --clip-id <id> (--audio-clip-gain | --audio-clip-fade-in |\n"
        << "      --audio-clip-fade-out | --audio-clip-speed | --audio-clip-mute | --audio-clip-lock | --audio-clip-kind |\n"
        << "      --audio-clip-start | --audio-clip-lane | --audio-clip-remove) [--dry-run]\n"
        << "  --audio-clip-gain <db>          Clip gain, -60..12 dB\n"
        << "  --audio-clip-fade-in <sec>      Linear fade-in from the clip start, >= 0 s\n"
        << "  --audio-clip-fade-out <sec>     Linear fade-out towards the clip end, >= 0 s\n"
        << "  --audio-clip-speed <0.5-2.0>    Playback speed (source range kept; the clip gets shorter / longer)\n"
        << "  --audio-clip-mute <0|1>         Mute the clip\n"
        << "  --audio-clip-lock <0|1>         Lock the clip against ripple edits (unlocking is applied first, locking last)\n"
        << "  --audio-clip-kind <kind>        music | sfx | voiceover\n"
        << "  --audio-clip-start <sec>        Move the clip start on the output clock\n"
        << "  --audio-clip-lane <0-7>         Move the clip to another lane\n"
        << "  --audio-clip-remove             Remove the clip (sources left unreferenced are dropped)\n"
        << "  mortalsc-cli --timeline-audio-compact <project.mortalsc> [--dry-run]\n"
        << "  mortalsc-cli --timeline-audio-loudness <project.mortalsc>\n"
        << "      Whole-timeline analysis (EBU R128 loudness, gain, ducking envelope); result cached under\n"
        << "      <profile>\\.mortalsc\\cache\\loudness\n"
        << "  Output lines: TIMELINE_AUDIO op=<settings|import|clip|compact> ok=1 saved=<0|1> ... |\n"
        << "      TIMELINE_AUDIO_ANALYSIS success=1 ...\n\n"
        << "v0.11 Audio Export & Sound Synth:\n"
        << "  mortalsc-cli --export-audio-m4a <project.mortalsc> [<output.m4a>] [--export-range <start>-<end>]\n"
        << "                                  Audio-only export (AAC-LC 48 kHz stereo) through the exact mix of the MP4 export\n"
        << "  mortalsc-cli --sound-synth-render <output.wav> --synth-kind <typing|click|whoosh> [--synth-variant <n>] [--synth-pitch <0.5-2.0>]\n"
        << "                                  Render one procedural sound to a 48 kHz stereo 16-bit WAV\n"
        << "  Output lines: EXPORT_M4A success=1 ... | SYNTH_RENDER success=1 ...\n\n"
        << "v0.12 Visual Track: Privacy Blur / Spotlight, B-Roll Overlays, Stickers (edits edit_timeline.json; --dry-run applies):\n"
        << "  mortalsc-cli --timeline-visual <project.mortalsc> (--visual-blur-add | --visual-spotlight-add |\n"
        << "      --visual-overlay-add --source-id <id> | --visual-sticker-add --visual-image <path> |\n"
        << "      --visual-update <id> | --visual-remove <id> | --visual-organize | --visual-above-camera <0|1>) [options] [--dry-run]\n"
        << "      exit 0 = applied / saved; 1 = invalid arguments or failure. Output line: TIMELINE_VISUAL ok=1 saved=<0|1> ...\n"
        << "  --at-sec <sec>                  Output-timeline start of an added / updated clip (default: 0)\n"
        << "  --duration <sec>                Length of an added / updated clip (default: 2)\n"
        << "  --visual-rect <l,t,w,h>         Normalized rect; privacy clips: source [0,1] (follow Auto-Zoom / 3D),\n"
        << "                                  overlays / stickers: canvas units unless --visual-follow-motion 1\n"
        << "  --visual-track <0-3>            Layer index within the clip family (higher = above)\n"
        << "  --visual-radius <0-1>           Corner radius (0.5 = ellipse) / overlay mask radius / sticker corner radius\n"
        << "  --visual-blur <0-1>             Blur strength (blur clips)\n"
        << "  --visual-dimming <0-1>          Darkness outside the spot (spotlight clips)\n"
        << "  --visual-concentration <0-1>    Spot edge softness; 1 = crisp (spotlight clips)\n"
        << "  --visual-opacity <0-1>          Overlay / sticker opacity (default: 1)\n"
        << "  --visual-volume <0-1>           B-Roll overlay volume; affects the overlay's own audio only\n"
        << "  --visual-speed <0.25-4>         B-Roll overlay playback speed\n"
        << "  --visual-source-in <sec>        B-Roll overlay source in-point\n"
        << "  --visual-mask <rect|rounded|circle> Overlay video mask shape\n"
        << "  --visual-follow-motion <0|1>    Draw the overlay / sticker in source space (warps with Auto-Zoom / 3D)\n"
        << "  --visual-rotation <-360..360>   Sticker rotation in degrees\n"
        << "  --visual-stroke <0-64>          Sticker stroke width in canvas px\n"
        << "  --visual-stroke-color <#RRGGBB|#RRGGBBAA> Sticker stroke color (quote in PowerShell)\n"
        << "  --visual-shadow <0-1>           Sticker drop shadow strength\n"
        << "  --visual-backdrop <0-1>         Sticker frosted-glass backdrop blur\n"
        << "  --visual-hide-below <0|1>       Sticker hides the layers below it while visible\n"
        << "  --visual-enter <kind>           Sticker enter animation: none|fade|pop|slide_up|slide_down|slide_left|\n"
        << "                                  slide_right|zoom_in|zoom_out|bounce|spin|flip (default: fade)\n"
        << "  --visual-exit <kind>            Sticker exit animation (same kinds; default: fade)\n"
        << "  --visual-enter-dur <0-5>        Enter animation length in seconds (default: 0.4)\n"
        << "  --visual-exit-dur <0-5>         Exit animation length in seconds (default: 0.4)\n"
        << "  --visual-fade-in <0-5>          Fade-in length in seconds (default: 0.3)\n"
        << "  --visual-fade-out <0-5>         Fade-out length in seconds (default: 0.3)\n"
        << "  --visual-label <text>           Clip label\n"
        << "  --visual-image <path>           PNG / JPG / WebP / GIF (first frame); copied into <package>/stickers\n\n"
        << "v0.13 Acoustic Pause Tightening, Bilingual Subtitles, SRT & Speech Recognition (edits edit_timeline.json; --dry-run applies):\n"
        << "  mortalsc-cli --timeline-analyze-pauses <project.mortalsc> [pause options]\n"
        << "  mortalsc-cli --timeline-tighten-pauses <project.mortalsc> [pause options] [--dry-run]\n"
        << "  --pause-min-ms <150-10000>      Minimum silent pause duration in ms (default: 350)\n"
        << "  --pause-noise-ms <0-100>        Bridge transient noise spikes up to ms (default: 20)\n"
        << "  --pause-margin-db <0-30>        Adaptive noise floor margin in dB (default: 8)\n"
        << "  --pause-threshold-db <-90..-5>  Fixed dBFS silence threshold (disables adaptive mode)\n"
        << "  --pause-pad-frames <2-4>        Symmetric breath padding kept on each side in frames (default: 3)\n"
        << "  --pause-fps <1-240>             Reference FPS for breath padding (default: 30)\n"
        << "  --audio-scope <scope>           auto|mic|system|mixed (uses v0.11 AudioMixEngine bus/mix pipeline)\n"
        << "  mortalsc-cli --timeline-subtitles <project.mortalsc> [subtitle options] [--dry-run]\n"
        << "  --sub-enable <0|1>              Show/hide subtitle track\n"
        << "  --sub-font <family>             Local Windows font family name\n"
        << "  --sub-font-scale <0.5-2.5>      Proportional font size scale (default: 1.0)\n"
        << "  --sub-bottom-margin <0.01-0.45> Bottom margin ratio of canvas height (default: 0.06)\n"
        << "  --sub-primary-color <hex>       Primary subtitle color (#RRGGBB or #RRGGBBAA)\n"
        << "  --sub-secondary-color <hex>     Secondary subtitle color (#RRGGBB or #RRGGBBAA)\n"
        << "  --sub-backdrop-opacity <0-1>    Subtitle backdrop pill opacity (default: 0.68)\n"
        << "  --sub-bold <0|1>                Bold subtitle weight\n"
        << "  --sub-show-primary <0|1>        Show primary language line\n"
        << "  --sub-show-secondary <0|1>      Show secondary language line\n"
        << "  --sub-bilingual <mode>          primary|secondary|bilingual\n"
        << "  --sub-animation <style>         none|fade|slide-up|pop|typewriter\n"
        << "  --sub-anim-ms <0-1500>          Entrance animation duration in ms (default: 180)\n"
        << "  --sub-hold-to-next <0|1>        Hold cue visible until next cue starts\n"
        << "  --sub-add <start>-<end>         Add cue at output range (with --sub-primary / --sub-secondary)\n"
        << "  --sub-primary <text>            Primary text for --sub-add\n"
        << "  --sub-secondary <text>          Secondary text for --sub-add\n"
        << "  --sub-split <cueId>             Semantically split a subtitle cue\n"
        << "  --sub-snap <cueId>              Snap cue edges to nearest detected silence boundaries\n"
        << "  --sub-remove <cueId>            Remove a subtitle cue\n"
        << "  --sub-clear                     Remove all subtitle cues\n"
        << "  mortalsc-cli --timeline-import-srt <project.mortalsc> <in.srt> [--srt-slot primary|secondary|bilingual] [--dry-run]\n"
        << "  mortalsc-cli --timeline-export-srt <project.mortalsc> <out.srt> [--srt-slot primary|secondary|bilingual] [--srt-bom 0|1] [--srt-crlf 0|1]\n"
        << "  mortalsc-cli --speech-check-packs\n"
        << "  mortalsc-cli --timeline-transcribe <project.mortalsc> [--speech-channel windows|api] [--speech-lang <tag>] [--speech-filter-fillers 0|1] [--dry-run]\n\n"

        << "v0.14 HTML Motion: offline deterministic HTML/CSS/JS templates rendered by the system WebView2\n"
        << "      (edits edit_timeline.json; --dry-run applies; output line: TIMELINE_HTML_MOTION ok=1 saved=<0|1> ...):\n"
        << "  mortalsc-cli --timeline-html-motion <project.mortalsc> (--html-add --template <id> |\n"
        << "      --html-transition <id> --at-sec <sec> --duration <sec> | --html-update <id> | --html-remove <id>)\n"
        << "      [--html-param <name> <value>]... [--html-element <el> <element options>] [--html-camera-slot <0|1>]\n"
        << "      [--html-audio <0|1> --html-gain <0-2>] [--html-opacity <0-1> --html-fade-in <sec> --html-fade-out <sec>]\n"
        << "      [--html-track <0-1>] [--html-label <text>] [--at-sec <sec>] [--duration <sec>] [--dry-run]\n"
        << "      exit 0 = applied / saved; 1 = invalid arguments or failure.\n"
        << "  --html-add                      Add an overlay-lane clip of --template at --at-sec (default 0) / --duration\n"
        << "  --html-transition <id>          Insert a full-screen chapter transition (main track) of template <id>;\n"
        << "                                  later clips shift by --duration (ripple); needs --at-sec and --duration\n"
        << "  --html-update <id>              Apply the given options to an existing clip (overlay or transition)\n"
        << "  --html-remove <id>              Remove the clip (a transition removal closes the gap)\n"
        << "  --template <id>                 chapter-opener | bullet-list | code-explainer | ending-follow\n"
        << "  --html-param <name> <value>     Set a declared template parameter (repeatable); \"\" resets to the default.\n"
        << "                                  Text params: <= 400 chars; Lines/Code params: one entry per line\n"
        << "                                  (\"\\n\" inside the value is a line break, \"\\\\\" a literal backslash).\n"
        << "  --html-element <el>             Select a declared element for the options below (one element per invocation)\n"
        << "  --html-hidden <0|1>             Hide / show the element (0 restores the template state)\n"
        << "  --html-offset <x,y>             Element offset in canvas fractions, -2..2\n"
        << "  --html-scale <0.1-8>            Element scale multiplier (1 = template)\n"
        << "  --html-rotation <-360..360>     Element rotation in degrees (clockwise)\n"
        << "  --html-color <#RRGGBB>          Text element color (\"\" restores the template color)\n"
        << "  --html-weight <100-900>         Text element font weight (0 restores the template weight)\n"
        << "  --html-image <path>             Image slot replacement; copied into <package>/html-motion\n"
        << "  --html-camera-slot <0|1>        Show / hide the embedded camera picture-in-picture slot of the clip\n"
        << "  --html-slot-rect <l,t,w,h>      Camera slot rect (canvas-normalized, inside [0, 1])\n"
        << "  --html-slot-radius <0-1>        Camera slot corner radius (0.5 = ellipse)\n"
        << "  --html-audio <0|1>              1 = unmute / 0 = mute the procedural beat / SFX of the clip\n"
        << "  --html-gain <0-2>               Procedural audio gain of the clip (default 1)\n"
        << "  --html-opacity <0-1>            Overlay opacity (overlays only)\n"
        << "  --html-fade-in <sec>            Overlay fade-in length, 0-5 s\n"
        << "  --html-fade-out <sec>           Overlay fade-out length, 0-5 s\n"
        << "  --html-track <0-1>              Overlay lane of --html-add (default: the lowest free lane)\n"
        << "  --html-label <text>             Clip label\n"
        << "  mortalsc-cli --html-template-list\n"
        << "      Template catalogue (declared parameters + elements). Output lines: HTML_TEMPLATE id=... name=...\n"
        << "  mortalsc-cli --html-render <template> --out <png> [--at-sec <sec>] [--html-size <WxH>] [--html-param <name> <value>]...\n"
        << "      Renders one frame through the WebView2 engine (the preview / export path); exit 3 = WebView2\n"
        << "      Runtime missing (official guidance printed, nothing is downloaded). Output: HTML_RENDER success=1 ...\n"
        << "  --html-size <WxH>               Canvas size of --html-render (default 1920x1080)\n\n"
        << "v0.14 Idle Pre-render Cache (<profile>\\.mortalsc\\cache\\prerender; chunks >= 10 s clips, <= 30 s each):\n"
        << "  mortalsc-cli --prerender-cache-stats\n"
        << "      Output: PRERENDER_CACHE entries=<n> totalBytes=<n> total=<x.x MB> tempBytes=<n> stale=<n> quotaBytes=<n>\n"
        << "  mortalsc-cli --prerender-cache-clear\n"
        << "      Removes every entry / residue. Output: PRERENDER_CACHE_CLEAR ok=1 removedBytes=<n>\n"
        << "  mortalsc-cli --prerender-cache-run <project.mortalsc> [--export-* options]\n"
        << "      Renders every missing chunk of the package now (video only; AC power + idle are not required).\n"
        << "      Output: PRERENDER_RUN ok=1 planned=<n> rendered=<n> cached=<n> failed=<n> bytes=<n>\n\n"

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
        << "  --use-prerender-cache           v0.14: decode matching chunks of the idle pre-render cache instead of\n"
        << "                                  composing them again (default: off; resolution / codec / quality / visual\n"
        << "                                  inputs are part of the cache key, audio-only changes keep entries valid;\n"
        << "                                  the lossless single-clip fast path still takes precedence)\n"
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

        << "Exit codes: 0 success | 1 invalid arguments or failure | 2 clip export failure | 3 recording failure\n"
        << "          | 3 WebView2 Runtime missing (--html-render) | 4 cancelled\n\n"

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
        if (v.audioOnly) {
            std::cout << "Audio Only:       YES (no video stream; valid when the audio frames decode)\n";
        }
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

// v0.11 audio mix listing helpers (English, like the rest of the CLI listing).
std::string FormatAudioBusLine(const AudioBusSettings& b) {
    if (b.muted) return "muted";
    std::ostringstream os;
    os << std::fixed << std::setprecision(1) << std::showpos << b.gainDb << std::noshowpos << " dB";
    return os.str();
}

std::string FormatAudioSettingsLine(const AudioTrack& a) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(1);
    os << "system " << FormatAudioBusLine(a.system) << " | mic " << FormatAudioBusLine(a.microphone)
       << " (denoise " << ToString(a.microphone.denoise) << ")";
    if (a.ducking.enabled) {
        os << " | duck on (" << a.ducking.attackMs << "/" << a.ducking.releaseMs << " ms, "
           << a.ducking.depthDb << " dB, threshold " << a.ducking.thresholdDb << " dB)";
    } else {
        os << " | duck off";
    }
    if (a.loudness.enabled) {
        os << " | loudness on (target " << a.loudness.targetLufs << " LUFS)";
    } else {
        os << " | loudness off";
    }
    if (a.limiter.enabled) {
        os << " | limiter on (ceiling " << a.limiter.ceilingDb << " dBFS)";
    } else {
        os << " | limiter off";
    }
    if (a.synth.enabled) {
        os << " | synth on (typing " << (a.synth.typingEnabled ? ToString(a.synth.typingSound) : "off")
           << ", click " << (a.synth.clickEnabled ? ToString(a.synth.clickSound) : "off")
           << ", whoosh " << (a.synth.whooshEnabled ? ToString(a.synth.whooshSound) : "off")
           << ", pitch " << a.synth.pitch << ")";
    } else {
        os << " | synth off";
    }
    return os.str();
}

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
       << " motionActive=" << (IsMotionIdentity(tl.motion) ? 0 : 1)
       // v0.11 audio mix (appended; earlier fields keep their positions)
       << " audioClips=" << tl.audio.clips.size()
       << " audioSources=" << tl.audio.sources.size()
       << " audioActive=" << (IsAudioIdentity(tl.audio) ? 0 : 1)
       << " synth=" << (tl.audio.synth.enabled ? 1 : 0)
       // v0.12 visual track (appended; earlier fields keep their positions)
       << " visualBlur=" << tl.visual.blurRegions.size()
       << " visualSpotlight=" << tl.visual.spotlights.size()
       << " visualOverlays=" << tl.visual.overlays.size()
       << " visualStickers=" << tl.visual.stickers.size()
       << " visualActive=" << (IsVisualIdentity(tl.visual) ? 0 : 1)
       // v0.13 bilingual subtitle track (appended; earlier fields keep their positions)
       << " subtitleCues=" << tl.subtitles.cues.size()
       << " subtitleEnabled=" << (tl.subtitles.enabled ? 1 : 0)
       << " subtitleActive=" << ((tl.subtitles.enabled && !tl.subtitles.cues.empty()) ? 1 : 0)
       // v0.14 HTML motion (appended; earlier fields keep their positions)
       << " htmlOverlays=" << tl.htmlMotion.overlays.size()
       << " motionClips=" << HtmlMotionTransitionCount(tl)
       << " htmlActive=" << (IsHtmlMotionIdentity(tl) ? 0 : 1);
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
        if (c.kind == EditClipKind::Motion) {
            // v0.14 chapter transition: no source; show the template instead.
            std::cout << " | html " << HtmlMotionTemplateDisplayName(c.htmlMotion.templateId);
        } else if (c.kind != EditClipKind::Black) {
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
    // v0.11 audio mix
    if (IsAudioIdentity(tl.audio)) {
        std::cout << "Audio:           (default mix; the package carries no audio block)\n";
    } else {
        std::cout << "Audio:           " << FormatAudioSettingsLine(tl.audio) << "\n";
        if (!tl.audio.sources.empty()) {
            std::cout << "Audio Sources:\n";
            for (const auto& s : tl.audio.sources) {
                std::cout << "  " << s.id << " " << s.path
                          << " | " << (s.duration100ns > 0 ? FormatSec3(static_cast<double>(s.duration100ns) / 1e7) + std::string(" s") : std::string("duration unknown"))
                          << " | " << (s.sampleRate > 0 ? std::to_string(s.sampleRate) + " Hz " + std::to_string(s.channels) + "ch" : std::string("format unknown"))
                          << " | " << (s.codec.empty() ? "-" : s.codec)
                          << " | " << (s.external ? "external" : "in-package")
                          << (s.displayName.empty() ? "" : " | '" + s.displayName + "'") << "\n";
            }
        }
        if (!tl.audio.clips.empty()) {
            std::cout << "Audio Clips:\n";
            for (size_t i = 0; i < tl.audio.clips.size(); ++i) {
                const AudioClip& c = tl.audio.clips[i];
                std::cout << "  #" << i << " [" << ToString(c.kind) << "] " << c.id
                          << " " << FormatSec3(static_cast<double>(c.start100ns) / 1e7) << " - "
                          << FormatSec3(static_cast<double>(c.End100ns()) / 1e7)
                          << " (" << FormatSec3(static_cast<double>(c.duration100ns) / 1e7) << " s)"
                          << " | " << c.sourceId
                          << " in " << FormatSec3(static_cast<double>(c.sourceIn100ns) / 1e7)
                          << " out " << FormatSec3(static_cast<double>(c.sourceOut100ns) / 1e7)
                          << std::setprecision(2)
                          << " speed " << c.speed << "x"
                          << " | lane " << c.lane
                          << " | gain " << std::showpos << c.gainDb << std::noshowpos << " dB"
                          << " | fade " << FormatSec3(static_cast<double>(c.fadeIn100ns) / 1e7)
                          << "/" << FormatSec3(static_cast<double>(c.fadeOut100ns) / 1e7) << " s"
                          << (c.muted ? " | muted" : "")
                          << (c.locked ? " | locked" : "")
                          << (c.label.empty() ? "" : " | '" + c.label + "'") << std::setprecision(3) << "\n";
            }
        }
    }
    // v0.12 visual track (privacy blur / spotlight / B-Roll overlays / stickers)
    std::cout << "Visual:         " << FormatVisualSummary(tl.visual) << "\n";
    {
        const VisualTrack& v = tl.visual;
        auto printRect = [](const NormalizedRect2D& r) {
            std::cout << std::setprecision(3) << " rect (" << r.left << ", " << r.top << ", " << r.width << ", " << r.height << ")";
        };
        auto printFades = [](int64_t in100ns, int64_t out100ns) {
            std::cout << std::setprecision(3)
                      << " | in " << FormatSec3(static_cast<double>(in100ns) / 1e7)
                      << " s out " << FormatSec3(static_cast<double>(out100ns) / 1e7) << " s";
        };
        auto printTail = [](const std::string& label) {
            std::cout << std::setprecision(3) << (label.empty() ? "" : " | '" + label + "'") << "\n";
        };
        if (!v.blurRegions.empty()) {
            std::cout << "Privacy Blur:\n";
            for (const auto& b : v.blurRegions) {
                std::cout << "  " << b.id << " L" << b.track << " " << FormatSec3(static_cast<double>(b.start100ns) / 1e7) << " - "
                          << FormatSec3(static_cast<double>(b.End100ns()) / 1e7)
                          << " (" << FormatSec3(static_cast<double>(b.duration100ns) / 1e7) << " s)";
                printRect(b.rect);
                std::cout << std::setprecision(2) << " | radius " << b.cornerRadius << " | blur " << b.blurStrength;
                printFades(b.fadeIn100ns, b.fadeOut100ns);
                printTail(b.label);
            }
        }
        if (!v.spotlights.empty()) {
            std::cout << "Spotlights:\n";
            for (const auto& s : v.spotlights) {
                std::cout << "  " << s.id << " L" << s.track << " " << FormatSec3(static_cast<double>(s.start100ns) / 1e7) << " - "
                          << FormatSec3(static_cast<double>(s.End100ns()) / 1e7)
                          << " (" << FormatSec3(static_cast<double>(s.duration100ns) / 1e7) << " s)";
                printRect(s.rect);
                std::cout << std::setprecision(2) << " | radius " << s.cornerRadius << " | dim " << s.dimming
                          << " | concentration " << s.concentration;
                printFades(s.fadeIn100ns, s.fadeOut100ns);
                printTail(s.label);
            }
        }
        if (!v.overlays.empty()) {
            std::cout << "Overlay Videos:\n";
            for (const auto& o : v.overlays) {
                std::cout << "  " << o.id << " L" << o.track << " " << FormatSec3(static_cast<double>(o.start100ns) / 1e7) << " - "
                          << FormatSec3(static_cast<double>(o.End100ns()) / 1e7)
                          << " (" << FormatSec3(static_cast<double>(o.duration100ns) / 1e7) << " s)"
                          << " | " << o.sourceId << " in " << FormatSec3(static_cast<double>(o.sourceIn100ns) / 1e7)
                          << std::setprecision(2) << " speed " << o.speed << "x"
                          << " | opacity " << o.opacity << " | volume " << o.volume
                          << " | " << ToString(o.mask) << " r" << o.maskCornerRadius
                          << (o.followMotion ? " | source-space" : " | canvas");
                printRect(o.rect);
                printFades(o.fadeIn100ns, o.fadeOut100ns);
                printTail(o.label);
            }
        }
        if (!v.stickers.empty()) {
            std::cout << "Stickers:\n";
            for (const auto& s : v.stickers) {
                std::cout << "  " << s.id << " L" << s.track << " " << FormatSec3(static_cast<double>(s.start100ns) / 1e7) << " - "
                          << FormatSec3(static_cast<double>(s.End100ns()) / 1e7)
                          << " (" << FormatSec3(static_cast<double>(s.duration100ns) / 1e7) << " s)"
                          << " | " << s.imagePath
                          << std::setprecision(2) << " | opacity " << s.opacity << " | rot " << s.rotationDeg
                          << " | radius " << s.cornerRadius << " | stroke " << s.strokeWidth
                          << " | shadow " << s.shadow << " | backdrop " << s.backdropBlur
                          << (s.hideLayersBelow ? " | hides below" : "") << (s.followMotion ? " | source-space" : " | canvas")
                          << std::setprecision(3)
                          << " | enter " << ToString(s.enterAnimation) << " " << FormatSec3(static_cast<double>(s.enterDuration100ns) / 1e7)
                          << " s | exit " << ToString(s.exitAnimation) << " " << FormatSec3(static_cast<double>(s.exitDuration100ns) / 1e7)
                          << " s";
                printRect(s.rect);
                printFades(s.fadeIn100ns, s.fadeOut100ns);
                printTail(s.label);
            }
        }
    }
    if (!IsSubtitleTrackIdentity(tl.subtitles)) {
        std::cout << "Subtitles:      " << tl.subtitles.cues.size() << " cue(s)"
                  << " | enabled=" << (tl.subtitles.enabled ? 1 : 0)
                  << " | mode=" << ToString(tl.subtitles.style.bilingualMode)
                  << " | anim=" << ToString(tl.subtitles.style.animation)
                  << (tl.subtitles.style.holdToNext ? " | holdToNext" : "") << "\n";
    }
    // v0.14 HTML motion (overlay lanes + main-track chapter transitions)
    {
        const size_t transitions = HtmlMotionTransitionCount(tl);
        std::cout << "HTML Motion:    transitions=" << transitions
                  << " overlays=" << tl.htmlMotion.overlays.size()
                  << (IsHtmlMotionIdentity(tl) ? " (none)" : "") << "\n";
        auto printClipData = [&](const HtmlMotionClipData& data) {
            std::cout << " | " << HtmlMotionTemplateDisplayName(data.templateId) << " (" << data.templateId << ")"
                      << " | params=" << data.params.size() << " edits=" << data.edits.size()
                      << " | cameraSlot=" << (data.showCameraSlot ? "on" : "off")
                      << " | audio=" << (data.audioMuted ? "muted" : "on") << " gain " << std::setprecision(2) << data.audioGain
                      << std::setprecision(3);
        };
        if (transitions > 0) {
            std::cout << "Motion Transitions:\n";
            for (const EditClip& c : tl.clips) {
                if (c.kind != EditClipKind::Motion) continue;
                std::cout << "  " << c.id << " " << FormatSec3(static_cast<double>(c.timelineStart100ns) / 1e7) << " - "
                          << FormatSec3(static_cast<double>(c.TimelineEnd100ns()) / 1e7)
                          << " (" << FormatSec3(static_cast<double>(c.duration100ns) / 1e7) << " s)";
                printClipData(c.htmlMotion);
                std::cout << (c.label.empty() ? "" : " | '" + c.label + "'") << "\n";
            }
        }
        if (!tl.htmlMotion.overlays.empty()) {
            std::cout << "HTML Overlays:\n";
            for (const HtmlMotionClip& o : tl.htmlMotion.overlays) {
                std::cout << "  " << o.id << " L" << o.track << " " << FormatSec3(static_cast<double>(o.start100ns) / 1e7) << " - "
                          << FormatSec3(static_cast<double>(o.End100ns()) / 1e7)
                          << " (" << FormatSec3(static_cast<double>(o.duration100ns) / 1e7) << " s)"
                          << std::setprecision(2) << " | opacity " << o.opacity << std::setprecision(3)
                          << " | fade " << FormatSec3(static_cast<double>(o.fadeIn100ns) / 1e7)
                          << "/" << FormatSec3(static_cast<double>(o.fadeOut100ns) / 1e7) << " s";
                printClipData(o.data);
                std::cout << (o.label.empty() ? "" : " | '" + o.label + "'") << "\n";
            }
        }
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

// ---------------------------------------------------------------------------
// v0.10 CLI: canvas / crop / background / card / mockup / camera-post / beauty /
// camera-motion / scene presets (strict validation; unknown sub-flags always fail)
// ---------------------------------------------------------------------------

struct CanvasSceneArgs {
    std::string packagePath;
    bool dryRun = false;
    bool anyEdit = false;

    std::optional<CanvasAspectPreset> aspectPreset;
    bool hasCustomSize = false;
    uint32_t customW = 0;
    uint32_t customH = 0;
    bool hasCustomRatio = false;
    double customRatioW = 16.0;
    double customRatioH = 9.0;

    bool hasCropRect = false;
    NormalizedRect2D cropRect{};
    bool cropClear = false;

    std::optional<bool> bgEnabled;
    std::optional<BackgroundKind> bgKind;
    std::optional<uint32_t> bgSolidColor;
    std::optional<BackgroundPatternType> bgPattern;
    std::optional<float> bgPatternDensity;
    std::optional<float> bgPatternOpacity;
    std::optional<DynamicBackgroundType> bgDynamic;
    std::optional<float> bgDynamicSpeed;
    std::optional<std::string> bgMediaPath;
    std::optional<WallpaperFitMode> bgFit;
    std::optional<bool> bgLoop;
    std::optional<std::string> bgWinWallpaper;

    std::optional<double> cardPadding;
    std::optional<double> cardScale;
    bool hasCardOffset = false;
    double cardOffsetX = 0.0;
    double cardOffsetY = 0.0;
    std::optional<double> cardRadius;
    std::optional<double> cardBorder;
    std::optional<uint32_t> cardBorderColor;
    std::optional<double> cardShadow;
    std::optional<double> cardBlur;

    std::optional<MockupPreset> mockupPreset;
    std::optional<std::string> mockupTitle;
    std::optional<std::string> mockupUrl;
    std::optional<bool> mockupFollow3d;
    std::optional<MockupOrientationMode> mockupOrientation;

    std::optional<bool> camEnable;
    std::optional<CameraShapePreset> camShape;
    std::optional<double> camRadius;
    bool hasCamPos = false;
    double camCenterX = 0.86;
    double camCenterY = 0.80;
    std::optional<double> camSize;
    std::optional<double> camOpacity;
    std::optional<bool> camMirror;
    std::optional<double> camZoom;
    bool hasCamPan = false;
    double camPanX = 0.0;
    double camPanY = 0.0;
    std::optional<bool> camAvoid;
    std::optional<double> camAvoidScale;
    std::vector<CameraSyncAnchor> camSyncAnchors;
    bool camSyncClear = false;

    std::optional<bool> beautyEnable;
    std::optional<float> beautySmooth;
    std::optional<float> beautyBrighten;

    bool camMotionAdd = false;
    double camMotionInSec = 0.4;
    double camMotionOutSec = 0.4;
    std::string camMotionRemoveId;

    std::optional<double> cutTransitionSec;
    std::optional<PresetTransitionEasing> cutEasing;
};

struct ScenePresetCliArgs {
    std::string op; // list | save | apply | delete
    std::string packagePath;
    std::string presetId;
    std::string presetName;
    std::string presetsDirOverride;
    std::optional<bool> isDefault;
    bool dryRun = false;
};

bool ParseFourDoubles(const std::string& val, double& a, double& b, double& c, double& d) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (size_t i = 0; i <= val.size(); ++i) {
        if (i == val.size() || val[i] == ',') {
            parts.push_back(val.substr(start, i - start));
            start = i + 1;
        }
    }
    return parts.size() == 4 &&
           ParseDoubleStrict(parts[0], a) &&
           ParseDoubleStrict(parts[1], b) &&
           ParseDoubleStrict(parts[2], c) &&
           ParseDoubleStrict(parts[3], d);
}

ArgParse ParseV010SceneArgs(
    const std::string& a,
    const std::vector<std::string>& args,
    size_t& i,
    CanvasSceneArgs& ca,
    ScenePresetCliArgs& pa,
    std::vector<std::string>& canvasOnlyOptions,
    std::vector<std::string>& presetOnlyOptions)
{
    auto needVal = [&](std::string& out) -> bool {
        if (i + 1 >= args.size()) {
            std::cerr << "Missing value for option: " << a << "\n";
            return false;
        }
        out = args[++i];
        return true;
    };
    std::string val;
    auto needValTmp = [&]() -> bool { return needVal(val); };

    if (a == "--timeline-canvas") {
        if (!ca.packagePath.empty()) {
            std::cerr << "Error: --timeline-canvas specified more than once.\n";
            return ArgParse::Error;
        }
        return needVal(ca.packagePath) ? ArgParse::Ok : ArgParse::Error;
    }

    // Scene preset commands & sub-options
    if (a.rfind("--scene-preset-", 0) == 0) {
        const std::string sub = a.substr(std::string("--scene-preset-").size());
        auto setOp = [&](const char* opName) -> bool {
            if (!pa.op.empty()) {
                std::cerr << "Error: only one --scene-preset-* command per invocation.\n";
                return false;
            }
            pa.op = opName;
            return true;
        };
        if (sub == "list") {
            return setOp("list") ? ArgParse::Ok : ArgParse::Error;
        } else if (sub == "save") {
            return (setOp("save") && needVal(pa.packagePath)) ? ArgParse::Ok : ArgParse::Error;
        } else if (sub == "apply") {
            return (setOp("apply") && needVal(pa.packagePath)) ? ArgParse::Ok : ArgParse::Error;
        } else if (sub == "delete") {
            return (setOp("delete") && needVal(pa.presetId)) ? ArgParse::Ok : ArgParse::Error;
        } else if (sub == "id") {
            if (!needVal(pa.presetId)) return ArgParse::Error;
        } else if (sub == "name") {
            if (!needVal(pa.presetName)) return ArgParse::Error;
        } else if (sub == "dir") {
            if (!needVal(pa.presetsDirOverride)) return ArgParse::Error;
        } else if (sub == "default") {
            bool flag = false;
            if (!needValTmp() || !ParseBoolFlag(val, flag)) {
                std::cerr << "Invalid --scene-preset-default (expected 0|1): " << val << "\n";
                return ArgParse::Error;
            }
            pa.isDefault = flag;
        } else {
            return ArgParse::NotHandled;
        }
        presetOnlyOptions.push_back(a);
        return ArgParse::Ok;
    }

    // Canvas / crop / bg / card / mockup / camera-post / camera-beauty / camera-motion / cut sub-options
    if (a == "--canvas-aspect") {
        CanvasAspectPreset p{};
        if (!needValTmp() || !ParseCanvasAspectPreset(val, p)) {
            std::cerr << "Invalid --canvas-aspect: " << val << "\n";
            return ArgParse::Error;
        }
        ca.aspectPreset = p;
    } else if (a == "--canvas-size") {
        if (!needValTmp()) return ArgParse::Error;
        size_t xpos = val.find('x');
        if (xpos == std::string::npos) xpos = val.find('X');
        uint32_t w = 0, h = 0;
        if (xpos == std::string::npos ||
            !ParseUInt32Strict(val.substr(0, xpos), w) ||
            !ParseUInt32Strict(val.substr(xpos + 1), h) ||
            w < 2u || h < 2u || w > kHevcSanityMaxCanvasEdgePx || h > kHevcSanityMaxCanvasEdgePx) {
            std::cerr << "Invalid --canvas-size (expected WxH in 2..16384): " << val << "\n";
            return ArgParse::Error;
        }
        ca.hasCustomSize = true;
        ca.customW = w;
        ca.customH = h;
    } else if (a == "--canvas-ratio") {
        if (!needValTmp()) return ArgParse::Error;
        const size_t colon = val.find(':');
        double rw = 0.0, rh = 0.0;
        if (colon == std::string::npos ||
            !ParseDoubleStrict(val.substr(0, colon), rw) ||
            !ParseDoubleStrict(val.substr(colon + 1), rh) ||
            !(rw > 0.0) || !(rh > 0.0) || (rw / rh) < 0.1 || (rw / rh) > 10.0) {
            std::cerr << "Invalid --canvas-ratio (expected W:H): " << val << "\n";
            return ArgParse::Error;
        }
        ca.hasCustomRatio = true;
        ca.customRatioW = rw;
        ca.customRatioH = rh;
    } else if (a == "--crop-rect") {
        double l = 0, t = 0, w = 0, h = 0;
        if (!needValTmp() || !ParseFourDoubles(val, l, t, w, h) ||
            !ValidateCropRect(NormalizedRect2D{l, t, w, h}).Ok()) {
            std::cerr << "Invalid --crop-rect (expected l,t,w,h in [0,1]): " << val << "\n";
            return ArgParse::Error;
        }
        ca.hasCropRect = true;
        ca.cropRect = NormalizedRect2D{l, t, w, h};
    } else if (a == "--crop-clear") {
        ca.cropClear = true;
    } else if (a == "--bg-enable") {
        bool flag = true;
        if (!needValTmp() || !ParseBoolFlag(val, flag)) {
            std::cerr << "Invalid --bg-enable (expected 0|1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.bgEnabled = flag;
    } else if (a == "--bg-kind") {
        BackgroundKind k{};
        if (!needValTmp() || !ParseBackgroundKind(val, k)) {
            std::cerr << "Invalid --bg-kind: " << val << "\n";
            return ArgParse::Error;
        }
        ca.bgKind = k;
    } else if (a == "--bg-color") {
        uint32_t rgba = 0;
        if (!needValTmp() || !ParseRgbHex(val, rgba)) {
            std::cerr << "Invalid --bg-color (expected #RRGGBB|#RRGGBBAA): " << val << "\n";
            return ArgParse::Error;
        }
        ca.bgSolidColor = rgba;
    } else if (a == "--bg-pattern") {
        BackgroundPatternType pt{};
        if (!needValTmp() || !ParseBackgroundPatternType(val, pt)) {
            std::cerr << "Invalid --bg-pattern: " << val << "\n";
            return ArgParse::Error;
        }
        ca.bgPattern = pt;
    } else if (a == "--bg-pattern-density") {
        double d = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, d) || d < 0.25 || d > 4.0) {
            std::cerr << "Invalid --bg-pattern-density (expected 0.25-4.0): " << val << "\n";
            return ArgParse::Error;
        }
        ca.bgPatternDensity = static_cast<float>(d);
    } else if (a == "--bg-pattern-opacity") {
        double o = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, o) || o < 0.0 || o > 1.0) {
            std::cerr << "Invalid --bg-pattern-opacity (expected 0-1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.bgPatternOpacity = static_cast<float>(o);
    } else if (a == "--bg-dynamic") {
        DynamicBackgroundType dt{};
        if (!needValTmp() || !ParseDynamicBackgroundType(val, dt)) {
            std::cerr << "Invalid --bg-dynamic: " << val << "\n";
            return ArgParse::Error;
        }
        ca.bgDynamic = dt;
    } else if (a == "--bg-dynamic-speed") {
        double s = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, s) || s < 0.0 || s > 4.0) {
            std::cerr << "Invalid --bg-dynamic-speed (expected 0-4): " << val << "\n";
            return ArgParse::Error;
        }
        ca.bgDynamicSpeed = static_cast<float>(s);
    } else if (a == "--bg-media") {
        if (!needValTmp() || val.empty()) return ArgParse::Error;
        ca.bgMediaPath = val;
    } else if (a == "--bg-fit") {
        WallpaperFitMode fm{};
        if (!needValTmp() || !ParseWallpaperFitMode(val, fm)) {
            std::cerr << "Invalid --bg-fit: " << val << "\n";
            return ArgParse::Error;
        }
        ca.bgFit = fm;
    } else if (a == "--bg-loop") {
        bool flag = true;
        if (!needValTmp() || !ParseBoolFlag(val, flag)) {
            std::cerr << "Invalid --bg-loop (expected 0|1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.bgLoop = flag;
    } else if (a == "--bg-windows-wallpaper") {
        if (!needValTmp() || val.empty()) return ArgParse::Error;
        ca.bgWinWallpaper = val;
    } else if (a == "--card-padding") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > kMaxCanvasPaddingRatio) {
            std::cerr << "Invalid --card-padding (expected 0-0.40): " << val << "\n";
            return ArgParse::Error;
        }
        ca.cardPadding = v;
    } else if (a == "--card-scale") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.25 || v > 2.0) {
            std::cerr << "Invalid --card-scale (expected 0.25-2.0): " << val << "\n";
            return ArgParse::Error;
        }
        ca.cardScale = v;
    } else if (a == "--card-offset") {
        double x = 0.0, y = 0.0;
        if (!needValTmp() || !ParseDoublePair(val, x, y) || x < -1.0 || x > 1.0 || y < -1.0 || y > 1.0) {
            std::cerr << "Invalid --card-offset (expected x,y in -1..1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.hasCardOffset = true;
        ca.cardOffsetX = x;
        ca.cardOffsetY = y;
    } else if (a == "--card-radius") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > 120.0) {
            std::cerr << "Invalid --card-radius (expected 0-120): " << val << "\n";
            return ArgParse::Error;
        }
        ca.cardRadius = v;
    } else if (a == "--card-border") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > 24.0) {
            std::cerr << "Invalid --card-border (expected 0-24): " << val << "\n";
            return ArgParse::Error;
        }
        ca.cardBorder = v;
    } else if (a == "--card-border-color") {
        uint32_t rgba = 0;
        if (!needValTmp() || !ParseRgbHex(val, rgba)) {
            std::cerr << "Invalid --card-border-color: " << val << "\n";
            return ArgParse::Error;
        }
        ca.cardBorderColor = rgba;
    } else if (a == "--card-shadow") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > 1.0) {
            std::cerr << "Invalid --card-shadow (expected 0-1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.cardShadow = v;
    } else if (a == "--card-blur") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > 80.0) {
            std::cerr << "Invalid --card-blur (expected 0-80): " << val << "\n";
            return ArgParse::Error;
        }
        ca.cardBlur = v;
    } else if (a == "--mockup-preset") {
        MockupPreset mp{};
        if (!needValTmp() || !ParseMockupPreset(val, mp)) {
            std::cerr << "Invalid --mockup-preset: " << val << "\n";
            return ArgParse::Error;
        }
        ca.mockupPreset = mp;
    } else if (a == "--mockup-title") {
        if (!needValTmp() || val.size() > 256u) {
            std::cerr << "Invalid --mockup-title (max 256 bytes).\n";
            return ArgParse::Error;
        }
        ca.mockupTitle = val;
    } else if (a == "--mockup-url") {
        if (!needValTmp() || val.size() > 512u) {
            std::cerr << "Invalid --mockup-url (max 512 bytes).\n";
            return ArgParse::Error;
        }
        ca.mockupUrl = val;
    } else if (a == "--mockup-follow-3d") {
        bool flag = true;
        if (!needValTmp() || !ParseBoolFlag(val, flag)) {
            std::cerr << "Invalid --mockup-follow-3d (expected 0|1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.mockupFollow3d = flag;
    } else if (a == "--mockup-orientation") {
        MockupOrientationMode om{};
        if (!needValTmp() || !ParseMockupOrientationMode(val, om)) {
            std::cerr << "Invalid --mockup-orientation: " << val << "\n";
            return ArgParse::Error;
        }
        ca.mockupOrientation = om;
    } else if (a == "--camera-post-enable") {
        bool flag = true;
        if (!needValTmp() || !ParseBoolFlag(val, flag)) {
            std::cerr << "Invalid --camera-post-enable (expected 0|1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.camEnable = flag;
    } else if (a == "--camera-post-shape") {
        CameraShapePreset sp{};
        if (!needValTmp() || !ParseCameraShapePreset(val, sp)) {
            std::cerr << "Invalid --camera-post-shape: " << val << "\n";
            return ArgParse::Error;
        }
        ca.camShape = sp;
    } else if (a == "--camera-post-radius") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > 0.5) {
            std::cerr << "Invalid --camera-post-radius (expected 0-0.5): " << val << "\n";
            return ArgParse::Error;
        }
        ca.camRadius = v;
    } else if (a == "--camera-post-pos") {
        double x = 0.0, y = 0.0;
        if (!needValTmp() || !ParseDoublePair(val, x, y) || x < 0.0 || x > 1.0 || y < 0.0 || y > 1.0) {
            std::cerr << "Invalid --camera-post-pos (expected x,y in 0..1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.hasCamPos = true;
        ca.camCenterX = x;
        ca.camCenterY = y;
    } else if (a == "--camera-post-size") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < kMinCameraSizeRatio || v > kMaxCameraSizeRatio) {
            std::cerr << "Invalid --camera-post-size (expected 0.08-1.0): " << val << "\n";
            return ArgParse::Error;
        }
        ca.camSize = v;
    } else if (a == "--camera-post-opacity") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > 1.0) {
            std::cerr << "Invalid --camera-post-opacity (expected 0-1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.camOpacity = v;
    } else if (a == "--camera-post-mirror") {
        bool flag = true;
        if (!needValTmp() || !ParseBoolFlag(val, flag)) {
            std::cerr << "Invalid --camera-post-mirror (expected 0|1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.camMirror = flag;
    } else if (a == "--camera-post-zoom") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 1.0 || v > kMaxCameraMaskZoom) {
            std::cerr << "Invalid --camera-post-zoom (expected 1.0-4.0): " << val << "\n";
            return ArgParse::Error;
        }
        ca.camZoom = v;
    } else if (a == "--camera-post-pan") {
        double x = 0.0, y = 0.0;
        if (!needValTmp() || !ParseDoublePair(val, x, y) || x < -1.0 || x > 1.0 || y < -1.0 || y > 1.0) {
            std::cerr << "Invalid --camera-post-pan (expected x,y in -1..1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.hasCamPan = true;
        ca.camPanX = x;
        ca.camPanY = y;
    } else if (a == "--camera-post-avoid") {
        bool flag = true;
        if (!needValTmp() || !ParseBoolFlag(val, flag)) {
            std::cerr << "Invalid --camera-post-avoid (expected 0|1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.camAvoid = flag;
    } else if (a == "--camera-post-avoid-scale") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.30 || v > 1.0) {
            std::cerr << "Invalid --camera-post-avoid-scale (expected 0.30-1.0): " << val << "\n";
            return ArgParse::Error;
        }
        ca.camAvoidScale = v;
    } else if (a == "--camera-post-sync") {
        if (!needValTmp()) return ArgParse::Error;
        const size_t colon = val.find(':');
        double tSec = 0.0, offSec = 0.0;
        if (colon == std::string::npos ||
            !ParseDoubleStrict(val.substr(0, colon), tSec) ||
            !ParseDoubleStrict(val.substr(colon + 1), offSec) ||
            tSec < 0.0 || std::abs(offSec) > kMaxCameraSyncOffsetSec) {
            std::cerr << "Invalid --camera-post-sync (expected timelineSec:offsetSec, offset in -10..10): " << val << "\n";
            return ArgParse::Error;
        }
        ca.camSyncAnchors.push_back(CameraSyncAnchor{tSec, offSec});
    } else if (a == "--camera-post-sync-clear") {
        ca.camSyncClear = true;
    } else if (a == "--camera-beauty") {
        bool flag = false;
        if (!needValTmp() || !ParseBoolFlag(val, flag)) {
            std::cerr << "Invalid --camera-beauty (expected 0|1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.beautyEnable = flag;
    } else if (a == "--camera-beauty-smooth") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > 1.0) {
            std::cerr << "Invalid --camera-beauty-smooth (expected 0-1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.beautySmooth = static_cast<float>(v);
    } else if (a == "--camera-beauty-brighten") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > 1.0) {
            std::cerr << "Invalid --camera-beauty-brighten (expected 0-1): " << val << "\n";
            return ArgParse::Error;
        }
        ca.beautyBrighten = static_cast<float>(v);
    } else if (a == "--camera-motion-add") {
        ca.camMotionAdd = true;
    } else if (a == "--camera-motion-in") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > 10.0) {
            std::cerr << "Invalid --camera-motion-in (expected 0-10 s): " << val << "\n";
            return ArgParse::Error;
        }
        ca.camMotionInSec = v;
    } else if (a == "--camera-motion-out") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > 10.0) {
            std::cerr << "Invalid --camera-motion-out (expected 0-10 s): " << val << "\n";
            return ArgParse::Error;
        }
        ca.camMotionOutSec = v;
    } else if (a == "--camera-motion-remove") {
        if (!needVal(ca.camMotionRemoveId) || ca.camMotionRemoveId.empty()) return ArgParse::Error;
    } else if (a == "--cut-transition") {
        double v = 0.0;
        if (!needValTmp() || !ParseDoubleStrict(val, v) || v < 0.0 || v > 5.0) {
            std::cerr << "Invalid --cut-transition (expected 0-5 s): " << val << "\n";
            return ArgParse::Error;
        }
        ca.cutTransitionSec = v;
    } else if (a == "--cut-easing") {
        PresetTransitionEasing pe{};
        if (!needValTmp() || !ParsePresetTransitionEasing(val, pe)) {
            std::cerr << "Invalid --cut-easing: " << val << "\n";
            return ArgParse::Error;
        }
        ca.cutEasing = pe;
    } else {
        return ArgParse::NotHandled;
    }

    ca.anyEdit = true;
    canvasOnlyOptions.push_back(a);
    return ArgParse::Ok;
}

// ---------------------------------------------------------------------------
// v0.12 CLI: visual track (privacy blur / spotlight, B-Roll overlay video,
// image stickers, one-click layer organization). Strict validation; an
// unknown --visual-* sub-option always fails.
// ---------------------------------------------------------------------------

struct VisualCliArgs {
    std::string packagePath;
    bool dryRun = false;
    std::string op;             // blur-add | spotlight-add | overlay-add | sticker-add | update | remove | organize | above-camera
    std::string targetId;       // update / remove
    std::string imagePath;      // sticker-add / update (copied into <package>/stickers)
    bool aboveCamera = false;

    bool hasRect = false;
    NormalizedRect2D rect{};
    std::optional<double> radius;                // corner / mask radius [0, 1]
    std::optional<double> blurStrength;          // [0, 1]
    std::optional<double> dimming;               // [0, 1]
    std::optional<double> concentration;         // [0, 1]
    std::optional<double> opacity;               // [0, 1]
    std::optional<double> volume;                // [0, 1]
    std::optional<double> speed;                 // [0.25, 4]
    std::optional<int64_t> sourceIn100ns;        // >= 0
    std::optional<OverlayMaskShape> mask;
    std::optional<bool> followMotion;
    std::optional<int> track;                    // [0, kVisualMaxTracks)
    std::optional<double> rotationDeg;           // [-360, 360]
    std::optional<double> strokeWidth;           // [0, kVisualMaxStickerStrokePx] canvas px
    std::optional<uint32_t> strokeColor;
    std::optional<double> shadow;                // [0, 1]
    std::optional<double> backdropBlur;          // [0, 1]
    std::optional<bool> hideLayersBelow;
    std::optional<StickerAnimation> enterAnimation;
    std::optional<StickerAnimation> exitAnimation;
    std::optional<int64_t> enterDuration100ns;   // [0, 5 s]
    std::optional<int64_t> exitDuration100ns;
    std::optional<int64_t> fadeIn100ns;          // [0, 5 s]
    std::optional<int64_t> fadeOut100ns;
    std::optional<std::string> label;
    std::vector<std::string> usedProps;          // sub-option names given (applicability checks)
};

ArgParse ParseVisualArgs(
    const std::string& a,
    const std::vector<std::string>& args,
    size_t& i,
    VisualCliArgs& va,
    std::vector<std::string>& visualOnlyOptions)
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
            std::cerr << "Invalid " << a << " flag (expected 0|1): " << val << "\n";
            return false;
        }
        return true;
    };
    auto setOp = [&](const char* op) -> bool {
        // One operation per invocation: a second --visual-* op (even the same
        // one twice) is a user error rather than a silently ignored flag.
        if (!va.op.empty()) {
            std::cerr << "Error: only one --visual-* operation per invocation (already have --visual-"
                      << va.op << "; got --visual-" << op << ").\n";
            return false;
        }
        va.op = op;
        return true;
    };
    auto ranged = [&](double lo, double hi, double& out) -> bool {
        if (!needValTmp() || !ParseDoubleStrict(val, out) || !(out >= lo && out <= hi)) {
            std::cerr << "Invalid " << a << " (expected " << FormatNum(lo) << "-" << FormatNum(hi) << "): " << val << "\n";
            return false;
        }
        return true;
    };
    auto durationOpt = [&](std::optional<int64_t>& out, int64_t max100ns) -> bool {
        double sec = 0.0;
        if (!needValTmp() || !ParseTimestampSec(val, sec) || !(sec >= 0.0) || SecTo100ns(sec) > max100ns) {
            std::cerr << "Invalid " << a << " (expected 0-" << FormatSec3(static_cast<double>(max100ns) / 1e7) << " s): " << val << "\n";
            return false;
        }
        out = SecTo100ns(sec);
        return true;
    };
    auto prop = [&](const char* name) { va.usedProps.push_back(name); };

    if (a == "--timeline-visual") {
        if (!va.packagePath.empty()) {
            std::cerr << "Error: --timeline-visual specified more than once.\n";
            return ArgParse::Error;
        }
        return needVal(va.packagePath) ? ArgParse::Ok : ArgParse::Error;
    }
    if (a.rfind("--visual-", 0) != 0) return ArgParse::NotHandled;

    const std::string sub = a.substr(std::string("--visual-").size());
    visualOnlyOptions.push_back(a);

    // Operations (exactly one per invocation)
    if (sub == "blur-add") return setOp("blur-add") ? ArgParse::Ok : ArgParse::Error;
    if (sub == "spotlight-add") return setOp("spotlight-add") ? ArgParse::Ok : ArgParse::Error;
    if (sub == "overlay-add") return setOp("overlay-add") ? ArgParse::Ok : ArgParse::Error;
    if (sub == "sticker-add") return setOp("sticker-add") ? ArgParse::Ok : ArgParse::Error;
    if (sub == "organize") return setOp("organize") ? ArgParse::Ok : ArgParse::Error;
    if (sub == "update") return (setOp("update") && needVal(va.targetId)) ? ArgParse::Ok : ArgParse::Error;
    if (sub == "remove") return (setOp("remove") && needVal(va.targetId)) ? ArgParse::Ok : ArgParse::Error;
    if (sub == "above-camera") {
        if (!setOp("above-camera")) return ArgParse::Error;
        return boolFlag(va.aboveCamera) ? ArgParse::Ok : ArgParse::Error;
    }
    if (sub == "image") {
        if (!needVal(va.imagePath) || va.imagePath.empty()) {
            std::cerr << "Invalid --visual-image (expected an image path).\n";
            return ArgParse::Error;
        }
        prop("image");
        return ArgParse::Ok;
    }

    // Properties shared by the clip families
    if (sub == "rect") {
        double l = 0, t = 0, w = 0, h = 0;
        if (!needValTmp() || !ParseFourDoubles(val, l, t, w, h) ||
            !std::isfinite(l) || !std::isfinite(t) || !std::isfinite(w) || !std::isfinite(h) ||
            !(w > 0.0) || !(h > 0.0) || std::fabs(l) > 10.0 || std::fabs(t) > 10.0) {
            std::cerr << "Invalid --visual-rect (expected l,t,w,h with w,h > 0): " << val << "\n";
            return ArgParse::Error;
        }
        va.hasRect = true;
        va.rect = NormalizedRect2D{l, t, w, h};
        prop("rect");
    } else if (sub == "radius") {
        double v = 0.0;
        if (!ranged(0.0, 1.0, v)) return ArgParse::Error;
        va.radius = v;
        prop("radius");
    } else if (sub == "blur") {
        double v = 0.0;
        if (!ranged(0.0, 1.0, v)) return ArgParse::Error;
        va.blurStrength = v;
        prop("blur");
    } else if (sub == "dimming") {
        double v = 0.0;
        if (!ranged(0.0, 1.0, v)) return ArgParse::Error;
        va.dimming = v;
        prop("dimming");
    } else if (sub == "concentration") {
        double v = 0.0;
        if (!ranged(0.0, 1.0, v)) return ArgParse::Error;
        va.concentration = v;
        prop("concentration");
    } else if (sub == "opacity") {
        double v = 0.0;
        if (!ranged(0.0, 1.0, v)) return ArgParse::Error;
        va.opacity = v;
        prop("opacity");
    } else if (sub == "volume") {
        double v = 0.0;
        if (!ranged(0.0, 1.0, v)) return ArgParse::Error;
        va.volume = v;
        prop("volume");
    } else if (sub == "speed") {
        double v = 0.0;
        if (!ranged(kVisualMinOverlaySpeed, kVisualMaxOverlaySpeed, v)) return ArgParse::Error;
        va.speed = v;
        prop("speed");
    } else if (sub == "source-in") {
        double sec = 0.0;
        if (!needValTmp() || !ParseTimestampSec(val, sec) || !(sec >= 0.0) ||
            SecTo100ns(sec) > kVisualClipMaxDuration100ns) {
            std::cerr << "Invalid --visual-source-in (expected seconds >= 0, mm:ss or hh:mm:ss): " << val << "\n";
            return ArgParse::Error;
        }
        va.sourceIn100ns = SecTo100ns(sec);
        prop("source-in");
    } else if (sub == "mask") {
        OverlayMaskShape m{};
        if (!needValTmp() || !ParseOverlayMaskShape(val, m)) {
            std::cerr << "Invalid --visual-mask (expected rect|rounded|circle): " << val << "\n";
            return ArgParse::Error;
        }
        va.mask = m;
        prop("mask");
    } else if (sub == "follow-motion") {
        bool flag = true;
        if (!boolFlag(flag)) return ArgParse::Error;
        va.followMotion = flag;
        prop("follow-motion");
    } else if (sub == "track") {
        uint32_t n = 0;
        if (!needValTmp() || !ParseUInt32Strict(val, n) || n >= static_cast<uint32_t>(kVisualMaxTracks)) {
            std::cerr << "Invalid --visual-track (expected 0-" << (kVisualMaxTracks - 1) << "): " << val << "\n";
            return ArgParse::Error;
        }
        va.track = static_cast<int>(n);
        prop("track");
    } else if (sub == "rotation") {
        double v = 0.0;
        if (!ranged(-360.0, 360.0, v)) return ArgParse::Error;
        va.rotationDeg = v;
        prop("rotation");
    } else if (sub == "stroke") {
        double v = 0.0;
        if (!ranged(0.0, kVisualMaxStickerStrokePx, v)) return ArgParse::Error;
        va.strokeWidth = v;
        prop("stroke");
    } else if (sub == "stroke-color") {
        uint32_t rgba = 0;
        if (!needValTmp() || !ParseRgbHex(val, rgba)) {
            std::cerr << "Invalid --visual-stroke-color (expected #RRGGBB|#RRGGBBAA): " << val << "\n";
            return ArgParse::Error;
        }
        va.strokeColor = rgba;
        prop("stroke-color");
    } else if (sub == "shadow") {
        double v = 0.0;
        if (!ranged(0.0, 1.0, v)) return ArgParse::Error;
        va.shadow = v;
        prop("shadow");
    } else if (sub == "backdrop") {
        double v = 0.0;
        if (!ranged(0.0, 1.0, v)) return ArgParse::Error;
        va.backdropBlur = v;
        prop("backdrop");
    } else if (sub == "hide-below") {
        bool flag = true;
        if (!boolFlag(flag)) return ArgParse::Error;
        va.hideLayersBelow = flag;
        prop("hide-below");
    } else if (sub == "enter" || sub == "exit") {
        StickerAnimation anim{};
        if (!needValTmp() || !ParseStickerAnimation(val, anim)) {
            std::cerr << "Invalid " << a << " (expected none|fade|pop|slide_up|slide_down|slide_left|slide_right|"
                         "zoom_in|zoom_out|bounce|spin|flip): " << val << "\n";
            return ArgParse::Error;
        }
        if (sub == "enter") va.enterAnimation = anim;
        else va.exitAnimation = anim;
        prop(sub.c_str());
    } else if (sub == "enter-dur" || sub == "exit-dur") {
        std::optional<int64_t> out;
        if (!durationOpt(out, kVisualMaxAnimDuration100ns)) return ArgParse::Error;
        if (sub == "enter-dur") va.enterDuration100ns = out;
        else va.exitDuration100ns = out;
        prop(sub.c_str());
    } else if (sub == "fade-in" || sub == "fade-out") {
        std::optional<int64_t> out;
        if (!durationOpt(out, kVisualMaxFade100ns)) return ArgParse::Error;
        if (sub == "fade-in") va.fadeIn100ns = out;
        else va.fadeOut100ns = out;
        prop(sub.c_str());
    } else if (sub == "label") {
        if (!needValTmp()) return ArgParse::Error;
        va.label = val;
        prop("label");
    } else {
        visualOnlyOptions.pop_back();
        return ArgParse::NotHandled;
    }
    return ArgParse::Ok;
}

// v0.14 HTML motion command (--timeline-html-motion) arguments.
struct HtmlMotionCliArgs {
    std::string packagePath;
    std::string op;                 // add | transition | update | remove
    std::string targetId;           // --html-transition / --html-update / --html-remove value
    bool hasTemplate = false;
    std::string templateId;         // --template
    std::vector<std::pair<std::string, std::string>> params;   // --html-param name value (ordered)
    std::string elementId;          // --html-element
    std::optional<bool> hidden;     // --html-hidden
    bool hasOffset = false;
    double offsetX = 0.0;
    double offsetY = 0.0;
    std::optional<double> scale;
    std::optional<double> rotation;
    std::optional<std::string> color;   // "" restores the template color
    std::optional<int> weight;          // 0 restores the template weight
    std::string imagePath;              // --html-image
    std::optional<bool> cameraSlot;     // --html-camera-slot
    bool hasSlotRect = false;
    NormalizedRect2D slotRect{};
    std::optional<double> slotRadius;
    std::optional<bool> audioUnmuted;   // --html-audio (1 = sound on)
    std::optional<double> gain;
    std::optional<double> opacity;      // overlays only
    std::optional<int64_t> fadeIn100ns;
    std::optional<int64_t> fadeOut100ns;
    int track = -1;                     // --html-track (overlays only)
    std::optional<std::string> label;
    bool dryRun = false;
    std::vector<std::string> overlayOnlyProps;   // property names valid for overlays only
};

ArgParse ParseHtmlMotionArgs(
    const std::string& a,
    const std::vector<std::string>& args,
    size_t& i,
    HtmlMotionCliArgs& ha,
    std::vector<std::string>& htmlOnlyOptions)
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
            std::cerr << "Invalid " << a << " flag (expected 0|1): " << val << "\n";
            return false;
        }
        return true;
    };
    auto setOp = [&](const char* op) -> bool {
        // One operation per invocation: a second --html-* op (even the same one
        // twice) is a user error rather than a silently ignored flag.
        if (!ha.op.empty()) {
            std::cerr << "Error: only one --html-* operation per invocation (already have --html-"
                      << ha.op << "; got --html-" << op << ").\n";
            return false;
        }
        ha.op = op;
        return true;
    };
    auto ranged = [&](double lo, double hi, double& out) -> bool {
        if (!needValTmp() || !ParseDoubleStrict(val, out) || !(out >= lo && out <= hi)) {
            std::cerr << "Invalid " << a << " (expected " << FormatNum(lo) << "-" << FormatNum(hi) << "): " << val << "\n";
            return false;
        }
        return true;
    };
    auto fadeOpt = [&](std::optional<int64_t>& out) -> bool {
        double sec = 0.0;
        if (!needValTmp() || !ParseTimestampSec(val, sec) || !(sec >= 0.0) ||
            SecTo100ns(sec) > kHtmlMotionMaxFade100ns) {
            std::cerr << "Invalid " << a << " (expected 0-" << FormatSec3(static_cast<double>(kHtmlMotionMaxFade100ns) / 1e7)
                      << " s): " << val << "\n";
            return false;
        }
        out = SecTo100ns(sec);
        return true;
    };
    auto overlayProp = [&](const char* name) { ha.overlayOnlyProps.push_back(name); };

    if (a == "--timeline-html-motion") {
        if (!ha.packagePath.empty()) {
            std::cerr << "Error: --timeline-html-motion specified more than once.\n";
            return ArgParse::Error;
        }
        return needVal(ha.packagePath) ? ArgParse::Ok : ArgParse::Error;
    }
    if (a == "--template") {
        if (!needValTmp() || !IsValidHtmlMotionTemplateId(val)) {
            std::cerr << "Invalid --template (expected chapter-opener|bullet-list|code-explainer|ending-follow): " << val << "\n";
            return ArgParse::Error;
        }
        if (ha.hasTemplate) {
            std::cerr << "Error: --template specified more than once.\n";
            return ArgParse::Error;
        }
        ha.hasTemplate = true;
        ha.templateId = val;
        htmlOnlyOptions.push_back(a);
        return ArgParse::Ok;
    }
    if (a.rfind("--html-", 0) != 0) return ArgParse::NotHandled;

    const std::string sub = a.substr(std::string("--html-").size());
    htmlOnlyOptions.push_back(a);

    // Operations (exactly one per invocation)
    if (sub == "add") return setOp("add") ? ArgParse::Ok : ArgParse::Error;
    if (sub == "transition") return (setOp("transition") && needVal(ha.targetId)) ? ArgParse::Ok : ArgParse::Error;
    if (sub == "update") return (setOp("update") && needVal(ha.targetId)) ? ArgParse::Ok : ArgParse::Error;
    if (sub == "remove") return (setOp("remove") && needVal(ha.targetId)) ? ArgParse::Ok : ArgParse::Error;

    // Properties (apply to the added / updated clip)
    if (sub == "param") {
        std::string name;
        if (!needVal(name)) return ArgParse::Error;
        std::string value;
        if (i + 1 >= args.size()) {
            // "--html-param name" at the end: nothing to reset to; refuse.
            std::cerr << "Missing value for option: " << a << " " << name << "\n";
            return ArgParse::Error;
        }
        value = args[++i];
        if (name.empty()) {
            std::cerr << "Invalid --html-param (expected a parameter name).\n";
            return ArgParse::Error;
        }
        // "\n" (backslash + n) is a line break so multi-line Lines / Code
        // parameters can be passed from any shell or script; "\\" is a literal
        // backslash. Other backslashes stay as written.
        {
            std::string unescaped;
            unescaped.reserve(value.size());
            for (size_t k = 0; k < value.size(); ++k) {
                if (value[k] == '\\' && k + 1 < value.size() && (value[k + 1] == 'n' || value[k + 1] == '\\')) {
                    unescaped.push_back(value[k + 1] == 'n' ? '\n' : '\\');
                    ++k;
                } else {
                    unescaped.push_back(value[k]);
                }
            }
            value = std::move(unescaped);
        }
        for (const auto& p : ha.params) {
            if (p.first != name) continue;
            std::cerr << "Error: --html-param " << name << " specified more than once.\n";
            return ArgParse::Error;
        }
        ha.params.emplace_back(name, value);
    } else if (sub == "element") {
        if (!needVal(ha.elementId) || ha.elementId.empty()) {
            std::cerr << "Invalid --html-element (expected a declared element id).\n";
            return ArgParse::Error;
        }
    } else if (sub == "hidden") {
        bool flag = true;
        if (!boolFlag(flag)) return ArgParse::Error;
        ha.hidden = flag;
    } else if (sub == "offset") {
        double x = 0.0, y = 0.0;
        if (!needValTmp() || !ParseDoublePair(val, x, y) || !std::isfinite(x) || !std::isfinite(y) ||
            std::fabs(x) > kHtmlMotionEditMaxOffset || std::fabs(y) > kHtmlMotionEditMaxOffset) {
            std::cerr << "Invalid --html-offset (expected x,y in -" << FormatNum(kHtmlMotionEditMaxOffset) << ".."
                      << FormatNum(kHtmlMotionEditMaxOffset) << "): " << val << "\n";
            return ArgParse::Error;
        }
        ha.hasOffset = true;
        ha.offsetX = x;
        ha.offsetY = y;
    } else if (sub == "scale") {
        double v = 0.0;
        if (!ranged(kHtmlMotionEditMinScale, kHtmlMotionEditMaxScale, v)) return ArgParse::Error;
        ha.scale = v;
    } else if (sub == "rotation") {
        double v = 0.0;
        if (!ranged(-kHtmlMotionEditMaxRotation, kHtmlMotionEditMaxRotation, v)) return ArgParse::Error;
        ha.rotation = v;
    } else if (sub == "color") {
        if (!needValTmp()) return ArgParse::Error;
        if (!val.empty() && !IsValidHtmlMotionColor(val)) {
            std::cerr << "Invalid --html-color (expected #RRGGBB or an empty value to reset): " << val << "\n";
            return ArgParse::Error;
        }
        std::string lower = val;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        ha.color = lower;
    } else if (sub == "weight") {
        uint32_t n = 0;
        if (!needValTmp() || !ParseUInt32Strict(val, n) ||
            !(n == 0 || (n >= static_cast<uint32_t>(kHtmlMotionEditMinFontWeight) && n <= static_cast<uint32_t>(kHtmlMotionEditMaxFontWeight)))) {
            std::cerr << "Invalid --html-weight (expected " << kHtmlMotionEditMinFontWeight << "-" << kHtmlMotionEditMaxFontWeight
                      << " or 0 to reset): " << val << "\n";
            return ArgParse::Error;
        }
        ha.weight = static_cast<int>(n);
    } else if (sub == "image") {
        if (!needVal(ha.imagePath) || ha.imagePath.empty()) {
            std::cerr << "Invalid --html-image (expected an image path).\n";
            return ArgParse::Error;
        }
    } else if (sub == "camera-slot") {
        bool flag = true;
        if (!boolFlag(flag)) return ArgParse::Error;
        ha.cameraSlot = flag;
    } else if (sub == "slot-rect") {
        double l = 0.0, t = 0.0, w = 0.0, h = 0.0;
        if (!needValTmp() || !ParseFourDoubles(val, l, t, w, h) || !(w > 0.0) || !(h > 0.0) ||
            !(l >= 0.0 && t >= 0.0 && l + w <= 1.0 + 1e-9 && t + h <= 1.0 + 1e-9)) {
            std::cerr << "Invalid --html-slot-rect (expected l,t,w,h inside [0, 1] with w,h > 0): " << val << "\n";
            return ArgParse::Error;
        }
        ha.hasSlotRect = true;
        ha.slotRect = NormalizedRect2D{l, t, w, h};
    } else if (sub == "slot-radius") {
        double v = 0.0;
        if (!ranged(0.0, 1.0, v)) return ArgParse::Error;
        ha.slotRadius = v;
    } else if (sub == "audio") {
        bool flag = true;
        if (!boolFlag(flag)) return ArgParse::Error;
        ha.audioUnmuted = flag;
    } else if (sub == "gain") {
        double v = 0.0;
        if (!ranged(0.0, kHtmlMotionMaxAudioGain, v)) return ArgParse::Error;
        ha.gain = v;
    } else if (sub == "opacity") {
        double v = 0.0;
        if (!ranged(0.0, 1.0, v)) return ArgParse::Error;
        ha.opacity = v;
        overlayProp("opacity");
    } else if (sub == "fade-in") {
        std::optional<int64_t> out;
        if (!fadeOpt(out)) return ArgParse::Error;
        ha.fadeIn100ns = out;
        overlayProp("fade-in");
    } else if (sub == "fade-out") {
        std::optional<int64_t> out;
        if (!fadeOpt(out)) return ArgParse::Error;
        ha.fadeOut100ns = out;
        overlayProp("fade-out");
    } else if (sub == "track") {
        uint32_t n = 0;
        if (!needValTmp() || !ParseUInt32Strict(val, n) || n >= static_cast<uint32_t>(kHtmlMotionMaxOverlayTracks)) {
            std::cerr << "Invalid --html-track (expected 0-" << (kHtmlMotionMaxOverlayTracks - 1) << "): " << val << "\n";
            return ArgParse::Error;
        }
        ha.track = static_cast<int>(n);
    } else if (sub == "label") {
        if (!needValTmp()) return ArgParse::Error;
        ha.label = val;
    } else {
        htmlOnlyOptions.pop_back();
        return ArgParse::NotHandled;
    }
    return ArgParse::Ok;
}

int RunTimelineCanvasCommand(
    const CanvasSceneArgs& ca,
    bool hasClipId,
    const std::string& clipId,
    bool hasAtSec,
    double atSec,
    bool hasDuration,
    double durationSec)
{
    if (!ca.anyEdit) {
        std::cerr << "Error: --timeline-canvas requires at least one canvas/crop/bg/card/mockup/camera/cut option.\n";
        return 1;
    }
    const std::string dir = ResolvePackageDirUtf8(ca.packagePath);
    Result<EditTimeline> loaded = LoadEditTimeline(dir);
    if (!loaded.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(loaded.error.code) << "]: " << loaded.error.message << "\n";
        return 1;
    }
    EditTimeline cur = std::move(loaded.value);
    auto step = [&](Result<EditTimeline> r) -> bool {
        if (!r.Ok()) {
            std::cerr << "Timeline canvas edit failed [" << ToString(r.error.code) << "]: " << r.error.message << "\n";
            return false;
        }
        cur = std::move(r.value);
        return true;
    };

    // Canvas aspect / size / ratio
    if (ca.aspectPreset || ca.hasCustomSize || ca.hasCustomRatio) {
        CanvasLayoutConfig cfg = cur.scene.canvas;
        if (ca.aspectPreset) cfg.aspectPreset = *ca.aspectPreset;
        if (ca.hasCustomSize) {
            cfg.aspectPreset = CanvasAspectPreset::Custom;
            cfg.customWidth = ca.customW;
            cfg.customHeight = ca.customH;
        } else if (ca.hasCustomRatio) {
            cfg.aspectPreset = CanvasAspectPreset::Custom;
            cfg.customWidth = 0;
            cfg.customHeight = 0;
            cfg.customAspectWidth = ca.customRatioW;
            cfg.customAspectHeight = ca.customRatioH;
        }
        if (!step(SetTimelineCanvasLayout(cur, cfg))) return 1;
    }

    // Crop
    if (ca.cropClear) {
        if (hasClipId) {
            if (!step(ClearTimelineClipCrop(cur, clipId))) return 1;
        } else {
            if (!step(SetTimelineSourceCrop(cur, NormalizedRect2D{0.0, 0.0, 1.0, 1.0}))) return 1;
        }
    }
    if (ca.hasCropRect) {
        if (hasClipId) {
            if (!step(SetTimelineClipCrop(cur, clipId, ca.cropRect))) return 1;
        } else {
            if (!step(SetTimelineSourceCrop(cur, ca.cropRect))) return 1;
        }
    }

    // Background
    if (ca.bgEnabled || ca.bgKind || ca.bgSolidColor || ca.bgPattern || ca.bgPatternDensity ||
        ca.bgPatternOpacity || ca.bgDynamic || ca.bgDynamicSpeed || ca.bgMediaPath ||
        ca.bgFit || ca.bgLoop || ca.bgWinWallpaper) {
        CanvasBackgroundConfig bg = cur.scene.background;
        bool enable = ca.bgEnabled.value_or(true);
        if (ca.bgKind) bg.kind = *ca.bgKind;
        if (ca.bgSolidColor) bg.solidColorRgba = *ca.bgSolidColor;
        if (ca.bgPattern) {
            bg.pattern.type = *ca.bgPattern;
            if (!ca.bgKind) bg.kind = BackgroundKind::Pattern;
        }
        if (ca.bgPatternDensity) bg.pattern.density = *ca.bgPatternDensity;
        if (ca.bgPatternOpacity) bg.pattern.opacity = *ca.bgPatternOpacity;
        if (ca.bgDynamic) {
            bg.dynamic.type = *ca.bgDynamic;
            if (!ca.bgKind) bg.kind = BackgroundKind::DynamicShader;
        }
        if (ca.bgDynamicSpeed) bg.dynamic.speed = *ca.bgDynamicSpeed;
        if (ca.bgMediaPath) bg.media.filePathUtf8 = *ca.bgMediaPath;
        if (ca.bgFit) bg.media.fitMode = *ca.bgFit;
        if (ca.bgLoop) bg.media.loopEnabled = *ca.bgLoop;
        if (ca.bgWinWallpaper) {
            bg.windowsWallpaperPathUtf8 = *ca.bgWinWallpaper;
            if (!ca.bgKind) bg.kind = BackgroundKind::WindowsWallpaper;
        }
        if (!step(SetTimelineBackground(cur, bg, enable))) return 1;
    }

    // Card layout
    if (ca.cardPadding || ca.cardScale || ca.hasCardOffset || ca.cardRadius ||
        ca.cardBorder || ca.cardBorderColor || ca.cardShadow || ca.cardBlur) {
        CardLayoutSettings card = cur.scene.card;
        if (ca.cardPadding) card.paddingRatio = *ca.cardPadding;
        if (ca.cardScale) card.scale = *ca.cardScale;
        if (ca.hasCardOffset) { card.offsetX = ca.cardOffsetX; card.offsetY = ca.cardOffsetY; }
        if (ca.cardRadius) card.cornerRadiusPx = *ca.cardRadius;
        if (ca.cardBorder) card.borderWidthPx = *ca.cardBorder;
        if (ca.cardBorderColor) card.borderColorRgba = *ca.cardBorderColor;
        if (ca.cardShadow) {
            card.shadowIntensity = *ca.cardShadow;
            if (card.shadowBlurRadiusPx <= 0.0 && card.shadowIntensity > 0.0) {
                card.shadowBlurRadiusPx = 36.0;
                card.shadowOffsetYPx = 12.0;
            }
        }
        if (ca.cardBlur) card.backgroundBlurRadiusPx = *ca.cardBlur;
        if (!step(SetTimelineCardLayout(cur, card))) return 1;
    }

    // Mockup frame
    if (ca.mockupPreset || ca.mockupTitle || ca.mockupUrl || ca.mockupFollow3d || ca.mockupOrientation) {
        MockupSettings mk = cur.scene.mockup;
        if (ca.mockupPreset) mk.preset = *ca.mockupPreset;
        if (ca.mockupTitle) mk.windowTitle = *ca.mockupTitle;
        if (ca.mockupUrl) mk.addressBarText = *ca.mockupUrl;
        if (ca.mockupOrientation) mk.orientationMode = *ca.mockupOrientation;
        const bool follow3d = ca.mockupFollow3d.value_or(cur.scene.mockupFollow3dMotion);
        if (!step(SetTimelineMockup(cur, mk, follow3d))) return 1;
    }

    // Camera post layout (or target layout for --camera-motion-add)
    auto applyCamFields = [&](CameraPostLayout& cam) -> bool {
        if (ca.camEnable) cam.enabled = *ca.camEnable;
        if (ca.camShape) cam.shape = *ca.camShape;
        if (ca.camRadius) cam.cornerRadiusRatio = *ca.camRadius;
        if (ca.hasCamPos) { cam.centerX = ca.camCenterX; cam.centerY = ca.camCenterY; }
        if (ca.camSize) cam.sizeRatio = *ca.camSize;
        if (ca.camOpacity) cam.opacity = *ca.camOpacity;
        if (ca.camMirror) cam.mirrorHorizontal = *ca.camMirror;
        if (ca.camZoom) cam.framing.zoom = *ca.camZoom;
        if (ca.hasCamPan) { cam.framing.panX = ca.camPanX; cam.framing.panY = ca.camPanY; }
        if (ca.camAvoid) cam.avoidance.enabled = *ca.camAvoid;
        if (ca.camAvoidScale) cam.avoidance.minShrinkScale = *ca.camAvoidScale;
        if (ca.camSyncClear) cam.syncCurve.anchors.clear();
        for (const auto& anchor : ca.camSyncAnchors) {
            ErrorInfo err = UpsertCameraSyncAnchor(cam.syncCurve, anchor);
            if (!err.Ok()) {
                std::cerr << "Invalid camera sync anchor: " << err.message << "\n";
                return false;
            }
        }
        return true;
    };

    const bool hasCamPostEdits =
        ca.camEnable || ca.camShape || ca.camRadius || ca.hasCamPos || ca.camSize ||
        ca.camOpacity || ca.camMirror || ca.camZoom || ca.hasCamPan || ca.camAvoid ||
        ca.camAvoidScale || !ca.camSyncAnchors.empty() || ca.camSyncClear;

    if (ca.camMotionAdd) {
        CameraMotionClip cm{};
        cm.start100ns = SecTo100ns(hasAtSec ? atSec : 0.0);
        cm.duration100ns = SecTo100ns(hasDuration ? durationSec : 2.0);
        cm.transitionIn100ns = SecTo100ns(ca.camMotionInSec);
        cm.transitionOut100ns = SecTo100ns(ca.camMotionOutSec);
        cm.targetLayout = cur.scene.cameraPost;
        if (!applyCamFields(cm.targetLayout)) return 1;
        if (!step(AddCameraMotionClip(cur, std::move(cm)))) return 1;
    } else if (hasCamPostEdits) {
        CameraPostLayout cam = cur.scene.cameraPost;
        if (!applyCamFields(cam)) return 1;
        if (!step(SetTimelineCameraPost(cur, cam, true))) return 1;
    }

    if (!ca.camMotionRemoveId.empty()) {
        if (!step(RemoveCameraMotionClip(cur, ca.camMotionRemoveId))) return 1;
    }

    // Beauty
    if (ca.beautyEnable || ca.beautySmooth || ca.beautyBrighten) {
        CameraBeautySettings bt = cur.scene.beauty;
        if (ca.beautyEnable) bt.enabled = *ca.beautyEnable;
        else bt.enabled = true;
        if (ca.beautySmooth) bt.smoothStrength = *ca.beautySmooth;
        if (ca.beautyBrighten) bt.brightenStrength = *ca.beautyBrighten;
        if (!step(SetTimelineCameraBeauty(cur, bt))) return 1;
    }

    // Cut transition
    if (ca.cutTransitionSec || ca.cutEasing) {
        PresetTransitionConfig tr = cur.scene.cutTransition;
        if (ca.cutTransitionSec) tr.durationSec = *ca.cutTransitionSec;
        if (ca.cutEasing) tr.easing = *ca.cutEasing;
        if (!step(SetTimelineCutTransition(cur, tr))) return 1;
    }

    bool saved = false;
    if (!ca.dryRun) {
        ErrorInfo saveErr = SaveEditTimeline(dir, cur, true);
        if (!saveErr.Ok()) {
            std::cerr << "Save edit_timeline.json failed [" << ToString(saveErr.code) << "]: " << saveErr.message << "\n";
            return 1;
        }
        saved = true;
    }

    std::cout << "TIMELINE_CANVAS ok=1 saved=" << (saved ? 1 : 0)
              << " schema=" << cur.schemaVersion
              << " aspect=" << ToString(cur.scene.canvas.aspectPreset)
              << " bgEnabled=" << (cur.scene.backgroundEnabled ? 1 : 0)
              << " bgKind=" << ToString(cur.scene.background.kind)
              << " mockup=" << ToString(cur.scene.mockup.preset)
              << " cameraShape=" << ToString(cur.scene.cameraPost.shape)
              << " cameraMotions=" << cur.scene.cameraMotions.size()
              << " beauty=" << (cur.scene.beauty.enabled ? 1 : 0)
              << " clipCrops=" << cur.scene.clipCropOverrides.size()
              << " clipPresets=" << cur.scene.clipPresets.size()
              << " summary=\"" << FormatSceneSummary(cur.scene) << "\"\n";
    return 0;
}

// Property sub-options accepted by each visual clip family (see VisualCliArgs::usedProps).
template <size_t N>
bool VisualNameIn(const char* const (&names)[N], const std::string& s) {
    for (size_t i = 0; i < N; ++i) {
        if (s == names[i]) return true;
    }
    return false;
}

bool VisualPropApplies(VisualClipFamily family, const std::string& prop) {
    static const char* kCommon[] = {"rect", "fade-in", "fade-out", "track", "label"};
    static const char* kBlur[] = {"radius", "blur"};
    static const char* kSpotlight[] = {"radius", "dimming", "concentration"};
    static const char* kOverlay[] = {"radius", "opacity", "volume", "speed", "source-in", "mask", "follow-motion"};
    static const char* kSticker[] = {"image", "radius", "opacity", "rotation", "stroke", "stroke-color", "shadow", "backdrop",
                                     "hide-below", "follow-motion", "enter", "exit", "enter-dur", "exit-dur"};
    if (VisualNameIn(kCommon, prop)) return true;
    switch (family) {
        case VisualClipFamily::Blur: return VisualNameIn(kBlur, prop);
        case VisualClipFamily::Spotlight: return VisualNameIn(kSpotlight, prop);
        case VisualClipFamily::Overlay: return VisualNameIn(kOverlay, prop);
        case VisualClipFamily::Sticker: return VisualNameIn(kSticker, prop);
    }
    return false;
}

// Timing / rect / fade / track / label options shared by every visual clip family.
template <typename ClipT>
void ApplyVisualCommonProps(
    const VisualCliArgs& va,
    bool hasAtSec,
    bool hasDuration,
    int64_t start100ns,
    int64_t duration100ns,
    ClipT& c)
{
    const bool add = va.op != "update";
    if (add || hasAtSec) c.start100ns = start100ns;
    if (add || hasDuration) c.duration100ns = duration100ns;
    if (va.hasRect) c.rect = va.rect;
    if (va.fadeIn100ns) c.fadeIn100ns = *va.fadeIn100ns;
    if (va.fadeOut100ns) c.fadeOut100ns = *va.fadeOut100ns;
    if (va.track) c.track = *va.track;
    if (va.label) c.label = *va.label;
}

int RunTimelineVisualCommand(
    const VisualCliArgs& va,
    bool hasAtSec,
    double atSec,
    bool hasDuration,
    double durationSec,
    bool hasSourceId,
    const std::string& sourceId)
{
    auto require = [](bool ok, const std::string& message) {
        if (!ok) std::cerr << "Error: " << message << "\n";
        return ok;
    };
    if (!require(!va.op.empty(),
                 "--timeline-visual requires one operation: --visual-blur-add | --visual-spotlight-add | "
                 "--visual-overlay-add --source-id <id> | --visual-sticker-add --visual-image <path> | "
                 "--visual-update <id> | --visual-remove <id> | --visual-organize | --visual-above-camera <0|1>.")) {
        return 1;
    }
    const bool isAdd = va.op == "blur-add" || va.op == "spotlight-add" || va.op == "overlay-add" || va.op == "sticker-add";
    const bool timed = isAdd || va.op == "update";

    // Timing: --at-sec defaults to the timeline start and --duration to 2 s.
    const double at = hasAtSec ? atSec : 0.0;
    const double dur = hasDuration ? durationSec : 2.0;
    const int64_t start100ns = SecTo100ns(at);
    const int64_t duration100ns = SecTo100ns(dur);
    if (timed) {
        if (!require(std::isfinite(at) && at >= 0.0, "Invalid --at-sec (expected >= 0): " + FormatSec3(at))) return 1;
        if (!require(std::isfinite(dur) && duration100ns >= kVisualClipMinDuration100ns && duration100ns <= kVisualClipMaxDuration100ns,
                     "Invalid --duration for --visual-" + va.op + " (expected a positive length up to 12 h): " + FormatSec3(dur))) {
            return 1;
        }
    }
    if (va.op == "overlay-add" && !require(hasSourceId && !sourceId.empty(), "--visual-overlay-add requires --source-id <id>.")) return 1;
    if (va.op == "sticker-add" && !require(!va.imagePath.empty(), "--visual-sticker-add requires --visual-image <path>.")) return 1;
    if (va.op == "update" &&
        !require(!va.usedProps.empty() || hasAtSec || hasDuration,
                 "--visual-update requires at least one --visual-* property (or --at-sec / --duration).")) {
        return 1;
    }
    if (!timed) {
        if (!require(va.usedProps.empty(), "--visual-" + va.op + " does not take --visual-* property options.")) return 1;
        if (!require(!(hasAtSec || hasDuration),
                     "--visual-" + va.op + " does not take --at-sec / --duration (only --visual-blur-add, "
                     "--visual-spotlight-add, --visual-overlay-add, --visual-sticker-add and --visual-update do).")) {
            return 1;
        }
    }

    // Family of the clip being edited (update / remove resolve it from the existing clip).
    VisualClipFamily family = VisualClipFamily::Sticker;
    if (va.op == "blur-add") family = VisualClipFamily::Blur;
    else if (va.op == "spotlight-add") family = VisualClipFamily::Spotlight;
    else if (va.op == "overlay-add") family = VisualClipFamily::Overlay;

    const std::string dir = ResolvePackageDirUtf8(va.packagePath);
    Result<EditTimeline> loaded = LoadEditTimeline(dir);
    if (!loaded.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(loaded.error.code) << "]: " << loaded.error.message << "\n";
        return 1;
    }
    EditTimeline result = loaded.value;
    if (va.op == "update" || va.op == "remove") {
        if (result.visual.FindBlurRegion(va.targetId)) family = VisualClipFamily::Blur;
        else if (result.visual.FindSpotlight(va.targetId)) family = VisualClipFamily::Spotlight;
        else if (result.visual.FindOverlay(va.targetId)) family = VisualClipFamily::Overlay;
        else if (result.visual.FindSticker(va.targetId)) family = VisualClipFamily::Sticker;
        else {
            std::cerr << "Error: --visual-" << va.op << ": no visual clip with id '" << va.targetId << "'.\n";
            return 1;
        }
    }
    for (const std::string& prop : va.usedProps) {
        if (!require(VisualPropApplies(family, prop),
                     "--visual-" + prop + " is not valid for a " + ToString(family) + " clip.")) {
            return 1;
        }
    }
    // Privacy clips are source-normalized: their rect must lie inside the unit square.
    if (va.hasRect && (family == VisualClipFamily::Blur || family == VisualClipFamily::Spotlight)) {
        const NormalizedRect2D& r = va.rect;
        if (!require(r.left >= 0.0 && r.top >= 0.0 && r.left + r.width <= 1.0 && r.top + r.height <= 1.0,
                     "Invalid --visual-rect (expected l,t,w,h inside [0, 1] for privacy clips): " +
                         FormatNum(r.left) + "," + FormatNum(r.top) + "," + FormatNum(r.width) + "," + FormatNum(r.height))) {
            return 1;
        }
    }

    std::string detail;
    auto fail = [&](const Result<EditTimeline>& r) {
        std::cerr << "Visual edit (--visual-" << va.op << ") failed [" << ToString(r.error.code) << "]: " << r.error.message << "\n";
        return 1;
    };

    // Sticker image: copied into <package>/stickers (a dry run never writes to the package).
    std::string stickerRel;
    bool stickerCopied = false;
    auto cleanupSticker = [&]() {
        if (!stickerCopied || stickerRel.empty()) return;
        std::error_code ec;
        std::filesystem::remove(PathFromUtf8(dir) / PathFromUtf8(stickerRel), ec);
    };
    if (!va.imagePath.empty() && family == VisualClipFamily::Sticker) {
        if (va.dryRun) {
            std::error_code ec;
            const std::filesystem::path src = PathFromUtf8(va.imagePath);
            if (!require(std::filesystem::exists(src, ec) && std::filesystem::is_regular_file(src, ec),
                         "Sticker image not found: " + va.imagePath)) {
                return 1;
            }
            const std::filesystem::path rel = std::filesystem::weakly_canonical(src, ec).lexically_relative(
                std::filesystem::weakly_canonical(PathFromUtf8(dir), ec));
            const std::string relUtf8 = PathToUtf8(rel);
            stickerRel = (!rel.is_absolute() && !relUtf8.empty() && relUtf8 != "." && relUtf8.rfind("..", 0) != 0)
                ? relUtf8
                : "stickers/" + PathToUtf8(src.filename());
            for (char& ch : stickerRel) {
                if (ch == '\\') ch = '/';
            }
        } else {
            Result<std::string> copied = CopyStickerIntoPackage(dir, va.imagePath, &stickerCopied);
            if (!copied.Ok()) {
                std::cerr << "Sticker image copy failed [" << ToString(copied.error.code) << "]: " << copied.error.message << "\n";
                return 1;
            }
            stickerRel = copied.value;
        }
        detail += " image=" + stickerRel + " copied=" + std::to_string(stickerCopied ? 1 : 0);
    }

    if (va.op == "blur-add" || (va.op == "update" && family == VisualClipFamily::Blur)) {
        BlurRegionClip c{};
        if (va.op == "update") c = *result.visual.FindBlurRegion(va.targetId);
        else c.id = MakeUniqueVisualClipId(result, VisualClipFamily::Blur);
        ApplyVisualCommonProps(va, hasAtSec, hasDuration, start100ns, duration100ns, c);
        if (va.radius) c.cornerRadius = *va.radius;
        if (va.blurStrength) c.blurStrength = *va.blurStrength;
        detail += " id=" + c.id;   // before the clip is moved into the edit
        Result<EditTimeline> r = (va.op == "update") ? UpdateBlurRegionClip(result, c) : AddBlurRegionClip(result, std::move(c));
        if (!r.Ok()) { cleanupSticker(); return fail(r); }
        result = r.value;
    } else if (va.op == "spotlight-add" || (va.op == "update" && family == VisualClipFamily::Spotlight)) {
        SpotlightClip c{};
        if (va.op == "update") c = *result.visual.FindSpotlight(va.targetId);
        else c.id = MakeUniqueVisualClipId(result, VisualClipFamily::Spotlight);
        ApplyVisualCommonProps(va, hasAtSec, hasDuration, start100ns, duration100ns, c);
        if (va.radius) c.cornerRadius = *va.radius;
        if (va.dimming) c.dimming = *va.dimming;
        if (va.concentration) c.concentration = *va.concentration;
        detail += " id=" + c.id;
        Result<EditTimeline> r = (va.op == "update") ? UpdateSpotlightClip(result, c) : AddSpotlightClip(result, std::move(c));
        if (!r.Ok()) { cleanupSticker(); return fail(r); }
        result = r.value;
    } else if (va.op == "overlay-add" || (va.op == "update" && family == VisualClipFamily::Overlay)) {
        OverlayVideoClip c{};
        if (va.op == "update") c = *result.visual.FindOverlay(va.targetId);
        else c.id = MakeUniqueVisualClipId(result, VisualClipFamily::Overlay);
        ApplyVisualCommonProps(va, hasAtSec, hasDuration, start100ns, duration100ns, c);
        if (va.op == "overlay-add") c.sourceId = sourceId;
        if (va.sourceIn100ns) c.sourceIn100ns = *va.sourceIn100ns;
        if (va.speed) c.speed = *va.speed;
        if (va.followMotion) c.followMotion = *va.followMotion;
        if (va.opacity) c.opacity = *va.opacity;
        if (va.volume) c.volume = *va.volume;
        if (va.mask) c.mask = *va.mask;
        if (va.radius) c.maskCornerRadius = *va.radius;
        detail += " id=" + c.id + " source=" + c.sourceId;
        Result<EditTimeline> r = (va.op == "update") ? UpdateOverlayVideoClip(result, c) : AddOverlayVideoClip(result, std::move(c));
        if (!r.Ok()) { cleanupSticker(); return fail(r); }
        result = r.value;
    } else if (va.op == "sticker-add" || (va.op == "update" && family == VisualClipFamily::Sticker)) {
        StickerClip c{};
        if (va.op == "update") c = *result.visual.FindSticker(va.targetId);
        else c.id = MakeUniqueVisualClipId(result, VisualClipFamily::Sticker);
        ApplyVisualCommonProps(va, hasAtSec, hasDuration, start100ns, duration100ns, c);
        if (!stickerRel.empty()) c.imagePath = stickerRel;
        if (va.followMotion) c.followMotion = *va.followMotion;
        if (va.opacity) c.opacity = *va.opacity;
        if (va.radius) c.cornerRadius = *va.radius;
        if (va.rotationDeg) c.rotationDeg = *va.rotationDeg;
        if (va.strokeWidth) c.strokeWidth = *va.strokeWidth;
        if (va.strokeColor) c.strokeColorRgba = *va.strokeColor;
        if (va.shadow) c.shadow = *va.shadow;
        if (va.backdropBlur) c.backdropBlur = *va.backdropBlur;
        if (va.hideLayersBelow) c.hideLayersBelow = *va.hideLayersBelow;
        if (va.enterAnimation) c.enterAnimation = *va.enterAnimation;
        if (va.exitAnimation) c.exitAnimation = *va.exitAnimation;
        if (va.enterDuration100ns) c.enterDuration100ns = *va.enterDuration100ns;
        if (va.exitDuration100ns) c.exitDuration100ns = *va.exitDuration100ns;
        detail += " id=" + c.id;
        Result<EditTimeline> r = (va.op == "update") ? UpdateStickerClip(result, c) : AddStickerClip(result, std::move(c));
        if (!r.Ok()) { cleanupSticker(); return fail(r); }
        result = r.value;
    } else if (va.op == "remove") {
        Result<EditTimeline> r = RemoveBlurRegionClip(result, va.targetId);
        if (!r.Ok()) r = RemoveSpotlightClip(result, va.targetId);
        if (!r.Ok()) r = RemoveOverlayVideoClip(result, va.targetId);
        if (!r.Ok()) r = RemoveStickerClip(result, va.targetId);
        if (!r.Ok()) return fail(r);
        result = r.value;
        detail = " id=" + va.targetId;
    } else if (va.op == "organize") {
        size_t changed = 0;
        Result<EditTimeline> r = OrganizeVisualLayers(result, &changed);
        if (!r.Ok()) return fail(r);
        result = r.value;
        detail = " changed=" + std::to_string(changed);
    } else if (va.op == "above-camera") {
        Result<EditTimeline> r = SetVisualOverlaysAboveCamera(result, va.aboveCamera);
        if (!r.Ok()) return fail(r);
        result = r.value;
        detail = std::string(" aboveCamera=") + (va.aboveCamera ? "1" : "0");
    }

    // The listing reflects the state after the edit; when the edit is saved the
    // timeline is no longer the derived single-clip view of a legacy project.
    if (!va.dryRun) result.derivedFromLegacyProject = false;
    if (ReportEditedTimeline(dir, result) != 0) {
        cleanupSticker();
        return 1;
    }
    const VisualTrack& vis = result.visual;
    std::ostringstream line;
    line << "TIMELINE_VISUAL ok=1 saved=" << (va.dryRun ? 0 : 1)
         << " schema=" << result.schemaVersion
         << " op=" << va.op
         << " blurs=" << vis.blurRegions.size()
         << " spotlights=" << vis.spotlights.size()
         << " overlays=" << vis.overlays.size()
         << " stickers=" << vis.stickers.size()
         << " aboveCamera=" << (vis.overlaysAboveCamera ? 1 : 0)
         << detail;
    if (va.dryRun) {
        std::cout << line.str() << " (dry run)\n";
        return 0;
    }
    ErrorInfo saveErr = SaveEditTimeline(dir, result);
    if (!saveErr.Ok()) {
        cleanupSticker();
        std::cerr << "Save edit_timeline.json failed [" << ToString(saveErr.code) << "]: " << saveErr.message << "\n";
        return 1;
    }
    std::cout << line.str() << " file=" << EditTimelinePathUtf8(dir) << "\n";
    return 0;
}

int RunScenePresetCommand(
    const ScenePresetCliArgs& pa,
    bool hasClipId,
    const std::string& clipId)
{
    const std::string presetsDir = pa.presetsDirOverride.empty()
        ? GetScenePresetsDirUtf8()
        : pa.presetsDirOverride;

    if (pa.op == "list") {
        std::vector<std::string> skipped;
        auto res = ListScenePresetsInDirectory(presetsDir, &skipped);
        if (!res.Ok()) {
            std::cerr << "List scene presets failed: " << res.error.message << "\n";
            return 1;
        }
        std::cout << "SCENE_PRESET_LIST count=" << res.value.size()
                  << " skipped=" << skipped.size()
                  << " dir=" << presetsDir << "\n";
        for (const auto& p : res.value) {
            std::cout << "SCENE_PRESET id=" << p.id
                      << " name=\"" << p.name << "\""
                      << " default=" << (p.isDefaultForNewRecordings ? 1 : 0)
                      << " aspect=" << ToString(p.canvas.aspectPreset)
                      << " bg=" << ToString(p.background.kind)
                      << " mockup=" << ToString(p.mockup.preset) << "\n";
        }
        return 0;
    }

    if (pa.op == "save") {
        if (pa.presetId.empty()) {
            std::cerr << "Error: --scene-preset-save requires --scene-preset-id <id>.\n";
            return 1;
        }
        const std::string dir = ResolvePackageDirUtf8(pa.packagePath);
        auto loaded = LoadEditTimeline(dir);
        if (!loaded.Ok()) {
            std::cerr << "Timeline load failed: " << loaded.error.message << "\n";
            return 1;
        }
        ScenePreset preset = BuildScenePresetFromTimeline(
            loaded.value, pa.presetId, pa.presetName.empty() ? pa.presetId : pa.presetName);
        if (pa.isDefault) preset.isDefaultForNewRecordings = *pa.isDefault;
        ErrorInfo err = SaveScenePresetToDirectory(preset, presetsDir);
        if (!err.Ok()) {
            std::cerr << "Save scene preset failed: " << err.message << "\n";
            return 1;
        }
        std::cout << "SCENE_PRESET_SAVE ok=1 id=" << preset.id
                  << " default=" << (preset.isDefaultForNewRecordings ? 1 : 0)
                  << " dir=" << presetsDir << "\n";
        return 0;
    }

    if (pa.op == "apply") {
        if (pa.presetId.empty()) {
            std::cerr << "Error: --scene-preset-apply requires --scene-preset-id <id>.\n";
            return 1;
        }
        auto filePath = BuildScenePresetFilePathUtf8(pa.presetId, presetsDir);
        if (!filePath.Ok()) {
            std::cerr << "Invalid preset id: " << filePath.error.message << "\n";
            return 1;
        }
        auto presetRes = LoadScenePresetFromFile(filePath.value);
        if (!presetRes.Ok()) {
            std::cerr << "Load scene preset failed: " << presetRes.error.message << "\n";
            return 1;
        }
        const std::string dir = ResolvePackageDirUtf8(pa.packagePath);
        auto loaded = LoadEditTimeline(dir);
        if (!loaded.Ok()) {
            std::cerr << "Timeline load failed: " << loaded.error.message << "\n";
            return 1;
        }
        Result<EditTimeline> updated = hasClipId
            ? ApplyScenePresetToClip(loaded.value, clipId, presetRes.value)
            : ApplyScenePresetToTimeline(loaded.value, presetRes.value);
        if (!updated.Ok()) {
            std::cerr << "Apply scene preset failed: " << updated.error.message << "\n";
            return 1;
        }
        bool saved = false;
        if (!pa.dryRun) {
            ErrorInfo saveErr = SaveEditTimeline(dir, updated.value, true);
            if (!saveErr.Ok()) {
                std::cerr << "Save edit_timeline.json failed: " << saveErr.message << "\n";
                return 1;
            }
            saved = true;
        }
        std::cout << "SCENE_PRESET_APPLY ok=1 saved=" << (saved ? 1 : 0)
                  << " id=" << pa.presetId
                  << " scope=" << (hasClipId ? "clip" : "timeline")
                  << (hasClipId ? (" clipId=" + clipId) : std::string()) << "\n";
        return 0;
    }

    if (pa.op == "delete") {
        ErrorInfo err = DeleteScenePresetInDirectory(pa.presetId, presetsDir);
        if (!err.Ok()) {
            std::cerr << "Delete scene preset failed: " << err.message << "\n";
            return 1;
        }
        std::cout << "SCENE_PRESET_DELETE ok=1 id=" << pa.presetId << " dir=" << presetsDir << "\n";
        return 0;
    }

    std::cerr << "Unknown scene preset operation.\n";
    return 1;
}

int RunTimelineHtmlMotionCommand(
    const HtmlMotionCliArgs& ha,
    bool hasAtSec,
    double atSec,
    bool hasDurationArg,
    double durationSec)
{
    auto require = [](bool ok, const std::string& message) {
        if (!ok) std::cerr << "Error: " << message << "\n";
        return ok;
    };
    if (!require(!ha.op.empty(),
                 "--timeline-html-motion requires one operation: --html-add --template <id> | "
                 "--html-transition <id> --at-sec <sec> --duration <sec> | --html-update <id> | --html-remove <id>.")) {
        return 1;
    }
    const bool isAdd = ha.op == "add" || ha.op == "transition";
    const bool timed = isAdd || ha.op == "update";
    const bool hasElementProps = ha.hidden || ha.hasOffset || ha.scale || ha.rotation || ha.color || ha.weight ||
                                 !ha.imagePath.empty();
    const bool hasProps = ha.hasTemplate || !ha.params.empty() || !ha.elementId.empty() || hasElementProps ||
                          ha.cameraSlot || ha.hasSlotRect || ha.slotRadius || ha.audioUnmuted || ha.gain ||
                          ha.opacity || ha.fadeIn100ns || ha.fadeOut100ns || ha.label || ha.track >= 0;

    // Template of the clip: --template for --html-add, the value for --html-transition.
    std::string templateId = ha.templateId;
    if (ha.op == "transition") {
        if (!require(!ha.hasTemplate, "--html-transition takes the template id as its value (drop --template).")) return 1;
        templateId = ha.targetId;
        if (!require(IsValidHtmlMotionTemplateId(templateId),
                     "Invalid --html-transition template (expected chapter-opener|bullet-list|code-explainer|ending-follow): " +
                         templateId)) {
            return 1;
        }
    } else if (ha.op == "add") {
        if (!require(ha.hasTemplate, "--html-add requires --template <id>.")) return 1;
    } else if (!require(!ha.hasTemplate,
                        "--template is only valid with --html-add (remove the clip and add it again to change a template).")) {
        return 1;
    }
    if (ha.op == "transition" &&
        !require(hasAtSec && hasDurationArg, "--html-transition requires --at-sec <sec> and --duration <sec>.")) {
        return 1;
    }
    if (ha.op == "remove") {
        if (!require(!hasProps, "--html-remove does not take --html-* property options.")) return 1;
        if (!require(!(hasAtSec || hasDurationArg), "--html-remove does not take --at-sec / --duration.")) return 1;
    }
    if (ha.op == "update" &&
        !require(hasProps || hasAtSec || hasDurationArg, "--html-update requires at least one --html-* property (or --at-sec / --duration).")) {
        return 1;
    }
    const double at = hasAtSec ? atSec : 0.0;
    if (timed && !require(std::isfinite(at) && at >= 0.0, "Invalid --at-sec (expected >= 0): " + FormatSec3(at))) return 1;
    const int64_t at100ns = SecTo100ns(at);
    int64_t duration100ns = -1;
    if (hasDurationArg) {
        duration100ns = SecTo100ns(durationSec);
        if (!require(std::isfinite(durationSec) && duration100ns >= kHtmlMotionClipMinDuration100ns &&
                         duration100ns <= kHtmlMotionClipMaxDuration100ns,
                     "Invalid --duration (expected a positive length up to 12 h): " + FormatSec3(durationSec))) {
            return 1;
        }
    }
    if (!ha.elementId.empty()) {
        if (!require(hasElementProps,
                     "--html-element requires at least one element option (--html-hidden / --html-offset / --html-scale / "
                     "--html-rotation / --html-color / --html-weight / --html-image).")) {
            return 1;
        }
    } else if (!require(!hasElementProps,
                        "element options (--html-hidden / --html-offset / ...) require --html-element <el>.")) {
        return 1;
    }

    const std::string dir = ResolvePackageDirUtf8(ha.packagePath);
    Result<EditTimeline> loaded = LoadEditTimeline(dir);
    if (!loaded.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(loaded.error.code) << "]: " << loaded.error.message << "\n";
        return 1;
    }
    EditTimeline result = loaded.value;

    // Target of update / remove: an overlay or a main-track transition.
    bool targetIsTransition = false;
    if (ha.op == "update" || ha.op == "remove") {
        if (!result.htmlMotion.Find(ha.targetId)) {
            const EditClip* c = result.FindClip(ha.targetId);
            if (!require(c != nullptr && c->kind == EditClipKind::Motion,
                         "no HTML motion clip with id '" + ha.targetId + "' (see --timeline-info).")) {
                return 1;
            }
            targetIsTransition = true;
        }
    }
    if (ha.op == "update" && targetIsTransition) {
        for (const std::string& p : ha.overlayOnlyProps) {
            if (!require(false, "--html-" + p + " is only valid for overlay clips (--html-add).")) return 1;
        }
        if (!require(ha.track < 0, "--html-track is only valid for overlay clips (--html-add).")) return 1;
        if (!require(!(hasAtSec || hasDurationArg),
                     "--html-update of a transition does not take --at-sec / --duration (remove and insert it again).")) {
            return 1;
        }
    }
    if (ha.op == "transition") {
        // A transition is a main-track clip: the overlay-only properties are
        // rejected here, before anything is written to the package.
        for (const std::string& p : ha.overlayOnlyProps) {
            if (!require(false, "--html-" + p + " is only valid for overlay clips (--html-add).")) return 1;
        }
        if (!require(ha.track < 0, "--html-track is only valid for overlay clips (--html-add).")) return 1;
    }

    // Parameters / elements are declared by the template of the clip being edited.
    std::string declaredBy = templateId;
    if (!isAdd) {
        if (const HtmlMotionClipData* d = FindHtmlMotionClipData(result, ha.targetId)) declaredBy = d->templateId;
    }
    const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(declaredBy);
    if (!require(tpl != nullptr, "unknown HTML motion template: " + declaredBy)) return 1;
    if (hasDurationArg) {
        // The template's ceiling holds for new clips and for a re-timed
        // overlay alike; checked before the image copy so a rejected request
        // leaves nothing behind in the package.
        const int64_t max100ns = static_cast<int64_t>(std::llround(tpl->maxDurationSec * 1e7));
        const char* what = ha.op == "transition" ? "the transition" : "an overlay card";
        if (!require(duration100ns <= max100ns,
                     "Invalid --duration for " + declaredBy + " (" + std::string(what) +
                         " may last at most " + FormatNum(tpl->maxDurationSec) + " s).")) {
            return 1;
        }
    }
    for (const auto& [name, value] : ha.params) {
        const MotionParamDecl* decl = FindMotionParamDecl(*tpl, name);
        if (!require(decl != nullptr,
                     "template '" + declaredBy + "' declares no parameter '" + name + "' (see --html-template-list).")) {
            return 1;
        }
        std::string why;
        // (evaluate first: the reason is filled in by the validator)
        const bool valueOk = IsValidMotionParamValue(*decl, value, &why);
        if (!require(valueOk, "Invalid --html-param " + name + " value: " + why)) return 1;
    }
    if (!ha.elementId.empty()) {
        const MotionElementDecl* decl = FindMotionElementDecl(*tpl, ha.elementId);
        if (!require(decl != nullptr,
                     "template '" + declaredBy + "' declares no element '" + ha.elementId + "' (see --html-template-list).")) {
            return 1;
        }
        if ((ha.color || ha.weight) &&
            !require(decl->type == MotionElementType::Text, "--html-color / --html-weight apply to text elements only.")) {
            return 1;
        }
        if (!ha.imagePath.empty() &&
            !require(decl->type == MotionElementType::Image && tpl->hasImageSlot, "--html-image requires an image slot element.")) {
            return 1;
        }
    }

    std::string detail;
    auto fail = [&](const Result<EditTimeline>& r) {
        std::cerr << "HTML motion edit (--html-" << ha.op << ") failed [" << ToString(r.error.code) << "]: " << r.error.message << "\n";
        return 1;
    };

    // Image slot replacement: copied into <package>/html-motion (a dry run never writes to the package).
    std::string imageRel;
    bool imageCopied = false;
    auto cleanupImage = [&]() {
        if (!imageCopied || imageRel.empty()) return;
        std::error_code ec;
        std::filesystem::remove(PathFromUtf8(dir) / PathFromUtf8(imageRel), ec);
    };
    if (!ha.imagePath.empty()) {
        if (ha.dryRun) {
            Result<std::string> rel = ResolveHtmlMotionPackageImagePath(dir, ha.imagePath);
            if (!rel.Ok()) {
                std::cerr << "Image not found [" << ToString(rel.error.code) << "]: " << rel.error.message << "\n";
                return 1;
            }
            imageRel = rel.value;
        } else {
            Result<std::string> copied = CopyHtmlMotionImageIntoPackage(dir, ha.imagePath, &imageCopied);
            if (!copied.Ok()) {
                std::cerr << "Image copy failed [" << ToString(copied.error.code) << "]: " << copied.error.message << "\n";
                return 1;
            }
            imageRel = copied.value;
        }
        detail += " image=" + imageRel + " copied=" + std::to_string(imageCopied ? 1 : 0);
    }

    // Applies the data properties (params / element edit / camera slot / audio) to a clip by id.
    auto applyDataProps = [&](const std::string& id) -> bool {
        for (const auto& [name, value] : ha.params) {
            Result<EditTimeline> r = SetHtmlMotionParam(result, id, name, value);
            if (!r.Ok()) return false;
            result = r.value;
        }
        if (!ha.elementId.empty()) {
            MotionElementEdit edit;
            edit.elementId = ha.elementId;
            if (const HtmlMotionClipData* d = FindHtmlMotionClipData(result, id)) {
                if (const MotionElementEdit* existing = d->FindEdit(ha.elementId)) edit = *existing;
            }
            if (ha.hidden) edit.hidden = *ha.hidden;
            if (ha.hasOffset) {
                edit.offsetX = ha.offsetX;
                edit.offsetY = ha.offsetY;
            }
            if (ha.scale) edit.scale = *ha.scale;
            if (ha.rotation) edit.rotationDeg = *ha.rotation;
            if (ha.color) edit.color = *ha.color;
            if (ha.weight) edit.fontWeight = *ha.weight;
            if (!imageRel.empty()) edit.imagePath = imageRel;
            Result<EditTimeline> r = SetHtmlMotionElementEdit(result, id, edit);
            if (!r.Ok()) return false;
            result = r.value;
        }
        if (ha.cameraSlot || ha.hasSlotRect) {
            const HtmlMotionClipData* d = FindHtmlMotionClipData(result, id);
            const bool show = ha.cameraSlot ? *ha.cameraSlot : (d && d->showCameraSlot);
            const NormalizedRect2D rect = ha.hasSlotRect ? ha.slotRect : (d ? d->cameraSlotRect : NormalizedRect2D{});
            Result<EditTimeline> r = SetHtmlMotionCameraSlot(result, id, show, rect);
            if (!r.Ok()) return false;
            result = r.value;
        }
        if (ha.slotRadius || ha.audioUnmuted || ha.gain) {
            // Slot radius and audio are plain data fields: applied together on
            // a copy, validated as a whole by SetHtmlMotionClipData.
            HtmlMotionClipData data = *FindHtmlMotionClipData(result, id);
            if (ha.slotRadius) data.slotCornerRadius = *ha.slotRadius;
            if (ha.audioUnmuted) data.audioMuted = !*ha.audioUnmuted;
            if (ha.gain) data.audioGain = *ha.gain;
            Result<EditTimeline> r = SetHtmlMotionClipData(result, id, std::move(data));
            if (!r.Ok()) return false;
            result = r.value;
        }
        return true;
    };

    std::string clipId;
    if (ha.op == "add") {
        HtmlMotionClip c{};
        c.id = MakeUniqueHtmlMotionClipId(result);
        c.start100ns = at100ns;
        c.duration100ns = duration100ns > 0 ? duration100ns : SecTo100ns(tpl->defaultDurationSec);
        c.track = ha.track;
        c.data = MakeHtmlMotionClipData(tpl->id);
        c.opacity = ha.opacity.value_or(1.0);
        c.fadeIn100ns = ha.fadeIn100ns.value_or(kHtmlMotionDefaultFade100ns);
        c.fadeOut100ns = ha.fadeOut100ns.value_or(kHtmlMotionDefaultFade100ns);
        c.label = ha.label.value_or("");
        clipId = c.id;
        Result<EditTimeline> r = AddHtmlMotionOverlay(result, std::move(c));
        if (!r.Ok()) { cleanupImage(); return fail(r); }
        result = r.value;
        if (!applyDataProps(clipId)) { cleanupImage(); return fail(Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "clip data rejected")); }
    } else if (ha.op == "transition") {
        HtmlMotionTemplateId tplId{};
        ParseHtmlMotionTemplateId(templateId, tplId);
        Result<EditTimeline> r = InsertHtmlMotionTransition(
            result, tplId, at100ns, duration100ns, MakeHtmlMotionClipData(tplId));
        if (!r.Ok()) { cleanupImage(); return fail(r); }
        result = r.value;
        const EditClip* inserted = result.ClipAt(at100ns);
        if (!require(inserted != nullptr && inserted->kind == EditClipKind::Motion, "the transition was not found after insertion.")) {
            cleanupImage();
            return 1;
        }
        clipId = inserted->id;
        if (!applyDataProps(clipId)) { cleanupImage(); return fail(Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "clip data rejected")); }
        if (ha.label) {
            Result<EditTimeline> lr = SetClipLabel(result, clipId, *ha.label);
            if (!lr.Ok()) { cleanupImage(); return fail(lr); }
            result = lr.value;
        }
    } else if (ha.op == "update") {
        clipId = ha.targetId;
        if (targetIsTransition) {
            if (!applyDataProps(clipId)) { cleanupImage(); return fail(Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "clip data rejected")); }
            if (ha.label) {
                Result<EditTimeline> lr = SetClipLabel(result, clipId, *ha.label);
                if (!lr.Ok()) { cleanupImage(); return fail(lr); }
                result = lr.value;
            }
        } else {
            HtmlMotionClip c = *result.htmlMotion.Find(ha.targetId);
            if (hasAtSec) c.start100ns = at100ns;
            if (hasDurationArg) c.duration100ns = duration100ns;
            if (ha.track >= 0) c.track = ha.track;
            if (ha.opacity) c.opacity = *ha.opacity;
            if (ha.fadeIn100ns) c.fadeIn100ns = *ha.fadeIn100ns;
            if (ha.fadeOut100ns) c.fadeOut100ns = *ha.fadeOut100ns;
            if (ha.label) c.label = *ha.label;
            Result<EditTimeline> r = UpdateHtmlMotionOverlay(result, c);
            if (!r.Ok()) { cleanupImage(); return fail(r); }
            result = r.value;
            if (!applyDataProps(clipId)) { cleanupImage(); return fail(Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "clip data rejected")); }
        }
    } else { // remove
        clipId = ha.targetId;
        Result<EditTimeline> r = targetIsTransition ? RippleDeleteClip(result, ha.targetId)
                                                    : RemoveHtmlMotionOverlay(result, ha.targetId);
        if (!r.Ok()) { cleanupImage(); return fail(r); }
        result = r.value;
    }

    // The listing reflects the state after the edit; when the edit is saved the
    // timeline is no longer the derived single-clip view of a legacy project.
    if (!ha.dryRun) result.derivedFromLegacyProject = false;
    if (ReportEditedTimeline(dir, result) != 0) {
        cleanupImage();
        return 1;
    }
    std::ostringstream line;
    line << "TIMELINE_HTML_MOTION ok=1 saved=" << (ha.dryRun ? 0 : 1)
         << " schema=" << result.schemaVersion
         << " op=" << ha.op
         << " overlays=" << result.htmlMotion.overlays.size()
         << " transitions=" << HtmlMotionTransitionCount(result)
         << " id=" << clipId;
    if (ha.op != "remove") {
        if (const HtmlMotionClipData* d = FindHtmlMotionClipData(result, clipId)) {
            line << " template=" << d->templateId
                 << " params=" << d->params.size()
                 << " edits=" << d->edits.size()
                 << " cameraSlot=" << (d->showCameraSlot ? 1 : 0)
                 << " audioMuted=" << (d->audioMuted ? 1 : 0);
        }
    }
    line << detail;
    if (ha.dryRun) {
        std::cout << line.str() << " (dry run)\n";
        return 0;
    }
    ErrorInfo saveErr = SaveEditTimeline(dir, result);
    if (!saveErr.Ok()) {
        cleanupImage();
        std::cerr << "Save edit_timeline.json failed [" << ToString(saveErr.code) << "]: " << saveErr.message << "\n";
        return 1;
    }
    std::cout << line.str() << " file=" << (PathToUtf8(PathFromUtf8(dir) / PathFromUtf8(kEditTimelineFileName))) << "\n";
    return 0;
}

int RunHtmlTemplateList() {
    std::cout << std::fixed << std::setprecision(1);
    std::cout << "=== MortalSC HTML Motion Templates ===\n";
    for (const HtmlMotionTemplateInfo& t : HtmlMotionTemplates()) {
        std::cout << "HTML_TEMPLATE id=" << ToString(t.id)
                  << " name=" << t.name
                  << " defaultDurationSec=" << t.defaultDurationSec
                  << " maxDurationSec=" << t.maxDurationSec
                  << " opaqueBackground=" << (t.opaqueBackground ? 1 : 0)
                  << " audio=" << (t.hasAudio ? 1 : 0)
                  << " imageSlot=" << (t.hasImageSlot ? 1 : 0)
                  << " cameraSlot=" << (t.hasCameraSlot ? 1 : 0)
                  << " params=" << t.params.size()
                  << " elements=" << t.elements.size()
                  << " manifestOk=" << (HtmlMotionTemplateManifestJson(ToString(t.id)).empty() ? 0 : 1)
                  << "\n";
        std::cout << "  " << t.description << "\n";
        std::cout << "  params: ";
        for (size_t i = 0; i < t.params.size(); ++i) {
            const MotionParamDecl& p = t.params[i];
            std::cout << (i ? "; " : "") << p.name << ":" << ToString(p.type) << "='" << p.label << "'";
        }
        std::cout << "\n  elements: ";
        for (size_t i = 0; i < t.elements.size(); ++i) {
            std::cout << (i ? ", " : "") << t.elements[i].id << ":" << ToString(t.elements[i].type);
        }
        std::cout << "\n";
    }
    std::cout << "HTML_TEMPLATE_COUNT count=" << HtmlMotionTemplateCount()
              << " runtime=" << [&] {
                     const HtmlMotionEngine::Availability a = HtmlMotionEngine::Shared().Probe();
                     return a == HtmlMotionEngine::Availability::Available ? "available"
                            : a == HtmlMotionEngine::Availability::RuntimeMissing ? "missing" : "unavailable";
                 }()
              << " runtimeVersion=" << HtmlMotionEngine::Shared().runtimeVersion() << "\n";
    return 0;
}

int RunHtmlRenderCommand(
    const std::string& templateId,
    const std::string& outPng,
    bool hasAtSec,
    double atSec,
    const std::string& sizeArg,
    const std::vector<std::pair<std::string, std::string>>& params,
    bool showCameraSlot)
{
    auto require = [](bool ok, const std::string& message) {
        if (!ok) std::cerr << "Error: " << message << "\n";
        return ok;
    };
    if (!require(IsValidHtmlMotionTemplateId(templateId),
                 "Invalid --html-render template (expected chapter-opener|bullet-list|code-explainer|ending-follow): " + templateId)) {
        return 1;
    }
    if (!require(!outPng.empty(), "--html-render requires --out <png>.")) return 1;
    uint32_t width = 1920;
    uint32_t height = 1080;
    if (!sizeArg.empty()) {
        const size_t x = sizeArg.find_first_of("xX");
        uint32_t w = 0, h = 0;
        if (!require(x != std::string::npos && ParseUInt32Strict(sizeArg.substr(0, x), w) && ParseUInt32Strict(sizeArg.substr(x + 1), h) &&
                         w >= 16 && h >= 16 && w <= 7680 && h <= 4320,
                     "Invalid --html-size (expected WxH, 16..7680 x 16..4320): " + sizeArg)) {
            return 1;
        }
        width = w;
        height = h;
    }
    const double at = hasAtSec ? atSec : 1.0;
    if (!require(std::isfinite(at) && at >= 0.0 && at <= 3600.0, "Invalid --at-sec (expected 0-3600): " + FormatSec3(at))) return 1;
    const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(templateId);
    if (!require(tpl != nullptr, "unknown template: " + templateId)) return 1;

    HtmlMotionClipData data = MakeHtmlMotionClipData(tpl->id);
    for (const auto& [name, value] : params) {
        const MotionParamDecl* decl = FindMotionParamDecl(*tpl, name);
        if (!require(decl != nullptr, "template '" + templateId + "' declares no parameter '" + name + "' (see --html-template-list).")) return 1;
        std::string why;
        const bool valueOk = IsValidMotionParamValue(*decl, value, &why);   // fills `why`
        if (!require(valueOk, "Invalid --html-param " + name + " value: " + why)) return 1;
        if (!value.empty() && value != decl->defaultValue) data.params[name] = value;
    }
    data.showCameraSlot = showCameraSlot;

    HtmlMotionEngine& engine = HtmlMotionEngine::Shared();
    const HtmlMotionEngine::Availability avail = engine.Probe();
    if (avail != HtmlMotionEngine::Availability::Available) {
        // Exit 3: nothing is rendered, nothing is downloaded; the official guidance is the remedy.
        std::cerr << "HTML render unavailable: " << HtmlMotionEngine::MissingRuntimeGuidance() << "\n";
        std::cout << "HTML_RENDER success=0 reason=" << (avail == HtmlMotionEngine::Availability::RuntimeMissing ? "runtime-missing" : "engine-unavailable")
                  << " template=" << templateId << "\n";
        return 3;
    }
    const HtmlMotionRenderRequest req = MakeHtmlMotionRenderRequest(data, at, width, height, showCameraSlot, true, "");
    HtmlMotionBitmap bitmap;
    std::vector<HtmlMotionElementBox> boxes;
    ErrorInfo err = engine.RenderFrame(req, bitmap, &boxes);
    if (!err.Ok()) {
        std::cerr << "HTML render failed [" << ToString(err.code) << "]: " << err.message << "\n";
        std::cout << "HTML_RENDER success=0 template=" << templateId << "\n";
        return (err.message.rfind("WebView2", 0) == 0 || err.code == ErrorCode::RuntimeError) ? 3 : 1;
    }
    ErrorInfo pngErr = HtmlMotionEngine::WritePngFile(bitmap, outPng);
    if (!pngErr.Ok()) {
        std::cerr << "Save PNG failed [" << ToString(pngErr.code) << "]: " << pngErr.message << "\n";
        return 1;
    }
    // Alpha coverage: pixels touched by the template (transparent background excluded).
    uint64_t opaquePixels = 0;
    for (size_t p = 0; p < bitmap.bgra.size(); p += 4) {
        if (bitmap.bgra[p + 3] != 0) ++opaquePixels;
    }
    std::cout << "HTML_RENDER success=1 template=" << templateId
              << " path=" << outPng
              << " width=" << bitmap.width
              << " height=" << bitmap.height
              << " atSec=" << std::fixed << std::setprecision(3) << at
              << " opaquePixels=" << opaquePixels
              << " elements=" << boxes.size()
              << " runtimeVersion=" << engine.runtimeVersion() << "\n";
    return 0;
}

int RunPrerenderCacheCommand(
    const std::string& op,
    const std::string& packagePath,
    const TimelineExportOptions& exportOpts,
    const CliCompositorOverrides& comp)
{
    if (op == "stats") {
        const PrerenderCacheStats st = QueryPrerenderCacheStats();
        std::cout << "=== MortalSC Pre-render Cache ===\n"
                  << "Location:   " << GetPrerenderCacheDirUtf8() << "\n"
                  << "Entries:    " << st.entryCount << " (stale " << st.staleEntryCount << ")\n"
                  << "Size:       " << st.totalBytes << " bytes (" << st.FormattedTotal() << ")\n"
                  << "Residue:    " << st.tempBytes << " bytes\n"
                  << "Quota:      " << st.quotaBytes << " bytes\n";
        const PrerenderScheduleState schedule = QueryPrerenderScheduleState(false);
        std::cout << "Schedule:   onAc=" << (schedule.onAc ? 1 : 0) << " idleMs=" << schedule.idleMs
                  << " canStart=" << (schedule.CanStart() ? 1 : 0) << "\n";
        std::cout << "PRERENDER_CACHE entries=" << st.entryCount
                  << " totalBytes=" << st.totalBytes
                  << " total=" << st.FormattedTotal()
                  << " tempBytes=" << st.tempBytes
                  << " stale=" << st.staleEntryCount
                  << " quotaBytes=" << st.quotaBytes
                  << " onAc=" << (schedule.onAc ? 1 : 0)
                  << " idleMs=" << schedule.idleMs << "\n";
        return 0;
    }
    if (op == "clear") {
        uint64_t removed = 0;
        ErrorInfo err = ClearPrerenderCache(&removed);
        if (!err.Ok()) {
            std::cerr << "Cache clear failed [" << ToString(err.code) << "]: " << err.message << "\n";
            return 1;
        }
        std::cout << "PRERENDER_CACHE_CLEAR ok=1 removedBytes=" << removed << "\n";
        return 0;
    }
    // run: render every missing chunk of the package now.
    const std::string dir = ResolvePackageDirUtf8(packagePath);
    Result<EditTimeline> tl = LoadEditTimeline(dir);
    if (!tl.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(tl.error.code) << "]: " << tl.error.message << "\n";
        return 1;
    }
    TimelineExportOptions opts = exportOpts;
    if (comp.anySet) {
        Result<ProjectManifest> m = ReadProjectManifest(dir);
        CompositorSettings base = m.Ok() ? ResolveEffectiveProjectCompositor(m.value).settings : CompositorSettings{};
        opts.useCompositorOverride = true;
        opts.compositorOverride = comp.ApplyTo(base);
    }
    ErrorInfo optErr = ValidateTimelineExportOptions(opts, tl.value);
    if (!optErr.Ok()) {
        std::cerr << "Invalid export options [" << ToString(optErr.code) << "]: " << optErr.message << "\n";
        return 1;
    }
    Result<TimelineExportEstimate> est = EstimateTimelineExport(tl.value, opts);
    if (!est.Ok()) {
        std::cerr << "Export estimate failed [" << ToString(est.error.code) << "]: " << est.error.message << "\n";
        return 1;
    }
    PrerenderKeyInputs inputs{};
    {
        Result<ProjectManifest> m = ReadProjectManifest(dir);
        if (!m.Ok()) {
            std::cerr << "Project manifest failed [" << ToString(m.error.code) << "]: " << m.error.message << "\n";
            return 1;
        }
        const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(
            m.value, opts.useCompositorOverride ? &opts.compositorOverride : nullptr);
        // The resolved settings go into the key; the export's baked-cursor guard
        // is implied by the screen cursor-mode token + the mouse events stamp.
        inputs = BuildPrerenderKeyInputs(m.value, dir, opts, est.value, resolved.settings, resolved.legacyCaptureMetadataMissing);
    }
    std::vector<PrerenderSegment> plan = PlanPrerenderSegments(tl.value, est.value.fps);
    size_t cached = 0;
    size_t rendered = 0;
    size_t failed = 0;
    uint64_t bytes = 0;
    RunPrerenderCacheMaintenance(nullptr);
    for (PrerenderSegment& seg : plan) {
        seg.key = ComputePrerenderSegmentKey(tl.value, inputs, seg.start100ns, seg.duration100ns);
        if (LookupPrerenderSegment(seg)) {
            ++cached;
            continue;
        }
        PrerenderJobResult job = RenderPrerenderSegment(dir, tl.value, inputs, seg, &g_stopRequested);
        if (job.cancelled) {
            std::cout << "PRERENDER_RUN ok=0 cancelled=1 planned=" << plan.size() << " rendered=" << rendered
                      << " cached=" << cached << " failed=" << failed << " bytes=" << bytes << "\n";
            return 4;
        }
        if (job.success) {
            ++rendered;
            bytes += job.bytes;
        } else {
            ++failed;
            std::cout << "PRERENDER_WARNING chunk " << seg.key << ": " << job.error.message << "\n";
        }
    }
    std::cout << "PRERENDER_RUN ok=1 planned=" << plan.size() << " rendered=" << rendered
              << " cached=" << cached << " failed=" << failed << " bytes=" << bytes << "\n";
    return failed > 0 && rendered == 0 && cached == 0 ? 1 : 0;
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
                  << " motion=" << ((!opts.disableMotion && !IsMotionIdentity(tl.value.motion)) ? 1 : 0)
                  << " scene=" << (!IsSceneIdentity(tl.value.scene) ? 1 : 0)
                  << " visual=" << (!IsVisualIdentity(tl.value.visual) ? 1 : 0)
                  << " html=" << (!IsHtmlMotionIdentity(tl.value) ? 1 : 0)
                  << " clampedForCodec=" << (e.clampedForCodec ? 1 : 0) << "\n";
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
              << " poster=" << (r.posterCaptured ? 1 : 0)
              << " scene=" << (r.sceneApplied ? 1 : 0)
              << " visual=" << (r.visualApplied ? 1 : 0)
              << " clampedForCodec=" << (r.clampedForCodec ? 1 : 0)
              // v0.11 audio mix (appended)
              << " audioDucking=" << (r.audioDuckingApplied ? 1 : 0)
              << " audioLoudness=" << (r.audioLoudnessApplied ? 1 : 0)
              << " audioLoudnessGainDb=" << r.audioLoudnessGainDb
              << " audioIntegratedLufs=" << r.audioIntegratedLufs
              << " audioLoudnessFromCache=" << (r.audioLoudnessFromCache ? 1 : 0)
              // v0.13 subtitles (appended)
              << " subtitles=" << (r.subtitlesApplied ? 1 : 0)
              << " subtitleFrames=" << r.subtitleFrames
              // v0.14 HTML motion + pre-render cache (appended)
              << " html=" << (r.htmlApplied ? 1 : 0)
              << " htmlFrames=" << r.htmlFrames
              << " prerenderSegments=" << r.prerenderSegmentsUsed
              << " prerenderFrames=" << r.prerenderFrames << "\n";
    return 0;
}

// ---------------------------------------------------------------------------
// v0.13 CLI handlers: acoustic pause analysis/tightening, bilingual subtitles,
// SRT import/export, and compliant tiered speech recognition.
// ---------------------------------------------------------------------------

struct PauseCliArgs {
    std::string analyzePackage;
    std::string tightenPackage;
    AcousticPauseConfig config{};
    AudioExtractTrackScope scope = AudioExtractTrackScope::AutoPreferMic;
    bool dryRun = false;
};

struct SubtitleCliArgs {
    std::string packagePath;
    std::string importSrtPackage;
    std::string importSrtPath;
    std::string exportSrtPackage;
    std::string exportSrtPath;
    SrtLanguageSlot srtSlot = SrtLanguageSlot::Bilingual;
    bool srtBom = true;
    bool srtCrlf = true;
    bool dryRun = false;

    std::optional<bool> enabled;
    std::optional<std::string> fontFamily;
    std::optional<double> fontScale;
    std::optional<double> bottomMargin;
    std::optional<std::string> primaryColor;
    std::optional<std::string> secondaryColor;
    std::optional<double> backdropOpacity;
    std::optional<bool> bold;
    std::optional<bool> showPrimary;
    std::optional<bool> showSecondary;
    std::optional<SubtitleBilingualMode> bilingualMode;
    std::optional<SubtitleAnimationStyle> animation;
    std::optional<int64_t> animMs;
    std::optional<bool> holdToNext;

    bool hasAdd = false;
    bool hasAddPrimary = false;
    bool hasAddSecondary = false;
    double addStartSec = 0.0;
    double addEndSec = 0.0;
    std::string addPrimary;
    std::string addSecondary;
    std::string splitCueId;
    std::string snapCueId;
    std::string removeCueId;
    bool clearCues = false;
};

struct TranscribeCliArgs {
    bool checkPacks = false;
    std::string packagePath;
    SpeechRecognitionChannel channel = SpeechRecognitionChannel::WindowsOffline;
    std::string languageTag = "zh-CN";
    bool filterFillers = true;
    AudioExtractTrackScope audioScope = AudioExtractTrackScope::AutoPreferMic;
    std::string apiUrlOverride;
    std::string apiModelOverride;
    bool dryRun = false;
};

int RunPauseAnalysisOrTightenCommand(const PauseCliArgs& pa) {
    const bool tighten = !pa.tightenPackage.empty();
    const std::string dir = ResolvePackageDirUtf8(tighten ? pa.tightenPackage : pa.analyzePackage);
    ErrorInfo cfgErr = ValidateAcousticPauseConfig(pa.config);
    if (!cfgErr.Ok()) {
        std::cerr << "Invalid pause configuration: " << cfgErr.message << "\n";
        return 1;
    }
    auto loaded = LoadEditTimeline(dir);
    if (!loaded.Ok()) {
        std::cerr << "Timeline load failed: " << loaded.error.message << "\n";
        return 1;
    }
    auto repRes = AnalyzeTimelineAcousticPauses(dir, loaded.value, pa.scope, pa.config, nullptr, &g_stopRequested);
    if (!repRes.Ok()) {
        std::cerr << "Pause analysis failed [" << ToString(repRes.error.code) << "]: " << repRes.error.message << "\n";
        return repRes.error.code == ErrorCode::Cancelled ? 4 : 1;
    }
    const AcousticPauseReport& rep = repRes.value;
    std::cout << std::fixed << std::setprecision(3);
    std::cout << "PAUSE_ANALYSIS count=" << rep.pauses.size()
              << " totalPauseSec=" << (static_cast<double>(rep.totalPauseDuration100ns) / 1e7)
              << " reducibleSec=" << (static_cast<double>(rep.totalReducibleDuration100ns) / 1e7)
              << " noiseFloorDb=" << std::setprecision(1) << rep.noiseFloorDbfs
              << " thresholdDb=" << rep.effectiveThresholdDbfs
              << " padFrames=" << pa.config.keepFramesPerSide
              << " audioScope=" << ToString(pa.scope) << "\n";
    for (const auto& s : rep.perSource) {
        std::cout << "PAUSE_SOURCE id=" << s.sourceId
                  << " pauses=" << s.pauseCount
                  << " totalSec=" << std::setprecision(3) << (static_cast<double>(s.totalPauseDuration100ns) / 1e7)
                  << " reducibleSec=" << (static_cast<double>(s.reducibleDuration100ns) / 1e7) << "\n";
    }

    if (!tighten) return 0;

    auto planRes = PlanPauseTightenCuts(rep, pa.config);
    if (!planRes.Ok()) {
        std::cerr << "Plan pause tighten failed: " << planRes.error.message << "\n";
        return 1;
    }
    auto applied = ApplyPauseTightenToTimelineDetailed(loaded.value, planRes.value);
    if (!applied.Ok()) {
        std::cerr << "Apply pause tighten failed: " << applied.error.message << "\n";
        return 1;
    }
    bool saved = false;
    if (!pa.dryRun && applied.value.appliedCuts > 0) {
        ErrorInfo saveErr = SaveEditTimeline(dir, applied.value.timeline, true);
        if (!saveErr.Ok()) {
            std::cerr << "Save edit_timeline.json failed: " << saveErr.message << "\n";
            return 1;
        }
        saved = true;
    }
    std::cout << "TIMELINE_TIGHTEN_PAUSES ok=1 saved=" << (saved ? 1 : 0)
              << " cuts=" << applied.value.appliedCuts
              << " skipped=" << (applied.value.skippedCuts + planRes.value.skippedFullSpanCount)
              << " savedSec=" << std::setprecision(3) << (static_cast<double>(applied.value.actualRemoved100ns) / 1e7)
              << " newDurationSec=" << (static_cast<double>(applied.value.timeline.Duration100ns()) / 1e7) << "\n";
    return 0;
}

int RunSubtitleCommand(const SubtitleCliArgs& sa, const PauseCliArgs& pauseRef) {
    if (!sa.importSrtPackage.empty()) {
        const std::string dir = ResolvePackageDirUtf8(sa.importSrtPackage);
        auto loaded = LoadEditTimeline(dir);
        if (!loaded.Ok()) {
            std::cerr << "Timeline load failed: " << loaded.error.message << "\n";
            return 1;
        }
        auto imported = ImportSrtIntoTimeline(loaded.value, sa.importSrtPath, sa.srtSlot);
        if (!imported.Ok()) {
            std::cerr << "Import SRT failed: " << imported.error.message << "\n";
            return 1;
        }
        bool saved = false;
        if (!sa.dryRun) {
            ErrorInfo err = SaveEditTimeline(dir, imported.value, true);
            if (!err.Ok()) {
                std::cerr << "Save edit_timeline.json failed: " << err.message << "\n";
                return 1;
            }
            saved = true;
        }
        std::cout << "TIMELINE_IMPORT_SRT ok=1 saved=" << (saved ? 1 : 0)
                  << " cues=" << imported.value.subtitles.cues.size()
                  << " slot=" << ToString(sa.srtSlot) << "\n";
        return 0;
    }

    if (!sa.exportSrtPackage.empty()) {
        const std::string dir = ResolvePackageDirUtf8(sa.exportSrtPackage);
        auto loaded = LoadEditTimeline(dir);
        if (!loaded.Ok()) {
            std::cerr << "Timeline load failed: " << loaded.error.message << "\n";
            return 1;
        }
        SrtSerializeOptions opts{};
        opts.slot = sa.srtSlot;
        opts.includeUtf8Bom = sa.srtBom;
        opts.useCrlf = sa.srtCrlf;
        ErrorInfo err = ExportSrtFile(loaded.value.subtitles.cues, sa.exportSrtPath, opts);
        if (!err.Ok()) {
            std::cerr << "Export SRT failed: " << err.message << "\n";
            return 1;
        }
        std::cout << "TIMELINE_EXPORT_SRT ok=1 path=" << sa.exportSrtPath
                  << " cues=" << loaded.value.subtitles.cues.size()
                  << " slot=" << ToString(sa.srtSlot)
                  << " bom=" << (sa.srtBom ? 1 : 0)
                  << " crlf=" << (sa.srtCrlf ? 1 : 0) << "\n";
        return 0;
    }

    const std::string dir = ResolvePackageDirUtf8(sa.packagePath);
    auto loaded = LoadEditTimeline(dir);
    if (!loaded.Ok()) {
        std::cerr << "Timeline load failed: " << loaded.error.message << "\n";
        return 1;
    }
    EditTimeline cur = std::move(loaded.value);
    bool mutated = false;

    if (sa.enabled) {
        auto r = SetTimelineSubtitleEnabled(cur, *sa.enabled);
        if (!r.Ok()) { std::cerr << "Subtitle edit failed: " << r.error.message << "\n"; return 1; }
        cur = std::move(r.value);
        mutated = true;
    }
    if (sa.fontFamily || sa.fontScale || sa.bottomMargin || sa.primaryColor || sa.secondaryColor ||
        sa.backdropOpacity || sa.bold || sa.showPrimary || sa.showSecondary || sa.bilingualMode ||
        sa.animation || sa.animMs || sa.holdToNext) {
        SubtitleStyle st = cur.subtitles.style;
        if (sa.fontFamily) st.fontFamily = *sa.fontFamily;
        if (sa.fontScale) st.fontSizeScale = *sa.fontScale;
        if (sa.bottomMargin) st.bottomMarginRatio = *sa.bottomMargin;
        if (sa.primaryColor) st.primaryColorHex = *sa.primaryColor;
        if (sa.secondaryColor) st.secondaryColorHex = *sa.secondaryColor;
        if (sa.backdropOpacity) st.backdropOpacity = *sa.backdropOpacity;
        if (sa.bold) st.bold = *sa.bold;
        if (sa.showPrimary) st.showPrimary = *sa.showPrimary;
        if (sa.showSecondary) st.showSecondary = *sa.showSecondary;
        if (sa.bilingualMode) st.bilingualMode = *sa.bilingualMode;
        if (sa.animation) st.animation = *sa.animation;
        if (sa.animMs) st.animationIn100ns = (*sa.animMs) * 10'000LL;
        if (sa.holdToNext) st.holdToNext = *sa.holdToNext;
        auto r = SetTimelineSubtitleStyle(cur, st);
        if (!r.Ok()) { std::cerr << "Invalid subtitle style: " << r.error.message << "\n"; return 1; }
        cur = std::move(r.value);
        mutated = true;
    }
    if (sa.clearCues) {
        auto r = ReplaceTimelineSubtitleCues(cur, {});
        if (!r.Ok()) { std::cerr << "Clear subtitles failed: " << r.error.message << "\n"; return 1; }
        cur = std::move(r.value);
        mutated = true;
    }
    if (sa.hasAdd) {
        SubtitleCue cue{};
        cue.start100ns = SecTo100ns(sa.addStartSec);
        cue.end100ns = SecTo100ns(sa.addEndSec);
        cue.primaryText = sa.addPrimary;
        cue.secondaryText = sa.addSecondary;
        auto r = AddTimelineSubtitleCue(cur, std::move(cue));
        if (!r.Ok()) { std::cerr << "Add subtitle cue failed: " << r.error.message << "\n"; return 1; }
        cur = std::move(r.value);
        mutated = true;
    }
    if (!sa.splitCueId.empty()) {
        auto r = SplitTimelineSubtitleCue(cur, sa.splitCueId);
        if (!r.Ok()) { std::cerr << "Split subtitle cue failed: " << r.error.message << "\n"; return 1; }
        cur = std::move(r.value);
        mutated = true;
    }
    if (!sa.snapCueId.empty()) {
        auto repRes = AnalyzeTimelineAcousticPauses(dir, cur, pauseRef.scope, pauseRef.config, nullptr, &g_stopRequested);
        if (!repRes.Ok()) { std::cerr << "Pause analysis for snap failed: " << repRes.error.message << "\n"; return 1; }
        auto r = SnapTimelineSubtitleCueToSilence(cur, sa.snapCueId, repRes.value.pauses, repRes.value.padEachSide100ns);
        if (!r.Ok()) { std::cerr << "Snap subtitle cue failed: " << r.error.message << "\n"; return 1; }
        cur = std::move(r.value);
        mutated = true;
    }
    if (!sa.removeCueId.empty()) {
        auto r = RemoveTimelineSubtitleCue(cur, sa.removeCueId);
        if (!r.Ok()) { std::cerr << "Remove subtitle cue failed: " << r.error.message << "\n"; return 1; }
        cur = std::move(r.value);
        mutated = true;
    }

    bool saved = false;
    if (mutated && !sa.dryRun) {
        ErrorInfo saveErr = SaveEditTimeline(dir, cur, true);
        if (!saveErr.Ok()) {
            std::cerr << "Save edit_timeline.json failed: " << saveErr.message << "\n";
            return 1;
        }
        saved = true;
    }

    const auto diags = AnalyzeSubtitleTrackDiagnostics(cur.subtitles);
    size_t warnCount = 0;
    for (const auto& d : diags) {
        if (d.overlongPrimary || d.overlongSecondary || d.abnormalPunctuation) ++warnCount;
    }
    std::cout << "TIMELINE_SUBTITLES ok=1 saved=" << (saved ? 1 : 0)
              << " enabled=" << (cur.subtitles.enabled ? 1 : 0)
              << " cues=" << cur.subtitles.cues.size()
              << " warnings=" << warnCount
              << " mode=" << ToString(cur.subtitles.style.bilingualMode)
              << " animation=" << ToString(cur.subtitles.style.animation)
              << " holdToNext=" << (cur.subtitles.style.holdToNext ? 1 : 0)
              << " font=\"" << cur.subtitles.style.fontFamily << "\"\n";
    return 0;
}

int RunSpeechCommand(const TranscribeCliArgs& ta) {
    if (ta.checkPacks) {
        const WindowsSpeechPackReport rep = ProbeWindowsSpeechLanguagePacks();
        std::cout << "SPEECH_PACKS winRt=" << (rep.winRtRuntimeAvailable ? 1 : 0)
                  << " sapi=" << (rep.sapiRuntimeAvailable ? 1 : 0)
                  << " systemLang=" << (rep.systemLanguageTag.empty() ? "unknown" : rep.systemLanguageTag)
                  << " count=" << rep.installedPacks.size()
                  << " settingsUri=" << rep.settingsUri << "\n";
        for (const auto& p : rep.installedPacks) {
            std::cout << "SPEECH_PACK lang=" << p.languageTag
                      << " winRt=" << (p.winRtAvailable ? 1 : 0)
                      << " sapi=" << (p.sapiOfflineAvailable ? 1 : 0)
                      << " name=\"" << p.displayName << "\"\n";
        }
        return 0;
    }

    const std::string dir = ResolvePackageDirUtf8(ta.packagePath);
    auto loaded = LoadEditTimeline(dir);
    if (!loaded.Ok()) {
        std::cerr << "Timeline load failed: " << loaded.error.message << "\n";
        return 1;
    }

    SpeechTranscribeOptions opts{};
    opts.channel = ta.channel;
    opts.languageTag = ta.languageTag;
    opts.filterFillers = ta.filterFillers;
    opts.audioScope = ta.audioScope;

    if (ta.channel == SpeechRecognitionChannel::ExternalCompatibleApi) {
        // Never mutate/migrate user config.json on disk during --dry-run (P3-3).
        auto cfgRes = LoadAppConfig({}, !ta.dryRun);
        if (cfgRes.Ok()) {
            opts.apiConfig.enabled = cfgRes.value.speechApiEnabled;
            opts.apiConfig.endpointUrl = cfgRes.value.speechApiEndpoint;
            opts.apiConfig.apiKey = cfgRes.value.speechApiKey;
            opts.apiConfig.model = cfgRes.value.speechApiModel;
        }
        if (!ta.apiUrlOverride.empty()) opts.apiConfig.endpointUrl = ta.apiUrlOverride;
        if (!ta.apiModelOverride.empty()) opts.apiConfig.model = ta.apiModelOverride;
        if (opts.apiConfig.apiKey.empty()) {
            wchar_t envBuf[512]{};
            if (GetEnvironmentVariableW(L"MORTALSC_SPEECH_API_KEY", envBuf, static_cast<DWORD>(std::size(envBuf))) > 0) {
                opts.apiConfig.apiKey = WideToUtf8(envBuf);
            }
        }
        ErrorInfo apiErr = ValidateSpeechApiConfig(opts.apiConfig);
        if (!apiErr.Ok()) {
            std::cerr << "Invalid speech API configuration: "
                      << RedactSecretsInText(apiErr.message, opts.apiConfig.apiKey) << "\n";
            return 1;
        }
    }

    if (ta.dryRun) {
        // Dry-run validates project, usable audio track availability (P3-7), channel/API config,
        // and local Windows speech packs without decoding/uploading audio or mutating disk state.
        ErrorInfo audioAvailErr = CheckTimelineAudioAvailableForAnalysis(dir, loaded.value, opts.audioScope);
        if (!audioAvailErr.Ok()) {
            std::cerr << "Speech dry-run failed: " << audioAvailErr.message << "\n";
            return 1;
        }
        if (ta.channel == SpeechRecognitionChannel::WindowsOffline) {
            const WindowsSpeechPackReport packRep = ProbeWindowsSpeechLanguagePacks();
            if (!HasWindowsSpeechLanguagePack(packRep, opts.languageTag, true)) {
                std::cerr << "Speech dry-run failed: missing Windows offline speech language pack for "
                          << opts.languageTag << " (open " << packRep.settingsUri << ").\n";
                std::cout << "SPEECH_MISSING_PACK lang=" << opts.languageTag << " settingsUri=" << packRep.settingsUri << "\n";
                return 1;
            }
        }
        std::cout << "TIMELINE_TRANSCRIBE ok=1 saved=0 dryRun=1"
                  << " channel=" << ToString(opts.channel)
                  << " lang=" << opts.languageTag
                  << " audioScope=" << ToString(opts.audioScope)
                  << " cues=" << loaded.value.subtitles.cues.size()
                  << " fillersRemoved=0"
                  << " usedV011Mix=0";
        if (ta.channel == SpeechRecognitionChannel::ExternalCompatibleApi) {
            std::cout << " endpoint=" << SanitizeEndpointForDisplay(opts.apiConfig.endpointUrl);
        }
        std::cout << "\n";
        return 0;
    }

    SpeechTranscribeResult tr = TranscribeTimelineToSubtitles(dir, loaded.value, opts, nullptr, nullptr, &g_stopRequested);
    if (!tr.success) {
        std::cerr << "Speech transcription failed [" << ToString(tr.error.code) << "]: "
                  << RedactSecretsInText(tr.error.message, opts.apiConfig.apiKey) << "\n";
        if (tr.missingLanguagePack) {
            std::cout << "SPEECH_MISSING_PACK lang=" << tr.languageTag << " settingsUri=" << tr.settingsUri << "\n";
        }
        return tr.error.code == ErrorCode::Cancelled ? 4 : 1;
    }

    auto updated = ReplaceTimelineSubtitleCues(loaded.value, tr.cues);
    if (!updated.Ok()) {
        std::cerr << "Apply transcribed subtitles failed: " << updated.error.message << "\n";
        return 1;
    }
    bool saved = false;
    if (!ta.dryRun) {
        ErrorInfo saveErr = SaveEditTimeline(dir, updated.value, true);
        if (!saveErr.Ok()) {
            std::cerr << "Save edit_timeline.json failed: " << saveErr.message << "\n";
            return 1;
        }
        saved = true;
    }
    std::cout << "TIMELINE_TRANSCRIBE ok=1 saved=" << (saved ? 1 : 0)
              << " channel=" << ToString(tr.channelUsed)
              << " lang=" << tr.languageTag
              << " cues=" << updated.value.subtitles.cues.size()
              << " fillersRemoved=" << tr.removedFillerCount
              << " usedV011Mix=" << (tr.usedV011AudioMix ? 1 : 0) << "\n";
    return 0;
}

// Returns: 0 = not a v0.13 flag, 1 = handled ok, -1 = invalid argument (exit 1).
int TryParseV13CliArg(
    const std::string& a,
    const std::vector<std::string>& args,
    size_t& i,
    PauseCliArgs& pauseArgs,
    SubtitleCliArgs& subtitleArgs,
    TranscribeCliArgs& transcribeArgs,
    std::vector<std::string>& pauseOnlyOptions,
    std::vector<std::string>& audioScopeOptions,
    std::vector<std::string>& subtitleOnlyOptions,
    std::vector<std::string>& srtOnlyOptions,
    std::vector<std::string>& speechOnlyOptions)
{
    auto needVal = [&](std::string& out) -> bool {
        if (i + 1 >= args.size()) {
            std::cerr << "Missing value for option: " << a << "\n";
            return false;
        }
        out = args[++i];
        return true;
    };
    std::string val;
    if (a == "--timeline-analyze-pauses") { return needVal(pauseArgs.analyzePackage) ? 1 : -1; }
    if (a == "--timeline-tighten-pauses") { return needVal(pauseArgs.tightenPackage) ? 1 : -1; }
    if (a == "--pause-min-ms") {
        uint32_t v = 0;
        if (!needVal(val) || !ParseUInt32Strict(val, v) || v < 150 || v > 10000) {
            std::cerr << "Invalid --pause-min-ms (expected 150-10000): " << val << "\n"; return -1;
        }
        pauseArgs.config.minPauseDurationMs = v; pauseOnlyOptions.push_back(a); return 1;
    }
    if (a == "--pause-noise-ms") {
        uint32_t v = 0;
        if (!needVal(val) || !ParseUInt32Strict(val, v) || v > 100) {
            std::cerr << "Invalid --pause-noise-ms (expected 0-100): " << val << "\n"; return -1;
        }
        pauseArgs.config.maxTransientNoiseMs = v; pauseOnlyOptions.push_back(a); return 1;
    }
    if (a == "--pause-margin-db") {
        double v = 0.0;
        if (!needVal(val) || !ParseDoubleStrict(val, v) || v < 0.0 || v > 30.0) {
            std::cerr << "Invalid --pause-margin-db (expected 0-30): " << val << "\n"; return -1;
        }
        pauseArgs.config.adaptiveThreshold = true; pauseArgs.config.noiseFloorMarginDb = v;
        pauseOnlyOptions.push_back(a); return 1;
    }
    if (a == "--pause-threshold-db") {
        double v = 0.0;
        if (!needVal(val) || !ParseDoubleStrict(val, v) || v < -90.0 || v > -5.0) {
            std::cerr << "Invalid --pause-threshold-db (expected -90 to -5): " << val << "\n"; return -1;
        }
        pauseArgs.config.adaptiveThreshold = false; pauseArgs.config.fixedThresholdDbfs = v;
        pauseOnlyOptions.push_back(a); return 1;
    }
    if (a == "--pause-pad-frames") {
        uint32_t v = 0;
        if (!needVal(val) || !ParseUInt32Strict(val, v) || v < 2 || v > 4) {
            std::cerr << "Invalid --pause-pad-frames (expected 2-4): " << val << "\n"; return -1;
        }
        pauseArgs.config.keepFramesPerSide = v; pauseOnlyOptions.push_back(a); return 1;
    }
    if (a == "--pause-fps") {
        double v = 0.0;
        if (!needVal(val) || !ParseDoubleStrict(val, v) || v < 1.0 || v > 240.0) {
            std::cerr << "Invalid --pause-fps (expected 1-240): " << val << "\n"; return -1;
        }
        pauseArgs.config.referenceFps = v; pauseOnlyOptions.push_back(a); return 1;
    }
    if (a == "--audio-scope") {
        AudioExtractTrackScope sc{};
        if (!needVal(val) || !ParseAudioExtractTrackScope(val, sc)) {
            std::cerr << "Invalid --audio-scope (expected auto|mic|system|mixed): " << val << "\n"; return -1;
        }
        pauseArgs.scope = sc; transcribeArgs.audioScope = sc; audioScopeOptions.push_back(a); return 1;
    }
    if (a == "--timeline-subtitles") { return needVal(subtitleArgs.packagePath) ? 1 : -1; }
    if (a == "--timeline-import-srt") { return (needVal(subtitleArgs.importSrtPackage) && needVal(subtitleArgs.importSrtPath)) ? 1 : -1; }
    if (a == "--timeline-export-srt") { return (needVal(subtitleArgs.exportSrtPackage) && needVal(subtitleArgs.exportSrtPath)) ? 1 : -1; }
    if (a == "--srt-slot") {
        SrtLanguageSlot sl{};
        if (!needVal(val) || !ParseSrtLanguageSlot(val, sl)) {
            std::cerr << "Invalid --srt-slot (expected primary|secondary|bilingual): " << val << "\n"; return -1;
        }
        subtitleArgs.srtSlot = sl; srtOnlyOptions.push_back(a); return 1;
    }
    if (a == "--srt-bom") {
        bool b = true;
        if (!needVal(val) || !ParseBoolFlag(val, b)) { std::cerr << "Invalid --srt-bom (expected 0|1)\n"; return -1; }
        subtitleArgs.srtBom = b; srtOnlyOptions.push_back(a); return 1;
    }
    if (a == "--srt-crlf") {
        bool b = true;
        if (!needVal(val) || !ParseBoolFlag(val, b)) { std::cerr << "Invalid --srt-crlf (expected 0|1)\n"; return -1; }
        subtitleArgs.srtCrlf = b; srtOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-enable") {
        bool b = true;
        if (!needVal(val) || !ParseBoolFlag(val, b)) { std::cerr << "Invalid --sub-enable (expected 0|1)\n"; return -1; }
        subtitleArgs.enabled = b; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-font") {
        if (!needVal(val) || val.empty() || val.size() > 128) { std::cerr << "Invalid --sub-font\n"; return -1; }
        subtitleArgs.fontFamily = val; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-font-scale") {
        double v = 0.0;
        if (!needVal(val) || !ParseDoubleStrict(val, v) || v < 0.5 || v > 2.5) {
            std::cerr << "Invalid --sub-font-scale (expected 0.5-2.5): " << val << "\n"; return -1;
        }
        subtitleArgs.fontScale = v; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-bottom-margin") {
        double v = 0.0;
        if (!needVal(val) || !ParseDoubleStrict(val, v) || v < 0.01 || v > 0.45) {
            std::cerr << "Invalid --sub-bottom-margin (expected 0.01-0.45): " << val << "\n"; return -1;
        }
        subtitleArgs.bottomMargin = v; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-primary-color") {
        if (!needVal(val) || !IsValidHexColor(val)) {
            std::cerr << "Invalid --sub-primary-color (expected #RRGGBB or #RRGGBBAA): " << val << "\n"; return -1;
        }
        subtitleArgs.primaryColor = val; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-secondary-color") {
        if (!needVal(val) || !IsValidHexColor(val)) {
            std::cerr << "Invalid --sub-secondary-color (expected #RRGGBB or #RRGGBBAA): " << val << "\n"; return -1;
        }
        subtitleArgs.secondaryColor = val; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-backdrop-opacity") {
        double v = 0.0;
        if (!needVal(val) || !ParseDoubleStrict(val, v) || v < 0.0 || v > 1.0) {
            std::cerr << "Invalid --sub-backdrop-opacity (expected 0-1): " << val << "\n"; return -1;
        }
        subtitleArgs.backdropOpacity = v; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-bold") {
        bool b = false;
        if (!needVal(val) || !ParseBoolFlag(val, b)) { std::cerr << "Invalid --sub-bold (expected 0|1)\n"; return -1; }
        subtitleArgs.bold = b; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-show-primary") {
        bool b = true;
        if (!needVal(val) || !ParseBoolFlag(val, b)) { std::cerr << "Invalid --sub-show-primary (expected 0|1)\n"; return -1; }
        subtitleArgs.showPrimary = b; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-show-secondary") {
        bool b = true;
        if (!needVal(val) || !ParseBoolFlag(val, b)) { std::cerr << "Invalid --sub-show-secondary (expected 0|1)\n"; return -1; }
        subtitleArgs.showSecondary = b; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-bilingual") {
        SubtitleBilingualMode bm{};
        if (!needVal(val) || !ParseSubtitleBilingualMode(val, bm)) {
            std::cerr << "Invalid --sub-bilingual (expected primary|secondary|bilingual): " << val << "\n"; return -1;
        }
        subtitleArgs.bilingualMode = bm; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-animation") {
        SubtitleAnimationStyle an{};
        if (!needVal(val) || !ParseSubtitleAnimationStyle(val, an)) {
            std::cerr << "Invalid --sub-animation (expected none|fade|slide-up|pop|typewriter): " << val << "\n"; return -1;
        }
        subtitleArgs.animation = an; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-anim-ms") {
        uint32_t v = 0;
        if (!needVal(val) || !ParseUInt32Strict(val, v) || v > 1500) {
            std::cerr << "Invalid --sub-anim-ms (expected 0-1500): " << val << "\n"; return -1;
        }
        subtitleArgs.animMs = static_cast<int64_t>(v); subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-hold-to-next") {
        bool b = false;
        if (!needVal(val) || !ParseBoolFlag(val, b)) { std::cerr << "Invalid --sub-hold-to-next (expected 0|1)\n"; return -1; }
        subtitleArgs.holdToNext = b; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-add") {
        if (!needVal(val)) return -1;
        const size_t dash = val.find('-');
        if (dash == std::string::npos ||
            !ParseTimestampSec(val.substr(0, dash), subtitleArgs.addStartSec) ||
            !ParseTimestampSec(val.substr(dash + 1), subtitleArgs.addEndSec) ||
            subtitleArgs.addEndSec <= subtitleArgs.addStartSec) {
            std::cerr << "Invalid --sub-add range (expected <start>-<end> with end > start): " << val << "\n"; return -1;
        }
        subtitleArgs.hasAdd = true; subtitleOnlyOptions.push_back(a); return 1;
    }
    if (a == "--sub-primary") { if (!needVal(subtitleArgs.addPrimary)) return -1; subtitleArgs.hasAddPrimary = true; subtitleOnlyOptions.push_back(a); return 1; }
    if (a == "--sub-secondary") { if (!needVal(subtitleArgs.addSecondary)) return -1; subtitleArgs.hasAddSecondary = true; subtitleOnlyOptions.push_back(a); return 1; }
    if (a == "--sub-split") { if (!needVal(subtitleArgs.splitCueId)) return -1; subtitleOnlyOptions.push_back(a); return 1; }
    if (a == "--sub-snap") { if (!needVal(subtitleArgs.snapCueId)) return -1; subtitleOnlyOptions.push_back(a); return 1; }
    if (a == "--sub-remove") { if (!needVal(subtitleArgs.removeCueId)) return -1; subtitleOnlyOptions.push_back(a); return 1; }
    if (a == "--sub-clear") { subtitleArgs.clearCues = true; subtitleOnlyOptions.push_back(a); return 1; }
    if (a == "--speech-check-packs") { transcribeArgs.checkPacks = true; return 1; }
    if (a == "--timeline-transcribe") { return needVal(transcribeArgs.packagePath) ? 1 : -1; }
    if (a == "--speech-channel") {
        SpeechRecognitionChannel ch{};
        if (!needVal(val) || !ParseSpeechRecognitionChannel(val, ch)) {
            std::cerr << "Invalid --speech-channel (expected windows|api): " << val << "\n"; return -1;
        }
        transcribeArgs.channel = ch; speechOnlyOptions.push_back(a); return 1;
    }
    if (a == "--speech-lang") {
        if (!needVal(val) || val.empty() || val.size() > 32) { std::cerr << "Invalid --speech-lang\n"; return -1; }
        transcribeArgs.languageTag = val; speechOnlyOptions.push_back(a); return 1;
    }
    if (a == "--speech-filter-fillers") {
        bool b = true;
        if (!needVal(val) || !ParseBoolFlag(val, b)) { std::cerr << "Invalid --speech-filter-fillers (expected 0|1)\n"; return -1; }
        transcribeArgs.filterFillers = b; speechOnlyOptions.push_back(a); return 1;
    }
    if (a == "--speech-api-url") { if (!needVal(transcribeArgs.apiUrlOverride)) return -1; speechOnlyOptions.push_back(a); return 1; }
    if (a == "--speech-api-model") { if (!needVal(transcribeArgs.apiModelOverride)) return -1; speechOnlyOptions.push_back(a); return 1; }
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

// ---------------------------------------------------------------------------
// v0.11 audio mix commands: bus / ducking / loudness / limiter / sound-synth
// settings, music / sfx import, audio clip edits, lane compaction, the
// whole-timeline loudness analysis, the audio-only .m4a export and the
// procedural sound renderer. Edit commands keep the v0.8 contract (pure core
// operation -> listing -> atomic save, or --dry-run); unknown or out-of-range
// sub-options are refused like any other unknown option.
// ---------------------------------------------------------------------------

struct AudioArgs {
    std::string op;             // settings | import | clip | compact | loudness
    std::string packagePath;
    bool dryRun = false;

    // Shared edit options (filled from --clip-id / --media / --import-mode /
    // --at-sec / --duration at dispatch time).
    std::string clipId;
    std::string mediaPath;
    ImportMediaMode importMode = ImportMediaMode::Copy;
    bool hasAt = false;
    double atSec = 0.0;
    bool hasDuration = false;
    double durationSec = 0.0;
    AudioClipKind kind = AudioClipKind::Music; // --audio-kind (import)
    int lane = -1;                             // --audio-lane (import)

    // --audio-* mix settings (nullopt = keep the stored value)
    bool anySettings = false;
    std::optional<double> systemGainDb;
    std::optional<bool> systemMuted;
    std::optional<double> micGainDb;
    std::optional<bool> micMuted;
    std::optional<AudioDenoiseMode> micDenoise;
    std::optional<bool> duckEnabled;
    std::optional<double> duckAttackMs;
    std::optional<double> duckReleaseMs;
    std::optional<double> duckDepthDb;
    std::optional<double> duckThresholdDb;
    std::optional<bool> loudnessEnabled;
    std::optional<double> loudnessTargetLufs;
    std::optional<bool> limiterEnabled;
    std::optional<double> limiterCeilingDb;
    std::optional<bool> synthEnabled;
    std::optional<bool> synthTyping;
    std::optional<bool> synthClick;
    std::optional<bool> synthWhoosh;
    std::optional<SynthTypingSound> synthTypingSound;
    std::optional<SynthClickSound> synthClickSound;
    std::optional<SynthWhooshSound> synthWhooshSound;
    std::optional<double> synthTypingGainDb;
    std::optional<double> synthClickGainDb;
    std::optional<double> synthWhooshGainDb;
    std::optional<double> synthPitch;
    std::optional<double> synthTypingMinGapMs;

    // --audio-clip-* edits (nullopt = keep)
    int clipEditCount = 0;
    bool clipRemove = false;
    std::optional<double> clipGainDb;
    std::optional<int64_t> clipFadeIn100ns;
    std::optional<int64_t> clipFadeOut100ns;
    std::optional<double> clipSpeed;
    std::optional<bool> clipMuted;
    std::optional<bool> clipLocked;
    std::optional<AudioClipKind> clipKind;
    std::optional<int64_t> clipStart100ns;
    std::optional<int> clipLane;

    // --export-audio-m4a
    std::string m4aPackagePath;
    std::string m4aOutputPath;

    // --sound-synth-render
    std::string synthRenderOut;
    bool synthKindSet = false;
    SynthSoundKind synthRenderKind = SynthSoundKind::Typing;
    int synthRenderVariant = 0;
    double synthRenderPitch = 1.0;
};

// Options routed to the v0.11 audio parser. The recording options
// --audio-source / --audio-app-pid / --audio-offset-ms keep their v0.6
// meaning and are matched further down the chain.
bool IsV011AudioOption(const std::string& a) {
    if (a.rfind("--timeline-audio", 0) == 0) return true;
    if (a == "--export-audio-m4a" || a == "--sound-synth-render") return true;
    if (a.rfind("--synth-", 0) == 0) return true;
    if (a.rfind("--audio-", 0) == 0 && a != "--audio-source" && a != "--audio-app-pid" &&
        a != "--audio-offset-ms") {
        return true;
    }
    return false;
}

ArgParse ParseV011AudioArgs(
    const std::string& a,
    const std::vector<std::string>& args,
    size_t& i,
    AudioArgs& aa,
    std::vector<std::string>& settingsOnlyOptions,
    std::vector<std::string>& importOnlyOptions,
    std::vector<std::string>& clipOnlyOptions,
    std::vector<std::string>& synthRenderOnlyOptions)
{
    auto needVal = [&](std::string& out) -> bool {
        if (i + 1 >= args.size()) {
            std::cerr << "Missing value for option: " << a << "\n";
            return false;
        }
        out = args[++i];
        return true;
    };
    std::string val;
    auto needValTmp = [&]() -> bool { return needVal(val); };
    auto parseDouble = [&](double& out, double lo, double hi, const char* range) -> bool {
        if (!needValTmp() || !ParseDoubleStrict(val, out) || !(out >= lo && out <= hi)) {
            std::cerr << "Invalid " << a << " (expected " << range << "): " << val << "\n";
            return false;
        }
        return true;
    };
    auto parseBool = [&](bool& out) -> bool {
        if (!needValTmp() || !ParseBoolFlag(val, out)) {
            std::cerr << "Invalid " << a << " flag (expected 0|1): " << val << "\n";
            return false;
        }
        return true;
    };
    auto parseLane = [&](int& out) -> bool {
        uint32_t n = 0;
        if (!needValTmp() || !ParseUInt32Strict(val, n) || n >= static_cast<uint32_t>(kAudioMaxLanes)) {
            std::cerr << "Invalid " << a << " (expected 0-" << (kAudioMaxLanes - 1) << "): " << val << "\n";
            return false;
        }
        out = static_cast<int>(n);
        return true;
    };
    auto setOp = [&](const char* op) -> bool {
        if (!aa.op.empty()) {
            std::cerr << "Error: only one --timeline-audio* command per invocation.\n";
            return false;
        }
        aa.op = op;
        return true;
    };

    // Commands
    if (a.rfind("--timeline-audio", 0) == 0) {
        const char* op = a == "--timeline-audio" ? "settings"
                         : a == "--timeline-audio-import" ? "import"
                         : a == "--timeline-audio-clip" ? "clip"
                         : a == "--timeline-audio-compact" ? "compact"
                         : a == "--timeline-audio-loudness" ? "loudness" : nullptr;
        if (!op) return ArgParse::NotHandled;
        return (setOp(op) && needVal(aa.packagePath)) ? ArgParse::Ok : ArgParse::Error;
    }
    if (a == "--export-audio-m4a") {
        if (!aa.m4aPackagePath.empty()) {
            std::cerr << "Error: --export-audio-m4a specified more than once.\n";
            return ArgParse::Error;
        }
        if (!needVal(aa.m4aPackagePath)) return ArgParse::Error;
        // The output path is optional (defaults to <name>.m4a next to the package).
        if (i + 1 < args.size() && !args[i + 1].empty() && args[i + 1][0] != '-') {
            aa.m4aOutputPath = args[++i];
        }
        return ArgParse::Ok;
    }
    if (a == "--sound-synth-render") {
        if (!aa.synthRenderOut.empty()) {
            std::cerr << "Error: --sound-synth-render specified more than once.\n";
            return ArgParse::Error;
        }
        return needVal(aa.synthRenderOut) ? ArgParse::Ok : ArgParse::Error;
    }

    // --sound-synth-render sub-options (the variant range is checked once the
    // kind is known, so the options may be given in any order)
    if (a.rfind("--synth-", 0) == 0) {
        if (a == "--synth-kind") {
            SynthSoundKind kind{};
            if (!needValTmp() || !ParseSynthSoundKind(val, kind)) {
                std::cerr << "Invalid --synth-kind (expected typing|click|whoosh): " << val << "\n";
                return ArgParse::Error;
            }
            aa.synthRenderKind = kind;
            aa.synthKindSet = true;
        } else if (a == "--synth-variant") {
            uint32_t n = 0;
            if (!needValTmp() || !ParseUInt32Strict(val, n) || n > 1000) {
                std::cerr << "Invalid --synth-variant (expected a 0-based variant index): " << val << "\n";
                return ArgParse::Error;
            }
            aa.synthRenderVariant = static_cast<int>(n);
        } else if (a == "--synth-pitch") {
            double p = 0.0;
            if (!parseDouble(p, kSynthPitchMin, kSynthPitchMax, "0.5-2.0")) return ArgParse::Error;
            aa.synthRenderPitch = p;
        } else {
            return ArgParse::NotHandled;
        }
        synthRenderOnlyOptions.push_back(a);
        return ArgParse::Ok;
    }

    // --audio-clip-* edits
    if (a.rfind("--audio-clip-", 0) == 0) {
        double d = 0.0;
        bool b = false;
        if (a == "--audio-clip-remove") {
            aa.clipRemove = true;
        } else if (a == "--audio-clip-gain") {
            if (!parseDouble(d, kAudioClipGainMinDb, kAudioClipGainMaxDb, "-60..12 dB")) return ArgParse::Error;
            aa.clipGainDb = d;
        } else if (a == "--audio-clip-fade-in" || a == "--audio-clip-fade-out") {
            if (!parseDouble(d, 0.0, 43200.0, "0-43200 s")) return ArgParse::Error;
            (a == "--audio-clip-fade-in" ? aa.clipFadeIn100ns : aa.clipFadeOut100ns) = SecTo100ns(d);
        } else if (a == "--audio-clip-speed") {
            if (!parseDouble(d, kAudioClipSpeedMin, kAudioClipSpeedMax, "0.5-2.0")) return ArgParse::Error;
            aa.clipSpeed = d;
        } else if (a == "--audio-clip-mute" || a == "--audio-clip-lock") {
            if (!parseBool(b)) return ArgParse::Error;
            (a == "--audio-clip-mute" ? aa.clipMuted : aa.clipLocked) = b;
        } else if (a == "--audio-clip-kind") {
            AudioClipKind k{};
            if (!needValTmp() || !ParseAudioClipKind(val, k)) {
                std::cerr << "Invalid --audio-clip-kind (expected music|sfx|voiceover): " << val << "\n";
                return ArgParse::Error;
            }
            aa.clipKind = k;
        } else if (a == "--audio-clip-start") {
            if (!parseDouble(d, 0.0, 43200.0, "0-43200 s")) return ArgParse::Error;
            aa.clipStart100ns = SecTo100ns(d);
        } else if (a == "--audio-clip-lane") {
            int lane = 0;
            if (!parseLane(lane)) return ArgParse::Error;
            aa.clipLane = lane;
        } else {
            return ArgParse::NotHandled;
        }
        aa.clipEditCount += 1;
        clipOnlyOptions.push_back(a);
        return ArgParse::Ok;
    }

    // --timeline-audio-import placement options
    if (a == "--audio-kind") {
        AudioClipKind k{};
        if (!needValTmp() || !ParseAudioClipKind(val, k)) {
            std::cerr << "Invalid --audio-kind (expected music|sfx|voiceover): " << val << "\n";
            return ArgParse::Error;
        }
        aa.kind = k;
        importOnlyOptions.push_back(a);
        return ArgParse::Ok;
    }
    if (a == "--audio-lane") {
        int lane = 0;
        if (!parseLane(lane)) return ArgParse::Error;
        aa.lane = lane;
        importOnlyOptions.push_back(a);
        return ArgParse::Ok;
    }

    // --timeline-audio mix settings
    if (a.rfind("--audio-", 0) == 0) {
        double d = 0.0;
        bool b = false;
        if (a == "--audio-system-gain" || a == "--audio-mic-gain") {
            if (!parseDouble(d, kAudioBusGainMinDb, kAudioBusGainMaxDb, "-60..12 dB")) return ArgParse::Error;
            (a == "--audio-system-gain" ? aa.systemGainDb : aa.micGainDb) = d;
        } else if (a == "--audio-system-mute" || a == "--audio-mic-mute") {
            if (!parseBool(b)) return ArgParse::Error;
            (a == "--audio-system-mute" ? aa.systemMuted : aa.micMuted) = b;
        } else if (a == "--audio-mic-denoise") {
            AudioDenoiseMode m{};
            if (!needValTmp() || !ParseAudioDenoiseMode(val, m)) {
                std::cerr << "Invalid --audio-mic-denoise (expected off|light|standard|strong): " << val << "\n";
                return ArgParse::Error;
            }
            aa.micDenoise = m;
        } else if (a == "--audio-duck" || a == "--audio-loudness" || a == "--audio-limiter" || a == "--audio-synth" ||
                   a == "--audio-synth-typing" || a == "--audio-synth-click" || a == "--audio-synth-whoosh") {
            if (!parseBool(b)) return ArgParse::Error;
            if (a == "--audio-duck") aa.duckEnabled = b;
            else if (a == "--audio-loudness") aa.loudnessEnabled = b;
            else if (a == "--audio-limiter") aa.limiterEnabled = b;
            else if (a == "--audio-synth") aa.synthEnabled = b;
            else if (a == "--audio-synth-typing") aa.synthTyping = b;
            else if (a == "--audio-synth-click") aa.synthClick = b;
            else aa.synthWhoosh = b;
        } else if (a == "--audio-duck-attack") {
            if (!parseDouble(d, kAudioDuckingAttackMinMs, kAudioDuckingAttackMaxMs, "1-500 ms")) return ArgParse::Error;
            aa.duckAttackMs = d;
        } else if (a == "--audio-duck-release") {
            if (!parseDouble(d, kAudioDuckingReleaseMinMs, kAudioDuckingReleaseMaxMs, "10-5000 ms")) return ArgParse::Error;
            aa.duckReleaseMs = d;
        } else if (a == "--audio-duck-depth") {
            if (!parseDouble(d, kAudioDuckingDepthMinDb, kAudioDuckingDepthMaxDb, "0-24 dB")) return ArgParse::Error;
            aa.duckDepthDb = d;
        } else if (a == "--audio-duck-threshold") {
            if (!parseDouble(d, kAudioDuckingThresholdMinDb, kAudioDuckingThresholdMaxDb, "-80..0 dB")) return ArgParse::Error;
            aa.duckThresholdDb = d;
        } else if (a == "--audio-loudness-target") {
            if (!parseDouble(d, kAudioLoudnessTargetMinLufs, kAudioLoudnessTargetMaxLufs, "-30..-6 LUFS")) return ArgParse::Error;
            aa.loudnessTargetLufs = d;
        } else if (a == "--audio-limiter-ceiling") {
            if (!parseDouble(d, kAudioLimiterCeilingMinDb, kAudioLimiterCeilingMaxDb, "-24..0 dBFS")) return ArgParse::Error;
            aa.limiterCeilingDb = d;
        } else if (a == "--audio-synth-typing-sound" || a == "--audio-synth-click-sound" ||
                   a == "--audio-synth-whoosh-sound") {
            if (!needValTmp()) return ArgParse::Error;
            if (a == "--audio-synth-typing-sound") {
                SynthTypingSound s{};
                if (!ParseSynthTypingSound(val, s)) {
                    std::cerr << "Invalid --audio-synth-typing-sound (expected mechanical|membrane|soft|typewriter): " << val << "\n";
                    return ArgParse::Error;
                }
                aa.synthTypingSound = s;
            } else if (a == "--audio-synth-click-sound") {
                SynthClickSound s{};
                if (!ParseSynthClickSound(val, s)) {
                    std::cerr << "Invalid --audio-synth-click-sound (expected crisp|soft|deep): " << val << "\n";
                    return ArgParse::Error;
                }
                aa.synthClickSound = s;
            } else {
                SynthWhooshSound s{};
                if (!ParseSynthWhooshSound(val, s)) {
                    std::cerr << "Invalid --audio-synth-whoosh-sound (expected airy|cinematic): " << val << "\n";
                    return ArgParse::Error;
                }
                aa.synthWhooshSound = s;
            }
        } else if (a == "--audio-synth-typing-gain" || a == "--audio-synth-click-gain" ||
                   a == "--audio-synth-whoosh-gain") {
            if (!parseDouble(d, kSynthGainMinDb, kSynthGainMaxDb, "-60..6 dB")) return ArgParse::Error;
            if (a == "--audio-synth-typing-gain") aa.synthTypingGainDb = d;
            else if (a == "--audio-synth-click-gain") aa.synthClickGainDb = d;
            else aa.synthWhooshGainDb = d;
        } else if (a == "--audio-synth-pitch") {
            if (!parseDouble(d, kSynthPitchMin, kSynthPitchMax, "0.5-2.0")) return ArgParse::Error;
            aa.synthPitch = d;
        } else if (a == "--audio-synth-gap") {
            if (!parseDouble(d, kSynthTypingGapMinMs, kSynthTypingGapMaxMs, "0-1000 ms")) return ArgParse::Error;
            aa.synthTypingMinGapMs = d;
        } else {
            return ArgParse::NotHandled;
        }
        aa.anySettings = true;
        settingsOnlyOptions.push_back(a);
        return ArgParse::Ok;
    }
    return ArgParse::NotHandled;
}

int RunTimelineAudioCommand(const AudioArgs& aa) {
    auto require = [](bool ok, const std::string& message) {
        if (!ok) std::cerr << "Error: " << message << "\n";
        return ok;
    };
    if (aa.op == "settings" && !require(aa.anySettings, "--timeline-audio requires at least one --audio-* option.")) return 1;
    if (aa.op == "import" && !require(!aa.mediaPath.empty(), "--timeline-audio-import requires --media <path>.")) return 1;
    if (aa.op == "import" && aa.hasDuration &&
        !require(std::isfinite(aa.durationSec) && aa.durationSec > 0.0 &&
                 SecTo100ns(aa.durationSec) >= kAudioMinClipDuration100ns &&
                 SecTo100ns(aa.durationSec) <= kAudioMaxClipDuration100ns,
                 "Invalid --duration for --timeline-audio-import (expected a positive length up to 12 h): " +
                     FormatSec3(aa.durationSec))) {
        return 1;
    }
    if (aa.op == "clip" && !require(!aa.clipId.empty(), "--timeline-audio-clip requires --clip-id <id>.")) return 1;
    if (aa.op == "clip" && !require(aa.clipEditCount > 0, "--timeline-audio-clip requires at least one --audio-clip-* option.")) return 1;
    if (aa.op == "clip" && !require(!(aa.clipRemove && aa.clipEditCount > 1),
                                    "--audio-clip-remove cannot be combined with other --audio-clip-* edits.")) {
        return 1;
    }

    const std::string dir = ResolvePackageDirUtf8(aa.packagePath);
    Result<EditTimeline> loaded = LoadEditTimeline(dir);
    if (!loaded.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(loaded.error.code) << "]: " << loaded.error.message << "\n";
        return 1;
    }
    const EditTimeline& tl = loaded.value;
    Result<EditTimeline> next = Result<EditTimeline>::Failure(ErrorCode::RuntimeError, "unhandled audio operation");
    std::string detail;
    // Applies `fn` to the current result unless an earlier step failed.
    auto apply = [&](auto fn) {
        if (next.Ok()) next = fn(next.value);
    };

    if (aa.op == "settings") {
        AudioTrack track = tl.audio;
        if (aa.systemGainDb) track.system.gainDb = *aa.systemGainDb;
        if (aa.systemMuted) track.system.muted = *aa.systemMuted;
        if (aa.micGainDb) track.microphone.gainDb = *aa.micGainDb;
        if (aa.micMuted) track.microphone.muted = *aa.micMuted;
        if (aa.micDenoise) track.microphone.denoise = *aa.micDenoise;
        if (aa.duckEnabled) track.ducking.enabled = *aa.duckEnabled;
        if (aa.duckAttackMs) track.ducking.attackMs = *aa.duckAttackMs;
        if (aa.duckReleaseMs) track.ducking.releaseMs = *aa.duckReleaseMs;
        if (aa.duckDepthDb) track.ducking.depthDb = *aa.duckDepthDb;
        if (aa.duckThresholdDb) track.ducking.thresholdDb = *aa.duckThresholdDb;
        if (aa.loudnessEnabled) track.loudness.enabled = *aa.loudnessEnabled;
        if (aa.loudnessTargetLufs) track.loudness.targetLufs = *aa.loudnessTargetLufs;
        if (aa.limiterEnabled) track.limiter.enabled = *aa.limiterEnabled;
        if (aa.limiterCeilingDb) track.limiter.ceilingDb = *aa.limiterCeilingDb;
        if (aa.synthEnabled) track.synth.enabled = *aa.synthEnabled;
        if (aa.synthTyping) track.synth.typingEnabled = *aa.synthTyping;
        if (aa.synthClick) track.synth.clickEnabled = *aa.synthClick;
        if (aa.synthWhoosh) track.synth.whooshEnabled = *aa.synthWhoosh;
        if (aa.synthTypingSound) track.synth.typingSound = *aa.synthTypingSound;
        if (aa.synthClickSound) track.synth.clickSound = *aa.synthClickSound;
        if (aa.synthWhooshSound) track.synth.whooshSound = *aa.synthWhooshSound;
        if (aa.synthTypingGainDb) track.synth.typingGainDb = *aa.synthTypingGainDb;
        if (aa.synthClickGainDb) track.synth.clickGainDb = *aa.synthClickGainDb;
        if (aa.synthWhooshGainDb) track.synth.whooshGainDb = *aa.synthWhooshGainDb;
        if (aa.synthPitch) track.synth.pitch = *aa.synthPitch;
        if (aa.synthTypingMinGapMs) track.synth.typingMinGapMs = *aa.synthTypingMinGapMs;
        next = Result<EditTimeline>::Success(tl);
        // Every setter validates its own range, so an out-of-range combination
        // is reported by the core instead of being clamped silently.
        apply([&](const EditTimeline& t) { return SetTimelineAudioBus(t, AudioBusRole::System, track.system); });
        apply([&](const EditTimeline& t) { return SetTimelineAudioBus(t, AudioBusRole::Microphone, track.microphone); });
        apply([&](const EditTimeline& t) { return SetTimelineAudioDucking(t, track.ducking); });
        apply([&](const EditTimeline& t) { return SetTimelineAudioLoudness(t, track.loudness); });
        apply([&](const EditTimeline& t) { return SetTimelineAudioLimiter(t, track.limiter); });
        apply([&](const EditTimeline& t) { return SetTimelineSoundSynth(t, track.synth); });
        detail = " mix={" + FormatAudioSettingsLine(track) + "}";
    } else if (aa.op == "import") {
        AudioImportRequest req;
        req.packageDirUtf8 = dir;
        req.mediaPathUtf8 = aa.mediaPath;
        req.mode = aa.importMode;
        req.atTimeline100ns = aa.hasAt ? SecTo100ns(aa.atSec) : 0;
        req.sourceIn100ns = 0;
        req.duration100ns = aa.hasDuration ? SecTo100ns(aa.durationSec) : -1;
        req.kind = aa.kind;
        req.lane = aa.lane;
        req.dryRun = aa.dryRun;
        Result<AudioImportOutcome> imp = ImportAudioFile(tl, req, &g_stopRequested);
        if (!imp.Ok()) {
            std::cerr << "Audio import failed [" << ToString(imp.error.code) << "]: " << imp.error.message << "\n";
            return imp.error.code == ErrorCode::Cancelled ? 4 : 1;
        }
        next = Result<EditTimeline>::Success(imp.value.timeline);
        detail = " newSource=" + imp.value.sourceId + " newClip=" + imp.value.clipId +
                 " copied=" + std::to_string(imp.value.copied ? 1 : 0) +
                 " storedPath=" + imp.value.storedPathUtf8 +
                 " probe=" + (imp.value.probe.codec.empty() ? std::string("-") : imp.value.probe.codec) +
                 " " + std::to_string(imp.value.probe.sampleRate) + "Hz " + std::to_string(imp.value.probe.channels) +
                 "ch " + FormatSec3(static_cast<double>(imp.value.probe.duration100ns) / 1e7) + "s";
    } else if (aa.op == "clip") {
        if (aa.clipRemove) {
            const size_t sourcesBefore = tl.audio.sources.size();
            next = RemoveAudioClip(tl, aa.clipId);
            apply([](const EditTimeline& t) { return RemoveUnusedAudioSources(t); });
            detail = " removed=" + aa.clipId;
            if (next.Ok() && tl.audio.sources.size() > next.value.audio.sources.size()) {
                detail += " prunedSources=" + std::to_string(sourcesBefore - next.value.audio.sources.size());
            }
        } else {
            const AudioClip* clip = tl.audio.FindClip(aa.clipId);
            if (!clip) {
                std::cerr << "Error: --timeline-audio-clip: audio clip id not found: " << aa.clipId
                          << " (see the Audio Clips listing of --timeline-info).\n";
                return 1;
            }
            const std::string id = aa.clipId;
            next = Result<EditTimeline>::Success(tl);
            // Unlocking goes first and locking last, so one call can edit a clip it
            // unlocks or locks in the same invocation.
            if (aa.clipLocked && !*aa.clipLocked) apply([&](const EditTimeline& t) { return SetAudioClipLocked(t, id, false); });
            if (aa.clipGainDb) apply([&](const EditTimeline& t) { return SetAudioClipGain(t, id, *aa.clipGainDb); });
            // Speed before fades: it resizes the clip, and the fades are
            // validated against the resulting duration (slowing the clip down
            // and lengthening its fade in one call must not fail on the old
            // duration). An unspecified fade keeps the value after the resize.
            if (aa.clipSpeed) apply([&](const EditTimeline& t) { return SetAudioClipSpeed(t, id, *aa.clipSpeed); });
            // The clip is looked up inside each step: `apply` runs a step only
            // while the chain is Ok(), so an earlier failure (locked clip,
            // rejected speed, ...) never reaches a lookup on the failure value
            // (an empty timeline -> null dereference).
            if (aa.clipFadeIn100ns || aa.clipFadeOut100ns) {
                apply([&](const EditTimeline& t) {
                    const AudioClip* cur = t.audio.FindClip(id);
                    if (!cur) return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "音频片段不存在：" + id);
                    const int64_t fadeIn = aa.clipFadeIn100ns ? *aa.clipFadeIn100ns : cur->fadeIn100ns;
                    const int64_t fadeOut = aa.clipFadeOut100ns ? *aa.clipFadeOut100ns : cur->fadeOut100ns;
                    return SetAudioClipFades(t, id, fadeIn, fadeOut);
                });
            }
            if (aa.clipMuted) apply([&](const EditTimeline& t) { return SetAudioClipMuted(t, id, *aa.clipMuted); });
            if (aa.clipKind) apply([&](const EditTimeline& t) { return SetAudioClipKind(t, id, *aa.clipKind); });
            // start + lane in one move: the clip is only checked for a free
            // range at its destination, not at the old start on the new lane.
            if (aa.clipStart100ns || aa.clipLane) {
                apply([&](const EditTimeline& t) {
                    const AudioClip* cur = t.audio.FindClip(id);
                    if (!cur) return Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "音频片段不存在：" + id);
                    const int64_t start = aa.clipStart100ns ? *aa.clipStart100ns : cur->start100ns;
                    const int lane = aa.clipLane ? *aa.clipLane : cur->lane;
                    return MoveAudioClip(t, id, start, lane);
                });
            }
            if (aa.clipLocked && *aa.clipLocked) apply([&](const EditTimeline& t) { return SetAudioClipLocked(t, id, true); });
            detail = " edited=" + id;
        }
    } else if (aa.op == "compact") {
        next = CompactTimelineAudioLanes(tl);
        if (next.Ok()) detail = " lanes=" + std::to_string(next.value.audio.UsedLaneCount());
    }

    if (!next.Ok()) {
        std::cerr << "Audio edit (--timeline-audio" << (aa.op == "settings" ? "" : "-" + aa.op)
                  << ") failed [" << ToString(next.error.code) << "]: " << next.error.message << "\n";
        return next.error.code == ErrorCode::Cancelled ? 4 : 1;
    }

    // The listing reflects the state after the edit; when the edit is saved the
    // timeline is no longer the derived single-clip view of a legacy project.
    EditTimeline result = next.value;
    if (!aa.dryRun) result.derivedFromLegacyProject = false;
    PrintTimelineInfo(dir, result, aa.dryRun ? -1 : 1);

    if (aa.dryRun) {
        std::cout << "TIMELINE_AUDIO op=" << aa.op << " ok=1 saved=0 (dry run) schema=" << result.schemaVersion << detail << "\n";
        return 0;
    }
    ErrorInfo saveErr = SaveEditTimeline(dir, result);
    if (!saveErr.Ok()) {
        std::cerr << "Save edit_timeline.json failed [" << ToString(saveErr.code) << "]: " << saveErr.message << "\n";
        return 1;
    }
    std::cout << "TIMELINE_AUDIO op=" << aa.op << " ok=1 saved=1 file=" << EditTimelinePathUtf8(dir)
              << " schema=" << result.schemaVersion << detail << "\n";
    return 0;
}

int RunTimelineAudioLoudness(const std::string& packagePath) {
    const std::string dir = ResolvePackageDirUtf8(packagePath);
    Result<EditTimeline> tl = LoadEditTimeline(dir);
    if (!tl.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(tl.error.code) << "]: " << tl.error.message << "\n";
        return 1;
    }
    const std::vector<ErrorInfo> problems = ValidateEditTimeline(tl.value);
    for (const auto& p : problems) {
        std::cerr << "Error: timeline is invalid [" << ToString(p.code) << "]: " << p.message << "\n";
    }
    if (!problems.empty()) return 1;
    std::cout << std::fixed << std::setprecision(3);
    std::cout << "=== MortalSC Timeline Audio Analysis ===\n";
    std::cout << "Package:   " << dir << "\n";
    std::cout << "Mix:       " << FormatAudioSettingsLine(tl.value.audio) << "\n";
    std::cout << "Analyzing: " << FormatSec3(static_cast<double>(tl.value.Duration100ns()) / 1e7)
              << " s (EBU R128 loudness + voice ducking envelope)...\n";
    TimelineAudioAnalysis a = AnalyzeTimelineAudioMix(dir, tl.value, &g_stopRequested, /*measureLoudness=*/true);
    for (const auto& w : a.warnings) {
        std::cout << "ANALYSIS_WARNING " << w << "\n";
    }
    if (!a.success) {
        std::cerr << "Audio analysis " << (a.cancelled ? "cancelled" : "failed")
                  << " [" << ToString(a.error.code) << "]: " << a.error.message << "\n";
        return a.cancelled ? 4 : 1;
    }
    // The envelope holds the attenuation amount (1 = full depth), so the
    // minimum gain is at max(d), not min(d).
    const double duckMin = DuckMinLinearGain(a.duckEnvelope, tl.value.audio.ducking.enabled, tl.value.audio.ducking.depthDb);
    const bool duckOn = tl.value.audio.ducking.enabled;
    std::cout << std::fixed << std::setprecision(2);
    std::cout << "Loudness:  integrated=" << a.integratedLufs << " LUFS | momentaryMax=" << a.momentaryMaxLufs
              << " LUFS | shortTermMax=" << a.shortTermMaxLufs << " LUFS | samplePeak=" << a.samplePeakDbfs
              << " dBFS | gated=" << (a.gated ? 1 : 0) << "\n";
    std::cout << "Gain:      " << std::showpos << a.loudnessGainDb << std::noshowpos << " dB -> target "
              << tl.value.audio.loudness.targetLufs << " LUFS | normalization="
              << (a.loudnessApplied ? "on" : "off (measured for display)")
              << " | fromCache=" << (a.loudnessFromCache ? 1 : 0) << "\n";
    std::cout << "Ducking:   " << (duckOn ? "on" : "off") << " | blocks=" << a.duckEnvelope.size()
              << " | minGain=" << duckMin << "\n";
    std::cout << "Cache:     " << GetLoudnessCacheDirUtf8() << "\n";
    std::cout << "TIMELINE_AUDIO_ANALYSIS success=1 totalFrames=" << a.totalFrames
              << " durationSec=" << FormatSec3(static_cast<double>(tl.value.Duration100ns()) / 1e7)
              << " integratedLufs=" << a.integratedLufs
              << " momentaryMaxLufs=" << a.momentaryMaxLufs
              << " shortTermMaxLufs=" << a.shortTermMaxLufs
              << " samplePeakDbfs=" << a.samplePeakDbfs
              << " gainDb=" << a.loudnessGainDb
              << " targetLufs=" << tl.value.audio.loudness.targetLufs
              << " loudnessApplied=" << (a.loudnessApplied ? 1 : 0)
              << " fromCache=" << (a.loudnessFromCache ? 1 : 0)
              << " duckingApplied=" << (duckOn ? 1 : 0)
              << " duckBlocks=" << a.duckEnvelope.size()
              << " duckMinGain=" << duckMin
              << " cacheDir=" << GetLoudnessCacheDirUtf8() << "\n";
    return 0;
}

int RunExportAudioM4a(const std::string& packagePath, const std::string& outputPath, TimelineExportOptions opts) {
    const std::string dir = ResolvePackageDirUtf8(packagePath);
    Result<EditTimeline> tl = LoadEditTimeline(dir);
    if (!tl.Ok()) {
        std::cerr << "Timeline load failed [" << ToString(tl.error.code) << "]: " << tl.error.message << "\n";
        return 1;
    }
    // Range validation with the same wording as the MP4 export; the core
    // re-validates the request (structure, empty timeline, range) itself.
    ErrorInfo optErr = ValidateTimelineExportOptions(opts, tl.value);
    const int64_t total100ns = tl.value.Duration100ns();
    if (!optErr.Ok() && (opts.rangeStart100ns >= total100ns ||
                         (opts.rangeEnd100ns >= 0 && opts.rangeEnd100ns > total100ns))) {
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
    std::cout << "=== MortalSC Audio Export (.m4a) ===\n";
    std::cout << "Package:   " << dir << "\n";
    std::cout << "Output:    " << (outputPath.empty() ? std::string("<package name>.m4a next to the package") : outputPath) << "\n";
    std::cout << "Mix:       " << FormatAudioSettingsLine(tl.value.audio) << "\n";
    std::cout << "Range:     " << FormatSec3(static_cast<double>(range.start100ns) / 1e7) << " - "
              << FormatSec3(static_cast<double>(range.end100ns) / 1e7) << " s | AAC-LC 48 kHz stereo\n";
    int lastPct = -1;
    opts.cancelFlag = &g_stopRequested;
    opts.progressCallback = [&](double p) {
        int pct = static_cast<int>(std::lround(p * 100.0));
        if (pct >= lastPct + 20 || pct == 100) {
            lastPct = pct;
            std::cout << "Progress: " << pct << "%\n";
        }
    };
    TimelineAudioExportResult r = ExportEditTimelineToM4a(dir, tl.value, outputPath, &opts);
    for (const auto& w : r.warnings) {
        std::cout << "EXPORT_WARNING " << w << "\n";
    }
    if (!r.success) {
        std::cerr << "Audio export " << (r.cancelled ? "cancelled" : "failed")
                  << " [" << ToString(r.error.code) << "]: " << r.error.message << "\n";
        return r.cancelled ? 4 : 1;
    }
    const std::string durationSec = FormatSec3(static_cast<double>(r.duration100ns) / 1e7);
    std::cout << "Result:    PASS\n";
    std::cout << "Size:      " << r.fileSizeBytes << " bytes ("
              << (static_cast<double>(r.fileSizeBytes) / (1024.0 * 1024.0)) << " MB)\n";
    std::cout << "Audio:     AAC-LC 48 kHz stereo @ " << r.audioKbps << " kbps | frames=" << r.audioFramesWritten
              << " | duration=" << durationSec << " s\n";
    std::cout << "Ducking:   applied=" << (r.audioDuckingApplied ? 1 : 0) << "\n";
    std::cout << std::setprecision(2);
    std::cout << "Loudness:  applied=" << (r.audioLoudnessApplied ? 1 : 0) << " | gain=" << std::showpos
              << r.audioLoudnessGainDb << std::noshowpos << " dB | integrated=" << r.audioIntegratedLufs
              << " LUFS | fromCache=" << (r.audioLoudnessFromCache ? 1 : 0) << "\n";
    std::cout << "EXPORT_M4A success=1 path=" << r.outputPath
              << " size=" << r.fileSizeBytes
              << " durationSec=" << durationSec
              << " audioFrames=" << r.audioFramesWritten
              << " audioKbps=" << r.audioKbps
              << " ducking=" << (r.audioDuckingApplied ? 1 : 0)
              << " loudness=" << (r.audioLoudnessApplied ? 1 : 0)
              << " loudnessGainDb=" << r.audioLoudnessGainDb
              << " integratedLufs=" << r.audioIntegratedLufs
              << " fromCache=" << (r.audioLoudnessFromCache ? 1 : 0) << "\n";
    return 0;
}

int RunSoundSynthRender(const AudioArgs& aa) {
    if (!aa.synthKindSet) {
        std::cerr << "Error: --sound-synth-render requires --synth-kind <typing|click|whoosh>.\n";
        return 1;
    }
    const int count = SynthVariantCount(aa.synthRenderKind);
    if (aa.synthRenderVariant < 0 || aa.synthRenderVariant >= count) {
        std::cerr << "Invalid --synth-variant for " << ToString(aa.synthRenderKind) << " (expected 0-"
                  << (count - 1) << "): " << aa.synthRenderVariant << "\n";
        return 1;
    }
    const SynthSound s = RenderSynthSound(aa.synthRenderKind, aa.synthRenderVariant, aa.synthRenderPitch);
    const std::filesystem::path outPath = PathFromUtf8(aa.synthRenderOut);
    if (outPath.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(outPath.parent_path()));
        if (!dirErr.Ok()) {
            std::cerr << "Error: cannot create the output directory of --sound-synth-render: " << dirErr.message << "\n";
            return 1;
        }
    }
    WavWriter writer;
    ErrorInfo err = writer.Open(aa.synthRenderOut);
    if (err.Ok()) err = writer.WritePcm16(s.pcm.data(), s.frames);
    if (err.Ok()) err = writer.Finalize();
    if (!err.Ok()) {
        std::error_code rmEc;
        std::filesystem::remove(outPath, rmEc);
        std::cerr << "Sound synth render failed [" << ToString(err.code) << "]: " << err.message << "\n";
        return 1;
    }
    int32_t peak = 0;
    for (int16_t v : s.pcm) peak = std::max<int32_t>(peak, std::abs(static_cast<int32_t>(v)));
    const std::string durationSec = FormatSec3(static_cast<double>(s.Duration100ns()) / 1e7);
    std::cout << std::fixed << std::setprecision(3);
    std::cout << "=== MortalSC Sound Synth Render ===\n";
    std::cout << "Sound:     " << ToString(aa.synthRenderKind) << " variant " << aa.synthRenderVariant
              << " (" << SynthVariantName(aa.synthRenderKind, aa.synthRenderVariant) << ")"
              << " | pitch " << std::setprecision(2) << aa.synthRenderPitch << std::setprecision(3) << "\n";
    std::cout << "Output:    " << aa.synthRenderOut << " | 48 kHz stereo 16-bit | frames=" << s.frames
              << " | duration=" << durationSec << " s | peak=" << peak << "\n";
    std::cout << "SYNTH_RENDER success=1 file=" << aa.synthRenderOut
              << " kind=" << ToString(aa.synthRenderKind)
              << " variant=" << aa.synthRenderVariant
              << " variantName=" << SynthVariantName(aa.synthRenderKind, aa.synthRenderVariant)
              << " pitch=" << std::setprecision(2) << aa.synthRenderPitch << std::setprecision(3)
              << " frames=" << s.frames
              << " durationSec=" << durationSec
              << " sampleRate=48000 channels=2 peak=" << peak << "\n";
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
    // v0.10 canvas / scene / preset arguments
    CanvasSceneArgs canvasArgs;
    ScenePresetCliArgs scenePresetArgs;
    std::vector<std::string> canvasOnlyOptions;
    std::vector<std::string> presetOnlyOptions;
    // v0.11 audio mix arguments
    AudioArgs audioArgs;
    std::vector<std::string> audioSettingsOnlyOptions; // --audio-* settings given without --timeline-audio
    std::vector<std::string> audioImportOnlyOptions;   // --audio-kind / --audio-lane given without --timeline-audio-import
    std::vector<std::string> audioClipOnlyOptions;     // --audio-clip-* given without --timeline-audio-clip
    std::vector<std::string> synthRenderOnlyOptions;   // --synth-* given without --sound-synth-render
    // v0.12 visual track (privacy / B-Roll overlays / stickers) arguments
    VisualCliArgs visualArgs;
    std::vector<std::string> visualOnlyOptions;
    // v0.13 acoustic pause / subtitle / speech arguments
    PauseCliArgs pauseArgs;
    SubtitleCliArgs subtitleArgs;
    TranscribeCliArgs transcribeArgs;
    std::vector<std::string> pauseOnlyOptions;
    std::vector<std::string> audioScopeOptions;
    std::vector<std::string> subtitleOnlyOptions;
    std::vector<std::string> srtOnlyOptions;
    std::vector<std::string> speechOnlyOptions;
    // v0.14 HTML motion (--timeline-html-motion / --html-render) + pre-render cache arguments
    HtmlMotionCliArgs htmlArgs;
    std::vector<std::string> htmlOnlyOptions;        // --template / --html-* given without --timeline-html-motion
    std::string htmlRenderTemplate;                  // --html-render <template>
    std::string htmlRenderOut;                       // --out <png>
    std::string htmlRenderSize;                      // --html-size WxH
    std::vector<std::string> htmlRenderOnlyOptions;  // --out / --html-size given without --html-render
    bool htmlTemplateList = false;
    std::string prerenderCacheOp;                    // stats | clear | run
    std::string prerenderCachePackage;               // --prerender-cache-run <package>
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
        {
            const int v13rc = TryParseV13CliArg(
                a, args, i, pauseArgs, subtitleArgs, transcribeArgs,
                pauseOnlyOptions, audioScopeOptions, subtitleOnlyOptions, srtOnlyOptions, speechOnlyOptions);
            if (v13rc < 0) return 1;
            if (v13rc > 0) continue;
        }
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
            canvasArgs.dryRun = true;
            scenePresetArgs.dryRun = true;
            audioArgs.dryRun = true;
            visualArgs.dryRun = true;
            htmlArgs.dryRun = true;
            dryRunSeen = true;
        } else if (a == "--html-template-list") {
            htmlTemplateList = true;
        } else if (a == "--html-render") {
            if (!needVal(htmlRenderTemplate)) return 1;
        } else if (a == "--out") {
            if (!needVal(htmlRenderOut)) return 1;
            htmlRenderOnlyOptions.push_back(a);
        } else if (a == "--html-size") {
            if (!needVal(htmlRenderSize)) return 1;
            htmlRenderOnlyOptions.push_back(a);
        } else if (a == "--prerender-cache-stats" || a == "--prerender-cache-clear") {
            if (!prerenderCacheOp.empty()) {
                std::cerr << "Error: only one --prerender-cache-* command per invocation.\n";
                return 1;
            }
            prerenderCacheOp = a == "--prerender-cache-stats" ? "stats" : "clear";
        } else if (a == "--prerender-cache-run") {
            if (!prerenderCacheOp.empty()) {
                std::cerr << "Error: only one --prerender-cache-* command per invocation.\n";
                return 1;
            }
            prerenderCacheOp = "run";
            if (!needVal(prerenderCachePackage)) return 1;
        } else if (a == "--timeline-html-motion" || a == "--template" || a.rfind("--html-", 0) == 0) {
            // v0.14 HTML motion options live in their own parser (see ParseHtmlMotionArgs);
            // --html-param / --html-camera-slot are shared with --html-render.
            const ArgParse r = ParseHtmlMotionArgs(a, args, i, htmlArgs, htmlOnlyOptions);
            if (r == ArgParse::Error) return 1;
            if (r == ArgParse::NotHandled) {
                std::cerr << "Unknown option: " << a << "\n";
                PrintUsage();
                return 1;
            }
        } else if (a == "--timeline-visual" || a.rfind("--visual-", 0) == 0) {
            // v0.12 visual track options live in their own parser (see ParseVisualArgs).
            const ArgParse r = ParseVisualArgs(a, args, i, visualArgs, visualOnlyOptions);
            if (r == ArgParse::Error) return 1;
            if (r == ArgParse::NotHandled) {
                std::cerr << "Unknown option: " << a << "\n";
                PrintUsage();
                return 1;
            }
        } else if (a == "--timeline-canvas" || a.rfind("--canvas-", 0) == 0 ||
                   a.rfind("--crop-", 0) == 0 || a.rfind("--bg-", 0) == 0 ||
                   a.rfind("--card-", 0) == 0 || a.rfind("--mockup-", 0) == 0 ||
                   a.rfind("--camera-post-", 0) == 0 || a.rfind("--camera-beauty", 0) == 0 ||
                   a.rfind("--camera-motion-", 0) == 0 || a.rfind("--cut-", 0) == 0 ||
                   a.rfind("--scene-preset-", 0) == 0) {
            const ArgParse r = ParseV010SceneArgs(
                a, args, i, canvasArgs, scenePresetArgs, canvasOnlyOptions, presetOnlyOptions);
            if (r == ArgParse::Error) return 1;
            if (r == ArgParse::NotHandled) {
                std::cerr << "Unknown option: " << a << "\n";
                PrintUsage();
                return 1;
            }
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
        } else if (IsV011AudioOption(a)) {
            // v0.11 audio mix options live in their own parser (same pattern as
            // the camera motion / canvas routing); an unknown sub-option is
            // refused instead of falling through to the default recording.
            const ArgParse r = ParseV011AudioArgs(
                a, args, i, audioArgs, audioSettingsOnlyOptions, audioImportOnlyOptions,
                audioClipOnlyOptions, synthRenderOnlyOptions);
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
        } else if (a == "--use-prerender-cache") {
            exportOpts.usePrerenderCache = true;
            exportOptsSet = true;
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
    // v0.13 command classification (checked together with v0.11/v0.12 mutual exclusion).
    const bool hasAnalyzePauses = !pauseArgs.analyzePackage.empty();
    const bool hasTightenPauses = !pauseArgs.tightenPackage.empty();
    const bool hasSubEdit = !subtitleArgs.packagePath.empty();
    const bool hasImportSrt = !subtitleArgs.importSrtPackage.empty();
    const bool hasExportSrt = !subtitleArgs.exportSrtPackage.empty();
    const bool hasCheckPacks = transcribeArgs.checkPacks;
    const bool hasTranscribe = !transcribeArgs.packagePath.empty();
    const int v13CommandCount =
        (hasAnalyzePauses ? 1 : 0) + (hasTightenPauses ? 1 : 0) +
        (hasSubEdit ? 1 : 0) + (hasImportSrt ? 1 : 0) + (hasExportSrt ? 1 : 0) +
        (hasCheckPacks ? 1 : 0) + (hasTranscribe ? 1 : 0);
    if (v13CommandCount > 1) {
        std::cerr << "Error: conflicting v0.13 commands cannot be combined in one invocation.\n";
        return 1;
    }
    const bool v13Command = (v13CommandCount > 0);

    // v0.11/v0.12/v0.13 commands are mutually exclusive with other timeline edit / export commands.
    const bool v011AudioCommand = !audioArgs.op.empty();
    const bool v011AudioEdit = v011AudioCommand && audioArgs.op != "loudness";
    const bool nonV13TimelineEdit = !editArgs.op.empty() || !autoZoomArgs.packagePath.empty() ||
                                    !motionArgs.packagePath.empty() || !openingArgs.packagePath.empty() ||
                                    !canvasArgs.packagePath.empty() || !scenePresetArgs.op.empty() ||
                                    !visualArgs.packagePath.empty();
    const bool otherTimelineEdit = nonV13TimelineEdit || v13Command;
    // (the v0.14 --timeline-html-motion package is counted separately: it is
    // one of the v0.14 commands, not an "other" edit for their exclusivity check)
    const bool anyTimelineEdit = otherTimelineEdit || !htmlArgs.packagePath.empty();
    // v0.14 commands are exclusive with the other timeline edit / export commands.
    const bool v014Command = htmlTemplateList || !htmlRenderTemplate.empty() || !prerenderCacheOp.empty() ||
                             !htmlArgs.packagePath.empty();
    if (v011AudioCommand && (anyTimelineEdit || !timelineExportPath.empty() || !audioArgs.m4aPackagePath.empty())) {
        std::cerr << "Error: --timeline-audio* commands cannot be combined with other --timeline-* / --scene-preset-* / export commands.\n";
        return 1;
    }
    if (!audioArgs.m4aPackagePath.empty() && (anyTimelineEdit || !timelineExportPath.empty())) {
        std::cerr << "Error: --export-audio-m4a cannot be combined with other --timeline-* / --scene-preset-* / --timeline-export commands.\n";
        return 1;
    }
    if (!audioArgs.synthRenderOut.empty() &&
        (anyTimelineEdit || v011AudioCommand || !timelineExportPath.empty() || !audioArgs.m4aPackagePath.empty())) {
        std::cerr << "Error: --sound-synth-render cannot be combined with timeline commands.\n";
        return 1;
    }
    if (v13Command && (nonV13TimelineEdit || !timelineExportPath.empty() || !timelineInfoPath.empty() || v014Command)) {
        std::cerr << "Error: v0.13 subtitle/pause/speech commands cannot be combined with other --timeline-* / --scene-preset-* / export / v0.14 commands.\n";
        return 1;
    }
    if (v014Command) {
        // otherTimelineEdit already includes the v0.13 commands (see above).
        const bool other = otherTimelineEdit || v011AudioCommand ||
                           !timelineExportPath.empty() || !audioArgs.m4aPackagePath.empty() ||
                           !audioArgs.synthRenderOut.empty() || !timelineInfoPath.empty();
        const size_t v014Count = (htmlTemplateList ? 1u : 0u) + (!htmlRenderTemplate.empty() ? 1u : 0u) +
                                 (!prerenderCacheOp.empty() ? 1u : 0u) + (!htmlArgs.packagePath.empty() ? 1u : 0u);
        if (other || v014Count > 1) {
            std::cerr << "Error: --timeline-html-motion / --html-template-list / --html-render / --prerender-cache-* "
                         "cannot be combined with other commands; run them as separate invocations.\n";
            return 1;
        }
        for (const auto& opt : editOnlyOptions) {
            std::cerr << "Error: " << opt << " is not valid with the v0.14 HTML motion / pre-render commands.\n";
            return 1;
        }
        if (compOverrides.anySet && prerenderCacheOp != "run") {
            std::cerr << "Error: compositor options are only valid with --timeline-export / --export-project / --preview-frame / --prerender-cache-run.\n";
            return 1;
        }
    }
    if (v011AudioCommand) {
        for (const auto& opt : editOnlyOptions) {
            const bool ok = (audioArgs.op == "import" && (opt == "--media" || opt == "--import-mode")) ||
                            (audioArgs.op == "clip" && opt == "--clip-id");
            if (!ok) {
                std::cerr << "Error: " << opt << " is not valid with --timeline-audio"
                          << (audioArgs.op == "settings" ? "" : "-" + audioArgs.op) << ".\n";
                return 1;
            }
        }
    }
    if (editArgs.op.empty() && autoZoomArgs.packagePath.empty() && motionArgs.packagePath.empty() &&
        openingArgs.packagePath.empty() && canvasArgs.packagePath.empty() && scenePresetArgs.op.empty() &&
        !v011AudioCommand && visualArgs.packagePath.empty() && htmlArgs.packagePath.empty() &&
        reportOrphans(editOnlyOptions, "a --timeline-* edit command")) return 1;
    if (autoZoomArgs.packagePath.empty() && reportOrphans(autoZoomOnlyOptions, "--timeline-auto-zoom")) return 1;
    if (motionArgs.packagePath.empty() && reportOrphans(motionOnlyOptions, "--timeline-motion")) return 1;
    if (openingArgs.packagePath.empty() && reportOrphans(openingOnlyOptions, "--timeline-opening")) return 1;
    if (canvasArgs.packagePath.empty() && reportOrphans(canvasOnlyOptions, "--timeline-canvas")) return 1;
    if (scenePresetArgs.op.empty() && reportOrphans(presetOnlyOptions, "a --scene-preset-* command")) return 1;
    if (audioArgs.op != "settings" && reportOrphans(audioSettingsOnlyOptions, "--timeline-audio")) return 1;
    if (audioArgs.op != "import" && reportOrphans(audioImportOnlyOptions, "--timeline-audio-import")) return 1;
    if (audioArgs.op != "clip" && reportOrphans(audioClipOnlyOptions, "--timeline-audio-clip")) return 1;
    if (audioArgs.synthRenderOut.empty() && reportOrphans(synthRenderOnlyOptions, "--sound-synth-render")) return 1;
    if (visualArgs.packagePath.empty() && reportOrphans(visualOnlyOptions, "--timeline-visual")) return 1;
    // v0.14: --template / --html-* need --timeline-html-motion; --html-render accepts --html-param /
    // --html-camera-slot (and --at-sec / --html-size / --out) only.
    if (htmlArgs.packagePath.empty()) {
        for (const auto& opt : htmlOnlyOptions) {
            const bool forRender = !htmlRenderTemplate.empty() && (opt == "--html-param" || opt == "--html-camera-slot");
            if (forRender) continue;
            std::cerr << "Error: " << opt << " requires --timeline-html-motion"
                      << (!htmlRenderTemplate.empty() ? " (not valid with --html-render)" : "") << ".\n";
            return 1;
        }
    }
    if (htmlRenderTemplate.empty() && reportOrphans(htmlRenderOnlyOptions, "--html-render")) return 1;

    const bool hasPauseOrSnapCmd = hasAnalyzePauses || hasTightenPauses || (hasSubEdit && !subtitleArgs.snapCueId.empty());
    const bool hasAudioScopeCmd = hasPauseOrSnapCmd || hasTranscribe;
    if (!hasPauseOrSnapCmd && reportOrphans(pauseOnlyOptions, "--timeline-analyze-pauses, --timeline-tighten-pauses, or --sub-snap")) return 1;
    if (!hasAudioScopeCmd && reportOrphans(audioScopeOptions, "--timeline-analyze-pauses, --timeline-tighten-pauses, --timeline-transcribe, or --sub-snap")) return 1;
    if (!hasSubEdit && reportOrphans(subtitleOnlyOptions, "--timeline-subtitles")) return 1;
    if (!hasImportSrt && !hasExportSrt && reportOrphans(srtOnlyOptions, "--timeline-import-srt or --timeline-export-srt")) return 1;
    if (hasImportSrt) {
        for (const auto& opt : srtOnlyOptions) {
            if (opt == "--srt-bom" || opt == "--srt-crlf") {
                std::cerr << "Error: " << opt << " is only valid with --timeline-export-srt.\n";
                return 1;
            }
        }
    }
    if (!hasTranscribe && reportOrphans(speechOnlyOptions, "--timeline-transcribe")) return 1;
    if (hasSubEdit) {
        if ((subtitleArgs.hasAddPrimary || subtitleArgs.hasAddSecondary) && !subtitleArgs.hasAdd) {
            std::cerr << "Error: --sub-primary / --sub-secondary require --sub-add <start>-<end>.\n";
            return 1;
        }
        if (subtitleOnlyOptions.empty()) {
            std::cerr << "Error: --timeline-subtitles requires at least one --sub-* edit option.\n";
            return 1;
        }
    }
    if (dryRunSeen && editArgs.op.empty() && autoZoomArgs.packagePath.empty() &&
        motionArgs.packagePath.empty() && openingArgs.packagePath.empty() &&
        canvasArgs.packagePath.empty() && scenePresetArgs.op != "apply" && !v011AudioEdit &&
        visualArgs.packagePath.empty() && htmlArgs.packagePath.empty() &&
        !hasTightenPauses && !hasSubEdit && !hasImportSrt && !hasTranscribe) {
        std::cerr << "Error: --dry-run requires a --timeline-* edit command.\n";
        return 1;
    }
    if (timelineExportPath.empty()) {
        if (!audioArgs.m4aPackagePath.empty()) {
            // Only the range applies to the audio-only export; anything else
            // would be silently ignored otherwise.
            for (const auto& opt : exportOnlyOptions) {
                if (opt != "--export-range") {
                    std::cerr << "Error: " << opt << " is not valid with --export-audio-m4a (only --export-range applies).\n";
                    return 1;
                }
            }
        } else if (prerenderCacheOp == "run") {
            // The pre-render run shares the export settings; the estimate-only
            // switch and the cache reuse itself do not apply to it.
            for (const auto& opt : exportOnlyOptions) {
                if (opt == "--estimate-only" || opt == "--use-prerender-cache") {
                    std::cerr << "Error: " << opt << " is not valid with --prerender-cache-run.\n";
                    return 1;
                }
            }
        } else if (reportOrphans(exportOnlyOptions, "--timeline-export")) return 1;
    }
    if (waveformMedia.empty() && reportOrphans(waveformOnlyOptions, "--waveform")) return 1;
    if (thumbnailsMedia.empty() && reportOrphans(thumbnailsOnlyOptions, "--thumbnails")) return 1;
    if (hasCheckPacks || hasTranscribe) {
        transcribeArgs.dryRun = dryRunSeen;
        return RunSpeechCommand(transcribeArgs);
    }
    if (hasAnalyzePauses || hasTightenPauses) {
        pauseArgs.dryRun = dryRunSeen;
        return RunPauseAnalysisOrTightenCommand(pauseArgs);
    }
    if (hasSubEdit || hasImportSrt || hasExportSrt) {
        subtitleArgs.dryRun = dryRunSeen;
        return RunSubtitleCommand(subtitleArgs, pauseArgs);
    }
    // --timeline-visual is a package command of its own: --timeline-info (dispatched
    // right below) would silently drop the visual edit, and --timeline-export would
    // be silently dropped by the visual dispatch. Refuse both before anything runs.
    if (!visualArgs.packagePath.empty() && (!timelineExportPath.empty() || !timelineInfoPath.empty())) {
        std::cerr << "Error: --timeline-visual cannot be combined with "
                  << (!timelineInfoPath.empty() ? "--timeline-info" : "--timeline-export")
                  << "; run them as separate invocations.\n";
        return 1;
    }
    if (!timelineInfoPath.empty()) return RunTimelineInfoCommand(timelineInfoPath);
    // v0.14 HTML motion / pre-render cache commands (exclusive; checked above)
    if (htmlTemplateList) return RunHtmlTemplateList();
    if (!htmlRenderTemplate.empty()) {
        return RunHtmlRenderCommand(
            htmlRenderTemplate, htmlRenderOut, hasAtSec, atSec, htmlRenderSize, htmlArgs.params,
            htmlArgs.cameraSlot.value_or(false));
    }
    if (!prerenderCacheOp.empty()) {
        return RunPrerenderCacheCommand(prerenderCacheOp, prerenderCachePackage, exportOpts, compOverrides);
    }
    if (!htmlArgs.packagePath.empty()) {
        // --timeline-html-motion edits one package on its own (see the v0.14
        // exclusivity check above).
        return RunTimelineHtmlMotionCommand(htmlArgs, hasAtSec, atSec, hasDurationArg, durationSec);
    }
    if (!visualArgs.packagePath.empty()) {
        // --timeline-visual edits one package on its own: mixing it with another
        // --timeline-* package command would silently drop the second one.
        {
            const char* other = nullptr;
            if (!editArgs.op.empty()) other = "a --timeline-* edit command";
            else if (!autoZoomArgs.packagePath.empty()) other = "--timeline-auto-zoom";
            else if (!motionArgs.packagePath.empty()) other = "--timeline-motion";
            else if (!openingArgs.packagePath.empty()) other = "--timeline-opening";
            else if (!canvasArgs.packagePath.empty()) other = "--timeline-canvas";
            else if (!scenePresetArgs.op.empty()) other = "a --scene-preset-* command";
            // (The v0.11 --timeline-audio* / --export-audio-m4a / --sound-synth-render
            // exclusivity checks above already cover --timeline-visual through
            // anyTimelineEdit and run first; the v0.13 / v0.14 checks likewise;
            // --timeline-info / --timeline-export are refused by the check right
            // before the --timeline-info dispatch.)
            if (other) {
                std::cerr << "Error: --timeline-visual cannot be combined with " << other << "; run them as separate invocations.\n";
                return 1;
            }
        }
        // --source-id feeds --visual-overlay-add; every other v0.8 edit option is refused.
        bool visualSourceId = false;
        for (const auto& opt : editOnlyOptions) {
            if (opt != "--source-id") {
                std::cerr << "Error: " << opt << " is not valid with --timeline-visual.\n";
                return 1;
            }
            visualSourceId = true;
        }
        if (visualSourceId && visualArgs.op != "overlay-add") {
            std::cerr << "Error: --source-id is only valid with --visual-overlay-add.\n";
            return 1;
        }
        return RunTimelineVisualCommand(
            visualArgs, hasAtSec, atSec, hasDurationArg, durationSec,
            visualSourceId, editArgs.sourceId);
    }
    if (!canvasArgs.packagePath.empty()) {
        for (const auto& opt : editOnlyOptions) {
            if (opt != "--clip-id") {
                std::cerr << "Error: " << opt << " is not valid with --timeline-canvas.\n";
                return 1;
            }
        }
        return RunTimelineCanvasCommand(
            canvasArgs, editArgs.hasClipId, editArgs.clipId,
            hasAtSec, atSec, hasDurationArg, durationSec);
    }
    if (!scenePresetArgs.op.empty()) {
        for (const auto& opt : editOnlyOptions) {
            if (opt != "--clip-id" || scenePresetArgs.op != "apply") {
                std::cerr << "Error: " << opt << " is not valid with --scene-preset-" << scenePresetArgs.op << ".\n";
                return 1;
            }
        }
        return RunScenePresetCommand(scenePresetArgs, editArgs.hasClipId, editArgs.clipId);
    }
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
    // v0.11 audio mix commands
    if (v011AudioCommand) {
        if (audioArgs.op == "loudness") return RunTimelineAudioLoudness(audioArgs.packagePath);
        audioArgs.clipId = editArgs.clipId;
        audioArgs.mediaPath = editArgs.mediaPath;
        audioArgs.importMode = editArgs.importMode;
        audioArgs.hasAt = hasAtSec;
        audioArgs.atSec = atSec;
        audioArgs.hasDuration = hasDurationArg;
        audioArgs.durationSec = durationSec;
        return RunTimelineAudioCommand(audioArgs);
    }
    if (!audioArgs.m4aPackagePath.empty()) {
        TimelineExportOptions m4aOpts{};
        if (hasExportRange) {
            m4aOpts.rangeStart100ns = SecTo100ns(exportRangeStartSec);
            m4aOpts.rangeEnd100ns = hasExportRangeEnd ? SecTo100ns(exportRangeEndSec) : -1;
        }
        return RunExportAudioM4a(audioArgs.m4aPackagePath, audioArgs.m4aOutputPath, m4aOpts);
    }
    if (!audioArgs.synthRenderOut.empty()) {
        return RunSoundSynthRender(audioArgs);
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
