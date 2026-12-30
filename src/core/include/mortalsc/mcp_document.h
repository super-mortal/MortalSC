#pragma once

#include "mortalsc/edit_timeline.h"
#include "mortalsc/mcp_tools.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <string>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.15 offline document for mortalsc-mcp.exe (`serve --package <dir>`).
//
// The executable owns edit_timeline.json directly (no editor open). Its
// revision token is the 53-bit content fingerprint of the timeline, so any
// external change (editor, CLI, another agent) produces a different token and
// stale writers are rejected. Every write reloads the file first and refuses
// with "REVISION_CONFLICT" when the on-disk content no longer matches the
// revision the caller saw; nothing is persisted in that case. Saves go
// through SaveEditTimeline (temp file + replace).
// ---------------------------------------------------------------------------

// FNV-1a 64 over the canonical JSON of the timeline, masked to 53 bits so it
// survives a JSON number round trip unchanged. 1 is returned instead of 0.
uint64_t ComputeTimelineFingerprint(const EditTimeline& timeline) noexcept;

class McpDocument {
public:
    // Loads the package; an empty packageDirUtf8 yields an empty read-only document.
    static Result<McpDocument> Open(const std::string& packageDirUtf8);

    // Reloads edit_timeline.json from disk. Returns true when the on-disk
    // content differs from the in-memory view (external change).
    bool Refresh();

    const EditTimeline& Timeline() const noexcept { return timeline_; }
    uint64_t Revision() const noexcept { return revision_; }
    const std::string& PackageDir() const noexcept { return packageDirUtf8_; }
    bool IsReadOnly() const noexcept { return packageDirUtf8_.empty(); }

    // Builds the per-call context for ExecuteMcpToolCall.
    McpToolContext MakeContext() const;

    // Transactional apply (host side). Reloads the file, refuses when it
    // changed on disk ("REVISION_CONFLICT: ..." message), then saves
    // atomically and adopts the new revision.
    Result<EditTimeline> Apply(EditTimeline next, const std::string& toolName);

private:
    std::string packageDirUtf8_;
    EditTimeline timeline_;
    uint64_t revision_ = 1;
};

} // namespace mortalsc
