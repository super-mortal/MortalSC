// v0.14 HTML motion + idle pre-render cache unit tests.
//
// Coverage (every expectation derived from the implementation constants so the
// tests are deterministic on any GPU / machine):
//   * template catalogue <-> embedded manifest integrity, 100% original
//     self-contained documents (no network / fonts / clocks / CSS animations)
//   * clip data, parameter / element edits, sound design beats
//   * validation + source-file checks
//   * per-frame evaluation shared by preview and export
//   * JSON persistence of the htmlMotion block (identity omitted, older-schema upgrade, newer rejected)
//   * chapter-transition ripple remap (markers / overlays / undo-redo)
//   * image-slot copy helper
//   * pre-render plan + cache key / invalidation matrix
//   * cache store / lookup / stats / maintenance / residue
//   * pre-render render + export reuse (audio-only edits keep the entry)
//   * WebView2 engine determinism, layout boxes, PNG, missing-runtime seam
//   * preview == export parity, WebView2-missing fallbacks
//   * the v0.14 CLI surface (positive + negative matrix, dry runs)
#include "mortalsc/html_motion_timeline.h"
#include "mortalsc/html_motion_engine.h"
#include "mortalsc/html_motion_templates.h"
#include "mortalsc/html_motion_audio.h"
#include "mortalsc/audio_loudness_cache.h"
#include "mortalsc/prerender_cache.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/edit_history.h"
#include "mortalsc/frame_compositor.h"
#include "mortalsc/timeline_export.h"
#include "mortalsc/timeline_preview.h"
#include "mortalsc/project.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/app_config.h"
#include "mortalsc/json_lite.h"

#include "media_synth.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#include <mfapi.h>
#include <cstdlib>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace mortalsc;
using namespace mortalsc_test;

namespace fs = std::filesystem;

namespace {

int g_passed = 0;
int g_failed = 0;
int g_testCases = 0;

void Check(bool cond, const char* expr, const char* file, int line) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::cerr << "[FAIL] " << file << ":" << line << " -> " << expr << "\n";
    }
}

#define EXPECT_TRUE(x) Check((x), #x, __FILE__, __LINE__)
#define EXPECT_FALSE(x) Check(!(x), "!(" #x ")", __FILE__, __LINE__)
#define EXPECT_EQ(a, b) Check(((a) == (b)), #a " == " #b, __FILE__, __LINE__)
#define EXPECT_NE(a, b) Check(((a) != (b)), #a " != " #b, __FILE__, __LINE__)
#define EXPECT_NEAR(a, b, eps) Check((std::abs((a) - (b))) <= (eps), #a " ~= " #b, __FILE__, __LINE__)
#define EXPECT_LT(a, b) Check(((a) < (b)), #a " < " #b, __FILE__, __LINE__)
#define EXPECT_GT(a, b) Check(((a) > (b)), #a " > " #b, __FILE__, __LINE__)
#define EXPECT_GE(a, b) Check(((a) >= (b)), #a " >= " #b, __FILE__, __LINE__)
#define EXPECT_LE(a, b) Check(((a) <= (b)), #a " <= " #b, __FILE__, __LINE__)

constexpr int64_t kSec = 10'000'000LL;

namespace v014_detail {
// COM + Media Foundation on the calling thread (balanced on destruction).
struct ScopedComMf {
    HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT mf = SUCCEEDED(com) ? MFStartup(MF_VERSION) : E_FAIL;
    ScopedComMf() = default;
    ScopedComMf(const ScopedComMf&) = delete;
    ScopedComMf& operator=(const ScopedComMf&) = delete;
    ~ScopedComMf() {
        if (SUCCEEDED(mf)) MFShutdown();
        if (SUCCEEDED(com)) CoUninitialize();
    }
};
} // namespace v014_detail

inline int64_t S(double sec) { return static_cast<int64_t>(std::llround(sec * 1e7)); }

bool Contains(const std::string& text, const std::string& needle) {
    return needle.empty() || text.find(needle) != std::string::npos;
}

// Replaces the first occurrence of `from` (no-op when absent).
std::string ReplaceFirst(const std::string& text, const std::string& from, const std::string& to) {
    const size_t p = text.find(from);
    return p == std::string::npos ? text : text.substr(0, p) + to + text.substr(p + from.size());
}

std::string JoinMessages(const std::vector<ErrorInfo>& problems) {
    std::string joined;
    for (const auto& p : problems) {
        if (!joined.empty()) joined += " | ";
        joined += p.message;
    }
    return joined;
}

// Simple paper timeline: one Media clip of one screen source (320x180@30).
EditTimeline PaperTimeline(double durationSec = 10.0) {
    EditTimeline tl{};
    tl.schemaVersion = kCurrentEditTimelineSchemaVersion;
    EditMediaSource src{};
    src.id = "src-1";
    src.kind = EditSourceKind::Screen;
    src.path = "tracks/screen.mp4";
    src.displayName = "Screen";
    src.width = 320;
    src.height = 180;
    src.fps = 30.0;
    src.duration100ns = S(durationSec);
    tl.sources.push_back(src);
    EditClip clip{};
    clip.id = "clip-1";
    clip.kind = EditClipKind::Media;
    clip.sourceId = src.id;
    clip.sourceIn100ns = 0;
    clip.sourceOut100ns = S(durationSec);
    clip.speed = 1.0;
    clip.timelineStart100ns = 0;
    clip.duration100ns = S(durationSec);
    tl.clips.push_back(clip);
    return tl;
}

HtmlMotionClip MakeOverlay(const std::string& id, double startSec, double durSec, int track = 0,
                           HtmlMotionTemplateId tpl = HtmlMotionTemplateId::BulletList) {
    HtmlMotionClip c{};
    c.id = id;
    c.start100ns = S(startSec);
    c.duration100ns = S(durSec);
    c.track = track;
    c.data = MakeHtmlMotionClipData(tpl);
    return c;
}

const HtmlMotionClip* FindOverlay(const EditTimeline& tl, const std::string& id) {
    return tl.htmlMotion.Find(id);
}

const EditClip* FindMotionClip(const EditTimeline& tl) {
    for (const auto& c : tl.clips) {
        if (c.kind == EditClipKind::Motion) return &c;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Shared fixture: a package "proj.mortalsc" with a grey-coded screen track plus
// 48 kHz stereo WAV audio tracks, for export / preview / CLI / pre-render.
// ---------------------------------------------------------------------------
struct Fixture {
    fs::path root;
    fs::path pkg;
    fs::path screenMp4;
    fs::path systemWav;
    fs::path micWav;
    bool ready = false;

    explicit Fixture(const wchar_t* name) : root(fs::temp_directory_path() / fs::path(name)) {
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
        pkg = root / L"proj.mortalsc";
        ready = CreateProjectLayout(PathToUtf8(pkg)).Ok();
        screenMp4 = pkg / L"tracks" / L"screen.mp4";
        systemWav = pkg / L"tracks" / L"system_audio.wav";
        micWav = pkg / L"tracks" / L"mic_audio.wav";
    }

    ~Fixture() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    bool MakeScreen(uint32_t fps, uint32_t frames, uint32_t w = 320, uint32_t h = 180, double systemHz = 220.0,
                    bool grey = true) {
        if (!ready) return false;
        SynthMp4Spec spec;
        spec.width = w;
        spec.height = h;
        spec.fps = fps;
        spec.frameCount = frames;
        spec.greyCoded = grey;   // neutral chroma: survives RGB round trips (scene pipeline)
        std::string err;
        if (!CreateSynthMp4(screenMp4, spec, &err)) {
            std::cerr << "[v0.14] CreateSynthMp4(screen) failed: " << err << "\n";
            return false;
        }
        const double seconds = static_cast<double>(frames) / static_cast<double>(fps);
        if (!WriteToneWav(systemWav, seconds, systemHz, 0.25)) return false;
        if (!WriteToneWav(micWav, seconds, 0.0, 0.0)) return false;
        return SaveManifest(fps, w, h, seconds);
    }

    bool SaveManifest(uint32_t fps, uint32_t w, uint32_t h, double seconds) {
        ProjectManifest pm{};
        pm.schemaVersion = 1;
        pm.projectId = "v014";
        pm.name = "V014";
        pm.durationSec = seconds;
        pm.width = w;
        pm.height = h;
        pm.fps = fps;
        pm.videoCodec = "h264";
        pm.sourceClientVersion = "0.7.0";
        ProjectTrack st{};
        st.id = "screen";
        st.type = ProjectTrackType::Screen;
        st.path = "tracks/screen.mp4";
        st.codec = "h264";
        st.width = w;
        st.height = h;
        st.fps = fps;
        st.cursorMode = "none";
        st.hasCaptureMetadata = true;
        st.captureWidth = w;
        st.captureHeight = h;
        pm.tracks.push_back(st);
        ProjectTrack sa{};
        sa.id = "system_audio";
        sa.type = ProjectTrackType::SystemAudio;
        sa.path = "tracks/system_audio.wav";
        sa.codec = "pcm";
        sa.sampleRate = 48000;
        sa.channels = 2;
        pm.tracks.push_back(sa);
        ProjectTrack ma{};
        ma.id = "mic_audio";
        ma.type = ProjectTrackType::Microphone;
        ma.path = "tracks/mic_audio.wav";
        ma.codec = "pcm";
        ma.sampleRate = 48000;
        ma.channels = 2;
        pm.tracks.push_back(ma);
        return SaveProjectManifest(PathToUtf8(pkg), pm, true).Ok();
    }
};

struct TempDir {
    fs::path dir;
    explicit TempDir(const wchar_t* name) : dir(fs::temp_directory_path() / fs::path(name)) {
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

// ---------------------------------------------------------------------------
// Pixel helpers (tightly packed BGRA)
// ---------------------------------------------------------------------------
void MeanRegionRgb(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h,
                   uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                   double& outR, double& outG, double& outB) {
    double sr = 0.0, sg = 0.0, sb = 0.0;
    uint64_t n = 0;
    for (uint32_t y = y0; y < std::min(y1, h); ++y) {
        for (uint32_t x = x0; x < std::min(x1, w); ++x) {
            const uint8_t* p = bgra.data() + (static_cast<size_t>(y) * w + x) * 4u;
            sb += p[0];
            sg += p[1];
            sr += p[2];
            ++n;
        }
    }
    if (n == 0) n = 1;
    outB = sb / static_cast<double>(n);
    outG = sg / static_cast<double>(n);
    outR = sr / static_cast<double>(n);
}

uint64_t CountAlphaNonZero(const HtmlMotionBitmap& bm) {
    uint64_t n = 0;
    for (size_t p = 3; p < bm.bgra.size(); p += 4) {
        if (bm.bgra[p] != 0) ++n;
    }
    return n;
}

std::vector<uint8_t> MakeSolidBgra(uint32_t w, uint32_t h, uint8_t b, uint8_t g, uint8_t r, uint8_t a = 255u) {
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4u);
    for (size_t i = 0; i < bgra.size(); i += 4u) {
        bgra[i] = b;
        bgra[i + 1] = g;
        bgra[i + 2] = r;
        bgra[i + 3] = a;
    }
    return bgra;
}

// ---------------------------------------------------------------------------
// CLI helpers
// ---------------------------------------------------------------------------
std::wstring CliExePath() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return std::wstring();
    std::error_code ec;
    const fs::path exe = fs::path(std::wstring(buf, n)).parent_path() / L"mortalsc-cli.exe";
    return fs::is_regular_file(exe, ec) ? exe.wstring() : std::wstring();
}

int RunCli(std::string& out, const std::vector<std::string>& args) {
    out.clear();
    const std::wstring exe = CliExePath();
    if (exe.empty()) return -1;
    static int counter = 0;
    const fs::path outFile =
        fs::temp_directory_path() / ("mortalsc_v014_cli_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(++counter) + ".txt");
    std::wstring cmd = L"\"\"" + exe + L"\"";
    for (const auto& a : args) cmd += L" \"" + Utf8ToWide(a) + L"\"";
    cmd += L" > \"" + outFile.wstring() + L"\" 2>&1\"";
    const int rc = _wsystem(cmd.c_str());
    std::vector<uint8_t> bytes;
    ReadFileBytes(outFile, bytes);
    out.assign(bytes.begin(), bytes.end());
    std::error_code ec;
    fs::remove(outFile, ec);
    if (rc != 0 && rc != 1 && rc != 3 && rc != 4) {
        std::cerr << "[v0.14] cli launch returned " << rc << " for: " << WideToUtf8(cmd) << "\n" << out << "\n";
    }
    return rc;
}

void ExpectCliOutputContains(const std::string& out, const std::string& needle) {
    if (!Contains(out, needle)) std::cerr << "[v0.14] CLI output lacks \"" << needle << "\":\n" << out << "\n";
    EXPECT_TRUE(Contains(out, needle));
}

// Value of "key=" in a CLI output line (up to the next space); the key must
// start a token so "id=" never matches inside "valid=".
std::string CliValue(const std::string& out, const std::string& key) {
    size_t from = 0;
    while (true) {
        const size_t p = out.find(key + "=", from);
        if (p == std::string::npos) return std::string();
        if (p == 0 || out[p - 1] == ' ' || out[p - 1] == '\n') {
            const size_t a = p + key.size() + 1;
            const size_t b = out.find_first_of(" \r\n", a);
            return out.substr(a, b == std::string::npos ? std::string::npos : b - a);
        }
        from = p + 1;
    }
}

// ---------------------------------------------------------------------------
// (a) Template catalogue & document integrity
// ---------------------------------------------------------------------------
void TestTemplateCatalogue() {
    ++g_testCases;
    EXPECT_EQ(HtmlMotionTemplateCount(), size_t(4));
    EXPECT_EQ(HtmlMotionTemplates().size(), size_t(4));
    const std::vector<std::string> ids = {"chapter-opener", "bullet-list", "code-explainer", "ending-follow"};
    for (size_t i = 0; i < ids.size(); ++i) {
        HtmlMotionTemplateId id{};
        EXPECT_TRUE(ParseHtmlMotionTemplateId(ids[i], id));
        EXPECT_EQ(ToString(id), ids[i]);
        EXPECT_TRUE(IsValidHtmlMotionTemplateId(ids[i]));
        EXPECT_EQ(GetHtmlMotionTemplateInfo(id).name, HtmlMotionTemplates()[i].name);
        EXPECT_NE(FindHtmlMotionTemplate(ids[i]), nullptr);
    }
    EXPECT_FALSE(IsValidHtmlMotionTemplateId("bogus"));
    EXPECT_EQ(FindHtmlMotionTemplate("bogus"), nullptr);
    EXPECT_EQ(FindHtmlMotionTemplate(""), nullptr);
    EXPECT_EQ(ToString(static_cast<HtmlMotionTemplateId>(99)), "chapter-opener");   // out-of-range falls back

    // Flags of the catalogue
    const HtmlMotionTemplateInfo& opener = GetHtmlMotionTemplateInfo(HtmlMotionTemplateId::ChapterOpener);
    const HtmlMotionTemplateInfo& bullets = GetHtmlMotionTemplateInfo(HtmlMotionTemplateId::BulletList);
    const HtmlMotionTemplateInfo& code = GetHtmlMotionTemplateInfo(HtmlMotionTemplateId::CodeExplainer);
    const HtmlMotionTemplateInfo& ending = GetHtmlMotionTemplateInfo(HtmlMotionTemplateId::EndingFollow);
    EXPECT_TRUE(opener.opaqueBackground);
    EXPECT_FALSE(bullets.opaqueBackground);
    EXPECT_FALSE(code.opaqueBackground);
    EXPECT_FALSE(ending.opaqueBackground);
    EXPECT_TRUE(opener.hasAudio && bullets.hasAudio && code.hasAudio && ending.hasAudio);
    EXPECT_FALSE(opener.hasImageSlot);
    EXPECT_FALSE(bullets.hasImageSlot);
    EXPECT_TRUE(code.hasImageSlot);
    EXPECT_TRUE(ending.hasImageSlot);
    EXPECT_TRUE(opener.hasCameraSlot && bullets.hasCameraSlot && code.hasCameraSlot && ending.hasCameraSlot);
    EXPECT_EQ(bullets.maxLines, size_t(4));
    EXPECT_EQ(code.maxLines, size_t(6));
    EXPECT_NEAR(opener.defaultDurationSec, 4.0, 1e-12);
    EXPECT_NEAR(opener.maxDurationSec, 30.0, 1e-12);
    EXPECT_NEAR(bullets.maxDurationSec, 60.0, 1e-12);
    EXPECT_EQ(opener.name, std::string("章节开场卡"));
    EXPECT_EQ(HtmlMotionTemplateDisplayName("bullet-list"), std::string("要点列表卡"));
    EXPECT_EQ(HtmlMotionTemplateDisplayName("nope"), std::string("nope"));
    EXPECT_NE(FindMotionParamDecl(bullets, "items"), nullptr);
    EXPECT_EQ(FindMotionParamDecl(bullets, "items")->type, MotionParamType::Lines);
    EXPECT_NE(FindMotionParamDecl(code, "code"), nullptr);
    EXPECT_EQ(FindMotionParamDecl(code, "code")->type, MotionParamType::Code);
    EXPECT_EQ(FindMotionParamDecl(opener, "accent")->type, MotionParamType::Color);
    EXPECT_EQ(FindMotionParamDecl(bullets, "nope"), nullptr);
    EXPECT_NE(FindMotionElementDecl(ending, "avatar"), nullptr);
    EXPECT_EQ(FindMotionElementDecl(ending, "avatar")->type, MotionElementType::Image);
    EXPECT_NE(FindMotionElementDecl(opener, "camera-slot"), nullptr);
    EXPECT_EQ(FindMotionElementDecl(opener, "camera-slot")->type, MotionElementType::CameraSlot);
    EXPECT_EQ(FindMotionElementDecl(opener, "accent-bar")->type, MotionElementType::Shape);
    EXPECT_EQ(FindMotionElementDecl(opener, "nope"), nullptr);
    // Every template declares a camera-slot element and a text element
    for (const auto& t : HtmlMotionTemplates()) {
        bool hasSlot = false, hasText = false;
        for (const auto& e : t.elements) {
            if (e.type == MotionElementType::CameraSlot) hasSlot = true;
            if (e.type == MotionElementType::Text) hasText = true;
        }
        EXPECT_TRUE(hasSlot);
        EXPECT_TRUE(hasText);
        EXPECT_FALSE(t.params.empty());
    }

    // Enum strings
    EXPECT_EQ(ToString(MotionParamType::Text), std::string("text"));
    EXPECT_EQ(ToString(MotionParamType::Color), std::string("color"));
    EXPECT_EQ(ToString(MotionParamType::Lines), std::string("lines"));
    EXPECT_EQ(ToString(MotionParamType::Code), std::string("code"));
    MotionParamType pt{};
    EXPECT_TRUE(ParseMotionParamType("lines", pt));
    EXPECT_EQ(pt, MotionParamType::Lines);
    EXPECT_FALSE(ParseMotionParamType("json", pt));
    EXPECT_EQ(ToString(MotionElementType::Text), std::string("text"));
    EXPECT_EQ(ToString(MotionElementType::Shape), std::string("shape"));
    EXPECT_EQ(ToString(MotionElementType::Image), std::string("image"));
    EXPECT_EQ(ToString(MotionElementType::CameraSlot), std::string("camera-slot"));
    MotionElementType et{};
    EXPECT_TRUE(ParseMotionElementType("camera-slot", et));
    EXPECT_EQ(et, MotionElementType::CameraSlot);
    EXPECT_FALSE(ParseMotionElementType("div", et));

    // Documents: self-contained, deterministic, manifest in sync
    const std::string runtime = HtmlMotionRuntimeScript();
    EXPECT_FALSE(runtime.empty());
    EXPECT_TRUE(Contains(runtime, "M.seek"));
    EXPECT_TRUE(Contains(runtime, "M.elementsLayout"));
    EXPECT_TRUE(Contains(runtime, "M.configure"));
    EXPECT_TRUE(Contains(runtime, "M.setParams"));
    EXPECT_TRUE(Contains(runtime, "M.applyEdits"));
    EXPECT_TRUE(Contains(runtime, "M.ready = true"));
    EXPECT_TRUE(HtmlMotionTemplateDocument("bogus").empty());
    EXPECT_TRUE(HtmlMotionTemplateManifestJson("bogus").empty());

    const char* forbidden[] = {
        "http://", "https://", "url(", "@font-face", "@import", "<link", "<iframe", "src=\"http",
        "requestAnimationFrame", "Date.now", "performance.now", "setTimeout", "setInterval", "setInterval",
        "@keyframes", "transition:", "animation:", "fetch(", "XMLHttpRequest", "WebSocket", "EventSource", "<audio", "<video",
    };
    const std::string allowedFonts[] = {"Segoe UI", "Microsoft YaHei UI", "system-ui", "Cascadia Mono", "Consolas", "Courier New", "monospace", "sans-serif"};

    for (const auto& t : HtmlMotionTemplates()) {
        const std::string id = ToString(t.id);
        const std::string& doc = HtmlMotionTemplateDocument(id);
        EXPECT_FALSE(doc.empty());
        if (doc.empty()) continue;
        // Structure: manifest + template script + runtime script, in that order
        EXPECT_TRUE(Contains(doc, "<!DOCTYPE html>"));
        EXPECT_TRUE(Contains(doc, "<script type=\"application/json\" id=\"mortalsc-manifest\">"));
        EXPECT_TRUE(Contains(doc, "window.__mscTemplate = {"));
        EXPECT_TRUE(Contains(doc, "render: function (t)"));
        EXPECT_TRUE(doc.find("window.__mscTemplate = {") < doc.find("window.mortalsc = {}"));
        EXPECT_TRUE(doc.find("id=\"mortalsc-manifest\"") < doc.find("window.__mscTemplate = {"));
        EXPECT_TRUE(Contains(doc, "background:transparent"));
        // Determinism guard ahead of the template's own code (CSS rule in the
        // style sheet, script before the manifest / template script)
        const std::string guardCss(HtmlMotionDeterminismGuardCss());
        EXPECT_TRUE(Contains(doc, guardCss));
        EXPECT_TRUE(Contains(doc, HtmlMotionDeterminismGuardScript()));
        if (Contains(doc, guardCss)) EXPECT_LT(doc.find(guardCss), doc.find("</style>"));
        if (Contains(doc, HtmlMotionDeterminismGuardScript())) {
            EXPECT_LT(doc.find(HtmlMotionDeterminismGuardScript()), doc.find("id=\"mortalsc-manifest\""));
        }
        // The guard names the forbidden APIs on purpose (it neutralizes them):
        // scan the template's own code without it, each guard exactly once
        std::string authored = doc;
        for (const std::string* g : { &guardCss, &HtmlMotionDeterminismGuardScript() }) {
            const size_t gp = authored.find(*g);
            EXPECT_NE(gp, std::string::npos);
            if (gp != std::string::npos) authored.erase(gp, g->size());
            EXPECT_FALSE(Contains(authored, *g));
        }
        // No external references, no clocks, no CSS animations / transitions
        for (const char* bad : forbidden) {
            if (Contains(authored, bad)) std::cerr << "[v0.14] template " << id << " contains forbidden token: " << bad << "\n";
            EXPECT_FALSE(Contains(authored, bad));
        }
        // Font families are system fonts only
        {
            std::string fonts;
            size_t p = 0;
            while ((p = doc.find("font-family:", p)) != std::string::npos) {
                const size_t e = doc.find(';', p);
                fonts += doc.substr(p, e == std::string::npos ? std::string::npos : e - p) + "\n";
                p = e == std::string::npos ? doc.size() : e;
            }
            EXPECT_FALSE(fonts.empty());
            EXPECT_FALSE(Contains(fonts, "@"));
            // Every quoted family name is one of the allowed system fonts
            size_t q = 0;
            while ((q = fonts.find('"', q)) != std::string::npos) {
                const size_t q2 = fonts.find('"', q + 1);
                if (q2 == std::string::npos) break;
                const std::string family = fonts.substr(q, q2 - q + 1);
                bool ok = false;
                for (const auto& f : allowedFonts) {
                    if (Contains(family, f)) ok = true;
                }
                if (!ok) std::cerr << "[v0.14] template " << id << " uses a non-system font: " << family << "\n";
                EXPECT_TRUE(ok);
                q = q2 + 1;
            }
        }
        // Every declared element exists in the document with its type
        for (const auto& e : t.elements) {
            EXPECT_TRUE(Contains(doc, "data-el=\"" + e.id + "\""));
            EXPECT_TRUE(Contains(doc, std::string("data-type=\"") + ToString(e.type) + "\""));
        }
        // Embedded manifest == C++ table
        const std::string manifestText = HtmlMotionTemplateManifestJson(id);
        EXPECT_FALSE(manifestText.empty());
        EXPECT_TRUE(Contains(doc, manifestText));   // the document embeds exactly this text
        JsonValue manifest;
        std::string err;
        EXPECT_TRUE(ParseJson(manifestText, manifest, &err));
        if (!manifest.IsObject()) continue;
        EXPECT_EQ(manifest.GetString("id"), id);
        EXPECT_EQ(manifest.GetString("name"), t.name);
        const JsonValue* params = manifest.Find("params");
        const JsonValue* elements = manifest.Find("elements");
        EXPECT_TRUE(params && params->IsArray());
        EXPECT_TRUE(elements && elements->IsArray());
        if (!params || !elements) continue;
        EXPECT_EQ(params->arrayVal.size(), t.params.size());
        for (size_t i = 0; i < t.params.size() && i < params->arrayVal.size(); ++i) {
            const JsonValue& p = params->arrayVal[i];
            EXPECT_EQ(p.GetString("name"), t.params[i].name);
            EXPECT_EQ(p.GetString("type"), ToString(t.params[i].type));
            EXPECT_EQ(p.GetString("default"), t.params[i].defaultValue);
            EXPECT_EQ(p.GetString("label"), t.params[i].label);
        }
        EXPECT_EQ(elements->arrayVal.size(), t.elements.size());
        for (size_t i = 0; i < t.elements.size() && i < elements->arrayVal.size(); ++i) {
            const JsonValue& e = elements->arrayVal[i];
            EXPECT_EQ(e.GetString("id"), t.elements[i].id);
            EXPECT_EQ(e.GetString("type"), ToString(t.elements[i].type));
            EXPECT_EQ(e.GetString("label"), t.elements[i].label);
        }
    }
}

// ---------------------------------------------------------------------------
// (b) Clip data, edits, sound design
// ---------------------------------------------------------------------------
void TestClipDataAndEdits() {
    ++g_testCases;
    // Identity / defaults
    MotionElementEdit identity{};
    EXPECT_TRUE(identity.IsIdentity());
    EXPECT_TRUE(identity == MotionElementEdit{});
    MotionElementEdit e = identity;
    e.elementId = "title";
    e.hidden = true;
    EXPECT_FALSE(e.IsIdentity());
    e = MotionElementEdit{};
    e.elementId = "title";
    e.scale = 1.0;
    EXPECT_TRUE(e.IsIdentity());
    e.scale = 1.5;
    EXPECT_FALSE(e.IsIdentity());
    e.scale = 1.0;
    e.color = "#FF0000";
    EXPECT_FALSE(e.IsIdentity());
    e.color.clear();
    e.fontWeight = 400;
    EXPECT_FALSE(e.IsIdentity());
    e.fontWeight = 0;
    e.imagePath = "html-motion/a.png";
    EXPECT_FALSE(e.IsIdentity());

    HtmlMotionClipData d = MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList);
    EXPECT_EQ(d.templateId, "bullet-list");
    EXPECT_TRUE(d.IsDefault());
    EXPECT_TRUE(d.edits.empty() && d.params.empty());
    EXPECT_EQ(d.FindEdit("title"), nullptr);
    EXPECT_NEAR(d.cameraSlotRect.left, 0.70, 1e-12);
    EXPECT_NEAR(d.cameraSlotRect.top, 0.66, 1e-12);
    EXPECT_NEAR(d.cameraSlotRect.width, 0.24, 1e-12);
    EXPECT_NEAR(d.cameraSlotRect.height, 0.28, 1e-12);
    EXPECT_NEAR(d.slotCornerRadius, 0.08, 1e-12);
    d.params["title"] = "X";
    EXPECT_FALSE(d.IsDefault());
    d.params.clear();
    d.audioGain = 0.5;
    EXPECT_FALSE(d.IsDefault());
    d.audioGain = 1.0;
    d.showCameraSlot = true;
    EXPECT_FALSE(d.IsDefault());
    d.showCameraSlot = false;
    EXPECT_TRUE(d.IsDefault());

    // Parameter resolution
    const HtmlMotionTemplateInfo& tpl = GetHtmlMotionTemplateInfo(HtmlMotionTemplateId::BulletList);
    d.params["title"] = "自定义";
    d.params["items"] = "a\nb";
    std::map<std::string, std::string> resolved = ResolveHtmlMotionParams(d, tpl);
    EXPECT_EQ(resolved.size(), tpl.params.size());
    EXPECT_EQ(resolved["title"], std::string("自定义"));
    EXPECT_EQ(resolved["items"], std::string("a\nb"));
    EXPECT_EQ(resolved["accent"], std::string("#34D399"));   // default kept
    // SplitMotionLines trims and drops blank lines
    const std::vector<std::string> lines = SplitMotionLines("  a \r\n\n b\r\nc  ");
    EXPECT_EQ(lines.size(), size_t(3));
    EXPECT_EQ(lines[0], std::string("a"));
    EXPECT_EQ(lines[1], std::string("b"));
    EXPECT_EQ(lines[2], std::string("c"));
    EXPECT_TRUE(SplitMotionLines(" \n ").empty());

    // Parameter validation
    std::string why;
    const MotionParamDecl* titleDecl = FindMotionParamDecl(tpl, "title");
    const MotionParamDecl* accentDecl = FindMotionParamDecl(tpl, "accent");
    const MotionParamDecl* itemsDecl = FindMotionParamDecl(tpl, "items");
    EXPECT_TRUE(titleDecl && accentDecl && itemsDecl);
    EXPECT_TRUE(IsValidMotionParamValue(*titleDecl, "任意文本 with ünïcode", &why));
    EXPECT_FALSE(IsValidMotionParamValue(*titleDecl, std::string("a\rb", 3), &why));
    EXPECT_TRUE(Contains(why, "控制字符"));
    EXPECT_FALSE(IsValidMotionParamValue(*titleDecl, std::string(401, 'x'), &why));
    EXPECT_TRUE(Contains(why, "过长"));
    EXPECT_TRUE(IsValidMotionParamValue(*titleDecl, std::string(400, 'x'), &why));
    EXPECT_TRUE(IsValidHtmlMotionColor("#5B8CFF"));
    EXPECT_FALSE(IsValidHtmlMotionColor("5B8CFF"));
    EXPECT_FALSE(IsValidHtmlMotionColor("#5B8CF"));
    EXPECT_FALSE(IsValidHtmlMotionColor("#5B8CFGG"));
    EXPECT_FALSE(IsValidHtmlMotionColor("#5B8CFF00"));   // no alpha channel for HTML motion colours
    // v0.13 subtitle colours (subtitle_track.h) keep their own validator: #RRGGBB or #RRGGBBAA.
    EXPECT_TRUE(IsValidHexColor("#5B8CFF"));
    EXPECT_TRUE(IsValidHexColor("#5B8CFF00"));
    EXPECT_FALSE(IsValidHexColor("#5B8CF"));
    EXPECT_FALSE(IsValidMotionParamValue(*accentDecl, "red", &why));
    EXPECT_TRUE(Contains(why, "#RRGGBB"));
    EXPECT_FALSE(IsValidMotionParamValue(*itemsDecl, "\n \n", &why));
    EXPECT_TRUE(Contains(why, "至少需要一行"));
    EXPECT_FALSE(IsValidMotionParamValue(*itemsDecl, "1\n2\n3\n4\n5", &why));   // bullet-list caps at 4
    EXPECT_TRUE(Contains(why, "上限"));
    EXPECT_TRUE(IsValidMotionParamValue(*itemsDecl, "1\n2\n3\n4", &why));
    EXPECT_FALSE(IsValidMotionParamValue(*itemsDecl, "1\n\x01", &why));
    EXPECT_TRUE(IsValidMotionParamValue(*itemsDecl, "1\t2", &why));
    const HtmlMotionTemplateInfo& codeTpl = GetHtmlMotionTemplateInfo(HtmlMotionTemplateId::CodeExplainer);
    const MotionParamDecl* codeDecl = FindMotionParamDecl(codeTpl, "code");
    EXPECT_TRUE(IsValidMotionParamValue(*codeDecl, "1\n2\n3\n4\n5\n6", &why));
    EXPECT_FALSE(IsValidMotionParamValue(*codeDecl, "1\n2\n3\n4\n5\n6\n7", &why));
    EXPECT_TRUE(Contains(why, "最多 6 行"));
    // Per-template row caps (0 = global cap)
    EXPECT_EQ(itemsDecl->maxLines, size_t(4));
    EXPECT_EQ(codeDecl->maxLines, size_t(6));
    EXPECT_EQ(titleDecl->maxLines, size_t(0));
    EXPECT_EQ(accentDecl->maxLines, size_t(0));
    EXPECT_LE(kHtmlMotionMaxLines, size_t(8));
    // Empty values are allowed for Text / Color only through the setters (they reset)
    EXPECT_FALSE(IsValidMotionParamValue(*accentDecl, "", &why));

    // Template table is never mutated by edits (template integrity)
    const std::vector<HtmlMotionTemplateInfo> tableBefore = HtmlMotionTemplates();
    const std::string docBefore = HtmlMotionTemplateDocument("bullet-list");

    EditTimeline base = PaperTimeline(10.0);
    // Auto id / auto track
    Result<EditTimeline> r1 = AddHtmlMotionOverlay(base, MakeOverlay("", 1.0, 2.0, -1));
    EXPECT_TRUE(r1.Ok());
    EXPECT_EQ(r1.value.htmlMotion.overlays.size(), size_t(1));
    EXPECT_EQ(r1.value.htmlMotion.overlays[0].id, std::string("hclip-1"));
    EXPECT_EQ(r1.value.htmlMotion.overlays[0].track, 0);
    EXPECT_EQ(MakeUniqueHtmlMotionClipId(r1.value), std::string("hclip-2"));
    {
        // v0.13 subtitle cue ids are reserved like every other clip id
        EditTimeline t = r1.value;
        SubtitleCue cue{};
        cue.id = "hclip-2";
        cue.start100ns = S(1.0);
        cue.end100ns = S(2.0);
        cue.primaryText = "cue";
        t.subtitles.cues.push_back(cue);
        t.subtitles.Sort();
        EXPECT_EQ(MakeUniqueHtmlMotionClipId(t), std::string("hclip-3"));
    }
    HtmlMotionClip second = MakeOverlay("", 0.0, 3.0, -1);
    second.data.templateId.clear();   // empty template -> chapter-opener default
    Result<EditTimeline> r2 = AddHtmlMotionOverlay(r1.value, second);
    EXPECT_TRUE(r2.Ok());
    EXPECT_EQ(FindOverlay(r2.value, "hclip-2")->track, 1);    // lane 0 busy
    EXPECT_EQ(FindOverlay(r2.value, "hclip-2")->data.templateId, std::string("chapter-opener"));
    Result<EditTimeline> r3 = AddHtmlMotionOverlay(r2.value, MakeOverlay("", 2.0, 1.0, -1));
    EXPECT_EQ(FindOverlay(r3.value, "hclip-3")->track, 1);    // every lane busy -> last lane
    Result<EditTimeline> r4 = AddHtmlMotionOverlay(r3.value, MakeOverlay("", 5.0, 1.0, -1));
    EXPECT_EQ(FindOverlay(r4.value, "hclip-4")->track, 0);    // free again
    EXPECT_EQ(r4.value.htmlMotion.MaxTrackInUse(), 1);
    EXPECT_EQ(FindOverlay(r4.value, "hclip-1")->track, 0);
    // Sorted (track, start, duration desc, id): lane 0 first, then lane 1
    EXPECT_EQ(r4.value.htmlMotion.overlays[0].id, std::string("hclip-1"));
    EXPECT_EQ(r4.value.htmlMotion.overlays[1].id, std::string("hclip-4"));
    EXPECT_EQ(r4.value.htmlMotion.overlays[2].id, std::string("hclip-2"));
    EXPECT_EQ(r4.value.htmlMotion.overlays[3].id, std::string("hclip-3"));
    // Duplicate id with a main-track clip / an overlay is rejected
    EXPECT_FALSE(AddHtmlMotionOverlay(base, MakeOverlay("clip-1", 0.0, 1.0)).Ok());
    EXPECT_FALSE(AddHtmlMotionOverlay(r1.value, MakeOverlay("hclip-1", 0.0, 1.0)).Ok());
    // Remove / update
    Result<EditTimeline> rm = RemoveHtmlMotionOverlay(r4.value, "hclip-3");
    EXPECT_TRUE(rm.Ok());
    EXPECT_EQ(rm.value.htmlMotion.overlays.size(), size_t(3));
    EXPECT_FALSE(RemoveHtmlMotionOverlay(rm.value, "hclip-3").Ok());
    HtmlMotionClip upd = *FindOverlay(rm.value, "hclip-1");
    upd.label = "要点";
    upd.opacity = 0.5;
    upd.track = 1;
    Result<EditTimeline> up = UpdateHtmlMotionOverlay(rm.value, upd);
    EXPECT_TRUE(up.Ok());
    EXPECT_EQ(FindOverlay(up.value, "hclip-1")->label, std::string("要点"));
    EXPECT_NEAR(FindOverlay(up.value, "hclip-1")->opacity, 0.5, 1e-12);
    EXPECT_EQ(FindOverlay(up.value, "hclip-1")->track, 1);
    HtmlMotionClip missing = upd;
    missing.id = "hclip-none";
    EXPECT_FALSE(UpdateHtmlMotionOverlay(rm.value, missing).Ok());
    // Update drops identity edits
    HtmlMotionClip withIdentity = *FindOverlay(up.value, "hclip-1");
    MotionElementEdit idEdit{};
    idEdit.elementId = "title";
    withIdentity.data.edits = {idEdit};
    Result<EditTimeline> up2 = UpdateHtmlMotionOverlay(up.value, withIdentity);
    EXPECT_TRUE(up2.Ok());
    EXPECT_TRUE(FindOverlay(up2.value, "hclip-1")->data.edits.empty());

    // Parameters on a clean single-overlay timeline
    EditTimeline tl = AddHtmlMotionOverlay(base, MakeOverlay("hclip-1", 1.0, 2.0)).value;
    Result<EditTimeline> p1 = SetHtmlMotionParam(tl, "hclip-1", "title", "新标题");
    EXPECT_TRUE(p1.Ok());
    EXPECT_EQ(FindOverlay(p1.value, "hclip-1")->data.params.at("title"), std::string("新标题"));
    EXPECT_FALSE(FindOverlay(p1.value, "hclip-1")->data.IsDefault());
    // Setting the default value erases the override
    Result<EditTimeline> p2 = SetHtmlMotionParam(p1.value, "hclip-1", "title", "要点速览");
    EXPECT_TRUE(p2.Ok());
    EXPECT_TRUE(FindOverlay(p2.value, "hclip-1")->data.params.empty());
    // Empty value erases the override
    Result<EditTimeline> p3 = SetHtmlMotionParam(p1.value, "hclip-1", "title", "");
    EXPECT_TRUE(p3.Ok());
    EXPECT_TRUE(FindOverlay(p3.value, "hclip-1")->data.params.empty());
    EXPECT_FALSE(SetHtmlMotionParam(tl, "hclip-1", "nope", "x").Ok());
    EXPECT_FALSE(SetHtmlMotionParam(tl, "hclip-1", "accent", "red").Ok());
    EXPECT_FALSE(SetHtmlMotionParam(tl, "hclip-1", "items", "1\n2\n3\n4\n5").Ok());
    EXPECT_FALSE(SetHtmlMotionParam(tl, "hclip-none", "title", "x").Ok());
    EXPECT_FALSE(SetHtmlMotionParam(tl, "clip-1", "title", "x").Ok());   // media clip has no HTML data

    // Element edits
    MotionElementEdit edit{};
    edit.elementId = "title";
    edit.offsetX = 0.1;
    edit.offsetY = -0.05;
    edit.scale = 1.2;
    edit.rotationDeg = 10.0;
    edit.color = "#FF0000";
    edit.fontWeight = 800;
    Result<EditTimeline> e1 = SetHtmlMotionElementEdit(tl, "hclip-1", edit);
    EXPECT_TRUE(e1.Ok());
    {
        const MotionElementEdit* stored = FindOverlay(e1.value, "hclip-1")->data.FindEdit("title");
        EXPECT_NE(stored, nullptr);
        if (stored) {
            EXPECT_NEAR(stored->offsetX, 0.1, 1e-12);
            EXPECT_NEAR(stored->offsetY, -0.05, 1e-12);
            EXPECT_NEAR(stored->scale, 1.2, 1e-12);
            EXPECT_NEAR(stored->rotationDeg, 10.0, 1e-12);
            EXPECT_EQ(stored->color, std::string("#FF0000"));
            EXPECT_EQ(stored->fontWeight, 800);
            EXPECT_FALSE(stored->hidden);
        }
    }
    // Sorted by element id
    MotionElementEdit cardEdit = MotionElementEdit{};
    cardEdit.elementId = "card";
    cardEdit.hidden = true;
    Result<EditTimeline> e2 = SetHtmlMotionElementEdit(e1.value, "hclip-1", cardEdit);
    EXPECT_TRUE(e2.Ok());
    EXPECT_EQ(FindOverlay(e2.value, "hclip-1")->data.edits.size(), size_t(2));
    EXPECT_EQ(FindOverlay(e2.value, "hclip-1")->data.edits[0].elementId, std::string("card"));
    EXPECT_EQ(FindOverlay(e2.value, "hclip-1")->data.edits[1].elementId, std::string("title"));
    // Identity edit removes the stored edit; other edits survive
    MotionElementEdit reset{};
    reset.elementId = "title";
    Result<EditTimeline> e3 = SetHtmlMotionElementEdit(e2.value, "hclip-1", reset);
    EXPECT_TRUE(e3.Ok());
    EXPECT_EQ(FindOverlay(e3.value, "hclip-1")->data.edits.size(), size_t(1));
    EXPECT_EQ(FindOverlay(e3.value, "hclip-1")->data.edits[0].elementId, std::string("card"));
    // Invalid ranges
    auto badEdit = [&](MotionElementEdit b) { return SetHtmlMotionElementEdit(tl, "hclip-1", b); };
    MotionElementEdit b = MotionElementEdit{};
    b.elementId = "title";
    b.offsetX = 2.5;
    EXPECT_FALSE(badEdit(b).Ok());
    b = MotionElementEdit{}; b.elementId = "title"; b.offsetY = -2.5;
    EXPECT_FALSE(badEdit(b).Ok());
    b = MotionElementEdit{}; b.elementId = "title"; b.scale = 0.05;
    EXPECT_FALSE(badEdit(b).Ok());
    b = MotionElementEdit{}; b.elementId = "title"; b.scale = 8.5;
    EXPECT_FALSE(badEdit(b).Ok());
    b = MotionElementEdit{}; b.elementId = "title"; b.rotationDeg = 400.0;
    EXPECT_FALSE(badEdit(b).Ok());
    b = MotionElementEdit{}; b.elementId = "title"; b.color = "blue";
    EXPECT_FALSE(badEdit(b).Ok());
    b = MotionElementEdit{}; b.elementId = "title"; b.fontWeight = 50;
    EXPECT_FALSE(badEdit(b).Ok());
    b = MotionElementEdit{}; b.elementId = "title"; b.fontWeight = 950;
    EXPECT_FALSE(badEdit(b).Ok());
    b = MotionElementEdit{}; b.elementId = "card"; b.fontWeight = 700;
    EXPECT_FALSE(badEdit(b).Ok());                          // validation: weight on a shape? (declared type not checked here, range is)
    b = MotionElementEdit{}; b.elementId = "title"; b.imagePath = "html-motion/a.png";
    EXPECT_FALSE(badEdit(b).Ok());                          // bullet-list has no image slot
    b = MotionElementEdit{}; b.elementId = "nope"; b.hidden = true;
    EXPECT_FALSE(badEdit(b).Ok());
    // Boundary values are accepted
    b = MotionElementEdit{}; b.elementId = "title"; b.offsetX = 2.0; b.offsetY = -2.0; b.scale = 8.0; b.rotationDeg = 360.0;
    b.color = "#AbCdEf"; b.fontWeight = 900;
    EXPECT_TRUE(badEdit(b).Ok());
    b = MotionElementEdit{}; b.elementId = "title"; b.scale = 0.1; b.rotationDeg = -360.0; b.fontWeight = 100;
    EXPECT_TRUE(badEdit(b).Ok());
    // Image slot: code-explainer "image" accepts a package-relative path
    EditTimeline codeTl = AddHtmlMotionOverlay(base, MakeOverlay("hclip-c", 0.0, 2.0, 0, HtmlMotionTemplateId::CodeExplainer)).value;
    MotionElementEdit img{};
    img.elementId = "image";
    img.imagePath = "html-motion/shot.png";
    EXPECT_TRUE(SetHtmlMotionElementEdit(codeTl, "hclip-c", img).Ok());
    img.imagePath = "C:/abs/shot.png";
    EXPECT_FALSE(SetHtmlMotionElementEdit(codeTl, "hclip-c", img).Ok());
    img.imagePath = "html-motion/../shot.png";
    EXPECT_FALSE(SetHtmlMotionElementEdit(codeTl, "hclip-c", img).Ok());
    img.imagePath = "/shot.png";
    EXPECT_FALSE(SetHtmlMotionElementEdit(codeTl, "hclip-c", img).Ok());
    img.imagePath = "html-motion/shot.png";
    img.elementId = "note";
    EXPECT_FALSE(SetHtmlMotionElementEdit(codeTl, "hclip-c", img).Ok());   // text element

    // Camera slot / audio
    NormalizedRect2D rect{0.1, 0.1, 0.3, 0.3};
    Result<EditTimeline> cs = SetHtmlMotionCameraSlot(tl, "hclip-1", true, rect);
    EXPECT_TRUE(cs.Ok());
    EXPECT_TRUE(FindOverlay(cs.value, "hclip-1")->data.showCameraSlot);
    EXPECT_NEAR(FindOverlay(cs.value, "hclip-1")->data.cameraSlotRect.width, 0.3, 1e-12);
    Result<EditTimeline> au = SetHtmlMotionAudio(cs.value, "hclip-1", true, 1.5);
    EXPECT_TRUE(au.Ok());
    EXPECT_TRUE(FindOverlay(au.value, "hclip-1")->data.audioMuted);
    EXPECT_NEAR(FindOverlay(au.value, "hclip-1")->data.audioGain, 1.5, 1e-12);
    EXPECT_FALSE(SetHtmlMotionAudio(tl, "hclip-1", false, 2.5).Ok());
    EXPECT_FALSE(SetHtmlMotionAudio(tl, "hclip-1", false, -0.1).Ok());
    EXPECT_TRUE(SetHtmlMotionAudio(tl, "hclip-1", false, 0.0).Ok());
    EXPECT_FALSE(SetHtmlMotionCameraSlot(tl, "hclip-none", true, rect).Ok());
    // Slot radius / rect through SetHtmlMotionClipData
    HtmlMotionClipData data = *FindHtmlMotionClipData(tl, "hclip-1", nullptr);
    bool isTransition = true;
    EXPECT_NE(FindHtmlMotionClipData(tl, "hclip-1", &isTransition), nullptr);
    EXPECT_FALSE(isTransition);
    EXPECT_EQ(FindHtmlMotionClipData(tl, "clip-1", nullptr), nullptr);
    data.slotCornerRadius = 0.5;
    data.cameraSlotRect = rect;
    Result<EditTimeline> sd = SetHtmlMotionClipData(tl, "hclip-1", data);
    EXPECT_TRUE(sd.Ok());
    EXPECT_NEAR(FindOverlay(sd.value, "hclip-1")->data.slotCornerRadius, 0.5, 1e-12);
    EXPECT_FALSE(SetHtmlMotionClipData(tl, "hclip-none", data).Ok());

    // Split: fades scale with the pieces
    HtmlMotionClip four = MakeOverlay("hclip-s", 0.0, 4.0);
    four.fadeIn100ns = S(1.0);
    four.fadeOut100ns = S(1.0);
    EditTimeline st = AddHtmlMotionOverlay(base, four).value;
    EXPECT_FALSE(SplitHtmlMotionOverlay(st, "hclip-s", S(0.0)).Ok());
    EXPECT_FALSE(SplitHtmlMotionOverlay(st, "hclip-s", S(4.0)).Ok());
    EXPECT_FALSE(SplitHtmlMotionOverlay(st, "hclip-none", S(2.0)).Ok());
    Result<EditTimeline> sp = SplitHtmlMotionOverlay(st, "hclip-s", S(2.5));
    EXPECT_TRUE(sp.Ok());
    EXPECT_EQ(sp.value.htmlMotion.overlays.size(), size_t(2));
    {
        const HtmlMotionClip* left = FindOverlay(sp.value, "hclip-s");
        const HtmlMotionClip* right = FindOverlay(sp.value, "hclip-1");
        EXPECT_NE(left, nullptr);
        EXPECT_NE(right, nullptr);
        if (left && right) {
            EXPECT_EQ(left->start100ns, 0);
            EXPECT_EQ(left->duration100ns, S(2.5));
            EXPECT_EQ(left->fadeIn100ns, S(0.625));
            EXPECT_EQ(left->fadeOut100ns, S(0.625));
            EXPECT_EQ(right->start100ns, S(2.5));
            EXPECT_EQ(right->duration100ns, S(1.5));
            EXPECT_EQ(right->fadeIn100ns, S(0.375));
            EXPECT_EQ(right->fadeOut100ns, S(0.375));
            EXPECT_EQ(right->track, left->track);
            EXPECT_EQ(right->data.templateId, left->data.templateId);
        }
    }

    // Sound design beats
    auto design = [&](HtmlMotionTemplateId t, const std::string& paramName = "", const std::string& paramValue = "") {
        HtmlMotionClipData dd = MakeHtmlMotionClipData(t);
        if (!paramName.empty()) dd.params[paramName] = paramValue;
        return BuildHtmlMotionClipSoundDesign(dd);
    };
    EXPECT_EQ(design(HtmlMotionTemplateId::ChapterOpener).size(), size_t(5));
    EXPECT_EQ(design(HtmlMotionTemplateId::EndingFollow).size(), size_t(6));
    EXPECT_EQ(design(HtmlMotionTemplateId::BulletList).size(), size_t(2 + 2 * 3));    // default 3 lines
    EXPECT_EQ(design(HtmlMotionTemplateId::BulletList, "items", "a\nb").size(), size_t(2 + 2 * 2));
    EXPECT_EQ(design(HtmlMotionTemplateId::BulletList, "items", "a\nb\nc\nd").size(), size_t(2 + 2 * 4));
    EXPECT_EQ(design(HtmlMotionTemplateId::CodeExplainer).size(), size_t(3 + 3 * 3 + 1));
    EXPECT_EQ(design(HtmlMotionTemplateId::CodeExplainer, "code", "x").size(), size_t(3 + 3 * 1 + 1));
    {
        HtmlMotionClipData dd = MakeHtmlMotionClipData(HtmlMotionTemplateId::ChapterOpener);
        dd.audioMuted = true;
        EXPECT_TRUE(BuildHtmlMotionClipSoundDesign(dd).empty());
        dd.audioMuted = false;
        dd.audioGain = 0.0;
        EXPECT_TRUE(BuildHtmlMotionClipSoundDesign(dd).empty());
        dd.audioGain = 2.0;
        const std::vector<SynthEvent> loud = BuildHtmlMotionClipSoundDesign(dd);
        const std::vector<SynthEvent> normal = design(HtmlMotionTemplateId::ChapterOpener);
        EXPECT_EQ(loud.size(), normal.size());
        for (size_t i = 0; i < loud.size() && i < normal.size(); ++i) {
            EXPECT_NEAR(loud[i].gainDb - normal[i].gainDb, 6.0206, 1e-3);   // +6.02 dB at gain 2
            EXPECT_EQ(loud[i].time100ns, normal[i].time100ns);
            EXPECT_EQ(loud[i].kind, normal[i].kind);
            EXPECT_EQ(loud[i].variant, normal[i].variant);
            EXPECT_GT(loud[i].duration100ns, 0);
        }
        // Sorted by time; first beat of the chapter opener at 0 s
        EXPECT_EQ(normal[0].time100ns, 0);
        for (size_t i = 1; i < normal.size(); ++i) EXPECT_GE(normal[i].time100ns, normal[i - 1].time100ns);
    }
    // Timeline events on the output clock; beats past the clip end are dropped
    {
        EditTimeline t2 = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(5.0), S(2.0)).value;
        std::vector<SynthEvent> evs = BuildHtmlMotionSynthEvents(t2);
        EXPECT_EQ(evs.size(), size_t(5));
        EXPECT_EQ(evs[0].time100ns, S(5.0));
        EXPECT_EQ(evs[4].time100ns, S(5.0) + S(1.2));
        HtmlMotionClip shortClip = MakeOverlay("hclip-x", 1.0, 0.5, 0, HtmlMotionTemplateId::ChapterOpener);
        EditTimeline t3 = AddHtmlMotionOverlay(t2, shortClip).value;
        evs = BuildHtmlMotionSynthEvents(t3);
        EXPECT_EQ(evs.size(), size_t(5 + 3));    // 0.00 / 0.15 / 0.30 inside 0.5 s; 0.60 / 1.20 dropped
        EXPECT_EQ(evs[0].time100ns, S(1.0));
        EXPECT_EQ(evs[3].time100ns, S(5.0));
    }
    // The v0.11 loudness cache key covers the sound design of the HTML motion
    // clips (overlay cards and main-track transitions): template, timing,
    // mute, gain and the params that set the beat count invalidate an entry,
    // picture-only edits of the same clips do not.
    {
        const std::vector<std::string> noFiles;
        auto key = [&](const EditTimeline& t) { return BuildTimelineLoudnessCacheKey(t, ".", noFiles); };
        const std::string k0 = key(base);
        EXPECT_EQ(k0.size(), size_t(16));
        EXPECT_EQ(key(base), k0);
        auto differsFrom = [&](const EditTimeline& t2, const std::string& k, const char* what) {
            const std::string kk = key(t2);
            if (kk == k) std::cerr << "[v0.14] loudness key did not change after: " << what << "\n";
            EXPECT_NE(kk, k);
        };
        EditTimeline t = AddHtmlMotionOverlay(base, MakeOverlay("hclip-1", 1.0, 2.0)).value;
        const std::string kOverlay = key(t);
        EXPECT_NE(kOverlay, k0);
        EXPECT_EQ(key(t), kOverlay);
        EditTimeline t2 = t;
        t2.htmlMotion.overlays[0].data.audioMuted = true;
        differsFrom(t2, kOverlay, "overlay audioMuted");
        t2 = t;
        t2.htmlMotion.overlays[0].data.audioGain = 0.5;
        differsFrom(t2, kOverlay, "overlay audioGain");
        t2 = t;
        t2.htmlMotion.overlays[0].start100ns = S(2.0);
        differsFrom(t2, kOverlay, "overlay start");
        t2 = t;
        t2.htmlMotion.overlays[0].duration100ns = S(1.5);
        differsFrom(t2, kOverlay, "overlay duration");
        t2 = t;
        t2.htmlMotion.overlays[0].data.templateId = ToString(HtmlMotionTemplateId::ChapterOpener);
        differsFrom(t2, kOverlay, "overlay template");
        t2 = t;
        t2.htmlMotion.overlays[0].data.params["items"] = "a\nb\nc\nd";   // the beat count follows the line count
        differsFrom(t2, kOverlay, "overlay line count");
        // Picture-only edits keep the key
        t2 = t;
        t2.htmlMotion.overlays[0].opacity = 0.5;
        t2.htmlMotion.overlays[0].fadeOut100ns = S(0.2);
        t2.htmlMotion.overlays[0].track = 1;
        t2.htmlMotion.Sort();
        t2.htmlMotion.overlays[0].data.showCameraSlot = true;
        MotionElementEdit hidden{};
        hidden.elementId = "title";
        hidden.hidden = true;
        t2.htmlMotion.overlays[0].data.edits.push_back(hidden);
        EXPECT_EQ(key(t2), kOverlay);
        // Main-track transition: its clip timing is part of the layout hash
        EditTimeline tm = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(4.0), S(1.5)).value;
        const std::string kTransition = key(tm);
        EXPECT_NE(kTransition, k0);
        size_t mi = 0;
        while (mi < tm.clips.size() && tm.clips[mi].kind != EditClipKind::Motion) ++mi;
        EXPECT_LT(mi, tm.clips.size());
        if (mi < tm.clips.size()) {
            EditTimeline tm2 = tm;
            tm2.clips[mi].htmlMotion.audioMuted = true;
            differsFrom(tm2, kTransition, "transition audioMuted");
            tm2 = tm;
            tm2.clips[mi].htmlMotion.audioGain = 2.0;
            differsFrom(tm2, kTransition, "transition audioGain");
            tm2 = tm;
            tm2.clips[mi].htmlMotion.params["title"] = "x";
            differsFrom(tm2, kTransition, "transition params");
            tm2 = tm;
            tm2.clips[mi].htmlMotion.edits.push_back(hidden);
            EXPECT_EQ(key(tm2), kTransition);
        }
    }

    // Template integrity: table and documents untouched
    EXPECT_EQ(tableBefore.size(), HtmlMotionTemplates().size());
    for (size_t i = 0; i < tableBefore.size(); ++i) {
        EXPECT_EQ(tableBefore[i].name, HtmlMotionTemplates()[i].name);
        EXPECT_EQ(tableBefore[i].params.size(), HtmlMotionTemplates()[i].params.size());
        EXPECT_EQ(tableBefore[i].elements.size(), HtmlMotionTemplates()[i].elements.size());
    }
    EXPECT_EQ(docBefore, HtmlMotionTemplateDocument("bullet-list"));
}

// ---------------------------------------------------------------------------
// (c) Validation + source files
// ---------------------------------------------------------------------------
void TestValidation() {
    ++g_testCases;
    EditTimeline base = PaperTimeline(10.0);
    auto problems = [&](const EditTimeline& t) { return JoinMessages(ValidateEditTimeline(t)); };
    EXPECT_EQ(problems(base), "");
    EditTimeline ok = AddHtmlMotionOverlay(base, MakeOverlay("hclip-1", 1.0, 2.0)).value;
    EXPECT_EQ(problems(ok), "");
    ok = InsertHtmlMotionTransition(ok, HtmlMotionTemplateId::ChapterOpener, S(4.0), S(2.0)).value;
    EXPECT_EQ(problems(ok), "");
    EXPECT_FALSE(IsHtmlMotionIdentity(ok));
    EXPECT_TRUE(IsHtmlMotionIdentity(base));
    EXPECT_EQ(HtmlMotionTransitionCount(ok), size_t(1));
    EXPECT_EQ(HtmlMotionTransitionCount(base), size_t(0));
    EXPECT_EQ(FormatHtmlMotionSummary(base), std::string("HTML 动效 无"));
    EXPECT_EQ(FormatHtmlMotionSummary(ok), std::string("HTML 动效 转场=1 · 叠加=1"));

    auto with = [&](HtmlMotionClip c) {
        EditTimeline t = base;
        t.htmlMotion.overlays.push_back(c);
        return problems(t);
    };
    EXPECT_TRUE(Contains(with(MakeOverlay("hclip-1", 9.0, 2.0)), "超出时间线末尾"));
    EXPECT_TRUE(Contains(with(MakeOverlay("hclip-1", 11.0, 1.0)), "超出时间线末尾"));
    {
        HtmlMotionClip c = MakeOverlay("hclip-1", 1.0, 1.0);
        c.track = 2;
        EXPECT_TRUE(Contains(with(c), "图层索引必须在 [0, 1] 内"));
        c.track = -1;
        EXPECT_TRUE(Contains(with(c), "图层索引必须在 [0, 1] 内"));
    }
    {
        HtmlMotionClip c = MakeOverlay("hclip-1", 1.0, 1.0);
        c.opacity = 1.5;
        EXPECT_TRUE(Contains(with(c), "不透明度必须在 [0, 1] 内"));
        c.opacity = -0.1;
        EXPECT_TRUE(Contains(with(c), "不透明度必须在 [0, 1] 内"));
        c.opacity = 1.0;
        c.fadeIn100ns = S(6.0);
        EXPECT_TRUE(Contains(with(c), "淡入/淡出时长必须在 [0, 5 s] 内"));
        c.fadeIn100ns = 0;
        c.fadeOut100ns = -1;
        EXPECT_TRUE(Contains(with(c), "淡入/淡出时长必须在 [0, 5 s] 内"));
    }
    {
        HtmlMotionClip c = MakeOverlay("hclip-1", 1.0, 0.0);
        EXPECT_TRUE(Contains(with(c), "时长无效"));
        c.duration100ns = S(1.0);
        c.start100ns = -1;
        EXPECT_TRUE(Contains(with(c), "起点不能为负数"));
    }
    // The template's maxDurationSec bounds overlay cards the same way as
    // transitions: validation, Add and Update all reject a longer card
    {
        EditTimeline longBase = PaperTimeline(90.0);
        EXPECT_EQ(problems(longBase), "");
        auto withIn = [&](const EditTimeline& t, HtmlMotionClip c) {
            EditTimeline x = t;
            x.htmlMotion.overlays.push_back(c);
            return problems(x);
        };
        HtmlMotionClip c = MakeOverlay("hclip-1", 0.0, 31.0, 0, HtmlMotionTemplateId::ChapterOpener);   // max 30 s
        EXPECT_TRUE(Contains(withIn(longBase, c), "时长不能超过模板"));
        Result<EditTimeline> add = AddHtmlMotionOverlay(longBase, c);
        EXPECT_FALSE(add.Ok());
        EXPECT_TRUE(Contains(add.error.message, "时长不能超过模板"));
        c.duration100ns = S(30.0);
        Result<EditTimeline> addOk = AddHtmlMotionOverlay(longBase, c);
        EXPECT_TRUE(addOk.Ok());
        EXPECT_EQ(problems(addOk.value), "");
        HtmlMotionClip longer = addOk.value.htmlMotion.overlays[0];
        longer.duration100ns = S(30.5);
        EXPECT_TRUE(Contains(withIn(longBase, longer), "时长不能超过模板"));
        Result<EditTimeline> upd = UpdateHtmlMotionOverlay(addOk.value, longer);
        EXPECT_FALSE(upd.Ok());
        EXPECT_TRUE(Contains(upd.error.message, "时长不能超过模板"));
        HtmlMotionClip bullet = MakeOverlay("hclip-2", 0.0, 31.0, 1, HtmlMotionTemplateId::BulletList);   // max 60 s
        EXPECT_EQ(problems([&]{ EditTimeline x = addOk.value; x.htmlMotion.overlays.push_back(bullet); return x; }()), "");
        EXPECT_TRUE(AddHtmlMotionOverlay(longBase, bullet).Ok());
    }
    // Main-track transitions get the same ceiling through the timeline
    // validation itself, so a hand-edited file (ParseEditTimelineJson), a
    // data swap (SetHtmlMotionClipData, i.e. the editor's template switch) and
    // the direct validator all reject a transition longer than its template.
    {
        EditTimeline longBase = PaperTimeline(90.0);
        Result<EditTimeline> ins = InsertHtmlMotionTransition(longBase, HtmlMotionTemplateId::BulletList, S(4.0), S(40.0));
        EXPECT_TRUE(ins.Ok());
        EXPECT_EQ(problems(ins.value), "");
        const std::string motionId = [&] {
            for (const auto& c : ins.value.clips) if (c.kind == EditClipKind::Motion) return c.id;
            return std::string();
        }();
        EXPECT_FALSE(motionId.empty());
        // The shared predicate: at the ceiling passes, above it fails, unknown templates pass
        HtmlMotionClipData chapter = MakeHtmlMotionClipData(HtmlMotionTemplateId::ChapterOpener);   // max 30 s
        EXPECT_TRUE(HtmlMotionTemplateMaxDurationProblem(chapter, S(30.0), "x").Ok());
        const ErrorInfo over = HtmlMotionTemplateMaxDurationProblem(chapter, S(30.5), "x");
        EXPECT_FALSE(over.Ok());
        EXPECT_EQ(over.code, ErrorCode::InvalidArgument);
        EXPECT_TRUE(Contains(over.message, "时长不能超过模板"));
        EXPECT_TRUE(Contains(over.message, "30 s"));
        HtmlMotionClipData unknown;
        unknown.templateId = "nope";
        EXPECT_TRUE(HtmlMotionTemplateMaxDurationProblem(unknown, S(1000.0), "x").Ok());
        // A stretched Motion clip (what a hand-edited file carries) is reported against the clip
        EditTimeline stretched = ins.value;
        for (auto& c : stretched.clips) {
            if (c.kind == EditClipKind::Motion) c.duration100ns = S(60.5);
        }
        const std::string stretchedMsg = problems(stretched);
        EXPECT_TRUE(Contains(stretchedMsg, "时长不能超过模板"));
        EXPECT_TRUE(Contains(stretchedMsg, "片段 " + motionId));
        // Switching the 40 s bullet-list transition to chapter-opener (max 30 s) fails ...
        Result<EditTimeline> sw = SetHtmlMotionClipData(ins.value, motionId, chapter);
        EXPECT_FALSE(sw.Ok());
        EXPECT_EQ(sw.error.code, ErrorCode::InvalidArgument);
        EXPECT_TRUE(Contains(sw.error.message, "时长不能超过模板"));
        EXPECT_TRUE(Contains(sw.error.message, motionId));
        // ... while another 60 s template keeps the transition
        Result<EditTimeline> swOk = SetHtmlMotionClipData(ins.value, motionId, MakeHtmlMotionClipData(HtmlMotionTemplateId::CodeExplainer));
        EXPECT_TRUE(swOk.Ok());
        EXPECT_EQ(problems(swOk.value), "");
        EXPECT_EQ(HtmlMotionTransitionCount(swOk.value), size_t(1));
        EXPECT_EQ(swOk.value.clips.size(), ins.value.clips.size());
        EXPECT_TRUE(swOk.value.htmlMotion.overlays.empty());
    }
    EXPECT_TRUE(Contains(with(MakeOverlay("clip-1", 1.0, 1.0)), "ID 重复：clip-1"));
    EXPECT_TRUE(Contains(with(MakeOverlay("", 1.0, 1.0)), "ID 不能为空"));
    {
        EditTimeline t = base;
        t.htmlMotion.overlays.push_back(MakeOverlay("hclip-1", 0.0, 1.0));
        t.htmlMotion.overlays.push_back(MakeOverlay("hclip-1", 2.0, 1.0));
        EXPECT_TRUE(Contains(problems(t), "ID 重复：hclip-1"));
    }
    {
        HtmlMotionClip c = MakeOverlay("hclip-1", 1.0, 1.0);
        c.data.templateId = "bogus";
        EXPECT_TRUE(Contains(with(c), "引用了未知的 HTML 动效模板"));
        c.data.templateId = "bullet-list";
        c.data.params["nope"] = "x";
        EXPECT_TRUE(Contains(with(c), "含未知参数 \"nope\""));
        c.data.params.clear();
        c.data.params["accent"] = "red";
        EXPECT_TRUE(Contains(with(c), "参数 \"accent\" 无效"));
        c.data.params.clear();
        MotionElementEdit ed{};
        ed.elementId = "nope";
        ed.hidden = true;
        c.data.edits = {ed};
        EXPECT_TRUE(Contains(with(c), "含未知元素 \"nope\""));
        c.data.edits.clear();
        ed.elementId = "title";
        ed.hidden = false;
        ed.scale = 0.0;
        c.data.edits = {ed};
        EXPECT_TRUE(Contains(with(c), "缩放必须在 [0.1, 8] 内"));
        c.data.edits.clear();
        ed.scale = 1.0;
        ed.offsetX = 3.0;
        c.data.edits = {ed};
        EXPECT_TRUE(Contains(with(c), "位移超出范围"));
        c.data.edits.clear();
        ed.offsetX = 0.0;
        ed.rotationDeg = 720.0;
        c.data.edits = {ed};
        EXPECT_TRUE(Contains(with(c), "旋转必须在 ±360° 内"));
        c.data.edits.clear();
        ed.rotationDeg = 0.0;
        ed.color = "red";
        c.data.edits = {ed};
        EXPECT_TRUE(Contains(with(c), "颜色必须为 #RRGGBB 格式"));
        c.data.edits.clear();
        ed.color.clear();
        ed.fontWeight = 50;
        c.data.edits = {ed};
        EXPECT_TRUE(Contains(with(c), "字重必须在 100~900 内"));
        c.data.edits.clear();
        ed.fontWeight = 0;
        ed.imagePath = "html-motion/a.png";
        c.data.edits = {ed};
        EXPECT_TRUE(Contains(with(c), "不是可替换的图片位"));
        c.data.edits.clear();
        c.data.audioGain = 3.0;
        EXPECT_TRUE(Contains(with(c), "音频增益必须在 [0, 2] 内"));
        c.data.audioGain = 1.0;
        c.data.slotCornerRadius = 1.5;
        EXPECT_TRUE(Contains(with(c), "圆角必须在 [0, 1] 内"));
        c.data.slotCornerRadius = 0.08;
        c.data.cameraSlotRect.width = -1.0;
        EXPECT_TRUE(Contains(with(c), "摄像头画面位区域无效"));
    }
    // Motion clip data is validated too (through the main-track path)
    {
        EditTimeline t = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(4.0), S(2.0)).value;
        for (auto& c : t.clips) {
            if (c.kind == EditClipKind::Motion) c.htmlMotion.params["accent"] = "red";
        }
        EXPECT_TRUE(Contains(problems(t), "参数 \"accent\" 无效"));
        EXPECT_TRUE(Contains(problems(t), "片段 "));   // reported against the Motion clip
    }
    // ValidateHtmlMotionClipData / Track direct
    {
        HtmlMotionClipData d = MakeHtmlMotionClipData(HtmlMotionTemplateId::ChapterOpener);
        EXPECT_TRUE(ValidateHtmlMotionClipData(d, "x").empty());
        d.templateId = "nope";
        {
            std::vector<ErrorInfo> p = ValidateHtmlMotionClipData(d, "x");
            EXPECT_EQ(p.size(), size_t(1));
            EXPECT_TRUE(Contains(p[0].message, "未知的 HTML 动效模板"));
            EXPECT_EQ(p[0].code, ErrorCode::InvalidArgument);
        }
        std::vector<ErrorInfo> tp = ValidateHtmlMotionTrack(HtmlMotionTrack{}, 0, {});
        EXPECT_TRUE(tp.empty());
        HtmlMotionTrack tr;
        tr.overlays.push_back(MakeOverlay("hclip-1", 0.0, 1.0));
        tp = ValidateHtmlMotionTrack(tr, 0, {});
        EXPECT_EQ(tp.size(), size_t(1));
        EXPECT_TRUE(Contains(tp[0].message, "所在时间线为空"));
        tp = ValidateHtmlMotionTrack(tr, S(10.0), {"hclip-1"});
        EXPECT_EQ(tp.size(), size_t(1));
        EXPECT_TRUE(Contains(tp[0].message, "ID 重复"));
        EXPECT_EQ(HtmlMotionTransitionCount(base), size_t(0));
    }

    // Source files: HTML motion image slots are checked up front
    TempDir tmp(L"mortalsc_v014_validation");
    const std::string pkg = PathToUtf8(tmp.dir / L"p.mortalsc");
    EXPECT_TRUE(CreateProjectLayout(pkg).Ok());
    fs::create_directories(tmp.dir / L"p.mortalsc" / L"html-motion");
    std::vector<uint8_t> blue = MakeSolidBgra(8, 8, 255, 0, 0);
    EXPECT_TRUE(SaveBgraBufferToPng(blue.data(), 8, 8, pkg + "/html-motion/a.png").Ok());
    EditTimeline t = AddHtmlMotionOverlay(base, MakeOverlay("hclip-c", 0.0, 2.0, 0, HtmlMotionTemplateId::CodeExplainer)).value;
    MotionElementEdit img{};
    img.elementId = "image";
    img.imagePath = "html-motion/a.png";
    t = SetHtmlMotionElementEdit(t, "hclip-c", img).value;
    // (The paper timeline's screen.mp4 is not materialized here; only the image slot is under test.)
    EXPECT_FALSE(Contains(JoinMessages(ValidateEditSourceFiles(t, pkg)), "HTML 动效图片"));
    img.imagePath = "html-motion/gone.png";
    EditTimeline bad = SetHtmlMotionElementEdit(t, "hclip-c", img).value;
    {
        const std::string msg = JoinMessages(ValidateEditSourceFiles(bad, pkg));
        EXPECT_TRUE(Contains(msg, "HTML 动效图片不存在"));
        EXPECT_TRUE(Contains(msg, "gone.png"));
        EXPECT_TRUE(Contains(msg, "hclip-c"));
        EXPECT_TRUE(Contains(msg, "image"));
    }
    // Main-track transition image slot
    HtmlMotionClipData d = MakeHtmlMotionClipData(HtmlMotionTemplateId::EndingFollow);
    img.elementId = "avatar";
    img.imagePath = "html-motion/gone2.png";
    d.edits = {img};
    EditTimeline tr = InsertHtmlMotionTransition(t, HtmlMotionTemplateId::EndingFollow, S(4.0), S(2.0), d).value;
    {
        const std::string msg = JoinMessages(ValidateEditSourceFiles(tr, pkg));
        EXPECT_TRUE(Contains(msg, "HTML 动效图片不存在"));
        EXPECT_TRUE(Contains(msg, "gone2.png"));
    }
}

// ---------------------------------------------------------------------------
// (d) Per-frame evaluation
// ---------------------------------------------------------------------------
void TestEvaluateFrame() {
    ++g_testCases;
    EditTimeline base = PaperTimeline(10.0);
    EvaluatedHtmlMotionFrame none = EvaluateHtmlMotionFrame(base, S(1.0));
    EXPECT_FALSE(none.active);
    EXPECT_FALSE(none.transitionActive);
    EXPECT_TRUE(none.layers.empty());

    EditTimeline tl = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(4.0), S(2.0)).value;
    HtmlMotionClip o = MakeOverlay("hclip-1", 0.0, 3.0);
    o.opacity = 0.5;
    o.fadeIn100ns = S(1.0);
    o.fadeOut100ns = S(1.0);
    tl = AddHtmlMotionOverlay(tl, o).value;
    HtmlMotionClip o2 = MakeOverlay("hclip-2", 0.5, 1.0, 1);
    o2.data.templateId = "code-explainer";
    tl = AddHtmlMotionOverlay(tl, o2).value;
    const EditClip* motion = FindMotionClip(tl);
    EXPECT_NE(motion, nullptr);

    auto smooth = [](double x) { return x <= 0.0 ? 0.0 : x >= 1.0 ? 1.0 : x * x * (3.0 - 2.0 * x); };

    // Fade-in: alpha = opacity * smoothstep(local / fadeIn)
    {
        EvaluatedHtmlMotionFrame f = EvaluateHtmlMotionFrame(tl, S(0.5));
        EXPECT_TRUE(f.active);
        EXPECT_FALSE(f.transitionActive);
        EXPECT_EQ(f.layers.size(), size_t(1));     // hclip-2 starts at 0.5 but its alpha is 0 at local 0
        EXPECT_EQ(f.layers[0].id, std::string("hclip-1"));
        EXPECT_EQ(f.layers[0].track, 0);
        EXPECT_NEAR(f.layers[0].alpha, 0.5 * smooth(0.5), 1e-12);
        EXPECT_NEAR(f.layers[0].localSec, 0.5, 1e-9);
        EXPECT_NEAR(f.layers[0].durationSec, 3.0, 1e-9);
        EXPECT_EQ(f.layers[0].data, &FindOverlay(tl, "hclip-1")->data);
        EXPECT_EQ(f.layers[0].overlay, FindOverlay(tl, "hclip-1"));
        EXPECT_EQ(f.layers[0].transition, nullptr);
    }
    {
        EvaluatedHtmlMotionFrame f = EvaluateHtmlMotionFrame(tl, S(1.2));   // hclip-2: 0.5..1.5 s
        EXPECT_EQ(f.layers.size(), size_t(2));     // hclip-1 (alpha 0.5) + hclip-2 (track 1, past its 0.3 s fade-in)
        EXPECT_EQ(f.layers[0].id, std::string("hclip-1"));
        EXPECT_EQ(f.layers[1].id, std::string("hclip-2"));
        EXPECT_EQ(f.layers[1].track, 1);
        EXPECT_NEAR(f.layers[1].alpha, 1.0, 1e-12);
        EXPECT_NEAR(f.layers[0].alpha, 0.5, 1e-12);
    }
    {
        EvaluatedHtmlMotionFrame f = EvaluateHtmlMotionFrame(tl, S(2.5));
        EXPECT_EQ(f.layers.size(), size_t(1));     // fade-out of hclip-1
        EXPECT_NEAR(f.layers[0].alpha, 0.5 * smooth(0.5), 1e-12);
    }
    // Transition layer first, track -1, alpha 1, opaque flag
    {
        EvaluatedHtmlMotionFrame f = EvaluateHtmlMotionFrame(tl, S(4.5));
        EXPECT_TRUE(f.transitionActive);
        EXPECT_TRUE(f.opaqueTransition);
        EXPECT_EQ(f.layers.size(), size_t(1));
        EXPECT_EQ(f.layers[0].transition, motion);
        EXPECT_EQ(f.layers[0].overlay, nullptr);
        EXPECT_EQ(f.layers[0].track, -1);
        EXPECT_NEAR(f.layers[0].alpha, 1.0, 1e-12);
        EXPECT_NEAR(f.layers[0].localSec, 0.5, 1e-9);
        EXPECT_NEAR(f.layers[0].durationSec, 2.0, 1e-9);
        EXPECT_EQ(f.layers[0].data, &motion->htmlMotion);
        EXPECT_EQ(f.layers[0].templateId, std::string("chapter-opener"));
    }
    // Transition + overlay ordering: transition first
    {
        HtmlMotionClip o3 = MakeOverlay("hclip-3", 4.0, 3.0);
        o3.fadeIn100ns = 0;
        o3.fadeOut100ns = 0;
        EditTimeline t2 = AddHtmlMotionOverlay(tl, o3).value;
        EvaluatedHtmlMotionFrame f = EvaluateHtmlMotionFrame(t2, S(5.0));
        EXPECT_EQ(f.layers.size(), size_t(2));
        EXPECT_TRUE(f.layers[0].transition != nullptr);
        EXPECT_TRUE(f.layers[1].overlay != nullptr);
        // Non-opaque transition template
        EditTimeline t3 = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::BulletList, S(4.0), S(2.0)).value;
        EvaluatedHtmlMotionFrame g = EvaluateHtmlMotionFrame(t3, S(5.0));
        EXPECT_TRUE(g.transitionActive);
        EXPECT_FALSE(g.opaqueTransition);
    }
    // Outside every clip
    {
        EvaluatedHtmlMotionFrame f = EvaluateHtmlMotionFrame(tl, S(7.0));
        EXPECT_FALSE(f.active);
        EXPECT_TRUE(f.layers.empty());
        EvaluatedHtmlMotionFrame end = EvaluateHtmlMotionFrame(tl, S(6.0));   // end exclusive
        EXPECT_FALSE(end.transitionActive);
    }
    // Opacity 0 -> layer skipped -> inactive
    {
        HtmlMotionClip z = MakeOverlay("hclip-z", 1.0, 1.0);
        z.opacity = 0.0;
        z.fadeIn100ns = 0;
        z.fadeOut100ns = 0;
        EditTimeline t2 = AddHtmlMotionOverlay(base, z).value;
        EvaluatedHtmlMotionFrame f = EvaluateHtmlMotionFrame(t2, S(1.5));
        EXPECT_FALSE(f.active);
        EXPECT_TRUE(f.layers.empty());
    }
    // IsHtmlMotionTransitionClip
    EXPECT_TRUE(IsHtmlMotionTransitionClip(*motion));
    EXPECT_FALSE(IsHtmlMotionTransitionClip(tl.clips[0]));
    EXPECT_EQ(ToString(EditClipKind::Motion), std::string("motion"));
    EditClipKind kind{};
    EXPECT_TRUE(ParseEditClipKind("motion", kind));
    EXPECT_EQ(kind, EditClipKind::Motion);
    EXPECT_TRUE(JoinMessages(ValidateEditTimeline(tl)) == "");
}

// ---------------------------------------------------------------------------
// (e) JSON persistence (schema 7)
// ---------------------------------------------------------------------------
void TestJsonPersistence() {
    ++g_testCases;
    // (the htmlMotion block is optional from schema 7 on -- schema 6 is v0.13's subtitles block;
    // the exact version lives in edit_timeline.h)
    EXPECT_GE(kCurrentEditTimelineSchemaVersion, 7);
    EditTimeline base = PaperTimeline(10.0);
    const std::string plain = SerializeEditTimelineJson(base);
    EXPECT_FALSE(Contains(plain, "htmlMotion"));
    EXPECT_FALSE(Contains(plain, "motion\""));   // no motion block either (identity omitted)
    {
        JsonValue root;
        std::string err;
        EXPECT_TRUE(ParseJson(plain, root, &err));
        EXPECT_EQ(root.GetInt("schemaVersion", 0), kCurrentEditTimelineSchemaVersion);
        EXPECT_EQ(root.Find("htmlMotion"), nullptr);
    }

    EditTimeline tl = AddHtmlMotionOverlay(base, MakeOverlay("hclip-1", 1.0, 2.0)).value;
    tl = InsertHtmlMotionTransition(tl, HtmlMotionTemplateId::ChapterOpener, S(4.0), S(2.0)).value;
    const std::string js = SerializeEditTimelineJson(tl);
    const size_t posVisual = js.find("\n  \"visual\":");
    const size_t posHtml = js.find("\n  \"htmlMotion\":");     // top-level block (indent 2)
    EXPECT_NE(posHtml, std::string::npos);
    EXPECT_EQ(posVisual, std::string::npos);       // identity visual block is omitted
    // Top-level keys are serialized in map order: audio, clips, htmlMotion, markers, ...
    const size_t posAudio = js.find("\n  \"audio\":");
    const size_t posClips = js.find("\n  \"clips\":");
    const size_t posMarkers = js.find("\n  \"markers\":");
    EXPECT_NE(posClips, std::string::npos);
    EXPECT_NE(posMarkers, std::string::npos);
    if (posAudio != std::string::npos) EXPECT_GT(posHtml, posAudio);
    EXPECT_GT(posHtml, posClips);
    EXPECT_LT(posHtml, posMarkers);
    {
        JsonValue root;
        std::string err;
        EXPECT_TRUE(ParseJson(js, root, &err));
        const JsonValue* html = root.Find("htmlMotion");
        EXPECT_TRUE(html && html->IsObject());
        if (html) {
            const JsonValue* overlays = html->Find("overlays");
            EXPECT_TRUE(overlays && overlays->IsArray() && overlays->arrayVal.size() == 1);
            if (overlays && overlays->IsArray() && !overlays->arrayVal.empty()) {
                const JsonValue& o = overlays->arrayVal[0];
                EXPECT_EQ(o.GetString("id"), "hclip-1");
                EXPECT_EQ(o.GetInt("start100ns", -1), S(1.0));
                EXPECT_EQ(o.GetInt("duration100ns", -1), S(2.0));
                EXPECT_EQ(o.Find("track"), nullptr);          // track 0 omitted
                EXPECT_EQ(o.Find("opacity"), nullptr);        // 1.0 omitted
                EXPECT_EQ(o.Find("fadeIn100ns"), nullptr);    // default omitted
                const JsonValue* data = o.Find("htmlMotion");
                EXPECT_TRUE(data && data->IsObject());
                if (data) {
                    EXPECT_EQ(data->objectVal.size(), size_t(1));   // identity omitted: template only
                    EXPECT_EQ(data->GetString("template"), "bullet-list");
                }
            }
        }
        const JsonValue* clips = root.Find("clips");
        EXPECT_TRUE(clips && clips->IsArray() && clips->arrayVal.size() == 3);
        if (clips && clips->arrayVal.size() == 3) {
            const JsonValue& c = clips->arrayVal[1];
            EXPECT_EQ(c.GetString("kind"), "motion");
            EXPECT_EQ(c.GetInt("duration100ns", -1), S(2.0));
            EXPECT_TRUE(Contains(c.GetString("label"), "HTML 转场"));
            const JsonValue* data = c.Find("htmlMotion");
            EXPECT_TRUE(data && data->IsObject());
            if (data) EXPECT_EQ(data->GetString("template"), "chapter-opener");
            EXPECT_EQ(clips->arrayVal[0].GetString("kind"), "media");
        }
    }
    // Edit JSON uses "rotation" (not rotationDeg) and omits identity fields
    {
        MotionElementEdit e{};
        e.elementId = "title";
        e.offsetX = 0.1;
        e.scale = 1.5;
        e.rotationDeg = 15.0;
        EditTimeline t2 = SetHtmlMotionElementEdit(tl, "hclip-1", e).value;
        const std::string s2 = SerializeEditTimelineJson(t2);
        EXPECT_TRUE(Contains(s2, "\"rotation\": 15"));
        EXPECT_TRUE(Contains(s2, "\"scale\": 1.5"));
        EXPECT_TRUE(Contains(s2, "\"offsetX\": 0.1"));
        EXPECT_FALSE(Contains(s2, "rotationDeg"));
        EXPECT_FALSE(Contains(s2, "\"hidden\""));
        EXPECT_FALSE(Contains(s2, "\"fontWeight\""));
        EXPECT_FALSE(Contains(s2, "\"image\""));
        e.hidden = true;
        e.color = "#112233";
        e.fontWeight = 700;
        EditTimeline t3 = SetHtmlMotionElementEdit(AddHtmlMotionOverlay(base, MakeOverlay("hclip-1", 1.0, 2.0, 0, HtmlMotionTemplateId::EndingFollow)).value, "hclip-1", e).value;
        // The image slot of the ending card is "avatar" (an image edit on "title" is refused)
        MotionElementEdit badImg{};
        badImg.elementId = "title";
        badImg.imagePath = "html-motion/a.png";
        EXPECT_FALSE(SetHtmlMotionElementEdit(t3, "hclip-1", badImg).Ok());
        MotionElementEdit avatar{};
        avatar.elementId = "avatar";
        avatar.imagePath = "html-motion/a.png";
        t3 = SetHtmlMotionElementEdit(t3, "hclip-1", avatar).value;
        const std::string s3 = SerializeEditTimelineJson(t3);
        EXPECT_TRUE(Contains(s3, "\"hidden\": true"));
        EXPECT_TRUE(Contains(s3, "\"color\": \"#112233\""));
        EXPECT_TRUE(Contains(s3, "\"fontWeight\": 700"));
        EXPECT_TRUE(Contains(s3, "\"image\": \"html-motion/a.png\""));
        // Params / camera slot / slot rect / audio
        HtmlMotionClipData d = *FindHtmlMotionClipData(t3, "hclip-1");
        d.params["title"] = "T";
        d.showCameraSlot = true;
        d.cameraSlotRect = NormalizedRect2D{0.1, 0.2, 0.3, 0.4};
        d.slotCornerRadius = 0.5;
        d.audioMuted = true;
        d.audioGain = 1.5;
        EditTimeline t4 = SetHtmlMotionClipData(t3, "hclip-1", d).value;
        const std::string s4 = SerializeEditTimelineJson(t4);
        EXPECT_TRUE(Contains(s4, "\"params\": {"));
        EXPECT_TRUE(Contains(s4, "\"title\": \"T\""));
        EXPECT_TRUE(Contains(s4, "\"cameraSlot\": true"));
        EXPECT_TRUE(Contains(s4, "\"slotRect\": {"));
        EXPECT_TRUE(Contains(s4, "\"width\": 0.3"));
        EXPECT_TRUE(Contains(s4, "\"slotRadius\": 0.5"));
        EXPECT_TRUE(Contains(s4, "\"audioMuted\": true"));
        EXPECT_TRUE(Contains(s4, "\"audioGain\": 1.5"));
        // Overlay timing fields
        HtmlMotionClip c = *FindOverlay(t4, "hclip-1");
        c.track = 1;
        c.opacity = 0.7;
        c.fadeIn100ns = S(0.1);
        c.fadeOut100ns = 0;
        c.label = "叠加";
        EditTimeline t5 = UpdateHtmlMotionOverlay(t4, c).value;
        const std::string s5 = SerializeEditTimelineJson(t5);
        EXPECT_TRUE(Contains(s5, "\"track\": 1"));
        EXPECT_TRUE(Contains(s5, "\"opacity\": 0.7"));
        EXPECT_TRUE(Contains(s5, "\"fadeIn100ns\": 1000000"));
        EXPECT_TRUE(Contains(s5, "\"fadeOut100ns\": 0"));
        EXPECT_TRUE(Contains(s5, "\"label\": \"叠加\""));
    }

    // File round trip: byte-stable
    TempDir tmp(L"mortalsc_v014_json");
    const std::string pkg = PathToUtf8(tmp.dir / L"p.mortalsc");
    EXPECT_TRUE(CreateProjectLayout(pkg).Ok());
    EXPECT_TRUE(SaveEditTimeline(pkg, tl).Ok());
    {
        Result<EditTimeline> back = LoadEditTimeline(pkg);
        EXPECT_TRUE(back.Ok());
        EXPECT_EQ(SerializeEditTimelineJson(back.value), js);
        EXPECT_EQ(back.value.htmlMotion.overlays.size(), size_t(1));
        EXPECT_EQ(HtmlMotionTransitionCount(back.value), size_t(1));
        EXPECT_FALSE(back.value.derivedFromLegacyProject);
        EXPECT_EQ(back.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        const std::vector<uint8_t> file = [&] { std::vector<uint8_t> b; ReadFileBytes(PathFromUtf8(EditTimelinePathUtf8(pkg)), b); return b; }();
        const std::string fileText(file.begin(), file.end());
        EXPECT_TRUE(Contains(fileText, "\"htmlMotion\""));
        EXPECT_TRUE(Contains(fileText, "\"kind\": \"motion\""));
    }

    // A hand-edited file whose transition outruns its template (a 40 s
    // bullet-list re-labelled chapter-opener, max 30 s) is rejected on load,
    // and an over-ceiling transition is never written by save.
    {
        EditTimeline tl40 = InsertHtmlMotionTransition(PaperTimeline(90.0), HtmlMotionTemplateId::BulletList, S(4.0), S(40.0)).value;
        const std::string js40 = SerializeEditTimelineJson(tl40);
        EXPECT_TRUE(Contains(js40, "\"template\": \"bullet-list\""));
        const std::string handEdited = ReplaceFirst(js40, "\"template\": \"bullet-list\"", "\"template\": \"chapter-opener\"");
        EXPECT_NE(handEdited, js40);
        Result<EditTimeline> rejected = ParseEditTimelineJson(handEdited);
        EXPECT_FALSE(rejected.Ok());
        EXPECT_EQ(rejected.error.code, ErrorCode::InvalidArgument);
        EXPECT_TRUE(Contains(rejected.error.message, "edit_timeline.json 内容无效"));
        EXPECT_TRUE(Contains(rejected.error.message, "时长不能超过模板"));
        TempDir tmpCeiling(L"mortalsc_v014_json_ceiling");
        const std::string pkgCeiling = PathToUtf8(tmpCeiling.dir / L"p.mortalsc");
        EXPECT_TRUE(CreateProjectLayout(pkgCeiling).Ok());
        EditTimeline stretched = tl40;
        for (auto& c : stretched.clips) {
            if (c.kind == EditClipKind::Motion) c.duration100ns = S(60.5);
        }
        const ErrorInfo saveErr = SaveEditTimeline(pkgCeiling, stretched, false);
        EXPECT_FALSE(saveErr.Ok());
        EXPECT_TRUE(Contains(saveErr.message, "时间线无效，拒绝保存"));
        EXPECT_TRUE(Contains(saveErr.message, "时长不能超过模板"));
        EXPECT_FALSE(HasEditTimelineFile(pkgCeiling));
    }

    // Schema 1..(current-1) upgrade: htmlMotion preserved when present, empty when absent; byte-identical re-save
    auto reschema = [](std::string text, int64_t version) {
        const std::string from = "\"schemaVersion\": " + std::to_string(kCurrentEditTimelineSchemaVersion);
        EXPECT_TRUE(Contains(text, from));
        return ReplaceFirst(text, from, "\"schemaVersion\": " + std::to_string(version));
    };
    for (int64_t v = 1; v < kCurrentEditTimelineSchemaVersion; ++v) {
        Result<EditTimeline> up = ParseEditTimelineJson(reschema(plain, v));
        EXPECT_TRUE(up.Ok());
        EXPECT_EQ(up.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_TRUE(IsHtmlMotionIdentity(up.value));
        EXPECT_TRUE(up.value.htmlMotion.overlays.empty());
        // Byte-identical apart from the version number
        EXPECT_EQ(SerializeEditTimelineJson(up.value), plain);
        // An older-schema file carrying htmlMotion keeps it (the key is optional on every version)
        Result<EditTimeline> up2 = ParseEditTimelineJson(reschema(js, v));
        EXPECT_TRUE(up2.Ok());
        EXPECT_EQ(up2.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_EQ(up2.value.htmlMotion.overlays.size(), size_t(1));
        EXPECT_EQ(HtmlMotionTransitionCount(up2.value), size_t(1));
    }
    // v0.13 (schema 6) files: the `subtitles` block is preserved, the HTML motion track starts empty and the
    // file re-saves at the current version with `subtitles` still present and `htmlMotion` still omitted.
    // A current-schema file carrying both blocks round-trips them (the JSON object keeps its alphabetical
    // key order, so `htmlMotion` precedes `subtitles`).
    {
        EditTimeline v13 = base;
        SubtitleCue cue;
        cue.id = "cue-1";
        cue.start100ns = S(0.5);
        cue.end100ns = S(2.5);
        cue.primaryText = "v0.13 subtitle";
        cue.secondaryText = "v0.13 subtitle";
        v13.subtitles.cues.push_back(cue);
        const std::string withSubs = SerializeEditTimelineJson(v13);
        EXPECT_TRUE(Contains(withSubs, "\"subtitles\""));
        EXPECT_FALSE(Contains(withSubs, "\"htmlMotion\""));
        Result<EditTimeline> up6 = ParseEditTimelineJson(reschema(withSubs, 6));
        EXPECT_TRUE(up6.Ok());
        if (!up6.Ok()) std::cerr << "[v0.14] schema-6 parse failed: " << up6.error.message << std::endl;
        EXPECT_EQ(up6.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_EQ(up6.value.subtitles.cues.size(), size_t(1));
        EXPECT_EQ(up6.value.subtitles.cues[0].primaryText, "v0.13 subtitle");
        EXPECT_TRUE(IsHtmlMotionIdentity(up6.value));
        EXPECT_EQ(SerializeEditTimelineJson(up6.value), withSubs);
        EditTimeline both = AddHtmlMotionOverlay(v13, MakeOverlay("hclip-1", 1.0, 2.0)).value;
        const std::string bothJs = SerializeEditTimelineJson(both);
        const size_t subPos = bothJs.find("\"subtitles\"");
        const size_t htmlPos = bothJs.find("\"htmlMotion\"");
        EXPECT_TRUE(subPos != std::string::npos && htmlPos != std::string::npos && htmlPos < subPos);
        Result<EditTimeline> bothBack = ParseEditTimelineJson(bothJs);
        EXPECT_TRUE(bothBack.Ok());
        EXPECT_EQ(bothBack.value.subtitles.cues.size(), size_t(1));
        EXPECT_EQ(bothBack.value.htmlMotion.overlays.size(), size_t(1));
        EXPECT_EQ(SerializeEditTimelineJson(bothBack.value), bothJs);
    }
    // A newer schema is rejected
    {
        Result<EditTimeline> future = ParseEditTimelineJson(reschema(plain, kCurrentEditTimelineSchemaVersion + 1));
        EXPECT_FALSE(future.Ok());
        EXPECT_EQ(future.error.code, ErrorCode::SchemaUnsupported);
        EXPECT_TRUE(Contains(future.error.message, "高于本客户端支持的版本"));
        EditTimeline t7 = base;
        t7.schemaVersion = kCurrentEditTimelineSchemaVersion + 1;
        ErrorInfo saveErr = SaveEditTimeline(pkg, t7);
        EXPECT_FALSE(saveErr.Ok());
        EXPECT_TRUE(Contains(saveErr.message, "高于"));
        t7.schemaVersion = 5;
        saveErr = SaveEditTimeline(pkg, t7);
        EXPECT_FALSE(saveErr.Ok());
        EXPECT_TRUE(Contains(saveErr.message, "必须为 " + std::to_string(kCurrentEditTimelineSchemaVersion)));
        // A schema 0 / missing version is rejected
        Result<EditTimeline> zero = ParseEditTimelineJson(reschema(plain, 0));
        EXPECT_FALSE(zero.Ok());
    }

    // Malformed htmlMotion blocks (the JSON parser reports, nothing is coerced)
    {
        JsonValue root;
        std::string err;
        EXPECT_TRUE(ParseJson(js, root, &err));
        auto serialize = [&]() { return SerializeJson(root, 2); };
        auto expectFail = [&](const std::string& needle) {
            Result<EditTimeline> r = ParseEditTimelineJson(serialize());
            if (r.Ok()) std::cerr << "[v0.14] expected failure '" << needle << "' but parsed OK\n";
            EXPECT_FALSE(r.Ok());
            if (!r.Ok() && !Contains(r.error.message, needle)) {
                std::cerr << "[v0.14] expected '" << needle << "' got: " << r.error.message << "\n";
            }
            EXPECT_TRUE(Contains(r.error.message, needle));
        };
        EXPECT_TRUE(ParseEditTimelineJson(serialize()).Ok());
        const JsonValue htmlBackup = *root.Find("htmlMotion");
        const JsonValue clipsBackup = *root.Find("clips");
        // Builds {"overlays":[{id, htmlMotion}]} from the given clip data
        auto overlaysWith = [](const std::string& id, JsonValue data) {
            JsonValue item = JsonValue::MakeObject();
            if (!id.empty()) item["id"] = JsonValue::MakeString(id);
            item["start100ns"] = JsonValue::MakeNumber(0);
            item["duration100ns"] = JsonValue::MakeNumber(10000000);   // 1 s inside the 10 s paper timeline
            item["htmlMotion"] = std::move(data);
            JsonValue arr = JsonValue::MakeArray();
            arr.Push(std::move(item));
            JsonValue o = JsonValue::MakeObject();
            o["overlays"] = std::move(arr);
            return o;
        };
        auto bulletData = []() { return HtmlMotionClipDataToJson(MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList)); };

        // Top-level htmlMotion not an object
        root["htmlMotion"] = JsonValue::MakeNumber(42);
        expectFail("htmlMotion 字段必须是对象");
        root.objectVal.erase("htmlMotion");
        EXPECT_TRUE(ParseEditTimelineJson(serialize()).Ok());   // absent = empty track
        root["htmlMotion"] = JsonValue::MakeArray();
        expectFail("htmlMotion 字段必须是对象");
        // overlays not an array / overlay not an object
        {
            JsonValue o = JsonValue::MakeObject();
            o["overlays"] = JsonValue::MakeString("x");
            root["htmlMotion"] = std::move(o);
            expectFail("htmlMotion.overlays 必须为数组");
        }
        {
            JsonValue o = JsonValue::MakeObject();
            JsonValue arr = JsonValue::MakeArray();
            arr.Push(JsonValue::MakeNumber(1));
            o["overlays"] = std::move(arr);
            root["htmlMotion"] = std::move(o);
            expectFail("htmlMotion.overlays 元素必须是对象");
        }
        // overlay without htmlMotion data
        {
            JsonValue o = JsonValue::MakeObject();
            JsonValue item = JsonValue::MakeObject();
            item["id"] = JsonValue::MakeString("hclip-9");
            item["start100ns"] = JsonValue::MakeNumber(0);
            item["duration100ns"] = JsonValue::MakeNumber(10000000);
            JsonValue arr = JsonValue::MakeArray();
            arr.Push(std::move(item));
            o["overlays"] = std::move(arr);
            root["htmlMotion"] = std::move(o);
            expectFail("缺少 htmlMotion 数据");
        }
        // overlay without id
        {
            const JsonValue& first = htmlBackup.Find("overlays")->arrayVal[0];
            root["htmlMotion"] = overlaysWith("", *first.Find("htmlMotion"));
            expectFail("缺少 id");
        }
        // bad timing fields on an overlay
        {
            JsonValue o = overlaysWith("hclip-9", bulletData());
            JsonValue& item = o.FindMutable("overlays")->arrayVal[0];
            item["track"] = JsonValue::MakeString("x");
            root["htmlMotion"] = std::move(o);
            expectFail("字段 'track' 必须为整数");
        }
        {
            JsonValue o = overlaysWith("hclip-9", bulletData());
            JsonValue& item = o.FindMutable("overlays")->arrayVal[0];
            item["opacity"] = JsonValue::MakeString("x");
            root["htmlMotion"] = std::move(o);
            expectFail("字段 'opacity' 必须为有限数值");
        }
        // start / duration: strict integers, never a silent 0 or silent negative clamp
        {
            JsonValue o = overlaysWith("hclip-9", bulletData());
            JsonValue& item = o.FindMutable("overlays")->arrayVal[0];
            item["start100ns"] = JsonValue::MakeString("x");
            root["htmlMotion"] = std::move(o);
            expectFail("字段 'start100ns' 必须为整数");
        }
        {
            JsonValue o = overlaysWith("hclip-9", bulletData());
            JsonValue& item = o.FindMutable("overlays")->arrayVal[0];
            item["duration100ns"] = JsonValue::MakeNumber(1.5);
            root["htmlMotion"] = std::move(o);
            expectFail("字段 'duration100ns' 必须为整数");
        }
        {
            JsonValue o = overlaysWith("hclip-9", bulletData());
            JsonValue& item = o.FindMutable("overlays")->arrayVal[0];
            item["start100ns"] = JsonValue::MakeNumber(-1000000.0);
            root["htmlMotion"] = std::move(o);
            expectFail("起点不能为负数");
        }
        {
            JsonValue o = overlaysWith("hclip-9", bulletData());
            JsonValue& item = o.FindMutable("overlays")->arrayVal[0];
            item["duration100ns"] = JsonValue::MakeNumber(-1000000.0);
            root["htmlMotion"] = std::move(o);
            expectFail("时长无效");
        }
        // data not an object / missing template / unknown template
        root["htmlMotion"] = overlaysWith("hclip-9", JsonValue::MakeString("bullet-list"));
        expectFail("必须是对象");
        root["htmlMotion"] = overlaysWith("hclip-9", JsonValue::MakeObject());
        expectFail("缺少 template");
        {
            HtmlMotionClipData d = MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList);
            d.templateId = "bogus";
            root["htmlMotion"] = overlaysWith("hclip-9", HtmlMotionClipDataToJson(d));
            expectFail("引用了未知的 HTML 动效模板");
        }
        // params not an object / value not a string
        {
            JsonValue d = bulletData();
            d["params"] = JsonValue::MakeArray();
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("params 必须为对象");
        }
        {
            JsonValue d = bulletData();
            JsonValue p = JsonValue::MakeObject();
            p["title"] = JsonValue::MakeNumber(1);
            d["params"] = std::move(p);
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("必须为字符串");
        }
        {
            HtmlMotionClipData d = MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList);
            d.params["title"] = std::string("a\x01") + "b";
            root["htmlMotion"] = overlaysWith("hclip-9", HtmlMotionClipDataToJson(d));
            expectFail("参数 \"title\" 无效");
        }
        // edits not an array / entry not an object / missing elementId / unknown element / bad ranges
        {
            JsonValue d = bulletData();
            d["edits"] = JsonValue::MakeObject();
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("edits 必须为数组");
        }
        {
            JsonValue d = bulletData();
            JsonValue edits = JsonValue::MakeArray();
            edits.Push(JsonValue::MakeString("x"));
            d["edits"] = std::move(edits);
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("edits 元素必须是对象");
        }
        {
            JsonValue d = bulletData();
            JsonValue edits = JsonValue::MakeArray();
            edits.Push(JsonValue::MakeObject());
            d["edits"] = std::move(edits);
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("元素编辑缺少 elementId");
        }
        {
            JsonValue d = bulletData();
            JsonValue edits = JsonValue::MakeArray();
            JsonValue ev = JsonValue::MakeObject();
            ev["elementId"] = JsonValue::MakeString("nope");
            edits.Push(std::move(ev));
            d["edits"] = std::move(edits);
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("含未知元素 \"nope\"");
        }
        {
            JsonValue d = bulletData();
            JsonValue edits = JsonValue::MakeArray();
            JsonValue ev = JsonValue::MakeObject();
            ev["elementId"] = JsonValue::MakeString("title");
            ev["scale"] = JsonValue::MakeNumber(0.01);
            edits.Push(std::move(ev));
            d["edits"] = std::move(edits);
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("缩放必须在 [0.1, 8] 内");
        }
        {
            JsonValue d = bulletData();
            JsonValue edits = JsonValue::MakeArray();
            JsonValue ev = JsonValue::MakeObject();
            ev["elementId"] = JsonValue::MakeString("title");
            ev["hidden"] = JsonValue::MakeString("yes");
            edits.Push(std::move(ev));
            d["edits"] = std::move(edits);
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("必须为布尔值");
        }
        {
            JsonValue d = bulletData();
            JsonValue edits = JsonValue::MakeArray();
            JsonValue ev = JsonValue::MakeObject();
            ev["elementId"] = JsonValue::MakeString("title");
            ev["elementId"] = JsonValue::MakeString("title");
            ev["rotation"] = JsonValue::MakeNumber(361);
            edits.Push(std::move(ev));
            d["edits"] = std::move(edits);
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("旋转必须在 ±360° 内");
        }
        // camera slot / audio fields with the wrong type or range
        {
            JsonValue d = bulletData();
            d["cameraSlot"] = JsonValue::MakeString("yes");
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("必须为布尔值");
        }
        {
            JsonValue d = bulletData();
            d["audioGain"] = JsonValue::MakeNumber(2.5);
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("音频增益必须在 [0, 2] 内");
        }
        {
            JsonValue d = bulletData();
            d["slotRadius"] = JsonValue::MakeNumber(-1.0);
            root["htmlMotion"] = overlaysWith("hclip-9", std::move(d));
            expectFail("圆角必须在 [0, 1] 内");
        }
        {
            HtmlMotionClipData dd = MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList);
            dd.cameraSlotRect.width = -1.0;
            root["htmlMotion"] = overlaysWith("hclip-9", HtmlMotionClipDataToJson(dd));
            expectFail("摄像头画面位区域无效");
        }
        // Duplicate overlay ids are rejected by the timeline validation
        {
            HtmlMotionTrack dup;
            dup.overlays.push_back(MakeOverlay("hclip-9", 0.0, 1.0));
            dup.overlays.push_back(MakeOverlay("hclip-9", 2.0, 1.0));
            root["htmlMotion"] = HtmlMotionTrackToJson(dup);
            expectFail("ID 重复：hclip-9");
        }
        // Restore and break the main-track Motion clip
        root["htmlMotion"] = htmlBackup;
        EXPECT_TRUE(ParseEditTimelineJson(serialize()).Ok());
        {
            JsonValue clips = clipsBackup;   // an array
            JsonValue* motionItem = nullptr;
            for (auto& c : clips.arrayVal) {
                if (c.GetString("kind") == "motion") motionItem = &c;
            }
            EXPECT_NE(motionItem, nullptr);
            if (motionItem) {
                const JsonValue motionData = *motionItem->Find("htmlMotion");
                motionItem->objectVal.erase("htmlMotion");
                root["clips"] = std::move(clips);
                expectFail("（motion）缺少 htmlMotion 数据");
                // bad clip data
                JsonValue* clipsNow = root.FindMutable("clips");
                EXPECT_NE(clipsNow, nullptr);
                if (clipsNow) {
                    for (auto& c : clipsNow->arrayVal) {
                        if (c.GetString("kind") == "motion") {
                            JsonValue d = motionData;
                            JsonValue p = JsonValue::MakeObject();
                            p["nope"] = JsonValue::MakeString("x");
                            d["params"] = std::move(p);
                            c["htmlMotion"] = std::move(d);
                        }
                    }
                    expectFail("含未知参数 \"nope\"");
                    // A transition template id is still validated on the main track
                    for (auto& c : clipsNow->arrayVal) {
                        if (c.GetString("kind") == "motion") {
                            c["htmlMotion"] = JsonValue::MakeString("chapter-opener");
                        }
                    }
                    expectFail("必须是对象");
                }
            }
            root["clips"] = clipsBackup;
            EXPECT_TRUE(ParseEditTimelineJson(serialize()).Ok());
        }
    }

    // Motion clip JSON helpers: HtmlMotionClipDataToJson / Parse round trip
    {
        HtmlMotionClipData d = MakeHtmlMotionClipData(HtmlMotionTemplateId::CodeExplainer);
        d.params["code"] = "a\nb";
        MotionElementEdit e{};
        e.elementId = "note";
        e.rotationDeg = -45.0;
        e.fontWeight = 300;
        d.edits = {e};
        d.showCameraSlot = true;
        d.slotCornerRadius = 0.2;
        d.audioGain = 0.3;
        JsonValue j = HtmlMotionClipDataToJson(d);
        EXPECT_EQ(j.GetString("template"), "code-explainer");
        Result<HtmlMotionClipData> back = ParseHtmlMotionClipDataJson(j, "测试");
        EXPECT_TRUE(back.Ok());
        EXPECT_EQ(back.value.templateId, d.templateId);
        EXPECT_EQ(back.value.params, d.params);
        EXPECT_EQ(back.value.edits.size(), size_t(1));
        EXPECT_NEAR(back.value.edits[0].rotationDeg, -45.0, 1e-12);
        EXPECT_EQ(back.value.edits[0].fontWeight, 300);
        EXPECT_TRUE(back.value.showCameraSlot);
        EXPECT_NEAR(back.value.slotCornerRadius, 0.2, 1e-12);
        EXPECT_NEAR(back.value.audioGain, 0.3, 1e-12);
        // Identity edits are dropped on parse
        j = HtmlMotionClipDataToJson(MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList));
        JsonValue edits = JsonValue::MakeArray();
        JsonValue ev = JsonValue::MakeObject();
        ev["elementId"] = JsonValue::MakeString("title");
        edits.Push(std::move(ev));
        j["edits"] = std::move(edits);
        back = ParseHtmlMotionClipDataJson(j, "测试");
        EXPECT_TRUE(back.Ok());
        EXPECT_TRUE(back.value.edits.empty());
        EXPECT_FALSE(ParseHtmlMotionClipDataJson(JsonValue::MakeArray(), "测试").Ok());
        EXPECT_FALSE(ParseHtmlMotionClipDataJson(JsonValue::MakeObject(), "测试").Ok());   // missing template
        // Track helpers
        HtmlMotionTrack track;
        track.overlays.push_back(MakeOverlay("hclip-1", 1.0, 2.0, 1));
        Result<HtmlMotionTrack> tback = ParseHtmlMotionTrackJson(HtmlMotionTrackToJson(track));
        EXPECT_TRUE(tback.Ok());
        EXPECT_EQ(tback.value.overlays.size(), size_t(1));
        EXPECT_EQ(tback.value.overlays[0].track, 1);
        EXPECT_TRUE(JoinMessages(ValidateHtmlMotionTrack(tback.value, S(10.0), {})) == "");
        EXPECT_FALSE(ParseHtmlMotionTrackJson(JsonValue::MakeArray()).Ok());
        EXPECT_EQ(HtmlMotionTrackToJson(HtmlMotionTrack{}).objectVal.size(), size_t(0));
    }
}

// ---------------------------------------------------------------------------
// (f) Chapter transition ripple remap
// ---------------------------------------------------------------------------
void TestTransitionRemap() {
    ++g_testCases;
    EditTimeline base = PaperTimeline(10.0);
    EditMarker m1{};
    m1.id = "m-1";
    m1.timeline100ns = S(2.0);
    EditMarker m2{};
    m2.id = "m-2";
    m2.timeline100ns = S(6.0);
    base.markers = {m2, m1};
    base = AddHtmlMotionOverlay(base, MakeOverlay("hclip-A", 5.0, 3.0, 0)).value;   // 5..8 straddles pos
    base = AddHtmlMotionOverlay(base, MakeOverlay("hclip-B", 1.0, 1.0, 0)).value;   // 1..2 before pos
    base = AddHtmlMotionOverlay(base, MakeOverlay("hclip-C", 6.0, 3.0, 1)).value;   // 6..9 starts at pos
    base = AddHtmlMotionOverlay(base, MakeOverlay("hclip-D", 8.0, 1.0, 1)).value;   // 8..9 after pos
    EXPECT_TRUE(JoinMessages(ValidateEditTimeline(base)) == "");
    EXPECT_EQ(base.markers.size(), size_t(2));
    EXPECT_EQ(base.markers[0].id, std::string("m-1"));   // sorted

    HtmlMotionClipData data;
    data.templateId = "bullet-list";      // overridden by the explicit template argument
    data.params["title"] = "第二章";
    MotionElementEdit idEdit{};
    idEdit.elementId = "title";
    data.edits = {idEdit};                // identity edit dropped
    Result<EditTimeline> ins = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(6.0), S(2.0), data);
    EXPECT_TRUE(ins.Ok());
    if (!ins.Ok()) return;
    EditTimeline tl = ins.value;
    EXPECT_EQ(tl.Duration100ns(), S(12.0));
    EXPECT_EQ(tl.clips.size(), size_t(3));
    EXPECT_EQ(tl.clips[0].id, std::string("clip-1"));
    EXPECT_EQ(tl.clips[0].TimelineEnd100ns(), S(6.0));
    EXPECT_EQ(tl.clips[1].kind, EditClipKind::Motion);
    EXPECT_EQ(tl.clips[1].timelineStart100ns, S(6.0));
    EXPECT_EQ(tl.clips[1].duration100ns, S(2.0));
    EXPECT_EQ(tl.clips[1].TimelineEnd100ns(), S(8.0));
    EXPECT_EQ(tl.clips[2].kind, EditClipKind::Media);
    EXPECT_EQ(tl.clips[2].timelineStart100ns, S(8.0));
    EXPECT_EQ(tl.clips[2].duration100ns, S(4.0));
    EXPECT_EQ(tl.clips[2].sourceIn100ns, S(6.0));     // right part of the split
    EXPECT_EQ(tl.clips[2].sourceOut100ns, S(10.0));
    EXPECT_EQ(tl.clips[1].htmlMotion.templateId, std::string("chapter-opener"));
    EXPECT_EQ(tl.clips[1].htmlMotion.params.at("title"), std::string("第二章"));
    EXPECT_TRUE(tl.clips[1].htmlMotion.edits.empty());
    EXPECT_EQ(tl.clips[1].label, std::string("HTML 转场 · 章节开场卡"));
    EXPECT_NE(tl.clips[1].id, std::string("clip-1"));
    EXPECT_NE(tl.clips[2].id, tl.clips[1].id);
    EXPECT_EQ(tl.ClipAt(S(7.0))->kind, EditClipKind::Motion);
    EXPECT_EQ(tl.ClipAt(S(7.0))->id, tl.clips[1].id);
    EXPECT_EQ(HtmlMotionTransitionCount(tl), size_t(1));
    // Markers: before pos unchanged, at/after pos shift
    EXPECT_EQ(tl.markers.size(), size_t(2));
    EXPECT_EQ(tl.markers[0].timeline100ns, S(2.0));
    EXPECT_EQ(tl.markers[1].timeline100ns, S(8.0));
    // Overlays: start < pos unchanged, end > pos stretched; start >= pos shifted
    EXPECT_EQ(FindOverlay(tl, "hclip-A")->start100ns, S(5.0));
    EXPECT_EQ(FindOverlay(tl, "hclip-A")->duration100ns, S(5.0));     // 5..10
    EXPECT_EQ(FindOverlay(tl, "hclip-A")->End100ns(), S(10.0));
    EXPECT_EQ(FindOverlay(tl, "hclip-B")->start100ns, S(1.0));
    EXPECT_EQ(FindOverlay(tl, "hclip-B")->duration100ns, S(1.0));
    EXPECT_EQ(FindOverlay(tl, "hclip-C")->start100ns, S(8.0));
    EXPECT_EQ(FindOverlay(tl, "hclip-C")->duration100ns, S(3.0));     // 8..11
    EXPECT_EQ(FindOverlay(tl, "hclip-D")->start100ns, S(10.0));
    EXPECT_EQ(FindOverlay(tl, "hclip-D")->duration100ns, S(1.0));
    EXPECT_TRUE(JoinMessages(ValidateEditTimeline(tl)) == "");
    // The transition renders as a chapter opener at its own clip-local time
    {
        EvaluatedHtmlMotionFrame f = EvaluateHtmlMotionFrame(tl, S(6.25));
        EXPECT_TRUE(f.transitionActive);
        EXPECT_NEAR(f.layers[0].localSec, 0.25, 1e-9);
        EXPECT_TRUE(f.layers[0].transition != nullptr);
        EXPECT_EQ(f.layers.size(), size_t(2));     // + hclip-A (stretched over the transition: 5..10)
        EXPECT_EQ(f.layers[1].id, std::string("hclip-A"));
    }

    // Ripple delete removes the transition again; the two media parts stay
    // split (like any clip deletion) and everything else maps back.
    Result<EditTimeline> del = RippleDeleteClip(tl, tl.clips[1].id);
    EXPECT_TRUE(del.Ok());
    EditTimeline back = del.value;
    EXPECT_EQ(back.Duration100ns(), S(10.0));
    EXPECT_EQ(back.clips.size(), size_t(2));
    EXPECT_EQ(back.clips[0].kind, EditClipKind::Media);
    EXPECT_EQ(back.clips[1].kind, EditClipKind::Media);
    EXPECT_EQ(back.clips[0].sourceIn100ns, S(0.0));
    EXPECT_EQ(back.clips[0].sourceOut100ns, S(6.0));
    EXPECT_EQ(back.clips[1].timelineStart100ns, S(6.0));
    EXPECT_EQ(back.clips[1].sourceIn100ns, S(6.0));
    EXPECT_EQ(back.clips[1].sourceOut100ns, S(10.0));
    EXPECT_EQ(HtmlMotionTransitionCount(back), size_t(0));
    EXPECT_EQ(back.markers[1].timeline100ns, S(6.0));
    EXPECT_EQ(FindOverlay(back, "hclip-A")->start100ns, S(5.0));
    EXPECT_EQ(FindOverlay(back, "hclip-A")->duration100ns, S(3.0));
    EXPECT_EQ(FindOverlay(back, "hclip-B")->duration100ns, S(1.0));
    EXPECT_EQ(FindOverlay(back, "hclip-C")->start100ns, S(6.0));
    EXPECT_EQ(FindOverlay(back, "hclip-C")->duration100ns, S(3.0));
    EXPECT_EQ(FindOverlay(back, "hclip-D")->start100ns, S(8.0));
    EXPECT_EQ(FindOverlay(back, "hclip-A")->fadeIn100ns, FindOverlay(base, "hclip-A")->fadeIn100ns);

    // Range delete remaps overlays like the visual clips (clamp / shift / scale fades)
    {
        HtmlMotionClip a = MakeOverlay("hclip-A", 5.0, 3.0, 0);
        a.fadeIn100ns = S(0.3);
        a.fadeOut100ns = S(0.3);
        EditTimeline b = base;
        b.htmlMotion.overlays.clear();
        b = AddHtmlMotionOverlay(b, a).value;
        b = AddHtmlMotionOverlay(b, MakeOverlay("hclip-C", 6.0, 3.0, 1)).value;
        Result<EditTimeline> rd = RippleDeleteRange(b, S(5.5), S(7.0));
        EXPECT_TRUE(rd.Ok());
        const HtmlMotionClip* ra = FindOverlay(rd.value, "hclip-A");
        const HtmlMotionClip* rc = FindOverlay(rd.value, "hclip-C");
        // hclip-A straddles the whole range: clamped to the surviving parts (5..5.5 + 7..8 -> 5..6.5)
        EXPECT_EQ(ra->start100ns, S(5.0));
        EXPECT_EQ(ra->duration100ns, S(1.5));
        EXPECT_EQ(ra->fadeIn100ns, S(0.15));
        EXPECT_EQ(ra->fadeOut100ns, S(0.15));
        // hclip-C starts inside the range: clamped to the range start, end shifts left (6..9 -> 5.5..7.5)
        EXPECT_EQ(rc->start100ns, S(5.5));
        EXPECT_EQ(rc->duration100ns, S(2.0));
        EXPECT_TRUE(std::abs(rc->fadeIn100ns - S(0.2)) <= 1);
        EXPECT_TRUE(std::abs(rc->fadeOut100ns - S(0.2)) <= 1);
        // Fully covered overlay disappears
        b = AddHtmlMotionOverlay(base, MakeOverlay("hclip-X", 5.6, 1.0, 1)).value;
        rd = RippleDeleteRange(b, S(5.5), S(7.0));
        EXPECT_EQ(FindOverlay(rd.value, "hclip-X"), nullptr);
        // After the deleted range everything shifts left
        b = AddHtmlMotionOverlay(base, MakeOverlay("hclip-Y", 8.0, 1.0, 1)).value;
        rd = RippleDeleteRange(b, S(5.5), S(7.0));
        EXPECT_EQ(FindOverlay(rd.value, "hclip-Y")->start100ns, S(6.5));
    }

    // Errors
    EXPECT_FALSE(InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(4.0), S(31.0)).Ok());
    {
        Result<EditTimeline> tooLong = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(4.0), S(31.0));
        EXPECT_TRUE(Contains(tooLong.error.message, "不能超过 30 s"));
    }
    EXPECT_FALSE(InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(4.0), S(0.0)).Ok());
    EXPECT_FALSE(InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(4.0), -5).Ok());
    EXPECT_FALSE(InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(4.0), kEditMaxClipDuration100ns + kSec).Ok());
    EXPECT_FALSE(InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(40.0), S(2.0)).Ok());
    EXPECT_FALSE(InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, -2, S(2.0)).Ok());
    {
        HtmlMotionClipData bad;
        bad.templateId = "chapter-opener";
        bad.params["accent"] = "red";
        Result<EditTimeline> badRes = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(4.0), S(2.0), bad);
        EXPECT_FALSE(badRes.Ok());
        EXPECT_TRUE(Contains(badRes.error.message, "accent"));
    }
    // 60 s templates accept 45 s; chapter-opener does not
    EXPECT_TRUE(InsertHtmlMotionTransition(PaperTimeline(60.0), HtmlMotionTemplateId::BulletList, S(5.0), S(45.0)).Ok());
    EXPECT_FALSE(InsertHtmlMotionTransition(PaperTimeline(60.0), HtmlMotionTemplateId::ChapterOpener, S(5.0), S(45.0)).Ok());
    // -1 appends at the end
    {
        Result<EditTimeline> appended = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::EndingFollow, -1, S(2.0));
        EXPECT_TRUE(appended.Ok());
        EXPECT_EQ(appended.value.Duration100ns(), S(12.0));
        EXPECT_EQ(appended.value.clips.back().kind, EditClipKind::Motion);
        EXPECT_EQ(appended.value.clips.back().timelineStart100ns, S(10.0));
        EXPECT_EQ(FindOverlay(appended.value, "hclip-D")->start100ns, S(8.0));    // end <= pos: nothing moves
    }
    // Insert at 0 pushes everything right
    {
        Result<EditTimeline> front = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, 0, S(1.0));
        EXPECT_TRUE(front.Ok());
        EXPECT_EQ(front.value.clips.front().kind, EditClipKind::Motion);
        EXPECT_EQ(front.value.clips[1].timelineStart100ns, S(1.0));
        EXPECT_EQ(front.value.markers[0].timeline100ns, S(3.0));
        EXPECT_EQ(FindOverlay(front.value, "hclip-B")->start100ns, S(2.0));
    }
    // Freeze frame is not possible on a Motion clip
    {
        Result<EditTimeline> fr = InsertFreezeFrame(tl, tl.clips[1].id, S(7.0), S(1.0));
        EXPECT_FALSE(fr.Ok());
        EXPECT_TRUE(Contains(fr.error.message, "没有可冻结的画面"));
    }
    // Splitting a Motion clip keeps the data on both halves (editor split)
    {
        Result<EditTimeline> sp = SplitClip(tl, tl.clips[1].id, S(7.0));
        EXPECT_TRUE(sp.Ok());
        if (sp.Ok()) {
            EXPECT_EQ(HtmlMotionTransitionCount(sp.value), size_t(2));
            EXPECT_EQ(sp.value.clips[1].duration100ns, S(1.0));
            EXPECT_EQ(sp.value.clips[2].duration100ns, S(1.0));
            EXPECT_EQ(sp.value.clips[2].htmlMotion.params.at("title"), std::string("第二章"));
        }
    }
    // Label change on a Motion clip
    {
        Result<EditTimeline> lb = SetClipLabel(tl, tl.clips[1].id, "开场");
        EXPECT_TRUE(lb.Ok());
        EXPECT_EQ(lb.value.clips[1].label, std::string("开场"));
    }
}

// ---------------------------------------------------------------------------
// (g) Undo / redo through EditHistory
// ---------------------------------------------------------------------------
void TestUndoRedo() {
    ++g_testCases;
    EditTimeline base = PaperTimeline(10.0);
    EditHistory hist(std::make_shared<const EditTimeline>(base));
    EXPECT_TRUE(hist.HasState());
    EXPECT_FALSE(hist.CanUndo());
    EXPECT_FALSE(hist.CanRedo());
    EXPECT_FALSE(hist.Undo());
    EXPECT_FALSE(hist.Redo());
    EXPECT_EQ(hist.UndoDepth(), size_t(0));
    EXPECT_EQ(hist.MaxDepth(), kDefaultEditHistoryDepth);

    EditTimeline s1 = AddHtmlMotionOverlay(base, MakeOverlay("hclip-1", 1.0, 2.0)).value;
    hist.Push(std::make_shared<const EditTimeline>(s1));
    EXPECT_TRUE(hist.CanUndo());
    EXPECT_EQ(hist.UndoDepth(), size_t(1));
    EditTimeline s2 = SetHtmlMotionParam(s1, "hclip-1", "title", "X").value;
    hist.Push(std::make_shared<const EditTimeline>(s2));
    EXPECT_EQ(hist.UndoDepth(), size_t(2));
    // Pushing the same snapshot is a no-op
    hist.Push(hist.Current());
    EXPECT_EQ(hist.UndoDepth(), size_t(2));

    EXPECT_TRUE(hist.Undo());
    EXPECT_EQ(hist.Current()->htmlMotion.overlays.size(), size_t(1));
    EXPECT_TRUE(hist.Current()->htmlMotion.overlays[0].data.params.empty());
    EXPECT_TRUE(hist.CanRedo());
    EXPECT_EQ(hist.RedoDepth(), size_t(1));
    EXPECT_TRUE(hist.Redo());
    EXPECT_EQ(hist.Current()->htmlMotion.overlays[0].data.params.at("title"), std::string("X"));
    EXPECT_FALSE(hist.CanRedo());
    EXPECT_TRUE(hist.Undo());
    // Branching after undo discards the redo branch
    EditTimeline s3 = InsertHtmlMotionTransition(*hist.Current(), HtmlMotionTemplateId::ChapterOpener, S(4.0), S(2.0)).value;
    hist.Push(std::make_shared<const EditTimeline>(s3));
    EXPECT_FALSE(hist.CanRedo());
    EXPECT_EQ(hist.UndoDepth(), size_t(2));
    EXPECT_EQ(HtmlMotionTransitionCount(*hist.Current()), size_t(1));
    EXPECT_TRUE(hist.Undo());
    EXPECT_TRUE(hist.Undo());
    EXPECT_FALSE(hist.CanUndo());
    EXPECT_EQ(SerializeEditTimelineJson(*hist.Current()), SerializeEditTimelineJson(base));
    EXPECT_TRUE(IsHtmlMotionIdentity(*hist.Current()));
    // Reset
    hist.Reset(std::make_shared<const EditTimeline>(s3));
    EXPECT_FALSE(hist.CanUndo());
    EXPECT_FALSE(hist.CanRedo());
    EXPECT_EQ(HtmlMotionTransitionCount(*hist.Current()), size_t(1));
    // Element edit undo restores the previous edit set
    {
        EditHistory h2(std::make_shared<const EditTimeline>(s1));
        MotionElementEdit e{};
        e.elementId = "title";
        e.hidden = true;
        EditTimeline hidden = SetHtmlMotionElementEdit(s1, "hclip-1", e).value;
        h2.Push(std::make_shared<const EditTimeline>(hidden));
        e.hidden = false;
        e.scale = 2.0;
        EditTimeline scaled = SetHtmlMotionElementEdit(hidden, "hclip-1", e).value;
        h2.Push(std::make_shared<const EditTimeline>(scaled));
        EXPECT_EQ(h2.Current()->htmlMotion.overlays[0].data.edits[0].scale, 2.0);
        h2.Undo();
        EXPECT_TRUE(h2.Current()->htmlMotion.overlays[0].data.edits[0].hidden);
        h2.Undo();
        EXPECT_TRUE(h2.Current()->htmlMotion.overlays[0].data.edits.empty());
    }
}

// ---------------------------------------------------------------------------
// (h) Image-slot copy helper
// ---------------------------------------------------------------------------
void TestImageCopy() {
    ++g_testCases;
    TempDir tmp(L"mortalsc_v014_image");
    const std::string pkg = PathToUtf8(tmp.dir / L"p.mortalsc");
    EXPECT_TRUE(CreateProjectLayout(pkg).Ok());
    std::vector<uint8_t> blue = MakeSolidBgra(8, 8, 255, 0, 0);
    const fs::path outside = tmp.dir / L"avatar.png";
    EXPECT_TRUE(SaveBgraBufferToPng(blue.data(), 8, 8, PathToUtf8(outside)).Ok());
    // Resolve without copying (dry run): nothing is created
    {
        Result<std::string> rel = ResolveHtmlMotionPackageImagePath(pkg, PathToUtf8(outside));
        EXPECT_TRUE(rel.Ok());
        EXPECT_EQ(rel.value, std::string("html-motion/avatar.png"));
        EXPECT_FALSE(fs::exists(tmp.dir / L"p.mortalsc" / L"html-motion"));
    }
    bool created = false;
    Result<std::string> c1 = CopyHtmlMotionImageIntoPackage(pkg, PathToUtf8(outside), &created);
    EXPECT_TRUE(c1.Ok());
    EXPECT_EQ(c1.value, std::string("html-motion/avatar.png"));
    EXPECT_TRUE(created);
    EXPECT_TRUE(fs::is_regular_file(tmp.dir / L"p.mortalsc" / L"html-motion" / L"avatar.png"));
    std::vector<uint8_t> copied;
    EXPECT_TRUE(ReadFileBytes(tmp.dir / L"p.mortalsc" / L"html-motion" / L"avatar.png", copied));
    {
        std::vector<uint8_t> orig;
        ReadFileBytes(outside, orig);
        EXPECT_EQ(copied, orig);
    }
    // Same outside file again: collision-free second name
    created = false;
    Result<std::string> c2 = CopyHtmlMotionImageIntoPackage(pkg, PathToUtf8(outside), &created);
    EXPECT_TRUE(c2.Ok());
    EXPECT_EQ(c2.value, std::string("html-motion/avatar_2.png"));
    EXPECT_TRUE(created);
    EXPECT_TRUE(fs::is_regular_file(tmp.dir / L"p.mortalsc" / L"html-motion" / L"avatar_2.png"));
    // A file already inside the package is referenced as-is (no copy)
    created = false;
    Result<std::string> c3 = CopyHtmlMotionImageIntoPackage(pkg, PathToUtf8(tmp.dir / L"p.mortalsc" / L"html-motion" / L"avatar.png"), &created);
    EXPECT_TRUE(c3.Ok());
    EXPECT_EQ(c3.value, std::string("html-motion/avatar.png"));
    EXPECT_FALSE(created);
    EXPECT_FALSE(fs::exists(tmp.dir / L"p.mortalsc" / L"html-motion" / L"avatar_3.png"));
    // Nested inside path keeps its relative form
    {
        fs::path nested = tmp.dir / L"p.mortalsc" / L"stickers" / L"s.png";
        fs::create_directories(nested.parent_path());
        EXPECT_TRUE(SaveBgraBufferToPng(blue.data(), 8, 8, PathToUtf8(nested)).Ok());
        Result<std::string> rel = ResolveHtmlMotionPackageImagePath(pkg, PathToUtf8(nested));
        EXPECT_EQ(rel.value, std::string("stickers/s.png"));
    }
    // Errors
    EXPECT_FALSE(CopyHtmlMotionImageIntoPackage("", PathToUtf8(outside)).Ok());
    EXPECT_FALSE(CopyHtmlMotionImageIntoPackage(pkg, "").Ok());
    {
        Result<std::string> missing = CopyHtmlMotionImageIntoPackage(pkg, PathToUtf8(tmp.dir / L"nope.png"));
        EXPECT_FALSE(missing.Ok());
        EXPECT_TRUE(Contains(missing.error.message, "图片不存在"));
    }
    {
        Result<std::string> missing = ResolveHtmlMotionPackageImagePath(pkg, PathToUtf8(tmp.dir / L"nope.png"));
        EXPECT_FALSE(missing.Ok());
        EXPECT_TRUE(Contains(missing.error.message, "图片不存在"));
        EXPECT_FALSE(ResolveHtmlMotionPackageImagePath("", "x").Ok());
    }
    {
        Result<std::string> dir = CopyHtmlMotionImageIntoPackage(pkg, PathToUtf8(tmp.dir));
        EXPECT_FALSE(dir.Ok());
    }
    // Type / size / cancellation rules: the file header (not the extension) must be
    // PNG / JPEG / WebP / GIF, the file may be at most kHtmlMotionImageMaxBytes, and a
    // cancellation flag removes the partial copy. Dry runs (Resolve) apply the same
    // type / size check so they report what the real copy would reject.
    {
        auto writeBytes = [](const fs::path& p, const std::vector<unsigned char>& bytes) {
            std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
            if (!bytes.empty()) ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            return ofs.good();
        };
        // A text file named .png, an empty file and a truncated signature are rejected by both helpers; nothing is copied
        const fs::path textPng = tmp.dir / L"text.png";
        EXPECT_TRUE(writeBytes(textPng, {'n', 'o', 't', ' ', 'a', 'n', ' ', 'i', 'm', 'a', 'g', 'e'}));
        const fs::path emptyPng = tmp.dir / L"empty.png";
        EXPECT_TRUE(writeBytes(emptyPng, {}));
        const fs::path shortPng = tmp.dir / L"short.png";
        EXPECT_TRUE(writeBytes(shortPng, {0x89, 'P', 'N'}));
        for (const fs::path& bad : {textPng, emptyPng, shortPng}) {
            created = true;
            Result<std::string> r = CopyHtmlMotionImageIntoPackage(pkg, PathToUtf8(bad), &created);
            EXPECT_FALSE(r.Ok());
            EXPECT_FALSE(created);
            Result<std::string> dry = ResolveHtmlMotionPackageImagePath(pkg, PathToUtf8(bad));
            EXPECT_FALSE(dry.Ok());
            if (bad == emptyPng) {
                EXPECT_EQ(r.error.code, ErrorCode::InvalidArgument);
                EXPECT_TRUE(Contains(r.error.message, "图片文件为空"));
                EXPECT_TRUE(Contains(dry.error.message, "图片文件为空"));
            } else {
                EXPECT_EQ(r.error.code, ErrorCode::InvalidArgument);
                EXPECT_TRUE(Contains(r.error.message, "不是受支持的图片"));
                EXPECT_TRUE(Contains(dry.error.message, "不是受支持的图片"));
            }
        }
        // Header-only JPEG / WebP / GIF files pass the sniff (the tool copies bytes, it never decodes)
        struct Sig { const wchar_t* name; std::vector<unsigned char> bytes; };
        const std::vector<Sig> signatures = {
            {L"photo.jpg", {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01}},
            {L"anim.webp", {'R', 'I', 'F', 'F', 0x10, 0x00, 0x00, 0x00, 'W', 'E', 'B', 'P'}},
            {L"anim.gif", {'G', 'I', 'F', '8', '9', 'a', 0x01, 0x00}},
        };
        for (const Sig& sig : signatures) {
            const fs::path f = tmp.dir / sig.name;
            EXPECT_TRUE(writeBytes(f, sig.bytes));
            created = false;
            Result<std::string> r = CopyHtmlMotionImageIntoPackage(pkg, PathToUtf8(f), &created);
            EXPECT_TRUE(r.Ok());
            EXPECT_TRUE(created);
            EXPECT_EQ(r.value, std::string("html-motion/") + PathToUtf8(fs::path(sig.name).filename()));
            std::vector<uint8_t> back;
            EXPECT_TRUE(ReadFileBytes(tmp.dir / L"p.mortalsc" / L"html-motion" / fs::path(sig.name).filename(), back));
            EXPECT_EQ(back.size(), sig.bytes.size());
        }
        // Exactly at the cap is accepted, one byte above is rejected (the header is a valid PNG)
        {
            std::vector<unsigned char> atCap(static_cast<size_t>(kHtmlMotionImageMaxBytes), 0x00);
            const unsigned char pngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
            std::copy(pngSig, pngSig + 8, atCap.begin());
            const fs::path atCapPng = tmp.dir / L"atcap.png";
            EXPECT_TRUE(writeBytes(atCapPng, atCap));
            Result<std::string> dry = ResolveHtmlMotionPackageImagePath(pkg, PathToUtf8(atCapPng));
            EXPECT_TRUE(dry.Ok());
            created = false;
            Result<std::string> r = CopyHtmlMotionImageIntoPackage(pkg, PathToUtf8(atCapPng), &created);
            EXPECT_TRUE(r.Ok());
            EXPECT_TRUE(created);
            EXPECT_EQ(fs::file_size(tmp.dir / L"p.mortalsc" / L"html-motion" / L"atcap.png"), static_cast<uintmax_t>(kHtmlMotionImageMaxBytes));
            atCap.push_back(0x00);
            const fs::path overPng = tmp.dir / L"over.png";
            EXPECT_TRUE(writeBytes(overPng, atCap));
            created = true;
            r = CopyHtmlMotionImageIntoPackage(pkg, PathToUtf8(overPng), &created);
            EXPECT_FALSE(r.Ok());
            EXPECT_FALSE(created);
            EXPECT_TRUE(Contains(r.error.message, "32 MiB"));
            Result<std::string> dryOver = ResolveHtmlMotionPackageImagePath(pkg, PathToUtf8(overPng));
            EXPECT_FALSE(dryOver.Ok());
            EXPECT_TRUE(Contains(dryOver.error.message, "32 MiB"));
            EXPECT_FALSE(fs::exists(tmp.dir / L"p.mortalsc" / L"html-motion" / L"over.png"));
        }
        // Cancellation: the flag is polled before the first chunk, the partial file is removed
        {
            std::atomic<bool> flag{true};
            created = true;
            Result<std::string> r = CopyHtmlMotionImageIntoPackage(pkg, PathToUtf8(tmp.dir / L"anim.webp"), &created, &flag);
            EXPECT_FALSE(r.Ok());
            EXPECT_EQ(r.error.code, ErrorCode::Cancelled);
            EXPECT_FALSE(created);
            EXPECT_TRUE(Contains(r.error.message, "已取消"));
            EXPECT_FALSE(fs::exists(tmp.dir / L"p.mortalsc" / L"html-motion" / L"anim_2.webp"));
            // Without a flag the same copy succeeds (the API is backward compatible)
            Result<std::string> ok = CopyHtmlMotionImageIntoPackage(pkg, PathToUtf8(tmp.dir / L"anim.webp"), &created);
            EXPECT_TRUE(ok.Ok());
            EXPECT_EQ(ok.value, std::string("html-motion/anim_2.webp"));
        }
    }
}

// ---------------------------------------------------------------------------
// (i) Pre-render plan + cache key matrix
// ---------------------------------------------------------------------------
void TestPrerenderPlanAndKeys() {
    ++g_testCases;
    // Plan: >= 10 s Media clips, <= 30 s chunks, frame aligned
    {
        std::vector<PrerenderSegment> p = PlanPrerenderSegments(PaperTimeline(12.0), 30);
        EXPECT_EQ(p.size(), size_t(1));
        EXPECT_EQ(p[0].start100ns, 0);
        EXPECT_EQ(p[0].duration100ns, S(12.0));
        EXPECT_EQ(p[0].clipIndex, size_t(0));
        p = PlanPrerenderSegments(PaperTimeline(45.0), 30);
        EXPECT_EQ(p.size(), size_t(2));
        EXPECT_EQ(p[0].End100ns(), S(30.0));
        EXPECT_EQ(p[1].start100ns, S(30.0));
        EXPECT_EQ(p[1].End100ns(), S(45.0));
        p = PlanPrerenderSegments(PaperTimeline(39.0), 30);
        EXPECT_EQ(p.size(), size_t(1));     // the 9 s tail is below the minimum
        EXPECT_EQ(p[0].End100ns(), S(30.0));
        p = PlanPrerenderSegments(PaperTimeline(40.0), 30);
        EXPECT_EQ(p.size(), size_t(2));
        EXPECT_EQ(p[1].duration100ns, S(10.0));
        EXPECT_TRUE(PlanPrerenderSegments(PaperTimeline(9.9), 30).empty());
        EXPECT_TRUE(PlanPrerenderSegments(PaperTimeline(0.5), 30).empty());
        // 60 fps grid
        p = PlanPrerenderSegments(PaperTimeline(20.0), 60);
        EXPECT_EQ(p.size(), size_t(1));
        EXPECT_EQ(p[0].duration100ns, S(20.0));
        // Motion / Black clips are never planned; a later clip is planned on its own
        EditTimeline tl = PaperTimeline(30.0);
        tl = InsertHtmlMotionTransition(tl, HtmlMotionTemplateId::ChapterOpener, S(10.0), S(2.0)).value;   // 0..10 | 10..12 | 12..32
        p = PlanPrerenderSegments(tl, 30);
        EXPECT_EQ(p.size(), size_t(2));
        EXPECT_EQ(p[0].clipIndex, size_t(0));
        EXPECT_EQ(p[0].duration100ns, S(10.0));
        EXPECT_EQ(p[1].clipIndex, size_t(2));
        EXPECT_EQ(p[1].start100ns, S(12.0));
        EXPECT_EQ(p[1].duration100ns, S(20.0));
        // A clip that becomes shorter than 10 s after the insert is not planned
        tl = InsertHtmlMotionTransition(PaperTimeline(12.0), HtmlMotionTemplateId::ChapterOpener, S(4.0), S(2.0)).value;   // 0..4 | 4..6 | 6..14
        p = PlanPrerenderSegments(tl, 30);
        EXPECT_TRUE(p.empty());                    // 4 s + 8 s: both below the minimum
        tl = InsertHtmlMotionTransition(PaperTimeline(16.0), HtmlMotionTemplateId::ChapterOpener, S(4.0), S(2.0)).value;  // 0..4 | 4..6 | 6..18
        p = PlanPrerenderSegments(tl, 30);
        EXPECT_EQ(p.size(), size_t(1));
        EXPECT_EQ(p[0].clipIndex, size_t(2));
        EXPECT_EQ(p[0].start100ns, S(6.0));
        EXPECT_EQ(p[0].duration100ns, S(12.0));
    }

    // Key matrix against a real package
    Fixture fx(L"mortalsc_v014_keys");
    EXPECT_TRUE(fx.ready);
    if (!fx.MakeScreen(30, 60)) {
        EXPECT_TRUE(false);
        return;
    }
    const std::string pkg = PathToUtf8(fx.pkg);
    Result<EditTimeline> loaded = LoadEditTimeline(pkg);
    EXPECT_TRUE(loaded.Ok());
    EditTimeline tl = NormalizeEditTimeline(loaded.value).value;
    tl.derivedFromLegacyProject = false;
    EXPECT_TRUE(SaveEditTimeline(pkg, tl).Ok());
    Result<ProjectManifest> manifest = ReadProjectManifest(pkg);
    EXPECT_TRUE(manifest.Ok());
    TimelineExportOptions opts;
    opts.fps = 30;
    Result<TimelineExportEstimate> est = EstimateTimelineExport(tl, opts);
    EXPECT_TRUE(est.Ok());
    const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(manifest.value);
    PrerenderKeyInputs inputs = BuildPrerenderKeyInputs(
        manifest.value, pkg, opts, est.value, resolved.settings, resolved.legacyCaptureMetadataMissing);
    EXPECT_EQ(inputs.settings.width, 320u);
    EXPECT_EQ(inputs.settings.height, 180u);
    EXPECT_EQ(inputs.settings.fps, 30u);
    EXPECT_EQ(inputs.settings.codec, VideoCodec::H264);
    EXPECT_EQ(inputs.settings.quality, TimelineExportQuality::High);
    EXPECT_GT(inputs.settings.bitrateMbps, 0u);
    EXPECT_TRUE(inputs.settings.includeCamera);
    EXPECT_FALSE(inputs.settings.disableMotion);
    EXPECT_EQ(inputs.packageDirUtf8, pkg);
    EXPECT_TRUE(Contains(GetPrerenderCacheDirUtf8(), "prerender"));
    EXPECT_TRUE(Contains(GetPrerenderCacheDirUtf8(), "v014_profile_root"));
    // Event files: mouse / keys defaults + camera (none) -> two entries
    EXPECT_GE(inputs.extraFilesUtf8.size(), size_t(2));
    EXPECT_TRUE(Contains(inputs.extraFilesUtf8[0], "events\\mouse.jsonl"));
    EXPECT_TRUE(Contains(inputs.extraFilesUtf8[1], "events\\keys.jsonl"));
    bool hasScreenToken = false, hasDurationToken = false;
    for (const auto& t : inputs.extraTokens) {
        if (t.rfind("screen|vector|meta|", 0) == 0) hasScreenToken = true;
        if (t.rfind("duration|", 0) == 0) hasDurationToken = true;
    }
    EXPECT_TRUE(hasScreenToken);
    EXPECT_TRUE(hasDurationToken);
    EXPECT_EQ(inputs.extraTokens.size(), size_t(2));   // no camera track in the fixture

    const int64_t start = 0;
    const int64_t dur = S(2.0);
    const std::string key0 = ComputePrerenderSegmentKey(tl, inputs, start, dur);
    EXPECT_EQ(key0.size(), size_t(16));
    EXPECT_TRUE(Contains(key0, "0") || Contains(key0, "1") || Contains(key0, "2") || Contains(key0, "3") || Contains(key0, "4") || Contains(key0, "5") || Contains(key0, "6") || Contains(key0, "7") || Contains(key0, "8") || Contains(key0, "9") || Contains(key0, "a") || Contains(key0, "b") || Contains(key0, "c") || Contains(key0, "d") || Contains(key0, "e") || Contains(key0, "f"));
    EXPECT_EQ(ComputePrerenderSegmentKey(tl, inputs, start, dur), key0);   // deterministic
    // Every comparison below is relative to the key of the untouched
    // timeline with the untouched inputs, computed at call time: the
    // file-stamps block rewrites mouse.jsonl and the key follows the file.
    auto refKey = [&]() { return ComputePrerenderSegmentKey(tl, inputs, start, dur); };
    auto differs = [&](const EditTimeline& t, const PrerenderKeyInputs& in, const char* what) {
        const std::string k = ComputePrerenderSegmentKey(t, in, start, dur);
        const std::string r = refKey();
        if (k == r) std::cerr << "[v0.14] key did not change after: " << what << "\n";
        EXPECT_NE(k, r);
    };
    auto sameAs = [&](const EditTimeline& t, const PrerenderKeyInputs& in, const char* what) {
        const std::string k = ComputePrerenderSegmentKey(t, in, start, dur);
        const std::string r = refKey();
        if (k != r) std::cerr << "[v0.14] key changed after: " << what << "\n";
        EXPECT_EQ(k, r);
    };
    // Audio-only edits keep the key
    {
        EditTimeline t = tl;
        t.audio.system.gainDb = -3.0;
        sameAs(t, inputs, "system bus gain");
        t.audio.system.muted = true;
        sameAs(t, inputs, "system bus mute");
        t.audio.ducking.enabled = true;
        sameAs(t, inputs, "ducking");
        t.audio.loudness.enabled = true;
        sameAs(t, inputs, "loudness");
        AudioClip ac{};
        ac.id = "ac-1";
        ac.sourceId = "none";
        t.audio.clips.push_back(ac);
        sameAs(t, inputs, "audio clips");
    }
    // Labels / non-picture clip metadata do not matter either
    {
        EditTimeline t = tl;
        for (auto& c : t.clips) c.label = "renamed";
        sameAs(t, inputs, "clip label");
    }
    // Video-affecting settings change the key
    {
        PrerenderKeyInputs in = inputs;
        in.settings.resolution = TimelineExportResolution::P1080;
        differs(tl, in, "resolution");
        in = inputs;
        in.settings.width = 1920;
        in.settings.height = 1080;
        differs(tl, in, "size");
        in = inputs;
        in.settings.fps = 60;
        differs(tl, in, "fps");
        in = inputs;
        in.settings.codec = VideoCodec::Hevc;
        differs(tl, in, "codec");
        in = inputs;
        in.settings.quality = TimelineExportQuality::Compact;
        differs(tl, in, "quality");
        in = inputs;
        in.settings.bitrateMbps = in.settings.bitrateMbps + 1;
        differs(tl, in, "bitrate");
        in = inputs;
        in.settings.includeCamera = false;
        differs(tl, in, "includeCamera");
        in = inputs;
        in.settings.disableMotion = true;
        differs(tl, in, "disableMotion");
        in = inputs;
        in.settings.compositor.cursorEnabled = !in.settings.compositor.cursorEnabled;
        differs(tl, in, "compositor cursor");
        in = inputs;
        in.settings.compositor.cursorScale = in.settings.compositor.cursorScale + 0.25f;
        differs(tl, in, "compositor cursor scale");
        in = inputs;
        in.extraTokens.push_back("camera|cam.mp4|bottom-right|0.25|0|1|1|0");
        differs(tl, in, "camera token");
        in = inputs;
        in.extraFilesUtf8.push_back(PathToUtf8(fx.root / L"missing.jsonl"));
        differs(tl, in, "extra file (missing)");
    }
    // File stamps: rewriting the screen track invalidates
    {
        const fs::path ev = fx.pkg / L"events" / L"mouse.jsonl";
        fs::create_directories(ev.parent_path());
        {
            std::ofstream o(ev, std::ios::binary);
            o << "{\"t\":0}";
        }
        PrerenderKeyInputs in = BuildPrerenderKeyInputs(
            manifest.value, pkg, opts, est.value, resolved.settings, resolved.legacyCaptureMetadataMissing);
        const std::string k1 = ComputePrerenderSegmentKey(tl, in, start, dur);
        EXPECT_NE(k1, key0);
        {
            std::ofstream o(ev, std::ios::binary | std::ios::app);
            o << "{\"t\":1}";
        }
        const std::string k2 = ComputePrerenderSegmentKey(tl, in, start, dur);
        EXPECT_NE(k2, k1);
    }
    // Timeline picture tracks
    {
        EditTimeline t = tl;
        BlurRegionClip b{};
        b.id = "blur-1";
        b.start100ns = 0;
        b.duration100ns = S(1.0);
        b.track = 0;
        b.rect = NormalizedRect2D{0.1, 0.1, 0.3, 0.3};
        t.visual.blurRegions.push_back(b);
        t.visual.Sort();
        differs(t, inputs, "visual blur");
        t = tl;
        t = AddHtmlMotionOverlay(t, MakeOverlay("hclip-1", 0.0, 1.0)).value;
        differs(t, inputs, "html overlay");
        EditTimeline t2 = t;
        t2.htmlMotion.overlays[0].data.params["title"] = "changed";
        EXPECT_NE(ComputePrerenderSegmentKey(t2, inputs, start, dur), ComputePrerenderSegmentKey(t, inputs, start, dur));
        t2 = t;
        t2.htmlMotion.overlays[0].start100ns = S(10.0);   // still hashed whole (conservative)
        EXPECT_NE(ComputePrerenderSegmentKey(t2, inputs, start, dur), ComputePrerenderSegmentKey(t, inputs, start, dur));
        t = InsertHtmlMotionTransition(tl, HtmlMotionTemplateId::ChapterOpener, S(1.0), S(1.0)).value;
        differs(t, inputs, "html transition");
        t = tl;
        t.clips[0].sourceIn100ns = S(0.5);
        t.clips[0].sourceOut100ns = S(2.5);
        t = NormalizeEditTimeline(t).value;
        differs(t, inputs, "clip source range");
        // Audio-only change on a timeline WITH html keeps the html key
        t = AddHtmlMotionOverlay(tl, MakeOverlay("hclip-1", 0.0, 1.0)).value;
        const std::string kh = ComputePrerenderSegmentKey(t, inputs, start, dur);
        t.audio.system.gainDb = -6.0;
        EXPECT_EQ(ComputePrerenderSegmentKey(t, inputs, start, dur), kh);
    }
    // v0.13 subtitles are burned into the chunk: cues, their timing and the
    // style are part of the key; an identity track (no cues) is not
    {
        EditTimeline t = tl;
        EXPECT_TRUE(IsSubtitleTrackIdentity(t.subtitles));
        sameAs(t, inputs, "identity subtitle track");
        SubtitleCue cue{};
        cue.id = "cue-1";
        cue.start100ns = S(0.5);
        cue.end100ns = S(1.5);
        cue.primaryText = "缓存键字幕";
        Result<EditTimeline> added = AddTimelineSubtitleCue(t, cue);
        EXPECT_TRUE(added.Ok());
        if (added.Ok()) {
            t = added.value;
            differs(t, inputs, "subtitle cue");
            const std::string kc = ComputePrerenderSegmentKey(t, inputs, start, dur);
            EditTimeline t2 = t;
            t2.subtitles.cues[0].primaryText = "changed";
            EXPECT_NE(ComputePrerenderSegmentKey(t2, inputs, start, dur), kc);
            t2 = t;
            t2.subtitles.cues[0].start100ns = S(0.6);
            t2.subtitles.cues[0].end100ns = S(1.6);
            EXPECT_NE(ComputePrerenderSegmentKey(t2, inputs, start, dur), kc);
            t2 = t;
            t2.subtitles.style.fontSizeScale = 1.25;
            EXPECT_NE(ComputePrerenderSegmentKey(t2, inputs, start, dur), kc);
            t2 = t;
            t2.subtitles.cues[0].start100ns = S(10.0);   // outside the chunk: hashed whole (conservative)
            t2.subtitles.cues[0].end100ns = S(11.0);
            EXPECT_NE(ComputePrerenderSegmentKey(t2, inputs, start, dur), kc);
            t2 = t;
            t2.subtitles.cues.clear();
            sameAs(t2, inputs, "subtitles removed again");
        }
    }
    // Different chunk -> different key
    const std::string kRef = refKey();
    EXPECT_NE(ComputePrerenderSegmentKey(tl, inputs, S(1.0), dur), kRef);
    EXPECT_NE(ComputePrerenderSegmentKey(tl, inputs, start, S(3.0)), kRef);
    // Format version constant is part of the key material
    EXPECT_EQ(std::string(kPrerenderCacheFormatVersion), std::string("1"));
    EXPECT_EQ(kPrerenderCacheDefaultQuotaBytes, 2ull * 1024ull * 1024ull * 1024ull);
}

// ---------------------------------------------------------------------------
// (j) Cache store / lookup / stats / maintenance / residue
// ---------------------------------------------------------------------------
std::string WriteJunkFile(const fs::path& p, size_t bytes, uint8_t seed) {
    std::vector<uint8_t> data(bytes);
    for (size_t i = 0; i < bytes; ++i) data[i] = static_cast<uint8_t>((seed + i * 7) & 0xFF);
    std::ofstream o(p, std::ios::binary | std::ios::trunc);
    o.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return PathToUtf8(p);
}

void TestPrerenderCacheStore() {
    ++g_testCases;
    EXPECT_TRUE(ClearPrerenderCache().Ok());
    PrerenderCacheStats st0 = QueryPrerenderCacheStats();
    EXPECT_EQ(st0.entryCount, size_t(0));
    EXPECT_EQ(st0.totalBytes, 0ull);
    EXPECT_EQ(st0.tempBytes, 0ull);
    EXPECT_EQ(st0.staleEntryCount, size_t(0));
    EXPECT_EQ(st0.quotaBytes, kPrerenderCacheDefaultQuotaBytes);
    EXPECT_EQ(FormatPrerenderBytes(0), std::string("0 B"));
    EXPECT_EQ(FormatPrerenderBytes(512), std::string("512 B"));
    EXPECT_EQ(FormatPrerenderBytes(1024), std::string("1.0 KB"));
    EXPECT_EQ(FormatPrerenderBytes(1536), std::string("1.5 KB"));
    EXPECT_EQ(FormatPrerenderBytes(3ull * 1024ull * 1024ull), std::string("3.0 MB"));
    EXPECT_EQ(FormatPrerenderBytes(2ull * 1024ull * 1024ull * 1024ull + 512ull * 1024ull * 1024ull), std::string("2.50 GB"));

    TempDir tmp(L"mortalsc_v014_cache");
    const std::string keyA = "0123456789abcdef";
    const std::string keyB = "fedcba9876543210";
    const std::string keyStale = "aaaaaaaaaaaaaaaa";
    PrerenderRenderSettings settings;
    settings.width = 320;
    settings.height = 180;
    settings.fps = 30;
    // Invalid keys
    {
        PrerenderSegment bad;
        bad.key = "short";
        bad.start100ns = 0;
        bad.duration100ns = S(10.0);
        ErrorInfo e = StorePrerenderSegment(bad, PathToUtf8(tmp.dir / L"x.mp4"), settings);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(Contains(e.message, "缓存键无效"));
        EXPECT_FALSE(LookupPrerenderSegment(bad));
        PrerenderJobResult job = RenderPrerenderSegment(PathToUtf8(tmp.dir), PaperTimeline(12.0), PrerenderKeyInputs{}, bad, nullptr);
        EXPECT_FALSE(job.success);
        EXPECT_FALSE(job.cancelled);
        EXPECT_TRUE(Contains(job.error.message, "分段无效"));
    }
    // Missing render file
    {
        PrerenderSegment seg;
        seg.key = keyA;
        seg.start100ns = 0;
        seg.duration100ns = S(12.0);
        ErrorInfo e = StorePrerenderSegment(seg, PathToUtf8(tmp.dir / L"missing.mp4"), settings);
        EXPECT_FALSE(e.Ok());
        EXPECT_TRUE(Contains(e.message, "不存在"));
    }
    // Store A
    PrerenderSegment segA;
    segA.key = keyA;
    segA.start100ns = 0;
    segA.duration100ns = S(12.0);
    const size_t sizeA = 4096;
    const std::string renderA = WriteJunkFile(tmp.dir / L"renderA.mp4", sizeA, 1);
    {
        const int64_t before = static_cast<int64_t>(time(nullptr)) - 1;
        ErrorInfo e = StorePrerenderSegment(segA, renderA, settings);
        EXPECT_TRUE(e.Ok());
        EXPECT_FALSE(fs::exists(tmp.dir / L"renderA.mp4"));   // moved into place
        PrerenderSegment lookup = segA;
        EXPECT_TRUE(LookupPrerenderSegment(lookup));
        EXPECT_TRUE(lookup.cached);
        EXPECT_EQ(lookup.cachedBytes, sizeA);
        EXPECT_TRUE(Contains(lookup.mp4PathUtf8, keyA));
        EXPECT_TRUE(Contains(lookup.mp4PathUtf8, "segment.mp4"));
        EXPECT_TRUE(fs::is_regular_file(PathFromUtf8(lookup.mp4PathUtf8)));
        // meta.json content
        std::vector<uint8_t> metaBytes;
        const fs::path meta = PathFromUtf8(GetPrerenderCacheDirUtf8()) / L"entries" / PathFromUtf8(keyA) / L"meta.json";
        EXPECT_TRUE(ReadFileBytes(meta, metaBytes));
        JsonValue metaJson;
        std::string err;
        EXPECT_TRUE(ParseJson(std::string(metaBytes.begin(), metaBytes.end()), metaJson, &err));
        EXPECT_EQ(metaJson.GetString("key"), keyA);
        EXPECT_EQ(metaJson.GetString("file"), std::string("segment.mp4"));
        EXPECT_EQ(metaJson.GetInt("bytes", -1), static_cast<int64_t>(sizeA));
        EXPECT_EQ(metaJson.GetInt("width", -1), 320);
        EXPECT_EQ(metaJson.GetInt("height", -1), 180);
        EXPECT_EQ(metaJson.GetInt("fps", -1), 30);
        EXPECT_GE(metaJson.GetInt("created", 0), before);
        // Lookup refreshes lastUsed
        const int64_t used1 = metaJson.GetInt("lastUsed", 0);
        Sleep(1100);
        EXPECT_TRUE(LookupPrerenderSegment(lookup));
        ReadFileBytes(meta, metaBytes);
        EXPECT_TRUE(ParseJson(std::string(metaBytes.begin(), metaBytes.end()), metaJson, &err));
        EXPECT_GT(metaJson.GetInt("lastUsed", 0), used1);
    }
    // Unknown key -> not cached
    {
        PrerenderSegment lookup;
        lookup.key = keyB;
        EXPECT_FALSE(LookupPrerenderSegment(lookup));
        EXPECT_FALSE(lookup.cached);
        EXPECT_TRUE(lookup.mp4PathUtf8.empty());
    }
    // Residue inside a valid entry + a stale entry (meta without segment)
    const fs::path entriesDir = PathFromUtf8(GetPrerenderCacheDirUtf8()) / L"entries";
    {
        const fs::path dirA = entriesDir / PathFromUtf8(keyA);
        WriteJunkFile(dirA / L"render.mp4", 1000, 2);
        WriteJunkFile(dirA / L"render.mp4.prerender.partial.mp4", 500, 3);
        const fs::path dirStale = entriesDir / PathFromUtf8(keyStale);
        fs::create_directories(dirStale);
        {
            std::ofstream o(dirStale / L"meta.json", std::ios::binary);
            o << "{\"key\":\"" << keyStale << "\"}";
        }
        WriteJunkFile(dirStale / L"leftover.tmp", 300, 4);
        PrerenderCacheStats st = QueryPrerenderCacheStats();
        EXPECT_EQ(st.entryCount, size_t(1));
        EXPECT_EQ(st.staleEntryCount, size_t(1));
        EXPECT_EQ(st.totalBytes, sizeA);
        EXPECT_EQ(st.tempBytes, 1000ull + 500ull + 300ull);
        EXPECT_EQ(st.FormattedTotal(), FormatPrerenderBytes(sizeA));
        // Maintenance removes residue and the stale entry (its small meta.json included), keeps the valid one
        uint64_t removed = 0;
        EXPECT_TRUE(RunPrerenderCacheMaintenance(&removed).Ok());
        EXPECT_GE(removed, 1000ull + 500ull + 300ull);
        EXPECT_LE(removed, 1000ull + 500ull + 300ull + 256ull);
        st = QueryPrerenderCacheStats();
        EXPECT_EQ(st.entryCount, size_t(1));
        EXPECT_EQ(st.staleEntryCount, size_t(0));
        EXPECT_EQ(st.tempBytes, 0ull);
        EXPECT_EQ(st.totalBytes, sizeA);
        EXPECT_FALSE(fs::exists(dirStale));
        EXPECT_FALSE(fs::exists(dirA / L"render.mp4"));
        EXPECT_TRUE(fs::is_regular_file(dirA / L"segment.mp4"));
        PrerenderSegment lookup = segA;
        EXPECT_TRUE(LookupPrerenderSegment(lookup));
    }
    // Clear removes everything (the segment plus its small meta.json) and reports the bytes
    {
        uint64_t removed = 0;
        ErrorInfo e = ClearPrerenderCache(&removed);
        EXPECT_TRUE(e.Ok());
        EXPECT_GE(removed, sizeA);
        EXPECT_LE(removed, sizeA + 1024ull);
        PrerenderCacheStats st = QueryPrerenderCacheStats();
        EXPECT_EQ(st.entryCount, size_t(0));
        EXPECT_EQ(st.totalBytes, 0ull);
        EXPECT_FALSE(fs::exists(PathFromUtf8(GetPrerenderCacheDirUtf8())));
        EXPECT_FALSE(LookupPrerenderSegment(segA));
        // Clearing an absent cache is fine
        removed = 123;
        EXPECT_TRUE(ClearPrerenderCache(&removed).Ok());
        EXPECT_EQ(removed, 0ull);
    }
    // LRU eviction above the quota (guarded: needs NTFS sparse files)
    {
        bool sparseOk = true;
        std::vector<std::string> keys;
        for (int i = 0; i < 3 && sparseOk; ++i) {
            char key[17];
            std::snprintf(key, sizeof(key), "%016x", 0x1000u + static_cast<unsigned>(i));
            const fs::path dir = entriesDir / PathFromUtf8(key);
            std::error_code ec;
            fs::create_directories(dir, ec);
            const fs::path seg = dir / L"segment.mp4";
            HANDLE h = CreateFileW(seg.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) { sparseOk = false; break; }
            DWORD returned = 0;
            if (!DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr)) {
                CloseHandle(h);
                sparseOk = false;
                break;
            }
            LARGE_INTEGER size{};
            size.QuadPart = static_cast<LONGLONG>(1024ull * 1024ull * 1024ull);   // 1 GB logical, no space used
            if (!SetFilePointerEx(h, size, nullptr, FILE_BEGIN) || !SetEndOfFile(h)) {
                CloseHandle(h);
                sparseOk = false;
                break;
            }
            CloseHandle(h);
            std::ofstream o(dir / L"meta.json", std::ios::binary);
            o << "{\"key\":\"" << key << "\",\"created\":" << (1000 + i) << ",\"lastUsed\":" << (1000 + i) << ",\"bytes\":1073741824}";
            keys.push_back(key);
        }
        if (!sparseOk) {
            std::cout << "[v0.14] sparse files unavailable: LRU eviction case skipped\n";
            EXPECT_TRUE(ClearPrerenderCache().Ok());
        } else {
            // Make the middle entry the most recently used one
            PrerenderSegment mid;
            mid.key = keys[1];
            EXPECT_TRUE(LookupPrerenderSegment(mid));
            PrerenderCacheStats st = QueryPrerenderCacheStats();
            EXPECT_EQ(st.entryCount, size_t(3));
            EXPECT_GT(st.totalBytes, kPrerenderCacheDefaultQuotaBytes);
            uint64_t removed = 0;
            EXPECT_TRUE(RunPrerenderCacheMaintenance(&removed).Ok());
            st = QueryPrerenderCacheStats();
            EXPECT_EQ(st.entryCount, size_t(2));
            EXPECT_LE(st.totalBytes, kPrerenderCacheDefaultQuotaBytes);
            EXPECT_FALSE(fs::exists(entriesDir / PathFromUtf8(keys[0])));   // oldest lastUsed evicted
            EXPECT_TRUE(fs::exists(entriesDir / PathFromUtf8(keys[1])));
            EXPECT_TRUE(fs::exists(entriesDir / PathFromUtf8(keys[2])));
            EXPECT_GE(removed, 1024ull * 1024ull * 1024ull);
            EXPECT_TRUE(ClearPrerenderCache().Ok());
        }
    }
    // Scheduler state: consistent with itself
    {
        PrerenderScheduleState s = QueryPrerenderScheduleState(false);
        EXPECT_FALSE(s.busy);
        EXPECT_EQ(s.CanStart(), s.onAc && s.idleMs >= kPrerenderMinIdleMs);
        PrerenderScheduleState b = QueryPrerenderScheduleState(true);
        EXPECT_TRUE(b.busy);
        EXPECT_FALSE(b.CanStart());
    }
}

// ---------------------------------------------------------------------------
// (k) Pre-render render + export reuse (+ CLI pre-render commands)
// ---------------------------------------------------------------------------
void TestPrerenderRenderAndReuse(bool cliAvailable) {
    ++g_testCases;
    EXPECT_TRUE(ClearPrerenderCache().Ok());
    Fixture fx(L"mortalsc_v014_prerender");
    EXPECT_TRUE(fx.ready);
    if (!fx.MakeScreen(30, 360, 320, 180, 220.0, true)) {   // 12 s
        EXPECT_TRUE(false);
        return;
    }
    const std::string pkg = PathToUtf8(fx.pkg);
    Result<EditTimeline> loaded = LoadEditTimeline(pkg);
    EXPECT_TRUE(loaded.Ok());
    EditTimeline tl = NormalizeEditTimeline(loaded.value).value;
    tl.derivedFromLegacyProject = false;
    EXPECT_TRUE(SaveEditTimeline(pkg, tl).Ok());
    Result<ProjectManifest> manifest = ReadProjectManifest(pkg);
    EXPECT_TRUE(manifest.Ok());
    TimelineExportOptions opts;
    opts.fps = 30;
    opts.quality = TimelineExportQuality::Compact;
    Result<TimelineExportEstimate> est = EstimateTimelineExport(tl, opts);
    EXPECT_TRUE(est.Ok());
    const ResolvedProjectCompositor resolved = ResolveEffectiveProjectCompositor(manifest.value);
    PrerenderKeyInputs inputs = BuildPrerenderKeyInputs(
        manifest.value, pkg, opts, est.value, resolved.settings, resolved.legacyCaptureMetadataMissing);
    std::vector<PrerenderSegment> plan = PlanPrerenderSegments(tl, 30);
    EXPECT_EQ(plan.size(), size_t(1));
    PrerenderSegment seg = plan[0];
    seg.key = ComputePrerenderSegmentKey(tl, inputs, seg.start100ns, seg.duration100ns);
    EXPECT_EQ(seg.duration100ns, S(12.0));
    PrerenderSegment lookup = seg;
    EXPECT_FALSE(LookupPrerenderSegment(lookup));

    // Pre-set cancel flag: nothing rendered, nothing stored
    {
        std::atomic<bool> cancel{true};
        PrerenderJobResult job = RenderPrerenderSegment(pkg, tl, inputs, seg, &cancel);
        EXPECT_FALSE(job.success);
        EXPECT_TRUE(job.cancelled);
        EXPECT_EQ(job.error.code, ErrorCode::Cancelled);
        EXPECT_FALSE(LookupPrerenderSegment(lookup));
        EXPECT_EQ(QueryPrerenderCacheStats().entryCount, size_t(0));
    }
    // Render the chunk
    PrerenderJobResult job = RenderPrerenderSegment(pkg, tl, inputs, seg, nullptr);
    EXPECT_TRUE(job.success);
    if (!job.success) {
        std::cerr << "[v0.14] prerender failed: " << job.error.message << "\n";
        return;
    }
    EXPECT_FALSE(job.cancelled);
    EXPECT_GT(job.bytes, 0ull);
    EXPECT_TRUE(fs::is_regular_file(PathFromUtf8(job.pathUtf8)));
    EXPECT_EQ(QueryPrerenderCacheStats().entryCount, size_t(1));
    EXPECT_EQ(QueryPrerenderCacheStats().totalBytes, fs::file_size(PathFromUtf8(job.pathUtf8)));
    EXPECT_TRUE(LookupPrerenderSegment(lookup));
    EXPECT_EQ(lookup.cachedBytes, job.bytes);
    // Grey code a frame of an export of this project shows: the code of the
    // source frame the floor rule selects for the frame's output time on the
    // project clock (range start + time since the export's own first frame;
    // greatest source timestamp <= it, first source frame held before the
    // first source timestamp). Source frame j shows code j (MakeScreen), and
    // decoders deliver frames in display order, so this holds for any encoder:
    // B-frame encoders (the software H.264 MFT on machines without a hardware
    // one) start a stream one frame after zero, which moves the timestamps of
    // source and export alike but never this relation.
    DecodedVideo screen;
    EXPECT_TRUE(DecodeMp4Frames(fx.screenMp4, screen));
    const double kLumaTolerance = 2.0;
    // Output times are read back from the decoded timestamps, which the
    // container / decoder truncate to 100 ns units (by a few units on B-frame
    // streams); half a frame of slack (30 fps) keeps an exact frame boundary
    // from falling on the previous source frame -- the next one is a full
    // frame away.
    const int64_t kHalfFrame100ns = S(1.0 / 60.0);
    auto floorRuleCode = [&screen](int64_t outputTime100ns) -> int {
        if (screen.frames.empty()) return -1;
        size_t j = 0;   // first source frame held
        for (size_t k = 0; k < screen.frames.size(); ++k) {
            if (screen.frames[k].ts100ns > outputTime100ns) break;
            j = k;
        }
        return static_cast<int>(j % 60);
    };
    auto floorRuleCodes = [&](const DecodedVideo& out, int64_t rangeStart100ns) -> std::vector<int> {
        std::vector<int> codes(out.frames.size(), -1);
        if (out.frames.empty()) return codes;
        const int64_t first = out.frames.front().ts100ns;
        for (size_t i = 0; i < out.frames.size(); ++i) {
            codes[i] = floorRuleCode(rangeStart100ns + (out.frames[i].ts100ns - first) + kHalfFrame100ns);
        }
        return codes;
    };
    // A B-frame between two different codes may blend them when the file is
    // (re-)encoded by a B-frame encoder; such frames are not judged.
    auto atCodeJump = [](const std::vector<int>& codes, size_t i) -> bool {
        return i > 0 && i + 1 < codes.size() && codes[i - 1] != codes[i + 1];
    };
    // Number of frames of an export that do not show the floor-rule code; the
    // first few are listed for the log.
    auto countOffFrames = [&](const DecodedVideo& out, const char* label, int64_t rangeStart100ns) -> size_t {
        if (!out.valid || out.frames.empty()) return out.frames.size() + 1u;
        const std::vector<int> codes = floorRuleCodes(out, rangeStart100ns);
        size_t off = 0;
        for (size_t i = 0; i < out.frames.size(); ++i) {
            if (codes[i] < 0 || atCodeJump(codes, i)) continue;
            if (std::abs(out.frames[i].meanY - GreyCodeY(codes[i])) <= kLumaTolerance) continue;
            if (off < 6) {
                std::cerr << "[v0.14] " << label << " frame " << i << " ts=" << out.frames[i].ts100ns
                          << " meanY=" << out.frames[i].meanY << " expected code " << codes[i] << std::endl;
            }
            ++off;
        }
        return off;
    };
    // The chunk is a 360-frame video-only segment showing the grey codes
    {
        DecodedVideo dv;
        EXPECT_TRUE(DecodeMp4Frames(PathFromUtf8(job.pathUtf8), dv));
        EXPECT_TRUE(dv.valid);
        EXPECT_EQ(dv.width, 320u);
        EXPECT_EQ(dv.height, 180u);
        EXPECT_GE(dv.frames.size(), size_t(360));
        EXPECT_EQ(countOffFrames(dv, "prerender chunk", 0), size_t(0));
        DecodedAudio da;
        EXPECT_FALSE(DecodeMp4Audio(PathFromUtf8(job.pathUtf8), da) && da.Frames() > 0);   // video only
    }
    // Export with cache reuse: one chunk decoded + re-encoded, 360 frames served
    TimelineExportOptions eo = opts;
    eo.usePrerenderCache = true;
    {
        // The v0.7 fast path (High quality, untouched single clip) is the
        // lossless stream copy and always beats decode + re-encode: turning the
        // cache on does not make an eligible project leave the fast path.
        TimelineExportOptions plain;               // defaults: High, Original, H264
        plain.fps = 30;
        EXPECT_TRUE(IsTimelineExportFastPathEligible(tl, plain, 30, 1));
        plain.usePrerenderCache = true;
        EXPECT_TRUE(IsTimelineExportFastPathEligible(tl, plain, 30, 1));   // lossless wins over reuse
        plain.fps = 60;                                                            // 60 fps export of a 30 fps source -> composing path
        EXPECT_FALSE(IsTimelineExportFastPathEligible(tl, plain, 30, 1));
        EXPECT_FALSE(IsTimelineExportFastPathEligible(tl, eo, 30, 1));    // Compact is never eligible
    }
    // High quality + cache on: the fast path is taken, no chunk is touched
    // (the editor enables the cache by default; byte-compatible outputs stay intact)
    {
        TimelineExportOptions fastAndCache;        // defaults: High, Original, H264
        fastAndCache.fps = 30;
        fastAndCache.usePrerenderCache = true;
        TimelineExportResult rf = ExportEditTimelineToMp4(pkg, tl, PathToUtf8(fx.root / L"fast_cache.mp4"), &fastAndCache);
        EXPECT_TRUE(rf.success);
        EXPECT_TRUE(rf.usedFastPath);
        EXPECT_EQ(rf.prerenderSegmentsUsed, 0u);
        EXPECT_EQ(rf.prerenderFrames, 0ull);
    }
    // Live reference: the same options rendered without the cache
    const fs::path outLive = fx.root / L"live.mp4";
    TimelineExportOptions lo = eo;
    lo.usePrerenderCache = false;
    TimelineExportResult rl = ExportEditTimelineToMp4(pkg, tl, PathToUtf8(outLive), &lo);
    EXPECT_TRUE(rl.success);
    if (!rl.success) {
        std::cerr << "[v0.14] live export failed: " << rl.error.message << "\n";
        return;
    }
    EXPECT_FALSE(rl.usedFastPath);
    EXPECT_EQ(rl.prerenderSegmentsUsed, 0u);
    EXPECT_EQ(rl.videoFramesWritten, 360u);
    DecodedVideo liveFull;
    EXPECT_TRUE(DecodeMp4Frames(outLive, liveFull));
    EXPECT_EQ(countOffFrames(liveFull, "live export", 0), size_t(0));
    const std::vector<int> liveCodes = floorRuleCodes(liveFull, 0);
    // Frames of an export against the live render of the same output times
    // (the v0.14 contract: cache reuse never changes the picture)
    auto countDifferingFrames = [&](const DecodedVideo& out, size_t liveIndex) -> size_t {
        if (!out.valid || !liveFull.valid) return out.frames.size() + 1u;
        const size_t n = std::min(out.frames.size(), liveFull.frames.size() > liveIndex ? liveFull.frames.size() - liveIndex : 0u);
        size_t differ = 0;
        for (size_t i = 0; i < n; ++i) {
            if (atCodeJump(liveCodes, liveIndex + i)) continue;
            if (std::abs(out.frames[i].meanY - liveFull.frames[liveIndex + i].meanY) > kLumaTolerance) ++differ;
        }
        return differ;
    };
    const fs::path outReuse = fx.root / L"reuse.mp4";
    TimelineExportResult r1 = ExportEditTimelineToMp4(pkg, tl, PathToUtf8(outReuse), &eo);
    EXPECT_TRUE(r1.success);
    if (!r1.success) {
        std::cerr << "[v0.14] reuse export failed: " << r1.error.message << "\n";
        return;
    }
    EXPECT_FALSE(r1.usedFastPath);
    EXPECT_EQ(r1.videoFramesWritten, 360u);
    EXPECT_EQ(r1.prerenderSegmentsUsed, 1u);
    EXPECT_EQ(r1.prerenderFrames, 360ull);
    EXPECT_GT(r1.audioFramesWritten, 0ull);     // audio is still mixed live
    EXPECT_FALSE(r1.htmlApplied);
    {
        DecodedVideo dv;
        EXPECT_TRUE(DecodeMp4Frames(outReuse, dv));
        EXPECT_GE(dv.frames.size(), size_t(360));
        // Cache reuse reproduces the live render frame for frame whichever
        // encoder wrote the chunk: its frame grid is indexed from its first
        // frame, so a stream that starts one frame after zero is read without
        // a shift.
        EXPECT_EQ(countOffFrames(dv, "reuse export", 0), size_t(0));
        EXPECT_EQ(countDifferingFrames(dv, 0), size_t(0));
        if (dv.valid && liveFull.valid && dv.frames.size() > 300 && liveFull.frames.size() > 300) {
            EXPECT_NEAR(dv.frames[15].meanY, liveFull.frames[15].meanY, kLumaTolerance);
            EXPECT_NEAR(dv.frames[300].meanY, liveFull.frames[300].meanY, kLumaTolerance);
        }
        DecodedAudio da;
        EXPECT_TRUE(DecodeMp4Audio(outReuse, da));
        EXPECT_TRUE(da.valid);
        EXPECT_GE(da.Frames(), 48000ull * 11ull);
    }
    // Range export starting inside the chunk (5 s .. 8 s): the chunk lookup
    // seeks to frame 150 of the chunk and reproduces the live frames of that
    // range
    {
        TimelineExportOptions ro = eo;
        ro.rangeStart100ns = S(5.0);
        ro.rangeEnd100ns = S(8.0);
        const fs::path outRange = fx.root / L"reuse_range.mp4";
        TimelineExportResult rr = ExportEditTimelineToMp4(pkg, tl, PathToUtf8(outRange), &ro);
        EXPECT_TRUE(rr.success);
        EXPECT_EQ(rr.videoFramesWritten, 90u);
        EXPECT_EQ(rr.prerenderSegmentsUsed, 1u);
        EXPECT_EQ(rr.prerenderFrames, 90ull);
        DecodedVideo dv;
        EXPECT_TRUE(DecodeMp4Frames(outRange, dv));
        EXPECT_EQ(countOffFrames(dv, "range reuse export", ro.rangeStart100ns), size_t(0));
        EXPECT_EQ(countDifferingFrames(dv, 150u), size_t(0));
    }
    // Audio-only tweak: same key -> still reused
    {
        EditTimeline t2 = tl;
        t2.audio.system.gainDb = -6.0;
        TimelineExportResult r2 = ExportEditTimelineToMp4(pkg, t2, PathToUtf8(fx.root / L"reuse2.mp4"), &eo);
        EXPECT_TRUE(r2.success);
        EXPECT_EQ(r2.prerenderSegmentsUsed, 1u);
        EXPECT_EQ(r2.prerenderFrames, 360ull);
    }
    // Resolution / visual changes invalidate -> rendered live
    {
        TimelineExportOptions o2 = eo;
        o2.resolution = TimelineExportResolution::P1080;
        TimelineExportResult r3 = ExportEditTimelineToMp4(pkg, tl, PathToUtf8(fx.root / L"live1080.mp4"), &o2);
        EXPECT_TRUE(r3.success);
        EXPECT_EQ(r3.prerenderSegmentsUsed, 0u);
        EXPECT_EQ(r3.prerenderFrames, 0ull);
        EXPECT_EQ(r3.estimate.width, 1920u);
        EditTimeline t2 = tl;
        BlurRegionClip b{};
        b.id = "blur-1";
        b.start100ns = S(1.0);
        b.duration100ns = S(1.0);
        b.track = 0;
        b.rect = NormalizedRect2D{0.1, 0.1, 0.3, 0.3};
        t2.visual.blurRegions.push_back(b);
        t2.visual.Sort();
        TimelineExportResult r4 = ExportEditTimelineToMp4(pkg, t2, PathToUtf8(fx.root / L"liveblur.mp4"), &eo);
        EXPECT_TRUE(r4.success);
        EXPECT_EQ(r4.prerenderSegmentsUsed, 0u);
        EXPECT_TRUE(r4.visualApplied);
    }
    // Partial range inside the chunk is served from the cache too
    {
        TimelineExportOptions o3 = eo;
        o3.rangeStart100ns = S(2.0);
        o3.rangeEnd100ns = S(5.0);
        TimelineExportResult r5 = ExportEditTimelineToMp4(pkg, tl, PathToUtf8(fx.root / L"range.mp4"), &o3);
        EXPECT_TRUE(r5.success);
        EXPECT_EQ(r5.prerenderSegmentsUsed, 1u);
        EXPECT_EQ(r5.prerenderFrames, 90ull);
        EXPECT_EQ(r5.videoFramesWritten, 90u);
    }
    // v0.13 subtitles on a cached project: the chunk carries them, so the key
    // covers the subtitle track (the chunk rendered without subtitles does
    // not serve a subtitled timeline, a cue edit invalidates), and a chunk
    // rendered with subtitles is reused without drawing them again: its
    // export shows the subtitle exactly once, like the live render.
    {
        EditTimeline ts = tl;
        SubtitleCue cue{};
        cue.id = "cue-1";
        cue.start100ns = S(0.5);
        cue.end100ns = S(11.5);
        cue.primaryText = "预渲染字幕缓存复用测试";
        cue.secondaryText = "Cached subtitle";
        // Red text at double size. Two measures per frame, both taken from the
        // same decoded picture: the red excess (R - B) of the subtitle band
        // (the grey picture has R == B, so this tells "text drawn" whatever
        // the grey level behind it) and the band's luma footprint, i.e. its
        // luma minus that of a patch of the same frame the subtitle never
        // covers (the backdrop darkens the band in proportion to the grey
        // level; a second backdrop pass would darken it by a further third
        // of it, 8 luma levels and more on this picture). A frame whose patch
        // differs from the live one was coded as "unchanged" by the final
        // encoder although the source moved on by one grey code (a rate
        // control decision the live export is free to take differently); it
        // is counted and left out of the footprint comparison.
        ts.subtitles.style.fontSizeScale = 2.0;
        ts.subtitles.style.primaryColorHex = "#FF0000";
        ts.subtitles.style.secondaryColorHex = "#FF0000";
        Result<EditTimeline> added = AddTimelineSubtitleCue(ts, cue);
        EXPECT_TRUE(added.Ok());
        if (!added.Ok()) {
            std::cerr << "[v0.14] add subtitle cue failed: " << added.error.message << "\n";
            return;
        }
        ts = added.value;
        // Chunk without subtitles + subtitled timeline: not reused (rendered live, with subtitles)
        TimelineExportResult rs0 = ExportEditTimelineToMp4(pkg, ts, PathToUtf8(fx.root / L"sub_before.mp4"), &eo);
        EXPECT_TRUE(rs0.success);
        EXPECT_EQ(rs0.prerenderSegmentsUsed, 0u);
        EXPECT_EQ(rs0.prerenderFrames, 0ull);
        EXPECT_TRUE(rs0.subtitlesApplied);
        EXPECT_GT(rs0.subtitleFrames, 300u);
        // Subtitled chunk; live reference and reuse of the same timeline
        PrerenderSegment subSeg = seg;
        subSeg.key = ComputePrerenderSegmentKey(ts, inputs, subSeg.start100ns, subSeg.duration100ns);
        EXPECT_NE(subSeg.key, seg.key);
        PrerenderJobResult jobSub = RenderPrerenderSegment(pkg, ts, inputs, subSeg, nullptr);
        EXPECT_TRUE(jobSub.success);
        if (!jobSub.success) {
            std::cerr << "[v0.14] subtitled prerender failed: " << jobSub.error.message << "\n";
            return;
        }
        EXPECT_GE(QueryPrerenderCacheStats().entryCount, size_t(2));
        TimelineExportOptions liveSubOpts = eo;
        liveSubOpts.usePrerenderCache = false;
        const fs::path outSubLive = fx.root / L"sub_live.mp4";
        const fs::path outSubReuse = fx.root / L"sub_reuse.mp4";
        TimelineExportResult rsLive = ExportEditTimelineToMp4(pkg, ts, PathToUtf8(outSubLive), &liveSubOpts);
        TimelineExportResult rsReuse = ExportEditTimelineToMp4(pkg, ts, PathToUtf8(outSubReuse), &eo);
        EXPECT_TRUE(rsLive.success);
        EXPECT_TRUE(rsReuse.success);
        EXPECT_EQ(rsReuse.prerenderSegmentsUsed, 1u);
        EXPECT_EQ(rsReuse.prerenderFrames, 360ull);
        EXPECT_TRUE(rsReuse.subtitlesApplied);
        struct SubProbe { double bandY = 0.0; double greyY = 0.0; double redExcess = 0.0; };
        using SubProbes = std::vector<SubProbe>;
        const LumaProbeRect subBand{60, 122, 260, 172};    // the subtitle box (centred, above the bottom margin)
        const LumaProbeRect greyPatch{80, 20, 240, 100};   // same frames, never covered by the subtitle
        auto decodeSubProbes = [&](const fs::path& p, SubProbes& out) {
            out = SubProbes{};
            DecodedVideo band, patch;
            EXPECT_TRUE(DecodeMp4Frames(p, band, 0, &subBand));
            EXPECT_TRUE(DecodeMp4Frames(p, patch, 0, &greyPatch));
            if (!band.valid || !patch.valid || band.frames.size() != patch.frames.size()) return false;
            out.reserve(band.frames.size());
            for (size_t i = 0; i < band.frames.size(); ++i) {
                SubProbe f;
                f.bandY = band.frames[i].probeMeanY;
                f.greyY = patch.frames[i].probeMeanY;
                f.redExcess = band.frames[i].probeMeanR - band.frames[i].probeMeanB;
                out.push_back(f);
            }
            return true;
        };
        SubProbes plain, liveSub, reuseSub;
        EXPECT_TRUE(decodeSubProbes(outLive, plain));
        EXPECT_TRUE(decodeSubProbes(outSubLive, liveSub));
        EXPECT_TRUE(decodeSubProbes(outSubReuse, reuseSub));
        const size_t n = std::min({plain.size(), liveSub.size(), reuseSub.size()});
        EXPECT_GE(n, size_t(360));
        const double kDrawnRedExcess = 6.0;      // R - B above this: the red text is in the band
        const double kMaxPictureRb = 2.0;        // |R - B| of the unsubtitled grey picture
        const double kBrightBandMinY = 80.0;     // frames bright enough for the dark backdrop to darken the band
        const double kMinBandDarkening = 10.0;   // on bright frames, the backdrop darkens the band by at least this
        const double kMaxGreyDiff = 1.0;         // patch luma difference taken for an encoder skip frame
        const double kFootprintTolerance = 4.0;  // band footprint (band - patch): live vs 2nd-gen H.264 reuse (a 2nd backdrop pass shifts by ~25-35)
        size_t liveDrawn = 0, brightFrames = 0, brightDarkened = 0, reuseDrawn = 0, skipped = 0, judged = 0, footprintOff = 0;
        double minLiveRed = 1e9, minReuseRed = 1e9, maxPlainRb = 0.0, maxRedDiff = 0.0;
        double maxLiveDarkening = 0.0, maxFootprintDiff = 0.0, sumFootprintDiff = 0.0;
        for (size_t i = 30; i < 345u && i < n; ++i) {   // inside the cue, past its fade-in
            maxPlainRb = std::max(maxPlainRb, std::abs(plain[i].redExcess));
            const bool liveHasText = liveSub[i].redExcess > kDrawnRedExcess;
            const bool reuseHasText = reuseSub[i].redExcess > kDrawnRedExcess;
            if (liveHasText) ++liveDrawn;
            if (reuseHasText) ++reuseDrawn;
            minLiveRed = std::min(minLiveRed, liveSub[i].redExcess);
            minReuseRed = std::min(minReuseRed, reuseSub[i].redExcess);
            maxRedDiff = std::max(maxRedDiff, std::abs(reuseSub[i].redExcess - liveSub[i].redExcess));
            const double darkening = plain[i].bandY - liveSub[i].bandY;
            maxLiveDarkening = std::max(maxLiveDarkening, darkening);
            if (plain[i].bandY >= kBrightBandMinY) {
                ++brightFrames;
                if (liveHasText && darkening > kMinBandDarkening) ++brightDarkened;
            }
            if (std::abs(reuseSub[i].greyY - liveSub[i].greyY) > kMaxGreyDiff) { ++skipped; continue; }
            const double d = std::abs((reuseSub[i].bandY - reuseSub[i].greyY) - (liveSub[i].bandY - liveSub[i].greyY));
            maxFootprintDiff = std::max(maxFootprintDiff, d);
            sumFootprintDiff += d;
            if (d > kFootprintTolerance) ++footprintOff;
            ++judged;
        }
        const double meanFootprintDiff = judged > 0 ? (sumFootprintDiff / static_cast<double>(judged)) : 999.0;
        // (1) the subtitle is in the live picture: red text on every frame inside
        //     the cue and dark backdrop darkening every bright frame (the
        //     unsubtitled export has no colour at all);
        // (2) the reused chunk carries it just the same (the chunk drew it);
        // (3) nothing was drawn a second time: the luma footprint of the
        //     backdrop in the reuse export matches the live one frame for frame
        //     within 2nd-gen compact H.264 quantization (well below a second
        //     backdrop pass).
        EXPECT_LT(maxPlainRb, kMaxPictureRb);
        EXPECT_GT(liveDrawn, size_t(300));
        EXPECT_GT(brightFrames, size_t(150));
        EXPECT_EQ(brightDarkened, brightFrames);
        EXPECT_EQ(reuseDrawn, liveDrawn);
        EXPECT_LT(skipped, size_t(15));
        EXPECT_GT(judged, size_t(300));
        EXPECT_EQ(footprintOff, size_t(0));
        EXPECT_LT(meanFootprintDiff, 1.5);
        std::cerr << "[v0.14] subtitle reuse: red excess > " << kDrawnRedExcess << " on " << liveDrawn << " live / "
                  << reuseDrawn << " reuse frames of 315 (min " << minLiveRed << " / " << minReuseRed << ", max diff "
                  << maxRedDiff << ", bright darkened " << brightDarkened << "/" << brightFrames << ", max band darkening "
                  << maxLiveDarkening << ", unsubtitled max |R-B| " << maxPlainRb << "), encoder skip frames " << skipped
                  << ", backdrop footprint live vs reuse mean " << meanFootprintDiff << " max " << maxFootprintDiff
                  << " over " << judged << " frames" << std::endl;
        // Editing the cue text invalidates the subtitled chunk
        EditTimeline ts2 = ts;
        ts2.subtitles.cues[0].primaryText = "改过的字幕";
        TimelineExportResult rs2 = ExportEditTimelineToMp4(pkg, ts2, PathToUtf8(fx.root / L"sub_changed.mp4"), &eo);
        EXPECT_TRUE(rs2.success);
        EXPECT_EQ(rs2.prerenderSegmentsUsed, 0u);
        EXPECT_EQ(rs2.prerenderFrames, 0ull);
        EXPECT_TRUE(rs2.subtitlesApplied);
    }
    // Corrupted cache entry (unreadable segment) falls back to a live render
    // of the same clip: the decoded picture is the live one (never black)
    {
        PrerenderSegment l = seg;
        EXPECT_TRUE(LookupPrerenderSegment(l));
        WriteJunkFile(PathFromUtf8(l.mp4PathUtf8), 64, 9);
        TimelineExportResult r6 = ExportEditTimelineToMp4(pkg, tl, PathToUtf8(fx.root / L"fallback.mp4"), &eo);
        EXPECT_TRUE(r6.success);
        EXPECT_EQ(r6.prerenderSegmentsUsed, 0u);
        EXPECT_EQ(r6.prerenderFrames, 0ull);
        EXPECT_EQ(r6.videoFramesWritten, 360u);
        DecodedVideo dv;
        EXPECT_TRUE(DecodeMp4Frames(fx.root / L"fallback.mp4", dv));
        EXPECT_GE(dv.frames.size(), size_t(360));
        EXPECT_EQ(countOffFrames(dv, "fallback export", 0), size_t(0));
        EXPECT_EQ(countDifferingFrames(dv, 0), size_t(0));
        // Beyond the code-grid helpers (which skip B-frames at code jumps):
        // every frame is the live frame (same encoder on both sides) and
        // none is black -- the grey codes are at 24..201, black at 16.
        const size_t nf = std::min(dv.frames.size(), liveFull.frames.size());
        EXPECT_GE(nf, size_t(360));
        size_t dark = 0, differLive = 0;
        double maxDiff = 0.0;
        for (size_t i = 0; i < nf; ++i) {
            if (dv.frames[i].meanY < 20.0) ++dark;
            const double d = std::abs(dv.frames[i].meanY - liveFull.frames[i].meanY);
            maxDiff = std::max(maxDiff, d);
            if (d > kLumaTolerance) ++differLive;
        }
        EXPECT_EQ(dark, size_t(0));
        EXPECT_EQ(differLive, size_t(0));
        std::cerr << "[v0.14] fallback export vs live: max diff " << maxDiff << " over " << nf << " frames" << std::endl;
    }
    // Cache reuse off -> nothing used (High quality takes the v0.7 fast path as before)
    {
        TimelineExportOptions off;                  // defaults: High, Original, H264
        off.fps = 30;
        TimelineExportResult r7 = ExportEditTimelineToMp4(pkg, tl, PathToUtf8(fx.root / L"plain.mp4"), &off);
        EXPECT_TRUE(r7.success);
        EXPECT_EQ(r7.prerenderSegmentsUsed, 0u);
        EXPECT_TRUE(r7.usedFastPath);
    }
    // Estimate reports html (none here) and never touches the cache
    {
        TimelineExportOptions estOpts = opts;
        estOpts.estimateOnly = true;
        estOpts.usePrerenderCache = true;
        TimelineExportResult r8 = ExportEditTimelineToMp4(pkg, tl, "", &estOpts);
        EXPECT_TRUE(r8.success);
        EXPECT_EQ(r8.prerenderSegmentsUsed, 0u);
    }

    // CLI surface of the cache
    if (!cliAvailable) return;
    EXPECT_TRUE(ClearPrerenderCache().Ok());
    auto runOk = [&](const std::vector<std::string>& args, const std::vector<std::string>& needles) {
        std::string out;
        const int rc = RunCli(out, args);
        EXPECT_EQ(rc, 0);
        if (rc != 0) std::cerr << out << "\n";
        for (const auto& n : needles) ExpectCliOutputContains(out, n);
        return out;
    };
    runOk({"--prerender-cache-stats"}, {"PRERENDER_CACHE entries=0 totalBytes=0", "stale=0", "quotaBytes=2147483648", "onAc=", "idleMs="});
    const std::string out1 = runOk({"--prerender-cache-run", pkg, "--export-quality", "compact"},
                                   {"PRERENDER_RUN ok=1 planned=1 rendered=1 cached=0 failed=0", "bytes="});
    EXPECT_GT(std::stoull(CliValue(out1, "bytes")), 0ull);
    const std::string out2 = runOk({"--prerender-cache-run", pkg, "--export-quality", "compact"},
                                   {"PRERENDER_RUN ok=1 planned=1 rendered=0 cached=1 failed=0"});
    runOk({"--prerender-cache-stats"}, {"PRERENDER_CACHE entries=1", "total="});
    runOk({"--timeline-export", pkg, PathToUtf8(fx.root / L"cli_reuse.mp4"), "--use-prerender-cache", "--export-quality", "compact"},
          {"TIMELINE_EXPORT success=1", "prerenderSegments=1 prerenderFrames=360", "fastPath=0"});
    // A different quality has no cached chunk
    runOk({"--timeline-export", pkg, PathToUtf8(fx.root / L"cli_live.mp4"), "--use-prerender-cache", "--export-quality", "high"},
          {"TIMELINE_EXPORT success=1", "prerenderSegments=0 prerenderFrames=0"});
    // Estimate never consults the cache
    runOk({"--timeline-export", pkg, "--estimate-only", "--use-prerender-cache", "--export-quality", "compact"}, {"TIMELINE_ESTIMATE", " html=0"});
    // No pre-renderable clip -> nothing to do
    {
        Fixture fx2(L"mortalsc_v014_prerender_short");
        EXPECT_TRUE(fx2.ready && fx2.MakeScreen(30, 60));
        runOk({"--prerender-cache-run", PathToUtf8(fx2.pkg), "--export-quality", "compact"}, {"PRERENDER_RUN ok=1 planned=0 rendered=0 cached=0 failed=0"});
    }
    const std::string outClr = runOk({"--prerender-cache-clear"}, {"PRERENDER_CACHE_CLEAR ok=1 removedBytes="});
    EXPECT_GT(std::stoull(CliValue(outClr, "removedBytes")), 0ull);
    runOk({"--prerender-cache-stats"}, {"PRERENDER_CACHE entries=0 totalBytes=0"});
    (void)out2;
    // Editor preference (toolbar toggle): on by default, remembered in the
    // config, survives the JSON round trip; a missing key keeps the default.
    {
        AppConfig cfg = MakeDefaultAppConfig();
        EXPECT_TRUE(cfg.editor.prerenderCacheEnabled);
        cfg.editor.prerenderCacheEnabled = false;
        const std::string json = SerializeAppConfigToJson(cfg);
        EXPECT_TRUE(json.find("\"editorPrerenderCacheEnabled\": false") != std::string::npos);
        AppConfig back = ParseAppConfigFromJson(json);
        EXPECT_FALSE(back.editor.prerenderCacheEnabled);
        EXPECT_TRUE(back.editor.lowResPreview == cfg.editor.lowResPreview);
        EXPECT_TRUE(ParseAppConfigFromJson("{}").editor.prerenderCacheEnabled);
        AppConfig on = MakeDefaultAppConfig();
        EXPECT_TRUE(SerializeAppConfigToJson(on).find("\"editorPrerenderCacheEnabled\": true") != std::string::npos);
    }
}

// ---------------------------------------------------------------------------
// (l) WebView2 engine: determinism, layout, PNG, missing-runtime seam
// ---------------------------------------------------------------------------
bool EngineAvailable() {
    HtmlMotionEngine::SetDisabledForTest(false);
    return HtmlMotionEngine::Shared().Probe() == HtmlMotionEngine::Availability::Available;
}

void TestEngine() {
    ++g_testCases;
    // Guidance text: official page, explicit "no download" promise
    const std::string guidance = HtmlMotionEngine::MissingRuntimeGuidance();
    EXPECT_TRUE(Contains(guidance, "WebView2"));
    EXPECT_TRUE(Contains(guidance, "https://developer.microsoft.com/microsoft-edge/webview2/"));
    EXPECT_TRUE(Contains(guidance, "不会自动下载"));
    EXPECT_TRUE(Contains(guidance, "其余功能不受影响"));

    // Layout parser
    {
        const std::vector<HtmlMotionElementBox> boxes = ParseHtmlMotionElementLayout(
            "[{\"id\":\"title\",\"type\":\"text\",\"hidden\":false,\"x\":0.1,\"y\":0.2,\"w\":0.5,\"h\":0.1},"
            "{\"id\":\"camera-slot\",\"type\":\"camera-slot\",\"hidden\":true,\"x\":0,\"y\":0,\"w\":0,\"h\":0},"
            "{\"id\":\"card\",\"type\":\"bogus\",\"hidden\":false,\"x\":1,\"y\":1,\"w\":0.2,\"h\":0.2}]");
        EXPECT_EQ(boxes.size(), size_t(3));
        EXPECT_EQ(boxes[0].id, std::string("title"));
        EXPECT_EQ(boxes[0].type, MotionElementType::Text);
        EXPECT_NEAR(boxes[0].x, 0.1, 1e-12);
        EXPECT_NEAR(boxes[0].w, 0.5, 1e-12);
        EXPECT_TRUE(boxes[1].hidden);
        EXPECT_EQ(boxes[1].type, MotionElementType::CameraSlot);
        EXPECT_EQ(boxes[2].type, MotionElementType::Text);   // unknown type -> default
        EXPECT_TRUE(ParseHtmlMotionElementLayout("not json").empty());
        EXPECT_TRUE(ParseHtmlMotionElementLayout("{}").empty());
        EXPECT_TRUE(ParseHtmlMotionElementLayout("").empty());
        EXPECT_EQ(ParseHtmlMotionElementLayout("[1,2]").size(), size_t(0));   // non-objects skipped
    }
    // PNG writer
    {
        TempDir tmp(L"mortalsc_v014_png");
        HtmlMotionBitmap bm;
        ErrorInfo e = HtmlMotionEngine::WritePngFile(bm, PathToUtf8(tmp.dir / L"a.png"));
        EXPECT_FALSE(e.Ok());
        bm.width = 2;
        bm.height = 2;
        e = HtmlMotionEngine::WritePngFile(bm, PathToUtf8(tmp.dir / L"a.png"));
        EXPECT_FALSE(e.Ok());   // size mismatch
        bm.bgra = MakeSolidBgra(2, 2, 10, 20, 30, 128);
        e = HtmlMotionEngine::WritePngFile(bm, PathToUtf8(tmp.dir / L"a.png"));
        EXPECT_TRUE(e.Ok());
        std::vector<uint8_t> bytes;
        EXPECT_TRUE(ReadFileBytes(tmp.dir / L"a.png", bytes));
        EXPECT_GT(bytes.size(), size_t(8));
        const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        EXPECT_TRUE(bytes.size() >= 8 && std::memcmp(bytes.data(), sig, 8) == 0);
        // Deterministic output
        EXPECT_TRUE(HtmlMotionEngine::WritePngFile(bm, PathToUtf8(tmp.dir / L"b.png")).Ok());
        std::vector<uint8_t> bytes2;
        ReadFileBytes(tmp.dir / L"b.png", bytes2);
        EXPECT_EQ(bytes, bytes2);
        EXPECT_FALSE(HtmlMotionEngine::WritePngFile(bm, "").Ok());
    }
    // Render request builder
    {
        HtmlMotionClipData d = MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList);
        d.params["title"] = "T";
        MotionElementEdit ed{};
        ed.elementId = "title";
        ed.scale = 2.0;
        d.edits = {ed};
        d.showCameraSlot = true;
        d.slotCornerRadius = 0.3;
        HtmlMotionRenderRequest req = MakeHtmlMotionRenderRequest(d, 1.5, 640, 360, true, false, "C:/pkg");
        EXPECT_EQ(req.templateId, "bullet-list");
        EXPECT_EQ(req.params.at("title"), std::string("T"));
        EXPECT_EQ(req.params.at("accent"), std::string("#34D399"));
        EXPECT_EQ(req.params.size(), size_t(3));
        EXPECT_EQ(req.edits.size(), size_t(1));
        EXPECT_NEAR(req.localSec, 1.5, 1e-12);
        EXPECT_EQ(req.width, 640u);
        EXPECT_EQ(req.height, 360u);
        EXPECT_TRUE(req.showCameraSlot);
        EXPECT_NEAR(req.slotCornerRadius, 0.3, 1e-12);
        EXPECT_TRUE(req.cameraAvailable);
        EXPECT_FALSE(req.editorMode);
        EXPECT_EQ(req.packageDirUtf8, std::string("C:/pkg"));
        // Unknown template: params stay empty
        HtmlMotionClipData u;
        u.templateId = "nope";
        EXPECT_TRUE(MakeHtmlMotionRenderRequest(u, 0, 10, 10, false, false, "").params.empty());
    }

    HtmlMotionEngine& engine = HtmlMotionEngine::Shared();
    EXPECT_FALSE(HtmlMotionEngine::IsDisabledForTest());
    const HtmlMotionEngine::Availability avail = engine.Probe();
    const bool canRender = avail == HtmlMotionEngine::Availability::Available;
    EXPECT_NE(avail, HtmlMotionEngine::Availability::Unknown);
    if (canRender) {
        EXPECT_EQ(engine.availability(), HtmlMotionEngine::Availability::Available);
        EXPECT_FALSE(engine.runtimeVersion().empty());
        std::cout << "[v0.14] WebView2 runtime " << engine.runtimeVersion() << "\n";
    } else {
        std::cout << "[v0.14] WebView2 runtime not available (" << (avail == HtmlMotionEngine::Availability::RuntimeMissing ? "missing" : "unavailable")
                  << "): render cases skipped\n";
        EXPECT_TRUE(engine.runtimeVersion().empty() || avail != HtmlMotionEngine::Availability::RuntimeMissing);
    }
    // Invalid requests fail before the engine is consulted
    {
        HtmlMotionBitmap bm;
        HtmlMotionRenderRequest bad = MakeHtmlMotionRenderRequest(MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList), 0.0, 0, 0, false, false, "");
        EXPECT_FALSE(engine.RenderFrame(bad, bm, nullptr).Ok());
        bad.width = 16;
        bad.height = 16;
        bad.templateId = "nope";
        EXPECT_FALSE(engine.RenderFrame(bad, bm, nullptr).Ok());
        bad.templateId = "bullet-list";
        bad.localSec = std::numeric_limits<double>::quiet_NaN();
        ErrorInfo e = engine.RenderFrame(bad, bm, nullptr);
        EXPECT_FALSE(e.Ok());
        EXPECT_EQ(e.code, ErrorCode::InvalidArgument);
    }
    // An image slot that leaves the package is rejected by the engine itself
    // (canonical path re-check), although the file exists right next to it
    if (canRender) {
        TempDir tmp(L"mortalsc_v014_escape");
        fs::create_directories(tmp.dir / L"pkg" / L"html-motion");
        const std::string pkgDir = PathToUtf8(tmp.dir / L"pkg");
        std::vector<uint8_t> px(8 * 8 * 4, 200);
        EXPECT_TRUE(SaveBgraBufferToPng(px.data(), 8, 8, PathToUtf8(tmp.dir / L"outside.png")).Ok());
        EXPECT_TRUE(SaveBgraBufferToPng(px.data(), 8, 8, pkgDir + "/html-motion/inside.png").Ok());
        HtmlMotionClipData d = MakeHtmlMotionClipData(HtmlMotionTemplateId::CodeExplainer);
        MotionElementEdit img{};
        img.elementId = "image";
        img.imagePath = "html-motion/inside.png";
        d.edits = {img};
        HtmlMotionBitmap bmImg;
        EXPECT_TRUE(engine.RenderFrame(MakeHtmlMotionRenderRequest(d, 0.5, 320, 180, false, false, pkgDir), bmImg, nullptr).Ok());
        img.imagePath = "../outside.png";
        d.edits = {img};
        ErrorInfo esc = engine.RenderFrame(MakeHtmlMotionRenderRequest(d, 0.5, 320, 180, false, false, pkgDir), bmImg, nullptr);
        EXPECT_FALSE(esc.Ok());
        EXPECT_EQ(esc.code, ErrorCode::InvalidArgument);
        EXPECT_TRUE(Contains(esc.message, "图片不存在"));
        d.edits.clear();
        img.imagePath = "html-motion/../../outside.png";
        d.edits = {img};
        EXPECT_FALSE(engine.RenderFrame(MakeHtmlMotionRenderRequest(d, 0.5, 320, 180, false, false, pkgDir), bmImg, nullptr).Ok());
    }

    HtmlMotionBitmap bm;
    std::vector<HtmlMotionElementBox> boxes;
    auto findBox = [&](const std::string& id) -> const HtmlMotionElementBox* {
        for (const auto& b : boxes) {
            if (b.id == id) return &b;
        }
        return nullptr;
    };
    if (canRender) {
        const uint64_t framesBefore = engine.stats().framesRendered;
        // chapter-opener: opaque background at t >= 1.6 s, fully transparent at t = 0
        HtmlMotionRenderRequest req = MakeHtmlMotionRenderRequest(
            MakeHtmlMotionClipData(HtmlMotionTemplateId::ChapterOpener), 2.0, 320, 180, false, true, "");
        ErrorInfo e = engine.RenderFrame(req, bm, &boxes);
        EXPECT_TRUE(e.Ok());
        if (!e.Ok()) std::cerr << "[v0.14] render failed: " << e.message << "\n";
        EXPECT_EQ(bm.width, 320u);
        EXPECT_EQ(bm.height, 180u);
        EXPECT_EQ(bm.bgra.size(), size_t(320) * 180 * 4);
        EXPECT_EQ(CountAlphaNonZero(bm), size_t(320) * 180);
        EXPECT_GT(engine.stats().framesRendered, framesBefore);
        // Layout boxes: every declared element, canvas fractions, camera slot hidden when not shown
        EXPECT_EQ(boxes.size(), GetHtmlMotionTemplateInfo(HtmlMotionTemplateId::ChapterOpener).elements.size());
        const HtmlMotionElementBox* title = findBox("title");
        EXPECT_NE(title, nullptr);
        if (title) {
            EXPECT_EQ(title->type, MotionElementType::Text);
            EXPECT_FALSE(title->hidden);
            EXPECT_GT(title->w, 0.0);
            EXPECT_GT(title->h, 0.0);
            EXPECT_GE(title->x, 0.0);
            EXPECT_GE(title->y, 0.0);
            EXPECT_LE(title->x + title->w, 1.0 + 1e-6);
            EXPECT_LE(title->y + title->h, 1.0 + 1e-6);
        }
        const HtmlMotionElementBox* slot = findBox("camera-slot");
        EXPECT_NE(slot, nullptr);
        if (slot) EXPECT_TRUE(slot->hidden);
        // Deterministic: same t -> identical pixels
        HtmlMotionBitmap bm2;
        EXPECT_TRUE(engine.RenderFrame(req, bm2, nullptr).Ok());
        EXPECT_EQ(bm.bgra, bm2.bgra);
        EXPECT_TRUE(engine.RenderFrame(req, bm2, nullptr).Ok());
        EXPECT_EQ(bm.bgra, bm2.bgra);
        // A different t differs (motion)
        HtmlMotionBitmap bmT;
        req.localSec = 2.5;
        EXPECT_TRUE(engine.RenderFrame(req, bmT, nullptr).Ok());
        EXPECT_NE(bm.bgra, bmT.bgra);
        // t = 0: fully transparent
        req.localSec = 0.0;
        HtmlMotionBitmap bm0;
        EXPECT_TRUE(engine.RenderFrame(req, bm0, nullptr).Ok());
        EXPECT_EQ(CountAlphaNonZero(bm0), 0ull);
        // Camera slot shown in editor mode: placeholder visible, box within the canvas
        req.localSec = 2.0;
        req.showCameraSlot = true;
        EXPECT_TRUE(engine.RenderFrame(req, bm2, &boxes).Ok());
        slot = findBox("camera-slot");
        EXPECT_NE(slot, nullptr);
        if (slot) {
            EXPECT_FALSE(slot->hidden);
            EXPECT_NEAR(slot->x, 0.70, 0.02);
            EXPECT_NEAR(slot->y, 0.66, 0.02);
            EXPECT_NEAR(slot->w, 0.24, 0.02);
            EXPECT_NEAR(slot->h, 0.28, 0.02);
        }
        EXPECT_NE(bm.bgra, bm2.bgra);
        // Custom slot rect + radius
        req.cameraSlotRect = NormalizedRect2D{0.1, 0.1, 0.3, 0.3};
        req.slotCornerRadius = 0.5;
        EXPECT_TRUE(engine.RenderFrame(req, bm2, &boxes).Ok());
        slot = findBox("camera-slot");
        EXPECT_NE(slot, nullptr);
        if (slot) {
            EXPECT_NEAR(slot->x, 0.1, 0.02);
            EXPECT_NEAR(slot->w, 0.3, 0.02);
        }
        // Camera available (export mode): the slot frame turns transparent, element still present
        req.cameraAvailable = true;
        req.editorMode = false;
        HtmlMotionBitmap bmCam;
        EXPECT_TRUE(engine.RenderFrame(req, bmCam, &boxes).Ok());
        slot = findBox("camera-slot");
        EXPECT_NE(slot, nullptr);
        if (slot) EXPECT_FALSE(slot->hidden);
        // Parameters change the picture; title text param flows into the document
        req = MakeHtmlMotionRenderRequest(MakeHtmlMotionClipData(HtmlMotionTemplateId::ChapterOpener), 2.0, 320, 180, false, true, "");
        HtmlMotionBitmap bmP;
        EXPECT_TRUE(engine.RenderFrame(req, bmP, nullptr).Ok());
        EXPECT_EQ(bmP.bgra, bm.bgra);
        req.params["title"] = "另一个完全不同的标题文字";
        req.params["number"] = "07";
        HtmlMotionBitmap bmP2;
        EXPECT_TRUE(engine.RenderFrame(req, bmP2, nullptr).Ok());
        EXPECT_NE(bmP.bgra, bmP2.bgra);
        req.params["accent"] = "#FF0000";
        HtmlMotionBitmap bmP3;
        EXPECT_TRUE(engine.RenderFrame(req, bmP3, nullptr).Ok());
        EXPECT_NE(bmP2.bgra, bmP3.bgra);
        // Element edits: hide / move / scale / rotate / color / weight
        req.params.clear();
        req.edits.clear();
        MotionElementEdit ed{};
        ed.elementId = "title";
        ed.hidden = true;
        req.edits = {ed};
        HtmlMotionBitmap bmH;
        EXPECT_TRUE(engine.RenderFrame(req, bmH, &boxes).Ok());
        EXPECT_NE(bmH.bgra, bm.bgra);
        title = findBox("title");
        EXPECT_NE(title, nullptr);
        if (title) EXPECT_TRUE(title->hidden);
        // The background (not an editable element) is untouched by hiding the title
        double r = 0, g = 0, b = 0;
        MeanRegionRgb(bm.bgra, 320, 180, 0, 0, 20, 20, r, g, b);
        double r2 = 0, g2 = 0, b2 = 0;
        MeanRegionRgb(bmH.bgra, 320, 180, 0, 0, 20, 20, r2, g2, b2);
        EXPECT_NEAR(r, r2, 1.0);
        EXPECT_NEAR(g, g2, 1.0);
        EXPECT_NEAR(b, b2, 1.0);
        ed = MotionElementEdit{};
        ed.elementId = "title";
        ed.offsetX = 0.2;
        ed.offsetY = 0.1;
        ed.scale = 1.5;
        ed.rotationDeg = 20.0;
        ed.color = "#00FF00";
        ed.fontWeight = 900;
        // Unedited box first: the edit transform is measured against it
        req.edits.clear();
        HtmlMotionBitmap bmBase;
        EXPECT_TRUE(engine.RenderFrame(req, bmBase, &boxes).Ok());
        HtmlMotionElementBox baseTitle{};
        {
            const HtmlMotionElementBox* b0 = findBox("title");
            EXPECT_NE(b0, nullptr);
            if (b0) baseTitle = *b0;
        }
        req.edits = {ed};
        HtmlMotionBitmap bmE;
        EXPECT_TRUE(engine.RenderFrame(req, bmE, &boxes).Ok());
        EXPECT_NE(bmE.bgra, bm.bgra);
        title = findBox("title");
        EXPECT_NE(title, nullptr);
        if (title) {
            EXPECT_FALSE(title->hidden);
            // transform-origin is the centre: translate(0.2, 0.1) moves the centre by exactly that,
            // rotate(20deg) + scale(1.5) only enlarge the axis-aligned box around it.
            const double dx = (title->x + title->w / 2) - (baseTitle.x + baseTitle.w / 2);
            const double dy = (title->y + title->h / 2) - (baseTitle.y + baseTitle.h / 2);
            if (std::abs(dx - 0.2) > 0.015 || std::abs(dy - 0.1) > 0.015) {
                std::cerr << "[v0.14] title centre moved by (" << dx << ", " << dy << ")\n";
            }
            EXPECT_NEAR(dx, 0.2, 0.015);
            EXPECT_NEAR(dy, 0.1, 0.015);
            EXPECT_GT(title->w, baseTitle.w);
            EXPECT_GT(title->h, baseTitle.h);
        }
        // Edits on a shape element
        MotionElementEdit bar{};
        bar.elementId = "accent-bar";
        bar.hidden = true;
        req.edits = {bar};
        HtmlMotionBitmap bmS;
        EXPECT_TRUE(engine.RenderFrame(req, bmS, &boxes).Ok());
        EXPECT_NE(bmS.bgra, bm.bgra);
        const HtmlMotionElementBox* barBox = findBox("accent-bar");
        EXPECT_NE(barBox, nullptr);
        if (barBox) EXPECT_TRUE(barBox->hidden);
        // Non-opaque template: transparent background with visible card pixels
        req = MakeHtmlMotionRenderRequest(MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList), 2.0, 320, 180, false, true, "");
        HtmlMotionBitmap bmB;
        EXPECT_TRUE(engine.RenderFrame(req, bmB, &boxes).Ok());
        EXPECT_GT(CountAlphaNonZero(bmB), 1000ull);
        EXPECT_LT(CountAlphaNonZero(bmB), size_t(320) * 180);
        EXPECT_EQ(boxes.size(), GetHtmlMotionTemplateInfo(HtmlMotionTemplateId::BulletList).elements.size());
        // Lines param drives the number of visible rows
        req.params["items"] = "一\n二";
        HtmlMotionBitmap bmB2;
        EXPECT_TRUE(engine.RenderFrame(req, bmB2, &boxes).Ok());
        EXPECT_NE(bmB.bgra, bmB2.bgra);
        const HtmlMotionElementBox* line3 = findBox("line-3");
        EXPECT_NE(line3, nullptr);
        if (line3) EXPECT_TRUE(line3->hidden);
        // Code template with an image slot replaced by a package image
        {
            TempDir tmp(L"mortalsc_v014_engine_img");
            const std::string pkg = PathToUtf8(tmp.dir);
            std::vector<uint8_t> red = MakeSolidBgra(32, 32, 0, 0, 255);
            EXPECT_TRUE(SaveBgraBufferToPng(red.data(), 32, 32, pkg + "/a.png").Ok());
            HtmlMotionClipData d = MakeHtmlMotionClipData(HtmlMotionTemplateId::CodeExplainer);
            MotionElementEdit img{};
            img.elementId = "image";
            img.imagePath = "a.png";
            d.edits = {img};
            HtmlMotionRenderRequest r = MakeHtmlMotionRenderRequest(d, 3.0, 320, 180, false, true, pkg);
            HtmlMotionBitmap bmI;
            EXPECT_TRUE(engine.RenderFrame(r, bmI, &boxes).Ok());
            EXPECT_EQ(boxes.size(), GetHtmlMotionTemplateInfo(HtmlMotionTemplateId::CodeExplainer).elements.size());
            const HtmlMotionElementBox* image = findBox("image");
            EXPECT_NE(image, nullptr);
            if (image) {
                EXPECT_EQ(image->type, MotionElementType::Image);
                EXPECT_FALSE(image->hidden);
                // The replaced image is opaque blue inside its box
                const uint32_t cx = static_cast<uint32_t>((image->x + image->w * 0.5) * 320.0);
                const uint32_t cy = static_cast<uint32_t>((image->y + image->h * 0.5) * 180.0);
                if (cx < 320 && cy < 180) {
                    const uint8_t* p = bmI.bgra.data() + (static_cast<size_t>(cy) * 320 + cx) * 4u;
                    if (p[3] <= 200 || p[2] <= p[0] + 60) {
                        std::cerr << "[v0.14] image centre pixel bgra=" << int(p[0]) << "," << int(p[1]) << "," << int(p[2]) << "," << int(p[3])
                                  << " box=" << image->x << "," << image->y << "," << image->w << "," << image->h << "\n";
                    }
                    EXPECT_GT(p[3], 200);
                    EXPECT_GT(p[2], p[0] + 60);   // red dominant (BGRA)
                }
            }
            // Same request again -> identical
            HtmlMotionBitmap bmI2;
            EXPECT_TRUE(engine.RenderFrame(r, bmI2, nullptr).Ok());
            EXPECT_EQ(bmI.bgra, bmI2.bgra);
            // Missing image file: the request fails clearly
            img.imagePath = "missing.png";
            d.edits = {img};
            HtmlMotionRenderRequest r2 = MakeHtmlMotionRenderRequest(d, 3.0, 320, 180, false, true, pkg);
            HtmlMotionBitmap bmM;
            EXPECT_FALSE(engine.RenderFrame(r2, bmM, nullptr).Ok());
        }
        // Ending-follow template renders with its avatar placeholder
        req = MakeHtmlMotionRenderRequest(MakeHtmlMotionClipData(HtmlMotionTemplateId::EndingFollow), 2.0, 320, 180, false, true, "");
        HtmlMotionBitmap bmF;
        EXPECT_TRUE(engine.RenderFrame(req, bmF, &boxes).Ok());
        EXPECT_GT(CountAlphaNonZero(bmF), 1000ull);
        EXPECT_NE(findBox("avatar"), nullptr);
        // Large canvas renders at the requested size
        req = MakeHtmlMotionRenderRequest(MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList), 1.0, 1280, 720, false, true, "");
        HtmlMotionBitmap bmL;
        EXPECT_TRUE(engine.RenderFrame(req, bmL, nullptr).Ok());
        EXPECT_EQ(bmL.width, 1280u);
        EXPECT_EQ(bmL.height, 720u);
        EXPECT_EQ(bmL.bgra.size(), size_t(1280) * 720 * 4);
        // Invalid size
        req.width = 0;
        EXPECT_FALSE(engine.RenderFrame(req, bmL, nullptr).Ok());
        EXPECT_TRUE(bmL.bgra.empty());
    }

    // Test seam: forced "runtime missing" without touching the real engine
    HtmlMotionEngine::SetDisabledForTest(true);
    EXPECT_TRUE(HtmlMotionEngine::IsDisabledForTest());
    EXPECT_EQ(engine.Probe(), HtmlMotionEngine::Availability::RuntimeMissing);
    EXPECT_EQ(engine.availability(), HtmlMotionEngine::Availability::RuntimeMissing);
    EXPECT_TRUE(engine.runtimeVersion().empty());
    {
        HtmlMotionRenderRequest req = MakeHtmlMotionRenderRequest(MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList), 1.0, 64, 64, false, true, "");
        ErrorInfo e = engine.RenderFrame(req, bm, &boxes);
        EXPECT_FALSE(e.Ok());
        EXPECT_EQ(e.code, ErrorCode::RuntimeError);
        EXPECT_TRUE(Contains(e.message, "WebView2"));
        EXPECT_TRUE(Contains(e.message, "https://developer.microsoft.com/microsoft-edge/webview2/"));
        EXPECT_TRUE(Contains(e.message, "不会自动下载"));
        EXPECT_TRUE(bm.bgra.empty());
        EXPECT_TRUE(boxes.empty());
        EXPECT_FALSE(engine.lastError().empty());
    }
    // Re-enabling restores the real availability (even with the engine thread running)
    HtmlMotionEngine::SetDisabledForTest(false);
    EXPECT_FALSE(HtmlMotionEngine::IsDisabledForTest());
    if (canRender) {
        EXPECT_EQ(engine.Probe(), HtmlMotionEngine::Availability::Available);
        EXPECT_FALSE(engine.runtimeVersion().empty());
        HtmlMotionRenderRequest req = MakeHtmlMotionRenderRequest(MakeHtmlMotionClipData(HtmlMotionTemplateId::BulletList), 1.0, 64, 64, false, true, "");
        EXPECT_TRUE(engine.RenderFrame(req, bm, nullptr).Ok());
        EXPECT_EQ(bm.width, 64u);
    } else {
        EXPECT_EQ(engine.Probe(), avail);
    }
}

// ---------------------------------------------------------------------------
// (m) Preview == export parity, (n) WebView2-missing fallbacks
// ---------------------------------------------------------------------------
void TestPreviewExportParity(bool canRender) {
    ++g_testCases;
    Fixture fx(L"mortalsc_v014_parity");
    EXPECT_TRUE(fx.ready);
    if (!fx.MakeScreen(30, 120, 320, 180, 220.0, true)) {   // 4 s
        EXPECT_TRUE(false);
        return;
    }
    const std::string pkg = PathToUtf8(fx.pkg);
    Result<EditTimeline> loaded = LoadEditTimeline(pkg);
    EXPECT_TRUE(loaded.Ok());
    EditTimeline base = loaded.value;
    base.derivedFromLegacyProject = false;
    EditTimeline tl = AddHtmlMotionOverlay(base, MakeOverlay("hclip-1", 0.5, 3.0)).value;   // bullet-list 0.5..3.5
    tl = InsertHtmlMotionTransition(tl, HtmlMotionTemplateId::ChapterOpener, S(1.0), S(1.0)).value;   // 1..2 s
    EXPECT_EQ(tl.Duration100ns(), S(5.0));
    EXPECT_EQ(tl.clips.size(), size_t(3));
    const std::string motionId = tl.clips[1].id;
    EXPECT_EQ(tl.clips[1].kind, EditClipKind::Motion);
    TimelineExportOptions opts;
    opts.fps = 30;
    opts.quality = TimelineExportQuality::Compact;
    // Estimate reports the html track; fast path ineligible while html is present
    {
        Result<TimelineExportEstimate> est = EstimateTimelineExport(tl, opts);
        EXPECT_TRUE(est.Ok());
        EXPECT_FALSE(IsTimelineExportFastPathEligible(tl, opts, 30, 1));
        TimelineExportOptions hi;                   // defaults: High quality, Original, H264
        hi.fps = 30;
        EXPECT_TRUE(IsTimelineExportFastPathEligible(base, hi, 30, 1));
        EXPECT_FALSE(IsTimelineExportFastPathEligible(tl, hi, 30, 1));   // html present
    }

    TimelinePreviewOpenOptions po;
    po.width = 320;
    po.height = 180;
    po.includeCamera = false;
    po.motionEnabled = true;

    if (canRender) {
        const fs::path mp4 = fx.root / L"parity.mp4";
        TimelineExportResult r = ExportEditTimelineToMp4(pkg, tl, PathToUtf8(mp4), &opts);
        EXPECT_TRUE(r.success);
        if (!r.success) {
            std::cerr << "[v0.14] export failed: " << r.error.message << "\n";
            return;
        }
        EXPECT_TRUE(r.htmlApplied);
        EXPECT_FALSE(r.usedFastPath);
        EXPECT_EQ(r.videoFramesWritten, 150u);     // 5 s * 30
        // Frames with a layer: the overlay straddled the insertion point, so the
        // transition stretched it to 0.5..4.5 s (frames 16..134 after the 0.3 s
        // fade-in); the transition 1..2 s lies inside that range
        EXPECT_GE(r.htmlFrames, 115ull);
        EXPECT_LE(r.htmlFrames, 120ull);
        EXPECT_EQ(r.prerenderSegmentsUsed, 0u);

        TimelinePreviewSession sess;
        EXPECT_TRUE(sess.Open(pkg, tl, po).Ok());
        EXPECT_TRUE(sess.HasHtml());
        EXPECT_FALSE(sess.HasVisual());
        // Frame inside the transition + overlay: both layers, transition first, element boxes for hit testing
        TimelinePreviewFrameResult fr = sess.RenderFrame(S(1.5));
        EXPECT_TRUE(fr.success);
        EXPECT_TRUE(fr.htmlApplied);
        EXPECT_TRUE(fr.sceneApplied);
        EXPECT_EQ(fr.htmlLayers.size(), size_t(2));
        if (fr.htmlLayers.size() == 2) {
            EXPECT_TRUE(fr.htmlLayers[0].transition);
            EXPECT_EQ(fr.htmlLayers[0].clipId, motionId);
            EXPECT_EQ(fr.htmlLayers[0].templateId, std::string("chapter-opener"));
            EXPECT_EQ(fr.htmlLayers[0].track, -1);
            EXPECT_NEAR(fr.htmlLayers[0].alpha, 1.0, 1e-9);
            EXPECT_EQ(fr.htmlLayers[0].elements.size(), GetHtmlMotionTemplateInfo(HtmlMotionTemplateId::ChapterOpener).elements.size());
            EXPECT_FALSE(fr.htmlLayers[1].transition);
            EXPECT_EQ(fr.htmlLayers[1].clipId, std::string("hclip-1"));
            EXPECT_EQ(fr.htmlLayers[1].templateId, std::string("bullet-list"));
            EXPECT_EQ(fr.htmlLayers[1].track, 0);
            EXPECT_NEAR(fr.htmlLayers[1].alpha, 1.0, 1e-9);
            EXPECT_EQ(fr.htmlLayers[1].elements.size(), GetHtmlMotionTemplateInfo(HtmlMotionTemplateId::BulletList).elements.size());
            // Boxes are canvas fractions inside the frame
            for (const auto& lay : fr.htmlLayers) {
                for (const auto& b : lay.elements) {
                    EXPECT_GE(b.x, -1e-6);
                    EXPECT_GE(b.y, -1e-6);
                    EXPECT_LE(b.x + b.w, 1.0 + 1e-6);
                    EXPECT_LE(b.y + b.h, 1.0 + 1e-6);
                }
            }
        }
        EXPECT_EQ(fr.width, 320u);
        EXPECT_EQ(fr.height, 180u);
        EXPECT_EQ(fr.bgraPixels.size(), size_t(320) * 180 * 4);
        // Deterministic preview
        TimelinePreviewFrameResult fr2 = sess.RenderFrame(S(1.5));
        EXPECT_EQ(fr.bgraPixels, fr2.bgraPixels);
        // Preview == export at the same output time (frame 45 = 1.5 s): full-frame + card region means
        {
            LumaProbeRect probe{};
            probe.x0 = 0; probe.y0 = 0; probe.x1 = 320; probe.y1 = 180;
            DecodedVideo dv;
            EXPECT_TRUE(DecodeMp4Frames(mp4, dv, 46, &probe));
            EXPECT_EQ(dv.frames.size(), size_t(46));
            double pr = 0, pg = 0, pb = 0;
            MeanRegionRgb(fr.bgraPixels, 320, 180, 0, 0, 320, 180, pr, pg, pb);
            EXPECT_NEAR(pr, dv.frames[45].probeMeanR, 16.0);
            EXPECT_NEAR(pg, dv.frames[45].probeMeanG, 16.0);
            EXPECT_NEAR(pb, dv.frames[45].probeMeanB, 16.0);
            // The chapter opener is opaque: the screen's grey code is hidden at 1.5 s
            EXPECT_LT(pr + pg + pb, 3.0 * 90.0);
        }
        {
            LumaProbeRect probe{};
            probe.x0 = 170; probe.y0 = 36; probe.x1 = 296; probe.y1 = 92;   // bullet card interior
            DecodedVideo dv;
            EXPECT_TRUE(DecodeMp4Frames(mp4, dv, 106, &probe));
            EXPECT_EQ(dv.frames.size(), size_t(106));
            double pr = 0, pg = 0, pb = 0;
            TimelinePreviewFrameResult f3 = sess.RenderFrame(S(3.5) - 1);   // overlay only, alpha ~1
            EXPECT_TRUE(f3.success);
            EXPECT_TRUE(f3.htmlApplied);
            EXPECT_EQ(f3.htmlLayers.size(), size_t(1));
            EXPECT_FALSE(f3.htmlLayers[0].transition);
            MeanRegionRgb(f3.bgraPixels, 320, 180, 170, 36, 296, 92, pr, pg, pb);
            EXPECT_NEAR(pr, dv.frames[104].probeMeanR, 16.0);
            EXPECT_NEAR(pg, dv.frames[104].probeMeanG, 16.0);
            EXPECT_NEAR(pb, dv.frames[104].probeMeanB, 16.0);
            // The overlay card darkens the screen code underneath (card is semi-transparent dark)
            LumaProbeRect screenProbe{};
            screenProbe.x0 = 20; screenProbe.y0 = 120; screenProbe.x1 = 140; screenProbe.y1 = 170;   // screen only
            DecodedVideo dvs;
            EXPECT_TRUE(DecodeMp4Frames(mp4, dvs, 106, &screenProbe));
            double sr = 0, sg = 0, sb = 0;
            MeanRegionRgb(f3.bgraPixels, 320, 180, 20, 120, 140, 170, sr, sg, sb);
            EXPECT_NEAR(sr, dvs.frames[104].probeMeanR, 16.0);
            EXPECT_NEAR(sb, dvs.frames[104].probeMeanB, 16.0);
        }
        // No layer at 0.2 s (overlay starts at 0.5 s): htmlApplied false, htmlLayers empty
        {
            TimelinePreviewFrameResult f0 = sess.RenderFrame(S(0.2));
            EXPECT_TRUE(f0.success);
            EXPECT_FALSE(f0.htmlApplied);
            EXPECT_TRUE(f0.htmlLayers.empty());
        }
        // At 2.5 s only the overlay remains (the transition spans 1.0 - 2.0 s)
        {
            TimelinePreviewFrameResult f2 = sess.RenderFrame(S(2.5));
            EXPECT_TRUE(f2.success);
            EXPECT_EQ(f2.htmlLayers.size(), size_t(1));
            EXPECT_FALSE(f2.htmlLayers[0].transition);
            // At 1.0 s: the transition (alpha 1) + the overlay (started at 0.5 s, past its fade-in)
            TimelinePreviewFrameResult ft = sess.RenderFrame(S(1.0));
            EXPECT_TRUE(ft.success);
            EXPECT_EQ(ft.htmlLayers.size(), size_t(2));
            EXPECT_TRUE(ft.htmlLayers[0].transition);
            EXPECT_FALSE(ft.htmlLayers[1].transition);
            EXPECT_EQ(ft.clipKind, EditClipKind::Motion);
        }
        // Low-res preview keeps the layer structure
        EXPECT_TRUE(sess.SetOutputSize(160, 90).Ok());
        TimelinePreviewFrameResult lo = sess.RenderFrame(S(1.5));
        EXPECT_TRUE(lo.success);
        EXPECT_EQ(lo.width, 160u);
        EXPECT_EQ(lo.htmlLayers.size(), size_t(2));
        // Timeline without html
        TimelinePreviewSession plain;
        EXPECT_TRUE(plain.Open(pkg, base, po).Ok());
        EXPECT_FALSE(plain.HasHtml());
        TimelinePreviewFrameResult pf = plain.RenderFrame(S(1.5));
        EXPECT_TRUE(pf.success);
        EXPECT_FALSE(pf.htmlApplied);
        EXPECT_TRUE(pf.htmlLayers.empty());
        // A Motion clip without the engine... (covered below); a Motion clip preview renders through the engine
        {
            EditTimeline onlyTransition = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(1.0), S(1.0)).value;
            TimelinePreviewSession s2;
            EXPECT_TRUE(s2.Open(pkg, onlyTransition, po).Ok());
            TimelinePreviewFrameResult f = s2.RenderFrame(S(1.5));
            EXPECT_TRUE(f.success);
            EXPECT_TRUE(f.htmlApplied);
            EXPECT_EQ(f.htmlLayers.size(), size_t(1));
            EXPECT_TRUE(f.htmlLayers[0].transition);
            EXPECT_EQ(f.clipKind, EditClipKind::Motion);
            EXPECT_FALSE(f.blackFrame);
        }
    }

    // (n) WebView2 missing: preview keeps working without the layers + guidance; export fails with the guidance
    HtmlMotionEngine::SetDisabledForTest(true);
    {
        TimelinePreviewSession sess;
        EXPECT_TRUE(sess.Open(pkg, tl, po).Ok());
        EXPECT_TRUE(sess.HasHtml());
        TimelinePreviewFrameResult fr = sess.RenderFrame(S(1.5));
        EXPECT_TRUE(fr.success);
        EXPECT_FALSE(fr.htmlApplied);
        EXPECT_TRUE(fr.htmlLayers.empty());
        EXPECT_FALSE(fr.warnings.empty());
        bool guided = false;
        for (const auto& w : fr.warnings) {
            if (Contains(w, "WebView2") && Contains(w, "不会自动下载")) guided = true;
        }
        EXPECT_TRUE(guided);
        EXPECT_EQ(fr.bgraPixels.size(), size_t(320) * 180 * 4);
        // Guidance is reported once per session
        TimelinePreviewFrameResult fr2 = sess.RenderFrame(S(2.5));
        EXPECT_TRUE(fr2.success);
        size_t guidedCount = 0;
        for (const auto& w : fr2.warnings) {
            if (Contains(w, "WebView2")) ++guidedCount;
        }
        EXPECT_EQ(guidedCount, size_t(0));
        // Without the runtime a Motion clip has no picture: the frame falls back to black
        EXPECT_TRUE(fr.blackFrame);
        // ... but an overlay-only timeline still shows the screen
        EditTimeline overlayOnly = AddHtmlMotionOverlay(base, MakeOverlay("hclip-1", 0.5, 3.0)).value;
        TimelinePreviewSession s3;
        EXPECT_TRUE(s3.Open(pkg, overlayOnly, po).Ok());
        TimelinePreviewFrameResult fo = s3.RenderFrame(S(1.5));
        EXPECT_TRUE(fo.success);
        EXPECT_FALSE(fo.htmlApplied);
        EXPECT_FALSE(fo.blackFrame);
        // Export refuses with the official guidance and writes nothing
        const fs::path mp4 = fx.root / L"missing.mp4";
        TimelineExportResult r = ExportEditTimelineToMp4(pkg, tl, PathToUtf8(mp4), &opts);
        EXPECT_FALSE(r.success);
        EXPECT_FALSE(r.cancelled);
        EXPECT_EQ(r.error.code, ErrorCode::RuntimeError);
        EXPECT_TRUE(Contains(r.error.message, "WebView2"));
        EXPECT_TRUE(Contains(r.error.message, "https://developer.microsoft.com/microsoft-edge/webview2/"));
        EXPECT_TRUE(Contains(r.error.message, "不会自动下载"));
        EXPECT_FALSE(fs::exists(mp4));
        // Estimate still works (no rendering)
        TimelineExportOptions estOpts = opts;
        estOpts.estimateOnly = true;
        TimelineExportResult re = ExportEditTimelineToMp4(pkg, tl, "", &estOpts);
        EXPECT_TRUE(re.success);
        // An export of a range without HTML motion succeeds even when the runtime is missing
        {
            EditTimeline t2 = InsertHtmlMotionTransition(base, HtmlMotionTemplateId::ChapterOpener, S(2.0), S(1.0)).value;   // 0..2 | 2..3 | 3..5
            TimelineExportOptions o2 = opts;
            o2.rangeStart100ns = S(3.0);
            o2.rangeEnd100ns = S(5.0);
            TimelineExportResult r3 = ExportEditTimelineToMp4(pkg, t2, PathToUtf8(fx.root / L"tail.mp4"), &o2);
            EXPECT_TRUE(r3.success);
            EXPECT_FALSE(r3.htmlApplied);
            EXPECT_EQ(r3.videoFramesWritten, 60u);
            // A plain timeline exports normally
            TimelineExportResult r4 = ExportEditTimelineToMp4(pkg, base, PathToUtf8(fx.root / L"plain.mp4"), &opts);
            EXPECT_TRUE(r4.success);
            EXPECT_FALSE(r4.htmlApplied);
        }
    }
    HtmlMotionEngine::SetDisabledForTest(false);
}

// ---------------------------------------------------------------------------
// (o) CLI surface
// ---------------------------------------------------------------------------
void TestCli(bool canRender) {
    ++g_testCases;
    std::string probe;
    if (RunCli(probe, {"--help"}) < 0) {
        std::cerr << "[v0.14] mortalsc-cli.exe not found; CLI tests skipped\n";
        EXPECT_TRUE(false);
        return;
    }
    EXPECT_TRUE(Contains(probe, "--timeline-html-motion"));
    EXPECT_TRUE(Contains(probe, "--html-template-list"));
    EXPECT_TRUE(Contains(probe, "--html-render"));
    EXPECT_TRUE(Contains(probe, "--prerender-cache-run"));
    EXPECT_TRUE(Contains(probe, "--prerender-cache-stats"));
    EXPECT_TRUE(Contains(probe, "--prerender-cache-clear"));
    EXPECT_TRUE(Contains(probe, "--use-prerender-cache"));
    EXPECT_TRUE(Contains(probe, "v0.14"));

    Fixture fx(L"mortalsc_v014_cli");
    EXPECT_TRUE(fx.ready);
    if (!fx.MakeScreen(30, 60)) {   // 2 s
        EXPECT_TRUE(false);
        return;
    }
    const std::string pkg = PathToUtf8(fx.pkg);
    const fs::path timelineFile = PathFromUtf8(EditTimelinePathUtf8(pkg));
    // Sticker image outside the package
    std::vector<uint8_t> blue = MakeSolidBgra(16, 16, 255, 0, 0);
    const fs::path avatarPng = fx.root / L"avatar.png";
    EXPECT_TRUE(SaveBgraBufferToPng(blue.data(), 16, 16, PathToUtf8(avatarPng)).Ok());

    auto readTimelineFile = [&]() {
        std::vector<uint8_t> bytes;
        ReadFileBytes(timelineFile, bytes);
        return bytes;
    };
    auto runOk = [&](const std::vector<std::string>& args, const std::vector<std::string>& needles) {
        std::string out;
        const int rc = RunCli(out, args);
        EXPECT_EQ(rc, 0);
        if (rc != 0) std::cerr << out << "\n";
        for (const auto& n : needles) ExpectCliOutputContains(out, n);
        return out;
    };
    auto runFail = [&](const std::vector<std::string>& args, const std::vector<std::string>& needles) {
        const std::vector<uint8_t> before = readTimelineFile();
        std::string out;
        const int rc = RunCli(out, args);
        EXPECT_EQ(rc, 1);
        if (rc != 1) std::cerr << out << "\n";
        for (const auto& n : needles) ExpectCliOutputContains(out, n);
        EXPECT_EQ(readTimelineFile(), before);
        return out;
    };
    const std::string thm = "--timeline-html-motion";

    // Base state
    runOk({"--timeline-info", pkg}, {"htmlOverlays=0 motionClips=0 htmlActive=0", "HTML Motion:    transitions=0 overlays=0 (none)"});

    // Template list
    {
        const std::string out = runOk({"--html-template-list"}, {"HTML_TEMPLATE_COUNT count=4", "runtime=", "runtimeVersion="});
        for (const char* id : {"chapter-opener", "bullet-list", "code-explainer", "ending-follow"}) {
            ExpectCliOutputContains(out, std::string("HTML_TEMPLATE id=") + id + " ");
        }
        EXPECT_EQ(std::count(out.begin(), out.end(), '\n') >= 4, true);
        size_t manifestOk = 0;
        for (size_t p = 0; (p = out.find("manifestOk=1", p)) != std::string::npos; ++p) ++manifestOk;
        EXPECT_EQ(manifestOk, size_t(4));
        ExpectCliOutputContains(out, canRender ? " runtime=available runtimeVersion=1" : " runtime=missing");
        ExpectCliOutputContains(out, "params: number:text='章节编号'; title:text='标题'");
        ExpectCliOutputContains(out, "elements: chapter-number:text, title:text");
        ExpectCliOutputContains(out, "imageSlot=1");
        ExpectCliOutputContains(out, "opaqueBackground=1");
    }

    // Dry runs never write and never copy images
    {
        const std::vector<uint8_t> before = readTimelineFile();
        runOk({thm, pkg, "--html-add", "--template", "bullet-list", "--dry-run", "--at-sec", "0.5", "--duration", "1", "--html-param", "title", " dry "},
              {"TIMELINE_HTML_MOTION ok=1 saved=0", "schema=" + std::to_string(kCurrentEditTimelineSchemaVersion), "op=add", "overlays=1", "transitions=0", "id=hclip-1", "template=bullet-list", "params=1", "edits=0", "cameraSlot=0", "audioMuted=0", "(dry run)"});
        EXPECT_EQ(readTimelineFile(), before);
        runOk({thm, pkg, "--html-add", "--template", "ending-follow", "--dry-run", "--at-sec", "0", "--duration", "0.5", "--html-element", "avatar", "--html-image", PathToUtf8(avatarPng)},
              {"TIMELINE_HTML_MOTION ok=1 saved=0", "op=add", "image=html-motion/avatar.png copied=0", "(dry run)"});
        EXPECT_EQ(readTimelineFile(), before);
        EXPECT_FALSE(fs::exists(fx.pkg / L"html-motion"));
        runOk({thm, pkg, "--html-transition", "chapter-opener", "--dry-run", "--at-sec", "0.5", "--duration", "1"},
              {"TIMELINE_HTML_MOTION ok=1 saved=0", "op=transition", "transitions=1", "id=clip-", "template=chapter-opener", "(dry run)"});
        EXPECT_EQ(readTimelineFile(), before);
        // An update of a clip that no dry run ever stored fails like a real run would
        runFail({thm, pkg, "--html-update", "hclip-1", "--dry-run", "--html-param", "title", "x"}, {"no HTML motion clip with id 'hclip-1'"});
        EXPECT_EQ(readTimelineFile(), before);
    }

    // Adds / updates
    runOk({thm, pkg, "--html-add", "--template", "bullet-list", "--at-sec", "0.5", "--duration", "1"},
          {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=add", "overlays=1", "transitions=0", "id=hclip-1", "template=bullet-list", "params=0", "edits=0", "file="});
    EXPECT_TRUE(fs::is_regular_file(timelineFile));
    runOk({thm, pkg, "--html-update", "hclip-1", "--html-param", "title", "要点", "--html-param", "items", "一\\n二"},
          {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=update", "id=hclip-1", "template=bullet-list", "params=2", "edits=0"});
    runOk({thm, pkg, "--html-update", "hclip-1", "--html-element", "title", "--html-color", "#FF0000", "--html-weight", "900",
           "--html-offset", "0.1,-0.05", "--html-scale", "1.2", "--html-rotation", "10"},
          {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=update", "id=hclip-1", "params=2", "edits=1", "cameraSlot=0"});
    runOk({thm, pkg, "--html-update", "hclip-1", "--html-camera-slot", "1", "--html-slot-rect", "0.1,0.1,0.2,0.2", "--html-slot-radius", "0.5"},
          {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=update", "cameraSlot=1", "audioMuted=0"});
    runOk({thm, pkg, "--html-update", "hclip-1", "--html-audio", "0", "--html-gain", "1.5"},
          {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=update", "audioMuted=1"});
    runOk({thm, pkg, "--html-update", "hclip-1", "--at-sec", "1", "--duration", "0.5", "--html-opacity", "0.5", "--html-fade-in", "0.1",
           "--html-fade-out", "0.1", "--html-track", "1", "--html-label", "要点卡"},
          {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=update", "id=hclip-1"});
    {
        Result<EditTimeline> tl = LoadEditTimeline(pkg);
        EXPECT_TRUE(tl.Ok());
        EXPECT_EQ(tl.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_EQ(tl.value.htmlMotion.overlays.size(), size_t(1));
        const HtmlMotionClip& o = tl.value.htmlMotion.overlays[0];
        EXPECT_EQ(o.id, "hclip-1");
        EXPECT_EQ(o.start100ns, S(1.0));
        EXPECT_EQ(o.duration100ns, S(0.5));
        EXPECT_EQ(o.track, 1);
        EXPECT_NEAR(o.opacity, 0.5, 1e-12);
        EXPECT_EQ(o.fadeIn100ns, S(0.1));
        EXPECT_EQ(o.fadeOut100ns, S(0.1));
        EXPECT_EQ(o.label, "要点卡");
        EXPECT_EQ(o.data.params.at("title"), std::string("要点"));
        EXPECT_EQ(o.data.params.at("items"), std::string("一\n二"));
        EXPECT_EQ(o.data.edits.size(), size_t(1));
        EXPECT_EQ(o.data.edits[0].elementId, "title");
        EXPECT_EQ(o.data.edits[0].color, std::string("#ff0000"));   // lower-cased
        EXPECT_EQ(o.data.edits[0].fontWeight, 900);
        EXPECT_NEAR(o.data.edits[0].offsetX, 0.1, 1e-12);
        EXPECT_NEAR(o.data.edits[0].offsetY, -0.05, 1e-12);
        EXPECT_NEAR(o.data.edits[0].scale, 1.2, 1e-12);
        EXPECT_NEAR(o.data.edits[0].rotationDeg, 10.0, 1e-12);
        EXPECT_TRUE(o.data.showCameraSlot);
        EXPECT_NEAR(o.data.cameraSlotRect.left, 0.1, 1e-12);
        EXPECT_NEAR(o.data.cameraSlotRect.width, 0.2, 1e-12);
        EXPECT_NEAR(o.data.slotCornerRadius, 0.5, 1e-12);
        EXPECT_TRUE(o.data.audioMuted);
        EXPECT_NEAR(o.data.audioGain, 1.5, 1e-12);
        EXPECT_FALSE(tl.value.derivedFromLegacyProject);
    }
    // Reset an edit to identity through the CLI (empty color resets, weight 0, scale 1 ...)
    runOk({thm, pkg, "--html-update", "hclip-1", "--html-element", "title", "--html-color", "", "--html-weight", "0", "--html-scale", "1", "--html-rotation", "0", "--html-offset", "0,0"},
          {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=update", "edits=0"});
    runOk({thm, pkg, "--html-update", "hclip-1", "--html-element", "title", "--html-hidden", "1"}, {"op=update", "edits=1"});
    runOk({thm, pkg, "--html-update", "hclip-1", "--html-element", "title", "--html-hidden", "0"}, {"op=update", "edits=0"});
    runOk({thm, pkg, "--html-update", "hclip-1", "--html-param", "title", ""}, {"op=update", "params=1"});
    runOk({thm, pkg, "--html-update", "hclip-1", "--html-param", "items", "要点速览"}, {"op=update", "params=1"});   // not a default -> kept
    // Image slot: copied into html-motion/, second copy gets a collision-free name
    runOk({thm, pkg, "--html-add", "--template", "ending-follow", "--at-sec", "0", "--duration", "0.5", "--html-element", "avatar", "--html-image", PathToUtf8(avatarPng)},
          {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=add", "overlays=2", "id=hclip-2", "image=html-motion/avatar.png copied=1"});
    EXPECT_TRUE(fs::is_regular_file(fx.pkg / L"html-motion" / L"avatar.png"));
    runOk({thm, pkg, "--html-add", "--template", "ending-follow", "--at-sec", "0", "--duration", "0.5", "--html-element", "avatar", "--html-image", PathToUtf8(fx.pkg / L"html-motion" / L"avatar.png")},
          {"op=add", "overlays=3", "id=hclip-3", "image=html-motion/avatar.png copied=0"});
    runOk({thm, pkg, "--html-add", "--template", "code-explainer", "--at-sec", "1.5", "--duration", "0.5", "--html-element", "image", "--html-image", PathToUtf8(avatarPng)},
          {"op=add", "overlays=4", "id=hclip-4", "image=html-motion/avatar_2.png copied=1"});
    EXPECT_TRUE(fs::is_regular_file(fx.pkg / L"html-motion" / L"avatar_2.png"));
    {
        Result<EditTimeline> tl = LoadEditTimeline(pkg);
        EXPECT_EQ(FindOverlay(tl.value, "hclip-2")->data.edits[0].imagePath, "html-motion/avatar.png");
        EXPECT_EQ(FindOverlay(tl.value, "hclip-3")->data.edits[0].imagePath, "html-motion/avatar.png");
        EXPECT_EQ(FindOverlay(tl.value, "hclip-4")->data.edits[0].imagePath, "html-motion/avatar_2.png");
        EXPECT_EQ(FindOverlay(tl.value, "hclip-2")->track, 0);   // 0..0.5 lanes free
        EXPECT_EQ(FindOverlay(tl.value, "hclip-3")->track, 1);
        EXPECT_EQ(FindOverlay(tl.value, "hclip-4")->track, 0);
        EXPECT_EQ(JoinMessages(ValidateEditSourceFiles(tl.value, pkg)), "");
    }
    // Main-track chapter transition
    std::string motionId;
    {
        const std::string out = runOk({thm, pkg, "--html-transition", "chapter-opener", "--at-sec", "0.5", "--duration", "1", "--html-param", "number", "02", "--html-label", "开场"},
                                      {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=transition", "overlays=4", "transitions=1", "template=chapter-opener", "params=1", "edits=0"});
        motionId = CliValue(out, "id");
        EXPECT_TRUE(Contains(motionId, "clip-"));
        Result<EditTimeline> tl = LoadEditTimeline(pkg);
        EXPECT_EQ(tl.value.Duration100ns(), S(3.0));
        // The transition splits the 2 s clip at 0.5 s: 0..0.5 | 0.5..1.5 (motion) | 1.5..3
        EXPECT_EQ(tl.value.clips.size(), size_t(3));
        EXPECT_EQ(tl.value.clips[0].kind, EditClipKind::Media);
        EXPECT_EQ(tl.value.clips[0].timelineStart100ns, S(0.0));
        EXPECT_EQ(tl.value.clips[0].sourceOut100ns, S(0.5));
        EXPECT_EQ(tl.value.clips[1].kind, EditClipKind::Motion);
        EXPECT_EQ(tl.value.clips[1].id, motionId);
        EXPECT_EQ(tl.value.clips[1].timelineStart100ns, S(0.5));
        EXPECT_EQ(tl.value.clips[1].label, std::string("开场"));
        EXPECT_EQ(tl.value.clips[1].htmlMotion.params.at("number"), std::string("02"));
        EXPECT_EQ(tl.value.clips[2].kind, EditClipKind::Media);
        EXPECT_EQ(tl.value.clips[2].timelineStart100ns, S(1.5));
        EXPECT_EQ(tl.value.clips[2].sourceIn100ns, S(0.5));
        EXPECT_EQ(FindOverlay(tl.value, "hclip-1")->start100ns, S(2.0));   // 1.0 > 0.5: shifted by the insert
        EXPECT_EQ(FindOverlay(tl.value, "hclip-2")->start100ns, S(0.0));   // 0..0.5 ends at the insertion point: unchanged
        EXPECT_EQ(FindOverlay(tl.value, "hclip-4")->start100ns, S(2.5));
    }
    // Transition update: data properties only
    runOk({thm, pkg, "--html-update", motionId, "--html-param", "title", "第二章", "--html-camera-slot", "1", "--html-audio", "0"},
          {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=update", "transitions=1", "id=" + motionId, "template=chapter-opener", "params=2", "cameraSlot=1", "audioMuted=1"});
    runOk({thm, pkg, "--html-update", motionId, "--html-element", "subtitle", "--html-offset", "0,0.1"}, {"op=update", "edits=1"});
    // Info lists both families
    runOk({"--timeline-info", pkg},
          {"HTML Motion:    transitions=1 overlays=4", "Motion Transitions:", "HTML Overlays:", "hclip-1 L1 2.000 - 2.500 (0.500 s)",
           "hclip-2 L0 0.000 - 0.500", "cameraSlot=on", "audio=muted", "htmlOverlays=4 motionClips=1 htmlActive=1", "'开场'"});
    // Export (estimate always; real export needs the runtime)
    runOk({"--timeline-export", pkg, "--estimate-only"}, {"TIMELINE_ESTIMATE", " html=1"});
    if (canRender) {
        runOk({"--timeline-export", pkg, PathToUtf8(fx.root / L"cli_html.mp4"), "--export-quality", "compact"},
              {"TIMELINE_EXPORT success=1", " html=1", "htmlFrames=", "prerenderSegments=0 prerenderFrames=0", "fastPath=0"});
    } else {
        runFail({"--timeline-export", pkg, PathToUtf8(fx.root / L"cli_html.mp4"), "--export-quality", "compact"}, {"WebView2", "不会自动下载"});
        EXPECT_FALSE(fs::exists(fx.root / L"cli_html.mp4"));
    }
    // Negative matrix: exit 1, message, nothing written
    runFail({thm, pkg}, {"requires one operation"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-update", "hclip-1"}, {"only one --html-* operation per invocation"});
    runFail({thm, pkg, "--html-remove", "hclip-4", "--html-remove", "hclip-3"}, {"only one --html-* operation per invocation"});
    runFail({thm, pkg, "--html-add"}, {"--html-add requires --template <id>."});
    runFail({thm, pkg, "--html-add", "--template", "bogus"}, {"Invalid --template (expected chapter-opener|bullet-list|code-explainer|ending-follow)"});
    runFail({thm, pkg, "--html-transition", "bogus", "--at-sec", "1", "--duration", "1"}, {"Invalid --html-transition template"});
    runFail({thm, pkg, "--html-transition", "chapter-opener", "--template", "chapter-opener", "--at-sec", "1", "--duration", "1"},
            {"--html-transition takes the template id as its value"});
    runFail({thm, pkg, "--html-transition", "chapter-opener", "--at-sec", "1"}, {"--html-transition requires --at-sec <sec> and --duration <sec>."});
    runFail({thm, pkg, "--html-update", "hclip-1", "--template", "bullet-list"}, {"--template is only valid with --html-add"});
    runFail({thm, pkg, "--html-remove", "hclip-4", "--html-param", "title", "x"}, {"--html-remove does not take --html-* property options."});
    runFail({thm, pkg, "--html-remove", "hclip-4", "--html-color", "#FF0000"}, {"--html-remove does not take --html-* property options."});
    runFail({thm, pkg, "--html-remove", "hclip-4", "--at-sec", "1"}, {"--html-remove does not take --at-sec / --duration."});
    runFail({thm, pkg, "--html-remove", "hclip-4", "--duration", "1"}, {"--html-remove does not take --at-sec / --duration."});
    runFail({thm, pkg, "--html-update", "hclip-1"}, {"--html-update requires at least one --html-* property"});
    runFail({thm, pkg, "--html-element", "title", "--html-hidden", "1"}, {"requires one operation"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-hidden", "1"}, {"element options (--html-hidden / --html-offset / ...) require --html-element <el>."});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-element", "title"}, {"--html-element requires at least one element option"});
    runFail({thm, pkg, "--html-update", "hclip-none", "--html-param", "title", "x"}, {"no HTML motion clip with id 'hclip-none'"});
    runFail({thm, pkg, "--html-remove", "clip-none"}, {"no HTML motion clip with id 'clip-none'"});
    runFail({thm, pkg, "--html-update", "clip-none", "--html-param", "title", "x"}, {"no HTML motion clip with id 'clip-none'"});
    runFail({thm, pkg, "--html-update", "hclip-1", "--html-param", "nope", "x"}, {"template 'bullet-list' declares no parameter 'nope'"});
    runFail({thm, pkg, "--html-update", "hclip-1", "--html-param", "accent", "red"}, {"Invalid --html-param accent value: 颜色必须为 #RRGGBB 格式。"});
    runFail({thm, pkg, "--html-update", "hclip-1", "--html-param", "items", "1\\n2\\n3\\n4\\n5"}, {"Invalid --html-param items value"});
    runFail({thm, pkg, "--html-update", "hclip-1", "--html-element", "nope", "--html-hidden", "1"}, {"declares no element 'nope'"});
    runFail({thm, pkg, "--html-update", "hclip-1", "--html-element", "card", "--html-color", "#FF0000"}, {"--html-color / --html-weight apply to text elements only."});
    runFail({thm, pkg, "--html-update", "hclip-1", "--html-element", "card", "--html-weight", "700"}, {"--html-color / --html-weight apply to text elements only."});
    runFail({thm, pkg, "--html-update", "hclip-1", "--html-element", "title", "--html-image", PathToUtf8(avatarPng)}, {"--html-image requires an image slot element."});
    runFail({thm, pkg, "--html-update", "hclip-2", "--html-element", "title", "--html-image", PathToUtf8(avatarPng)}, {"--html-image requires an image slot element."});
    runFail({thm, pkg, "--html-update", "hclip-2", "--html-element", "avatar", "--html-image", PathToUtf8(fx.root / L"nope.png")}, {"Image copy failed", "图片不存在"});
    EXPECT_FALSE(fs::exists(fx.pkg / L"html-motion" / L"nope.png"));
    runFail({thm, pkg, "--html-update", motionId, "--html-param", "nope", "x"}, {"template 'chapter-opener' declares no parameter 'nope'"});
    runFail({thm, pkg, "--html-update", motionId, "--at-sec", "1"}, {"--html-update of a transition does not take --at-sec / --duration"});
    runFail({thm, pkg, "--html-update", motionId, "--duration", "1"}, {"--html-update of a transition does not take --at-sec / --duration"});
    runFail({thm, pkg, "--html-update", motionId, "--html-opacity", "0.5"}, {"--html-opacity is only valid for overlay clips"});
    runFail({thm, pkg, "--html-update", motionId, "--html-fade-in", "0.1"}, {"--html-fade-in is only valid for overlay clips"});
    runFail({thm, pkg, "--html-update", motionId, "--html-track", "0"}, {"--html-track is only valid for overlay clips"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-element", "title", "--html-offset", "3,0"}, {"Invalid --html-offset"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-element", "title", "--html-offset", "1"}, {"Invalid --html-offset"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-element", "title", "--html-scale", "0"}, {"Invalid --html-scale (expected 0.1-8)"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-element", "title", "--html-scale", "9"}, {"Invalid --html-scale"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-element", "title", "--html-rotation", "361"}, {"Invalid --html-rotation"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-element", "title", "--html-color", "red"}, {"Invalid --html-color"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-element", "title", "--html-weight", "50"}, {"Invalid --html-weight"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-element", "title", "--html-weight", "950"}, {"Invalid --html-weight"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-track", "2"}, {"Invalid --html-track (expected 0-1)"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-track", "x"}, {"Invalid --html-track"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-opacity", "1.5"}, {"Invalid --html-opacity (expected 0-1)"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-fade-in", "6"}, {"Invalid --html-fade-in"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-fade-in", "abc"}, {"Invalid --html-fade-in"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-gain", "3"}, {"Invalid --html-gain (expected 0-2)"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-audio", "2"}, {"Invalid --html-audio flag"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-camera-slot", "maybe"}, {"Invalid --html-camera-slot flag"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-slot-rect", "0.9,0.9,0.3,0.3"}, {"Invalid --html-slot-rect"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-slot-rect", "0,0,0,0.2"}, {"Invalid --html-slot-rect"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--html-slot-radius", "1.5"}, {"Invalid --html-slot-radius"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--at-sec", "2.5", "--duration", "1"}, {"HTML motion edit (--html-add) failed", "超出时间线末尾"});   // 3 s timeline
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--at-sec", "-1"}, {"Invalid --at-sec"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--duration", "0"}, {"Invalid --duration (expected a positive length up to 12 h)"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--duration", "abc"}, {"Invalid --duration"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--at-sec", "abc"}, {"Invalid --at-sec"});
    runFail({thm, pkg, "--html-transition", "chapter-opener", "--at-sec", "1", "--duration", "31"}, {"Invalid --duration for chapter-opener (the transition may last at most 30 s)."});
    // A transition is a main-track clip: the overlay-only options are rejected
    // like for the update of a transition, before anything is written
    runFail({thm, pkg, "--html-transition", "chapter-opener", "--at-sec", "1", "--duration", "1", "--html-opacity", "0.5"}, {"--html-opacity is only valid for overlay clips"});
    runFail({thm, pkg, "--html-transition", "chapter-opener", "--at-sec", "1", "--duration", "1", "--html-fade-in", "0.1"}, {"--html-fade-in is only valid for overlay clips"});
    runFail({thm, pkg, "--html-transition", "chapter-opener", "--at-sec", "1", "--duration", "1", "--html-fade-out", "0.1"}, {"--html-fade-out is only valid for overlay clips"});
    runFail({thm, pkg, "--html-transition", "chapter-opener", "--at-sec", "1", "--duration", "1", "--html-track", "0"}, {"--html-track is only valid for overlay clips"});
    // The template's ceiling bounds overlay cards and transitions the same way,
    // and the check precedes the image copy: nothing is left in the package
    runFail({thm, pkg, "--html-add", "--template", "ending-follow", "--at-sec", "0", "--duration", "31", "--html-element", "avatar", "--html-image", PathToUtf8(avatarPng)},
            {"Invalid --duration for ending-follow (an overlay card may last at most 30 s)."});
    runFail({thm, pkg, "--html-transition", "ending-follow", "--at-sec", "1", "--duration", "31", "--html-element", "avatar", "--html-image", PathToUtf8(avatarPng)},
            {"Invalid --duration for ending-follow (the transition may last at most 30 s)."});
    runFail({thm, pkg, "--html-update", "hclip-2", "--duration", "31"}, {"Invalid --duration for ending-follow (an overlay card may last at most 30 s)."});
    runFail({thm, pkg, "--html-update", "hclip-1", "--duration", "61"}, {"Invalid --duration for bullet-list (an overlay card may last at most 60 s)."});
    EXPECT_FALSE(fs::exists(fx.pkg / L"html-motion" / L"avatar_3.png"));
    runFail({thm, pkg, "--html-transition", "chapter-opener", "--at-sec", "20", "--duration", "1"}, {"HTML motion edit (--html-transition) failed"});
    runFail({thm, pkg, "--html-param", "title", "x"}, {"requires one operation"});
    // Exclusivity with the other command families
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--timeline-info", pkg}, {"cannot be combined with other commands; run them as separate invocations."});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--timeline-visual", pkg, "--visual-organize"}, {"cannot be combined with other commands"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--timeline-audio", pkg, "--audio-duck", "1"}, {"cannot be combined with other"});   // v0.11 check fires first
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--timeline-subtitles", pkg, "--sub-add", "0.2-2.0"}, {"v0.13 subtitle/pause/speech commands cannot be combined"});   // v0.13 check fires first
    runFail({"--timeline-subtitles", pkg, "--sub-add", "0.2-2.0", thm, pkg, "--html-add", "--template", "bullet-list"}, {"v0.13 subtitle/pause/speech commands cannot be combined"});
    runFail({"--prerender-cache-run", pkg, "--timeline-tighten-pauses", pkg, "--pause-pad-frames", "3"}, {"v0.13 subtitle/pause/speech commands cannot be combined"});
    runFail({"--html-render", "chapter-opener", "--out", PathToUtf8(fx.root / L"x13.png"), "--timeline-transcribe", pkg, "--dry-run"}, {"v0.13 subtitle/pause/speech commands cannot be combined"});
    runFail({"--timeline-export-srt", pkg, PathToUtf8(fx.root / L"x13.srt"), "--html-template-list"}, {"v0.13 subtitle/pause/speech commands cannot be combined"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--timeline-export", pkg, PathToUtf8(fx.root / L"x.mp4")}, {"cannot be combined with other commands"});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--clip-id", "hclip-1"}, {"--clip-id is not valid with the v0.14 HTML motion / pre-render commands."});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--media", "x.mp4"}, {"--media is not valid with the v0.14 HTML motion / pre-render commands."});
    runFail({"--timeline-info", pkg, "--html-add"}, {"--html-add requires --timeline-html-motion."});
    runFail({"--timeline-info", pkg, "--html-param", "title", "x"}, {"--html-param requires --timeline-html-motion."});
    runFail({"--timeline-info", pkg, "--template", "bullet-list"}, {"--template requires --timeline-html-motion."});
    runFail({"--timeline-info", pkg, "--timeline-html-motion", pkg}, {"cannot be combined with other commands; run them as separate invocations."});
    runFail({thm, pkg, "--html-add", "--template", "bullet-list", "--timeline-html-motion", pkg}, {"--timeline-html-motion specified more than once."});
    runFail({thm, pkg, "--html-bogus"}, {"Unknown option: --html-bogus"});
    runFail({thm, PathToUtf8(fx.root / L"nope.mortalsc"), "--html-remove", "hclip-1"}, {"Timeline load failed"});
    runFail({thm, pkg, "--html-remove", "clip-1"}, {"no HTML motion clip with id 'clip-1'"});   // media clip
    // --html-render
    {
        const fs::path png = fx.root / L"render.png";
        if (canRender) {
            runOk({"--html-render", "bullet-list", "--out", PathToUtf8(png), "--at-sec", "2", "--html-size", "320x180", "--html-param", "title", "自定义", "--html-camera-slot", "1"},
                  {"HTML_RENDER success=1 template=bullet-list", "width=320 height=180", "atSec=2.000", "opaquePixels=", "elements=", "runtimeVersion=1"});
            std::vector<uint8_t> bytes;
            EXPECT_TRUE(ReadFileBytes(png, bytes));
            EXPECT_GT(bytes.size(), size_t(8));
            EXPECT_EQ(bytes[1], 'P');
            EXPECT_EQ(bytes[2], 'N');
            EXPECT_EQ(bytes[3], 'G');
            EXPECT_GT(std::stoull(CliValue(runOk({"--html-render", "chapter-opener", "--out", PathToUtf8(fx.root / L"r2.png"), "--at-sec", "2", "--html-size", "64X36"}, {"HTML_RENDER success=1"}), "opaquePixels")), 0ull);
            const std::string r3 = runOk({"--html-render", "chapter-opener", "--out", PathToUtf8(fx.root / L"r3.png"), "--at-sec", "0", "--html-size", "64x36"}, {"HTML_RENDER success=1"});
            EXPECT_EQ(std::stoull(CliValue(r3, "opaquePixels")), 0ull);
        } else {
            std::string out;
            const int rc = RunCli(out, {"--html-render", "bullet-list", "--out", PathToUtf8(png), "--at-sec", "2"});
            EXPECT_EQ(rc, 3);
            ExpectCliOutputContains(out, "HTML_RENDER success=0 reason=runtime-missing");
            ExpectCliOutputContains(out, "WebView2");
            EXPECT_FALSE(fs::exists(png));
        }
    }
    runFail({"--html-render", "bogus", "--out", PathToUtf8(fx.root / L"x.png")}, {"Invalid --html-render template"});
    runFail({"--html-render", "bullet-list"}, {"--html-render requires --out <png>."});
    runFail({"--html-render", "bullet-list", "--out", PathToUtf8(fx.root / L"x.png"), "--html-size", "320"}, {"Invalid --html-size"});
    runFail({"--html-render", "bullet-list", "--out", PathToUtf8(fx.root / L"x.png"), "--html-size", "8x8"}, {"Invalid --html-size"});
    runFail({"--html-render", "bullet-list", "--out", PathToUtf8(fx.root / L"x.png"), "--at-sec", "-1"}, {"Invalid --at-sec value"});
    runFail({"--html-render", "bullet-list", "--out", PathToUtf8(fx.root / L"x.png"), "--at-sec", "5000"}, {"Invalid --at-sec (expected 0-3600)"});
    runFail({"--html-render", "bullet-list", "--out", PathToUtf8(fx.root / L"x.png"), "--html-param", "accent", "red"}, {"Invalid --html-param accent value"});
    runFail({"--html-render", "bullet-list", "--out", PathToUtf8(fx.root / L"x.png"), "--html-param", "nope", "x"}, {"declares no parameter 'nope'"});
    runFail({"--html-render", "bullet-list", "--out", PathToUtf8(fx.root / L"x.png"), "--html-element", "title", "--html-hidden", "1"},
            {"--html-element requires --timeline-html-motion (not valid with --html-render)."});
    runFail({"--timeline-info", pkg, "--out", PathToUtf8(fx.root / L"x.png")}, {"--out requires --html-render."});
    runFail({"--timeline-info", pkg, "--html-size", "320x180"}, {"--html-size requires --html-render."});
    runFail({"--html-template-list", "--html-render", "bullet-list", "--out", PathToUtf8(fx.root / L"x.png")}, {"cannot be combined with other commands"});
    // Pre-render cache command family
    runFail({"--prerender-cache-stats", "--prerender-cache-clear"}, {"only one --prerender-cache-* command per invocation."});
    runFail({"--prerender-cache-stats", "--prerender-cache-run", pkg}, {"only one --prerender-cache-* command per invocation."});
    runFail({"--prerender-cache-run", pkg, "--estimate-only"}, {"--estimate-only is not valid with --prerender-cache-run."});
    runFail({"--prerender-cache-run", pkg, "--use-prerender-cache"}, {"--use-prerender-cache is not valid with --prerender-cache-run."});
    runFail({"--timeline-info", pkg, "--use-prerender-cache"}, {"--use-prerender-cache requires --timeline-export."});
    runFail({"--timeline-info", pkg, "--prerender-cache-clear"}, {"cannot be combined with other commands; run them as separate invocations."});
    runFail({"--prerender-cache-run", PathToUtf8(fx.root / L"nope.mortalsc")}, {"Timeline load failed"});
    runFail({"--prerender-cache-run", pkg, "--export-quality", "bogus"}, {"Invalid --export-quality"});
    // Timeline file was never touched by the failing invocations
    {
        Result<EditTimeline> tl = LoadEditTimeline(pkg);
        EXPECT_TRUE(tl.Ok());
        EXPECT_EQ(tl.value.htmlMotion.overlays.size(), size_t(4));
        EXPECT_EQ(HtmlMotionTransitionCount(tl.value), size_t(1));
        EXPECT_EQ(FindOverlay(tl.value, "hclip-1")->data.edits.size(), size_t(0));
        EXPECT_EQ(FindOverlay(tl.value, "hclip-1")->data.params.size(), size_t(1));
    }
    // Removes
    runOk({thm, pkg, "--html-remove", "hclip-4"}, {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=remove", "overlays=3", "transitions=1"});
    runOk({thm, pkg, "--html-remove", "hclip-3"}, {"op=remove", "overlays=2"});
    runOk({thm, pkg, "--html-remove", "hclip-2"}, {"op=remove", "overlays=1"});
    runOk({thm, pkg, "--html-remove", motionId}, {"TIMELINE_HTML_MOTION ok=1 saved=1", "op=remove", "transitions=0", "overlays=1"});
    {
        Result<EditTimeline> tl = LoadEditTimeline(pkg);
        EXPECT_EQ(tl.value.Duration100ns(), S(2.0));
        // The transition's ripple delete closes the gap; the two media parts stay split
        EXPECT_EQ(tl.value.clips.size(), size_t(2));
        EXPECT_EQ(tl.value.clips[0].kind, EditClipKind::Media);
        EXPECT_EQ(tl.value.clips[0].timelineStart100ns, S(0.0));
        EXPECT_EQ(tl.value.clips[0].duration100ns, S(0.5));
        EXPECT_EQ(tl.value.clips[1].kind, EditClipKind::Media);
        EXPECT_EQ(tl.value.clips[1].timelineStart100ns, S(0.5));
        EXPECT_EQ(tl.value.clips[1].sourceIn100ns, S(0.5));
        EXPECT_EQ(tl.value.clips[1].sourceOut100ns, S(2.0));
        EXPECT_EQ(FindOverlay(tl.value, "hclip-1")->start100ns, S(1.0));
    }
    runOk({thm, pkg, "--html-remove", "hclip-1"}, {"op=remove", "overlays=0", "transitions=0"});
    runOk({"--timeline-info", pkg}, {"htmlOverlays=0 motionClips=0 htmlActive=0", "HTML Motion:    transitions=0 overlays=0 (none)"});
    {
        Result<EditTimeline> tl = LoadEditTimeline(pkg);
        EXPECT_TRUE(tl.Ok());
        EXPECT_TRUE(IsHtmlMotionIdentity(tl.value));
        EXPECT_FALSE(Contains(SerializeEditTimelineJson(tl.value), "htmlMotion"));
        EXPECT_TRUE(JoinMessages(ValidateEditTimeline(tl.value)) == "");
    }
    // Export of the now plain timeline
    runOk({"--timeline-export", pkg, "--estimate-only"}, {"TIMELINE_ESTIMATE", " html=0"});
    runOk({"--timeline-export", pkg, PathToUtf8(fx.root / L"cli_plain.mp4"), "--export-quality", "compact"}, {"TIMELINE_EXPORT success=1", " html=0", "fastPath=0"});
    // The removed image files stay in the package (never deleted by a remove)
    EXPECT_TRUE(fs::is_regular_file(fx.pkg / L"html-motion" / L"avatar.png"));
}

} // namespace

int main() {
    std::cout << "=== MortalSC v0.14 HTML Motion & Pre-render Cache Unit Tests ===\n";
    // COM + Media Foundation on the test thread (exports / decoders opened by
    // the tests need both; balanced on destruction).
    v014_detail::ScopedComMf comMf;
    // Profile isolation: the pre-render cache and the WebView2 user data folder
    // of the engine (and of every CLI child) live under a temporary profile root.
    const fs::path profileRoot = fs::temp_directory_path() / L"mortalsc_v014_profile_root";
    std::error_code ec;
    fs::remove_all(profileRoot, ec);
    fs::create_directories(profileRoot, ec);
    SetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", profileRoot.wstring().c_str());

    const bool canRender = EngineAvailable();
    const bool cliAvailable = !CliExePath().empty();
    if (!cliAvailable) std::cout << "[v0.14] mortalsc-cli.exe not found next to the test executable; CLI cases will fail\n";

    // Section progress goes to stderr so a crash points at the section.
    auto section = [](const char* name) { std::cerr << "[v0.14] section " << name << "\n"; };
    section("catalogue");      TestTemplateCatalogue();
    section("clip-data");      TestClipDataAndEdits();
    section("validation");     TestValidation();
    section("evaluate");       TestEvaluateFrame();
    section("json");           TestJsonPersistence();
    section("remap");          TestTransitionRemap();
    section("undo-redo");      TestUndoRedo();
    section("image-copy");     TestImageCopy();
    section("prerender-keys"); TestPrerenderPlanAndKeys();
    section("prerender-store");TestPrerenderCacheStore();
    section("prerender-reuse");TestPrerenderRenderAndReuse(cliAvailable);
    section("engine");         TestEngine();
    section("parity");         TestPreviewExportParity(canRender);
    section("cli");            TestCli(canRender);

    // Release the WebView2 (controller teardown on the engine thread) before
    // the temporary profile root is removed.
    HtmlMotionEngine::Shared().Shutdown();
    EXPECT_TRUE(ClearPrerenderCache().Ok());
    for (int i = 0; i < 10; ++i) {
        ec = std::error_code();
        fs::remove_all(profileRoot, ec);
        if (!fs::exists(profileRoot, ec)) break;
        Sleep(200);
    }

    std::cout << "Cases: " << g_testCases
              << ", Passed: " << g_passed
              << " | Failed: " << g_failed << "\n";
    return (g_failed == 0) ? 0 : 1;
}
