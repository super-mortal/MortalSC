#include "mortalsc/mcp_document.h"

#include "mortalsc/edit_timeline.h"
#include "mortalsc/logger.h"

#include <cstring>
#include <string>

namespace mortalsc {

namespace {

constexpr uint64_t kFnvOffsetBasis = 1469598103934665603ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;

} // namespace

uint64_t ComputeTimelineFingerprint(const EditTimeline& timeline) noexcept {
    const std::string json = SerializeEditTimelineJson(timeline, 0);
    uint64_t hash = kFnvOffsetBasis;
    for (unsigned char c : json) {
        hash ^= c;
        hash *= kFnvPrime;
    }
    // 53 bits: exactly representable as a JSON / double integer.
    uint64_t masked = hash & ((1ULL << 53) - 1);
    if (masked == 0) masked = 1;
    return masked;
}

Result<McpDocument> McpDocument::Open(const std::string& packageDirUtf8) {
    McpDocument doc;
    doc.packageDirUtf8_ = packageDirUtf8;
    if (!packageDirUtf8.empty()) {
        Result<EditTimeline> loaded = LoadEditTimeline(packageDirUtf8);
        if (!loaded.Ok()) return Result<McpDocument>::Failure(loaded.error);
        doc.timeline_ = std::move(loaded.value);
    }
    doc.revision_ = ComputeTimelineFingerprint(doc.timeline_);
    return Result<McpDocument>::Success(std::move(doc));
}

bool McpDocument::Refresh() {
    if (IsReadOnly()) return false;
    Result<EditTimeline> loaded = LoadEditTimeline(packageDirUtf8_);
    if (!loaded.Ok()) return false;
    const uint64_t fp = ComputeTimelineFingerprint(loaded.value);
    if (fp == revision_) return false;
    timeline_ = std::move(loaded.value);
    revision_ = fp;
    return true;
}

McpToolContext McpDocument::MakeContext() const {
    McpToolContext ctx;
    ctx.timeline = timeline_;
    ctx.packageDirUtf8 = packageDirUtf8_;
    ctx.revision = revision_;
    return ctx;
}

Result<EditTimeline> McpDocument::Apply(EditTimeline next, const std::string& toolName) {
    if (IsReadOnly()) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidState,
            "REVISION_CONFLICT: no package is open in this server (read-only mode)");
    }
    // Optimistic lock against the file: reload and compare with the revision
    // the caller based its edit on.
    Result<EditTimeline> onDisk = LoadEditTimeline(packageDirUtf8_);
    if (!onDisk.Ok()) {
        return Result<EditTimeline>::Failure(onDisk.error.code,
            "REVISION_CONFLICT: edit_timeline.json can no longer be read: " + onDisk.error.message);
    }
    const uint64_t diskFp = ComputeTimelineFingerprint(onDisk.value);
    if (diskFp != revision_) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidState,
            "REVISION_CONFLICT: the project changed on disk while the assistant was working (revision " +
            std::to_string(diskFp) + " vs " + std::to_string(revision_) + "); re-read and retry. Nothing was persisted.");
    }
    ErrorInfo saved = SaveEditTimeline(packageDirUtf8_, next, true);
    if (!saved.Ok()) {
        return Result<EditTimeline>::Failure(saved);
    }
    timeline_ = next;
    revision_ = ComputeTimelineFingerprint(timeline_);
    LogInfo("[mcp-document] " + toolName + " persisted revision " + std::to_string(revision_));
    return Result<EditTimeline>::Success(std::move(next));
}

} // namespace mortalsc
