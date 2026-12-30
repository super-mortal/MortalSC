#include "mortalsc/mcp_tools.h"

#include "mortalsc/cursor_motion.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/logger.h"
#include "mortalsc/mcp_snapshot.h"
#include "mortalsc/project.h"
#include "mortalsc/sound_synth.h"
#include "mortalsc/timeline_export.h"
#include "mortalsc/visual_timeline.h"
#include "mortalsc/wav_writer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace mortalsc {

namespace {

constexpr int64_t kSec = 10'000'000LL;

// Read-only tools never stage a write (shared by the registry definitions
// and the public mcp::IsMcpReadTool).
bool IsMcpReadToolName(const std::string& name) noexcept {
    return name == mcp::kToolGetProjectSummary || name == mcp::kToolGetMainTrack || name == mcp::kToolSubtitleRead ||
           name == mcp::kToolAnalyzeSpeech || name == mcp::kToolCanvasSnapshot || name == mcp::kToolHtmlMotionRead;
}

// True when `path` ends with `ext` (ASCII, case-insensitive).
bool HasExtension(const std::string& path, const char* ext) {
    const size_t n = std::strlen(ext);
    if (path.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        char a = path[path.size() - n + i];
        char b = ext[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// JSON helpers
// ---------------------------------------------------------------------------

JsonValue JStr(const std::string& s) { return JsonValue::MakeString(s); }
JsonValue JNum(double v) { return JsonValue::MakeNumber(v); }
JsonValue JInt(int64_t v) { return JsonValue::MakeNumber(static_cast<double>(v)); }
JsonValue JBool(bool v) { return JsonValue::MakeBool(v); }

double SecOf(int64_t t100ns) { return static_cast<double>(t100ns) / static_cast<double>(kSec); }

// Converts seconds to 100 ns units; false for non-finite / out-of-range values.
bool SecTo100nsChecked(double sec, int64_t& out) {
    if (!std::isfinite(sec) || sec < 0.0 || sec > 43200.0) return false;
    const double scaled = sec * static_cast<double>(kSec);
    if (scaled > 9.0e18) return false;
    out = static_cast<int64_t>(std::llround(scaled));
    return out >= 0;
}

// Strict argument reader: every violation appends to `error`.
struct McpArgs {
    const JsonValue& a;
    std::string error;

    bool Failed() const { return !error.empty(); }
    const JsonValue* Find(const char* key) const { return a.Find(key); }

    bool GetString(const char* key, std::string& out, bool required) {
        const JsonValue* v = a.Find(key);
        if (!v || v->IsNull()) {
            if (required) error += std::string("missing `") + key + "`; ";
            return !required;
        }
        if (!v->IsString()) { error += std::string("`") + key + "` must be a string; "; return false; }
        out = v->stringVal;
        return true;
    }
    bool GetDouble(const char* key, double& out, bool required, double lo, double hi) {
        const JsonValue* v = a.Find(key);
        if (!v || v->IsNull()) {
            if (required) error += std::string("missing `") + key + "`; ";
            return !required;
        }
        if (!v->IsNumber() || !std::isfinite(v->numberVal)) {
            error += std::string("`") + key + "` must be a finite number; ";
            return false;
        }
        if (v->numberVal < lo || v->numberVal > hi) {
            error += std::string("`") + key + "` must be within [" + std::to_string(lo) + ", " + std::to_string(hi) + "]; ";
            return false;
        }
        out = v->numberVal;
        return true;
    }
    bool GetInt(const char* key, int64_t& out, bool required, int64_t lo, int64_t hi) {
        const JsonValue* v = a.Find(key);
        if (!v || v->IsNull()) {
            if (required) error += std::string("missing `") + key + "`; ";
            return !required;
        }
        int64_t n = 0;
        if (!v->IsNumber() || !TryNumberToInt64(v->numberVal, n)) {
            error += std::string("`") + key + "` must be an integer; ";
            return false;
        }
        if (n < lo || n > hi) {
            error += std::string("`") + key + "` must be within [" + std::to_string(lo) + ", " + std::to_string(hi) + "]; ";
            return false;
        }
        out = n;
        return true;
    }
    bool GetBool(const char* key, bool& out, bool required) {
        const JsonValue* v = a.Find(key);
        if (!v || v->IsNull()) {
            if (required) error += std::string("missing `") + key + "`; ";
            return !required;
        }
        if (!v->IsBool()) { error += std::string("`") + key + "` must be a boolean; "; return false; }
        out = v->boolVal;
        return true;
    }
    bool GetSec(const char* key, int64_t& out100ns, bool required) {
        double sec = 0.0;
        if (!GetDouble(key, sec, required, 0.0, 43200.0)) return false;
        const JsonValue* v = a.Find(key);
        if (!v || v->IsNull()) return true;
        if (!SecTo100nsChecked(sec, out100ns)) { error += std::string("`") + key + "` is out of range; "; return false; }
        return true;
    }
    bool GetMs(const char* key, int64_t& out100ns, bool required, double loMs, double hiMs) {
        double ms = 0.0;
        if (!GetDouble(key, ms, required, loMs, hiMs)) return false;
        const JsonValue* v = a.Find(key);
        if (!v || v->IsNull()) return true;
        out100ns = static_cast<int64_t>(std::llround(ms * 10'000.0));
        return true;
    }
    bool GetRevision(uint64_t& out) {
        const JsonValue* v = a.Find("revision");
        if (!v) { error += "missing `revision` (call get_project_summary first and echo its revision); "; return false; }
        int64_t n = 0;
        if (!v->IsNumber() || !TryNumberToInt64(v->numberVal, n) || n < 0) {
            error += "`revision` must be a non-negative integer; ";
            return false;
        }
        out = static_cast<uint64_t>(n);
        return true;
    }
    // Position inside the timeline (0..duration); beyond the end is OUT_OF_RANGE.
    bool GetTimelinePos(const char* key, const EditTimeline& tl, int64_t& out100ns, bool required) {
        double sec = 0.0;
        if (!GetDouble(key, sec, required, 0.0, 43200.0)) return false;
        const JsonValue* v = a.Find(key);
        if (!v || v->IsNull()) return true;
        if (!SecTo100nsChecked(sec, out100ns)) { error += std::string("`") + key + "` is out of range; "; return false; }
        if (out100ns > tl.Duration100ns()) {
            error += std::string("`") + key + "`=" + std::to_string(sec) + " s is beyond the timeline end (" +
                     std::to_string(SecOf(tl.Duration100ns())) + " s); ";
            return false;
        }
        return true;
    }
};

McpToolResult ArgError(const McpArgs& args) {
    std::string msg = args.error;
    if (msg.size() > 2 && msg.compare(msg.size() - 2, 2, "; ") == 0) msg.resize(msg.size() - 2);
    return McpToolResult::Fail(mcp::kErrInvalidParams, msg.empty() ? "invalid arguments" : msg);
}

McpToolResult FailOf(const ErrorInfo& err) {
    const std::string& m = err.message;
    // "不存在" is the core's canonical "no such id" wording (edit_timeline /
    // audio_mix lookups); everything else keeps its category.
    if (m.find("unknown") != std::string::npos || m.find("Unknown") != std::string::npos ||
        m.find("not found") != std::string::npos || m.find("no clip") != std::string::npos ||
        m.find("不存在") != std::string::npos) {
        return McpToolResult::Fail(mcp::kErrNotFound, m);
    }
    if (err.code == ErrorCode::InvalidArgument || err.code == ErrorCode::InvalidState) {
        return McpToolResult::Fail(mcp::kErrOutOfRange, m);
    }
    if (err.code == ErrorCode::Cancelled) return McpToolResult::Fail(mcp::kErrCancelled, m);
    if (err.code == ErrorCode::IoError) return McpToolResult::Fail(mcp::kErrIo, m);
    return McpToolResult::Fail(mcp::kErrInternal, m);
}

JsonValue ClipsJson(const EditTimeline& tl) {
    JsonValue clips = JsonValue::MakeArray();
    for (const EditClip& c : tl.clips) {
        JsonValue j = JsonValue::MakeObject();
        j["id"] = JStr(c.id);
        j["kind"] = JStr(ToString(c.kind));
        j["startSec"] = JNum(SecOf(c.timelineStart100ns));
        j["endSec"] = JNum(SecOf(c.TimelineEnd100ns()));
        j["sourceId"] = JStr(c.sourceId);
        j["label"] = JStr(c.label);
        clips.Push(std::move(j));
    }
    return clips;
}

McpToolResult OpResult(const std::string& op, const EditTimeline& tl, std::vector<std::string> affected = {}) {
    JsonValue s = JsonValue::MakeObject();
    s["op"] = JStr(op);
    s["durationSec"] = JNum(SecOf(tl.Duration100ns()));
    s["clipCount"] = JInt(static_cast<int64_t>(tl.clips.size()));
    s["clips"] = ClipsJson(tl);
    JsonValue aff = JsonValue::MakeArray();
    for (const std::string& id : affected) aff.Push(JStr(id));
    s["affectedClipIds"] = std::move(aff);
    std::string text = op + " ok: " + std::to_string(tl.clips.size()) + " clips, duration " +
                       std::to_string(SecOf(tl.Duration100ns())) + " s";
    return McpToolResult::Ok(std::move(text), std::move(s));
}

// ---------------------------------------------------------------------------
// JSON Schema builders
// ---------------------------------------------------------------------------

JsonValue Prop(const char* type, const char* desc) {
    JsonValue p = JsonValue::MakeObject();
    p["type"] = JStr(type);
    p["description"] = JStr(desc);
    return p;
}

JsonValue PropEnum(const char* desc, std::vector<std::string> values) {
    JsonValue p = JsonValue::MakeObject();
    p["type"] = JStr("string");
    p["description"] = JStr(desc);
    JsonValue en = JsonValue::MakeArray();
    for (auto& v : values) en.Push(JStr(v));
    p["enum"] = std::move(en);
    return p;
}

JsonValue PropNumber(const char* desc, double lo, double hi) {
    JsonValue p = Prop("number", desc);
    p["minimum"] = JNum(lo);
    p["maximum"] = JNum(hi);
    return p;
}

JsonValue PropInt(const char* desc, double lo, double hi) {
    JsonValue p = Prop("integer", desc);
    p["minimum"] = JNum(lo);
    p["maximum"] = JNum(hi);
    return p;
}

struct SchemaBuilder {
    JsonValue schema = JsonValue::MakeObject();
    JsonValue props = JsonValue::MakeObject();
    JsonValue required = JsonValue::MakeArray();

    SchemaBuilder() {
        schema["type"] = JStr("object");
        schema["additionalProperties"] = JBool(false);
    }
    SchemaBuilder& Add(const char* name, JsonValue prop, bool req = false) {
        props[name] = std::move(prop);
        if (req) required.Push(JStr(name));
        return *this;
    }
    JsonValue Build() {
        schema["properties"] = std::move(props);
        if (!required.arrayVal.empty()) schema["required"] = std::move(required);
        return schema;
    }
};

JsonValue RevisionProp() {
    return PropInt("Revision token from the latest read (get_project_summary). Stale values are rejected with REVISION_CONFLICT.", 0, 9007199254740992.0);
}

// ---------------------------------------------------------------------------
// Schema definitions
// ---------------------------------------------------------------------------

McpToolDefinition Def(const char* name, const char* desc, JsonValue schema) {
    McpToolDefinition d;
    d.name = name;
    d.description = desc;
    d.inputSchema = std::move(schema);
    d.readOnly = IsMcpReadToolName(name);
    return d;
}

std::vector<McpToolDefinition> MakeDefinitions() {
    std::vector<McpToolDefinition> out;
    {
        SchemaBuilder s;
        s.Add("includeSources", Prop("boolean", "List media sources (default true)."));
        s.Add("includeClips", Prop("boolean", "List main-track clips (default true)."));
        s.Add("includeMarkers", Prop("boolean", "List markers (default true)."));
        out.push_back(Def(mcp::kToolGetProjectSummary,
            "Read-only overview of the open project: revision token (echo it in every write tool), duration, "
            "sources, main-track clips, markers and the counts of motion / visual / audio / subtitle / HTML "
            "motion objects, plus which assistant services are available.", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("revision", RevisionProp(), true);
        s.Add("path", Prop("string", "Absolute path of an MP4 file or another .mortalsc package directory."), true);
        s.Add("mode", PropEnum("copy = import a stored copy into the package (default), reference = link in place.", {"copy", "reference"}));
        s.Add("atSec", PropNumber("Output position; omitted or -1 appends at the end.", -1.0, 43200.0));
        s.Add("displayName", Prop("string", "Optional media-bin name."));
        out.push_back(Def(mcp::kToolImportMedia,
            "Imports a video file (or another project package) into the media bin and inserts it as a new "
            "main-track clip at atSec (default: appended). Writes through the transaction (revision required).", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("atSec", PropNumber("When given, also reports which clip covers this position.", 0.0, 43200.0));
        out.push_back(Def(mcp::kToolGetMainTrack,
            "Read-only listing of the main track: every clip with index, id, kind, source, output and source "
            "ranges, speed and label, plus markers and the total duration.", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("revision", RevisionProp(), true);
        s.Add("op", PropEnum("Cut operation.", {"split", "trim", "delete_clip", "delete_range", "merge", "merge_all",
                                                 "insert_black", "insert_freeze", "insert_source", "set_speed", "label",
                                                 "add_marker", "remove_marker"}), true);
        s.Add("clipId", Prop("string", "Target clip id (split / trim / delete_clip / merge / insert_freeze / insert_source-free ops / set_speed / label)."));
        s.Add("secondClipId", Prop("string", "Right neighbour for op=merge."));
        s.Add("atSec", PropNumber("Output position in seconds (split / trim / insert_black / insert_freeze / insert_source / add_marker).", 0.0, 43200.0));
        s.Add("side", PropEnum("trim side relative to atSec.", {"before", "after"}));
        s.Add("startSec", PropNumber("delete_range start.", 0.0, 43200.0));
        s.Add("endSec", PropNumber("delete_range end (exclusive).", 0.0, 43200.0));
        s.Add("durationSec", PropNumber("Length of the inserted black / freeze segment.", 0.001, 43200.0));
        s.Add("sourceId", Prop("string", "Media-bin source for op=insert_source."));
        s.Add("sourceInSec", PropNumber("insert_source in-point (default 0).", 0.0, 43200.0));
        s.Add("sourceOutSec", PropNumber("insert_source out-point (default: end of source).", 0.0, 43200.0));
        s.Add("speed", PropNumber("Playback speed for set_speed / insert_source.", 1.0, 100.0));
        s.Add("label", Prop("string", "New label (op=label) or marker label (op=add_marker)."));
        s.Add("markerId", Prop("string", "Marker id for op=remove_marker."));
        s.Add("color", Prop("string", "Optional marker colour #RRGGBB."));
        out.push_back(Def(mcp::kToolTimelineCut,
            "Atomic main-track edit with ripple semantics: split, trim, delete clip / range, merge, insert "
            "black / freeze / media-bin source, change speed, relabel, add / remove marker. One call = one "
            "history step. Stale revision -> REVISION_CONFLICT, nothing is persisted.", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("scope", PropEnum("Audio scope for the pause analysis.", {"auto", "mic", "system", "mixed"}));
        s.Add("minPauseMs", PropInt("Minimum pause length (default 350).", 150, 10000));
        s.Add("transcribe", Prop("boolean", "Also run speech recognition when it is configured (default true)."));
        s.Add("applyTranscription", Prop("boolean", "Replace the subtitle track with the recognized cues (default false; a write)."));
        s.Add("revision", RevisionProp());
        out.push_back(Def(mcp::kToolAnalyzeSpeech,
            "Acoustic silence / breath-pause analysis (v0.13) of the timeline audio, plus optional speech "
            "recognition into subtitle cues. Returns an explainable status when transcription is not "
            "configured (language pack missing / API disabled) instead of failing.", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("includeWords", Prop("boolean", "Include word-level timings (default false)."));
        s.Add("cueId", Prop("string", "Only this cue."));
        out.push_back(Def(mcp::kToolSubtitleRead,
            "Read-only listing of the subtitle track: enabled flag, style and every cue with its times, texts "
            "and lock state.", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("revision", RevisionProp(), true);
        s.Add("op", PropEnum("Subtitle operation.", {"add", "update", "remove", "replace", "enable", "clear"}), true);
        s.Add("cueId", Prop("string", "Target cue (update / remove)."));
        s.Add("cue", Prop("object", "Cue fields for add (startSec, endSec, primary, secondary, locked) or update (partial)."));
        s.Add("cues", Prop("array", "Full cue list for op=replace."));
        s.Add("enabled", Prop("boolean", "op=enable."));
        out.push_back(Def(mcp::kToolSubtitleWrite,
            "Creates / updates / removes subtitle cues, replaces the whole track, toggles the track or clears "
            "it. Writes through the transaction (revision required).", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("revision", RevisionProp());
        s.Add("op", PropEnum("Alignment operation.", {"snap", "snap_all", "evenly_space", "import_srt", "export_srt"}), true);
        s.Add("cueId", Prop("string", "Cue for op=snap."));
        s.Add("breathPadMs", PropInt("Breath margin kept on both sides when snapping (default 100).", 0, 2000));
        s.Add("scope", PropEnum("Audio scope for the silence analysis used by snap / snap_all.", {"auto", "mic", "system", "mixed"}));
        s.Add("startSec", PropNumber("evenly_space range start (default 0).", 0.0, 43200.0));
        s.Add("endSec", PropNumber("evenly_space range end (default timeline end).", 0.0, 43200.0));
        s.Add("path", Prop("string", ".srt file path for import_srt / export_srt."));
        s.Add("slot", PropEnum("Language slot of the .srt.", {"bilingual", "primary", "secondary"}));
        out.push_back(Def(mcp::kToolSubtitleAlign,
            "Aligns subtitles to the speech: snap one / all cues onto detected silence boundaries, spread "
            "cues evenly over a range, import an .srt into the track or export the track as .srt. "
            "snap / snap_all / evenly_space / import_srt write through the transaction.", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("revision", RevisionProp(), true);
        s.Add("op", PropEnum("Motion operation.", {"add_zoom", "add_3d", "update_zoom", "remove", "auto_zoom", "clear_auto_zoom"}), true);
        s.Add("clipId", Prop("string", "Zoom / 3D clip id (update_zoom / remove)."));
        s.Add("atSec", PropNumber("Output position (add_zoom / add_3d).", 0.0, 43200.0));
        s.Add("durationSec", PropNumber("Clip length (add_zoom / add_3d).", 0.001, 43200.0));
        s.Add("zoom", PropNumber("Zoom factor: 1-6 for Auto-Zoom, 0.5-4 for 3D.", 0.5, 6.0));
        s.Add("focusX", PropNumber("Focus anchor x in source-normalized 0..1.", 0.0, 1.0));
        s.Add("focusY", PropNumber("Focus anchor y in source-normalized 0..1.", 0.0, 1.0));
        s.Add("easing", PropEnum("Easing curve.", {"spring", "cubic", "linear", "quad", "quint", "bezier"}));
        s.Add("holdMode", PropEnum("How the zoom behaves in its core.", {"hold", "slow_push"}));
        s.Add("pushZoom", PropNumber("slow_push multiplier reached at the core end.", 1.0, 1.5));
        s.Add("pitch", PropNumber("3D pitch degrees (-45..45).", -45.0, 45.0));
        s.Add("yaw", PropNumber("3D yaw degrees (-45..45).", -45.0, 45.0));
        s.Add("roll", PropNumber("3D roll degrees (-45..45).", -45.0, 45.0));
        s.Add("perspective", PropNumber("3D perspective strength 0..1.", 0.0, 1.0));
        s.Add("offsetX", PropNumber("3D viewport offset x (-1..1).", -1.0, 1.0));
        s.Add("offsetY", PropNumber("3D viewport offset y (-1..1).", -1.0, 1.0));
        s.Add("gapMs", PropNumber("auto_zoom: click cluster gap (default 800).", 100.0, 10000.0));
        s.Add("deadzonePx", PropNumber("auto_zoom: click debounce radius in canvas px (default 48).", 0.0, 500.0));
        s.Add("holdMs", PropNumber("auto_zoom: hold after the last click (default 1200).", 100.0, 30000.0));
        out.push_back(Def(mcp::kToolEditMotion,
            "Edits the camera-motion track (v0.9): add a manual Auto-Zoom or 3D perspective clip, retarget an "
            "existing zoom, remove a clip, regenerate automatic zooms from the recorded clicks or clear them. "
            "Writes through the transaction (revision required).", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("revision", RevisionProp(), true);
        s.Add("op", PropEnum("Privacy / visual operation.", {"add_blur", "remove_blur", "add_spotlight", "remove_spotlight",
                                                              "add_sticker", "remove_sticker"}), true);
        s.Add("clipId", Prop("string", "Clip id for the remove ops."));
        s.Add("atSec", PropNumber("Output start (add ops).", 0.0, 43200.0));
        s.Add("durationSec", PropNumber("Clip length (add ops).", 0.001, 43200.0));
        s.Add("x", PropNumber("Left edge, normalized 0..1 (source space for blur/spotlight, canvas for stickers).", 0.0, 1.0));
        s.Add("y", PropNumber("Top edge, normalized 0..1.", 0.0, 1.0));
        s.Add("w", PropNumber("Width, normalized 0..1.", 0.001, 1.0));
        s.Add("h", PropNumber("Height, normalized 0..1.", 0.001, 1.0));
        s.Add("cornerRadius", PropNumber("0 = rectangle .. 0.5 = ellipse (>= 0.5 ellipse).", 0.0, 1.0));
        s.Add("strength", PropNumber("Blur strength 0..1 (default 0.5).", 0.0, 1.0));
        s.Add("dimming", PropNumber("Spotlight dimming outside the shape 0..1 (default 0.6).", 0.0, 1.0));
        s.Add("concentration", PropNumber("Spotlight edge softness 0..1 (default 0.5).", 0.0, 1.0));
        s.Add("imagePath", Prop("string", "Sticker image (PNG/JPG/WebP/GIF); copied into the package."));
        s.Add("opacity", PropNumber("Sticker opacity 0..1 (default 1).", 0.0, 1.0));
        s.Add("enterAnimation", PropEnum("Sticker enter animation.", {"none", "fade", "pop", "slide_up", "slide_down",
                                                                      "slide_left", "slide_right", "zoom_in", "zoom_out",
                                                                      "bounce", "spin", "flip"}));
        s.Add("exitAnimation", PropEnum("Sticker exit animation.", {"none", "fade", "pop", "slide_up", "slide_down",
                                                                     "slide_left", "slide_right", "zoom_in", "zoom_out",
                                                                     "bounce", "spin", "flip"}));
        s.Add("track", PropInt("Layer index 0..3 (default 0).", 0, 3));
        out.push_back(Def(mcp::kToolEditPrivacy,
            "Edits the visual track (v0.12): add / remove privacy blur regions, spotlights and image stickers "
            "over a time range. Writes through the transaction (revision required).", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("revision", RevisionProp(), true);
        s.Add("kind", PropEnum("Procedural sound kind.", {"typing", "click", "whoosh"}), true);
        s.Add("variant", PropInt("Variant index (default 0).", 0, 3));
        s.Add("pitch", PropNumber("Pitch scale 0.5..2 (default 1).", 0.5, 2.0));
        s.Add("atSec", PropNumber("Output position of the new sound-effect clip.", 0.0, 43200.0), true);
        s.Add("gainDb", PropNumber("Clip gain in dB (default 0).", -60.0, 6.0));
        s.Add("label", Prop("string", "Optional clip label."));
        out.push_back(Def(mcp::kToolSynthSfx,
            "Renders a procedural sound effect (v0.11 sound synth: typing / click / whoosh) into a WAV inside "
            "the package and adds it as a sound-effect audio clip at atSec. Writes through the transaction.", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("atSec", PropNumber("Output time of the frame to render.", 0.0, 43200.0), true);
        s.Add("outputPath", Prop("string", "PNG path; default <profile>/assistant/snapshots/snapshot_<time>.png."));
        s.Add("maxWidth", PropInt("Downscale to at most this width (64..3840, default 1280).", 64, 3840));
        out.push_back(Def(mcp::kToolCanvasSnapshot,
            "Renders the composed frame at atSec (picture, camera, motion, scene, visual, subtitles — exactly "
            "like the export) and writes it as a PNG so the assistant can inspect the picture.", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("includeTemplates", Prop("boolean", "Include the template catalogue with its declared parameters and elements (default true)."));
        s.Add("clipId", Prop("string", "Only this clip (overlay card or main-track transition)."));
        out.push_back(Def(mcp::kToolHtmlMotionRead,
            "Read-only listing of the HTML motion track (v0.14): the template catalogue (chapter-opener, "
            "bullet-list, code-explainer, ending-follow with their declared parameters / elements) and every "
            "overlay card and main-track transition with its timing, lane, parameter overrides, element edits, "
            "camera slot and audio settings.", s.Build()));
    }
    {
        SchemaBuilder s;
        s.Add("revision", RevisionProp(), true);
        s.Add("op", PropEnum("HTML motion operation.", {"add_overlay", "add_transition", "update", "remove"}), true);
        s.Add("clipId", Prop("string", "Target clip id: overlay card or main-track transition (update / remove)."));
        s.Add("template", PropEnum("Template of a new clip (add_overlay / add_transition).",
                                   {"chapter-opener", "bullet-list", "code-explainer", "ending-follow"}));
        s.Add("atSec", PropNumber("Output start (add ops: required; update: new start of an overlay card).", 0.0, 43200.0));
        s.Add("durationSec", PropNumber("Length (add_transition: required; add_overlay: template default; update: re-time an overlay).", 0.001, 43200.0));
        s.Add("track", PropInt("Overlay lane 0..1 (add_overlay: default = lowest free lane; update: move the card).", 0, kHtmlMotionMaxOverlayTracks - 1));
        s.Add("params", Prop("object", "Template parameter overrides name -> string (Lines / Code: '\\n' between rows). \"\" or the default value removes an override."));
        s.Add("elements", Prop("array", "Element edits [{elementId (required), hidden, offsetX, offsetY, scale, rotation, color, fontWeight, imagePath}]; only the supplied fields change (color \"\" / fontWeight 0 restore the template). imagePath: PNG / JPEG / WebP / GIF up to 32 MiB, copied into <package>/html-motion."));
        s.Add("showCameraSlot", Prop("boolean", "Show / hide the embedded camera picture-in-picture slot."));
        s.Add("slotRect", Prop("object", "Camera slot rect {left, top, width, height}, canvas-normalized inside [0, 1]."));
        s.Add("slotCornerRadius", PropNumber("Camera slot corner radius 0..1 (0.5 = ellipse).", 0.0, 1.0));
        s.Add("audioMuted", Prop("boolean", "Mute / unmute the procedural beat / SFX of the clip."));
        s.Add("audioGain", PropNumber("Procedural audio gain 0..2.", 0.0, kHtmlMotionMaxAudioGain));
        s.Add("opacity", PropNumber("Overlay opacity 0..1 (overlay cards only).", 0.0, 1.0));
        s.Add("fadeInSec", PropNumber("Overlay fade-in length 0..5 s (overlay cards only; add_overlay default 0.3 s).", 0.0, 5.0));
        s.Add("fadeOutSec", PropNumber("Overlay fade-out length 0..5 s (overlay cards only; add_overlay default 0.3 s).", 0.0, 5.0));
        s.Add("label", Prop("string", "Clip label."));
        out.push_back(Def(mcp::kToolEditHtmlMotion,
            "Edits the HTML motion track (v0.14): add an overlay card on a lane, insert a full-screen chapter "
            "transition on the main track (later clips shift), update the timing / lane / parameters / element "
            "edits / camera slot / audio of a clip, or remove it. Every element imagePath is copied into "
            "the package (<package>/html-motion) and reported in structuredContent.images "
            "[{elementId, imagePath, copied}] (imagePath / imageCopied keep the last copied one). "
            "Writes through the transaction (revision required).", s.Build()));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Subtitle cue <-> JSON
// ---------------------------------------------------------------------------

bool ParseCueJson(const JsonValue& j, const EditTimeline& tl, SubtitleCue& cue, std::string& error) {
    if (!j.IsObject()) { error = "cue must be an object"; return false; }
    McpArgs args{j};
    int64_t start = 0, end = 0;
    args.GetSec("startSec", start, true);
    args.GetSec("endSec", end, true);
    args.GetString("id", cue.id, false);
    args.GetString("primary", cue.primaryText, false);
    args.GetString("secondary", cue.secondaryText, false);
    args.GetBool("locked", cue.locked, false);
    int64_t srtIndex = cue.srtIndex;
    args.GetInt("srtIndex", srtIndex, false, 0, 1000000);
    cue.srtIndex = static_cast<int>(srtIndex);
    if (args.Failed()) { error = args.error; return false; }
    if (end <= start) { error = "cue endSec must be greater than startSec"; return false; }
    if (start < 0 || end > tl.Duration100ns()) {
        error = "cue [" + std::to_string(SecOf(start)) + " s, " + std::to_string(SecOf(end)) + " s) leaves the timeline (0.." +
                std::to_string(SecOf(tl.Duration100ns())) + " s)";
        return false;
    }
    cue.start100ns = start;
    cue.end100ns = end;
    return true;
}

JsonValue CueJson(const SubtitleCue& c, bool includeWords) {
    JsonValue j = JsonValue::MakeObject();
    j["id"] = JStr(c.id);
    j["startSec"] = JNum(SecOf(c.start100ns));
    j["endSec"] = JNum(SecOf(c.end100ns));
    j["primary"] = JStr(c.primaryText);
    j["secondary"] = JStr(c.secondaryText);
    j["locked"] = JBool(c.locked);
    j["srtIndex"] = JInt(c.srtIndex);
    if (includeWords) {
        JsonValue words = JsonValue::MakeArray();
        for (const SubtitleWordTiming& w : c.words) {
            JsonValue wj = JsonValue::MakeObject();
            wj["text"] = JStr(w.text);
            wj["startSec"] = JNum(SecOf(w.start100ns));
            wj["endSec"] = JNum(SecOf(w.end100ns));
            words.Push(std::move(wj));
        }
        j["words"] = std::move(words);
    }
    return j;
}

JsonValue CuesJson(const SubtitleTrack& track, bool includeWords, const char* onlyId = nullptr) {
    JsonValue arr = JsonValue::MakeArray();
    for (const SubtitleCue& c : track.cues) {
        if (onlyId && c.id != onlyId) continue;
        arr.Push(CueJson(c, includeWords));
    }
    return arr;
}

JsonValue StyleJson(const SubtitleStyle& st) {
    JsonValue j = JsonValue::MakeObject();
    j["fontSizeScale"] = JNum(st.fontSizeScale);
    j["bottomMarginRatio"] = JNum(st.bottomMarginRatio);
    j["primaryColorHex"] = JStr(st.primaryColorHex);
    j["secondaryColorHex"] = JStr(st.secondaryColorHex);
    j["backdropColorHex"] = JStr(st.backdropColorHex);
    j["backdropOpacity"] = JNum(st.backdropOpacity);
    j["fontFamily"] = JStr(st.fontFamily);
    j["bold"] = JBool(st.bold);
    j["bilingualMode"] = JStr(ToString(st.bilingualMode));
    j["showPrimary"] = JBool(st.showPrimary);
    j["showSecondary"] = JBool(st.showSecondary);
    j["animation"] = JStr(ToString(st.animation));
    j["holdToNext"] = JBool(st.holdToNext);
    return j;
}

JsonValue PausesJson(const AcousticPauseReport& rep) {
    JsonValue arr = JsonValue::MakeArray();
    for (const DetectedPause& p : rep.pauses) {
        JsonValue j = JsonValue::MakeObject();
        j["id"] = JStr(p.id);
        j["startSec"] = JNum(SecOf(p.start100ns));
        j["endSec"] = JNum(SecOf(p.end100ns));
        j["durationSec"] = JNum(SecOf(p.duration100ns));
        j["trimStartSec"] = JNum(SecOf(p.trimStart100ns));
        j["trimEndSec"] = JNum(SecOf(p.trimEnd100ns));
        j["reducibleSec"] = JNum(SecOf(p.reducibleDuration100ns));
        j["avgDbfs"] = JNum(p.avgDbfs);
        j["sourceId"] = JStr(p.sourceId);
        j["clipId"] = JStr(p.clipId);
        arr.Push(std::move(j));
    }
    return arr;
}

AudioExtractTrackScope ParseScope(const std::string& s) {
    if (s == "mic") return AudioExtractTrackScope::MicrophoneOnly;
    if (s == "system") return AudioExtractTrackScope::SystemAudioOnly;
    if (s == "mixed") return AudioExtractTrackScope::MixedTimeline;
    return AudioExtractTrackScope::AutoPreferMic;
}

std::string BasenameUtf8(const std::string& pathUtf8) {
    const std::filesystem::path p = PathFromUtf8(pathUtf8);
    return p.empty() ? std::string() : PathToUtf8(p.filename());
}

// ---------------------------------------------------------------------------
// HTML motion (v0.14) <-> JSON: template catalogue, clip data and clips as
// reported by html_motion_read / get_project_summary. Field names match the
// edit_html_motion arguments (elementId / rotation / imagePath ...) so a read
// result can be fed back into a write.
// ---------------------------------------------------------------------------

JsonValue HtmlMotionTemplatesJson() {
    JsonValue arr = JsonValue::MakeArray();
    for (const HtmlMotionTemplateInfo& t : HtmlMotionTemplates()) {
        JsonValue j = JsonValue::MakeObject();
        j["id"] = JStr(ToString(t.id));
        j["name"] = JStr(t.name);
        j["description"] = JStr(t.description);
        j["defaultDurationSec"] = JNum(t.defaultDurationSec);
        j["maxDurationSec"] = JNum(t.maxDurationSec);
        j["opaqueBackground"] = JBool(t.opaqueBackground);
        j["hasAudio"] = JBool(t.hasAudio);
        j["hasImageSlot"] = JBool(t.hasImageSlot);
        j["hasCameraSlot"] = JBool(t.hasCameraSlot);
        j["maxLines"] = JInt(static_cast<int64_t>(t.maxLines));
        JsonValue params = JsonValue::MakeArray();
        for (const MotionParamDecl& p : t.params) {
            JsonValue pj = JsonValue::MakeObject();
            pj["name"] = JStr(p.name);
            pj["type"] = JStr(ToString(p.type));
            pj["default"] = JStr(p.defaultValue);
            pj["label"] = JStr(p.label);
            if (p.maxLines > 0) pj["maxLines"] = JInt(static_cast<int64_t>(p.maxLines));
            params.Push(std::move(pj));
        }
        j["params"] = std::move(params);
        JsonValue elements = JsonValue::MakeArray();
        for (const MotionElementDecl& e : t.elements) {
            JsonValue ej = JsonValue::MakeObject();
            ej["id"] = JStr(e.id);
            ej["type"] = JStr(ToString(e.type));
            ej["label"] = JStr(e.label);
            elements.Push(std::move(ej));
        }
        j["elements"] = std::move(elements);
        arr.Push(std::move(j));
    }
    return arr;
}

void FillHtmlMotionDataJson(JsonValue& j, const HtmlMotionClipData& d) {
    j["template"] = JStr(d.templateId);
    j["templateName"] = JStr(HtmlMotionTemplateDisplayName(d.templateId));
    JsonValue params = JsonValue::MakeObject();
    for (const auto& [k, v] : d.params) params[k] = JStr(v);
    j["params"] = std::move(params);
    JsonValue edits = JsonValue::MakeArray();
    for (const MotionElementEdit& e : d.edits) {
        JsonValue ej = JsonValue::MakeObject();
        ej["elementId"] = JStr(e.elementId);
        ej["hidden"] = JBool(e.hidden);
        ej["offsetX"] = JNum(e.offsetX);
        ej["offsetY"] = JNum(e.offsetY);
        ej["scale"] = JNum(e.scale);
        ej["rotation"] = JNum(e.rotationDeg);
        ej["color"] = JStr(e.color);
        ej["fontWeight"] = JInt(e.fontWeight);
        ej["imagePath"] = JStr(e.imagePath);
        edits.Push(std::move(ej));
    }
    j["edits"] = std::move(edits);
    JsonValue slot = JsonValue::MakeObject();
    slot["show"] = JBool(d.showCameraSlot);
    JsonValue rect = JsonValue::MakeObject();
    rect["left"] = JNum(d.cameraSlotRect.left);
    rect["top"] = JNum(d.cameraSlotRect.top);
    rect["width"] = JNum(d.cameraSlotRect.width);
    rect["height"] = JNum(d.cameraSlotRect.height);
    slot["rect"] = std::move(rect);
    slot["cornerRadius"] = JNum(d.slotCornerRadius);
    j["cameraSlot"] = std::move(slot);
    JsonValue audio = JsonValue::MakeObject();
    audio["muted"] = JBool(d.audioMuted);
    audio["gain"] = JNum(d.audioGain);
    j["audio"] = std::move(audio);
}

JsonValue HtmlMotionOverlayJson(const HtmlMotionClip& c) {
    JsonValue j = JsonValue::MakeObject();
    j["id"] = JStr(c.id);
    j["kind"] = JStr("overlay");
    j["startSec"] = JNum(SecOf(c.start100ns));
    j["endSec"] = JNum(SecOf(c.End100ns()));
    j["durationSec"] = JNum(SecOf(c.duration100ns));
    j["track"] = JInt(c.track);
    j["opacity"] = JNum(c.opacity);
    j["fadeInSec"] = JNum(SecOf(c.fadeIn100ns));
    j["fadeOutSec"] = JNum(SecOf(c.fadeOut100ns));
    j["label"] = JStr(c.label);
    FillHtmlMotionDataJson(j, c.data);
    return j;
}

JsonValue HtmlMotionTransitionJson(const EditClip& c) {
    JsonValue j = JsonValue::MakeObject();
    j["id"] = JStr(c.id);
    j["kind"] = JStr("transition");
    j["startSec"] = JNum(SecOf(c.timelineStart100ns));
    j["endSec"] = JNum(SecOf(c.TimelineEnd100ns()));
    j["durationSec"] = JNum(SecOf(c.duration100ns));
    j["label"] = JStr(c.label);
    FillHtmlMotionDataJson(j, c.htmlMotion);
    return j;
}

JsonValue HtmlMotionCountsJson(const EditTimeline& tl) {
    JsonValue j = JsonValue::MakeObject();
    j["overlays"] = JInt(static_cast<int64_t>(tl.htmlMotion.overlays.size()));
    j["transitions"] = JInt(static_cast<int64_t>(HtmlMotionTransitionCount(tl)));
    j["templates"] = JInt(static_cast<int64_t>(HtmlMotionTemplateCount()));
    return j;
}

} // namespace

// ---------------------------------------------------------------------------
// Public helpers
// ---------------------------------------------------------------------------

namespace mcp {

bool IsMcpReadTool(const std::string& name) noexcept {
    return IsMcpReadToolName(name);
}

} // namespace mcp

ErrorInfo StageWrite(McpToolContext& ctx, EditTimeline next, const std::string& toolName) {
    if (ctx.hasStaged) {
        return ErrorInfo::Make(ErrorCode::InvalidState, toolName + " tried to stage two writes in one call");
    }
    ctx.staged = std::move(next);
    ctx.staged.derivedFromLegacyProject = false;
    ctx.hasStaged = true;
    return ErrorInfo::Success();
}

McpToolResult CheckWriteRevision(const JsonValue& args, const McpToolContext& ctx) {
    McpArgs a{args};
    uint64_t revision = 0;
    if (!a.GetRevision(revision)) return ArgError(a);
    if (revision != ctx.revision) {
        JsonValue data = JsonValue::MakeObject();
        data["expectedRevision"] = JInt(static_cast<int64_t>(ctx.revision));
        data["gotRevision"] = JInt(static_cast<int64_t>(revision));
        return McpToolResult::Fail(mcp::kErrRevisionConflict,
            "revision " + std::to_string(revision) + " is stale (current " + std::to_string(ctx.revision) +
            "); re-read with get_project_summary and retry. Nothing was changed.", std::move(data));
    }
    return McpToolResult::Ok("ok");
}

std::string FormatSecondsMcp(int64_t t100ns) {
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%.3f", SecOf(t100ns));
    return buf;
}

std::string McpSummarizeArguments(const JsonValue& args, size_t maxLength) {
    if (!args.IsObject() || args.objectVal.empty()) return "{}";
    std::string out = SerializeJson(args, 0);
    if (out.size() > maxLength) out = out.substr(0, maxLength - 3) + "...";
    return out;
}

// ---------------------------------------------------------------------------
// Tools
// ---------------------------------------------------------------------------

namespace {

McpToolResult ToolGetProjectSummary(const JsonValue& args, McpToolContext& ctx) {
    McpArgs a{args};
    bool includeSources = true, includeClips = true, includeMarkers = true;
    a.GetBool("includeSources", includeSources, false);
    a.GetBool("includeClips", includeClips, false);
    a.GetBool("includeMarkers", includeMarkers, false);
    if (a.Failed()) return ArgError(a);
    const EditTimeline& tl = ctx.timeline;
    JsonValue s = JsonValue::MakeObject();
    s["revision"] = JInt(static_cast<int64_t>(ctx.revision));
    s["schemaVersion"] = JInt(tl.schemaVersion);
    s["packageDir"] = JStr(ctx.packageDirUtf8);
    s["durationSec"] = JNum(SecOf(tl.Duration100ns()));
    s["clipCount"] = JInt(static_cast<int64_t>(tl.clips.size()));
    s["sourceCount"] = JInt(static_cast<int64_t>(tl.sources.size()));
    s["markerCount"] = JInt(static_cast<int64_t>(tl.markers.size()));
    s["hasEditTimelineFile"] = JBool(HasEditTimelineFile(ctx.packageDirUtf8));
    if (includeClips) s["clips"] = ClipsJson(tl);
    if (includeSources) {
        JsonValue sources = JsonValue::MakeArray();
        for (const EditMediaSource& src : tl.sources) {
            JsonValue j = JsonValue::MakeObject();
            j["id"] = JStr(src.id);
            j["kind"] = JStr(ToString(src.kind));
            j["displayName"] = JStr(src.displayName);
            j["path"] = JStr(src.path);
            j["width"] = JInt(src.width);
            j["height"] = JInt(src.height);
            j["fps"] = JNum(src.fps);
            j["durationSec"] = JNum(SecOf(src.duration100ns));
            j["hasAudio"] = JBool(src.hasAudio);
            sources.Push(std::move(j));
        }
        s["sources"] = std::move(sources);
    }
    if (includeMarkers) {
        JsonValue markers = JsonValue::MakeArray();
        for (const EditMarker& m : tl.markers) {
            JsonValue j = JsonValue::MakeObject();
            j["id"] = JStr(m.id);
            j["timeSec"] = JNum(SecOf(m.timeline100ns));
            j["label"] = JStr(m.label);
            j["color"] = JStr(m.color);
            markers.Push(std::move(j));
        }
        s["markers"] = std::move(markers);
    }
    JsonValue motion = JsonValue::MakeObject();
    size_t automatic = 0;
    for (const ZoomClip& z : tl.motion.zooms) if (z.automatic) ++automatic;
    motion["zooms"] = JInt(static_cast<int64_t>(tl.motion.zooms.size()));
    motion["automaticZooms"] = JInt(static_cast<int64_t>(automatic));
    motion["clips3d"] = JInt(static_cast<int64_t>(tl.motion.clips3d.size()));
    motion["opening"] = JStr(ToString(tl.motion.opening.preset));
    s["motion"] = std::move(motion);
    JsonValue visual = JsonValue::MakeObject();
    visual["blurRegions"] = JInt(static_cast<int64_t>(tl.visual.blurRegions.size()));
    visual["spotlights"] = JInt(static_cast<int64_t>(tl.visual.spotlights.size()));
    visual["overlays"] = JInt(static_cast<int64_t>(tl.visual.overlays.size()));
    visual["stickers"] = JInt(static_cast<int64_t>(tl.visual.stickers.size()));
    s["visual"] = std::move(visual);
    JsonValue audio = JsonValue::MakeObject();
    audio["clips"] = JInt(static_cast<int64_t>(tl.audio.clips.size()));
    audio["synthEnabled"] = JBool(!IsSoundSynthIdentity(tl.audio.synth));
    s["audio"] = std::move(audio);
    JsonValue subs = JsonValue::MakeObject();
    subs["enabled"] = JBool(tl.subtitles.enabled);
    subs["cues"] = JInt(static_cast<int64_t>(tl.subtitles.cues.size()));
    subs["primaryLanguage"] = JStr(tl.subtitles.primaryLanguage);
    subs["secondaryLanguage"] = JStr(tl.subtitles.secondaryLanguage);
    s["subtitles"] = std::move(subs);
    JsonValue speech = JsonValue::MakeObject();
    speech["configured"] = JBool(ctx.speechConfigured);
    speech["channel"] = JStr(ToString(ctx.speech.channel));
    speech["languageTag"] = JStr(ctx.speech.languageTag);
    speech["hint"] = JStr(ctx.speechStatusHint);
    s["speech"] = std::move(speech);
    JsonValue services = JsonValue::MakeObject();
    services["canvasSnapshot"] = JBool(static_cast<bool>(ctx.renderSnapshot));
    services["packageAvailable"] = JBool(!ctx.packageDirUtf8.empty());
    s["services"] = std::move(services);
    s["htmlMotion"] = HtmlMotionCountsJson(tl);
    std::string text = "Project: " + std::to_string(tl.clips.size()) + " clips, " + std::to_string(tl.sources.size()) +
                       " sources, duration " + FormatSecondsMcp(tl.Duration100ns()) + " s, revision " +
                       std::to_string(ctx.revision) + (ctx.speechConfigured ? ", speech configured" : ", speech not configured");
    return McpToolResult::Ok(std::move(text), std::move(s));
}

McpToolResult ToolGetMainTrack(const JsonValue& args, McpToolContext& ctx) {
    McpArgs a{args};
    int64_t at = -1;
    {
        double sec = 0.0;
        if (a.GetDouble("atSec", sec, false, 0.0, 43200.0)) {
            const JsonValue* v = a.Find("atSec");
            if (v && !v->IsNull()) {
                if (!SecTo100nsChecked(sec, at)) return McpToolResult::Fail(mcp::kErrOutOfRange, "atSec is out of range");
            }
        }
    }
    if (a.Failed()) return ArgError(a);
    const EditTimeline& tl = ctx.timeline;
    JsonValue s = JsonValue::MakeObject();
    s["revision"] = JInt(static_cast<int64_t>(ctx.revision));
    s["durationSec"] = JNum(SecOf(tl.Duration100ns()));
    JsonValue clips = JsonValue::MakeArray();
    int index = 0;
    for (const EditClip& c : tl.clips) {
        JsonValue j = JsonValue::MakeObject();
        j["index"] = JInt(index++);
        j["id"] = JStr(c.id);
        j["kind"] = JStr(ToString(c.kind));
        j["sourceId"] = JStr(c.sourceId);
        j["startSec"] = JNum(SecOf(c.timelineStart100ns));
        j["endSec"] = JNum(SecOf(c.TimelineEnd100ns()));
        j["durationSec"] = JNum(SecOf(c.duration100ns));
        j["sourceInSec"] = JNum(SecOf(c.sourceIn100ns));
        j["sourceOutSec"] = JNum(SecOf(c.sourceOut100ns));
        j["speed"] = JNum(c.speed);
        j["label"] = JStr(c.label);
        clips.Push(std::move(j));
    }
    s["clips"] = std::move(clips);
    JsonValue markers = JsonValue::MakeArray();
    for (const EditMarker& m : tl.markers) {
        JsonValue j = JsonValue::MakeObject();
        j["id"] = JStr(m.id);
        j["timeSec"] = JNum(SecOf(m.timeline100ns));
        j["label"] = JStr(m.label);
        markers.Push(std::move(j));
    }
    s["markers"] = std::move(markers);
    if (at >= 0) {
        if (at > tl.Duration100ns()) return McpToolResult::Fail(mcp::kErrOutOfRange, "atSec is beyond the timeline end");
        const EditSourceTimeRef ref = MapOutputTimeToSource(tl, at);
        JsonValue pos = JsonValue::MakeObject();
        pos["atSec"] = JNum(SecOf(at));
        pos["clipIndex"] = JInt(ref.clipIndex);
        pos["clipId"] = JStr(ref.clip ? ref.clip->id : std::string());
        pos["sourceId"] = JStr(ref.source ? ref.source->id : std::string());
        pos["sourceSec"] = JNum(SecOf(ref.source100ns));
        pos["frozen"] = JBool(ref.frozen);
        s["position"] = std::move(pos);
    }
    std::string text = "Main track: " + std::to_string(tl.clips.size()) + " clips, " + std::to_string(tl.markers.size()) +
                       " markers, duration " + FormatSecondsMcp(tl.Duration100ns()) + " s";
    return McpToolResult::Ok(std::move(text), std::move(s));
}

McpToolResult ToolTimelineCut(const JsonValue& args, McpToolContext& ctx) {
    McpToolResult rev = CheckWriteRevision(args, ctx);
    if (!rev.ok) return rev;
    McpArgs a{args};
    std::string op;
    a.GetString("op", op, true);
    std::string clipId, secondId, label, markerId, color;
    int64_t at = 0, start = 0, end = 0, dur = 0, srcIn = 0, srcOut = -1;
    double speed = 1.0;
    bool hasAt = false, hasStart = false, hasEnd = false, hasDur = false;
    a.GetString("clipId", clipId, false);
    a.GetString("secondClipId", secondId, false);
    a.GetString("label", label, false);
    a.GetString("markerId", markerId, false);
    a.GetString("color", color, false);
    std::string side = "before";
    a.GetString("side", side, false);
    if (a.Failed()) return ArgError(a);
    const EditTimeline& tl = ctx.timeline;

    auto readPos = [&](const char* key, int64_t& out, bool& has) {
        const JsonValue* v = a.Find(key);
        if (v && !v->IsNull()) { has = true; return a.GetTimelinePos(key, tl, out, true); }
        return true;
    };
    // Reads a required position: a missing argument is INVALID_PARAMS with
    // the tool's wording; a present but invalid one (beyond the timeline
    // end, wrong type) keeps McpArgs' precise explanation instead of being
    // masked by the generic "requires" message.
    auto needAt = [&](const char* opName) {
        if (!readPos("atSec", at, hasAt) || !hasAt)
        {
            return a.Failed() ? ArgError(a) : McpToolResult::Fail(mcp::kErrInvalidParams, std::string(opName) + " requires `atSec`");
        }
        return McpToolResult::Ok("");
    };
    EditTrimSide trimSide = EditTrimSide::Before;
    Result<EditTimeline> r = Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "no op");
    std::vector<std::string> affected;

    if (op == "split") {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "split requires `clipId`");
        if (McpToolResult need = needAt("split"); !need.ok) return need;
        r = SplitClip(tl, clipId, at);
    } else if (op == "trim") {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "trim requires `clipId`");
        if (McpToolResult need = needAt("trim"); !need.ok) return need;
        if (!ParseEditTrimSide(side, trimSide)) return McpToolResult::Fail(mcp::kErrInvalidParams, "side must be before|after");
        r = RippleTrimClip(tl, clipId, trimSide, at);
    } else if (op == "delete_clip") {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "delete_clip requires `clipId`");
        r = RippleDeleteClip(tl, clipId);
        affected.push_back(clipId);
    } else if (op == "delete_range") {
        if (!readPos("startSec", start, hasStart) || !hasStart || !readPos("endSec", end, hasEnd) || !hasEnd) {
            return a.Failed() ? ArgError(a) : McpToolResult::Fail(mcp::kErrInvalidParams, "delete_range requires `startSec` and `endSec`");
        }
        if (a.Failed()) return ArgError(a);
        if (end <= start) return McpToolResult::Fail(mcp::kErrOutOfRange, "endSec must be greater than startSec");
        r = RippleDeleteRange(tl, start, end);
    } else if (op == "merge") {
        if (clipId.empty() || secondId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "merge requires `clipId` and `secondClipId`");
        r = MergeClips(tl, clipId, secondId);
    } else if (op == "merge_all") {
        size_t merged = 0;
        r = MergeAllAdjacentClips(tl, &merged);
    } else if (op == "insert_black") {
        if (McpToolResult need = needAt("insert_black"); !need.ok) return need;
        const JsonValue* dv = a.Find("durationSec");
        if (!dv) return McpToolResult::Fail(mcp::kErrInvalidParams, "insert_black requires `durationSec`");
        double dsec = 0.0;
        if (!a.GetDouble("durationSec", dsec, true, 0.001, 43200.0)) return ArgError(a);
        if (!SecTo100nsChecked(dsec, dur)) return McpToolResult::Fail(mcp::kErrOutOfRange, "durationSec is out of range");
        r = InsertBlack(tl, at, dur);
    } else if (op == "insert_freeze") {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "insert_freeze requires `clipId`");
        if (McpToolResult need = needAt("insert_freeze"); !need.ok) return need;
        double dsec = 0.0;
        if (!a.GetDouble("durationSec", dsec, true, 0.001, 43200.0)) return ArgError(a);
        if (!SecTo100nsChecked(dsec, dur)) return McpToolResult::Fail(mcp::kErrOutOfRange, "durationSec is out of range");
        r = InsertFreezeFrame(tl, clipId, at, dur);
    } else if (op == "insert_source") {
        std::string sourceId;
        a.GetString("sourceId", sourceId, false);
        if (sourceId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "insert_source requires `sourceId`");
        int64_t atIns = -1;
        const JsonValue* av = a.Find("atSec");
        if (av && !av->IsNull()) {
            if (!readPos("atSec", atIns, hasAt)) return ArgError(a);
        }
        double sIn = 0.0, sOut = -1.0, sp = 1.0;
        if (!a.GetDouble("sourceInSec", sIn, false, 0.0, 43200.0)) return ArgError(a);
        if (!a.GetDouble("sourceOutSec", sOut, false, -1.0, 43200.0)) return ArgError(a);
        if (!a.GetDouble("speed", sp, false, kEditMinClipSpeed, kEditMaxClipSpeed)) return ArgError(a);
        if (!SecTo100nsChecked(sIn, srcIn)) return McpToolResult::Fail(mcp::kErrOutOfRange, "sourceInSec is out of range");
        if (sOut >= 0 && !SecTo100nsChecked(sOut, srcOut)) return McpToolResult::Fail(mcp::kErrOutOfRange, "sourceOutSec is out of range");
        speed = sp;
        if (a.Failed()) return ArgError(a);
        r = InsertClipFromSource(tl, sourceId, atIns, srcIn, srcOut, speed, label);
    } else if (op == "set_speed") {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "set_speed requires `clipId`");
        double sp = 0.0;
        if (!a.GetDouble("speed", sp, true, kEditMinClipSpeed, kEditMaxClipSpeed)) return ArgError(a);
        r = SetClipSpeed(tl, clipId, sp);
    } else if (op == "label") {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "label requires `clipId`");
        if (!a.GetString("label", label, true)) return ArgError(a);
        r = SetClipLabel(tl, clipId, label);
    } else if (op == "add_marker") {
        if (McpToolResult need = needAt("add_marker"); !need.ok) return need;
        r = AddMarker(tl, at, label, color);
    } else if (op == "remove_marker") {
        if (markerId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "remove_marker requires `markerId`");
        r = RemoveMarker(tl, markerId);
    } else {
        return McpToolResult::Fail(mcp::kErrInvalidParams, "unknown timeline_cut op '" + op + "'");
    }
    if (!r.Ok()) return FailOf(r.error);
    ErrorInfo staged = StageWrite(ctx, std::move(r.value), mcp::kToolTimelineCut);
    if (!staged.Ok()) return McpToolResult::Fail(mcp::kErrInternal, staged.message);
    return OpResult(op, ctx.staged, std::move(affected));
}

McpToolResult ToolImportMedia(const JsonValue& args, McpToolContext& ctx) {
    McpToolResult rev = CheckWriteRevision(args, ctx);
    if (!rev.ok) return rev;
    McpArgs a{args};
    std::string path, modeStr = "copy", displayName;
    int64_t at = -1;
    if (!a.GetString("path", path, true)) return ArgError(a);
    a.GetString("mode", modeStr, false);
    a.GetString("displayName", displayName, false);
    const JsonValue* av = a.Find("atSec");
    if (av && !av->IsNull()) {
        double sec = 0.0;
        if (!a.GetDouble("atSec", sec, true, -1.0, 43200.0)) return ArgError(a);
        if (sec >= 0) {
            if (!SecTo100nsChecked(sec, at)) return McpToolResult::Fail(mcp::kErrOutOfRange, "atSec is out of range");
            if (at > ctx.timeline.Duration100ns()) {
                return McpToolResult::Fail(mcp::kErrOutOfRange, "atSec is beyond the timeline end (" +
                    FormatSecondsMcp(ctx.timeline.Duration100ns()) + " s); use -1 to append");
            }
        }
    }
    if (a.Failed()) return ArgError(a);
    ImportMediaMode mode = ImportMediaMode::Copy;
    if (!ParseImportMediaMode(modeStr, mode)) return McpToolResult::Fail(mcp::kErrInvalidParams, "mode must be copy|reference");
    if (ctx.packageDirUtf8.empty()) return McpToolResult::Fail(mcp::kErrUnsupported, "no package is open");
    std::error_code ec;
    if (!std::filesystem::exists(PathFromUtf8(path), ec)) {
        return McpToolResult::Fail(mcp::kErrNotFound, "media path does not exist: " + path);
    }
    ImportMediaRequest req{};
    req.packageDirUtf8 = ctx.packageDirUtf8;
    req.mediaPathUtf8 = path;
    req.mode = mode;
    req.atTimeline100ns = at;
    req.displayName = displayName;
    Result<ImportMediaOutcome> r = ImportMedia(ctx.timeline, req, ctx.cancelFlag);
    if (!r.Ok()) return FailOf(r.error);
    std::string sourceId = r.value.sourceId;
    std::string clipId = r.value.clipId;
    std::string stored = r.value.storedPathUtf8;
    bool copied = r.value.copied;
    // Only a copy this call made is owned by the transaction: if the host
    // rejects the staged write, ExecuteMcpToolCall removes it again so the
    // package keeps no orphan media file.
    if (r.value.createdNew)
    {
        const std::filesystem::path p = PathFromUtf8(stored);
        const std::string absolute = p.is_absolute() ? PathToUtf8(p.lexically_normal())
                                                     : PathToUtf8((PathFromUtf8(ctx.packageDirUtf8) / p).lexically_normal());
        ctx.ownedPackageFilesUtf8.push_back(absolute);
    }
    ErrorInfo staged = StageWrite(ctx, std::move(r.value.timeline), mcp::kToolImportMedia);
    if (!staged.Ok()) return McpToolResult::Fail(mcp::kErrInternal, staged.message);
    JsonValue s = JsonValue::MakeObject();
    s["op"] = JStr("import_media");
    s["sourceId"] = JStr(sourceId);
    s["clipId"] = JStr(clipId);
    s["storedPath"] = JStr(stored);
    s["copied"] = JBool(copied);
    s["atSec"] = JNum(SecOf(at < 0 ? ctx.staged.Duration100ns() : at));
    s["durationSec"] = JNum(SecOf(ctx.staged.Duration100ns()));
    s["clips"] = ClipsJson(ctx.staged);
    std::string text = "imported '" + BasenameUtf8(path) + "' as clip " + clipId + " (source " + sourceId + ", " +
                       (copied ? "copied into the package" : "referenced in place") + "); duration now " +
                       FormatSecondsMcp(ctx.staged.Duration100ns()) + " s";
    return McpToolResult::Ok(std::move(text), std::move(s));
}

// Shared pause analysis for analyze_speech / subtitle_align.
Result<AcousticPauseReport> RunPauseAnalysis(const JsonValue& args, McpToolContext& ctx, McpArgs& a,
                                             AcousticPauseConfig& config) {
    std::string scope = "auto";
    a.GetString("scope", scope, false);
    int64_t minPause = 0;
    if (!a.GetMs("minPauseMs", minPause, false, 150.0, 10000.0)) return Result<AcousticPauseReport>::Failure(ErrorCode::InvalidArgument, a.error);
    if (const JsonValue* v = a.Find("minPauseMs"); v && !v->IsNull()) config.minPauseDurationMs = static_cast<uint32_t>(minPause / 10'000);
    if (ctx.packageDirUtf8.empty()) {
        return Result<AcousticPauseReport>::Failure(ErrorCode::InvalidState, "no package is open; audio analysis needs the project media");
    }
    return AnalyzeTimelineAcousticPauses(ctx.packageDirUtf8, ctx.timeline, ParseScope(scope), config, nullptr, ctx.cancelFlag);
}

McpToolResult ToolAnalyzeSpeech(const JsonValue& args, McpToolContext& ctx) {
    McpArgs a{args};
    bool transcribe = true, apply = false;
    if (!a.GetBool("transcribe", transcribe, false)) return ArgError(a);
    if (!a.GetBool("applyTranscription", apply, false)) return ArgError(a);
    if (apply) {
        McpToolResult rev = CheckWriteRevision(args, ctx);
        if (!rev.ok) return rev;
    }
    AcousticPauseConfig config{};
    Result<AcousticPauseReport> rep = RunPauseAnalysis(args, ctx, a, config);
    if (a.Failed()) return ArgError(a);
    JsonValue s = JsonValue::MakeObject();
    std::string status = "ok";
    if (rep.Ok()) {
        s["pauses"] = PausesJson(rep.value);
        s["pauseCount"] = JInt(static_cast<int64_t>(rep.value.pauses.size()));
        s["totalPauseSec"] = JNum(SecOf(rep.value.totalPauseDuration100ns));
        s["reducibleSec"] = JNum(SecOf(rep.value.totalReducibleDuration100ns));
        s["effectiveThresholdDbfs"] = JNum(rep.value.effectiveThresholdDbfs);
        s["noiseFloorDbfs"] = JNum(rep.value.noiseFloorDbfs);
    } else {
        status = "pauses_unavailable";
        s["pauses"] = JsonValue::MakeArray();
        s["pauseCount"] = JInt(0);
        s["pauseError"] = JStr(rep.error.message);
        if (rep.error.code == ErrorCode::Cancelled) return McpToolResult::Fail(mcp::kErrCancelled, rep.error.message);
    }
    JsonValue tr = JsonValue::MakeObject();
    std::string trStatus = "skipped";
    if (!transcribe) {
        trStatus = "skipped";
    } else if (!ctx.speechConfigured) {
        trStatus = "not_configured";
        tr["hint"] = JStr(ctx.speechStatusHint.empty() ? "configure speech recognition in the editor (字幕校对 → 语音识别) first" : ctx.speechStatusHint);
    } else {
        SpeechTranscribeResult res = TranscribeTimelineToSubtitles(ctx.packageDirUtf8, ctx.timeline, ctx.speech, nullptr, nullptr, ctx.cancelFlag);
        if (res.success) {
            trStatus = apply ? "applied" : "ok";
            tr["cueCount"] = JInt(static_cast<int64_t>(res.cues.size()));
            tr["removedFillerCount"] = JInt(static_cast<int64_t>(res.removedFillerCount));
            tr["channelUsed"] = JStr(ToString(res.channelUsed));
            JsonValue cues = JsonValue::MakeArray();
            for (const SubtitleCue& c : res.cues) cues.Push(CueJson(c, false));
            tr["cues"] = std::move(cues);
            JsonValue warns = JsonValue::MakeArray();
            for (const std::string& w : res.warnings) warns.Push(JStr(w));
            tr["warnings"] = std::move(warns);
            if (apply) {
                Result<EditTimeline> r = ReplaceTimelineSubtitleCues(ctx.timeline, res.cues);
                if (!r.Ok()) return FailOf(r.error);
                ErrorInfo staged = StageWrite(ctx, std::move(r.value), mcp::kToolAnalyzeSpeech);
                if (!staged.Ok()) return McpToolResult::Fail(mcp::kErrInternal, staged.message);
                status = "ok_transcription_applied";
            } else {
                status = "ok_transcription_preview";
            }
        } else {
            trStatus = res.missingLanguagePack ? "language_pack_missing" : "failed";
            tr["error"] = JStr(res.error.message);
            tr["settingsUri"] = JStr(res.settingsUri);
            status = "ok_transcription_unavailable";
        }
    }
    tr["status"] = JStr(trStatus);
    s["transcription"] = std::move(tr);
    s["status"] = JStr(status);
    std::string text = "speech analysis: " + status + ", pauses " + std::string(rep.Ok() ? std::to_string(rep.value.pauses.size()) : std::string("unavailable")) +
                       ", transcription " + trStatus;
    return McpToolResult::Ok(std::move(text), std::move(s));
}

McpToolResult ToolSubtitleRead(const JsonValue& args, McpToolContext& ctx) {
    McpArgs a{args};
    bool words = false;
    std::string only;
    if (!a.GetBool("includeWords", words, false)) return ArgError(a);
    a.GetString("cueId", only, false);
    if (a.Failed()) return ArgError(a);
    const SubtitleTrack& t = ctx.timeline.subtitles;
    JsonValue s = JsonValue::MakeObject();
    s["enabled"] = JBool(t.enabled);
    s["cueCount"] = JInt(static_cast<int64_t>(t.cues.size()));
    s["primaryLanguage"] = JStr(t.primaryLanguage);
    s["secondaryLanguage"] = JStr(t.secondaryLanguage);
    s["style"] = StyleJson(t.style);
    s["cues"] = CuesJson(t, words, only.empty() ? nullptr : only.c_str());
    std::string text = "subtitles: " + std::to_string(t.cues.size()) + " cues, " + (t.enabled ? "enabled" : "disabled");
    return McpToolResult::Ok(std::move(text), std::move(s));
}

McpToolResult ToolSubtitleWrite(const JsonValue& args, McpToolContext& ctx) {
    McpToolResult rev = CheckWriteRevision(args, ctx);
    if (!rev.ok) return rev;
    McpArgs a{args};
    std::string op, cueId;
    if (!a.GetString("op", op, true)) return ArgError(a);
    a.GetString("cueId", cueId, false);
    if (a.Failed()) return ArgError(a);
    Result<EditTimeline> r = Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "no op");
    std::vector<std::string> ids;
    if (op == "add") {
        const JsonValue* cj = a.Find("cue");
        if (!cj || !cj->IsObject()) return McpToolResult::Fail(mcp::kErrInvalidParams, "add requires a `cue` object");
        SubtitleCue cue{};
        std::string err;
        if (!ParseCueJson(*cj, ctx.timeline, cue, err)) return McpToolResult::Fail(mcp::kErrOutOfRange, err);
        if (cue.primaryText.empty() && cue.secondaryText.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "cue needs primary or secondary text");
        r = AddTimelineSubtitleCue(ctx.timeline, std::move(cue));
    } else if (op == "update") {
        if (cueId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "update requires `cueId`");
        const SubtitleCue* existing = ctx.timeline.subtitles.FindCue(cueId);
        if (!existing) return McpToolResult::Fail(mcp::kErrNotFound, "subtitle cue not found: " + cueId);
        SubtitleCue cue = *existing;
        const JsonValue* cj = a.Find("cue");
        if (cj && cj->IsObject()) {
            McpArgs ca{*cj};
            int64_t start = cue.start100ns, end = cue.end100ns;
            if (!ca.GetSec("startSec", start, false) || !ca.GetSec("endSec", end, false)) return ArgError(ca);
            ca.GetString("primary", cue.primaryText, false);
            ca.GetString("secondary", cue.secondaryText, false);
            ca.GetBool("locked", cue.locked, false);
            if (ca.Failed()) return ArgError(ca);
            cue.start100ns = start;
            cue.end100ns = end;
        }
        if (cue.end100ns <= cue.start100ns) return McpToolResult::Fail(mcp::kErrOutOfRange, "cue endSec must be greater than startSec");
        if (cue.end100ns > ctx.timeline.Duration100ns()) return McpToolResult::Fail(mcp::kErrOutOfRange, "cue leaves the timeline");
        r = UpdateTimelineSubtitleCue(ctx.timeline, cue);
        ids.push_back(cueId);
    } else if (op == "remove") {
        if (cueId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "remove requires `cueId`");
        r = RemoveTimelineSubtitleCue(ctx.timeline, cueId);
        ids.push_back(cueId);
    } else if (op == "replace") {
        const JsonValue* arr = a.Find("cues");
        if (!arr || !arr->IsArray()) return McpToolResult::Fail(mcp::kErrInvalidParams, "replace requires a `cues` array");
        std::vector<SubtitleCue> cues;
        for (const JsonValue& cj : arr->arrayVal) {
            SubtitleCue cue{};
            std::string err;
            if (!ParseCueJson(cj, ctx.timeline, cue, err)) return McpToolResult::Fail(mcp::kErrOutOfRange, err);
            cues.push_back(std::move(cue));
        }
        r = ReplaceTimelineSubtitleCues(ctx.timeline, std::move(cues));
    } else if (op == "enable") {
        bool enabled = true;
        if (!a.GetBool("enabled", enabled, true)) return ArgError(a);
        r = SetTimelineSubtitleEnabled(ctx.timeline, enabled);
    } else if (op == "clear") {
        r = ReplaceTimelineSubtitleCues(ctx.timeline, {});
    } else {
        return McpToolResult::Fail(mcp::kErrInvalidParams, "unknown subtitle_write op '" + op + "'");
    }
    if (!r.Ok()) return FailOf(r.error);
    ErrorInfo staged = StageWrite(ctx, std::move(r.value), mcp::kToolSubtitleWrite);
    if (!staged.Ok()) return McpToolResult::Fail(mcp::kErrInternal, staged.message);
    JsonValue s = JsonValue::MakeObject();
    s["op"] = JStr(op);
    s["cueCount"] = JInt(static_cast<int64_t>(ctx.staged.subtitles.cues.size()));
    s["enabled"] = JBool(ctx.staged.subtitles.enabled);
    JsonValue jids = JsonValue::MakeArray();
    for (const auto& id : ids) jids.Push(JStr(id));
    s["affectedCueIds"] = std::move(jids);
    std::string text = "subtitle " + op + " ok: " + std::to_string(ctx.staged.subtitles.cues.size()) + " cues";
    return McpToolResult::Ok(std::move(text), std::move(s));
}

McpToolResult ToolSubtitleAlign(const JsonValue& args, McpToolContext& ctx) {
    McpArgs a{args};
    std::string op;
    if (!a.GetString("op", op, true)) return ArgError(a);
    const bool writes = (op == "snap" || op == "snap_all" || op == "evenly_space" || op == "import_srt");
    if (writes) {
        McpToolResult rev = CheckWriteRevision(args, ctx);
        if (!rev.ok) return rev;
    }
    std::string cueId, path, slotStr = "bilingual";
    int64_t pad = 100LL * 10'000LL;
    a.GetString("cueId", cueId, false);
    a.GetString("path", path, false);
    a.GetString("slot", slotStr, false);
    if (!a.GetMs("breathPadMs", pad, false, 0.0, 2000.0)) return ArgError(a);
    SrtLanguageSlot slot = SrtLanguageSlot::Bilingual;
    if (!ParseSrtLanguageSlot(slotStr, slot)) return McpToolResult::Fail(mcp::kErrInvalidParams, "slot must be bilingual|primary|secondary");
    JsonValue s = JsonValue::MakeObject();
    s["op"] = JStr(op);
    if (op == "snap" || op == "snap_all") {
        AcousticPauseConfig config{};
        Result<AcousticPauseReport> rep = RunPauseAnalysis(args, ctx, a, config);
        if (a.Failed()) return ArgError(a);
        if (!rep.Ok()) {
            if (rep.error.code == ErrorCode::Cancelled) return McpToolResult::Fail(mcp::kErrCancelled, rep.error.message);
            return McpToolResult::Fail(mcp::kErrNotConfigured, "silence analysis unavailable: " + rep.error.message);
        }
        EditTimeline work = ctx.timeline;
        size_t snapped = 0;
        std::vector<std::string> ids;
        if (op == "snap") {
            if (cueId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "snap requires `cueId`");
            Result<EditTimeline> r = SnapTimelineSubtitleCueToSilence(work, cueId, rep.value.pauses, pad);
            if (!r.Ok()) return FailOf(r.error);
            work = std::move(r.value);
            snapped = 1;
            ids.push_back(cueId);
        } else {
            for (const SubtitleCue& cue : ctx.timeline.subtitles.cues) {
                if (cue.locked) continue;
                Result<EditTimeline> r = SnapTimelineSubtitleCueToSilence(work, cue.id, rep.value.pauses, pad);
                if (r.Ok()) { work = std::move(r.value); ++snapped; ids.push_back(cue.id); }
            }
            if (snapped == 0) return McpToolResult::Fail(mcp::kErrOutOfRange, "no unlocked cue could be snapped to a silence boundary (" +
                std::to_string(rep.value.pauses.size()) + " pauses)");
        }
        ErrorInfo staged = StageWrite(ctx, std::move(work), mcp::kToolSubtitleAlign);
        if (!staged.Ok()) return McpToolResult::Fail(mcp::kErrInternal, staged.message);
        s["snappedCount"] = JInt(static_cast<int64_t>(snapped));
        s["pauseCount"] = JInt(static_cast<int64_t>(rep.value.pauses.size()));
        s["cues"] = CuesJson(ctx.staged.subtitles, false);
        JsonValue jids = JsonValue::MakeArray();
        for (const auto& id : ids) jids.Push(JStr(id));
        s["affectedCueIds"] = std::move(jids);
        std::string text = "snapped " + std::to_string(snapped) + " cue(s) onto " + std::to_string(rep.value.pauses.size()) + " detected pauses";
        return McpToolResult::Ok(std::move(text), std::move(s));
    }
    if (op == "evenly_space") {
        if (ctx.timeline.subtitles.cues.size() < 2) return McpToolResult::Fail(mcp::kErrOutOfRange, "evenly_space needs at least two cues");
        int64_t start = 0, end = ctx.timeline.Duration100ns();
        const JsonValue* sv = a.Find("startSec");
        const JsonValue* ev = a.Find("endSec");
        if (sv && !sv->IsNull()) { if (!a.GetTimelinePos("startSec", ctx.timeline, start, true)) return ArgError(a); }
        if (ev && !ev->IsNull()) { if (!a.GetTimelinePos("endSec", ctx.timeline, end, true)) return ArgError(a); }
        if (a.Failed()) return ArgError(a);
        if (end <= start) return McpToolResult::Fail(mcp::kErrOutOfRange, "endSec must be greater than startSec");
        std::vector<SubtitleCue> cues = ctx.timeline.subtitles.cues;
        // Order first, then weight: the weights index the cues in their new
        // output order (sorting after weighting would misassign them).
        std::sort(cues.begin(), cues.end(), [](const SubtitleCue& x, const SubtitleCue& y) { return x.start100ns < y.start100ns; });
        // Weight by visual length (CJK chars count double) with a 150 ms gap between cues.
        std::vector<double> weights(cues.size(), 1.0);
        double total = 0.0;
        for (size_t i = 0; i < cues.size(); ++i) {
            size_t units = 0;
            for (const std::string* txt : {&cues[i].primaryText, &cues[i].secondaryText}) {
                for (unsigned char ch : *txt) if ((ch & 0xC0) != 0x80) ++units; // UTF-8 codepoints
            }
            weights[i] = std::max(1.0, static_cast<double>(units));
            total += weights[i];
        }
        const size_t n = cues.size();
        const int64_t gap = std::min<int64_t>(150 * 10'000, (end - start) / static_cast<int64_t>(n * 2 + 1));
        // Every cue must keep the minimum duration the track accepts: a range
        // too short for n cues (plus their gaps) would otherwise have its
        // tail cues clamped and silently dropped on commit.
        const int64_t needed = static_cast<int64_t>(n) * kSubtitleMinCueDuration100ns + gap * static_cast<int64_t>(n + 1);
        if (end - start < needed) {
            return McpToolResult::Fail(mcp::kErrOutOfRange, "the range [" + FormatSecondsMcp(start) + " s, " + FormatSecondsMcp(end) +
                " s] is too short for " + std::to_string(n) + " cues (needs at least " + FormatSecondsMcp(needed) + " s including gaps)");
        }
        const int64_t usable = (end - start) - gap * static_cast<int64_t>(n + 1);
        int64_t cursor = start + gap;
        for (size_t i = 0; i < n; ++i) {
            const int64_t len = std::max<int64_t>(kSubtitleMinCueDuration100ns,
                static_cast<int64_t>(std::llround(usable * weights[i] / total)));
            cues[i].start100ns = cursor;
            cues[i].end100ns = cursor + len;
            cues[i].words.clear();
            cursor = cues[i].end100ns + gap;
        }
        Result<EditTimeline> r = ReplaceTimelineSubtitleCues(ctx.timeline, std::move(cues));
        if (!r.Ok()) return FailOf(r.error);
        ErrorInfo staged = StageWrite(ctx, std::move(r.value), mcp::kToolSubtitleAlign);
        if (!staged.Ok()) return McpToolResult::Fail(mcp::kErrInternal, staged.message);
        s["cueCount"] = JInt(static_cast<int64_t>(ctx.staged.subtitles.cues.size()));
        s["rangeStartSec"] = JNum(SecOf(start));
        s["rangeEndSec"] = JNum(SecOf(end));
        s["cues"] = CuesJson(ctx.staged.subtitles, false);
        return McpToolResult::Ok("spread " + std::to_string(cues.size()) + " cues evenly over [" + FormatSecondsMcp(start) +
                                 " s, " + FormatSecondsMcp(end) + " s]", std::move(s));
    }
    if (op == "import_srt") {
        if (path.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "import_srt requires `path`");
        std::error_code ec;
        if (!std::filesystem::is_regular_file(PathFromUtf8(path), ec)) return McpToolResult::Fail(mcp::kErrNotFound, ".srt file not found: " + path);
        Result<EditTimeline> r = ImportSrtIntoTimeline(ctx.timeline, path, slot);
        if (!r.Ok()) return FailOf(r.error);
        ErrorInfo staged = StageWrite(ctx, std::move(r.value), mcp::kToolSubtitleAlign);
        if (!staged.Ok()) return McpToolResult::Fail(mcp::kErrInternal, staged.message);
        s["cueCount"] = JInt(static_cast<int64_t>(ctx.staged.subtitles.cues.size()));
        s["cues"] = CuesJson(ctx.staged.subtitles, false);
        return McpToolResult::Ok("imported " + std::to_string(ctx.staged.subtitles.cues.size()) + " cues from " + BasenameUtf8(path), std::move(s));
    }
    if (op == "export_srt") {
        if (path.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "export_srt requires `path`");
        // The tool writes one .srt file and nothing else: refuse paths with
        // another extension so a caller cannot target arbitrary files.
        if (!HasExtension(path, ".srt")) return McpToolResult::Fail(mcp::kErrInvalidParams, "export_srt `path` must end with .srt");
        SrtSerializeOptions opt{};
        opt.slot = slot;
        ErrorInfo e = ExportSrtFile(ctx.timeline.subtitles.cues, path, opt);
        if (!e.Ok()) return McpToolResult::Fail(mcp::kErrIo, "export failed: " + e.message);
        s["path"] = JStr(path);
        s["cueCount"] = JInt(static_cast<int64_t>(ctx.timeline.subtitles.cues.size()));
        return McpToolResult::Ok("exported " + std::to_string(ctx.timeline.subtitles.cues.size()) + " cues to " + path, std::move(s));
    }
    return McpToolResult::Fail(mcp::kErrInvalidParams, "unknown subtitle_align op '" + op + "'");
}

McpToolResult ToolEditMotion(const JsonValue& args, McpToolContext& ctx) {
    McpToolResult rev = CheckWriteRevision(args, ctx);
    if (!rev.ok) return rev;
    McpArgs a{args};
    std::string op, clipId, easingStr = "spring", holdStr = "hold";
    if (!a.GetString("op", op, true)) return ArgError(a);
    a.GetString("clipId", clipId, false);
    a.GetString("easing", easingStr, false);
    a.GetString("holdMode", holdStr, false);
    if (a.Failed()) return ArgError(a);
    MotionEasing easing = MotionEasing::Spring;
    if (!ParseMotionEasing(easingStr, easing)) return McpToolResult::Fail(mcp::kErrInvalidParams, "easing must be one of the documented names");
    ZoomHoldMode holdMode = ZoomHoldMode::Hold;
    if (!ParseZoomHoldMode(holdStr, holdMode)) return McpToolResult::Fail(mcp::kErrInvalidParams, "holdMode must be hold|slow_push");
    const EditTimeline& tl = ctx.timeline;
    Result<EditTimeline> r = Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "no op");
    JsonValue autoZoomStats = JsonValue::MakeNull();

    if (op == "add_zoom" || op == "add_3d") {
        int64_t at = 0, dur = 0;
        if (!a.GetTimelinePos("atSec", tl, at, true)) return ArgError(a);
        double dsec = 0.0;
        if (!a.GetDouble("durationSec", dsec, true, 0.001, 43200.0)) return ArgError(a);
        if (!SecTo100nsChecked(dsec, dur)) return McpToolResult::Fail(mcp::kErrOutOfRange, "durationSec is out of range");
        if (dur < kMotionMinClipDuration100ns || dur > kMotionMaxClipDuration100ns) return McpToolResult::Fail(mcp::kErrOutOfRange, "durationSec is out of range");
        if (a.Failed()) return ArgError(a);
        if (op == "add_zoom") {
            double zoom = 2.0, fx = 0.5, fy = 0.5, push = 1.12;
            if (!a.GetDouble("zoom", zoom, false, kMotionMinZoom, kMotionMaxZoom)) return ArgError(a);
            if (!a.GetDouble("focusX", fx, false, 0.0, 1.0)) return ArgError(a);
            if (!a.GetDouble("focusY", fy, false, 0.0, 1.0)) return ArgError(a);
            if (!a.GetDouble("pushZoom", push, false, 1.0, 1.5)) return ArgError(a);
            MotionClipboard cb{};
            cb.kind = MotionClipKind::Zoom;
            cb.zoom.id = "zoom-new";
            cb.zoom.zoom = zoom;
            cb.zoom.focusX = fx;
            cb.zoom.focusY = fy;
            cb.zoom.easing = easing;
            cb.zoom.holdMode = holdMode;
            cb.zoom.pushZoom = push;
            cb.zoom.duration100ns = dur;
            r = PasteMotionClip(tl, cb, at);
        } else {
            double pitch = 0.0, yaw = 0.0, roll = 0.0, persp = 0.5, zoom = 1.0, ox = 0.0, oy = 0.0;
            if (!a.GetDouble("pitch", pitch, false, -kMotionMaxAngleDeg, kMotionMaxAngleDeg)) return ArgError(a);
            if (!a.GetDouble("yaw", yaw, false, -kMotionMaxAngleDeg, kMotionMaxAngleDeg)) return ArgError(a);
            if (!a.GetDouble("roll", roll, false, -kMotionMaxAngleDeg, kMotionMaxAngleDeg)) return ArgError(a);
            if (!a.GetDouble("perspective", persp, false, 0.0, 1.0)) return ArgError(a);
            if (!a.GetDouble("zoom", zoom, false, kMotionMin3dZoom, kMotionMax3dZoom)) return ArgError(a);
            if (!a.GetDouble("offsetX", ox, false, -kMotionMaxOffset, kMotionMaxOffset)) return ArgError(a);
            if (!a.GetDouble("offsetY", oy, false, -kMotionMaxOffset, kMotionMaxOffset)) return ArgError(a);
            if (a.Failed()) return ArgError(a);
            MotionClipboard cb{};
            cb.kind = MotionClipKind::ThreeD;
            Motion3dClip c{};
            c.id = "clip3d-new";
            c.duration100ns = dur;
            c.transitionOut100ns = kMotionDefaultTransitionOut100ns;
            Motion3dKeyframe k0{};
            k0.time100ns = 0;
            k0.easing = easing;
            Motion3dKeyframe k1{};
            k1.time100ns = dur;
            k1.values.pitchDeg = pitch;
            k1.values.yawDeg = yaw;
            k1.values.rollDeg = roll;
            k1.values.perspective = persp;
            k1.values.zoom = zoom;
            k1.values.offsetX = ox;
            k1.values.offsetY = oy;
            k1.easing = easing;
            c.keyframes = {k0, k1};
            cb.clip3d = std::move(c);
            r = PasteMotionClip(tl, cb, at);
        }
    } else if (op == "update_zoom") {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "update_zoom requires `clipId`");
        EditTimeline work = tl;
        ZoomClip* target = nullptr;
        for (ZoomClip& z : work.motion.zooms) if (z.id == clipId) target = &z;
        if (!target) return McpToolResult::Fail(mcp::kErrNotFound, "zoom clip not found: " + clipId);
        if (const JsonValue* v = a.Find("zoom"); v && !v->IsNull()) {
            if (!a.GetDouble("zoom", target->zoom, false, kMotionMinZoom, kMotionMaxZoom)) return ArgError(a);
        }
        if (const JsonValue* v = a.Find("focusX"); v && !v->IsNull()) {
            if (!a.GetDouble("focusX", target->focusX, false, 0.0, 1.0)) return ArgError(a);
        }
        if (const JsonValue* v = a.Find("focusY"); v && !v->IsNull()) {
            if (!a.GetDouble("focusY", target->focusY, false, 0.0, 1.0)) return ArgError(a);
        }
        if (const JsonValue* v = a.Find("pushZoom"); v && !v->IsNull()) {
            if (!a.GetDouble("pushZoom", target->pushZoom, false, 1.0, 1.5)) return ArgError(a);
        }
        // easing / holdMode are partial-update fields: only an explicitly
        // supplied (non-null) value replaces the clip's current setting.
        // Both were already validated at the top of the tool.
        if (const JsonValue* v = a.Find("easing"); v && !v->IsNull()) target->easing = easing;
        if (const JsonValue* v = a.Find("holdMode"); v && !v->IsNull()) target->holdMode = holdMode;
        if (a.Failed()) return ArgError(a);
        target->automatic = false;
        work.motion.Sort();
        r = NormalizeEditTimeline(std::move(work));
    } else if (op == "remove") {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "remove requires `clipId`");
        r = RemoveMotionClip(tl, clipId);
    } else if (op == "auto_zoom" || op == "clear_auto_zoom") {
        EditTimeline work = tl;
        if (op == "clear_auto_zoom") {
            std::vector<ZoomClip> kept;
            for (const ZoomClip& z : work.motion.zooms) if (!z.automatic) kept.push_back(z);
            work.motion.zooms = std::move(kept);
            r = NormalizeEditTimeline(std::move(work));
        } else {
            const EditMediaSource* primary = work.PrimaryScreenSource();
            if (!primary) return McpToolResult::Fail(mcp::kErrUnsupported, "the timeline has no screen source to focus on");
            if (ctx.packageDirUtf8.empty()) return McpToolResult::Fail(mcp::kErrUnsupported, "auto_zoom needs the recorded click track of the package");
            Result<ProjectManifest> m = ReadProjectManifest(ctx.packageDirUtf8);
            if (!m.Ok()) return McpToolResult::Fail(mcp::kErrNotFound, "project manifest read failed: " + m.error.message);
            const Dimensions dims = ResolveTimelineExportDimensions(primary->width, primary->height, TimelineExportResolution::Original);
            const FittedRect letterbox = TimelineExportLetterboxRect(primary->width, primary->height, dims.width, dims.height);
            CursorCoordinateMapper mapper{};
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
            const ProjectTrack* mouseTrack = FindProjectTrack(m.value, ProjectTrackType::MouseEvents);
            std::vector<MouseEventRecord> events;
            if (!mouseTrack || mouseTrack->enabled) {
                const std::filesystem::path mousePath = PathFromUtf8(ctx.packageDirUtf8) / PathFromUtf8(
                    (mouseTrack && !mouseTrack->path.empty()) ? mouseTrack->path : std::string("events/mouse.jsonl"));
                std::error_code ec;
                if (std::filesystem::is_regular_file(mousePath, ec)) {
                    Result<std::vector<MouseEventRecord>> ev = LoadMouseEventsJsonl(PathToUtf8(mousePath), ctx.cancelFlag);
                    if (!ev.Ok()) return FailOf(ev.error);
                    events = RemapMouseEventsToOutputClock(work, ev.value);
                }
            }
            AutoZoomOptions options{};
            double zoom = 2.5, gapMs = 800.0, deadzone = 48.0, holdMs = 1200.0;
            if (!a.GetDouble("zoom", zoom, false, kMotionMinZoom, kMotionMaxZoom)) return ArgError(a);
            if (!a.GetDouble("gapMs", gapMs, false, 100.0, 10000.0)) return ArgError(a);
            if (!a.GetDouble("deadzonePx", deadzone, false, 0.0, 500.0)) return ArgError(a);
            if (!a.GetDouble("holdMs", holdMs, false, 100.0, 30000.0)) return ArgError(a);
            if (a.Failed()) return ArgError(a);
            options.zoom = zoom;
            options.clusterGap100ns = static_cast<int64_t>(std::llround(gapMs * 10'000.0));
            options.deadzonePx = deadzone;
            options.hold100ns = static_cast<int64_t>(std::llround(holdMs * 10'000.0));
            options.easing = easing;
            options.holdMode = holdMode;
            AutoZoomStats stats{};
            r = GenerateAutoZoomClips(work, events, options, mapper, letterbox, &stats);
            if (r.Ok()) {
                autoZoomStats = JsonValue::MakeObject();
                autoZoomStats["clicks"] = JInt(stats.clicks);
                autoZoomStats["clusters"] = JInt(stats.clusters);
                autoZoomStats["clipsAdded"] = JInt(stats.clipsAdded);
                autoZoomStats["clipsDropped"] = JInt(stats.clipsDropped);
            }
        }
    } else {
        return McpToolResult::Fail(mcp::kErrInvalidParams, "unknown edit_motion op '" + op + "'");
    }
    if (!r.Ok()) return FailOf(r.error);
    ErrorInfo staged = StageWrite(ctx, std::move(r.value), mcp::kToolEditMotion);
    if (!staged.Ok()) return McpToolResult::Fail(mcp::kErrInternal, staged.message);
    JsonValue s = JsonValue::MakeObject();
    s["op"] = JStr(op);
    s["zoomCount"] = JInt(static_cast<int64_t>(ctx.staged.motion.zooms.size()));
    s["clips3dCount"] = JInt(static_cast<int64_t>(ctx.staged.motion.clips3d.size()));
    JsonValue zooms = JsonValue::MakeArray();
    for (const ZoomClip& z : ctx.staged.motion.zooms) {
        JsonValue j = JsonValue::MakeObject();
        j["id"] = JStr(z.id);
        j["startSec"] = JNum(SecOf(z.start100ns));
        j["endSec"] = JNum(SecOf(z.End100ns()));
        j["zoom"] = JNum(z.zoom);
        j["focusX"] = JNum(z.focusX);
        j["focusY"] = JNum(z.focusY);
        j["automatic"] = JBool(z.automatic);
        zooms.Push(std::move(j));
    }
    s["zooms"] = std::move(zooms);
    JsonValue clips3d = JsonValue::MakeArray();
    for (const Motion3dClip& c : ctx.staged.motion.clips3d) {
        JsonValue j = JsonValue::MakeObject();
        j["id"] = JStr(c.id);
        j["startSec"] = JNum(SecOf(c.start100ns));
        j["endSec"] = JNum(SecOf(c.End100ns()));
        clips3d.Push(std::move(j));
    }
    s["clips3d"] = std::move(clips3d);
    if (!autoZoomStats.IsNull()) s["autoZoom"] = std::move(autoZoomStats);
    std::string text = "motion " + op + " ok: " + std::to_string(ctx.staged.motion.zooms.size()) + " zoom(s), " +
                       std::to_string(ctx.staged.motion.clips3d.size()) + " 3D clip(s)";
    return McpToolResult::Ok(std::move(text), std::move(s));
}

McpToolResult ToolEditPrivacy(const JsonValue& args, McpToolContext& ctx) {
    McpToolResult rev = CheckWriteRevision(args, ctx);
    if (!rev.ok) return rev;
    McpArgs a{args};
    std::string op, clipId, imagePath, enterStr = "fade", exitStr = "fade";
    if (!a.GetString("op", op, true)) return ArgError(a);
    a.GetString("clipId", clipId, false);
    a.GetString("imagePath", imagePath, false);
    a.GetString("enterAnimation", enterStr, false);
    a.GetString("exitAnimation", exitStr, false);
    if (a.Failed()) return ArgError(a);
    const EditTimeline& tl = ctx.timeline;
    Result<EditTimeline> r = Result<EditTimeline>::Failure(ErrorCode::InvalidArgument, "no op");
    std::string newId;
    if (op == "remove_blur") {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "remove_blur requires `clipId`");
        r = RemoveBlurRegionClip(tl, clipId);
    } else if (op == "remove_spotlight") {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "remove_spotlight requires `clipId`");
        r = RemoveSpotlightClip(tl, clipId);
    } else if (op == "remove_sticker") {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "remove_sticker requires `clipId`");
        r = RemoveStickerClip(tl, clipId);
    } else if (op == "add_blur" || op == "add_spotlight" || op == "add_sticker") {
        int64_t at = 0, dur = 0;
        double x = 0.0, y = 0.0, w = 0.2, h = 0.2, corner = 0.0, opacity = 1.0;
        int64_t track = 0;
        if (!a.GetTimelinePos("atSec", tl, at, true)) return ArgError(a);
        double dsec = 0.0;
        if (!a.GetDouble("durationSec", dsec, true, 0.001, 43200.0)) return ArgError(a);
        if (!SecTo100nsChecked(dsec, dur)) return McpToolResult::Fail(mcp::kErrOutOfRange, "durationSec is out of range");
        if (dur < kVisualClipMinDuration100ns || dur > kVisualClipMaxDuration100ns) return McpToolResult::Fail(mcp::kErrOutOfRange, "durationSec is out of range");
        if (!a.GetDouble("x", x, true, 0.0, 1.0)) return ArgError(a);
        if (!a.GetDouble("y", y, true, 0.0, 1.0)) return ArgError(a);
        if (!a.GetDouble("w", w, true, 0.001, 1.0)) return ArgError(a);
        if (!a.GetDouble("h", h, true, 0.001, 1.0)) return ArgError(a);
        if (!a.GetDouble("cornerRadius", corner, false, 0.0, 1.0)) return ArgError(a);
        if (!a.GetInt("track", track, false, 0, kVisualMaxTracks - 1)) return ArgError(a);
        if (a.Failed()) return ArgError(a);
        if (x + w > 1.0 + 1e-9 || y + h > 1.0 + 1e-9) return McpToolResult::Fail(mcp::kErrOutOfRange, "x+w and y+h must stay inside 0..1");
        if (at + dur > tl.Duration100ns()) return McpToolResult::Fail(mcp::kErrOutOfRange, "the clip would leave the timeline (ends at " + FormatSecondsMcp(tl.Duration100ns()) + " s)");
        if (op == "add_blur") {
            double strength = 0.5;
            if (!a.GetDouble("strength", strength, false, 0.0, 1.0)) return ArgError(a);
            BlurRegionClip c{};
            c.id = MakeUniqueVisualClipId(tl, VisualClipFamily::Blur);
            c.start100ns = at;
            c.duration100ns = dur;
            c.track = static_cast<int>(track);
            c.rect = NormalizedRect2D{x, y, w, h};
            c.cornerRadius = corner;
            c.blurStrength = strength;
            newId = c.id;
            r = AddBlurRegionClip(tl, std::move(c));
        } else if (op == "add_spotlight") {
            double dimming = 0.6, conc = 0.5;
            if (!a.GetDouble("dimming", dimming, false, 0.0, 1.0)) return ArgError(a);
            if (!a.GetDouble("concentration", conc, false, 0.0, 1.0)) return ArgError(a);
            SpotlightClip c{};
            c.id = MakeUniqueVisualClipId(tl, VisualClipFamily::Spotlight);
            c.start100ns = at;
            c.duration100ns = dur;
            c.track = static_cast<int>(track);
            c.rect = NormalizedRect2D{x, y, w, h};
            c.cornerRadius = corner >= 0.5 ? 0.5 : corner;
            c.dimming = dimming;
            c.concentration = conc;
            newId = c.id;
            r = AddSpotlightClip(tl, std::move(c));
        } else {
            if (imagePath.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "add_sticker requires `imagePath`");
            if (ctx.packageDirUtf8.empty()) return McpToolResult::Fail(mcp::kErrUnsupported, "no package is open; stickers are stored inside the package");
            std::error_code ec;
            if (!std::filesystem::is_regular_file(PathFromUtf8(imagePath), ec)) return McpToolResult::Fail(mcp::kErrNotFound, "sticker image not found: " + imagePath);
            StickerAnimation enter = StickerAnimation::Fade, exitAnim = StickerAnimation::Fade;
            if (!ParseStickerAnimation(enterStr, enter)) return McpToolResult::Fail(mcp::kErrInvalidParams, "unknown enterAnimation");
            if (!ParseStickerAnimation(exitStr, exitAnim)) return McpToolResult::Fail(mcp::kErrInvalidParams, "unknown exitAnimation");
            if (!a.GetDouble("opacity", opacity, false, 0.0, 1.0)) return ArgError(a);
            bool createdNew = false;
            Result<std::string> copied = CopyStickerIntoPackage(ctx.packageDirUtf8, imagePath, &createdNew);
            if (!copied.Ok()) return McpToolResult::Fail(mcp::kErrIo, "sticker copy failed: " + copied.error.message);
            if (createdNew)
            {
                // Owned by the transaction: removed again when the host
                // rejects the staged write (no orphan image in the package).
                const std::filesystem::path sp = PathFromUtf8(copied.value);
                ctx.ownedPackageFilesUtf8.push_back(sp.is_absolute() ? PathToUtf8(sp.lexically_normal())
                    : PathToUtf8((PathFromUtf8(ctx.packageDirUtf8) / sp).lexically_normal()));
            }
            StickerClip c{};
            c.id = MakeUniqueVisualClipId(tl, VisualClipFamily::Sticker);
            c.start100ns = at;
            c.duration100ns = dur;
            c.track = static_cast<int>(track);
            c.imagePath = copied.value;
            c.rect = NormalizedRect2D{x, y, w, h};
            c.opacity = opacity;
            c.enterAnimation = enter;
            c.exitAnimation = exitAnim;
            newId = c.id;
            r = AddStickerClip(tl, std::move(c));
        }
    } else {
        return McpToolResult::Fail(mcp::kErrInvalidParams, "unknown edit_privacy op '" + op + "'");
    }
    if (!r.Ok()) return FailOf(r.error);
    ErrorInfo staged = StageWrite(ctx, std::move(r.value), mcp::kToolEditPrivacy);
    if (!staged.Ok()) return McpToolResult::Fail(mcp::kErrInternal, staged.message);
    JsonValue s = JsonValue::MakeObject();
    s["op"] = JStr(op);
    if (!newId.empty()) s["clipId"] = JStr(newId);
    s["blurCount"] = JInt(static_cast<int64_t>(ctx.staged.visual.blurRegions.size()));
    s["spotlightCount"] = JInt(static_cast<int64_t>(ctx.staged.visual.spotlights.size()));
    s["stickerCount"] = JInt(static_cast<int64_t>(ctx.staged.visual.stickers.size()));
    std::string text = "privacy " + op + " ok" + (newId.empty() ? std::string() : " (" + newId + ")");
    return McpToolResult::Ok(std::move(text), std::move(s));
}

McpToolResult ToolSynthSfx(const JsonValue& args, McpToolContext& ctx) {
    McpToolResult rev = CheckWriteRevision(args, ctx);
    if (!rev.ok) return rev;
    McpArgs a{args};
    std::string kindStr, label;
    int64_t variant = 0, at = 0;
    double pitch = 1.0, gainDb = 0.0;
    if (!a.GetString("kind", kindStr, true)) return ArgError(a);
    if (!a.GetInt("variant", variant, false, 0, 3)) return ArgError(a);
    if (!a.GetDouble("pitch", pitch, false, kSynthPitchMin, kSynthPitchMax)) return ArgError(a);
    if (!a.GetTimelinePos("atSec", ctx.timeline, at, true)) return ArgError(a);
    if (!a.GetDouble("gainDb", gainDb, false, kSynthGainMinDb, kSynthGainMaxDb)) return ArgError(a);
    a.GetString("label", label, false);
    if (a.Failed()) return ArgError(a);
    SynthSoundKind kind = SynthSoundKind::Typing;
    if (!ParseSynthSoundKind(kindStr, kind)) return McpToolResult::Fail(mcp::kErrInvalidParams, "kind must be typing|click|whoosh");
    if (variant >= SynthVariantCount(kind)) return McpToolResult::Fail(mcp::kErrOutOfRange, "variant " + std::to_string(variant) + " does not exist for " + kindStr);
    if (ctx.packageDirUtf8.empty()) return McpToolResult::Fail(mcp::kErrUnsupported, "no package is open; the sound is stored inside the package");
    SynthSound sound = RenderSynthSound(kind, static_cast<int>(variant), pitch, 48000);
    if (sound.frames == 0 || sound.pcm.empty()) return McpToolResult::Fail(mcp::kErrInternal, "synthesizer produced no audio");
    // <package>/audio/sfx_<kind>_<n>.wav (collision-free)
    const std::filesystem::path audioDir = PathFromUtf8(ctx.packageDirUtf8) / "audio";
    std::error_code ec;
    std::filesystem::create_directories(audioDir, ec);
    std::filesystem::path wavPath;
    for (int n = 1; n < 10'000; ++n) {
        wavPath = audioDir / ("sfx_" + kindStr + "_" + std::to_string(n) + ".wav");
        if (!std::filesystem::exists(wavPath, ec)) break;
    }
    WavWriter writer;
    ErrorInfo opened = writer.Open(PathToUtf8(wavPath), 48000, 2, 16);
    if (!opened.Ok()) return McpToolResult::Fail(mcp::kErrIo, "cannot write " + PathToUtf8(wavPath) + ": " + opened.message);
    ErrorInfo wrote = writer.WritePcm16(sound.pcm.data(), sound.frames);
    ErrorInfo finalized = writer.Finalize();
    if (!wrote.Ok() || !finalized.Ok()) {
        std::filesystem::remove(wavPath, ec);
        return McpToolResult::Fail(mcp::kErrIo, "writing " + PathToUtf8(wavPath) + " failed: " + (wrote.Ok() ? finalized.message : wrote.message));
    }
    // The WAV exists before the host applies the staged write: hand it to the
    // transaction so a rejected commit removes it (no orphan in <pkg>/audio).
    ctx.ownedPackageFilesUtf8.push_back(PathToUtf8(wavPath));
    AudioImportRequest req{};
    req.packageDirUtf8 = ctx.packageDirUtf8;
    req.mediaPathUtf8 = PathToUtf8(wavPath);
    req.mode = ImportMediaMode::Copy;
    req.atTimeline100ns = at;
    req.duration100ns = -1;
    req.kind = AudioClipKind::Sfx;
    req.lane = -1;
    req.displayName = label.empty() ? (std::string("sfx ") + kindStr + " " + SynthVariantName(kind, static_cast<int>(variant))) : label;
    req.label = label.empty() ? (std::string("SFX ") + kindStr) : label;
    Result<AudioImportOutcome> r = ImportAudioFile(ctx.timeline, req, ctx.cancelFlag);
    if (!r.Ok()) {
        std::filesystem::remove(wavPath, ec);
        return FailOf(r.error);
    }
    std::string clipId = r.value.clipId;
    EditTimeline work = std::move(r.value.timeline);
    if (!work.audio.clips.empty()) {
        Result<EditTimeline> g = SetAudioClipGain(work, clipId, gainDb);
        if (g.Ok()) work = std::move(g.value);
    }
    ErrorInfo staged = StageWrite(ctx, std::move(work), mcp::kToolSynthSfx);
    if (!staged.Ok()) return McpToolResult::Fail(mcp::kErrInternal, staged.message);
    JsonValue s = JsonValue::MakeObject();
    s["op"] = JStr("synth_sfx");
    s["kind"] = JStr(kindStr);
    s["variant"] = JInt(variant);
    s["clipId"] = JStr(clipId);
    s["sourceId"] = JStr(r.value.sourceId);
    s["storedPath"] = JStr(r.value.storedPathUtf8);
    s["atSec"] = JNum(SecOf(at));
    s["durationSec"] = JNum(SecOf(static_cast<int64_t>(sound.frames) * kSec / 48000));
    s["audioClipCount"] = JInt(static_cast<int64_t>(ctx.staged.audio.clips.size()));
    std::string text = "rendered " + kindStr + " variant " + std::to_string(variant) + " (" +
                       std::to_string(sound.frames) + " frames) as audio clip " + clipId + " at " + FormatSecondsMcp(at) + " s";
    return McpToolResult::Ok(std::move(text), std::move(s));
}

McpToolResult ToolCanvasSnapshot(const JsonValue& args, McpToolContext& ctx) {
    McpArgs a{args};
    int64_t at = 0;
    std::string outputPath;
    int64_t maxWidth = 1280;
    if (!a.GetTimelinePos("atSec", ctx.timeline, at, true)) return ArgError(a);
    a.GetString("outputPath", outputPath, false);
    if (!a.GetInt("maxWidth", maxWidth, false, 64, 3840)) return ArgError(a);
    if (a.Failed()) return ArgError(a);
    if (!ctx.renderSnapshot) {
        return McpToolResult::Fail(mcp::kErrUnsupported, "canvas_snapshot is not available in this mode (no renderer attached)");
    }
    if (outputPath.empty())
    {
        const std::string base = ctx.profileDirUtf8.empty() ? ctx.packageDirUtf8 : ctx.profileDirUtf8;
        if (base.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "outputPath is required (no profile or package directory)");
        outputPath = PathToUtf8(PathFromUtf8(base) / "assistant" / "snapshots" / McpSnapshotDefaultFileName(at));
    }
    else if (!HasExtension(outputPath, ".png"))
    {
        // The tool writes exactly one PNG: an explicit outputPath must name
        // one, so a caller cannot target arbitrary files.
        return McpToolResult::Fail(mcp::kErrInvalidParams, "outputPath must end with .png");
    }
    if (ctx.Cancelled()) return McpToolResult::Fail(mcp::kErrCancelled, "cancelled before rendering");
    Result<McpSnapshotInfo> r = ctx.renderSnapshot(ctx.timeline, at, outputPath, static_cast<uint32_t>(maxWidth), ctx.cancelFlag);
    if (!r.Ok()) {
        if (r.error.code == ErrorCode::Cancelled) return McpToolResult::Fail(mcp::kErrCancelled, r.error.message);
        return McpToolResult::Fail(mcp::kErrInternal, "snapshot failed: " + r.error.message);
    }
    ctx.lastSnapshotPathUtf8 = r.value.pathUtf8;
    JsonValue s = JsonValue::MakeObject();
    s["op"] = JStr("canvas_snapshot");
    s["path"] = JStr(r.value.pathUtf8);
    s["atSec"] = JNum(SecOf(r.value.rendered100ns));
    s["width"] = JInt(r.value.width);
    s["height"] = JInt(r.value.height);
    return McpToolResult::Ok("snapshot of " + FormatSecondsMcp(r.value.rendered100ns) + " s written to " + r.value.pathUtf8, std::move(s));
}

// True when `key` is present and not null (partial-update arguments).
bool HasArg(const JsonValue& args, const char* key) {
    const JsonValue* v = args.Find(key);
    return v && !v->IsNull();
}

// One `elements[]` entry of edit_html_motion: elementId plus the fields the
// caller supplied (unset optionals keep the clip's current value).
struct HtmlElementEditArgs {
    std::string elementId;
    std::optional<bool> hidden;
    std::optional<double> offsetX, offsetY, scale, rotation;
    std::optional<std::string> color;
    std::optional<int64_t> fontWeight;
    std::optional<std::string> imagePath;
};

std::optional<double> OptDouble(McpArgs& a, const char* key, double lo, double hi) {
    if (!HasArg(a.a, key)) return std::nullopt;
    double v = 0.0;
    if (!a.GetDouble(key, v, true, lo, hi)) return std::nullopt;
    return v;
}

std::optional<bool> OptBool(McpArgs& a, const char* key) {
    if (!HasArg(a.a, key)) return std::nullopt;
    bool v = false;
    if (!a.GetBool(key, v, true)) return std::nullopt;
    return v;
}

std::optional<std::string> OptString(McpArgs& a, const char* key) {
    if (!HasArg(a.a, key)) return std::nullopt;
    std::string v;
    if (!a.GetString(key, v, true)) return std::nullopt;
    return v;
}

McpToolResult ToolHtmlMotionRead(const JsonValue& args, McpToolContext& ctx) {
    McpArgs a{args};
    bool includeTemplates = true;
    std::string only;
    if (!a.GetBool("includeTemplates", includeTemplates, false)) return ArgError(a);
    a.GetString("clipId", only, false);
    if (a.Failed()) return ArgError(a);
    const EditTimeline& tl = ctx.timeline;
    JsonValue s = JsonValue::MakeObject();
    s["revision"] = JInt(static_cast<int64_t>(ctx.revision));
    s["schemaVersion"] = JInt(tl.schemaVersion);
    s["maxOverlayTracks"] = JInt(kHtmlMotionMaxOverlayTracks);
    if (includeTemplates) s["templates"] = HtmlMotionTemplatesJson();
    JsonValue overlays = JsonValue::MakeArray();
    for (const HtmlMotionClip& c : tl.htmlMotion.overlays) {
        if (!only.empty() && c.id != only) continue;
        overlays.Push(HtmlMotionOverlayJson(c));
    }
    JsonValue transitions = JsonValue::MakeArray();
    for (const EditClip& c : tl.clips) {
        if (!IsHtmlMotionTransitionClip(c)) continue;
        if (!only.empty() && c.id != only) continue;
        transitions.Push(HtmlMotionTransitionJson(c));
    }
    // An explicit clipId that matches nothing is an error, never an empty
    // "success" the agent could mistake for a clip without content.
    if (!only.empty() && overlays.arrayVal.empty() && transitions.arrayVal.empty()) {
        return McpToolResult::Fail(mcp::kErrNotFound, "html motion clip not found: " + only);
    }
    s["overlays"] = std::move(overlays);
    s["transitions"] = std::move(transitions);
    s["overlayCount"] = JInt(static_cast<int64_t>(tl.htmlMotion.overlays.size()));
    s["transitionCount"] = JInt(static_cast<int64_t>(HtmlMotionTransitionCount(tl)));
    std::string text = "html motion: " + std::to_string(tl.htmlMotion.overlays.size()) + " overlay(s), " +
                       std::to_string(HtmlMotionTransitionCount(tl)) + " transition(s)" +
                       (includeTemplates ? ", " + std::to_string(HtmlMotionTemplateCount()) + " templates" : std::string());
    return McpToolResult::Ok(std::move(text), std::move(s));
}

McpToolResult ToolEditHtmlMotion(const JsonValue& args, McpToolContext& ctx) {
    McpToolResult rev = CheckWriteRevision(args, ctx);
    if (!rev.ok) return rev;
    McpArgs a{args};
    std::string op, clipId, templateId, label;
    if (!a.GetString("op", op, true)) return ArgError(a);
    a.GetString("clipId", clipId, false);
    a.GetString("template", templateId, false);
    a.GetString("label", label, false);
    if (a.Failed()) return ArgError(a);
    const bool isAddOverlay = op == "add_overlay";
    const bool isAddTransition = op == "add_transition";
    const bool isUpdate = op == "update";
    const bool isRemove = op == "remove";
    const bool isAdd = isAddOverlay || isAddTransition;
    if (!isAdd && !isUpdate && !isRemove) {
        return McpToolResult::Fail(mcp::kErrInvalidParams, "unknown edit_html_motion op '" + op + "'");
    }
    const EditTimeline& tl = ctx.timeline;

    // ---- timing / lane / overlay-only properties (presence tracked) ----
    int64_t at = 0, dur = -1;
    if (!a.GetTimelinePos("atSec", tl, at, isAdd)) return ArgError(a);
    const bool hasAt = HasArg(args, "atSec");
    double dsec = 0.0;
    if (!a.GetDouble("durationSec", dsec, isAddTransition, 0.001, 43200.0)) return ArgError(a);
    const bool hasDur = HasArg(args, "durationSec");
    if (hasDur) {
        if (!SecTo100nsChecked(dsec, dur) || dur < kHtmlMotionClipMinDuration100ns || dur > kHtmlMotionClipMaxDuration100ns) {
            return McpToolResult::Fail(mcp::kErrOutOfRange, "durationSec is out of range (1 ms .. 12 h)");
        }
    }
    int64_t track = 0;
    const bool hasTrack = HasArg(args, "track");
    if (hasTrack && !a.GetInt("track", track, true, 0, kHtmlMotionMaxOverlayTracks - 1)) return ArgError(a);
    // Unspecified fades keep the editor's card defaults (300 ms), not "no fade".
    double opacity = 1.0;
    double fadeInSec = SecOf(kHtmlMotionDefaultFade100ns), fadeOutSec = SecOf(kHtmlMotionDefaultFade100ns);
    const std::optional<double> opacityOpt = OptDouble(a, "opacity", 0.0, 1.0);
    const std::optional<double> fadeInOpt = OptDouble(a, "fadeInSec", 0.0, 5.0);
    const std::optional<double> fadeOutOpt = OptDouble(a, "fadeOutSec", 0.0, 5.0);
    if (a.Failed()) return ArgError(a);
    if (opacityOpt) opacity = *opacityOpt;
    if (fadeInOpt) fadeInSec = *fadeInOpt;
    if (fadeOutOpt) fadeOutSec = *fadeOutOpt;
    const bool hasOpacity = opacityOpt.has_value();
    const bool hasFadeIn = fadeInOpt.has_value();
    const bool hasFadeOut = fadeOutOpt.has_value();

    // ---- clip data properties ----
    std::vector<std::pair<std::string, std::string>> params;
    const bool hasParams = HasArg(args, "params");
    if (hasParams) {
        const JsonValue* pj = a.Find("params");
        if (!pj->IsObject()) return McpToolResult::Fail(mcp::kErrInvalidParams, "`params` must be an object of parameter name -> string");
        for (const auto& [k, v] : pj->objectVal) {
            if (k.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "`params` keys must be parameter names");
            if (!v.IsString()) return McpToolResult::Fail(mcp::kErrInvalidParams, "`params." + k + "` must be a string");
            params.emplace_back(k, v.stringVal);
        }
    }
    std::vector<HtmlElementEditArgs> elements;
    const bool hasElements = HasArg(args, "elements");
    if (hasElements) {
        const JsonValue* ea = a.Find("elements");
        if (!ea->IsArray()) return McpToolResult::Fail(mcp::kErrInvalidParams, "`elements` must be an array of element edits");
        if (ea->arrayVal.size() > 64) return McpToolResult::Fail(mcp::kErrInvalidParams, "`elements` accepts at most 64 entries per call");
        for (const JsonValue& e : ea->arrayVal) {
            if (!e.IsObject()) return McpToolResult::Fail(mcp::kErrInvalidParams, "`elements` entries must be objects");
            McpArgs ea2{e};
            HtmlElementEditArgs x;
            if (!ea2.GetString("elementId", x.elementId, true)) return ArgError(ea2);
            x.hidden = OptBool(ea2, "hidden");
            x.offsetX = OptDouble(ea2, "offsetX", -kHtmlMotionEditMaxOffset, kHtmlMotionEditMaxOffset);
            x.offsetY = OptDouble(ea2, "offsetY", -kHtmlMotionEditMaxOffset, kHtmlMotionEditMaxOffset);
            x.scale = OptDouble(ea2, "scale", kHtmlMotionEditMinScale, kHtmlMotionEditMaxScale);
            x.rotation = OptDouble(ea2, "rotation", -kHtmlMotionEditMaxRotation, kHtmlMotionEditMaxRotation);
            x.color = OptString(ea2, "color");
            if (HasArg(e, "fontWeight")) {
                int64_t fw = 0;
                if (!ea2.GetInt("fontWeight", fw, true, 0, kHtmlMotionEditMaxFontWeight)) return ArgError(ea2);
                x.fontWeight = fw;
            }
            x.imagePath = OptString(ea2, "imagePath");
            if (ea2.Failed()) return ArgError(ea2);
            elements.push_back(std::move(x));
        }
    }
    bool showCameraSlot = false, audioMuted = false;
    double slotRadius = 0.08, audioGain = 1.0;
    const std::optional<bool> showSlotOpt = OptBool(a, "showCameraSlot");
    const std::optional<double> slotRadiusOpt = OptDouble(a, "slotCornerRadius", 0.0, 1.0);
    const std::optional<bool> audioMutedOpt = OptBool(a, "audioMuted");
    const std::optional<double> audioGainOpt = OptDouble(a, "audioGain", 0.0, kHtmlMotionMaxAudioGain);
    if (a.Failed()) return ArgError(a);
    if (showSlotOpt) showCameraSlot = *showSlotOpt;
    if (slotRadiusOpt) slotRadius = *slotRadiusOpt;
    if (audioMutedOpt) audioMuted = *audioMutedOpt;
    if (audioGainOpt) audioGain = *audioGainOpt;
    NormalizedRect2D slotRect{};
    bool hasSlotRect = false;
    if (HasArg(args, "slotRect")) {
        const JsonValue* rj = a.Find("slotRect");
        if (!rj->IsObject()) return McpToolResult::Fail(mcp::kErrInvalidParams, "`slotRect` must be an object {left, top, width, height}");
        McpArgs ra{*rj};
        double l = 0.0, t = 0.0, w = 0.0, h = 0.0;
        if (!ra.GetDouble("left", l, true, 0.0, 1.0) || !ra.GetDouble("top", t, true, 0.0, 1.0) ||
            !ra.GetDouble("width", w, true, 0.0, 1.0) || !ra.GetDouble("height", h, true, 0.0, 1.0)) {
            return ArgError(ra);
        }
        if (w <= 0.0 || h <= 0.0 || l + w > 1.0 + 1e-9 || t + h > 1.0 + 1e-9) {
            return McpToolResult::Fail(mcp::kErrOutOfRange, "slotRect must stay inside [0, 1] with width / height > 0");
        }
        slotRect = NormalizedRect2D{l, t, w, h};
        hasSlotRect = true;
    }
    const bool hasLabel = HasArg(args, "label");
    const bool hasDataProps = hasParams || hasElements || showSlotOpt || hasSlotRect || slotRadiusOpt || audioMutedOpt || audioGainOpt;
    const bool hasOverlayProps = hasOpacity || hasFadeIn || hasFadeOut;

    // ---- operation-specific argument rules (checked before anything is touched) ----
    if (isRemove) {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "remove requires `clipId`");
        if (!templateId.empty() || hasAt || hasDur || hasTrack || hasDataProps || hasOverlayProps || hasLabel) {
            return McpToolResult::Fail(mcp::kErrInvalidParams,
                "remove takes no other arguments (property arguments present); use update instead");
        }
    }
    if (isAdd) {
        if (templateId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, op + " requires `template`");
        if (!clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, op + " does not take `clipId` (the new clip id is returned)");
    }
    if (isUpdate) {
        if (clipId.empty()) return McpToolResult::Fail(mcp::kErrInvalidParams, "update requires `clipId`");
        if (!templateId.empty()) {
            return McpToolResult::Fail(mcp::kErrInvalidParams, "update does not take `template` (remove the clip and add it again to change the template)");
        }
        if (!(hasAt || hasDur || hasTrack || hasOverlayProps || hasDataProps || hasLabel)) {
            return McpToolResult::Fail(mcp::kErrInvalidParams,
                "update requires at least one property (atSec / durationSec / track / opacity / fadeInSec / fadeOutSec / label / "
                "params / elements / showCameraSlot / slotRect / slotCornerRadius / audioMuted / audioGain)");
        }
    }
    bool targetIsTransition = false;
    const HtmlMotionClipData* targetData = nullptr;
    const HtmlMotionClip* targetOverlay = nullptr;
    if (!isAdd) {
        targetData = FindHtmlMotionClipData(tl, clipId, &targetIsTransition);
        if (!targetData) return McpToolResult::Fail(mcp::kErrNotFound, "html motion clip not found: " + clipId);
        if (!targetIsTransition) targetOverlay = tl.htmlMotion.Find(clipId);
    }
    if ((isAddTransition || (isUpdate && targetIsTransition)) && (hasTrack || hasOverlayProps)) {
        return McpToolResult::Fail(mcp::kErrInvalidParams,
            "track / opacity / fadeInSec / fadeOutSec apply to overlay cards only (a transition is a main-track clip)");
    }
    if (isUpdate && targetIsTransition && (hasAt || hasDur)) {
        return McpToolResult::Fail(mcp::kErrInvalidParams, "update of a transition does not take atSec / durationSec (remove it and insert it again)");
    }

    // ---- everything below is validated against the clip's template BEFORE any package write ----
    const std::string declaredBy = isAdd ? templateId : targetData->templateId;
    const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(declaredBy);
    if (!tpl) return McpToolResult::Fail(mcp::kErrInvalidParams, "unknown HTML motion template: " + declaredBy + " (see html_motion_read)");
    const int64_t templateMax100ns = static_cast<int64_t>(std::llround(tpl->maxDurationSec * 1e7));
    const int64_t templateDefault100ns = static_cast<int64_t>(std::llround(tpl->defaultDurationSec * 1e7));
    if (hasDur && dur > templateMax100ns) {
        return McpToolResult::Fail(mcp::kErrOutOfRange, "durationSec exceeds the " + FormatSecondsMcp(templateMax100ns) +
            " s limit of template '" + declaredBy + "'");
    }
    for (const auto& [name, value] : params) {
        const MotionParamDecl* decl = FindMotionParamDecl(*tpl, name);
        if (!decl) return McpToolResult::Fail(mcp::kErrInvalidParams, "template '" + declaredBy + "' declares no parameter '" + name + "' (see html_motion_read)");
        if (value.empty()) continue; // "" removes the override (validated per type below only when set)
        std::string why;
        if (!IsValidMotionParamValue(*decl, value, &why)) {
            return McpToolResult::Fail(mcp::kErrInvalidParams, "invalid value for parameter '" + name + "': " + why);
        }
    }
    std::set<std::string> seenElements;
    for (const HtmlElementEditArgs& x : elements) {
        const MotionElementDecl* decl = FindMotionElementDecl(*tpl, x.elementId);
        if (!decl) return McpToolResult::Fail(mcp::kErrInvalidParams, "template '" + declaredBy + "' declares no element '" + x.elementId + "' (see html_motion_read)");
        if (!seenElements.insert(x.elementId).second) return McpToolResult::Fail(mcp::kErrInvalidParams, "duplicate element edit for '" + x.elementId + "'");
        const std::string kind = ToString(decl->type);
        if ((x.color || x.fontWeight) && decl->type != MotionElementType::Text) {
            return McpToolResult::Fail(mcp::kErrInvalidParams, "color / fontWeight apply to text elements only ('" + x.elementId + "' is " + kind + ")");
        }
        if (x.color && !x.color->empty() && !IsValidHtmlMotionColor(*x.color)) {
            return McpToolResult::Fail(mcp::kErrInvalidParams, "color must be #RRGGBB (or \"\" to restore the template colour)");
        }
        if (x.fontWeight && *x.fontWeight != 0 && *x.fontWeight < kHtmlMotionEditMinFontWeight) {
            return McpToolResult::Fail(mcp::kErrInvalidParams, "fontWeight must be 100..900 (or 0 to restore the template weight)");
        }
        if (x.imagePath && !x.imagePath->empty() && !(decl->type == MotionElementType::Image && tpl->hasImageSlot)) {
            return McpToolResult::Fail(mcp::kErrInvalidParams, "imagePath requires an image slot element ('" + x.elementId + "' is " + kind + ")");
        }
    }
    if ((showSlotOpt && *showSlotOpt) && !tpl->hasCameraSlot) {
        return McpToolResult::Fail(mcp::kErrInvalidParams, "template '" + declaredBy + "' has no camera slot");
    }
    // Overlay cards live inside the timeline (add / re-time).
    if (isAddOverlay || (isUpdate && !targetIsTransition)) {
        const int64_t start = hasAt ? at : (targetOverlay ? targetOverlay->start100ns : 0);
        const int64_t length = hasDur ? dur : (targetOverlay ? targetOverlay->duration100ns : templateDefault100ns);
        if (start + length > tl.Duration100ns()) {
            return McpToolResult::Fail(mcp::kErrOutOfRange, "the overlay would leave the timeline (ends at " + FormatSecondsMcp(start + length) +
                " s, timeline " + FormatSecondsMcp(tl.Duration100ns()) + " s)");
        }
    }

    // ---- image slot replacement: copied into <package>/html-motion before the write; the copy
    // belongs to the transaction (ExecuteMcpToolCall removes it when nothing is persisted) ----
    std::string copiedImageRel;
    bool imageCopied = false;
    // One entry per image edit ({elementId, imagePath (package-relative), copied})
    // so a call with several images reports every element; `imagePath` in the
    // result stays the last one (and only when something was copied) for
    // compatibility with callers written against single-image calls.
    JsonValue images = JsonValue::MakeArray();
    for (HtmlElementEditArgs& x : elements) {
        if (!x.imagePath || x.imagePath->empty()) continue;
        if (ctx.Cancelled()) return McpToolResult::Fail(mcp::kErrCancelled, "cancelled before copying the image");
        if (ctx.packageDirUtf8.empty()) {
            return McpToolResult::Fail(mcp::kErrUnsupported, "no package is open; image replacements are stored inside the package");
        }
        bool createdNew = false;
        // The copy polls the cancellation flag between its 1 MiB chunks and
        // removes the partial file when it fires.
        Result<std::string> copied = CopyHtmlMotionImageIntoPackage(ctx.packageDirUtf8, *x.imagePath, &createdNew, ctx.cancelFlag);
        if (!copied.Ok()) return FailOf(copied.error);
        if (createdNew) {
            const std::filesystem::path abs = (PathFromUtf8(ctx.packageDirUtf8) / PathFromUtf8(copied.value)).lexically_normal();
            ctx.ownedPackageFilesUtf8.push_back(PathToUtf8(abs));
            imageCopied = true;
        }
        *x.imagePath = copied.value; // package-relative from here on
        copiedImageRel = copied.value;
        JsonValue image = JsonValue::MakeObject();
        image["elementId"] = JStr(x.elementId);
        image["imagePath"] = JStr(copied.value);
        image["copied"] = JBool(createdNew);
        images.Push(std::move(image));
    }

    // ---- chain the pure operations on a copy ----
    EditTimeline work = tl;
    ErrorInfo opError;
    auto applyDataProps = [&](const std::string& id) -> bool {
        for (const auto& [name, value] : params) {
            if (value.empty()) {
                // "" removes the override for every parameter type. The core's
                // SetHtmlMotionParam validates first (and rejects empty Lines /
                // Code values), so the key is dropped through the clip data.
                const HtmlMotionClipData* d = FindHtmlMotionClipData(work, id);
                if (!d) { opError = ErrorInfo::Make(ErrorCode::InvalidState, "clip data missing during the edit"); return false; }
                HtmlMotionClipData data = *d;
                data.params.erase(name);
                Result<EditTimeline> r = SetHtmlMotionClipData(work, id, std::move(data));
                if (!r.Ok()) { opError = r.error; return false; }
                work = std::move(r.value);
                continue;
            }
            Result<EditTimeline> r = SetHtmlMotionParam(work, id, name, value);
            if (!r.Ok()) { opError = r.error; return false; }
            work = std::move(r.value);
        }
        for (const HtmlElementEditArgs& x : elements) {
            MotionElementEdit edit;
            edit.elementId = x.elementId;
            if (const HtmlMotionClipData* d = FindHtmlMotionClipData(work, id)) {
                if (const MotionElementEdit* existing = d->FindEdit(x.elementId)) edit = *existing;
            }
            if (x.hidden) edit.hidden = *x.hidden;
            if (x.offsetX) edit.offsetX = *x.offsetX;
            if (x.offsetY) edit.offsetY = *x.offsetY;
            if (x.scale) edit.scale = *x.scale;
            if (x.rotation) edit.rotationDeg = *x.rotation;
            if (x.color) edit.color = *x.color;
            if (x.fontWeight) edit.fontWeight = static_cast<int>(*x.fontWeight);
            if (x.imagePath) edit.imagePath = *x.imagePath;
            Result<EditTimeline> r = SetHtmlMotionElementEdit(work, id, edit);
            if (!r.Ok()) { opError = r.error; return false; }
            work = std::move(r.value);
        }
        if (showSlotOpt || hasSlotRect || slotRadiusOpt || audioMutedOpt || audioGainOpt) {
            const HtmlMotionClipData* d = FindHtmlMotionClipData(work, id);
            if (!d) { opError = ErrorInfo::Make(ErrorCode::InvalidState, "clip data missing during the edit"); return false; }
            HtmlMotionClipData data = *d;
            if (showSlotOpt) data.showCameraSlot = *showSlotOpt;
            if (hasSlotRect) data.cameraSlotRect = slotRect;
            if (slotRadiusOpt) data.slotCornerRadius = *slotRadiusOpt;
            if (audioMutedOpt) data.audioMuted = *audioMutedOpt;
            if (audioGainOpt) data.audioGain = *audioGainOpt;
            const std::vector<ErrorInfo> problems = ValidateHtmlMotionClipData(data, "html motion clip");
            if (!problems.empty()) { opError = problems.front(); return false; }
            Result<EditTimeline> r = SetHtmlMotionClipData(work, id, std::move(data));
            if (!r.Ok()) { opError = r.error; return false; }
            work = std::move(r.value);
        }
        return true;
    };
    auto setLabel = [&](const std::string& id) -> bool {
        if (!hasLabel) return true;
        Result<EditTimeline> r = SetClipLabel(work, id, label);
        if (!r.Ok()) { opError = r.error; return false; }
        work = std::move(r.value);
        return true;
    };

    std::string clipIdOut = clipId;
    std::string kind;
    if (isAddOverlay) {
        HtmlMotionClip c{};
        c.id = MakeUniqueHtmlMotionClipId(work);
        c.start100ns = at;
        c.duration100ns = hasDur ? dur : templateDefault100ns;
        c.track = hasTrack ? static_cast<int>(track) : -1; // -1 = lowest free lane (resolved by the core)
        c.data = MakeHtmlMotionClipData(tpl->id);
        c.opacity = opacity;
        c.fadeIn100ns = static_cast<int64_t>(std::llround(fadeInSec * 1e7));
        c.fadeOut100ns = static_cast<int64_t>(std::llround(fadeOutSec * 1e7));
        c.label = label;
        clipIdOut = c.id;
        Result<EditTimeline> r = AddHtmlMotionOverlay(work, std::move(c));
        if (!r.Ok()) return FailOf(r.error);
        work = std::move(r.value);
        kind = "overlay";
        if (!applyDataProps(clipIdOut)) return FailOf(opError);
    } else if (isAddTransition) {
        HtmlMotionTemplateId tplId{};
        ParseHtmlMotionTemplateId(templateId, tplId);
        Result<EditTimeline> r = InsertHtmlMotionTransition(work, tplId, at, dur, MakeHtmlMotionClipData(tplId));
        if (!r.Ok()) return FailOf(r.error);
        work = std::move(r.value);
        const EditClip* inserted = work.ClipAt(at);
        if (!inserted || !IsHtmlMotionTransitionClip(*inserted)) {
            return McpToolResult::Fail(mcp::kErrInternal, "the inserted transition was not found at " + FormatSecondsMcp(at) + " s");
        }
        clipIdOut = inserted->id;
        kind = "transition";
        if (!applyDataProps(clipIdOut)) return FailOf(opError);
        if (!setLabel(clipIdOut)) return FailOf(opError);
    } else if (isUpdate) {
        kind = targetIsTransition ? "transition" : "overlay";
        if (!targetIsTransition) {
            HtmlMotionClip c = *targetOverlay;
            if (hasAt) c.start100ns = at;
            if (hasDur) c.duration100ns = dur;
            if (hasTrack) c.track = static_cast<int>(track);
            if (hasOpacity) c.opacity = opacity;
            if (hasFadeIn) c.fadeIn100ns = static_cast<int64_t>(std::llround(fadeInSec * 1e7));
            if (hasFadeOut) c.fadeOut100ns = static_cast<int64_t>(std::llround(fadeOutSec * 1e7));
            if (hasLabel) c.label = label;
            Result<EditTimeline> r = UpdateHtmlMotionOverlay(work, c);
            if (!r.Ok()) return FailOf(r.error);
            work = std::move(r.value);
        }
        if (!applyDataProps(clipId)) return FailOf(opError);
        if (targetIsTransition && !setLabel(clipId)) return FailOf(opError);
    } else {
        kind = targetIsTransition ? "transition" : "overlay";
        Result<EditTimeline> r = targetIsTransition ? RippleDeleteClip(work, clipId) : RemoveHtmlMotionOverlay(work, clipId);
        if (!r.Ok()) return FailOf(r.error);
        work = std::move(r.value);
    }

    ErrorInfo staged = StageWrite(ctx, std::move(work), mcp::kToolEditHtmlMotion);
    if (!staged.Ok()) return McpToolResult::Fail(mcp::kErrInternal, staged.message);
    JsonValue s = JsonValue::MakeObject();
    s["op"] = JStr(op);
    s["clipId"] = JStr(clipIdOut);
    s["kind"] = JStr(kind);
    s["overlayCount"] = JInt(static_cast<int64_t>(ctx.staged.htmlMotion.overlays.size()));
    s["transitionCount"] = JInt(static_cast<int64_t>(HtmlMotionTransitionCount(ctx.staged)));
    s["durationSec"] = JNum(SecOf(ctx.staged.Duration100ns()));
    s["clipCount"] = JInt(static_cast<int64_t>(ctx.staged.clips.size()));
    if (!isRemove) {
        if (const HtmlMotionClipData* d = FindHtmlMotionClipData(ctx.staged, clipIdOut)) {
            s["template"] = JStr(d->templateId);
            s["paramCount"] = JInt(static_cast<int64_t>(d->params.size()));
            s["editCount"] = JInt(static_cast<int64_t>(d->edits.size()));
            s["cameraSlot"] = JBool(d->showCameraSlot);
            s["audioMuted"] = JBool(d->audioMuted);
        }
        if (const HtmlMotionClip* o = ctx.staged.htmlMotion.Find(clipIdOut)) {
            s["track"] = JInt(o->track);
            s["startSec"] = JNum(SecOf(o->start100ns));
            s["endSec"] = JNum(SecOf(o->End100ns()));
        } else if (const EditClip* c = ctx.staged.FindClip(clipIdOut)) {
            s["startSec"] = JNum(SecOf(c->timelineStart100ns));
            s["endSec"] = JNum(SecOf(c->TimelineEnd100ns()));
        }
    }
    if (imageCopied) {
        s["imagePath"] = JStr(copiedImageRel);
        s["imageCopied"] = JBool(true);
    }
    if (!images.arrayVal.empty()) s["images"] = std::move(images);
    std::string text = "html motion " + op + " ok: " + kind + " " + clipIdOut + (isRemove ? std::string() : " (" + declaredBy + ")") +
                       ", " + std::to_string(ctx.staged.htmlMotion.overlays.size()) + " overlay(s), " +
                       std::to_string(HtmlMotionTransitionCount(ctx.staged)) + " transition(s)";
    return McpToolResult::Ok(std::move(text), std::move(s));
}

using ToolFn = McpToolResult (*)(const JsonValue&, McpToolContext&);

struct ToolEntry { const char* name; ToolFn fn; };

const ToolEntry kTools[] = {
    {mcp::kToolGetProjectSummary, &ToolGetProjectSummary},
    {mcp::kToolImportMedia, &ToolImportMedia},
    {mcp::kToolGetMainTrack, &ToolGetMainTrack},
    {mcp::kToolTimelineCut, &ToolTimelineCut},
    {mcp::kToolAnalyzeSpeech, &ToolAnalyzeSpeech},
    {mcp::kToolSubtitleRead, &ToolSubtitleRead},
    {mcp::kToolSubtitleWrite, &ToolSubtitleWrite},
    {mcp::kToolSubtitleAlign, &ToolSubtitleAlign},
    {mcp::kToolEditMotion, &ToolEditMotion},
    {mcp::kToolEditPrivacy, &ToolEditPrivacy},
    {mcp::kToolSynthSfx, &ToolSynthSfx},
    {mcp::kToolCanvasSnapshot, &ToolCanvasSnapshot},
    {mcp::kToolHtmlMotionRead, &ToolHtmlMotionRead},
    {mcp::kToolEditHtmlMotion, &ToolEditHtmlMotion},
};

} // namespace

// ---------------------------------------------------------------------------
// McpToolRegistry
// ---------------------------------------------------------------------------

McpToolRegistry McpToolRegistry::Builtin() {
    McpToolRegistry r;
    std::vector<McpToolDefinition> defs = MakeDefinitions();
    for (const McpToolDefinition& d : defs) {
        ToolFn fn = nullptr;
        for (const ToolEntry& e : kTools) if (d.name == e.name) fn = e.fn;
        r.defs_.push_back(d);
        r.handlers_.push_back([fn](const JsonValue& a, McpToolContext& c) { return fn(a, c); });
    }
    return r;
}

void McpToolRegistry::Add(McpToolDefinition def) {
    defs_.push_back(std::move(def));
    handlers_.push_back([](const JsonValue&, McpToolContext&) {
        return McpToolResult::Fail(mcp::kErrUnsupported, "tool has no executor");
    });
}

bool McpToolRegistry::Has(const std::string& name) const {
    for (const McpToolDefinition& d : defs_) if (d.name == name) return true;
    return false;
}

McpToolResult McpToolRegistry::Call(const std::string& name, const JsonValue& args, McpToolContext& ctx) const {
    for (size_t i = 0; i < defs_.size(); ++i) {
        if (defs_[i].name == name) {
            ctx.hasStaged = false;
            ctx.staged = EditTimeline{};
            ctx.ownedPackageFilesUtf8.clear();
            if (ctx.TimedOut()) return McpToolResult::Fail(mcp::kErrTimeout, "tool call exceeded its time budget before it started");
            return handlers_[i](args, ctx);
        }
    }
    return McpToolResult::Fail(mcp::kErrInvalidParams, "Unknown tool: " + name);
}

McpToolResult ExecuteMcpToolCall(
    const McpToolRegistry& registry,
    const std::string& name,
    const JsonValue& args,
    McpToolContext& ctx,
    const McpApplyFn& apply) {
    ctx.ownedPackageFilesUtf8.clear();
    McpToolResult r = registry.Call(name, args, ctx);
    bool persisted = false;
    if (r.ok && ctx.hasStaged) {
        if (!apply) {
            ctx.hasStaged = false;
            ctx.staged = EditTimeline{};
            r = McpToolResult::Fail(mcp::kErrUnsupported, "this server cannot persist writes (read-only mode)");
        }
        else {
            Result<EditTimeline> committed = apply(ctx.staged, name);
            if (!committed.Ok()) {
                const bool conflict = committed.error.message.rfind("REVISION_CONFLICT", 0) == 0;
                ctx.hasStaged = false;
                ctx.staged = EditTimeline{};
                r = McpToolResult::Fail(conflict ? mcp::kErrRevisionConflict : mcp::kErrIo,
                                        "the write was not persisted: " + committed.error.message);
            }
            else {
                persisted = true;
                ctx.timeline = committed.value;
                ctx.staged = committed.value;
            }
        }
    }
    if (r.structured.IsObject()) {
        r.structured["persisted"] = JBool(persisted);
    }
    if (!persisted && !ctx.ownedPackageFilesUtf8.empty()) {
        // Package files the tool created for this write (media copy, sticker
        // copy, synthesized WAV) belong to the transaction: when the write was
        // not applied they are removed so the package keeps no orphan file
        // that no clip references.
        std::error_code ec;
        for (const std::string& p : ctx.ownedPackageFilesUtf8) {
            std::filesystem::remove(PathFromUtf8(p), ec);
        }
    }
    ctx.ownedPackageFilesUtf8.clear();
    return r;
}

std::vector<McpToolDefinition> McpServerHandler::BuiltinDefinitions() {
    return MakeDefinitions();
}

void McpAnnotateCommittedRevision(McpToolResult& result, uint64_t newRevision) {
    if (!result.ok) return;
    if (result.structured.IsObject()) {
        result.structured["revision"] = JInt(static_cast<int64_t>(newRevision));
    }
    result.text += " -> revision " + std::to_string(newRevision);
}

} // namespace mortalsc
