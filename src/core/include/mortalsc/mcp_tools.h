#pragma once

#include "mortalsc/acoustic_pause.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/mcp_protocol.h"
#include "mortalsc/speech_transcriber.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.15 AI editing assistant tools over the existing edit data model
// (v0.8 main track, v0.9 motion, v0.11 sound synth, v0.12 visual, v0.13
// subtitles & pauses, v0.14 HTML motion). No new project schema fields: every
// tool composes the pure immutable operations of edit_timeline.h /
// motion_track.h / visual_timeline.h / subtitle_track.h /
// html_motion_timeline.h and hands the resulting snapshot to the
// host through one transactional boundary.
//
// Transaction model
//   - Read tools never touch the timeline.
//   - Write tools (1) check the optimistic-lock `revision` argument against
//     McpToolContext::revision (stale -> REVISION_CONFLICT, nothing staged),
//     (2) chain pure operations on a local copy, (3) stage exactly one
//     resulting snapshot via StageWrite(). The host applies the staged
//     snapshot atomically only after the tool returned ok (history push +
//     save in the editor, SaveEditTimeline in mortalsc-mcp.exe). A host-side
//     rejection converts the result into REVISION_CONFLICT / IO_ERROR without
//     persisting anything.
//
// Extension point
//   McpToolRegistry::Add() registers further tools at runtime. The HTML
//   motion track (v0.14) is exposed through `html_motion_read` (catalogue +
//   clips) and `edit_html_motion` (add_overlay / add_transition / update /
//   remove), both following the same transaction model as every other tool.
// ---------------------------------------------------------------------------

namespace mcp {

// Tool names (stable API surface).
constexpr const char* kToolGetProjectSummary = "get_project_summary";
constexpr const char* kToolImportMedia = "import_media";
constexpr const char* kToolGetMainTrack = "get_main_track";
constexpr const char* kToolTimelineCut = "timeline_cut";
constexpr const char* kToolAnalyzeSpeech = "analyze_speech";
constexpr const char* kToolSubtitleRead = "subtitle_read";
constexpr const char* kToolSubtitleWrite = "subtitle_write";
constexpr const char* kToolSubtitleAlign = "subtitle_align";
constexpr const char* kToolEditMotion = "edit_motion";
constexpr const char* kToolEditPrivacy = "edit_privacy";
constexpr const char* kToolSynthSfx = "synth_sfx";
constexpr const char* kToolCanvasSnapshot = "canvas_snapshot";
constexpr const char* kToolHtmlMotionRead = "html_motion_read";
constexpr const char* kToolEditHtmlMotion = "edit_html_motion";

// Stable machine-readable error codes (structuredContent.error.code).
constexpr const char* kErrInvalidParams = "INVALID_PARAMS";
constexpr const char* kErrNotFound = "NOT_FOUND";
constexpr const char* kErrOutOfRange = "OUT_OF_RANGE";
constexpr const char* kErrRevisionConflict = "REVISION_CONFLICT";
constexpr const char* kErrNotConfigured = "NOT_CONFIGURED";
constexpr const char* kErrUnsupported = "UNSUPPORTED";
constexpr const char* kErrCancelled = "CANCELLED";
constexpr const char* kErrTimeout = "TIMEOUT";
constexpr const char* kErrIo = "IO_ERROR";
constexpr const char* kErrInternal = "INTERNAL";

// Read tools (never stage a write).
bool IsMcpReadTool(const std::string& name) noexcept;

} // namespace mcp

// Information returned by the host snapshot renderer (canvas_snapshot).
struct McpSnapshotInfo {
    std::string pathUtf8;
    uint32_t width = 0;
    uint32_t height = 0;
    int64_t rendered100ns = 0;
};

// Per-call context handed to every tool.
struct McpToolContext {
    EditTimeline timeline;                 // current committed state (input)
    std::string packageDirUtf8;            // package directory ("" = no package)
    uint64_t revision = 0;                 // current revision token (optimistic lock)
    // Staged write of the current tool call (set by StageWrite).
    EditTimeline staged;
    bool hasStaged = false;
    // Optional host services; empty = the tool reports UNSUPPORTED.
    // `cancelFlag` lets a long render (canvas_snapshot) honour cancellation.
    std::function<Result<McpSnapshotInfo>(const EditTimeline& timeline, int64_t at100ns,
                                          const std::string& outPathUtf8, uint32_t maxWidth,
                                          const std::atomic<bool>* cancelFlag)> renderSnapshot;
    // Speech configuration of the host (v0.13 channels). `speechConfigured`
    // is decided by the host (API enabled, or the Windows language pack for
    // `speech.languageTag` is installed) so the tool can explain its status.
    SpeechTranscribeOptions speech{};
    bool speechConfigured = false;
    std::string speechStatusHint;
    std::string profileDirUtf8;            // default output dir for snapshots ("" = package dir)
    // Cancellation / deadline.
    std::atomic<bool>* cancelFlag = nullptr;
    std::chrono::steady_clock::time_point deadline{};
    // Snapshot output dir overrides via arguments (per call).
    std::string lastSnapshotPathUtf8;
    // Package files this call created BEFORE the host applied the staged
    // write (media copy, sticker copy, synthesized WAV). ExecuteMcpToolCall
    // removes them again when the apply fails or is impossible, so a
    // REVISION_CONFLICT never leaves orphan files in the package.
    std::vector<std::string> ownedPackageFilesUtf8;

    bool Cancelled() const noexcept { return cancelFlag && cancelFlag->load(); }
    bool TimedOut() const noexcept {
        return deadline != std::chrono::steady_clock::time_point{} && std::chrono::steady_clock::now() > deadline;
    }
};

// Validates + normalizes `next` and records it as the staged write of this
// call. A second staging inside one call is an INTERNAL error.
ErrorInfo StageWrite(McpToolContext& ctx, EditTimeline next, const std::string& toolName);

// Optimistic-lock check shared by every write tool: `revision` is required
// and must equal ctx.revision.
McpToolResult CheckWriteRevision(const JsonValue& args, const McpToolContext& ctx);

class McpToolRegistry {
public:
    static McpToolRegistry Builtin();

    void Add(McpToolDefinition def);
    const std::vector<McpToolDefinition>& Definitions() const noexcept { return defs_; }
    bool Has(const std::string& name) const;
    // Executes one tool inside the context (no host apply).
    McpToolResult Call(const std::string& name, const JsonValue& args, McpToolContext& ctx) const;

private:
    std::vector<McpToolDefinition> defs_;
    std::vector<std::function<McpToolResult(const JsonValue&, McpToolContext&)>> handlers_;
};

// Applies the host transaction after a successful tool call. `apply` receives
// the staged snapshot and returns the committed timeline or an error whose
// message starting with "REVISION_CONFLICT" maps to that code (else IO_ERROR).
using McpApplyFn = std::function<Result<EditTimeline>(EditTimeline next, const std::string& toolName)>;

McpToolResult ExecuteMcpToolCall(
    const McpToolRegistry& registry,
    const std::string& name,
    const JsonValue& args,
    McpToolContext& ctx,
    const McpApplyFn& apply);

// JSON helpers shared with the editor UI (step log summary).
std::string McpSummarizeArguments(const JsonValue& args, size_t maxLength = 120);
std::string FormatSecondsMcp(int64_t t100ns);
// Hosts call this after a write was persisted so the agent learns the new
// optimistic-lock token without a second read: sets structuredContent.revision
// and appends " -> revision <n>" to the text (only when the result is ok).
void McpAnnotateCommittedRevision(McpToolResult& result, uint64_t newRevision);

} // namespace mortalsc
