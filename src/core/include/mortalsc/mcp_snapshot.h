#pragma once

#include "mortalsc/edit_timeline.h"
#include "mortalsc/mcp_tools.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <string>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.15 canvas_snapshot: renders the frame the edit timeline shows at a given
// output time with the SAME per-frame pipeline the editor monitor and the MP4
// export use (TimelinePreviewSession) and writes it as a PNG through Windows
// WIC. Used by both the editor (worker thread, private preview session so the
// UI monitor session is never touched) and mortalsc-mcp.exe (standalone
// `serve --package`).
//
// Thread-safety: call from a worker thread; the function opens, renders and
// closes its own preview session. Honors the cancel flag between steps.
// ---------------------------------------------------------------------------

struct McpSnapshotOptions {
    int64_t at100ns = 0;            // output position to render (clamped)
    std::string outPathUtf8;        // "" = <profile>/assistant/snapshots/snapshot_<sec>s.png
    std::string profileDirUtf8;     // profile root for the default path ("" = <UserProfile>\.mortalsc)
    uint32_t maxWidth = 0;          // 0 = native preview width; else downscale (even)
    uint32_t maxHeight = 0;         // 0 = keep aspect of maxWidth
    double fps = 30.0;              // export fps (motion blur sampling)
};

// Default snapshot directory: <profileDir>/assistant/snapshots (created on demand).
std::string GetMcpSnapshotDirUtf8(const std::string& profileDirUtf8);

// Default snapshot file name for an output position: "snapshot_1_25s.png"
// (seconds with two decimals, "." written as "_" so the name is shell-safe).
// Shared by the renderer's default path and canvas_snapshot so both agree.
std::string McpSnapshotDefaultFileName(int64_t at100ns);

Result<McpSnapshotInfo> RenderTimelineSnapshotPng(
    const std::string& packageDirUtf8,
    const EditTimeline& timeline,
    const McpSnapshotOptions& options,
    const std::atomic<bool>* cancelFlag = nullptr);

// Builds the McpToolContext::renderSnapshot lambda for a host. The lambda
// forwards the per-call cancel flag and uses `profileDirUtf8` for the default
// output directory when the caller gives no explicit path.
std::function<Result<McpSnapshotInfo>(const EditTimeline&, int64_t, const std::string&, uint32_t,
                                      const std::atomic<bool>*)>
MakeMcpSnapshotRenderer(const std::string& packageDirUtf8, const std::string& profileDirUtf8);

} // namespace mortalsc
