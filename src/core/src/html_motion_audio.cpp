#include "mortalsc/html_motion_audio.h"

#include <algorithm>
#include <cmath>

namespace mortalsc {

namespace {

int64_t SecTo100ns(double sec) noexcept {
    return static_cast<int64_t>(std::llround(sec * 1e7));
}

// One designed onset before the clip gain is applied.
struct Beat {
    double atSec;
    SynthSoundKind kind;
    int variant;
    double gainDb;
};

constexpr int kMechanical = static_cast<int>(SynthTypingSound::Mechanical);
constexpr int kSoft = static_cast<int>(SynthTypingSound::Soft);
constexpr int kTypewriter = static_cast<int>(SynthTypingSound::Typewriter);
constexpr int kCrisp = static_cast<int>(SynthClickSound::Crisp);
constexpr int kClickSoft = static_cast<int>(SynthClickSound::Soft);
constexpr int kDeep = static_cast<int>(SynthClickSound::Deep);
constexpr int kAiry = static_cast<int>(SynthWhooshSound::Airy);
constexpr int kCinematic = static_cast<int>(SynthWhooshSound::Cinematic);

// Fixed design per template; line-driven templates append their per-row
// beats in DesignFor(). Times follow the render(t) segments of the template
// documents (see html_motion_templates.cpp).
void DesignFor(const std::string& templateId, size_t lineCount, std::vector<Beat>& out) {
    if (templateId == "chapter-opener") {
        out.push_back({0.00, SynthSoundKind::Whoosh, kCinematic, -16.0}); // background sweep
        out.push_back({0.15, SynthSoundKind::Click, kDeep, -14.0});       // accent bar
        out.push_back({0.30, SynthSoundKind::Click, kCrisp, -16.0});      // title in
        out.push_back({0.60, SynthSoundKind::Typing, kSoft, -20.0});      // subtitle in
        out.push_back({1.20, SynthSoundKind::Whoosh, kAiry, -22.0});      // orb settles
        return;
    }
    if (templateId == "bullet-list") {
        out.push_back({0.00, SynthSoundKind::Whoosh, kAiry, -18.0});      // card in
        out.push_back({0.20, SynthSoundKind::Click, kCrisp, -16.0});      // title in
        for (size_t i = 0; i < lineCount; ++i) {
            const double a = 0.6 + static_cast<double>(i) * 0.45;         // line i appears at a
            out.push_back({a - 0.1, SynthSoundKind::Click, kClickSoft, -15.0}); // badge pop
            out.push_back({a, SynthSoundKind::Typing, kSoft, -22.0});     // line slides in
        }
        return;
    }
    if (templateId == "code-explainer") {
        out.push_back({0.00, SynthSoundKind::Whoosh, kAiry, -18.0});      // card in
        out.push_back({0.15, SynthSoundKind::Click, kCrisp, -16.0});      // title in
        out.push_back({0.30, SynthSoundKind::Typing, kMechanical, -20.0}); // screenshot slot
        for (size_t i = 0; i < lineCount; ++i) {
            const double a = 0.5 + static_cast<double>(i) * 0.4;          // key row i at a, text typed a+0.2..a+0.7
            out.push_back({a, SynthSoundKind::Typing, kTypewriter, -14.0});
            out.push_back({a + 0.25, SynthSoundKind::Typing, kSoft, -24.0});
            out.push_back({a + 0.40, SynthSoundKind::Typing, kSoft, -24.0});
        }
        out.push_back({0.5 + static_cast<double>(lineCount) * 0.4 + 0.2, SynthSoundKind::Click, kClickSoft, -18.0}); // note
        return;
    }
    if (templateId == "ending-follow") {
        out.push_back({0.00, SynthSoundKind::Whoosh, kCinematic, -16.0}); // card in
        out.push_back({0.25, SynthSoundKind::Click, kClickSoft, -18.0});  // avatar pop
        out.push_back({0.40, SynthSoundKind::Typing, kSoft, -20.0});      // title
        out.push_back({0.60, SynthSoundKind::Typing, kSoft, -22.0});      // subtitle
        out.push_back({0.85, SynthSoundKind::Click, kCrisp, -14.0});      // primary button
        out.push_back({1.00, SynthSoundKind::Click, kCrisp, -16.0});      // secondary button
        return;
    }
}

} // namespace

std::vector<SynthEvent> BuildHtmlMotionClipSoundDesign(const HtmlMotionClipData& data) {
    std::vector<SynthEvent> events;
    if (data.audioMuted) return events;
    const HtmlMotionTemplateInfo* tpl = FindHtmlMotionTemplate(data.templateId);
    if (!tpl || !tpl->hasAudio) return events;
    const double gain = std::isfinite(data.audioGain) ? data.audioGain : 1.0;
    if (gain <= 0.0) return events;
    const double gainDb = 20.0 * std::log10(std::clamp(gain, 1e-6, kHtmlMotionMaxAudioGain));

    size_t lines = 0;
    if (tpl->maxLines > 0) {
        // Line-driven templates: "items" (bullet-list) / "code" (code-explainer).
        const char* name = data.templateId == "bullet-list" ? "items" : "code";
        const auto params = ResolveHtmlMotionParams(data, *tpl);
        const auto it = params.find(name);
        if (it != params.end()) lines = SplitMotionLines(it->second).size();
    }
    std::vector<Beat> beats;
    DesignFor(data.templateId, lines, beats);

    // Same deterministic per-event pitch jitter as the keyboard synth.
    const double jitterCycle[] = {0.0, 0.04, -0.03, 0.02, -0.04, 0.01, 0.03, -0.01, -0.02};
    std::stable_sort(beats.begin(), beats.end(), [](const Beat& a, const Beat& b) { return a.atSec < b.atSec; });
    size_t index = 0;
    for (const Beat& b : beats) {
        SynthEvent ev{};
        ev.time100ns = SecTo100ns(std::max(0.0, b.atSec));
        ev.kind = b.kind;
        ev.variant = b.variant;
        ev.gainDb = b.gainDb + gainDb;
        ev.pitch = std::clamp(1.0 + jitterCycle[index % 9], 0.1, 4.0);
        ev.duration100ns = static_cast<int64_t>(std::llround(SynthSoundDurationMs(b.kind, b.variant) * 1e4));
        events.push_back(ev);
        ++index;
    }
    return events;
}

std::vector<SynthEvent> BuildHtmlMotionSynthEvents(const EditTimeline& timeline) {
    std::vector<SynthEvent> out;
    const int64_t total = timeline.Duration100ns();
    auto append = [&](const HtmlMotionClipData& data, int64_t clipStart100ns, int64_t clipEnd100ns) {
        for (SynthEvent ev : BuildHtmlMotionClipSoundDesign(data)) {
            const int64_t t = clipStart100ns + ev.time100ns;
            if (t < clipStart100ns || t >= clipEnd100ns) continue; // beat past the clip end
            if (total > 0 && t >= total) continue;
            ev.time100ns = t;
            out.push_back(ev);
        }
    };
    for (const EditClip& c : timeline.clips) {
        if (c.kind != EditClipKind::Motion) continue;
        append(c.htmlMotion, c.timelineStart100ns, c.TimelineEnd100ns());
    }
    for (const HtmlMotionClip& o : timeline.htmlMotion.overlays) {
        append(o.data, o.start100ns, o.End100ns());
    }
    std::stable_sort(out.begin(), out.end(), [](const SynthEvent& a, const SynthEvent& b) { return a.time100ns < b.time100ns; });
    return out;
}

} // namespace mortalsc
