#pragma once

#include "mortalsc/html_motion_timeline.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.14 offline deterministic HTML motion engine on the system WebView2.
//
// One process-wide engine (HtmlMotionEngine::Shared()) owns a dedicated STA
// thread with an off-screen window hosting a WebView2 controller whose
// background is fully transparent. Every frame is produced by:
//   1. navigating to the embedded template document (only when the clip's
//      document inputs changed: template / params / edits / slot config),
//   2. one Runtime.evaluate that applies configure / setParams / applyEdits,
//      calls window.mortalsc.seek(t) and waits for two animation frames,
//   3. Page.captureScreenshot (PNG, alpha preserved) -> WIC -> premultiplied
//      BGRA at the canvas size.
// The same (template, params, edits, t, size) always yields identical pixels;
// the preview and the export share this single path.
//
// The browser runs with clock-free friendly switches and without network:
// every http(s) / ws(s) request is answered with an empty 403 response and
// off-document navigations are cancelled, permissions are denied, downloads
// and popups are blocked. When the WebView2 Runtime is not installed the
// engine reports Availability::RuntimeMissing; nothing is downloaded or
// installed — MissingRuntimeGuidance() carries the official download page
// instead.
// ---------------------------------------------------------------------------

struct HtmlMotionRenderRequest {
    std::string templateId;
    std::map<std::string, std::string> params;   // resolved (template defaults + overrides)
    std::vector<MotionElementEdit> edits;
    double localSec = 0.0;                       // clip-local time for seek(t)
    uint32_t width = 0;                          // canvas pixels (> 0)
    uint32_t height = 0;
    bool showCameraSlot = false;
    NormalizedRect2D cameraSlotRect{0.70, 0.66, 0.24, 0.28};
    double slotCornerRadius = 0.08;
    bool cameraAvailable = false;                // the compositor will draw a camera PiP
    bool editorMode = false;                     // show slot placeholders (editor preview)
    std::string packageDirUtf8;                  // resolves edit imagePath (package-relative)
};

struct HtmlMotionBitmap {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bgra;                   // premultiplied B8G8R8A8, width x height
};

struct HtmlMotionElementBox {
    std::string id;
    MotionElementType type = MotionElementType::Text;
    bool hidden = false;
    double x = 0.0;                              // canvas fractions
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
};

// Parses the JSON array produced by window.mortalsc.elementsLayout().
std::vector<HtmlMotionElementBox> ParseHtmlMotionElementLayout(const std::string& json);

class HtmlMotionEngine {
public:
    enum class Availability {
        Unknown = 0,
        Available,        // runtime found and the engine can render
        RuntimeMissing,   // WebView2 Runtime not installed (guidance available); also reported by
                          // builds without the WebView2 SDK (same guidance, nothing is downloaded)
        Unavailable       // the engine failed to start
    };

    struct Stats {
        uint64_t framesRendered = 0;
        uint64_t documentLoads = 0;
        uint64_t failures = 0;
    };

    static HtmlMotionEngine& Shared() noexcept;
    ~HtmlMotionEngine();

    // Probes the system runtime (cached after the first call). Thread-safe.
    Availability Probe();
    Availability availability() const noexcept;
    // Browser version string ("" until probed / when missing).
    std::string runtimeVersion() const;
    // Chinese guidance for a missing runtime (includes the official page).
    static std::string MissingRuntimeGuidance();
    // Last failure reason ("" when none).
    std::string lastError() const;

    // Renders one frame. `outLayout` (optional) receives the element boxes of
    // the rendered frame for the editor's hit testing.
    ErrorInfo RenderFrame(
        const HtmlMotionRenderRequest& req,
        HtmlMotionBitmap& out,
        std::vector<HtmlMotionElementBox>* outLayout = nullptr);

    // Encodes a bitmap as a PNG file (straight alpha). Deterministic output.
    static ErrorInfo WritePngFile(const HtmlMotionBitmap& bitmap, const std::string& pathUtf8);

    // Releases the WebView and joins the engine thread. Safe to call more than once.
    void Shutdown() noexcept;

    Stats stats() const noexcept;

    // --- test seam ---
    // Forces Probe() to report Unavailable / RenderFrame to fail with the
    // missing-runtime guidance without touching the real runtime, so the
    // "WebView2 missing" fallbacks of the preview / export / CLI are covered
    // deterministically on machines that have the runtime.
    static void SetDisabledForTest(bool disabled) noexcept;
    static bool IsDisabledForTest() noexcept;

private:
    HtmlMotionEngine();
    HtmlMotionEngine(const HtmlMotionEngine&) = delete;
    HtmlMotionEngine& operator=(const HtmlMotionEngine&) = delete;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Fills a render request from a clip data block + layer evaluation (resolves
// the template params and loads nothing else).
HtmlMotionRenderRequest MakeHtmlMotionRenderRequest(
    const HtmlMotionClipData& data,
    double localSec,
    uint32_t width,
    uint32_t height,
    bool cameraAvailable,
    bool editorMode,
    const std::string& packageDirUtf8);

} // namespace mortalsc
