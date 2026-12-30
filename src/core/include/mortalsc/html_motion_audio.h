#pragma once

#include "mortalsc/edit_timeline.h"
#include "mortalsc/html_motion_timeline.h"
#include "mortalsc/sound_synth.h"

#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.14 procedural sound design of the HTML motion clips.
//
// Every embedded template ships with its own original beat / SFX design that
// follows the animation beats of render(t): onsets are clip-local seconds,
// rendered through the v0.11 procedural synthesizer (Typing / Click / Whoosh
// variants). Nothing is loaded from disk and nothing depends on the sound
// synth switch, so a chapter transition sounds the same whether or not the
// keyboard / mouse synth track is enabled. A muted clip (audioMuted) or a
// zero gain produces no events; onsets at/after the clip end are dropped.
// ---------------------------------------------------------------------------

// Sound design of one clip: onsets relative to the clip start (time100ns ==
// 0 is the clip start), gains already include the clip's audioGain.
std::vector<SynthEvent> BuildHtmlMotionClipSoundDesign(const HtmlMotionClipData& data);

// All HTML motion sound onsets of a timeline on the output clock (main-track
// Motion clips and overlay clips, sorted by time).
std::vector<SynthEvent> BuildHtmlMotionSynthEvents(const EditTimeline& timeline);

} // namespace mortalsc
