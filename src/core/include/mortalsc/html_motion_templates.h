#pragma once

#include <string>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.14 embedded original HTML motion templates (UTF-8 HTML documents).
//
// Every document is self-contained (no external files, fonts, scripts or
// network access), paints on a transparent canvas unless its template info
// says `opaqueBackground`, and computes all motion inside render(t) from the
// time value handed in through window.mortalsc.seek(t) — no CSS animations /
// transitions, no requestAnimationFrame, no Date.now / performance.now. A
// shared guard ahead of each template's own code enforces the static part of
// this (clock / random source / timers yield constants, CSS animations and
// transitions are off); the unit tests scan the template code for the rest.
//
// Each document embeds the same JSON manifest (`<script id="mortalsc-manifest"
// type="application/json">`) that the C++ HtmlMotionTemplates() table
// declares; the unit tests verify that both stay in sync.
// ---------------------------------------------------------------------------

// The embedded document of a template id ("chapter-opener" ...). Empty for unknown ids.
const std::string& HtmlMotionTemplateDocument(const std::string& templateId);

// Extracts the embedded manifest JSON text of a document ("" when absent).
std::string HtmlMotionTemplateManifestJson(const std::string& templateId);

// Shared runtime script (window.mortalsc = { configure, setParams, applyEdits,
// seek, elementsLayout, ready }) appended to every template document.
const std::string& HtmlMotionRuntimeScript();

// Determinism guard every document carries ahead of its own code: the CSS
// rule (animations / transitions off) and the script that replaces the clock,
// the random source and the timers by constants / no-ops. Exposed so the
// static template scan can tell the guard from the template's own code.
const char* HtmlMotionDeterminismGuardCss();
const std::string& HtmlMotionDeterminismGuardScript();

} // namespace mortalsc
