// ---------------------------------------------------------------------------
// MortalSC v0.15 — MCP protocol, revision lock, atomic rounds, bridge
// security and tool validation unit tests (independent executable, no
// dependency on the other test suites).
// ---------------------------------------------------------------------------
#include "mortalsc/acoustic_pause.h"
#include "mortalsc/app_config.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/assistant_round.h"
#include "mortalsc/cli_args.h"
#include "mortalsc/edit_history.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/mcp_bridge.h"
#include "mortalsc/mcp_bridge_queue.h"
#include "mortalsc/mcp_document.h"
#include "mortalsc/mcp_protocol.h"
#include "mortalsc/mcp_snapshot.h"
#include "mortalsc/mcp_tools.h"
#include "mortalsc/project.h"
#include "mortalsc/subtitle_track.h"
#include "mortalsc/timeline_preview.h"
#include "media_synth.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#include <shellapi.h>

using namespace mortalsc;

namespace {

constexpr int64_t kSec = 10'000'000LL;
constexpr int64_t kMs = 10'000LL;

int g_passed = 0;
int g_failed = 0;
int g_cases = 0;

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
#define EXPECT_NEAR(a, b, eps) Check((std::abs((a) - (b)) <= (eps)), #a " ~= " #b, __FILE__, __LINE__)

JsonValue J(std::string_view text) {
    JsonValue v;
    std::string err;
    ParseJson(std::string(text), v, &err);
    return v;
}

std::string JStr(const JsonValue& j, const char* key) { return j.GetString(key); }

EditTimeline MakePaperTimeline(double secDuration) {
    EditTimeline tl{};
    EditMediaSource src{};
    src.id = "src-1";
    src.kind = EditSourceKind::Screen;
    src.path = "tracks/screen.mp4";
    src.displayName = "口播主轨";
    src.width = 1920;
    src.height = 1080;
    src.fps = 30.0;
    src.duration100ns = static_cast<int64_t>(std::llround(secDuration * static_cast<double>(kSec)));
    tl.sources.push_back(src);

    EditClip clip{};
    clip.id = "clip-1";
    clip.kind = EditClipKind::Media;
    clip.sourceId = "src-1";
    clip.sourceIn100ns = 0;
    clip.sourceOut100ns = src.duration100ns;
    clip.speed = 1.0;
    clip.timelineStart100ns = 0;
    clip.duration100ns = src.duration100ns;
    tl.clips.push_back(clip);
    return tl;
}

std::filesystem::path MakePackageDir(const std::filesystem::path& root, double secDuration = 6.0) {
    std::error_code ec;
    const std::filesystem::path pkg = root / "demo.mortalsc";
    std::filesystem::create_directories(pkg / "tracks", ec);
    // A placeholder file so source paths resolve; the paper timeline never decodes.
    { std::ofstream ofs(pkg / "tracks" / "screen.mp4", std::ios::binary); ofs << "mp4"; }
    ErrorInfo saved = SaveEditTimeline(PathToUtf8(pkg), MakePaperTimeline(secDuration), true);
    if (!saved.Ok()) std::cerr << "package save failed: " << saved.message << "\n";
    return pkg;
}

McpToolContext PaperContext(const EditTimeline& tl, uint64_t revision = 7) {
    McpToolContext ctx;
    ctx.timeline = tl;
    ctx.revision = revision;
    return ctx;
}

JsonValue WriteArgs(const char* json, uint64_t revision) {
    JsonValue a = J(json);
    a["revision"] = JsonValue::MakeNumber(static_cast<double>(revision));
    return a;
}

std::string ExeDirUtf8() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    std::wstring p(buf, n);
    const size_t slash = p.find_last_of(L"\\/");
    return WideToUtf8(p.substr(0, slash));
}

struct ProcessOutput { std::string out; std::string err; DWORD exitCode = 999; };

// Runs `exe args`, feeds `stdinData` and collects stdout / stderr separately.
ProcessOutput RunProcess(const std::filesystem::path& exe, const std::wstring& args, const std::string& stdinData, DWORD timeoutMs = 30000) {
    ProcessOutput result;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE inRead = nullptr, inWrite = nullptr, outRead = nullptr, outWrite = nullptr, errRead = nullptr, errWrite = nullptr;
    CreatePipe(&inRead, &inWrite, &sa, 0);
    CreatePipe(&outRead, &outWrite, &sa, 0);
    CreatePipe(&errRead, &errWrite, &sa, 0);
    SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inRead;
    si.hStdOutput = outWrite;
    si.hStdError = errWrite;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe.wstring() + L"\"" + args;
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    const BOOL ok = CreateProcessW(exe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(inRead);
    CloseHandle(outWrite);
    CloseHandle(errWrite);
    std::thread feeder([&]() {
        if (!stdinData.empty()) {
            DWORD written = 0;
            WriteFile(inWrite, stdinData.data(), static_cast<DWORD>(stdinData.size()), &written, nullptr);
        }
        CloseHandle(inWrite);
    });
    std::mutex collectMutex;
    std::thread outThread([&]() {
        char buf[4096];
        DWORD got = 0;
        for (;;) {
            if (!ReadFile(outRead, buf, sizeof(buf), &got, nullptr) || got == 0) break;
            std::lock_guard<std::mutex> lock(collectMutex);
            result.out.append(buf, got);
        }
    });
    std::thread errThread([&]() {
        char buf[4096];
        DWORD got = 0;
        for (;;) {
            if (!ReadFile(errRead, buf, sizeof(buf), &got, nullptr) || got == 0) break;
            std::lock_guard<std::mutex> lock(collectMutex);
            result.err.append(buf, got);
        }
    });
    if (!ok) {
        CloseHandle(inWrite);
    }
    WaitForSingleObject(pi.hProcess, timeoutMs);
    GetExitCodeProcess(pi.hProcess, &result.exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    feeder.join();
    outThread.join();
    errThread.join();
    CloseHandle(outRead);
    CloseHandle(errRead);
    return result;
}

std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    size_t start = 0;
    for (;;) {
        const size_t nl = text.find('\n', start);
        if (nl == std::string::npos) break;
        std::string line = text.substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) lines.push_back(line);
        start = nl + 1;
    }
    if (start < text.size()) {
        std::string rest = text.substr(start);
        if (!rest.empty() && rest.back() == '\r') rest.pop_back();
        if (!rest.empty()) lines.push_back(rest);
    }
    return lines;
}

// ---------------------------------------------------------------------------
// 1. JSON-RPC 2.0 / MCP schema, error codes and result shapes
// ---------------------------------------------------------------------------
void TestJsonRpcSchemaAndErrors() {
    ++g_cases;
    McpToolRegistry registry = McpToolRegistry::Builtin();
    EXPECT_EQ(registry.Definitions().size(), 14u);

    // Every definition: object schema, additionalProperties false, write tools require revision.
    for (const McpToolDefinition& d : registry.Definitions()) {
        EXPECT_TRUE(d.inputSchema.IsObject());
        EXPECT_EQ(JStr(d.inputSchema, "type"), std::string("object"));
        const JsonValue* ap = d.inputSchema.Find("additionalProperties");
        EXPECT_TRUE(ap && ap->IsBool() && !ap->boolVal);
        const JsonValue* req = d.inputSchema.Find("required");
        bool hasRevision = false;
        if (req && req->IsArray()) for (const JsonValue& r : req->arrayVal) if (r.stringVal == "revision") hasRevision = true;
        const bool readOnly = mcp::IsMcpReadTool(d.name);
        const bool revisionOptional = (d.name == mcp::kToolAnalyzeSpeech || d.name == mcp::kToolSubtitleAlign); // read ops inside
        if (revisionOptional) {
            EXPECT_FALSE(hasRevision);
        } else {
            EXPECT_EQ(hasRevision, !readOnly);
        }
        EXPECT_FALSE(d.description.empty());
    }

    int calls = 0;
    McpServerHandler server(
        [&]() { return registry.Definitions(); },
        [&](const std::string& name, const JsonValue& args, const std::shared_ptr<std::atomic<bool>>&) {
            ++calls;
            if (name == mcp::kToolTimelineCut) {
                return McpToolResult::Fail(mcp::kErrRevisionConflict, "revision 1 is stale");
            }
            McpToolContext ctx;
            ctx.timeline = MakePaperTimeline(6.0);
            ctx.revision = 42;
            return registry.Call(name, args, ctx);
        });

    // Before initialize: tools/* are refused with -32600, ping is allowed.
    auto before = server.HandleLine(R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})");
    EXPECT_EQ(before.kind, McpServerHandler::Outcome::Kind::Response);
    EXPECT_EQ(before.response.Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::InvalidRequest));
    EXPECT_EQ(calls, 0);

    auto init = server.HandleLine(R"({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})");
    EXPECT_TRUE(server.Initialized());
    const JsonValue* ir = init.response.Find("result");
    EXPECT_TRUE(ir != nullptr);
    EXPECT_EQ(JStr(*ir, "protocolVersion"), std::string(kMcpProtocolVersion));
    EXPECT_EQ(ir->Find("serverInfo")->GetString("name"), std::string(kMcpServerName));
    EXPECT_EQ(ir->Find("serverInfo")->GetString("version"), std::string(kMcpServerVersion));
    EXPECT_EQ(init.response.GetInt("id", -1), 0);

    auto ping = server.HandleLine(R"({"jsonrpc":"2.0","id":"p","method":"ping"})");
    EXPECT_EQ(ping.response.GetString("id"), std::string("p"));
    EXPECT_TRUE(ping.response.Find("result") != nullptr);

    auto list = server.HandleLine(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
    const JsonValue* tools = list.response.Find("result")->Find("tools");
    EXPECT_TRUE(tools && tools->IsArray());
    EXPECT_EQ(tools->arrayVal.size(), 14u);
    std::set<std::string> names;
    for (const JsonValue& t : tools->arrayVal) names.insert(t.GetString("name"));
    EXPECT_EQ(names.count(mcp::kToolEditHtmlMotion), 1u);
    EXPECT_EQ(names.count(mcp::kToolHtmlMotionRead), 1u);
    EXPECT_EQ(names.count(mcp::kToolCanvasSnapshot), 1u);
    // The HTML motion pair: read tool annotated readOnly, write tool not.
    for (const JsonValue& t : tools->arrayVal) {
        const JsonValue* ann = t.Find("annotations");
        if (t.GetString("name") == mcp::kToolHtmlMotionRead) EXPECT_TRUE(ann && ann->GetBool("readOnlyHint", false));
        if (t.GetString("name") == mcp::kToolEditHtmlMotion) EXPECT_TRUE(ann && !ann->GetBool("readOnlyHint", true));
    }

    // Unknown method -> -32601; unknown tool -> -32602; missing name -> -32602.
    auto unknownMethod = server.HandleLine(R"({"jsonrpc":"2.0","id":3,"method":"nope"})");
    EXPECT_EQ(unknownMethod.response.Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::MethodNotFound));
    auto unknownTool = server.HandleLine(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"nope"}})");
    EXPECT_EQ(unknownTool.response.Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::InvalidParams));
    auto noName = server.HandleLine(R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{}})");
    EXPECT_EQ(noName.response.Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::InvalidParams));
    EXPECT_EQ(calls, 0);

    // Malformed JSON -> -32700, batch array -> -32600, bad jsonrpc -> -32600.
    auto parse = server.HandleLine("{not json");
    EXPECT_EQ(parse.response.Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::ParseError));
    auto batch = server.HandleLine(R"([{"jsonrpc":"2.0","id":1,"method":"ping"}])");
    EXPECT_EQ(batch.response.Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::InvalidRequest));
    auto badVersion = server.HandleLine(R"({"jsonrpc":"1.0","id":1,"method":"ping"})");
    EXPECT_EQ(badVersion.response.Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::InvalidRequest));

    // Notifications are never answered (including cancelled, which is surfaced to the transport).
    auto note = server.HandleLine(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    EXPECT_EQ(note.kind, McpServerHandler::Outcome::Kind::None);
    auto cancel = server.HandleLine(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":99}})");
    EXPECT_EQ(cancel.kind, McpServerHandler::Outcome::Kind::Cancel);
    EXPECT_EQ(cancel.cancelledRequestId.type, JsonValue::Type::Number);
    EXPECT_TRUE(cancel.cancelledRequestId.numberVal == 99.0);
    auto malformedNote = server.HandleLine(R"({"jsonrpc":"2.0"})");
    EXPECT_EQ(malformedNote.kind, McpServerHandler::Outcome::Kind::None);

    // Successful tools/call: MCP result shape.
    auto summary = server.HandleLine(R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"get_project_summary","arguments":{}}})");
    const JsonValue* sr = summary.response.Find("result");
    EXPECT_TRUE(sr != nullptr);
    EXPECT_FALSE(sr->GetBool("isError", false));
    const JsonValue* content = sr->Find("content");
    EXPECT_TRUE(content && content->IsArray() && !content->arrayVal.empty());
    EXPECT_EQ(content->arrayVal.front().GetString("type"), std::string("text"));
    EXPECT_EQ(sr->Find("structuredContent")->GetInt("revision", 0), 42);
    EXPECT_EQ(summary.response.GetInt("id", -1), 6);

    // Failed tools/call: isError + structured error code/message.
    auto conflict = server.HandleLine(R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"timeline_cut","arguments":{"op":"split"}}})");
    const JsonValue* cr = conflict.response.Find("result");
    EXPECT_TRUE(cr->GetBool("isError", false));
    const JsonValue* err = cr->Find("structuredContent")->Find("error");
    EXPECT_EQ(err->GetString("code"), std::string(mcp::kErrRevisionConflict));
    EXPECT_TRUE(err->GetString("message").find("stale") != std::string::npos);
    EXPECT_TRUE(cr->Find("content")->arrayVal.front().GetString("text").rfind(mcp::kErrRevisionConflict, 0) == 0);

    // Wire form: compact JSON + "\n".
    std::string wire = McpSerializeRpcMessage(summary.response);
    EXPECT_TRUE(!wire.empty() && wire.back() == '\n');
    EXPECT_TRUE(wire.find("\n", 0) == wire.size() - 1);
    EXPECT_TRUE(wire.find("\": ") == std::string::npos); // compact: no pretty-print separators
    // Numeric ids survive; string ids too.
    EXPECT_EQ(McpMakeRpcResult(JsonValue::MakeString("abc"), JsonValue::MakeObject()).GetString("id"), std::string("abc"));
    EXPECT_TRUE(McpIsValidRpcId(JsonValue::MakeNull()));
    EXPECT_FALSE(McpIsValidRpcId(JsonValue::MakeArray()));

    // McpToolResult::Fail carries optional structured data.
    McpToolResult fail = McpToolResult::Fail("X_CODE", "boom", J(R"({"a":1})"));
    JsonValue fr = fail.ToCallResult();
    EXPECT_EQ(fr.Find("structuredContent")->Find("error")->Find("data")->GetInt("a", 0), 1);
    EXPECT_EQ(fail.text, std::string("X_CODE: boom"));
}

// ---------------------------------------------------------------------------
// 2. Revision conflict, external write detection, atomic apply
// ---------------------------------------------------------------------------
void TestRevisionConflictAndAtomicApply() {
    ++g_cases;
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "mortalsc_v015_revision_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path pkg = MakePackageDir(root);
    const std::string pkgUtf8 = PathToUtf8(pkg);

    // Fingerprint: 53-bit, stable, content sensitive.
    const EditTimeline paper = MakePaperTimeline(6.0);
    const uint64_t fp1 = ComputeTimelineFingerprint(paper);
    EXPECT_TRUE(fp1 > 0 && fp1 < (1ULL << 53));
    EXPECT_EQ(fp1, ComputeTimelineFingerprint(MakePaperTimeline(6.0)));
    EXPECT_TRUE(ComputeTimelineFingerprint(MakePaperTimeline(7.0)) != fp1);
    // Round-trips exactly through JSON as a double.
    JsonValue num = JsonValue::MakeNumber(static_cast<double>(fp1));
    EXPECT_EQ(static_cast<uint64_t>(num.numberVal), fp1);

    Result<McpDocument> opened = McpDocument::Open(pkgUtf8);
    EXPECT_TRUE(opened.Ok());
    McpDocument doc = std::move(opened.value);
    const uint64_t rev = doc.Revision();
    EXPECT_EQ(rev, ComputeTimelineFingerprint(doc.Timeline()));

    McpToolRegistry registry = McpToolRegistry::Builtin();
    int applies = 0;
    McpApplyFn apply = [&](EditTimeline next, const std::string& tool) {
        ++applies;
        return doc.Apply(std::move(next), tool);
    };
    auto call = [&](const char* tool, const JsonValue& args, McpToolResult* out = nullptr) {
        McpToolContext ctx = doc.MakeContext();
        McpToolResult r = ExecuteMcpToolCall(registry, tool, args, ctx, apply);
        if (out) *out = r;
        return r;
    };

    // Read: summary reports the revision and stages nothing.
    McpToolResult summary = call(mcp::kToolGetProjectSummary, J(R"({})"));
    EXPECT_TRUE(summary.ok);
    EXPECT_EQ(summary.structured.GetInt("revision", 0), static_cast<int64_t>(rev));
    EXPECT_FALSE(summary.structured.GetBool("persisted", true));
    EXPECT_EQ(applies, 0);

    // Write without revision -> INVALID_PARAMS, nothing applied.
    McpToolResult noRev = call(mcp::kToolTimelineCut, J(R"({"op":"split","clipId":"clip-1","atSec":3.0})"));
    EXPECT_FALSE(noRev.ok);
    EXPECT_EQ(noRev.errorCode, std::string(mcp::kErrInvalidParams));
    EXPECT_EQ(applies, 0);

    // Write with a stale revision -> REVISION_CONFLICT with expected/got data, nothing applied.
    McpToolResult stale = call(mcp::kToolTimelineCut, WriteArgs(R"({"op":"split","clipId":"clip-1","atSec":3.0})", rev + 1));
    EXPECT_FALSE(stale.ok);
    EXPECT_EQ(stale.errorCode, std::string(mcp::kErrRevisionConflict));
    EXPECT_EQ(stale.structured.Find("error")->Find("data")->GetInt("expectedRevision", 0), static_cast<int64_t>(rev));
    EXPECT_EQ(stale.structured.Find("error")->Find("data")->GetInt("gotRevision", 0), static_cast<int64_t>(rev + 1));
    EXPECT_EQ(applies, 0);

    // Valid write: persisted, revision advanced, file on disk updated.
    McpToolResult split = call(mcp::kToolTimelineCut, WriteArgs(R"({"op":"split","clipId":"clip-1","atSec":3.0})", rev));
    EXPECT_TRUE(split.ok);
    EXPECT_EQ(split.errorCode, std::string());
    EXPECT_TRUE(split.structured.GetBool("persisted", false));
    EXPECT_EQ(split.structured.GetInt("clipCount", 0), 2);
    EXPECT_EQ(applies, 1);
    const uint64_t rev2 = doc.Revision();
    EXPECT_TRUE(rev2 != rev);
    EXPECT_EQ(rev2, ComputeTimelineFingerprint(doc.Timeline()));
    Result<EditTimeline> onDisk = LoadEditTimeline(pkgUtf8);
    EXPECT_TRUE(onDisk.Ok());
    EXPECT_EQ(onDisk.value.clips.size(), 2u);

    // The OLD revision is now stale for real.
    McpToolResult stale2 = call(mcp::kToolTimelineCut, WriteArgs(R"({"op":"split","clipId":"clip-1","atSec":1.5})", rev));
    EXPECT_FALSE(stale2.ok);
    EXPECT_EQ(stale2.errorCode, std::string(mcp::kErrRevisionConflict));
    EXPECT_EQ(applies, 1);
    Result<EditTimeline> unchanged = LoadEditTimeline(pkgUtf8);
    EXPECT_EQ(unchanged.value.clips.size(), 2u);

    // Second write with the fresh revision coalesces on the document.
    McpToolResult marker = call(mcp::kToolTimelineCut, WriteArgs(R"({"op":"add_marker","atSec":1.0,"label":"intro"})", rev2));
    EXPECT_TRUE(marker.ok);
    EXPECT_EQ(doc.Timeline().markers.size(), 1u);
    const uint64_t rev3 = doc.Revision();

    // External write (another process / the editor) changes the file behind our back.
    Result<EditTimeline> external = LoadEditTimeline(pkgUtf8);
    EditTimeline ex = external.value;
    EditMarker m{};
    m.id = "ext-marker";
    m.timeline100ns = 2 * kSec;
    m.label = "external";
    ex.markers.push_back(m);
    EXPECT_TRUE(SaveEditTimeline(pkgUtf8, ex, true).Ok());
    // The in-memory document still believes rev3; applying now must be rejected.
    const std::string ownMarker = doc.Timeline().markers[0].id;
    JsonValue removeOwn = J(R"({"op":"remove_marker"})");
    removeOwn["markerId"] = JsonValue::MakeString(ownMarker);
    removeOwn["revision"] = JsonValue::MakeNumber(static_cast<double>(rev3));
    McpToolResult ext = call(mcp::kToolTimelineCut, removeOwn);
    EXPECT_FALSE(ext.ok);
    EXPECT_EQ(ext.errorCode, std::string(mcp::kErrRevisionConflict));
    EXPECT_TRUE(ext.errorMessage.rfind("the write was not persisted: REVISION_CONFLICT", 0) == 0);
    Result<EditTimeline> afterReject = LoadEditTimeline(pkgUtf8);
    EXPECT_EQ(afterReject.value.markers.size(), 2u); // both markers: ours + external, nothing removed

    // Refresh picks up the external change and yields the matching revision.
    EXPECT_TRUE(doc.Refresh());
    EXPECT_EQ(doc.Revision(), ComputeTimelineFingerprint(afterReject.value));
    McpToolResult removeExt = call(mcp::kToolTimelineCut, WriteArgs(R"({"op":"remove_marker","markerId":"ext-marker"})", doc.Revision()));
    EXPECT_TRUE(removeExt.ok);
    EXPECT_EQ(doc.Timeline().markers.size(), 1u);
    EXPECT_FALSE(doc.Refresh());

    // Host-side apply failure mapping: "REVISION_CONFLICT" prefix -> REVISION_CONFLICT, else IO_ERROR.
    {
        McpToolContext ctx = PaperContext(paper, 5);
        McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolTimelineCut, WriteArgs(R"({"op":"add_marker","atSec":1.0})", 5), ctx,
            [](EditTimeline, const std::string&) { return Result<EditTimeline>::Failure(ErrorCode::InvalidState, "REVISION_CONFLICT: changed"); });
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_FALSE(ctx.hasStaged);
    }
    {
        McpToolContext ctx = PaperContext(paper, 5);
        McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolTimelineCut, WriteArgs(R"({"op":"add_marker","atSec":1.0})", 5), ctx,
            [](EditTimeline, const std::string&) { return Result<EditTimeline>::Failure(ErrorCode::IoError, "disk full"); });
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.errorCode, std::string(mcp::kErrIo));
        EXPECT_FALSE(ctx.hasStaged);
    }
    // No apply function = read-only server: the staged write is refused, never persisted.
    {
        McpToolContext ctx = PaperContext(paper, 5);
        McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolTimelineCut, WriteArgs(R"({"op":"add_marker","atSec":1.0})", 5), ctx, nullptr);
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.errorCode, std::string(mcp::kErrUnsupported));
    }

    // Read-only document (no package): writes are refused with a REVISION_CONFLICT explanation.
    Result<McpDocument> ro = McpDocument::Open("");
    EXPECT_TRUE(ro.Ok());
    EXPECT_TRUE(ro.value.IsReadOnly());
    Result<EditTimeline> roApply = ro.value.Apply(paper, "timeline_cut");
    EXPECT_FALSE(roApply.Ok());
    EXPECT_TRUE(roApply.error.message.rfind("REVISION_CONFLICT", 0) == 0);
    EXPECT_FALSE(ro.value.Refresh());
    EXPECT_TRUE(McpDocument::Open("Z:\\definitely\\missing\\dir").Ok() == false);

    std::filesystem::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// 3. Atomic rounds: one assistant round = one history snapshot, interleaving
// ---------------------------------------------------------------------------
void TestRoundUndoAndInterleaving() {
    ++g_cases;
    EditTimeline base = MakePaperTimeline(6.0);
    auto s0 = std::make_shared<const EditTimeline>(base);
    EditHistory history(s0);
    AssistantRoundTracker round;

    // Steps can be logged before anything is written.
    AssistantStepRecord step{};
    step.tool = mcp::kToolGetProjectSummary;
    step.argsSummary = "{}";
    step.summary = "Project: 1 clips";
    step.durationMs = 1.5;
    round.Begin();
    round.AddStep(step);
    EXPECT_TRUE(round.Active());
    EXPECT_FALSE(round.Touched());
    EXPECT_FALSE(round.CanUndoRound(history));

    // Three accepted writes in one round -> ONE undo step.
    Result<EditTimeline> w1 = SplitClip(*history.Current(), "clip-1", 3 * kSec);
    EXPECT_TRUE(w1.Ok());
    auto st1 = std::make_shared<const EditTimeline>(w1.value);
    round.OnAssistantCommit(history, st1);
    EXPECT_EQ(history.UndoDepth(), 1u);
    SubtitleCue cue{};
    cue.start100ns = 1 * kSec;
    cue.end100ns = 2 * kSec;
    cue.primaryText = "你好";
    Result<EditTimeline> w2 = AddTimelineSubtitleCue(*history.Current(), cue);
    EXPECT_TRUE(w2.Ok());
    auto st2 = std::make_shared<const EditTimeline>(w2.value);
    round.OnAssistantCommit(history, st2);
    Result<EditTimeline> w3 = AddMarker(*history.Current(), 500 * kMs, "intro", "");
    EXPECT_TRUE(w3.Ok());
    auto st3 = std::make_shared<const EditTimeline>(w3.value);
    round.OnAssistantCommit(history, st3);
    EXPECT_EQ(history.UndoDepth(), 1u);
    EXPECT_EQ(round.WriteCount(), 3u);
    EXPECT_EQ(history.Current(), st3);
    EXPECT_TRUE(round.CanUndoRound(history));
    EXPECT_EQ(history.RedoDepth(), 0u);

    // A rejected write never reaches OnAssistantCommit: depth unchanged, state unchanged.
    EXPECT_EQ(history.UndoDepth(), 1u);
    EXPECT_EQ(history.Current(), st3);

    // Undo the whole round with a single Undo: pre-round snapshot restored (same pointer).
    auto restored = round.UndoRound(history);
    EXPECT_EQ(restored, s0);
    EXPECT_EQ(history.Current(), s0);
    EXPECT_EQ(history.UndoDepth(), 0u);
    EXPECT_FALSE(round.CanUndoRound(history));
    EXPECT_EQ(history.RedoDepth(), 1u);
    EXPECT_EQ(ComputeTimelineFingerprint(*history.Current()), ComputeTimelineFingerprint(base));
    EXPECT_FALSE(history.Undo());
    EXPECT_TRUE(history.Redo());
    EXPECT_EQ(history.Current(), st3);
    EXPECT_FALSE(history.Redo());

    // Interleaving: assistant write, MANUAL edit, assistant write -> two clean
    // undo steps; "撤销本轮" disabled, Ctrl+Z works step by step.
    history.Reset(s0);
    round.Begin();
    round.OnAssistantCommit(history, st1);
    EXPECT_EQ(history.UndoDepth(), 1u);
    Result<EditTimeline> manual = AddMarker(*history.Current(), 100 * kMs, "manual", "");
    EXPECT_TRUE(manual.Ok());
    auto man = std::make_shared<const EditTimeline>(manual.value);
    history.Push(man); // manual edit: ordinary push
    EXPECT_EQ(history.UndoDepth(), 2u);
    round.OnAssistantCommit(history, st2);
    EXPECT_EQ(history.UndoDepth(), 3u); // pushed, not coalesced
    EXPECT_EQ(history.Current(), st2);
    EXPECT_TRUE(round.Broken());
    EXPECT_FALSE(round.CanUndoRound(history));
    EXPECT_TRUE(round.UndoRound(history) == nullptr);
    EXPECT_TRUE(history.Undo());
    EXPECT_EQ(history.Current(), man);
    EXPECT_TRUE(history.Undo());
    EXPECT_EQ(history.Current(), st1);
    EXPECT_TRUE(history.Undo());
    EXPECT_EQ(history.Current(), s0);
    round.End();
    EXPECT_FALSE(round.Active());

    // Same pointer twice is a no-op; ReplaceCurrent clears redo.
    history.Reset(s0);
    EXPECT_FALSE(history.Undo());
    history.ReplaceCurrent(st1);
    EXPECT_EQ(history.UndoDepth(), 0u);
    EXPECT_EQ(history.Current(), st1);
    history.ReplaceCurrent(st1);
    EXPECT_EQ(history.Current(), st1);
    // A write on a history whose current state is already the result is a no-op for Push/ReplaceCurrent.
    round.Begin();
    round.OnAssistantCommit(history, st1);
    EXPECT_EQ(history.UndoDepth(), 0u);
    EXPECT_EQ(round.WriteCount(), 1u);
    round.End();

    // ReplaceCurrent discards a redo branch like Push does.
    EditHistory h2(s0);
    Result<EditTimeline> a = AddMarker(*h2.Current(), 1 * kSec, "a", "");
    auto sa = std::make_shared<const EditTimeline>(a.value);
    h2.Push(sa);
    EXPECT_TRUE(h2.Undo());
    EXPECT_TRUE(h2.CanRedo());
    h2.ReplaceCurrent(st2);
    EXPECT_FALSE(h2.CanRedo());

    // Step log accumulates and is readable.
    round.ClearSteps();
    EXPECT_EQ(round.StepCount(), 0u);
    AssistantStepRecord s2{};
    s2.tool = mcp::kToolTimelineCut;
    s2.argsSummary = R"({"op":"split"})";
    s2.ok = false;
    s2.code = mcp::kErrRevisionConflict;
    s2.conflicted = true;
    s2.summary = "revision 1 is stale";
    round.AddStep(s2);
    EXPECT_EQ(round.StepCount(), 1u);
    EXPECT_EQ(round.Steps().back().code, std::string(mcp::kErrRevisionConflict));
    EXPECT_TRUE(round.Steps().back().conflicted);
}

// ---------------------------------------------------------------------------
// 4. Bridge: current-user-only pipe, token handshake, round trips, cancel,
//    zero background when unconfigured
// ---------------------------------------------------------------------------
// String SIDs of every ACE in the DACL of an SDDL security descriptor. SDDL
// text abbreviates well-known SIDs ("LA" for S-1-5-32-544, "WD" for Everyone),
// so security assertions compare SIDs, never the SDDL text itself.
std::vector<std::string> AceSidsOfSddl(const std::string& sddl) {
    std::vector<std::string> out;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(Utf8ToWide(sddl).c_str(), SDDL_REVISION_1, &sd, nullptr) || !sd) {
        return out;
    }
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL acl = nullptr;
    if (GetSecurityDescriptorDacl(sd, &present, &acl, &defaulted) && present && acl) {
        for (WORD i = 0; i < acl->AceCount; ++i) {
            void* ace = nullptr;
            if (!GetAce(acl, i, &ace) || !ace) continue;
            const auto* header = static_cast<const ACE_HEADER*>(ace);
            if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
                out.emplace_back("<non-access-allowed-ace>");
                continue;
            }
            PSID aceSid = const_cast<DWORD*>(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart);
            LPWSTR str = nullptr;
            if (ConvertSidToStringSidW(aceSid, &str) && str) {
                out.push_back(WideToUtf8(str));
                LocalFree(str);
            }
        }
    }
    LocalFree(sd);
    return out;
}

void TestBridgeSecurityAndRoundTrip() {
    ++g_cases;
    // Pure policy: bridge only while a project is open AND the assistant is configured.
    EXPECT_FALSE(McpBridgeShouldRun(false, false));
    EXPECT_FALSE(McpBridgeShouldRun(true, false));
    EXPECT_FALSE(McpBridgeShouldRun(false, true));
    EXPECT_TRUE(McpBridgeShouldRun(true, true));

    Result<std::string> sid = CurrentUserSidString();
    EXPECT_TRUE(sid.Ok());
    EXPECT_TRUE(sid.value.rfind("S-1-", 0) == 0);

    // Tokens are 64 hex chars and never repeat; pipe names carry the pid.
    const std::string t1 = McpRandomTokenHex(32);
    const std::string t2 = McpRandomTokenHex(32);
    EXPECT_EQ(t1.size(), 32u * 2u);
    EXPECT_TRUE(t1 != t2);
    EXPECT_TRUE(t1.find_first_not_of("0123456789abcdef") == std::string::npos);
    const std::string pipe = MakeMcpPipeName();
    EXPECT_TRUE(pipe.rfind("\\\\.\\pipe\\mortalsc-mcp-", 0) == 0);
    EXPECT_TRUE(pipe.find(std::to_string(GetCurrentProcessId())) != std::string::npos);

    // Endpoint JSON round trip + validation.
    McpBridgeEndpoint ep{};
    ep.pipeName = pipe;
    ep.token = t1;
    ep.serverPid = GetCurrentProcessId();
    ep.protocol = kMcpBridgeProtocol;
    ep.projectName = "demo";
    Result<McpBridgeEndpoint> parsed = McpBridgeEndpoint::Parse(J(SerializeJson(ep.ToJson(), 0)));
    EXPECT_TRUE(parsed.Ok());
    EXPECT_EQ(parsed.value.pipeName, pipe);
    EXPECT_EQ(parsed.value.token, t1);
    EXPECT_EQ(parsed.value.serverPid, ep.serverPid);
    McpBridgeEndpoint bad = ep;
    bad.token = "short";
    EXPECT_FALSE(McpBridgeEndpoint::Parse(bad.ToJson()).Ok());
    bad = ep;
    bad.serverPid = 0;
    EXPECT_FALSE(McpBridgeEndpoint::Parse(bad.ToJson()).Ok());

    // The endpoint file path honours MORTALSC_MCP_BRIDGE_FILE (set to a temp path in main).
    const std::string bridgeFile = GetMcpBridgeFilePathUtf8();
    EXPECT_TRUE(!bridgeFile.empty());
    EXPECT_TRUE(bridgeFile.find("mortalsc_v015") != std::string::npos);
    // No editor is running: no endpoint file, and reading explains it.
    std::error_code ec;
    std::filesystem::remove(PathFromUtf8(bridgeFile), ec);
    Result<McpBridgeEndpoint> none = ReadMcpBridgeFile();
    EXPECT_FALSE(none.Ok());
    EXPECT_TRUE(none.error.message.rfind(kMcpBridgeErrUnavailable, 0) == 0);

    // Start the server with a handler that dispatches through McpServerHandler
    // (one handler instance per bridge, like the editor) on a worker thread.
    McpToolRegistry registry = McpToolRegistry::Builtin();
    EditTimeline live = MakePaperTimeline(6.0);
    std::atomic<int> toolCalls{0};
    auto serverHandler = std::make_shared<McpServerHandler>(
        [registry]() { return registry.Definitions(); },
        [registry, live, &toolCalls](const std::string& name, const JsonValue& args, const std::shared_ptr<std::atomic<bool>>& cf) {
            ++toolCalls;
            McpToolContext ctx;
            ctx.timeline = live;
            ctx.revision = 11;
            ctx.cancelFlag = cf.get();
            return ExecuteMcpToolCall(registry, name, args, ctx,
                [](EditTimeline, const std::string&) { return Result<EditTimeline>::Failure(ErrorCode::InvalidState, "REVISION_CONFLICT: test"); });
        });
    McpBridgeServer server;
    auto handler = [serverHandler](const JsonValue& msg, const std::shared_ptr<std::atomic<bool>>& cancel, const McpBridgeServer::Reply& reply) {
        // Tools run on a worker thread in the editor; emulate that here.
        std::thread([serverHandler, msg, cancel, reply]() mutable {
            McpServerHandler::Outcome o = serverHandler->HandleMessage(msg, cancel);
            if (o.kind == McpServerHandler::Outcome::Kind::Response) reply(McpSerializeRpcMessage(o.response));
            else reply("");
        }).detach();
    };
    ErrorInfo started = server.Start(handler, "demo");
    EXPECT_TRUE(started.Ok());
    EXPECT_TRUE(server.Running());
    if (!started.Ok()) std::cerr << "bridge start failed: " << started.message << "\n";
    EXPECT_EQ(server.Endpoint().token.size(), 32u * 2u);

    // Endpoint file written and parseable.
    Result<McpBridgeEndpoint> advertised = ReadMcpBridgeFile();
    EXPECT_TRUE(advertised.Ok());
    EXPECT_EQ(advertised.value.pipeName, server.Endpoint().pipeName);
    EXPECT_EQ(advertised.value.token, server.Endpoint().token);
    EXPECT_EQ(advertised.value.projectName, std::string("demo"));

    // Pipe DACL: protected, exactly ONE ACE, the current user's SID.
    Result<std::string> dacl = server.DescribeDacl();
    EXPECT_TRUE(dacl.Ok());
    if (!dacl.Ok()) std::cerr << "  dacl: " << dacl.error.message << "\n";
    else std::cerr << "  dacl: " << dacl.value << "\n";
    if (dacl.Ok()) {
        EXPECT_TRUE(dacl.value.rfind("D:P", 0) == 0);
        EXPECT_EQ(std::count(dacl.value.begin(), dacl.value.end(), '('), 1);
        EXPECT_EQ(std::count(dacl.value.begin(), dacl.value.end(), ')'), 1);
        // The single ACE must be the current user's SID (compared as SIDs: some CI images
        // run under a token whose user SID is well-known and SDDL prints it abbreviated).
        const std::vector<std::string> aceSids = AceSidsOfSddl(dacl.value);
        EXPECT_EQ(aceSids.size(), 1u);
        if (aceSids.size() == 1) {
            EXPECT_EQ(aceSids[0], sid.value);
            EXPECT_TRUE(aceSids[0] != std::string("S-1-1-0"));  // Everyone / World
            EXPECT_TRUE(aceSids[0] != std::string("S-1-5-4"));  // INTERACTIVE
            EXPECT_TRUE(aceSids[0] != std::string("S-1-5-11")); // Authenticated Users
        }
    }

    // Bad token -> rejected with MCP_AUTH_FAILED, counted.
    {
        McpBridgeEndpoint wrong = advertised.value;
        wrong.token = McpRandomTokenHex(32);
        McpBridgeClient client;
        Result<bool> c = client.Connect(wrong, 3000);
        EXPECT_FALSE(c.Ok());
        EXPECT_TRUE(c.error.message.rfind(kMcpBridgeErrAuth, 0) == 0);
        EXPECT_FALSE(client.Connected());
    }
    // Wrong protocol version -> rejected.
    {
        McpBridgeEndpoint wrong = advertised.value;
        wrong.protocol = 99;
        McpBridgeClient client;
        EXPECT_FALSE(client.Connect(wrong, 3000).Ok());
    }
    // Give the server thread a moment to close the rejected connections.
    for (int i = 0; i < 50 && server.RejectedConnections() < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(server.RejectedConnections(), 2u);
    EXPECT_EQ(server.ConnectionsServed(), 0u);

    // Good token: initialize + tools/list + a tool call round trip over the pipe.
    McpBridgeClient client;
    Result<bool> ok = client.Connect(advertised.value, 3000);
    EXPECT_TRUE(ok.Ok());
    EXPECT_TRUE(client.Connected());
    for (int i = 0; i < 50 && server.ConnectionsServed() < 1; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(server.ConnectionsServed(), 1u);
    Result<std::string> initRes = client.Call(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})", 5000);
    EXPECT_TRUE(initRes.Ok());
    JsonValue initMsg;
    EXPECT_TRUE(ParseJson(initRes.value, initMsg));
    EXPECT_EQ(initMsg.Find("result")->GetString("protocolVersion"), std::string(kMcpProtocolVersion));
    Result<std::string> listRes = client.Call(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})", 5000);
    EXPECT_TRUE(listRes.Ok());
    if (!listRes.Ok()) std::cerr << "  tools/list: " << listRes.error.message << "\n";
    JsonValue listMsg;
    EXPECT_TRUE(listRes.Ok() && ParseJson(listRes.value, listMsg));
    const JsonValue* listResult = listMsg.Find("result");
    const JsonValue* listTools = listResult ? listResult->Find("tools") : nullptr;
    EXPECT_TRUE(listTools != nullptr);
    if (listTools) EXPECT_EQ(listTools->arrayVal.size(), 14u);
    Result<std::string> callRes = client.Call(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"timeline_cut","arguments":{"revision":11,"op":"add_marker","atSec":1.0,"label":"x"}}})", 5000);
    EXPECT_TRUE(callRes.Ok());
    if (!callRes.Ok()) std::cerr << "  tools/call: " << callRes.error.message << "\n";
    JsonValue callMsg;
    EXPECT_TRUE(callRes.Ok() && ParseJson(callRes.value, callMsg));
    EXPECT_EQ(callMsg.GetInt("id", 0), 3);
    const JsonValue* cr = callMsg.Find("result");
    const JsonValue* crError = cr ? cr->Find("structuredContent") ? cr->Find("structuredContent")->Find("error") : nullptr : nullptr;
    EXPECT_TRUE(cr != nullptr && crError != nullptr);
    if (cr) EXPECT_TRUE(cr->GetBool("isError", false));
    if (crError) EXPECT_EQ(crError->GetString("code"), std::string(mcp::kErrRevisionConflict));
    EXPECT_EQ(toolCalls.load(), 1);
    // Unknown tool is answered by the editor-side handler with -32602.
    Result<std::string> unk = client.Call(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"nope"}})", 5000);
    EXPECT_TRUE(unk.Ok());
    JsonValue unkMsg;
    EXPECT_TRUE(unk.Ok() && ParseJson(unk.value, unkMsg));
    const JsonValue* unkError = unkMsg.Find("error");
    EXPECT_TRUE(unkError != nullptr);
    if (unkError) EXPECT_EQ(unkError->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::InvalidParams));

    // A second client while the first is connected: the pipe allows one instance;
    // the second connection attempt must fail cleanly (no crash, no token leak).
    {
        McpBridgeClient second;
        Result<bool> c2 = second.Connect(advertised.value, 300);
        EXPECT_FALSE(c2.Ok());
    }

    // Stop removes the endpoint file; the pipe name is no longer advertised.
    server.Stop();
    EXPECT_FALSE(server.Running());
    EXPECT_FALSE(ReadMcpBridgeFile().Ok());
    EXPECT_FALSE(server.Running());
    server.Stop(); // idempotent

    // notifications/cancelled reaches an in-flight tool: handler blocks until cancelled.
    {
        McpBridgeServer slow;
        std::atomic<bool> sawCancel{false};
        std::atomic<bool> finished{false};
        auto slowHandler = [&](const JsonValue& msg, const std::shared_ptr<std::atomic<bool>>& cancel, const McpBridgeServer::Reply& reply) {
            std::thread([msg, cancel, reply, &sawCancel, &finished]() {
                const std::string method = msg.GetString("method");
                if (method == "tools/call") {
                    for (int i = 0; i < 500 && !cancel->load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    sawCancel.store(cancel->load());
                    JsonValue res = JsonValue::MakeObject();
                    res["content"] = JsonValue::MakeArray();
                    JsonValue item = JsonValue::MakeObject();
                    item["type"] = JsonValue::MakeString("text");
                    item["text"] = JsonValue::MakeString(cancel->load() ? "CANCELLED" : "DONE");
                    res["content"].Push(std::move(item));
                    JsonValue out = JsonValue::MakeObject();
                    out["jsonrpc"] = JsonValue::MakeString("2.0");
                    out["id"] = msg.Find("id") ? *msg.Find("id") : JsonValue::MakeNull();
                    out["result"] = std::move(res);
                    reply(McpSerializeRpcMessage(out));
                } else {
                    JsonValue out = JsonValue::MakeObject();
                    out["jsonrpc"] = JsonValue::MakeString("2.0");
                    out["id"] = msg.Find("id") ? *msg.Find("id") : JsonValue::MakeNull();
                    out["result"] = JsonValue::MakeObject();
                    reply(McpSerializeRpcMessage(out));
                }
                finished.store(true);
            }).detach();
        };
        ErrorInfo s2 = slow.Start(slowHandler);
        EXPECT_TRUE(s2.Ok());
        Result<McpBridgeEndpoint> ep2 = ReadMcpBridgeFile();
        EXPECT_TRUE(ep2.Ok());
        McpBridgeClient c2;
        EXPECT_TRUE(c2.Connect(ep2.value, 3000).Ok());
        std::thread canceller([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            c2.SendCancel(JsonValue::MakeNumber(77));
        });
        const auto t0 = std::chrono::steady_clock::now();
        Result<std::string> r = c2.Call(R"({"jsonrpc":"2.0","id":77,"method":"tools/call","params":{"name":"get_project_summary","arguments":{}}})", 8000);
        canceller.join();
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        EXPECT_TRUE(r.Ok());
        EXPECT_TRUE(sawCancel.load());
        EXPECT_TRUE(elapsed < std::chrono::seconds(5));
        EXPECT_TRUE(r.value.find("CANCELLED") != std::string::npos);
        for (int i = 0; i < 50 && !finished.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        // Timeout path: no reply within the budget -> MCP_TIMEOUT; the connection stays up for cancel + close.
        Result<std::string> timeout = c2.Call(R"({"jsonrpc":"2.0","id":78,"method":"tools/call","params":{"name":"get_project_summary","arguments":{}}})", 300);
        EXPECT_FALSE(timeout.Ok());
        EXPECT_TRUE(timeout.error.message.rfind(kMcpBridgeErrTimeout, 0) == 0);
        c2.SendCancel(JsonValue::MakeNumber(78));
        c2.Close();
        EXPECT_FALSE(c2.Connected());
        Result<std::string> afterClose = c2.Call("{}", 100);
        EXPECT_FALSE(afterClose.Ok());
        EXPECT_TRUE(afterClose.error.message.rfind(kMcpBridgeErrClosed, 0) == 0);
        slow.Stop();
    }
    // Zero background when unconfigured: policy says no server; nothing is advertised.
    EXPECT_FALSE(McpBridgeShouldRun(true, false));
    EXPECT_FALSE(ReadMcpBridgeFile().Ok());
}

// ---------------------------------------------------------------------------
// 5. Tool validation / out-of-range: structured errors, nothing staged
// ---------------------------------------------------------------------------
void TestToolValidationAndRange() {
    ++g_cases;
    McpToolRegistry registry = McpToolRegistry::Builtin();
    EditTimeline paper = MakePaperTimeline(6.0);
    int applies = 0;
    McpApplyFn countingApply = [&](EditTimeline next, const std::string&) {
        ++applies;
        return Result<EditTimeline>::Success(std::move(next));
    };
    auto run = [&](const char* tool, const JsonValue& args) {
        McpToolContext ctx = PaperContext(paper, 7);
        McpToolResult r = ExecuteMcpToolCall(registry, tool, args, ctx, countingApply);
        EXPECT_FALSE(ctx.hasStaged == true && !r.ok); // a failed call never leaves a staged write
        return r;
    };
    struct Case { const char* tool; const char* args; const char* code; };
    const Case cases[] = {
        {mcp::kToolTimelineCut, R"({"revision":7,"op":"split","clipId":"clip-1","atSec":61.0})", mcp::kErrInvalidParams},
        {mcp::kToolTimelineCut, R"({"revision":7,"op":"split","clipId":"nope","atSec":3.0})", mcp::kErrNotFound},
        {mcp::kToolTimelineCut, R"({"revision":7,"op":"split","clipId":"clip-1"})", mcp::kErrInvalidParams},
        {mcp::kToolTimelineCut, R"({"revision":7,"op":"delete_range","startSec":4.0,"endSec":2.0})", mcp::kErrOutOfRange},
        {mcp::kToolTimelineCut, R"({"revision":7,"op":"set_speed","clipId":"clip-1","speed":0.5})", mcp::kErrInvalidParams},
        {mcp::kToolTimelineCut, R"({"revision":7,"op":"bogus"})", mcp::kErrInvalidParams},
        {mcp::kToolTimelineCut, R"({"revision":7,"op":"insert_black","atSec":1.0,"durationSec":-1})", mcp::kErrInvalidParams},
        {mcp::kToolTimelineCut, R"({"revision":7,"op":"trim","clipId":"clip-1","atSec":3.0,"side":"middle"})", mcp::kErrInvalidParams},
        {mcp::kToolGetMainTrack, R"({"atSec":99.0})", mcp::kErrOutOfRange},
        {mcp::kToolImportMedia, R"({"revision":7,"path":"Z:\\no\\such\\file.mp4"})", mcp::kErrUnsupported},
        {mcp::kToolSubtitleWrite, R"({"revision":7,"op":"add","cue":{"startSec":2.0,"endSec":1.0,"primary":"x"}})", mcp::kErrOutOfRange},
        {mcp::kToolSubtitleWrite, R"({"revision":7,"op":"add","cue":{"startSec":1.0,"endSec":60.0,"primary":"x"}})", mcp::kErrOutOfRange},
        {mcp::kToolSubtitleWrite, R"({"revision":7,"op":"add","cue":{"startSec":1.0,"endSec":2.0}})", mcp::kErrInvalidParams},
        {mcp::kToolSubtitleWrite, R"({"revision":7,"op":"update","cueId":"nope","cue":{"primary":"x"}})", mcp::kErrNotFound},
        {mcp::kToolSubtitleWrite, R"({"revision":7,"op":"remove"})", mcp::kErrInvalidParams},
        {mcp::kToolSubtitleAlign, R"({"revision":7,"op":"import_srt","path":"Z:\\no\\such.srt"})", mcp::kErrNotFound},
        {mcp::kToolSubtitleAlign, R"({"revision":7,"op":"export_srt"})", mcp::kErrInvalidParams},
        {mcp::kToolSubtitleAlign, R"({"revision":7,"op":"evenly_space"})", mcp::kErrOutOfRange},
        {mcp::kToolSubtitleAlign, R"({"revision":7,"op":"snap_all"})", mcp::kErrNotConfigured},
        {mcp::kToolSubtitleAlign, R"({"revision":7,"op":"weird"})", mcp::kErrInvalidParams},
        {mcp::kToolEditMotion, R"({"revision":7,"op":"add_zoom","atSec":1.0,"durationSec":1.0,"zoom":10.0})", mcp::kErrInvalidParams},
        {mcp::kToolEditMotion, R"({"revision":7,"op":"add_zoom","atSec":1.0,"durationSec":1.0,"focusX":1.5})", mcp::kErrInvalidParams},
        {mcp::kToolEditMotion, R"({"revision":7,"op":"add_zoom","atSec":1.0,"durationSec":1.0,"easing":"bounce"})", mcp::kErrInvalidParams},
        {mcp::kToolEditMotion, R"({"revision":7,"op":"update_zoom","clipId":"zoom-x"})", mcp::kErrNotFound},
        {mcp::kToolEditMotion, R"({"revision":7,"op":"auto_zoom"})", mcp::kErrUnsupported},
        {mcp::kToolEditPrivacy, R"({"revision":7,"op":"add_blur","atSec":1.0,"durationSec":1.0,"x":0.9,"y":0.0,"w":0.2,"h":0.2})", mcp::kErrOutOfRange},
        {mcp::kToolEditPrivacy, R"({"revision":7,"op":"add_blur","atSec":1.0,"durationSec":1.0,"x":0.0,"y":0.0,"w":0.0,"h":0.2})", mcp::kErrInvalidParams},
        {mcp::kToolEditPrivacy, R"({"revision":7,"op":"add_blur","atSec":5.0,"durationSec":2.0,"x":0.0,"y":0.0,"w":0.2,"h":0.2})", mcp::kErrOutOfRange},
        {mcp::kToolEditPrivacy, R"({"revision":7,"op":"add_blur","atSec":1.0,"durationSec":1.0,"x":0.0,"y":0.0,"w":0.2,"h":0.2,"track":7})", mcp::kErrInvalidParams},
        {mcp::kToolEditPrivacy, R"({"revision":7,"op":"remove_blur"})", mcp::kErrInvalidParams},
        {mcp::kToolEditPrivacy, R"({"revision":7,"op":"add_sticker","atSec":1.0,"durationSec":1.0,"x":0.0,"y":0.0,"w":0.2,"h":0.2,"imagePath":"Z:\\no\\sticker.png"})", mcp::kErrUnsupported}, // no package open in this context
        {mcp::kToolSynthSfx, R"({"revision":7,"kind":"click","atSec":1.0,"variant":3})", mcp::kErrOutOfRange},
        {mcp::kToolSynthSfx, R"({"revision":7,"kind":"whoosh","atSec":1.0,"variant":2})", mcp::kErrOutOfRange},
        {mcp::kToolSynthSfx, R"({"revision":7,"kind":"click","atSec":1.0,"pitch":9.0})", mcp::kErrInvalidParams},
        {mcp::kToolSynthSfx, R"({"revision":7,"kind":"click","atSec":60.0})", mcp::kErrInvalidParams},
        {mcp::kToolSynthSfx, R"({"revision":7,"kind":"laser","atSec":1.0})", mcp::kErrInvalidParams},
        {mcp::kToolCanvasSnapshot, R"({"atSec":1.0,"maxWidth":32})", mcp::kErrInvalidParams},
        {mcp::kToolCanvasSnapshot, R"({"atSec":1.0})", mcp::kErrUnsupported},
        {mcp::kToolCanvasSnapshot, R"({"atSec":1.0,"maxWidth":"wide"})", mcp::kErrInvalidParams},
        // edit_html_motion: every argument rule is checked before anything is touched (no package open here).
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add"})", mcp::kErrInvalidParams},                                       // unknown op
        {mcp::kToolEditHtmlMotion, R"({})", mcp::kErrInvalidParams},                                                            // revision required
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list"})", mcp::kErrInvalidParams},      // atSec required
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","atSec":1.0})", mcp::kErrInvalidParams},                  // template required
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"marquee","atSec":1.0})", mcp::kErrInvalidParams}, // unknown template
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"clipId":"hclip-1"})", mcp::kErrInvalidParams}, // add takes no clipId
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_transition","template":"chapter-opener","atSec":1.0})", mcp::kErrInvalidParams}, // durationSec required
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":61.0})", mcp::kErrInvalidParams}, // beyond the 6 s paper timeline
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"track":2})", mcp::kErrInvalidParams}, // lanes are 0..1
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"durationSec":0.0})", mcp::kErrInvalidParams},
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"opacity":1.5})", mcp::kErrInvalidParams},
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"fadeInSec":6.0})", mcp::kErrInvalidParams},
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"audioGain":3.0})", mcp::kErrInvalidParams},
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"params":"title"})", mcp::kErrInvalidParams},       // object required
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"params":{"bogus":"x"}})", mcp::kErrInvalidParams}, // undeclared parameter
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"params":{"title":7}})", mcp::kErrInvalidParams},  // string required
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"params":{"items":"a\nb\nc\nd\ne"}})", mcp::kErrInvalidParams}, // 4 lines max
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"params":{"accent":"red"}})", mcp::kErrInvalidParams}, // #RRGGBB only
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"elements":"title"})", mcp::kErrInvalidParams},       // array required
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"elements":[{"hidden":true}]})", mcp::kErrInvalidParams}, // elementId required
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"elements":[{"elementId":"nope","hidden":true}]})", mcp::kErrInvalidParams}, // undeclared element
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"elements":[{"elementId":"title","color":"#FF0000"},{"elementId":"title","hidden":true}]})", mcp::kErrInvalidParams}, // duplicate
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"elements":[{"elementId":"card","color":"#FF0000"}]})", mcp::kErrInvalidParams}, // colour: text only
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"elements":[{"elementId":"title","color":"red"}]})", mcp::kErrInvalidParams},   // #RRGGBB only
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"elements":[{"elementId":"title","fontWeight":50}]})", mcp::kErrInvalidParams}, // 100..900 or 0
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"elements":[{"elementId":"title","scale":9.0}]})", mcp::kErrInvalidParams},
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"elements":[{"elementId":"title","imagePath":"Z:\\no\\img.png"}]})", mcp::kErrInvalidParams}, // no image slot in this template
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"ending-follow","atSec":1.0,"elements":[{"elementId":"avatar","imagePath":"Z:\\no\\img.png"}]})", mcp::kErrUnsupported}, // no package open
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"chapter-opener","atSec":1.0,"durationSec":31.0})", mcp::kErrOutOfRange},   // template cap 30 s
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_transition","template":"chapter-opener","atSec":1.0,"durationSec":31.0})", mcp::kErrOutOfRange},
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":5.0})", mcp::kErrOutOfRange},                          // 5 s + 6 s default > 6 s
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"slotRect":{"left":0.9,"top":0.0,"width":0.2,"height":0.2}})", mcp::kErrOutOfRange}, // leaves [0, 1]
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"slotRect":{"left":0.0,"top":0.0,"width":0.0,"height":0.2}})", mcp::kErrOutOfRange}, // empty rect
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_overlay","template":"bullet-list","atSec":1.0,"slotRect":[0,0,1,1]})", mcp::kErrInvalidParams},
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_transition","template":"chapter-opener","atSec":1.0,"durationSec":1.0,"track":1})", mcp::kErrInvalidParams},   // transitions have no lane
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add_transition","template":"chapter-opener","atSec":1.0,"durationSec":1.0,"opacity":0.5})", mcp::kErrInvalidParams}, // overlay-only
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"update"})", mcp::kErrInvalidParams},                                                   // clipId required
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"update","clipId":"hclip-1"})", mcp::kErrInvalidParams},                                // at least one property
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"update","clipId":"hclip-1","template":"bullet-list","opacity":0.5})", mcp::kErrInvalidParams}, // update takes no template
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"update","clipId":"hclip-1","opacity":0.5})", mcp::kErrNotFound},
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"remove"})", mcp::kErrInvalidParams},                                                   // clipId required
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"remove","clipId":"hclip-1","opacity":0.5})", mcp::kErrInvalidParams},                 // remove takes no property
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"remove","clipId":"hclip-1"})", mcp::kErrNotFound},
    };
    for (const Case& c : cases) {
        McpToolResult r = run(c.tool, J(c.args));
        if (r.ok || r.errorCode != c.code) {
            std::cerr << "  case " << c.tool << " " << c.args << " -> " << r.errorCode << " (" << r.errorMessage << ")\n";
        }
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.errorCode, std::string(c.code));
        EXPECT_FALSE(r.errorMessage.empty());
        EXPECT_TRUE(r.structured.Find("error") != nullptr);
        EXPECT_EQ(r.structured.Find("error")->GetString("code"), std::string(c.code));
    }
    // Nothing was persisted by any failing call.
    EXPECT_EQ(applies, 0);

    // With a package open, a sticker whose image is missing is NOT_FOUND.
    {
        McpToolContext ctx = PaperContext(paper, 7);
        ctx.packageDirUtf8 = PathToUtf8(std::filesystem::temp_directory_path());
        McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolEditPrivacy,
            J(R"({"revision":7,"op":"add_sticker","atSec":1.0,"durationSec":1.0,"x":0.0,"y":0.0,"w":0.2,"h":0.2,"imagePath":"Z:\\no\\sticker.png"})"), ctx, countingApply);
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.errorCode, std::string(mcp::kErrNotFound));
        EXPECT_EQ(applies, 0);
    }
    // Same for an HTML motion image-slot replacement whose file is missing.
    {
        McpToolContext ctx = PaperContext(paper, 7);
        ctx.packageDirUtf8 = PathToUtf8(std::filesystem::temp_directory_path());
        McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion,
            J(R"({"revision":7,"op":"add_overlay","template":"ending-follow","atSec":1.0,"elements":[{"elementId":"avatar","imagePath":"Z:\\no\\avatar.png"}]})"), ctx, countingApply);
        EXPECT_FALSE(r.ok);
        if (r.errorCode != std::string(mcp::kErrNotFound)) std::cerr << "  missing image: " << r.errorCode << " " << r.errorMessage << "\n";
        EXPECT_EQ(r.errorCode, std::string(mcp::kErrNotFound));
        EXPECT_FALSE(ctx.hasStaged);
        EXPECT_EQ(applies, 0);
    }

    // Revision mismatch dominates every other validation (checked first).
    {
        McpToolContext ctx = PaperContext(paper, 7);
        McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolTimelineCut, J(R"({"revision":6,"op":"bogus"})"), ctx, countingApply);
        EXPECT_EQ(r.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_EQ(applies, 0);
    }
    // Unknown tool name via the registry.
    {
        McpToolContext ctx = PaperContext(paper, 7);
        EXPECT_EQ(registry.Call("nope", J("{}"), ctx).errorCode, std::string(mcp::kErrInvalidParams));
        EXPECT_FALSE(registry.Has("nope"));
        EXPECT_TRUE(registry.Has(mcp::kToolGetProjectSummary));
    }

    // Successful write stages exactly one NEW snapshot: input stays untouched (purity).
    {
        McpToolContext ctx = PaperContext(paper, 7);
        McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolTimelineCut, J(R"({"revision":7,"op":"split","clipId":"clip-1","atSec":3.0})"), ctx, countingApply);
        EXPECT_TRUE(r.ok);
        EXPECT_TRUE(r.structured.GetBool("persisted", false));
        EXPECT_EQ(ctx.timeline.clips.size(), 2u); // ctx adopts the committed state
        EXPECT_EQ(paper.clips.size(), 1u);        // the caller's timeline is unchanged
        EXPECT_EQ(applies, 1);
        EXPECT_EQ(r.structured.Find("affectedClipIds")->arrayVal.size(), 0u);
        EXPECT_TRUE(r.structured.GetNumber("durationSec") > 0.0);
        // Deadline already passed -> TIMEOUT before anything runs.
        McpToolContext late = PaperContext(paper, 7);
        late.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        McpToolResult t = ExecuteMcpToolCall(registry, mcp::kToolGetProjectSummary, J("{}"), late, countingApply);
        EXPECT_FALSE(t.ok);
        EXPECT_EQ(t.errorCode, std::string(mcp::kErrTimeout));
        // Cancelled flag is honoured by the tools that do long work.
        McpToolContext cancelledCtx = PaperContext(paper, 7);
        std::atomic<bool> flag{true};
        cancelledCtx.cancelFlag = &flag;
        McpToolResult cn = ExecuteMcpToolCall(registry, mcp::kToolAnalyzeSpeech, J(R"({"transcribe":false})"), cancelledCtx, countingApply);
        EXPECT_TRUE(cn.ok); // explainable: pauses unavailable + transcription skipped, no crash
        EXPECT_EQ(cn.structured.GetString("status"), std::string("pauses_unavailable"));
        EXPECT_TRUE(cn.structured.Find("transcription") != nullptr);
        EXPECT_EQ(cn.structured.Find("transcription")->GetString("status"), std::string("skipped"));
    }

    // analyze_speech explains an unconfigured transcription instead of failing.
    {
        McpToolContext ctx = PaperContext(paper, 7);
        ctx.speechConfigured = false;
        ctx.speechStatusHint = "configure speech recognition first";
        McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolAnalyzeSpeech, J(R"({})"), ctx, countingApply);
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(r.structured.GetString("status"), std::string("pauses_unavailable"));
        EXPECT_TRUE(r.structured.Find("transcription") != nullptr);
        EXPECT_EQ(r.structured.Find("transcription")->GetString("status"), std::string("not_configured"));
        EXPECT_EQ(r.structured.Find("transcription")->GetString("hint"), std::string("configure speech recognition first"));
        EXPECT_EQ(applies, 1);
    }

    // Subtitle write + read round trip on the paper timeline (pure, with apply).
    {
        McpToolContext ctx = PaperContext(paper, 7);
        McpToolResult add = ExecuteMcpToolCall(registry, mcp::kToolSubtitleWrite, J(R"({"revision":7,"op":"add","cue":{"startSec":1.0,"endSec":2.0,"primary":"你好","secondary":"hello"}})"), ctx, countingApply);
        EXPECT_TRUE(add.ok);
        EXPECT_EQ(add.structured.GetInt("cueCount", 0), 1);
        EXPECT_EQ(ctx.timeline.subtitles.cues.size(), 1u);
        const std::string cueId = ctx.timeline.subtitles.cues[0].id;
        McpToolResult read = registry.Call(mcp::kToolSubtitleRead, J("{}"), ctx);
        EXPECT_TRUE(read.ok);
        EXPECT_EQ(read.structured.GetInt("cueCount", 0), 1);
        EXPECT_EQ(read.structured.Find("cues")->arrayVal[0].GetString("primary"), std::string("你好"));
        // Update with a partial cue object, then remove.
        JsonValue upd = J(R"({"revision":7,"op":"update","cue":{"primary":"您好"}})");
        upd["cueId"] = JsonValue::MakeString(cueId);
        McpToolResult up = ExecuteMcpToolCall(registry, mcp::kToolSubtitleWrite, upd, ctx, countingApply);
        EXPECT_TRUE(up.ok);
        EXPECT_EQ(ctx.timeline.subtitles.cues[0].primaryText, std::string("您好"));
        EXPECT_EQ(ctx.timeline.subtitles.cues[0].secondaryText, std::string("hello"));
        EXPECT_EQ(up.structured.Find("affectedCueIds")->arrayVal[0].stringVal, cueId);
        EXPECT_EQ(applies, 3);
        // Invalid partial update (end before start) is rejected before apply.
        JsonValue badUpd = J(R"({"revision":7,"op":"update","cue":{"endSec":0.5}})");
        badUpd["cueId"] = JsonValue::MakeString(cueId);
        McpToolResult badRes = ExecuteMcpToolCall(registry, mcp::kToolSubtitleWrite, badUpd, ctx, countingApply);
        EXPECT_FALSE(badRes.ok);
        EXPECT_EQ(badRes.errorCode, std::string(mcp::kErrOutOfRange));
        EXPECT_EQ(applies, 3);
    }

    // Motion / privacy happy paths stage valid snapshots.
    {
        McpToolContext ctx = PaperContext(paper, 7);
        McpToolResult zoom = ExecuteMcpToolCall(registry, mcp::kToolEditMotion, J(R"({"revision":7,"op":"add_zoom","atSec":1.0,"durationSec":1.0,"zoom":2.0,"focusX":0.3,"focusY":0.6,"easing":"cubic","holdMode":"slow_push","pushZoom":1.2})"), ctx, countingApply);
        EXPECT_TRUE(zoom.ok);
        EXPECT_EQ(ctx.timeline.motion.zooms.size(), 1u);
        EXPECT_FALSE(ctx.timeline.motion.zooms[0].automatic);
        EXPECT_EQ(ctx.timeline.motion.zooms[0].easing, MotionEasing::Cubic);
        const std::string zoomId = ctx.timeline.motion.zooms[0].id;
        JsonValue upd = J(R"({"revision":7,"op":"update_zoom","zoom":3.0})");
        upd["clipId"] = JsonValue::MakeString(zoomId);
        McpToolResult up2 = ExecuteMcpToolCall(registry, mcp::kToolEditMotion, upd, ctx, countingApply);
        EXPECT_TRUE(up2.ok);
        EXPECT_NEAR(ctx.timeline.motion.zooms[0].zoom, 3.0, 1e-9);
        JsonValue rm = J(R"({"revision":7,"op":"remove"})");
        rm["clipId"] = JsonValue::MakeString(zoomId);
        McpToolResult rmRes = ExecuteMcpToolCall(registry, mcp::kToolEditMotion, rm, ctx, countingApply);
        EXPECT_TRUE(rmRes.ok);
        EXPECT_EQ(ctx.timeline.motion.zooms.size(), 0u);
        McpToolResult blur = ExecuteMcpToolCall(registry, mcp::kToolEditPrivacy, J(R"({"revision":7,"op":"add_blur","atSec":1.0,"durationSec":1.0,"x":0.1,"y":0.1,"w":0.3,"h":0.2,"strength":0.8,"cornerRadius":0.5})"), ctx, countingApply);
        EXPECT_TRUE(blur.ok);
        EXPECT_EQ(ctx.timeline.visual.blurRegions.size(), 1u);
        EXPECT_NEAR(ctx.timeline.visual.blurRegions[0].blurStrength, 0.8, 1e-9);
        McpToolResult spot = ExecuteMcpToolCall(registry, mcp::kToolEditPrivacy, J(R"({"revision":7,"op":"add_spotlight","atSec":0.0,"durationSec":6.0,"x":0.0,"y":0.0,"w":1.0,"h":1.0,"dimming":0.3})"), ctx, countingApply);
        EXPECT_TRUE(spot.ok);
        EXPECT_EQ(ctx.timeline.visual.spotlights.size(), 1u);
        McpToolResult threeD = ExecuteMcpToolCall(registry, mcp::kToolEditMotion, J(R"({"revision":7,"op":"add_3d","atSec":2.0,"durationSec":1.0,"yaw":20.0,"pitch":-10.0,"perspective":0.7})"), ctx, countingApply);
        EXPECT_TRUE(threeD.ok);
        EXPECT_EQ(ctx.timeline.motion.clips3d.size(), 1u);
        EXPECT_NEAR(ctx.timeline.motion.clips3d[0].keyframes[1].values.yawDeg, 20.0, 1e-9);
        // get_project_summary reflects the counts.
        McpToolResult sum = registry.Call(mcp::kToolGetProjectSummary, J(R"({"includeSources":false})"), ctx);
        EXPECT_EQ(sum.structured.Find("visual")->GetInt("blurRegions", 0), 1);
        EXPECT_EQ(sum.structured.Find("motion")->GetInt("clips3d", 0), 1);
        EXPECT_TRUE(sum.structured.Find("sources") == nullptr);
        EXPECT_EQ(sum.structured.GetInt("clipCount", 0), 1);
    }

    // Argument summary helper used by the editor's step log.
    {
        JsonValue args = J(R"({"op":"split","clipId":"clip-1","atSec":3.0})");
        std::string summary = McpSummarizeArguments(args);
        EXPECT_TRUE(summary.find("\"op\"") != std::string::npos);
        EXPECT_TRUE(McpSummarizeArguments(JsonValue::MakeObject()) == "{}");
        std::string shortSummary = McpSummarizeArguments(args, 20);
        EXPECT_TRUE(shortSummary.size() <= 20u);
        EXPECT_TRUE(shortSummary.rfind("...") == shortSummary.size() - 3);
        EXPECT_EQ(FormatSecondsMcp(3 * kSec), std::string("3.000"));
        EXPECT_EQ(FormatSecondsMcp(1500 * kMs), std::string("1.500"));
    }

    // Hosts annotate a persisted write with the new optimistic-lock token so
    // an agent never needs a second read between two writes (v0.15 rounds).
    {
        McpToolResult ok = McpToolResult::Ok("split ok", JsonValue::MakeObject());
        ok.structured["persisted"] = JsonValue::MakeBool(true);
        McpAnnotateCommittedRevision(ok, 42);
        EXPECT_TRUE(ok.ok);
        EXPECT_EQ(ok.structured.GetInt("revision", 0), 42);
        EXPECT_TRUE(ok.text.rfind(" -> revision 42") == ok.text.size() - 15);
        EXPECT_TRUE(ok.text == "split ok -> revision 42");
        McpToolResult failed = McpToolResult::Fail(mcp::kErrRevisionConflict, "stale");
        McpAnnotateCommittedRevision(failed, 7);
        EXPECT_TRUE(failed.text == std::string(mcp::kErrRevisionConflict) + ": stale");
        EXPECT_TRUE(failed.structured.Find("revision") == nullptr);
        // The step record carries the inspection range for the host's pointer.
        AssistantStepRecord step{};
        EXPECT_TRUE(step.inspectStart100ns < 0 && step.inspectEnd100ns < 0);
        step.inspectStart100ns = 100;
        step.inspectEnd100ns = 200;
        EXPECT_EQ(step.inspectEnd100ns - step.inspectStart100ns, 100);
    }
}

// ---------------------------------------------------------------------------
// 6. canvas_snapshot: real preview pipeline -> PNG (downscaled)
// ---------------------------------------------------------------------------
void TestCanvasSnapshotPng() {
    ++g_cases;
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "mortalsc_v015_snapshot_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path pkg = root / "demo.mortalsc";
    std::filesystem::create_directories(pkg / "tracks", ec);
    mortalsc_test::SynthMp4Spec spec{};
    spec.width = 320;
    spec.height = 180;
    spec.fps = 30;
    spec.frameCount = 90;
    spec.lumaCoded = false;
    spec.flatLuma = 200;
    std::string synthErr;
    EXPECT_TRUE(mortalsc_test::CreateSynthMp4(pkg / "tracks" / "screen.mp4", spec, &synthErr));
    ProjectManifest m{};
    m.schemaVersion = 1;
    m.name = "v015_snapshot";
    m.width = 320;
    m.height = 180;
    m.fps = 30;
    m.durationSec = 3.0;
    m.videoCodec = "h264";
    ProjectTrack st{};
    st.id = "screen";
    st.type = ProjectTrackType::Screen;
    st.path = "tracks/screen.mp4";
    st.width = 320;
    st.height = 180;
    st.fps = 30.0;
    st.enabled = true;
    m.tracks.push_back(st);
    EXPECT_TRUE(SaveProjectManifest(PathToUtf8(pkg), m, true).Ok());
    Result<EditTimeline> loaded = LoadEditTimeline(PathToUtf8(pkg));
    EXPECT_TRUE(loaded.Ok());

    McpToolRegistry registry = McpToolRegistry::Builtin();
    const std::string profile = PathToUtf8(root / "profile");
    McpToolContext ctx;
    ctx.timeline = loaded.value;
    ctx.packageDirUtf8 = PathToUtf8(pkg);
    ctx.revision = 3;
    ctx.profileDirUtf8 = profile;
    ctx.renderSnapshot = MakeMcpSnapshotRenderer(ctx.packageDirUtf8, profile);
    McpToolResult snap = ExecuteMcpToolCall(registry, mcp::kToolCanvasSnapshot, J(R"({"atSec":1.0,"maxWidth":160})"), ctx, nullptr);
    EXPECT_TRUE(snap.ok);
    if (!snap.ok) std::cerr << "  snapshot error: " << snap.errorMessage << "\n";
    const std::string pngPath = snap.structured.GetString("path");
    EXPECT_FALSE(pngPath.empty());
    EXPECT_TRUE(pngPath.rfind(".png") == pngPath.size() - 4);
    EXPECT_EQ(snap.structured.GetInt("width", 0), 160);
    EXPECT_EQ(snap.structured.GetInt("height", 0), 90);
    EXPECT_TRUE(std::filesystem::is_regular_file(PathFromUtf8(pngPath), ec));
    {
        std::ifstream ifs(PathFromUtf8(pngPath), std::ios::binary);
        char sig[8]{};
        ifs.read(sig, 8);
        const unsigned char pngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        EXPECT_TRUE(std::equal(sig, sig + 8, reinterpret_cast<const char*>(pngSig)));
    }
    // Explicit output path + native size (maxWidth larger than the source keeps the source size).
    const std::string explicitPng = PathToUtf8(root / "explicit.png");
    JsonValue explicitArgs = J(R"({"atSec":2.5,"maxWidth":3840})");
    explicitArgs["outputPath"] = JsonValue::MakeString(explicitPng);
    McpToolResult snap2 = ExecuteMcpToolCall(registry, mcp::kToolCanvasSnapshot, explicitArgs, ctx, nullptr);
    EXPECT_TRUE(snap2.ok);
    EXPECT_EQ(snap2.structured.GetInt("width", 0), 320);
    EXPECT_EQ(snap2.structured.GetInt("height", 0), 180);
    EXPECT_TRUE(std::filesystem::is_regular_file(PathFromUtf8(explicitPng), ec));
    // Snapshots never stage a write.
    EXPECT_FALSE(ctx.hasStaged);
    EXPECT_FALSE(snap.structured.GetBool("persisted", true));
    // Beyond the timeline is clamped, not an error; negative positions are rejected by validation.
    McpToolResult clamp = ExecuteMcpToolCall(registry, mcp::kToolCanvasSnapshot, J(R"({"atSec":3.0,"maxWidth":160})"), ctx, nullptr);
    EXPECT_TRUE(clamp.ok);
    // MakeMcpSnapshotRenderer honors its captured profileDirUtf8 when outPath is empty,
    // and honors a pre-set cancelFlag.
    {
        const std::string isolatedProfile = PathToUtf8(root / "renderer_profile");
        auto renderer = MakeMcpSnapshotRenderer(ctx.packageDirUtf8, isolatedProfile);
        Result<McpSnapshotInfo> defSnap = renderer(ctx.timeline, 1250 * kMs, "", 160, nullptr);
        EXPECT_TRUE(defSnap.Ok());
        if (defSnap.Ok()) {
            EXPECT_TRUE(defSnap.value.pathUtf8.find("renderer_profile") != std::string::npos);
            EXPECT_TRUE(defSnap.value.pathUtf8.find("snapshot_1_25s.png") != std::string::npos);
            EXPECT_TRUE(std::filesystem::is_regular_file(PathFromUtf8(defSnap.value.pathUtf8), ec));
        }
        std::atomic<bool> preCancel{true};
        Result<McpSnapshotInfo> cancelled = renderer(ctx.timeline, 1000 * kMs, "", 160, &preCancel);
        EXPECT_FALSE(cancelled.Ok());
        EXPECT_EQ(cancelled.error.code, ErrorCode::Cancelled);
    }
    std::filesystem::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// 7. mortalsc-mcp.exe: stdio JSON-RPC end to end, standalone package mode,
//    stdout is pure JSON-RPC
// ---------------------------------------------------------------------------
void TestMcpExecutableStdio() {
    ++g_cases;
    const std::filesystem::path exe = PathFromUtf8(ExeDirUtf8()) / "mortalsc-mcp.exe";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(exe, ec)) {
        std::cerr << "mortalsc-mcp.exe not found next to the test executable; skipping\n";
        EXPECT_TRUE(false);
        return;
    }
    // --list-tools: valid JSON with 14 tools and readOnly flags.
    ProcessOutput listOut = RunProcess(exe, L" --list-tools", "");
    EXPECT_EQ(listOut.exitCode, 0u);
    JsonValue list;
    std::string err;
    EXPECT_TRUE(ParseJson(listOut.out, list, &err));
    EXPECT_EQ(list.GetString("server"), std::string(kMcpServerName));
    EXPECT_EQ(list.GetString("version"), std::string(kMcpServerVersion));
    EXPECT_EQ(list.Find("tools")->arrayVal.size(), 14u);
    bool sawHtmlWrite = false, sawHtmlRead = false, sawReadOnlyFlag = false;
    for (const JsonValue& t : list.Find("tools")->arrayVal) {
        if (t.GetString("name") == mcp::kToolEditHtmlMotion) {
            sawHtmlWrite = true;
            EXPECT_FALSE(t.GetBool("readOnly", true)); // a real write tool now, no longer the reserved probe
        }
        if (t.GetString("name") == mcp::kToolHtmlMotionRead && t.GetBool("readOnly")) sawHtmlRead = true;
        if (t.GetString("name") == mcp::kToolGetProjectSummary && t.GetBool("readOnly")) sawReadOnlyFlag = true;
    }
    EXPECT_TRUE(sawHtmlWrite);
    EXPECT_TRUE(sawHtmlRead);
    EXPECT_TRUE(sawReadOnlyFlag);
    ProcessOutput ver = RunProcess(exe, L" --version", "");
    EXPECT_EQ(ver.exitCode, 0u);
    EXPECT_TRUE(ver.out.find(kMcpServerVersion) != std::string::npos);
    ProcessOutput bad = RunProcess(exe, L" serve --package", "");
    EXPECT_TRUE(bad.exitCode != 0u);
    EXPECT_TRUE(bad.out.empty()); // usage goes to stderr / help only, never JSON-RPC garbage

    // Standalone package round: initialize -> summary -> split -> stale split -> summary.
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "mortalsc_v015_stdio_test";
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path pkg = MakePackageDir(root);
    // First pass: learn the revision.
    std::string pass1 = std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n") +
                        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"get_project_summary\",\"arguments\":{}}}\n";
    ProcessOutput p1 = RunProcess(exe, L" serve --package \"" + pkg.wstring() + L"\"", pass1);
    if (p1.exitCode != 0u) std::cerr << "  p1 exit=" << p1.exitCode << " err=" << p1.err << "\n";
    EXPECT_EQ(p1.exitCode, 0u);
    std::vector<std::string> l1 = SplitLines(p1.out);
    EXPECT_EQ(l1.size(), 2u);
    JsonValue initLine, sumLine;
    EXPECT_TRUE(ParseJson(l1[0], initLine, &err));
    EXPECT_TRUE(ParseJson(l1[1], sumLine, &err));
    EXPECT_EQ(initLine.Find("result")->GetString("protocolVersion"), std::string(kMcpProtocolVersion));
    EXPECT_EQ(sumLine.GetInt("id", 0), 2);
    EXPECT_FALSE(sumLine.Find("result")->GetBool("isError", false));
    const int64_t revision = sumLine.Find("result")->Find("structuredContent")->GetInt("revision", -1);
    EXPECT_TRUE(revision > 0);
    EXPECT_EQ(sumLine.Find("result")->Find("structuredContent")->GetInt("clipCount", 0), 1);
    EXPECT_TRUE(p1.err.find("standalone mode") != std::string::npos); // diagnostics on stderr only

    // Second pass: write with the revision, replay it (stale), and read back.
    std::string pass2 = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n";
    pass2 += "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"timeline_cut\",\"arguments\":{\"revision\":" + std::to_string(revision) + ",\"op\":\"split\",\"clipId\":\"clip-1\",\"atSec\":3.0}}}\n";
    pass2 += "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"timeline_cut\",\"arguments\":{\"revision\":" + std::to_string(revision) + ",\"op\":\"split\",\"clipId\":\"clip-1\",\"atSec\":1.5}}}\n";
    pass2 += "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"timeline_cut\",\"arguments\":{\"op\":\"split\",\"clipId\":\"clip-1\",\"atSec\":1.5}}}\n";
    pass2 += "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"get_main_track\",\"arguments\":{}}}\n";
    pass2 += "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{\"name\":\"edit_html_motion\",\"arguments\":{}}}\n";
    pass2 += "not json\n";
    pass2 += "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"ping\"}\n";
    ProcessOutput p2 = RunProcess(exe, L" serve --package \"" + pkg.wstring() + L"\"", pass2);
    EXPECT_EQ(p2.exitCode, 0u);
    std::vector<std::string> l2 = SplitLines(p2.out);
    EXPECT_EQ(l2.size(), 8u);
    std::vector<JsonValue> msgs;
    for (const std::string& line : l2) {
        JsonValue j;
        EXPECT_TRUE(ParseJson(line, j, &err)); // every stdout line is a JSON-RPC message
        msgs.push_back(j);
    }
    EXPECT_EQ(msgs[1].GetInt("id", 0), 2);
    EXPECT_TRUE(msgs[1].Find("result")->GetBool("isError", false) == false);
    EXPECT_EQ(msgs[1].Find("result")->Find("structuredContent")->GetInt("clipCount", 0), 2);
    EXPECT_TRUE(msgs[1].Find("result")->Find("structuredContent")->GetBool("persisted", false));
    EXPECT_EQ(msgs[2].GetInt("id", 0), 3);
    EXPECT_EQ(msgs[2].Find("result")->Find("structuredContent")->Find("error")->GetString("code"), std::string(mcp::kErrRevisionConflict));
    EXPECT_EQ(msgs[3].GetInt("id", 0), 4);
    EXPECT_EQ(msgs[3].Find("result")->Find("structuredContent")->Find("error")->GetString("code"), std::string(mcp::kErrInvalidParams));
    EXPECT_EQ(msgs[4].GetInt("id", 0), 5);
    EXPECT_EQ(msgs[4].Find("result")->Find("structuredContent")->Find("clips")->arrayVal.size(), 2u);
    // edit_html_motion without revision: a real write tool now -> INVALID_PARAMS (not the old UNSUPPORTED probe).
    EXPECT_EQ(msgs[5].GetInt("id", 0), 6);
    EXPECT_EQ(msgs[5].Find("result")->Find("structuredContent")->Find("error")->GetString("code"), std::string(mcp::kErrInvalidParams));
    EXPECT_EQ(msgs[6].Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::ParseError));
    EXPECT_EQ(msgs[7].GetInt("id", 0), 7);
    EXPECT_TRUE(msgs[7].Find("result") != nullptr);
    Result<EditTimeline> persisted = LoadEditTimeline(PathToUtf8(pkg));
    EXPECT_EQ(persisted.value.clips.size(), 2u);
    EXPECT_TRUE(persisted.value.htmlMotion.overlays.empty());

    // Third pass: a real HTML motion write through the standalone server with
    // the current revision (fingerprint of the saved timeline, exactly what
    // McpDocument::Open computes), read back and persisted as schema 7.
    {
        const uint64_t rev2 = ComputeTimelineFingerprint(persisted.value);
        EXPECT_TRUE(rev2 > 0);
        std::string pass3 = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n";
        pass3 += "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"edit_html_motion\",\"arguments\":{\"revision\":" + std::to_string(rev2) +
                  ",\"op\":\"add_overlay\",\"template\":\"bullet-list\",\"atSec\":1.0,\"durationSec\":2.0,\"params\":{\"title\":\"要点\"},\"elements\":[{\"elementId\":\"title\",\"offsetX\":0.1}]}}}\n";
        pass3 += "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"edit_html_motion\",\"arguments\":{\"revision\":" + std::to_string(rev2) +
                  ",\"op\":\"add_overlay\",\"template\":\"bullet-list\",\"atSec\":4.0,\"durationSec\":2.0}}}\n";
        pass3 += "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"html_motion_read\",\"arguments\":{\"includeTemplates\":false}}}\n";
        pass3 += "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"get_project_summary\",\"arguments\":{\"includeSources\":false,\"includeClips\":false,\"includeMarkers\":false}}}\n";
        ProcessOutput p3w = RunProcess(exe, L" serve --package \"" + pkg.wstring() + L"\"", pass3);
        EXPECT_EQ(p3w.exitCode, 0u);
        std::vector<std::string> l3w = SplitLines(p3w.out);
        EXPECT_EQ(l3w.size(), 5u);
        JsonValue w, stale, rd, sum;
        EXPECT_TRUE(ParseJson(l3w[1], w, &err));
        EXPECT_TRUE(ParseJson(l3w[2], stale, &err));
        EXPECT_TRUE(ParseJson(l3w[3], rd, &err));
        EXPECT_TRUE(ParseJson(l3w[4], sum, &err));
        EXPECT_EQ(w.GetInt("id", 0), 2);
        EXPECT_TRUE(w.Find("result")->GetBool("isError", false) == false);
        if (w.Find("result")->GetBool("isError", false)) std::cerr << "  pass3 write: " << l3w[1] << "\n";
        {
            const JsonValue* sc = w.Find("result")->Find("structuredContent");
            EXPECT_TRUE(sc->GetBool("persisted", false));
            EXPECT_EQ(sc->GetString("kind"), std::string("overlay"));
            EXPECT_TRUE(sc->GetString("clipId").rfind("hclip-", 0) == 0);
            EXPECT_EQ(sc->GetInt("overlayCount", 0), 1);
            EXPECT_TRUE(sc->GetInt("revision", 0) > 0); // the host annotates the new optimistic-lock token
        }
        // The replay with the pre-write revision is rejected and changes nothing.
        EXPECT_EQ(stale.Find("result")->Find("structuredContent")->Find("error")->GetString("code"), std::string(mcp::kErrRevisionConflict));
        {
            const JsonValue* sc = rd.Find("result")->Find("structuredContent");
            EXPECT_TRUE(rd.Find("result")->GetBool("isError", false) == false);
            EXPECT_TRUE(sc->Find("templates") == nullptr); // includeTemplates=false honoured
            EXPECT_EQ(sc->Find("overlays")->arrayVal.size(), 1u);
            const JsonValue& o = sc->Find("overlays")->arrayVal[0];
            EXPECT_EQ(o.GetString("template"), std::string("bullet-list"));
            EXPECT_EQ(o.GetInt("track", -1), 0);
            EXPECT_NEAR(o.GetNumber("startSec"), 1.0, 1e-9);
            EXPECT_NEAR(o.GetNumber("endSec"), 3.0, 1e-9);
            EXPECT_EQ(o.Find("params")->GetString("title"), std::string("要点"));
            EXPECT_EQ(o.Find("edits")->arrayVal.size(), 1u);
            EXPECT_NEAR(o.Find("edits")->arrayVal[0].GetNumber("offsetX"), 0.1, 1e-12);
            EXPECT_EQ(sc->GetInt("overlayCount", -1), 1);
            EXPECT_EQ(sc->GetInt("transitionCount", -1), 0);
        }
        {
            const JsonValue* hm = sum.Find("result")->Find("structuredContent")->Find("htmlMotion");
            EXPECT_TRUE(hm && hm->IsObject());
            EXPECT_EQ(hm->GetInt("overlays", -1), 1);
            EXPECT_EQ(hm->GetInt("transitions", -1), 0);
            EXPECT_EQ(hm->GetInt("templates", -1), 4);
        }
        Result<EditTimeline> after = LoadEditTimeline(PathToUtf8(pkg));
        EXPECT_TRUE(after.Ok());
        EXPECT_EQ(after.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_EQ(after.value.htmlMotion.overlays.size(), 1u);
        if (!after.value.htmlMotion.overlays.empty()) {
            const HtmlMotionClip& o = after.value.htmlMotion.overlays[0];
            EXPECT_EQ(o.data.templateId, std::string("bullet-list"));
            EXPECT_EQ(o.data.params.at("title"), std::string("要点"));
            EXPECT_EQ(o.data.edits.size(), 1u);
            EXPECT_NEAR(o.data.edits[0].offsetX, 0.1, 1e-12);
            EXPECT_EQ(o.track, 0);
        }
        EXPECT_EQ(after.value.clips.size(), 2u);
    }

    // Bridge mode without an editor: structured NOT_CONFIGURED error, no crash, no stray stdout.
    ProcessOutput p3 = RunProcess(exe, L" serve --bridge", pass1);
    EXPECT_EQ(p3.exitCode, 0u);
    std::vector<std::string> l3 = SplitLines(p3.out);
    EXPECT_EQ(l3.size(), 2u);
    JsonValue bridgeRes;
    EXPECT_TRUE(ParseJson(l3[1], bridgeRes, &err));
    EXPECT_EQ(bridgeRes.Find("result")->Find("structuredContent")->Find("error")->GetString("code"), std::string(mcp::kErrNotConfigured));
    EXPECT_TRUE(bridgeRes.Find("result")->GetBool("isError", false));
    std::filesystem::remove_all(root, ec);
}

// Counts the regular files below `dir` (0 when it does not exist).
size_t CountFiles(const std::filesystem::path& dir) {
    std::error_code ec;
    size_t n = 0;
    for (std::filesystem::recursive_directory_iterator it(dir, ec), end; it != end; it.increment(ec)) {
        if (it->is_regular_file(ec)) ++n;
    }
    return n;
}

// One bridge handler reply: a text result for the request's id.
JsonValue BridgeTextReply(const JsonValue& msg, const std::string& text) {
    JsonValue out = JsonValue::MakeObject();
    out["jsonrpc"] = JsonValue::MakeString("2.0");
    const JsonValue* id = msg.Find("id");
    out["id"] = id ? *id : JsonValue::MakeNull();
    JsonValue res = JsonValue::MakeObject();
    res["content"] = JsonValue::MakeArray();
    JsonValue item = JsonValue::MakeObject();
    item["type"] = JsonValue::MakeString("text");
    item["text"] = JsonValue::MakeString(text);
    res["content"].Push(std::move(item));
    out["result"] = std::move(res);
    return out;
}

// A tools/call request line with a numeric id (any tool; the echo handlers
// below never execute it).
std::string BridgeCallLine(int id) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
           ",\"method\":\"tools/call\",\"params\":{\"name\":\"get_project_summary\",\"arguments\":{}}}";
}

// ---------------------------------------------------------------------------
// 8. Protocol strictness: id types, non-object params / arguments, requests
//    that only look like notifications, annotations.readOnlyHint, tool list
//    fetched once per tools/list and reused by tools/call
// ---------------------------------------------------------------------------
void TestProtocolStrictnessAndAnnotations() {
    ++g_cases;
    McpToolRegistry registry = McpToolRegistry::Builtin();
    std::atomic<int> listCalls{0};
    std::atomic<int> toolCalls{0};
    McpServerHandler server(
        [&]() { ++listCalls; return registry.Definitions(); },
        [&](const std::string& name, const JsonValue& args, const std::shared_ptr<std::atomic<bool>>&) {
            ++toolCalls;
            McpToolContext ctx;
            ctx.timeline = MakePaperTimeline(6.0);
            ctx.revision = 42;
            return registry.Call(name, args, ctx);
        });
    server.HandleLine(R"({"jsonrpc":"2.0","id":0,"method":"initialize","params":{}})");
    EXPECT_TRUE(server.Initialized());

    // "id": null and every non-scalar id are Invalid Request (-32600) with a
    // null response id, decided before anything is dispatched.
    for (const char* bad : {
             R"({"jsonrpc":"2.0","id":null,"method":"ping"})",
             R"({"jsonrpc":"2.0","id":true,"method":"ping"})",
             R"({"jsonrpc":"2.0","id":{"a":1},"method":"ping"})",
             R"({"jsonrpc":"2.0","id":[1],"method":"tools/list"})",
             R"({"jsonrpc":"2.0","id":null,"method":"tools/call","params":{"name":"get_project_summary"}})",
         }) {
        McpServerHandler::Outcome o = server.HandleLine(bad);
        EXPECT_EQ(o.kind, McpServerHandler::Outcome::Kind::Response);
        const JsonValue* rid = o.response.Find("id");
        EXPECT_TRUE(rid != nullptr && rid->IsNull());
        const JsonValue* err = o.response.Find("error");
        EXPECT_TRUE(err != nullptr);
        if (err) EXPECT_EQ(err->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::InvalidRequest));
    }
    EXPECT_EQ(toolCalls.load(), 0);

    // Without `id` the message is a notification: never answered, never
    // dispatched, even when it carries a request-shaped params object.
    {
        McpServerHandler::Outcome o = server.HandleLine(R"({"jsonrpc":"2.0","method":"tools/call","params":{"name":"get_project_summary"}})");
        EXPECT_EQ(o.kind, McpServerHandler::Outcome::Kind::None);
        o = server.HandleLine(R"({"jsonrpc":"2.0","method":"ping"})");
        EXPECT_EQ(o.kind, McpServerHandler::Outcome::Kind::None);
        o = server.HandleLine(R"({"jsonrpc":"2.0","method":"tools/list","params":[1,2]})");
        EXPECT_EQ(o.kind, McpServerHandler::Outcome::Kind::None); // malformed params on a notification are ignored too
        EXPECT_EQ(toolCalls.load(), 0);
    }

    // annotations.readOnlyHint mirrors the registry flag tool by tool.
    McpServerHandler::Outcome list = server.HandleLine(R"({"jsonrpc":"2.0","id":5,"method":"tools/list"})");
    EXPECT_EQ(listCalls.load(), 1);
    const JsonValue* tools = list.response.Find("result") ? list.response.Find("result")->Find("tools") : nullptr;
    EXPECT_TRUE(tools && tools->IsArray());
    size_t readOnlyCount = 0;
    bool sawSummary = false, sawCut = false;
    if (tools) {
        EXPECT_EQ(tools->arrayVal.size(), registry.Definitions().size());
        for (const JsonValue& t : tools->arrayVal) {
            const McpToolDefinition* def = nullptr;
            for (const McpToolDefinition& d : registry.Definitions()) if (d.name == t.GetString("name")) def = &d;
            EXPECT_TRUE(def != nullptr);
            const JsonValue* ann = t.Find("annotations");
            EXPECT_TRUE(ann && ann->IsObject());
            const JsonValue* ro = ann ? ann->Find("readOnlyHint") : nullptr;
            EXPECT_TRUE(ro && ro->IsBool());
            if (!def || !ro) continue;
            EXPECT_EQ(ro->boolVal, def->readOnly);
            EXPECT_EQ(ro->boolVal, mcp::IsMcpReadTool(def->name));
            if (ro->boolVal) ++readOnlyCount;
            if (def->name == mcp::kToolGetProjectSummary) { sawSummary = true; EXPECT_TRUE(ro->boolVal); }
            if (def->name == mcp::kToolTimelineCut) { sawCut = true; EXPECT_FALSE(ro->boolVal); }
        }
    }
    EXPECT_TRUE(sawSummary && sawCut);
    EXPECT_EQ(readOnlyCount, 6u);

    // Non-object params / arguments -> -32602 with the request's id; nothing
    // is dispatched. `null` means "absent" and is accepted.
    {
        McpServerHandler::Outcome o = server.HandleLine(R"({"jsonrpc":"2.0","id":"p1","method":"tools/list","params":[1]})");
        EXPECT_EQ(o.kind, McpServerHandler::Outcome::Kind::Response);
        EXPECT_EQ(o.response.GetString("id"), std::string("p1"));
        EXPECT_EQ(o.response.Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::InvalidParams));
        o = server.HandleLine(R"({"jsonrpc":"2.0","id":"p2","method":"tools/call","params":{"name":"get_project_summary","arguments":"x"}})");
        EXPECT_EQ(o.kind, McpServerHandler::Outcome::Kind::Response);
        EXPECT_EQ(o.response.GetString("id"), std::string("p2"));
        EXPECT_EQ(o.response.Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::InvalidParams));
        o = server.HandleLine(R"({"jsonrpc":"2.0","id":"p3","method":"tools/call","params":{"name":"get_project_summary","arguments":7}})");
        EXPECT_EQ(o.response.Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::InvalidParams));
        o = server.HandleLine(R"({"jsonrpc":"2.0","id":"p4","method":"ping","params":"later"})");
        EXPECT_EQ(o.response.Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::InvalidParams));
        EXPECT_EQ(toolCalls.load(), 0);
        o = server.HandleLine(R"({"jsonrpc":"2.0","id":"p5","method":"tools/call","params":{"name":"get_project_summary","arguments":null}})");
        EXPECT_EQ(o.kind, McpServerHandler::Outcome::Kind::Response);
        EXPECT_TRUE(o.response.Find("result") != nullptr);
        o = server.HandleLine(R"({"jsonrpc":"2.0","id":"p6","method":"ping","params":null})");
        EXPECT_TRUE(o.response.Find("result") != nullptr);
        EXPECT_EQ(toolCalls.load(), 1);
    }
    // The cached list served tools/call (known and unknown names) without a
    // second fetch; the next tools/list refreshes it once.
    EXPECT_EQ(server.HandleLine(R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"nope"}})").response.Find("error")->GetInt("code", 0),
              static_cast<int64_t>(McpRpcErrorCode::InvalidParams));
    EXPECT_EQ(toolCalls.load(), 1);
    EXPECT_EQ(listCalls.load(), 1);
    server.HandleLine(R"({"jsonrpc":"2.0","id":8,"method":"tools/list"})");
    EXPECT_EQ(listCalls.load(), 2);
}

// ---------------------------------------------------------------------------
// 9. Tool edge cases: partial update_zoom keeps easing / holdMode, a present
//    but invalid atSec names the field (no generic "requires"), evenly_space
//    orders the cues before it spreads them and refuses a range that is too
//    short, export_srt / canvas_snapshot refuse foreign file extensions
// ---------------------------------------------------------------------------
void TestToolEdgeCases() {
    ++g_cases;
    McpToolRegistry registry = McpToolRegistry::Builtin();
    const EditTimeline paper = MakePaperTimeline(6.0);
    McpApplyFn accept = [](EditTimeline next, const std::string&) { return Result<EditTimeline>::Success(std::move(next)); };
    auto call = [&](const char* tool, const std::string& json, McpToolContext& ctx) {
        return ExecuteMcpToolCall(registry, tool, J(json), ctx, accept);
    };

    // update_zoom: only the supplied fields change.
    {
        McpToolContext ctx = PaperContext(paper, 7);
        McpToolResult add = call(mcp::kToolEditMotion, R"({"revision":7,"op":"add_zoom","atSec":1.0,"durationSec":1.0,"zoom":2.0,"focusX":0.3,"focusY":0.6,"pushZoom":1.2,"easing":"cubic","holdMode":"slow_push"})", ctx);
        EXPECT_TRUE(add.ok);
        if (!add.ok) std::cerr << "  add_zoom: " << add.errorMessage << "\n";
        EXPECT_EQ(ctx.timeline.motion.zooms.size(), 1u);
        if (ctx.timeline.motion.zooms.size() == 1u) {
            JsonValue upd = J(R"({"revision":7,"op":"update_zoom","zoom":3.0})");
            upd["clipId"] = JsonValue::MakeString(ctx.timeline.motion.zooms[0].id);
            McpToolResult up = ExecuteMcpToolCall(registry, mcp::kToolEditMotion, upd, ctx, accept);
            EXPECT_TRUE(up.ok);
            const ZoomClip& z = ctx.timeline.motion.zooms[0];
            EXPECT_NEAR(z.zoom, 3.0, 1e-9);
            EXPECT_NEAR(z.focusX, 0.3, 1e-9);
            EXPECT_NEAR(z.focusY, 0.6, 1e-9);
            EXPECT_NEAR(z.pushZoom, 1.2, 1e-9);
            EXPECT_EQ(z.easing, MotionEasing::Cubic);
            EXPECT_EQ(z.holdMode, ZoomHoldMode::SlowPush);
            // An explicit easing / holdMode IS applied.
            JsonValue upd2 = J(R"({"revision":7,"op":"update_zoom","easing":"spring","holdMode":"hold"})");
            upd2["clipId"] = JsonValue::MakeString(z.id);
            McpToolResult up2 = ExecuteMcpToolCall(registry, mcp::kToolEditMotion, upd2, ctx, accept);
            EXPECT_TRUE(up2.ok);
            EXPECT_EQ(ctx.timeline.motion.zooms[0].easing, MotionEasing::Spring);
            EXPECT_EQ(ctx.timeline.motion.zooms[0].holdMode, ZoomHoldMode::Hold);
            EXPECT_NEAR(ctx.timeline.motion.zooms[0].zoom, 3.0, 1e-9);
        }
    }

    // A present but invalid atSec keeps McpArgs' precise explanation; only a
    // missing atSec gets the tool's generic "requires" wording.
    {
        McpToolContext ctx = PaperContext(paper, 7);
        struct V { const char* args; bool expectRequires; };
        const V v[] = {
            {R"({"revision":7,"op":"split","clipId":"clip-1","atSec":61.0})", false},   // beyond the end
            {R"({"revision":7,"op":"split","clipId":"clip-1","atSec":-1.0})", false},   // out of the accepted range
            {R"({"revision":7,"op":"split","clipId":"clip-1","atSec":"three"})", false}, // wrong type
            {R"({"revision":7,"op":"split","clipId":"clip-1","atSec":null})", true},    // null = absent
            {R"({"revision":7,"op":"split","clipId":"clip-1"})", true},                 // missing
            {R"({"revision":7,"op":"add_marker","atSec":61.0})", false},
            {R"({"revision":7,"op":"add_marker"})", true},
            {R"({"revision":7,"op":"insert_freeze","clipId":"clip-1","durationSec":0.5,"atSec":61.0})", false},
            {R"({"revision":7,"op":"insert_freeze","clipId":"clip-1","durationSec":0.5})", true},
            {R"({"revision":7,"op":"insert_black","durationSec":0.5,"atSec":61.0})", false},
            {R"({"revision":7,"op":"insert_black","durationSec":0.5})", true},
        };
        for (const V& c : v) {
            McpToolResult r = call(mcp::kToolTimelineCut, c.args, ctx);
            EXPECT_FALSE(r.ok);
            EXPECT_EQ(r.errorCode, std::string(mcp::kErrInvalidParams));
            EXPECT_TRUE(r.errorMessage.find("atSec") != std::string::npos);
            const bool saysRequires = r.errorMessage.find("requires") != std::string::npos;
            if (saysRequires != c.expectRequires) std::cerr << "  atSec wording: " << c.args << " -> " << r.errorMessage << "\n";
            EXPECT_EQ(saysRequires, c.expectRequires);
            EXPECT_FALSE(ctx.hasStaged);
        }
    }

    // evenly_space: the cues are ordered by start BEFORE they are weighted
    // and spread, so every cue keeps its own weight (text length) in its new
    // position and all of them stay inside the requested range.
    {
        EditTimeline tl = paper;
        tl.subtitles.cues.clear();
        auto mk = [](const char* id, int64_t s, int64_t e, const char* text) {
            SubtitleCue c{};
            c.id = id;
            c.start100ns = s;
            c.end100ns = e;
            c.primaryText = text;
            return c;
        };
        // Deliberately out of order: late (longest text) first.
        tl.subtitles.cues.push_back(mk("c-late", 4 * kSec, 5 * kSec, "ccc"));
        tl.subtitles.cues.push_back(mk("c-early", 500 * kMs, 1 * kSec, "a"));
        tl.subtitles.cues.push_back(mk("c-mid", 2 * kSec, 2500 * kMs, "bb"));
        McpToolContext ctx = PaperContext(tl, 7);
        McpToolResult spread = call(mcp::kToolSubtitleAlign, R"({"revision":7,"op":"evenly_space","startSec":0.0,"endSec":6.0})", ctx);
        EXPECT_TRUE(spread.ok);
        if (!spread.ok) std::cerr << "  evenly_space: " << spread.errorMessage << "\n";
        EXPECT_EQ(ctx.timeline.subtitles.cues.size(), 3u);
        EXPECT_EQ(spread.structured.GetInt("cueCount", 0), 3);
        EXPECT_NEAR(spread.structured.GetNumber("rangeStartSec", -1.0), 0.0, 1e-9);
        EXPECT_NEAR(spread.structured.GetNumber("rangeEndSec", -1.0), 6.0, 1e-9);
        if (ctx.timeline.subtitles.cues.size() == 3u) {
            const auto& cues = ctx.timeline.subtitles.cues;
            EXPECT_EQ(cues[0].primaryText, std::string("a"));
            EXPECT_EQ(cues[1].primaryText, std::string("bb"));
            EXPECT_EQ(cues[2].primaryText, std::string("ccc"));
            for (const SubtitleCue& c : cues) {
                EXPECT_TRUE(c.start100ns >= 0 && c.end100ns <= 6 * kSec);
                EXPECT_TRUE(c.end100ns - c.start100ns >= kSubtitleMinCueDuration100ns);
            }
            EXPECT_TRUE(cues[0].start100ns < cues[1].start100ns && cues[1].start100ns < cues[2].start100ns);
            // The longest text gets the longest slot: the weights travelled
            // with their cues while the order changed.
            const int64_t d0 = cues[0].end100ns - cues[0].start100ns;
            const int64_t d1 = cues[1].end100ns - cues[1].start100ns;
            const int64_t d2 = cues[2].end100ns - cues[2].start100ns;
            EXPECT_TRUE(d0 <= d1 && d1 <= d2);
            EXPECT_TRUE(d2 > d0);
        }
        // The structured cue list is in timeline (start) order as well.
        const JsonValue* out = spread.structured.Find("cues");
        EXPECT_TRUE(out && out->IsArray() && out->arrayVal.size() == 3u);
        if (out && out->arrayVal.size() == 3u) {
            EXPECT_EQ(out->arrayVal[0].GetString("primary"), std::string("a"));
            EXPECT_EQ(out->arrayVal[2].GetString("primary"), std::string("ccc"));
        }
        // 1.0 s .. 1.1 s cannot hold three cues of 50 ms plus their gaps: refused
        // up front instead of silently dropping the tail cues on commit.
        McpToolResult tight = call(mcp::kToolSubtitleAlign, R"({"revision":7,"op":"evenly_space","startSec":1.0,"endSec":1.1})", ctx);
        EXPECT_FALSE(tight.ok);
        EXPECT_EQ(tight.errorCode, std::string(mcp::kErrOutOfRange));
        EXPECT_TRUE(tight.errorMessage.find("too short") != std::string::npos);
        EXPECT_FALSE(ctx.hasStaged);
        EXPECT_EQ(ctx.timeline.subtitles.cues.size(), 3u);
    }

    // export_srt writes one .srt and canvas_snapshot one .png: foreign
    // extensions are refused before anything is written or rendered.
    {
        McpToolContext ctx = PaperContext(paper, 7);
        int renders = 0;
        std::string renderedPath;
        ctx.renderSnapshot = [&](const EditTimeline&, int64_t, const std::string& out, uint32_t, const std::atomic<bool>*) {
            ++renders;
            renderedPath = out;
            return Result<McpSnapshotInfo>::Success(McpSnapshotInfo{});
        };
        McpToolResult srt = call(mcp::kToolSubtitleAlign, R"({"op":"export_srt","path":"C:\\tmp\\out.txt"})", ctx);
        EXPECT_FALSE(srt.ok);
        EXPECT_EQ(srt.errorCode, std::string(mcp::kErrInvalidParams));
        EXPECT_TRUE(srt.errorMessage.find(".srt") != std::string::npos);
        McpToolResult jpg = call(mcp::kToolCanvasSnapshot, R"({"atSec":1.0,"outputPath":"C:\\tmp\\frame.jpg"})", ctx);
        EXPECT_FALSE(jpg.ok);
        EXPECT_EQ(jpg.errorCode, std::string(mcp::kErrInvalidParams));
        EXPECT_TRUE(jpg.errorMessage.find(".png") != std::string::npos);
        McpToolResult srtUpper = call(mcp::kToolSubtitleAlign, R"({"op":"export_srt","path":"C:\\tmp\\out.SRT"})", ctx);
        EXPECT_TRUE(srtUpper.ok); // the extension check is ASCII case-insensitive
        EXPECT_EQ(renders, 0);
        // The default output name is the renderer's own and lives under
        // <profile>/assistant/snapshots.
        ctx.profileDirUtf8 = PathToUtf8(std::filesystem::temp_directory_path() / "mortalsc_v015_profile_snap");
        McpToolResult png = call(mcp::kToolCanvasSnapshot, R"({"atSec":1.0})", ctx);
        EXPECT_TRUE(png.ok);
        EXPECT_EQ(renders, 1);
        EXPECT_TRUE(renderedPath.rfind("snapshot_1_00s.png") == renderedPath.size() - 18);
        EXPECT_TRUE(renderedPath.find("snapshots") != std::string::npos);
        EXPECT_EQ(McpSnapshotDefaultFileName(1250 * kMs), std::string("snapshot_1_25s.png"));
        EXPECT_EQ(McpSnapshotDefaultFileName(0), std::string("snapshot_0_00s.png"));
        EXPECT_EQ(McpSnapshotDefaultFileName(3 * kSec), std::string("snapshot_3_00s.png"));
        EXPECT_TRUE(GetMcpSnapshotDirUtf8(ctx.profileDirUtf8).rfind("assistant") != std::string::npos);
        // Case-insensitive explicit .PNG is accepted.
        McpToolResult pngUpper = call(mcp::kToolCanvasSnapshot, R"({"atSec":2.0,"outputPath":"C:\\tmp\\frame.PNG"})", ctx);
        EXPECT_TRUE(pngUpper.ok);
        EXPECT_EQ(renders, 2);
    }
}

// ---------------------------------------------------------------------------
// 10. Package files a tool creates for a write (media copy, sticker copy,
//     synthesized WAV) belong to the transaction: when the host rejects the
//     staged write or cannot persist it, they are removed again so the
//     package keeps no orphan file no clip references.
// ---------------------------------------------------------------------------
void TestOwnedPackageFileCleanup() {
    ++g_cases;
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "mortalsc_v015_owned_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path pkg = MakePackageDir(root);
    const std::filesystem::path audioDir = pkg / "audio";
    const std::filesystem::path mediaDir = pkg / "media";
    const std::filesystem::path stickerDir = pkg / "stickers";
    McpToolRegistry registry = McpToolRegistry::Builtin();
    const EditTimeline paper = MakePaperTimeline(6.0);
    McpApplyFn reject = [](EditTimeline, const std::string&) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidState, "REVISION_CONFLICT: test");
    };
    McpApplyFn accept = [](EditTimeline next, const std::string&) { return Result<EditTimeline>::Success(std::move(next)); };
    const std::string pkgUtf8 = PathToUtf8(pkg);

    // synth_sfx: <pkg>/audio/sfx_<kind>_<n>.wav, package-relative in the result.
    {
        McpToolContext ctx = PaperContext(paper, 7);
        ctx.packageDirUtf8 = pkgUtf8;
        McpToolResult ok = ExecuteMcpToolCall(registry, mcp::kToolSynthSfx,
            J(R"({"revision":7,"kind":"click","variant":0,"atSec":1.0,"gainDb":-6.0})"), ctx, accept);
        EXPECT_TRUE(ok.ok);
        if (!ok.ok) std::cerr << "  synth_sfx: " << ok.errorMessage << "\n";
        EXPECT_EQ(CountFiles(audioDir), 1u);
        EXPECT_EQ(ctx.timeline.audio.clips.size(), 1u);
        if (!ctx.timeline.audio.clips.empty()) EXPECT_NEAR(ctx.timeline.audio.clips[0].gainDb, -6.0, 1e-6);
        const std::string stored = ok.structured.GetString("storedPath");
        EXPECT_TRUE(stored.rfind("audio/", 0) == 0);
        EXPECT_TRUE(stored.find(".wav") != std::string::npos);
        EXPECT_TRUE(ok.structured.GetBool("persisted", false));
        EXPECT_TRUE(ok.text.find(" -> revision") == std::string::npos); // only the host annotates the revision
        EXPECT_TRUE(ctx.ownedPackageFilesUtf8.empty());
        // Rejected apply: REVISION_CONFLICT, no second WAV, no audio clip.
        McpToolContext ctx2 = PaperContext(paper, 7);
        ctx2.packageDirUtf8 = pkgUtf8;
        McpToolResult conflict = ExecuteMcpToolCall(registry, mcp::kToolSynthSfx,
            J(R"({"revision":7,"kind":"whoosh","variant":0,"atSec":2.0})"), ctx2, reject);
        EXPECT_FALSE(conflict.ok);
        EXPECT_EQ(conflict.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_EQ(CountFiles(audioDir), 1u);
        EXPECT_EQ(ctx2.timeline.clips.size(), 1u);
        EXPECT_FALSE(ctx2.hasStaged);
        EXPECT_FALSE(conflict.structured.GetBool("persisted", true));
        // No executor at all (read-only server): UNSUPPORTED, nothing kept.
        McpToolContext ctx3 = PaperContext(paper, 7);
        ctx3.packageDirUtf8 = pkgUtf8;
        McpToolResult unsupported = ExecuteMcpToolCall(registry, mcp::kToolSynthSfx,
            J(R"({"revision":7,"kind":"typing","variant":1,"atSec":2.0})"), ctx3, nullptr);
        EXPECT_FALSE(unsupported.ok);
        EXPECT_EQ(unsupported.errorCode, std::string(mcp::kErrUnsupported));
        EXPECT_EQ(CountFiles(audioDir), 1u);
        // A revision mismatch never reaches the synthesizer.
        McpToolContext ctx4 = PaperContext(paper, 7);
        ctx4.packageDirUtf8 = pkgUtf8;
        McpToolResult stale = ExecuteMcpToolCall(registry, mcp::kToolSynthSfx,
            J(R"({"revision":6,"kind":"click","variant":0,"atSec":2.0})"), ctx4, accept);
        EXPECT_EQ(stale.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_EQ(CountFiles(audioDir), 1u);
    }

    // import_media: the copy in <pkg>/media follows the transaction.
    {
        std::filesystem::create_directories(root / "external", ec);
        mortalsc_test::SynthMp4Spec spec{};
        spec.width = 320;
        spec.height = 180;
        spec.fps = 30;
        spec.frameCount = 60;
        spec.lumaCoded = false;
        spec.flatLuma = 200;
        std::string synthErr;
        const std::filesystem::path clip = root / "external" / "clip.mp4";
        EXPECT_TRUE(mortalsc_test::CreateSynthMp4(clip, spec, &synthErr));
        EXPECT_EQ(CountFiles(mediaDir), 0u);
        auto importArgs = [&]() {
            JsonValue a = J(R"({"revision":7,"mode":"copy","atSec":-1})");
            a["path"] = JsonValue::MakeString(PathToUtf8(clip));
            return a;
        };
        McpToolContext ctx = PaperContext(paper, 7);
        ctx.packageDirUtf8 = pkgUtf8;
        McpToolResult conflict = ExecuteMcpToolCall(registry, mcp::kToolImportMedia, importArgs(), ctx, reject);
        EXPECT_FALSE(conflict.ok);
        if (conflict.errorCode != std::string(mcp::kErrRevisionConflict)) std::cerr << "  import reject: " << conflict.errorCode << " " << conflict.errorMessage << "\n";
        EXPECT_EQ(conflict.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_EQ(CountFiles(mediaDir), 0u);
        EXPECT_EQ(ctx.timeline.clips.size(), 1u);
        McpToolContext ctx2 = PaperContext(paper, 7);
        ctx2.packageDirUtf8 = pkgUtf8;
        McpToolResult unsupported = ExecuteMcpToolCall(registry, mcp::kToolImportMedia, importArgs(), ctx2, nullptr);
        EXPECT_EQ(unsupported.errorCode, std::string(mcp::kErrUnsupported));
        EXPECT_EQ(CountFiles(mediaDir), 0u);
        McpToolContext ctx3 = PaperContext(paper, 7);
        ctx3.packageDirUtf8 = pkgUtf8;
        McpToolResult ok = ExecuteMcpToolCall(registry, mcp::kToolImportMedia, importArgs(), ctx3, accept);
        EXPECT_TRUE(ok.ok);
        if (!ok.ok) std::cerr << "  import: " << ok.errorMessage << "\n";
        EXPECT_EQ(CountFiles(mediaDir), 1u);
        EXPECT_EQ(ctx3.timeline.clips.size(), 2u);
        EXPECT_EQ(ctx3.timeline.sources.size(), 2u);
        const std::string stored = ok.structured.GetString("storedPath");
        EXPECT_TRUE(stored.rfind("media/", 0) == 0);
        EXPECT_TRUE(ok.structured.GetBool("copied", false));
        EXPECT_TRUE(ok.structured.GetBool("persisted", false));
        // Importing the already-stored package file references it in place
        // (no duplicate, nothing owned by the second call), and a rejected
        // import of that stored file never deletes the original copy.
        auto inPlaceArgs = [&]() {
            JsonValue a = J(R"({"revision":7,"mode":"copy","atSec":-1})");
            a["path"] = JsonValue::MakeString(PathToUtf8((pkg / PathFromUtf8(stored)).lexically_normal()));
            return a;
        };
        McpToolContext ctx4 = PaperContext(ctx3.timeline, 7);
        ctx4.packageDirUtf8 = pkgUtf8;
        McpToolResult again = ExecuteMcpToolCall(registry, mcp::kToolImportMedia, inPlaceArgs(), ctx4, accept);
        EXPECT_TRUE(again.ok);
        EXPECT_EQ(CountFiles(mediaDir), 1u);
        EXPECT_EQ(ctx4.timeline.clips.size(), 3u);
        McpToolContext ctx5 = PaperContext(ctx3.timeline, 7);
        ctx5.packageDirUtf8 = pkgUtf8;
        McpToolResult againRejected = ExecuteMcpToolCall(registry, mcp::kToolImportMedia, inPlaceArgs(), ctx5, reject);
        EXPECT_EQ(againRejected.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_EQ(CountFiles(mediaDir), 1u);
        // A rejected copy of an external file removes only the newly created
        // duplicate copy and leaves the existing file untouched.
        McpToolContext ctx6 = PaperContext(ctx3.timeline, 7);
        ctx6.packageDirUtf8 = pkgUtf8;
        McpToolResult extRejected = ExecuteMcpToolCall(registry, mcp::kToolImportMedia, importArgs(), ctx6, reject);
        EXPECT_EQ(extRejected.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_EQ(CountFiles(mediaDir), 1u);
    }

    // edit_privacy add_sticker: the copy in <pkg>/stickers follows the same rule.
    {
        const std::filesystem::path sticker = root / "sticker.png";
        {
            std::ofstream ofs(sticker, std::ios::binary);
            const unsigned char pngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
            ofs.write(reinterpret_cast<const char*>(pngSig), 8);
            ofs << "placeholder"; // copied byte-for-byte, never decoded by the tool
        }
        const std::string args = R"({"revision":7,"op":"add_sticker","atSec":1.0,"durationSec":1.0,"x":0.1,"y":0.1,"w":0.2,"h":0.2,"imagePath":"__PATH__"})";
        const size_t slot = args.find("__PATH__");
        EXPECT_TRUE(slot != std::string::npos);
        const std::string withPath = args.substr(0, slot) + PathToUtf8(sticker) + args.substr(slot + 8);
        // (the path is injected as a JSON string: backslashes must be escaped)
        std::string escaped;
        for (char c : PathToUtf8(sticker)) { if (c == '\\') escaped += "\\\\"; else escaped += c; }
        const std::string json = args.substr(0, slot) + escaped + args.substr(slot + 8);
        EXPECT_EQ(CountFiles(stickerDir), 0u);
        McpToolContext ctx = PaperContext(paper, 7);
        ctx.packageDirUtf8 = pkgUtf8;
        McpToolResult conflict = ExecuteMcpToolCall(registry, mcp::kToolEditPrivacy, J(json), ctx, reject);
        EXPECT_EQ(conflict.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_EQ(CountFiles(stickerDir), 0u);
        McpToolContext ctx2 = PaperContext(paper, 7);
        ctx2.packageDirUtf8 = pkgUtf8;
        McpToolResult ok = ExecuteMcpToolCall(registry, mcp::kToolEditPrivacy, J(json), ctx2, accept);
        EXPECT_TRUE(ok.ok);
        if (!ok.ok) std::cerr << "  add_sticker: " << ok.errorMessage << "\n";
        EXPECT_EQ(CountFiles(stickerDir), 1u);
        EXPECT_EQ(ctx2.timeline.visual.stickers.size(), 1u);
        if (!ctx2.timeline.visual.stickers.empty()) {
            EXPECT_TRUE(ctx2.timeline.visual.stickers[0].imagePath.rfind("stickers", 0) == 0); // package-relative
        }
        (void)withPath;
    }
    std::filesystem::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// 11. Round lifetime vs. undoability: End() closes the coalescing window but
//     the finished round stays undoable; a write while no round is active
//     (an external MCP client through the bridge) becomes its own history
//     step on top of it and only disables "撤销本轮" while that step is current.
// ---------------------------------------------------------------------------
void TestRoundEndSemantics() {
    ++g_cases;
    const EditTimeline base = MakePaperTimeline(6.0);
    auto s0 = std::make_shared<const EditTimeline>(base);
    EditHistory history(s0);
    AssistantRoundTracker round;

    // A finished round stays undoable after End().
    round.Begin();
    Result<EditTimeline> w1 = SplitClip(*history.Current(), "clip-1", 3 * kSec);
    EXPECT_TRUE(w1.Ok());
    auto st1 = std::make_shared<const EditTimeline>(w1.value);
    round.OnAssistantCommit(history, st1);
    EXPECT_TRUE(round.Active());
    round.End();
    EXPECT_FALSE(round.Active());
    EXPECT_TRUE(round.Touched());
    EXPECT_FALSE(round.Broken());
    EXPECT_EQ(round.WriteCount(), 1u);
    EXPECT_EQ(round.FinalState(), st1);
    EXPECT_TRUE(round.CanUndoRound(history)); // "撤销本轮" is still offered
    EXPECT_EQ(history.UndoDepth(), 1u);

    // A bridge write while no round is active: pushed as its own step, not
    // coalesced into the finished round, not counted, and the round is NOT
    // broken: its snapshot simply sits underneath the new step.
    Result<EditTimeline> bridgeWrite = AddMarker(*history.Current(), 500 * kMs, "bridge", "");
    EXPECT_TRUE(bridgeWrite.Ok());
    auto stBridge = std::make_shared<const EditTimeline>(bridgeWrite.value);
    round.OnAssistantCommit(history, stBridge);
    EXPECT_FALSE(round.Active());
    EXPECT_EQ(history.UndoDepth(), 2u);
    EXPECT_EQ(history.Current(), stBridge);
    EXPECT_EQ(round.WriteCount(), 1u);
    EXPECT_EQ(round.FinalState(), st1);
    EXPECT_FALSE(round.Broken());
    EXPECT_FALSE(round.CanUndoRound(history)); // the current state is no longer the round's final state
    EXPECT_EQ(round.UndoRound(history), nullptr);
    EXPECT_EQ(history.UndoDepth(), 2u);
    // Ctrl+Z walks back step by step: the bridge write, then the finished round.
    EXPECT_TRUE(history.Undo());
    EXPECT_EQ(history.Current(), st1);
    EXPECT_TRUE(round.CanUndoRound(history)); // back at the round's final state
    EXPECT_TRUE(history.Undo());
    EXPECT_EQ(history.Current(), s0);
    EXPECT_FALSE(history.Undo());

    // "撤销本轮" then restores the pre-round snapshot in one step.
    EXPECT_TRUE(history.Redo());
    EXPECT_TRUE(history.Redo());
    EXPECT_EQ(history.Current(), stBridge);
    EXPECT_FALSE(round.CanUndoRound(history));
    EXPECT_TRUE(history.Undo());
    EXPECT_EQ(round.UndoRound(history), s0);
    EXPECT_FALSE(round.Touched());
    EXPECT_FALSE(round.CanUndoRound(history));
    EXPECT_EQ(history.UndoDepth(), 0u);

    // Two standalone writes stack as two steps; a new Begin() opens a clean window.
    history.Reset(s0);
    round.OnAssistantCommit(history, st1);
    round.OnAssistantCommit(history, stBridge);
    EXPECT_EQ(history.UndoDepth(), 2u);
    EXPECT_FALSE(round.CanUndoRound(history));
    EXPECT_FALSE(round.Broken());
    round.Begin();
    EXPECT_FALSE(round.Touched());
    EXPECT_EQ(round.FinalState(), nullptr);
    EXPECT_FALSE(round.CanUndoRound(history));
    auto st2 = std::make_shared<const EditTimeline>(AddMarker(*history.Current(), 100 * kMs, "r2", "").value);
    round.OnAssistantCommit(history, st2);
    EXPECT_EQ(history.UndoDepth(), 3u);
    EXPECT_TRUE(round.CanUndoRound(history));
    EXPECT_EQ(round.UndoRound(history), stBridge);
}

// ---------------------------------------------------------------------------
// 12. Assistant configuration: the compatible endpoint is validated with the
//     same rules as the speech API, the key is stored as DPAPI ciphertext and
//     round-trips, and the per-round timeout is read back and clamped.
// ---------------------------------------------------------------------------
void TestAssistantConfigValidation() {
    ++g_cases;
    struct Case { const char* url; const char* model; const char* key; bool ok; };
    const Case cases[] = {
        {"", "m", "", false},
        {"   ", "m", "", false},
        {"http://api.example.com/v1", "m", "", false},            // plain http off the loopback
        {"https://api.example.com/v1", "m", "", true},
        {"   https://api.example.com/v1   ", "m", "", true},     // padded: trimmed
        {"http://localhost:8080/v1", "m", "", true},
        {"http://127.0.0.1:11434/v1", "m", "", true},
        {"http://[::1]:8080/v1", "m", "", true},
        {"http://localhost.example.com/v1", "m", "", false},     // the loopback host must be exact
        {"http://LOCALHOST:8080/v1", "m", "", true},             // host names are case-insensitive
        {"https://user:pw@api.example.com/v1", "m", "", false},  // userinfo
        {"ftp://api.example.com/v1", "m", "", false},
        {"api.example.com/v1", "m", "", false},                  // no scheme
        {"https://api.example.com/v1", "", "", false},           // empty model
        {"https://api.example.com/v1", "  ", "", false},         // blank model
        {"https://api.example.com/v1", "m", "sk-1\r\nX-Injected: 1", false}, // header injection
        {"https://api.example.com/v1", "m", "sk 1", false},
        {"https://api.example.com/v1 path", "m", "", false},     // space inside the URL
        {"https://api.example.com/v1", "m", "sk-plain_123-ABC.def", true},
    };
    for (const Case& c : cases) {
        ErrorInfo e = ValidateAssistantApiConfig(c.url, c.model, c.key);
        if (e.Ok() != c.ok) std::cerr << "  validate(" << c.url << ") -> ok=" << e.Ok() << " " << e.message << "\n";
        EXPECT_EQ(e.Ok(), c.ok);
        if (!e.Ok()) {
            EXPECT_EQ(e.code, ErrorCode::InvalidArgument);
            EXPECT_TRUE(!e.message.empty());
        }
    }

    // AppConfig round trip: provider, CLI template, endpoint, DPAPI key, timeout.
    AppConfig cfg = MakeDefaultAppConfig();
    EXPECT_FALSE(cfg.assistantEnabled); // off by default
    EXPECT_EQ(cfg.assistantProvider, std::string("local"));
    EXPECT_EQ(cfg.assistantTimeoutMs, kAssistantTimeoutDefaultMs);
    cfg.assistantEnabled = true;
    cfg.assistantProvider = "api";
    cfg.assistantCliCommand = "my-agent --prompt \"{prompt}\" --json";
    cfg.assistantApiBaseUrl = "https://api.example.com/v1";
    cfg.assistantApiModel = "gpt-x";
    cfg.assistantApiKey = "sk-test-123-secret";
    cfg.assistantTimeoutMs = 300'000;
    const std::string json = SerializeAppConfigToJson(cfg);
    EXPECT_TRUE(json.find("sk-test-123-secret") == std::string::npos);                       // never plaintext
    EXPECT_TRUE(json.find("\"assistantApiKeyProtected\": \"dpapi:") != std::string::npos);   // ciphertext only
    EXPECT_TRUE(json.find("\"assistantTimeoutMs\": 300000") != std::string::npos);
    EXPECT_TRUE(json.find("assistantApiKey\"") == std::string::npos);                        // no plaintext field at all
    AppConfig back = ParseAppConfigFromJson(json);
    EXPECT_TRUE(back.assistantEnabled);
    EXPECT_EQ(back.assistantProvider, std::string("api"));
    EXPECT_EQ(back.assistantCliCommand, std::string("my-agent --prompt \"{prompt}\" --json"));
    EXPECT_EQ(back.assistantApiBaseUrl, std::string("https://api.example.com/v1"));
    EXPECT_EQ(back.assistantApiModel, std::string("gpt-x"));
    EXPECT_EQ(back.assistantApiKey, std::string("sk-test-123-secret"));
    EXPECT_EQ(back.assistantTimeoutMs, 300'000u);
    // An unknown provider falls back to the default instead of being taken literally.
    {
        const size_t at = json.find("\"assistantProvider\": \"api\"");
        EXPECT_TRUE(at != std::string::npos);
        AppConfig odd = ParseAppConfigFromJson(json.substr(0, at) + "\"assistantProvider\": \"cloud\"" + json.substr(at + 26));
        EXPECT_EQ(odd.assistantProvider, std::string("local"));
    }
    // Out-of-range or missing timeouts fall back to the default; bounds are inclusive.
    const std::string needle = "\"assistantTimeoutMs\": 300000";
    const size_t at = json.find(needle);
    EXPECT_TRUE(at != std::string::npos);
    auto withTimeout = [&](const char* value) {
        return json.substr(0, at) + "\"assistantTimeoutMs\": " + value + json.substr(at + needle.size());
    };
    EXPECT_EQ(ParseAppConfigFromJson(withTimeout("999999999")).assistantTimeoutMs, kAssistantTimeoutDefaultMs);
    EXPECT_EQ(ParseAppConfigFromJson(withTimeout("1800001")).assistantTimeoutMs, kAssistantTimeoutDefaultMs);
    EXPECT_EQ(ParseAppConfigFromJson(withTimeout("1")).assistantTimeoutMs, kAssistantTimeoutDefaultMs);
    EXPECT_EQ(ParseAppConfigFromJson(withTimeout("4999")).assistantTimeoutMs, kAssistantTimeoutDefaultMs);
    EXPECT_EQ(ParseAppConfigFromJson(withTimeout("-5")).assistantTimeoutMs, kAssistantTimeoutDefaultMs);
    EXPECT_EQ(ParseAppConfigFromJson(withTimeout("5000")).assistantTimeoutMs, 5'000u);
    EXPECT_EQ(ParseAppConfigFromJson(withTimeout("1800000")).assistantTimeoutMs, 1'800'000u);
    EXPECT_EQ(ParseAppConfigFromJson(withTimeout("60000")).assistantTimeoutMs, 60'000u);
    EXPECT_EQ(ParseAppConfigFromJson("{}").assistantTimeoutMs, kAssistantTimeoutDefaultMs);
    EXPECT_EQ(ParseAppConfigFromJson("not json").assistantTimeoutMs, kAssistantTimeoutDefaultMs);
    EXPECT_EQ(ParseAppConfigFromJson("{}").assistantProvider, std::string("local"));
}

// ---------------------------------------------------------------------------
// 13. Bridge hardening: the client refuses a pipe served by a process other
//     than the one the endpoint file names (before any token leaves), an
//     oversized line is answered and the connection dropped without wedging
//     the server, a late reply of a retired connection never reaches the next
//     client, the server keeps serving after a request whose method is a
//     notification name (always-reply handler), and Stop() flips the
//     in-flight cancel flag and returns without waiting for the handler.
// ---------------------------------------------------------------------------
void TestBridgeHardening() {
    ++g_cases;
    auto echoHandler = [](const JsonValue& msg, const std::shared_ptr<std::atomic<bool>>&, const McpBridgeServer::Reply& reply) {
        const JsonValue* id = msg.Find("id");
        reply(McpSerializeRpcMessage(BridgeTextReply(msg, "ECHO-" + std::to_string(id && id->IsNumber() ? static_cast<int>(id->numberVal) : 0))));
    };

    // (a) PID mismatch: refused before the handshake (no rejection counted
    //     as a bad token, no hello written).
    {
        McpBridgeServer server;
        EXPECT_TRUE(server.Start(echoHandler, "demo").Ok());
        Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
        EXPECT_TRUE(ep.Ok());
        McpBridgeEndpoint wrong = ep.value;
        wrong.serverPid = 4; // the System process: never the editor
        McpBridgeClient client;
        Result<bool> c = client.Connect(wrong, 3000);
        EXPECT_FALSE(c.Ok());
        EXPECT_TRUE(c.error.message.rfind(kMcpBridgeErrUserMismatch, 0) == 0);
        EXPECT_TRUE(c.error.message.find("not the editor (4)") != std::string::npos);
        EXPECT_FALSE(client.Connected());
        EXPECT_EQ(server.ConnectionsServed(), 0u);
        // The same endpoint with the right PID still connects afterwards.
        McpBridgeClient good;
        Result<bool> g = good.Connect(ep.value, 5000);
        EXPECT_TRUE(g.Ok());
        if (!g.Ok()) std::cerr << "  (a) connect: " << g.error.message << "\n";
        Result<std::string> r = good.Call(BridgeCallLine(1), 5000);
        EXPECT_TRUE(r.Ok() && r.value.find("ECHO-1") != std::string::npos);
        good.Close();
        server.Stop();
    }

    // (b) A line over 8 MB: answered with -32600 and disconnected; the
    //     server thread is not stuck behind the still-writing client.
    {
        McpBridgeServer server;
        EXPECT_TRUE(server.Start(echoHandler).Ok());
        Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
        EXPECT_TRUE(ep.Ok());
        McpBridgeClient client;
        EXPECT_TRUE(client.Connect(ep.value, 3000).Ok());
        JsonValue inner = JsonValue::MakeObject();
        inner["pad"] = JsonValue::MakeString(std::string(McpBridgeServer::kMaxLineBytes + 2u * 1024u * 1024u, 'x'));
        JsonValue params = JsonValue::MakeObject();
        params["name"] = JsonValue::MakeString("get_project_summary");
        params["arguments"] = std::move(inner);
        JsonValue msg = JsonValue::MakeObject();
        msg["jsonrpc"] = JsonValue::MakeString("2.0");
        msg["id"] = JsonValue::MakeNumber(1);
        msg["method"] = JsonValue::MakeString("tools/call");
        msg["params"] = std::move(params);
        client.SendNotification(msg); // returns when the server drops the connection
        Result<std::string> first = client.Call(R"({"jsonrpc":"2.0","id":2,"method":"ping"})", 5000);
        if (first.Ok()) std::cerr << "  (b) first reply: " << first.value << "\n";
        else std::cerr << "  (b) first call: " << first.error.message << "\n";
        EXPECT_TRUE(!first.Ok() || first.value.find("-32600") != std::string::npos);
        if (!first.Ok()) EXPECT_TRUE(first.error.message.rfind(kMcpBridgeErrClosed, 0) == 0);
        Result<std::string> second = client.Call(R"({"jsonrpc":"2.0","id":3,"method":"ping"})", 2000);
        EXPECT_FALSE(second.Ok());
        // The server is alive: it serves a fresh connection, and Stop() returns at once.
        McpBridgeClient fresh;
        Result<bool> fc = fresh.Connect(ep.value, 5000);
        EXPECT_TRUE(fc.Ok());
        if (!fc.Ok()) std::cerr << "  (b) fresh connect: " << fc.error.message << "\n";
        else {
            Result<std::string> r = fresh.Call(R"({"jsonrpc":"2.0","id":9,"method":"ping"})", 5000);
            EXPECT_TRUE(r.Ok());
        }
        const auto t0 = std::chrono::steady_clock::now();
        server.Stop();
        EXPECT_TRUE(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
        EXPECT_FALSE(server.Running());
    }

    // (c) Stale connection: a reply captured for connection N is dropped
    //     after that client vanished; the next client never receives it.
    {
        struct Stale { std::mutex m; std::condition_variable cv; bool release = false; std::atomic<bool> held{false}; };
        auto st = std::make_shared<Stale>();
        auto handler = [st](const JsonValue& msg, const std::shared_ptr<std::atomic<bool>>&, const McpBridgeServer::Reply& reply) {
            std::thread([st, msg, reply]() {
                const JsonValue* id = msg.Find("id");
                const int n = (id && id->IsNumber()) ? static_cast<int>(id->numberVal) : 0;
                std::string text = "FRESH-" + std::to_string(n);
                if (n == 1) {
                    std::unique_lock<std::mutex> lk(st->m);
                    st->held.store(true);
                    st->cv.wait(lk, [st] { return st->release; });
                    text = "STALE-1";
                }
                reply(McpSerializeRpcMessage(BridgeTextReply(msg, text)));
            }).detach();
        };
        McpBridgeServer server;
        EXPECT_TRUE(server.Start(handler, "demo").Ok());
        Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
        EXPECT_TRUE(ep.Ok());
        McpBridgeClient a;
        EXPECT_TRUE(a.Connect(ep.value, 3000).Ok());
        a.SendNotification(J(BridgeCallLine(1).c_str())); // written, never waited for
        for (int i = 0; i < 200 && !st->held.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        EXPECT_TRUE(st->held.load());
        a.Close(); // the client vanishes while its request is still held
        McpBridgeClient b;
        Result<bool> cb = b.Connect(ep.value, 5000);
        EXPECT_TRUE(cb.Ok());
        if (!cb.Ok()) std::cerr << "  (c) B connect: " << cb.error.message << "\n";
        Result<std::string> r2 = b.Call(BridgeCallLine(2), 5000);
        EXPECT_TRUE(r2.Ok() && r2.value.find("FRESH-2") != std::string::npos);
        if (r2.Ok()) std::cerr << "  (c) B first: " << r2.value << "\n";
        {
            std::lock_guard<std::mutex> lk(st->m);
            st->release = true;
        }
        st->cv.notify_all();
        std::this_thread::sleep_for(std::chrono::milliseconds(250)); // the stale reply is issued here
        Result<std::string> r3 = b.Call(BridgeCallLine(3), 5000);
        EXPECT_TRUE(r3.Ok());
        if (r3.Ok()) std::cerr << "  (c) B second: " << r3.value << "\n";
        EXPECT_TRUE(r3.Ok() && r3.value.find("FRESH-3") != std::string::npos);
        EXPECT_TRUE(!r3.Ok() || r3.value.find("STALE") == std::string::npos);
        EXPECT_EQ(server.ConnectionsServed(), 2u);
        b.Close();
        server.Stop();
    }

    // (d) A request whose method is a notification name yields no response
    //     from McpServerHandler; the always-reply handler pattern (reply("")
    //     for non-responses) releases the in-flight slot, so the bridge keeps
    //     serving instead of silently going dead after that request.
    {
        McpToolRegistry registry = McpToolRegistry::Builtin();
        auto serverHandler = std::make_shared<McpServerHandler>(
            [registry]() { return registry.Definitions(); },
            [registry](const std::string& name, const JsonValue& args, const std::shared_ptr<std::atomic<bool>>& cf) {
                McpToolContext ctx;
                ctx.timeline = MakePaperTimeline(6.0);
                ctx.revision = 11;
                ctx.cancelFlag = cf.get();
                return ExecuteMcpToolCall(registry, name, args, ctx, nullptr);
            });
        McpBridgeServer server;
        auto handler = [serverHandler](const JsonValue& msg, const std::shared_ptr<std::atomic<bool>>& cancel, const McpBridgeServer::Reply& reply) {
            std::thread([serverHandler, msg, cancel, reply]() mutable {
                McpServerHandler::Outcome o = serverHandler->HandleMessage(msg, cancel);
                if (o.kind == McpServerHandler::Outcome::Kind::Response) reply(McpSerializeRpcMessage(o.response));
                else reply(""); // never leave the request slot occupied
            }).detach();
        };
        EXPECT_TRUE(server.Start(handler, "demo").Ok());
        Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
        EXPECT_TRUE(ep.Ok());
        McpBridgeClient c;
        EXPECT_TRUE(c.Connect(ep.value, 3000).Ok());
        EXPECT_TRUE(c.Call(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})", 5000).Ok());
        Result<std::string> silent = c.Call(R"({"jsonrpc":"2.0","id":2,"method":"notifications/initialized"})", 500);
        EXPECT_FALSE(silent.Ok());
        EXPECT_TRUE(silent.error.message.rfind(kMcpBridgeErrTimeout, 0) == 0);
        Result<std::string> ping = c.Call(R"({"jsonrpc":"2.0","id":3,"method":"ping"})", 5000);
        EXPECT_TRUE(ping.Ok());
        EXPECT_TRUE(ping.Ok() && ping.value.find("\"id\":3") != std::string::npos && ping.value.find("\"result\"") != std::string::npos);
        // An exception-free executor is not required: a tools/call whose tool
        // is refused still answers and releases the slot as well.
        Result<std::string> unsupported = c.Call(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"timeline_cut","arguments":{"revision":11,"op":"split","clipId":"clip-1","atSec":3.0}}})", 5000);
        EXPECT_TRUE(unsupported.Ok());
        EXPECT_TRUE(unsupported.Ok() && unsupported.value.find("isError") != std::string::npos);
        Result<std::string> ping2 = c.Call(R"({"jsonrpc":"2.0","id":5,"method":"ping"})", 5000);
        EXPECT_TRUE(ping2.Ok() && ping2.value.find("\"id\":5") != std::string::npos);
        c.Close();
        server.Stop();
    }

    // (e) Stop() while a handler is in flight: the cancel flag flips first,
    //     Stop() returns without waiting for the handler, which then sees it.
    {
        struct InFlight { std::shared_ptr<std::atomic<bool>> started = std::make_shared<std::atomic<bool>>(false);
                         std::shared_ptr<std::atomic<bool>> sawCancel = std::make_shared<std::atomic<bool>>(false);
                         std::shared_ptr<std::atomic<bool>> finished = std::make_shared<std::atomic<bool>>(false); };
        auto st = std::make_shared<InFlight>();
        auto handler = [st](const JsonValue& msg, const std::shared_ptr<std::atomic<bool>>& cancel, const McpBridgeServer::Reply& reply) {
            std::thread([st, msg, cancel, reply]() {
                const JsonValue* id = msg.Find("id");
                if (id && id->IsNumber() && id->numberVal == 1.0) {
                    st->started->store(true);
                    for (int i = 0; i < 2000 && !cancel->load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    st->sawCancel->store(cancel->load());
                    reply("");
                    st->finished->store(true);
                    return;
                }
                reply(McpSerializeRpcMessage(BridgeTextReply(msg, "ok")));
            }).detach();
        };
        McpBridgeServer server;
        EXPECT_TRUE(server.Start(handler, "demo").Ok());
        Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
        EXPECT_TRUE(ep.Ok());
        McpBridgeClient c;
        EXPECT_TRUE(c.Connect(ep.value, 3000).Ok());
        c.SendNotification(J(BridgeCallLine(1).c_str()));
        for (int i = 0; i < 300 && !st->started->load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        EXPECT_TRUE(st->started->load());
        const auto t0 = std::chrono::steady_clock::now();
        server.Stop();
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        EXPECT_FALSE(server.Running());
        EXPECT_TRUE(elapsed < std::chrono::seconds(2));
        EXPECT_FALSE(ReadMcpBridgeFile().Ok());
        for (int i = 0; i < 400 && !st->finished->load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        EXPECT_TRUE(st->sawCancel->load());
        EXPECT_TRUE(st->finished->load());
    }

    // (f) Restart state machine. Start() on a running server refuses and
    //     leaves it serving; a Start() that fails after the pipe came up (the
    //     endpoint file cannot be written) tears the pipe down again and the
    //     next Start() succeeds without an intervening Stop(); Stop() on a
    //     stopped server is a no-op. Start() reaps a server thread that has
    //     already exited, which is also the recovery path for a thread that
    //     died on its own (Running() false, thread still joinable) — that
    //     exit cannot be induced black-box, it only follows a pipe error.
    {
        McpBridgeServer server;
        EXPECT_TRUE(server.Start(echoHandler, "demo").Ok());
        ErrorInfo twice = server.Start(echoHandler, "demo");
        EXPECT_FALSE(twice.Ok());
        EXPECT_EQ(twice.code, ErrorCode::InvalidState);
        EXPECT_TRUE(twice.message.find("already running") != std::string::npos);
        EXPECT_TRUE(server.Running());
        Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
        EXPECT_TRUE(ep.Ok());
        McpBridgeClient c;
        EXPECT_TRUE(c.Connect(ep.value, 3000).Ok());
        Result<std::string> r = c.Call(BridgeCallLine(1), 5000);
        EXPECT_TRUE(r.Ok() && r.value.find("ECHO-1") != std::string::npos);
        c.Close();
        server.Stop();
        EXPECT_FALSE(server.Running());
        server.Stop(); // no-op on a stopped server
        EXPECT_FALSE(server.Running());

        // The endpoint file's parent is a regular file: the pipe comes up,
        // WriteMcpBridgeFile fails and Start() stops the thread again.
        const std::filesystem::path profile = std::filesystem::temp_directory_path() / "mortalsc_v015_profile";
        const std::filesystem::path blocker = profile / "mcp-bridge-blocker";
        const std::wstring goodFile = (profile / L"mcp-bridge.json").wstring();
        {
            std::ofstream ofs(blocker, std::ios::binary | std::ios::trunc);
            ofs << "not a directory";
        }
        SetEnvironmentVariableW(L"MORTALSC_MCP_BRIDGE_FILE", (blocker / L"mcp-bridge.json").wstring().c_str());
        ErrorInfo failed = server.Start(echoHandler, "demo");
        SetEnvironmentVariableW(L"MORTALSC_MCP_BRIDGE_FILE", goodFile.c_str());
        std::error_code fec;
        std::filesystem::remove(blocker, fec);
        EXPECT_FALSE(failed.Ok());
        EXPECT_EQ(failed.code, ErrorCode::IoError);
        EXPECT_FALSE(server.Running());
        // Nothing is advertised: the stopped endpoint stays removed.
        EXPECT_FALSE(ReadMcpBridgeFile().Ok());
        // The same object starts again as if it had never run: fresh pipe
        // name, serving, and the usual stop.
        EXPECT_TRUE(server.Start(echoHandler, "demo").Ok());
        EXPECT_TRUE(server.Running());
        Result<McpBridgeEndpoint> ep2 = ReadMcpBridgeFile();
        EXPECT_TRUE(ep2.Ok() && ep2.value.pipeName != ep.value.pipeName);
        McpBridgeClient again;
        EXPECT_TRUE(again.Connect(ep2.value, 3000).Ok());
        Result<std::string> r2 = again.Call(BridgeCallLine(2), 5000);
        EXPECT_TRUE(r2.Ok() && r2.value.find("ECHO-2") != std::string::npos);
        again.Close();
        server.Stop();
        EXPECT_FALSE(server.Running());
        EXPECT_FALSE(ReadMcpBridgeFile().Ok());
    }
}

// ---------------------------------------------------------------------------
// 14. CLI argument quoting (CommandLineToArgvW round trip, prompt template
//     substitution) and mortalsc-mcp.exe with a non-ASCII package path on
//     the real command line
// ---------------------------------------------------------------------------
void TestCliArgsAndUnicodePackagePath() {
    ++g_cases;
    // Every tricky argument survives a round trip through the exact parser a
    // child applies to CreateProcessW's command line.
    auto roundTrip = [&](const std::string& argUtf8) {
        const std::wstring cmd = L"prog.exe " + Utf8ToWide(EscapeWindowsCommandLineArg(argUtf8));
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(cmd.c_str(), &argc);
        const bool ok = argv != nullptr && argc == 2 && std::wstring(argv[1]) == Utf8ToWide(argUtf8);
        if (argv) LocalFree(argv);
        if (!ok) std::cerr << "  round trip failed for: " << argUtf8 << "\n";
        EXPECT_TRUE(ok);
    };
    roundTrip("");
    roundTrip("plain");
    roundTrip("a b");
    roundTrip("say \"hi\"");
    roundTrip("\"quoted whole\"");
    roundTrip("a\\b");
    roundTrip("a\\");
    roundTrip("a\\\\b");
    roundTrip("back\\\"slash");
    roundTrip("trailing\\\\\\\"");
    roundTrip("a\\\\\"b");          // 2 backslashes + quote
    roundTrip("a\\\\\\\"b");        // 3 backslashes + quote
    roundTrip("line1\nline2\ttab & | < > ^ %PATH% ; $(x) `x` '");
    roundTrip("\xE4\xBD\xA0\xE5\xA5\xBD\xEF\xBC\x8C\xE4\xB8\x96\xE7\x95\x8C"); // CJK
    roundTrip("\xE2\x82\xAC \xC3\xA9 \xF0\x9F\x8E\xAC");                        // euro, e-acute, emoji
    // Exact wire forms.
    EXPECT_EQ(EscapeWindowsCommandLineArg(""), std::string("\"\""));
    EXPECT_EQ(EscapeWindowsCommandLineArg("plain"), std::string("\"plain\""));
    EXPECT_EQ(EscapeWindowsCommandLineArg("a b"), std::string("\"a b\""));
    EXPECT_EQ(EscapeWindowsCommandLineArg("a\\b"), std::string("\"a\\b\""));
    EXPECT_EQ(EscapeWindowsCommandLineArg("a\\"), std::string("\"a\\\\\""));
    EXPECT_EQ(EscapeWindowsCommandLineArg("a\\\\") , std::string("\"a\\\\\\\\\""));
    EXPECT_EQ(EscapeWindowsCommandLineArg("a\"b"), std::string("\"a\\\"b\""));
    EXPECT_EQ(EscapeWindowsCommandLineArg("a\\\"b"), "\"a" + std::string(3, '\\') + "\"b\"");
    EXPECT_EQ(EscapeWindowsCommandLineArg("a\\\\\"b"), "\"a" + std::string(5, '\\') + "\"b\"");
    EXPECT_EQ(EscapeWindowsCommandLineArg("a\\\\\\\"b"), "\"a" + std::string(7, '\\') + "\"b\"");

    // Template substitution: ONE quoted argument, single pass, stdin when
    // there is no placeholder.
    std::string out;
    EXPECT_FALSE(SubstitutePromptTemplateArg("agent --read", "x", out));
    EXPECT_EQ(out, std::string("agent --read"));
    EXPECT_FALSE(SubstitutePromptTemplateArg("", "x", out));
    EXPECT_TRUE(out.empty());
    EXPECT_FALSE(SubstitutePromptTemplateArg("agent {promptx}", "x", out));
    EXPECT_EQ(out, std::string("agent {promptx}"));
    EXPECT_TRUE(SubstitutePromptTemplateArg("agent --prompt {prompt}", "a b", out));
    EXPECT_EQ(out, std::string("agent --prompt \"a b\""));
    EXPECT_TRUE(SubstitutePromptTemplateArg("agent --prompt \"{prompt}\" --json", "say \"hi\"", out));
    EXPECT_EQ(out, std::string("agent --prompt " + EscapeWindowsCommandLineArg("say \"hi\"") + " --json"));
    // A prompt that itself contains the placeholder is never substituted twice.
    EXPECT_TRUE(SubstitutePromptTemplateArg("a {prompt} b", "{prompt}", out));
    EXPECT_EQ(out, std::string("a \"{prompt}\" b"));
    // Several placeholders, all replaced in one pass.
    EXPECT_TRUE(SubstitutePromptTemplateArg("{prompt} \"{prompt}\"", "x\\", out));
    EXPECT_EQ(out, std::string("\"x\\\\\" \"x\\\\\""));
    // The quoted form wins over the bare one inside it (no double quoting).
    EXPECT_TRUE(SubstitutePromptTemplateArg("\"{prompt}\"", "y", out));
    EXPECT_EQ(out, std::string("\"y\""));
    // The substituted command line parses back into the original prompt as ONE argument.
    {
        const std::string prompt = "cut at 3 s; then \"delete\" clip-1 \\\\ end {prompt} \xE4\xBD\xA0\xE5\xA5\xBD";
        EXPECT_TRUE(SubstitutePromptTemplateArg("my-agent --prompt \"{prompt}\" --json", prompt, out));
        const std::wstring cmd = Utf8ToWide(out);
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(cmd.c_str(), &argc);
        const bool ok = argv != nullptr && argc == 4 && std::wstring(argv[0]) == L"my-agent" && std::wstring(argv[1]) == L"--prompt" &&
                        std::wstring(argv[2]) == Utf8ToWide(prompt) && std::wstring(argv[3]) == L"--json";
        if (argv) LocalFree(argv);
        EXPECT_TRUE(ok);
        // ... and an injected extra argument can never appear.
        const std::string evil = "x\" --dangerous \"y";
        EXPECT_TRUE(SubstitutePromptTemplateArg("my-agent {prompt}", evil, out));
        const std::wstring cmd2 = Utf8ToWide(out);
        int argc2 = 0;
        LPWSTR* argv2 = CommandLineToArgvW(cmd2.c_str(), &argc2);
        const bool ok2 = argv2 != nullptr && argc2 == 2 && std::wstring(argv2[1]) == Utf8ToWide(evil);
        if (argv2) LocalFree(argv2);
        EXPECT_TRUE(ok2);
    }

    // mortalsc-mcp.exe takes a non-ASCII package path from the real command
    // line (wmain -> UTF-8), on any system locale.
    const std::filesystem::path exe = PathFromUtf8(ExeDirUtf8()) / "mortalsc-mcp.exe";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(exe, ec)) {
        std::cerr << "mortalsc-mcp.exe not found next to the test executable; skipping\n";
        EXPECT_TRUE(false);
        return;
    }
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "mortalsc_v015_cjk_test";
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path pkg = MakePackageDir(root / PathFromUtf8("\xE4\xB8\xAD\xE6\x96\x87\xE5\xB7\xA5\xE7\xA8\x8B \xE7\x9B\xAE\xE5\xBD\x95"));
    EXPECT_TRUE(PathToUtf8(pkg.filename()) == std::string("demo.mortalsc"));
    const std::string pass1 = std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n") +
                              "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"get_project_summary\",\"arguments\":{}}}\n";
    ProcessOutput p = RunProcess(exe, L" serve --package \"" + pkg.wstring() + L"\"", pass1);
    if (p.exitCode != 0u) std::cerr << "  cjk exit=" << p.exitCode << " err=" << p.err << "\n";
    EXPECT_EQ(p.exitCode, 0u);
    const std::vector<std::string> lines = SplitLines(p.out);
    EXPECT_EQ(lines.size(), 2u);
    std::string err;
    JsonValue summary;
    EXPECT_TRUE(lines.size() == 2 && ParseJson(lines[1], summary, &err));
    if (lines.size() == 2) {
        EXPECT_EQ(summary.GetInt("id", 0), 2);
        const JsonValue* sc = summary.Find("result") ? summary.Find("result")->Find("structuredContent") : nullptr;
        EXPECT_TRUE(sc != nullptr);
        if (sc) EXPECT_EQ(sc->GetInt("clipCount", 0), 1);
    }
    // A non-ASCII folder that does not exist is a clean usage error, not a crash.
    ProcessOutput missing = RunProcess(exe, L" serve --package \"" + (root / PathFromUtf8("\xE4\xB8\x8D\xE5\xAD\x98\xE5\x9C\xA8")).wstring() + L"\"", pass1);
    EXPECT_TRUE(missing.exitCode != 0u);
    std::filesystem::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// 15. Bridge incremental review regressions:
//     (a) Oversized handshake payload (no newline, client never reads) is
//         rejected without blocking in FlushFileBuffers; server stays
//         responsive and Stop() returns promptly.
//     (b) Stopping a queued async bridge handler while the server has
//         pipelined requests queued drains via synchronous re-entrant
//         reply("") outside queue->mutex with zero self-deadlock.
//     (c) Concurrent SendCancel() + Connected() vs Close() on McpBridgeClient
//         completes cleanly under writeMutex synchronization.
// ---------------------------------------------------------------------------
void TestBridgeHandshakeOversizedAndQueuedStop() {
    ++g_cases;
    auto echoHandler = [](const JsonValue& msg, const std::shared_ptr<std::atomic<bool>>&, const McpBridgeServer::Reply& reply) {
        const JsonValue* id = msg.Find("id");
        reply(McpSerializeRpcMessage(BridgeTextReply(msg, "OK-" + std::to_string(id && id->IsNumber() ? static_cast<int>(id->numberVal) : 0))));
    };

    // (a) Oversized handshake from a raw pipe client that never reads.
    {
        McpBridgeServer server;
        EXPECT_TRUE(server.Start(echoHandler, "demo").Ok());
        Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
        EXPECT_TRUE(ep.Ok());

        auto sendOversizedHandshake = [&](size_t bytesToWrite) {
            const std::wstring wpipe = Utf8ToWide(ep.value.pipeName);
            HANDLE h = CreateFileW(wpipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            std::string chunk(8192, 'A'); // no newline
            size_t total = 0;
            while (total < bytesToWrite) {
                DWORD written = 0;
                const DWORD toWrite = static_cast<DWORD>(std::min(chunk.size(), bytesToWrite - total));
                if (!WriteFile(h, chunk.data(), toWrite, &written, nullptr) || written == 0) break;
                total += written;
            }
            // Deliberately keep handle open briefly without reading to prove
            // the server never hangs in FlushFileBuffers waiting on us.
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            CloseHandle(h);
            return total > 0;
        };

        std::atomic<bool> attackerWrote{false};
        const auto t0 = std::chrono::steady_clock::now();
        std::thread attacker([&]() { attackerWrote.store(sendOversizedHandshake(256u * 1024u)); });
        attacker.join();
        for (int i = 0; i < 100 && server.RejectedConnections() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(attackerWrote.load());
        EXPECT_TRUE(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));
        EXPECT_EQ(server.ConnectionsServed(), 0u);
        EXPECT_TRUE(server.RejectedConnections() >= 1u);

        // A legitimate client connects right after and completes a round trip.
        McpBridgeClient good;
        Result<bool> conn = good.Connect(ep.value, 3000);
        EXPECT_TRUE(conn.Ok());
        if (conn.Ok()) {
            Result<std::string> r = good.Call(BridgeCallLine(7), 3000);
            EXPECT_TRUE(r.Ok() && r.value.find("OK-7") != std::string::npos);
            good.Close();
        }

        // Stop() also returns promptly even while a second oversized handshake
        // client is actively streaming without reading.
        std::atomic<bool> secondConnected{false};
        std::thread attacker2([&]() {
            const std::wstring wpipe = Utf8ToWide(ep.value.pipeName);
            HANDLE h = CreateFileW(wpipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) return;
            secondConnected.store(true);
            std::string chunk(8192, 'B');
            for (int i = 0; i < 128; ++i) {
                DWORD written = 0;
                if (!WriteFile(h, chunk.data(), static_cast<DWORD>(chunk.size()), &written, nullptr) || written == 0) break;
            }
            CloseHandle(h);
        });
        for (int i = 0; i < 200 && !secondConnected.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const auto stopStart = std::chrono::steady_clock::now();
        server.Stop();
        const auto stopElapsed = std::chrono::steady_clock::now() - stopStart;
        if (attacker2.joinable()) attacker2.join();
        EXPECT_FALSE(server.Running());
        EXPECT_TRUE(stopElapsed < std::chrono::seconds(3));
    }

    // (b) Queued requests during stop, through the PRODUCTION queue code
    //     (MakeBridgeQueueHandler / RunBridgeQueueWorker / StopBridgeQueue /
    //     JoinBridgeQueueWorker from mcp_bridge_queue.h — exactly what the
    //     editor's assistant bridge runs). #1 is held by the worker until it is
    //     cancelled, #2..#5 wait in McpBridgeServer's queue; after
    //     StopBridgeQueue() every one of them is answered with "" through the
    //     re-entering handler (outside queue->mutex) and the server's single
    //     in-flight slot is free again: a 6th request is still dispatched.
    //     Every wait below is a bounded condition-variable wait.
    {
        struct Stats {
            std::mutex mutex;
            std::condition_variable cv;
            int served = 0;      // requests the worker took (serve entered)
            int dispatched = 0;  // requests the server handed to the handler
        };
        auto stats = std::make_shared<Stats>();
        auto queue = std::make_shared<McpBridgeQueue>();
        auto inner = MakeBridgeQueueHandler(queue);
        auto bridgeHandler = [inner, stats](const JsonValue& msg, const std::shared_ptr<std::atomic<bool>>& cancel,
                                            const McpBridgeServer::Reply& reply) {
            inner(msg, cancel, reply);
            std::lock_guard<std::mutex> lk(stats->mutex);
            ++stats->dispatched;
            stats->cv.notify_all();
        };
        auto waitFor = [&](int served, int dispatched, const char* what) {
            std::unique_lock<std::mutex> lk(stats->mutex);
            const bool ok = stats->cv.wait_for(lk, std::chrono::seconds(3), [&] { return stats->served >= served && stats->dispatched >= dispatched; });
            Check(ok, what, __FILE__, __LINE__);
            return ok;
        };

        McpBridgeServer server;
        EXPECT_TRUE(server.Start(bridgeHandler, "demo").Ok());
        Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
        EXPECT_TRUE(ep.Ok());

        std::thread worker([queue, stats]() {
            RunBridgeQueueWorker(
                queue,
                [stats](const JsonValue& msg, const std::shared_ptr<std::atomic<bool>>& cancel) -> std::string {
                    {
                        std::lock_guard<std::mutex> lk(stats->mutex);
                        ++stats->served;
                    }
                    stats->cv.notify_all();
                    // Hold the request until stop cancels it (a real tool polls its flag).
                    for (int i = 0; i < 600 && !cancel->load(); ++i) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                    return McpSerializeRpcMessage(BridgeTextReply(msg, "OK"));
                },
                [](const std::string&) {});
        });

        McpBridgeClient client;
        EXPECT_TRUE(client.Connect(ep.value, 3000).Ok());
        // Pipeline 5 requests: #1 enters the worker, #2..#5 wait in McpBridgeServer's queue.
        for (int id = 1; id <= 5; ++id) {
            client.SendNotification(J(BridgeCallLine(id).c_str()));
        }
        waitFor(1, 1, "the bridge worker took request #1");

        // Stop the queue BEFORE stopping the server (exact StopAssistantBridge order).
        const auto t0 = std::chrono::steady_clock::now();
        StopBridgeQueue(queue);
        const bool joined = JoinBridgeQueueWorker(worker, queue, std::chrono::milliseconds(3000));
        const auto drainElapsed = std::chrono::steady_clock::now() - t0;
        EXPECT_TRUE(joined);
        EXPECT_TRUE(drainElapsed < std::chrono::seconds(3));
        // The worker's reply for #1 re-entered the handler for #2..#5: each was
        // answered at once with "" (never executed), so the server's in-flight
        // slot is free again and nothing is left behind.
        waitFor(1, 5, "requests #2..#5 were answered through the re-entering handler");
        EXPECT_EQ(stats->served, 1);
        {
            std::lock_guard<std::mutex> lk(queue->mutex);
            EXPECT_TRUE(queue->done);
            EXPECT_TRUE(queue->stop);
            EXPECT_TRUE(queue->items.empty());
            EXPECT_TRUE(queue->current == nullptr);
        }
        // A 6th request is still dispatched (and dropped by the stopped queue)
        // instead of jamming behind an unanswered one.
        client.SendNotification(J(BridgeCallLine(6).c_str()));
        waitFor(1, 6, "the server's in-flight slot was released for every stopped request");
        {
            std::lock_guard<std::mutex> lk(stats->mutex);
            EXPECT_EQ(stats->dispatched, 6);
        }
        client.Close();
        server.Stop();
        EXPECT_FALSE(server.Running());
    }

    // (c) Stress smoke (timing-dependent, not a correctness proof): concurrent
    //     SendCancel / Connected vs Close on McpBridgeClient must not deadlock or
    //     crash; the handle race itself is covered by the client code review.
    {
        McpBridgeServer server;
        EXPECT_TRUE(server.Start(echoHandler, "demo").Ok());
        Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
        EXPECT_TRUE(ep.Ok());
        for (int iter = 0; iter < 12; ++iter) {
            McpBridgeClient client;
            EXPECT_TRUE(client.Connect(ep.value, 3000).Ok());
            std::atomic<bool> go{false};
            std::thread canceler([&]() {
                while (!go.load()) std::this_thread::yield();
                for (int k = 0; k < 20; ++k) {
                    (void)client.Connected();
                    client.SendCancel(JsonValue::MakeNumber(k + 1));
                }
            });
            go.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            client.Close();
            canceler.join();
            EXPECT_FALSE(client.Connected());
        }
        server.Stop();
        EXPECT_FALSE(server.Running());
    }
}

// ---------------------------------------------------------------------------
// 15b. Review P2-1 / P2-2: a client that stops reading can never pin the
//     server thread or Stop(). A rejected handshake (wrong token / empty line /
//     invalid JSON) is answered but never flushed; every reply write is
//     bounded and runs outside the connection mutex; Stop() cancels the pipe
//     I/O before a time-bounded join. Every wait is bounded: a regression
//     fails instead of hanging.
// ---------------------------------------------------------------------------
void TestBridgeUnreadableClientStop() {
    ++g_cases;
    auto echoHandler = [](const JsonValue& msg, const std::shared_ptr<std::atomic<bool>>&, const McpBridgeServer::Reply& reply) {
        const JsonValue* id = msg.Find("id");
        reply(McpSerializeRpcMessage(BridgeTextReply(msg, "OK-" + std::to_string(id && id->IsNumber() ? static_cast<int>(id->numberVal) : 0))));
    };
    struct RawPipe {
        HANDLE h = INVALID_HANDLE_VALUE;
        RawPipe() = default;
        explicit RawPipe(HANDLE x) : h(x) {}
        RawPipe(const RawPipe&) = delete;
        RawPipe& operator=(const RawPipe&) = delete;
        RawPipe(RawPipe&& o) noexcept : h(o.h) { o.h = INVALID_HANDLE_VALUE; }
        ~RawPipe() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    };
    auto openRaw = [&](const McpBridgeEndpoint& ep, DWORD flags) {
        return RawPipe(CreateFileW(Utf8ToWide(ep.pipeName).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, flags, nullptr));
    };
    auto writeSync = [&](HANDLE h, const std::string& data) {
        DWORD written = 0;
        return WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size();
    };
    // Overlapped write with a bound (a flooded pipe blocks the writer).
    auto writeBounded = [&](HANDLE h, const std::string& data, DWORD timeoutMs) {
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ev) return false;
        OVERLAPPED ov{};
        ov.hEvent = ev;
        DWORD written = 0;
        bool done = false;
        if (WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, &ov)) {
            done = GetOverlappedResult(h, &ov, &written, FALSE) && written == data.size();
        } else if (GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ev, timeoutMs) == WAIT_OBJECT_0) {
                done = GetOverlappedResult(h, &ov, &written, FALSE) && written == data.size();
            } else {
                CancelIoEx(h, &ov);
                DWORD ignored = 0;
                GetOverlappedResult(h, &ov, &ignored, TRUE);
            }
        }
        CloseHandle(ev);
        return done;
    };
    auto readBounded = [&](HANDLE h, std::string& out, DWORD timeoutMs) {
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ev) return false;
        OVERLAPPED ov{};
        ov.hEvent = ev;
        char buf[1024];
        DWORD got = 0;
        bool done = false;
        if (ReadFile(h, buf, sizeof(buf), &got, &ov)) {
            done = true;
        } else if (GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ev, timeoutMs) == WAIT_OBJECT_0) {
                done = GetOverlappedResult(h, &ov, &got, FALSE);
            } else {
                CancelIoEx(h, &ov);
                DWORD ignored = 0;
                GetOverlappedResult(h, &ov, &ignored, TRUE);
            }
        }
        if (done && got > 0) out.assign(buf, got);
        CloseHandle(ev);
        return done;
    };
    // Bounded poll for a server counter (the server exposes no CV for it).
    auto waitRejected = [&](McpBridgeServer& server) {
        for (int i = 0; i < 300 && server.RejectedConnections() < 1; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return server.RejectedConnections() >= 1;
    };

    // (a) Rejected handshakes from a raw client that never reads and keeps its
    //     end open: the AUTH_FAILED answer is written (bounded), the server
    //     thread does NOT wait in FlushFileBuffers, a legitimate client still
    //     completes a round trip, and Stop() returns promptly.
    struct Scenario { const char* name; std::string line; };
    const Scenario scenarios[] = {
        {"wrong token", "{\"type\":\"hello\",\"token\":\"" + std::string(64, '0') + "\",\"protocol\":1}\n"},
        {"empty line", "\n"},
        {"invalid JSON", "{not json}\n"},
    };
    for (const Scenario& sc : scenarios) {
        McpBridgeServer server;
        EXPECT_TRUE(server.Start(echoHandler, "demo").Ok());
        Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
        EXPECT_TRUE(ep.Ok());
        RawPipe raw = openRaw(ep.value, 0);
        EXPECT_TRUE(raw.h != INVALID_HANDLE_VALUE);
        EXPECT_TRUE(writeSync(raw.h, sc.line));
        EXPECT_TRUE(waitRejected(server));
        EXPECT_EQ(server.ConnectionsServed(), 0u);
        // The server thread is free: a legitimate client gets a full round trip
        // while the rejected client still holds its end open without reading.
        McpBridgeClient good;
        Result<bool> conn = good.Connect(ep.value, 3000);
        EXPECT_TRUE(conn.Ok());
        if (conn.Ok()) {
            Result<std::string> r = good.Call(BridgeCallLine(1), 3000);
            EXPECT_TRUE(r.Ok() && r.value.find("OK-1") != std::string::npos);
            good.Close();
        }
        const auto t0 = std::chrono::steady_clock::now();
        server.Stop();
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        EXPECT_FALSE(server.Running());
        EXPECT_TRUE(elapsed < std::chrono::seconds(3));
        // The same object starts again and serves normally.
        EXPECT_TRUE(server.Start(echoHandler, "demo").Ok());
        Result<McpBridgeEndpoint> ep2 = ReadMcpBridgeFile();
        EXPECT_TRUE(ep2.Ok() && ep2.value.pipeName != ep.value.pipeName);
        McpBridgeClient again;
        EXPECT_TRUE(again.Connect(ep2.value, 3000).Ok());
        Result<std::string> r2 = again.Call(BridgeCallLine(2), 3000);
        EXPECT_TRUE(r2.Ok() && r2.value.find("OK-2") != std::string::npos);
        again.Close();
        server.Stop();
        EXPECT_FALSE(server.Running());
    }

    // (b) An AUTHENTICATED client that floods requests without reading: the
    //     replies fill the pipe and the server's reply write blocks — outside
    //     the connection mutex, bounded, and cancelled by Stop(), which
    //     returns promptly.
    {
        McpBridgeServer server;
        EXPECT_TRUE(server.Start(echoHandler, "demo").Ok());
        Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
        EXPECT_TRUE(ep.Ok());
        RawPipe raw = openRaw(ep.value, FILE_FLAG_OVERLAPPED);
        EXPECT_TRUE(raw.h != INVALID_HANDLE_VALUE);
        const std::string hello = "{\"type\":\"hello\",\"token\":\"" + ep.value.token + "\",\"protocol\":1}\n";
        EXPECT_TRUE(writeBounded(raw.h, hello, 3000));
        std::string answer;
        EXPECT_TRUE(readBounded(raw.h, answer, 3000));
        EXPECT_TRUE(answer.find("\"ok\"") != std::string::npos);
        for (int i = 0; i < 100 && server.ConnectionsServed() < 1; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_EQ(server.ConnectionsServed(), 1u);

        // Flood from a thread: once the server's reply write blocks it stops
        // reading, so our writes block too (bounded, cancelled after 1 s).
        std::atomic<bool> stopFlood{false};
        std::atomic<int> sent{0};
        std::thread flooder([&]() {
            const std::string line = BridgeCallLine(1) + "\n";
            while (!stopFlood.load()) {
                if (!writeBounded(raw.h, line, 1000)) break;
                sent.fetch_add(1);
            }
        });
        // Server -> client direction nearly full: the server wrote replies we
        // never read, so its next reply write is pending on a full buffer.
        DWORD avail = 0;
        for (int i = 0; i < 300; ++i) {
            if (PeekNamedPipe(raw.h, nullptr, 0, nullptr, &avail, nullptr) && avail > 60u * 1024u) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(avail > 60u * 1024u);
        stopFlood.store(true);
        const auto t0 = std::chrono::steady_clock::now();
        server.Stop();
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        EXPECT_FALSE(server.Running());
        EXPECT_TRUE(elapsed < std::chrono::seconds(3));
        if (flooder.joinable()) flooder.join(); // the pipe is gone: its blocked write failed
        EXPECT_TRUE(sent.load() > 100);
        // Fresh start on the same object still serves.
        EXPECT_TRUE(server.Start(echoHandler, "demo").Ok());
        Result<McpBridgeEndpoint> ep2 = ReadMcpBridgeFile();
        EXPECT_TRUE(ep2.Ok());
        McpBridgeClient again;
        EXPECT_TRUE(again.Connect(ep2.value, 3000).Ok());
        Result<std::string> r2 = again.Call(BridgeCallLine(3), 3000);
        EXPECT_TRUE(r2.Ok() && r2.value.find("OK-3") != std::string::npos);
        again.Close();
        server.Stop();
        EXPECT_FALSE(server.Running());
    }
}

// ---------------------------------------------------------------------------
// 16. HTML motion tools (the v0.14 track through the v0.15 MCP surface):
//     html_motion_read, edit_html_motion add / update / remove, revision
//     lock, undo round, schema 7 round trip and the image copy transaction
// ---------------------------------------------------------------------------
void TestHtmlMotionTools() {
    ++g_cases;
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "mortalsc_v015_html_test";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::filesystem::path pkg = MakePackageDir(root, 6.0);
    const std::filesystem::path imageDir = pkg / "html-motion";
    const std::string pkgUtf8 = PathToUtf8(pkg);
    McpToolRegistry registry = McpToolRegistry::Builtin();
    int applies = 0;
    McpApplyFn accept = [&](EditTimeline next, const std::string&) {
        ++applies;
        return Result<EditTimeline>::Success(std::move(next));
    };
    McpApplyFn reject = [](EditTimeline, const std::string&) {
        return Result<EditTimeline>::Failure(ErrorCode::InvalidState, "REVISION_CONFLICT: test");
    };
    const EditTimeline paper = MakePaperTimeline(6.0);

    // Read on an empty track: counts 0, catalogue present, nothing staged, readOnly.
    {
        McpToolContext ctx = PaperContext(paper, 7);
        McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolHtmlMotionRead, J(R"({})"), ctx, accept);
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(r.structured.GetInt("revision", 0), 7);
        EXPECT_EQ(r.structured.GetInt("schemaVersion", 0), kCurrentEditTimelineSchemaVersion);
        EXPECT_EQ(r.structured.GetInt("maxOverlayTracks", 0), kHtmlMotionMaxOverlayTracks);
        EXPECT_EQ(r.structured.GetInt("overlayCount", -1), 0);
        EXPECT_EQ(r.structured.GetInt("transitionCount", -1), 0);
        EXPECT_EQ(r.structured.Find("overlays")->arrayVal.size(), 0u);
        EXPECT_EQ(r.structured.Find("transitions")->arrayVal.size(), 0u);
        EXPECT_FALSE(r.structured.GetBool("persisted", true));
        EXPECT_FALSE(ctx.hasStaged);
        EXPECT_EQ(applies, 0);
        EXPECT_TRUE(r.text.find("0 overlay(s)") != std::string::npos);
        EXPECT_TRUE(r.text.find("4 templates") != std::string::npos);
        // Catalogue: every template with its declared parameters / elements and caps.
        const JsonValue* tpls = r.structured.Find("templates");
        EXPECT_TRUE(tpls && tpls->IsArray());
        EXPECT_EQ(tpls->arrayVal.size(), HtmlMotionTemplateCount());
        std::set<std::string> ids;
        for (const JsonValue& t : tpls->arrayVal) {
            ids.insert(t.GetString("id"));
            EXPECT_FALSE(t.GetString("name").empty());
            EXPECT_TRUE(t.Find("params") && t.Find("params")->IsArray());
            EXPECT_TRUE(t.Find("elements") && t.Find("elements")->IsArray());
            EXPECT_TRUE(t.GetNumber("maxDurationSec") >= t.GetNumber("defaultDurationSec"));
            EXPECT_TRUE(t.GetBool("hasCameraSlot", false));
            // The image slot flag matches the declared element types (drives write validation).
            bool sawImage = false;
            for (const JsonValue& e : t.Find("elements")->arrayVal) if (e.GetString("type") == "image") sawImage = true;
            EXPECT_EQ(sawImage, t.GetBool("hasImageSlot", false));
            for (const JsonValue& p : t.Find("params")->arrayVal) {
                EXPECT_TRUE(p.GetString("type") == "text" || p.GetString("type") == "color" || p.GetString("type") == "lines" || p.GetString("type") == "code");
                EXPECT_FALSE(p.GetString("name").empty());
            }
        }
        EXPECT_EQ(ids, std::set<std::string>({"chapter-opener", "bullet-list", "code-explainer", "ending-follow"}));
        // includeTemplates=false omits the catalogue.
        McpToolContext ctx2 = PaperContext(paper, 7);
        McpToolResult r2 = registry.Call(mcp::kToolHtmlMotionRead, J(R"({"includeTemplates":false})"), ctx2);
        EXPECT_TRUE(r2.ok);
        EXPECT_TRUE(r2.structured.Find("templates") == nullptr);
        EXPECT_EQ(r2.structured.GetInt("overlayCount", -1), 0);
        // A clipId that matches nothing is NOT_FOUND, never an empty success.
        McpToolContext ctx3 = PaperContext(paper, 7);
        McpToolResult r3 = registry.Call(mcp::kToolHtmlMotionRead, J(R"({"clipId":"hclip-1"})"), ctx3);
        EXPECT_FALSE(r3.ok);
        EXPECT_EQ(r3.errorCode, std::string(mcp::kErrNotFound));
        // Registry annotations: read tool readOnly, write tool not.
        for (const McpToolDefinition& d : registry.Definitions()) {
            if (d.name == mcp::kToolHtmlMotionRead) EXPECT_TRUE(d.readOnly);
            if (d.name == mcp::kToolEditHtmlMotion) EXPECT_FALSE(d.readOnly);
        }
        EXPECT_TRUE(registry.Has(mcp::kToolHtmlMotionRead));
        EXPECT_TRUE(registry.Has(mcp::kToolEditHtmlMotion));
    }

    // A host that adopts every committed state (like the editor / standalone server).
    EditTimeline cur = paper;
    auto wargs = [&](const char* json, const std::string& clipId = {}) {
        JsonValue a = J(json);
        a["revision"] = JsonValue::MakeNumber(7.0);
        if (!clipId.empty()) a["clipId"] = JsonValue::MakeString(clipId);
        return a;
    };
    auto call = [&](const JsonValue& args, const McpApplyFn& fn) {
        McpToolContext ctx = PaperContext(cur, 7);
        ctx.packageDirUtf8 = pkgUtf8;
        McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion, args, ctx, fn);
        if (r.ok) cur = ctx.timeline;
        return r;
    };

    // add_overlay on lane 1 with parameter overrides, two element edits, fades and a label.
    McpToolResult add = call(wargs(R"({"op":"add_overlay","template":"bullet-list","atSec":1.0,"durationSec":2.0,"track":1,"opacity":0.8,"fadeInSec":0.5,"fadeOutSec":0.25,"label":"要点","params":{"title":"要点"},"elements":[{"elementId":"title","offsetX":0.1,"fontWeight":700},{"elementId":"badge-2","hidden":true}]})"), accept);
    EXPECT_TRUE(add.ok);
    if (!add.ok) std::cerr << "  add_overlay: " << add.errorMessage << "\n";
    EXPECT_TRUE(add.structured.GetBool("persisted", false));
    EXPECT_EQ(add.structured.GetString("op"), std::string("add_overlay"));
    EXPECT_EQ(add.structured.GetString("kind"), std::string("overlay"));
    EXPECT_EQ(add.structured.GetString("template"), std::string("bullet-list"));
    EXPECT_EQ(add.structured.GetInt("overlayCount", 0), 1);
    EXPECT_EQ(add.structured.GetInt("transitionCount", -1), 0);
    EXPECT_EQ(add.structured.GetInt("clipCount", 0), 1); // main track untouched
    EXPECT_EQ(add.structured.GetInt("track", -1), 1);
    EXPECT_EQ(add.structured.GetInt("paramCount", 0), 1);
    EXPECT_EQ(add.structured.GetInt("editCount", 0), 2);
    EXPECT_FALSE(add.structured.GetBool("cameraSlot", true));
    EXPECT_NEAR(add.structured.GetNumber("startSec"), 1.0, 1e-9);
    EXPECT_NEAR(add.structured.GetNumber("endSec"), 3.0, 1e-9);
    EXPECT_TRUE(add.text.find("html motion add_overlay ok") != std::string::npos);
    EXPECT_TRUE(add.text.find("bullet-list") != std::string::npos);
    EXPECT_TRUE(add.text.find(" -> revision") == std::string::npos); // only the host annotates the revision
    const std::string overlayId = add.structured.GetString("clipId");
    EXPECT_TRUE(overlayId.rfind("hclip-", 0) == 0);
    EXPECT_EQ(applies, 1);
    EXPECT_EQ(cur.htmlMotion.overlays.size(), 1u);
    EXPECT_EQ(paper.htmlMotion.overlays.size(), 0u); // purity: the caller's timeline is untouched
    if (const HtmlMotionClip* o = cur.htmlMotion.Find(overlayId)) {
        EXPECT_EQ(o->track, 1);
        EXPECT_EQ(o->start100ns, 1 * kSec);
        EXPECT_EQ(o->duration100ns, 2 * kSec);
        EXPECT_NEAR(o->opacity, 0.8, 1e-9);
        EXPECT_EQ(o->fadeIn100ns, 500 * kMs);
        EXPECT_EQ(o->fadeOut100ns, 250 * kMs);
        EXPECT_EQ(o->label, std::string("要点"));
        EXPECT_EQ(o->data.templateId, std::string("bullet-list"));
        EXPECT_EQ(o->data.params.size(), 1u);
        EXPECT_EQ(o->data.params.at("title"), std::string("要点"));
        EXPECT_FALSE(o->data.showCameraSlot);
        EXPECT_EQ(o->data.edits.size(), 2u);
        const MotionElementEdit* title = o->data.FindEdit("title");
        EXPECT_TRUE(title != nullptr);
        if (title) {
            EXPECT_NEAR(title->offsetX, 0.1, 1e-12);
            EXPECT_EQ(title->fontWeight, 700);
            EXPECT_FALSE(title->hidden);
        }
        const MotionElementEdit* badge = o->data.FindEdit("badge-2");
        EXPECT_TRUE(badge != nullptr && badge->hidden);
    }

    // add_overlay without `track`: the lowest free lane at that time (0), the
    // template default duration and the editor's fade defaults; camera slot +
    // audio properties go through the clip data validation.
    McpToolResult add2 = call(wargs(R"({"op":"add_overlay","template":"chapter-opener","atSec":1.5,"params":{"number":"02","title":"第二章"},"showCameraSlot":true,"slotRect":{"left":0.1,"top":0.1,"width":0.3,"height":0.3},"slotCornerRadius":0.5,"audioMuted":true,"audioGain":0.5})"), accept);
    EXPECT_TRUE(add2.ok);
    if (!add2.ok) std::cerr << "  add_overlay 2: " << add2.errorMessage << "\n";
    EXPECT_EQ(add2.structured.GetInt("track", -1), 0);
    EXPECT_EQ(add2.structured.GetInt("overlayCount", 0), 2);
    EXPECT_EQ(add2.structured.GetInt("paramCount", 0), 2);
    EXPECT_EQ(add2.structured.GetInt("editCount", -1), 0);
    EXPECT_TRUE(add2.structured.GetBool("cameraSlot", false));
    EXPECT_TRUE(add2.structured.GetBool("audioMuted", false));
    EXPECT_NEAR(add2.structured.GetNumber("endSec"), 5.5, 1e-9); // 1.5 s + 4 s template default
    const std::string openerId = add2.structured.GetString("clipId");
    EXPECT_TRUE(openerId != overlayId);
    if (const HtmlMotionClip* o = cur.htmlMotion.Find(openerId)) {
        EXPECT_EQ(o->track, 0);
        EXPECT_EQ(o->duration100ns, 4 * kSec);
        EXPECT_EQ(o->fadeIn100ns, kHtmlMotionDefaultFade100ns);
        EXPECT_EQ(o->fadeOut100ns, kHtmlMotionDefaultFade100ns);
        EXPECT_TRUE(o->data.showCameraSlot);
        EXPECT_NEAR(o->data.cameraSlotRect.left, 0.1, 1e-12);
        EXPECT_NEAR(o->data.cameraSlotRect.top, 0.1, 1e-12);
        EXPECT_NEAR(o->data.cameraSlotRect.width, 0.3, 1e-12);
        EXPECT_NEAR(o->data.cameraSlotRect.height, 0.3, 1e-12);
        EXPECT_NEAR(o->data.slotCornerRadius, 0.5, 1e-12);
        EXPECT_TRUE(o->data.audioMuted);
        EXPECT_NEAR(o->data.audioGain, 0.5, 1e-12);
        EXPECT_EQ(o->data.params.at("number"), std::string("02"));
        EXPECT_EQ(o->data.params.at("title"), std::string("第二章"));
        EXPECT_TRUE(o->label.empty());
    }
    EXPECT_EQ(applies, 2);

    // html_motion_read lists both cards with the stored state; clipId filters the listing.
    {
        McpToolContext ctx = PaperContext(cur, 7);
        McpToolResult r = registry.Call(mcp::kToolHtmlMotionRead, J(R"({"includeTemplates":false})"), ctx);
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(r.structured.GetInt("overlayCount", -1), 2);
        EXPECT_EQ(r.structured.GetInt("transitionCount", -1), 0);
        EXPECT_EQ(r.structured.Find("overlays")->arrayVal.size(), 2u);
        EXPECT_EQ(r.structured.Find("transitions")->arrayVal.size(), 0u);
        EXPECT_TRUE(r.structured.Find("templates") == nullptr);
        EXPECT_EQ(r.structured.Find("overlays")->arrayVal[0].GetString("id"), openerId); // sorted by (track, start)
        const JsonValue& o1 = r.structured.Find("overlays")->arrayVal[1];
        EXPECT_EQ(o1.GetString("id"), overlayId);
        EXPECT_EQ(o1.GetString("kind"), std::string("overlay"));
        EXPECT_EQ(o1.GetString("template"), std::string("bullet-list"));
        EXPECT_EQ(o1.GetString("templateName"), std::string("要点列表卡"));
        EXPECT_EQ(o1.GetInt("track", -1), 1);
        EXPECT_NEAR(o1.GetNumber("startSec"), 1.0, 1e-9);
        EXPECT_NEAR(o1.GetNumber("endSec"), 3.0, 1e-9);
        EXPECT_NEAR(o1.GetNumber("durationSec"), 2.0, 1e-9);
        EXPECT_NEAR(o1.GetNumber("opacity"), 0.8, 1e-9);
        EXPECT_NEAR(o1.GetNumber("fadeInSec"), 0.5, 1e-9);
        EXPECT_NEAR(o1.GetNumber("fadeOutSec"), 0.25, 1e-9);
        EXPECT_EQ(o1.GetString("label"), std::string("要点"));
        EXPECT_EQ(o1.Find("params")->GetString("title"), std::string("要点"));
        EXPECT_TRUE(o1.Find("params")->Find("items") == nullptr); // defaults are not reported as overrides
        EXPECT_EQ(o1.Find("edits")->arrayVal.size(), 2u);
        EXPECT_EQ(o1.Find("edits")->arrayVal[0].GetString("elementId"), std::string("badge-2"));
        EXPECT_TRUE(o1.Find("edits")->arrayVal[0].GetBool("hidden", false));
        EXPECT_EQ(o1.Find("edits")->arrayVal[1].GetString("elementId"), std::string("title"));
        EXPECT_NEAR(o1.Find("edits")->arrayVal[1].GetNumber("offsetX"), 0.1, 1e-12);
        EXPECT_EQ(o1.Find("edits")->arrayVal[1].GetInt("fontWeight", 0), 700);
        EXPECT_FALSE(o1.Find("cameraSlot")->GetBool("show", true));
        EXPECT_FALSE(o1.Find("audio")->GetBool("muted", true));
        JsonValue filter = J(R"({"includeTemplates":false})");
        filter["clipId"] = JsonValue::MakeString(openerId);
        McpToolContext ctx2 = PaperContext(cur, 7);
        McpToolResult only = registry.Call(mcp::kToolHtmlMotionRead, filter, ctx2);
        EXPECT_TRUE(only.ok);
        EXPECT_EQ(only.structured.Find("overlays")->arrayVal.size(), 1u);
        EXPECT_EQ(only.structured.Find("overlays")->arrayVal[0].GetString("id"), openerId);
        EXPECT_TRUE(only.structured.Find("overlays")->arrayVal[0].Find("cameraSlot")->GetBool("show", false));
        EXPECT_EQ(only.structured.GetInt("overlayCount", -1), 2); // totals stay global
    }

    // update: partial — only the supplied properties change (duration, lane, fades kept).
    McpToolResult up = call(wargs(R"({"op":"update","atSec":2.0,"opacity":0.5,"params":{"title":"新标题"},"elements":[{"elementId":"title","color":"#FF0000"}],"audioMuted":true,"audioGain":1.5,"label":"要点（改）"})", overlayId), accept);
    EXPECT_TRUE(up.ok);
    if (!up.ok) std::cerr << "  update: " << up.errorMessage << "\n";
    EXPECT_EQ(up.structured.GetString("op"), std::string("update"));
    EXPECT_EQ(up.structured.GetString("kind"), std::string("overlay"));
    EXPECT_EQ(up.structured.GetString("clipId"), overlayId);
    EXPECT_EQ(up.structured.GetInt("overlayCount", 0), 2);
    EXPECT_NEAR(up.structured.GetNumber("startSec"), 2.0, 1e-9);
    EXPECT_NEAR(up.structured.GetNumber("endSec"), 4.0, 1e-9);
    EXPECT_EQ(up.structured.GetInt("track", -1), 1);
    EXPECT_TRUE(up.structured.GetBool("audioMuted", false));
    EXPECT_EQ(applies, 3);
    if (const HtmlMotionClip* o = cur.htmlMotion.Find(overlayId)) {
        EXPECT_EQ(o->start100ns, 2 * kSec);
        EXPECT_EQ(o->duration100ns, 2 * kSec);
        EXPECT_EQ(o->track, 1);
        EXPECT_NEAR(o->opacity, 0.5, 1e-9);
        EXPECT_EQ(o->fadeIn100ns, 500 * kMs);
        EXPECT_EQ(o->fadeOut100ns, 250 * kMs);
        EXPECT_EQ(o->label, std::string("要点（改）"));
        EXPECT_EQ(o->data.params.at("title"), std::string("新标题"));
        EXPECT_TRUE(o->data.audioMuted);
        EXPECT_NEAR(o->data.audioGain, 1.5, 1e-12);
        EXPECT_EQ(o->data.edits.size(), 2u);
        const MotionElementEdit* title = o->data.FindEdit("title");
        EXPECT_TRUE(title != nullptr);
        if (title) {
            EXPECT_EQ(title->color, std::string("#FF0000"));
            EXPECT_NEAR(title->offsetX, 0.1, 1e-12); // kept
            EXPECT_EQ(title->fontWeight, 700);       // kept
        }
        EXPECT_TRUE(o->data.FindEdit("badge-2") != nullptr);
    }
    // Move the card to the other lane and re-time it.
    McpToolResult move = call(wargs(R"({"op":"update","track":0,"durationSec":1.0})", overlayId), accept);
    EXPECT_TRUE(move.ok);
    EXPECT_EQ(move.structured.GetInt("track", -1), 0);
    EXPECT_NEAR(move.structured.GetNumber("endSec"), 3.0, 1e-9);
    EXPECT_EQ(applies, 4);
    if (const HtmlMotionClip* o = cur.htmlMotion.Find(overlayId)) {
        EXPECT_EQ(o->track, 0);
        EXPECT_EQ(o->duration100ns, 1 * kSec);
        EXPECT_NEAR(o->opacity, 0.5, 1e-9);
    }
    // Restoring template values removes the overrides ("" / 0 / identity edit).
    McpToolResult reset = call(wargs(R"({"op":"update","params":{"title":""},"elements":[{"elementId":"title","color":"","fontWeight":0,"offsetX":0.0}]})", overlayId), accept);
    EXPECT_TRUE(reset.ok);
    EXPECT_EQ(reset.structured.GetInt("paramCount", -1), 0);
    EXPECT_EQ(reset.structured.GetInt("editCount", -1), 1); // badge-2 hidden stays
    EXPECT_EQ(applies, 5);
    if (const HtmlMotionClip* o = cur.htmlMotion.Find(overlayId)) {
        EXPECT_TRUE(o->data.params.empty());
        EXPECT_EQ(o->data.edits.size(), 1u);
        EXPECT_TRUE(o->data.FindEdit("title") == nullptr);
    }
    // An update cannot make the card leave the timeline or exceed the template cap.
    McpToolResult leavesTl = call(wargs(R"({"op":"update","atSec":5.5,"durationSec":2.0})", overlayId), accept);
    EXPECT_FALSE(leavesTl.ok);
    EXPECT_EQ(leavesTl.errorCode, std::string(mcp::kErrOutOfRange));
    McpToolResult capOver = call(wargs(R"({"op":"update","durationSec":61.0})", overlayId), accept);
    EXPECT_FALSE(capOver.ok);
    EXPECT_EQ(capOver.errorCode, std::string(mcp::kErrOutOfRange)); // bullet-list cap is 60 s
    EXPECT_EQ(applies, 5);
    EXPECT_EQ(cur.htmlMotion.Find(overlayId)->duration100ns, 1 * kSec); // untouched by the refusals

    // add_transition: a Motion clip on the main track; the covered clip splits and the timeline grows.
    McpToolResult tr = call(wargs(R"({"op":"add_transition","template":"chapter-opener","atSec":4.5,"durationSec":1.0,"params":{"number":"03","title":"第三章"},"label":"开场"})"), accept);
    EXPECT_TRUE(tr.ok);
    if (!tr.ok) std::cerr << "  add_transition: " << tr.errorMessage << "\n";
    EXPECT_EQ(tr.structured.GetString("kind"), std::string("transition"));
    EXPECT_EQ(tr.structured.GetString("template"), std::string("chapter-opener"));
    EXPECT_EQ(tr.structured.GetInt("transitionCount", 0), 1);
    EXPECT_EQ(tr.structured.GetInt("overlayCount", 0), 2);
    EXPECT_EQ(tr.structured.GetInt("clipCount", 0), 3);
    EXPECT_NEAR(tr.structured.GetNumber("startSec"), 4.5, 1e-9);
    EXPECT_NEAR(tr.structured.GetNumber("endSec"), 5.5, 1e-9);
    EXPECT_NEAR(tr.structured.GetNumber("durationSec"), 7.0, 1e-9);
    EXPECT_TRUE(tr.structured.Find("track") == nullptr); // a transition has no lane
    EXPECT_EQ(tr.structured.GetInt("paramCount", 0), 2);
    EXPECT_EQ(tr.structured.GetInt("editCount", -1), 0);
    const std::string transId = tr.structured.GetString("clipId");
    EXPECT_TRUE(transId.rfind("clip-", 0) == 0);
    EXPECT_EQ(applies, 6);
    if (const EditClip* c = cur.FindClip(transId)) {
        EXPECT_TRUE(IsHtmlMotionTransitionClip(*c));
        EXPECT_EQ(c->kind, EditClipKind::Motion);
        EXPECT_EQ(c->label, std::string("开场"));
        EXPECT_EQ(c->timelineStart100ns, 4500 * kMs);
    }
    bool isTrans = false;
    EXPECT_TRUE(FindHtmlMotionClipData(cur, transId, &isTrans) != nullptr && isTrans);
    EXPECT_TRUE(FindHtmlMotionClipData(cur, overlayId, &isTrans) != nullptr && !isTrans);
    EXPECT_EQ(cur.clips.size(), 3u);
    EXPECT_EQ(cur.Duration100ns(), 7 * kSec);

    // update of a transition: data / label only — timing and lane arguments are refused.
    McpToolResult trUp = call(wargs(R"({"op":"update","params":{"title":"第三章（改）"},"showCameraSlot":true,"slotCornerRadius":0.2,"audioGain":0.8,"label":"开场卡"})", transId), accept);
    EXPECT_TRUE(trUp.ok);
    if (!trUp.ok) std::cerr << "  update transition: " << trUp.errorMessage << "\n";
    EXPECT_EQ(trUp.structured.GetString("kind"), std::string("transition"));
    EXPECT_EQ(trUp.structured.GetInt("clipCount", 0), 3);
    EXPECT_TRUE(trUp.structured.GetBool("cameraSlot", false));
    EXPECT_EQ(applies, 7);
    if (const HtmlMotionClipData* d = FindHtmlMotionClipData(cur, transId)) {
        EXPECT_EQ(d->params.at("title"), std::string("第三章（改）"));
        EXPECT_EQ(d->params.at("number"), std::string("03")); // kept
        EXPECT_TRUE(d->showCameraSlot);
        EXPECT_NEAR(d->slotCornerRadius, 0.2, 1e-12);
        EXPECT_NEAR(d->audioGain, 0.8, 1e-12);
    }
    if (const EditClip* c = cur.FindClip(transId)) EXPECT_EQ(c->label, std::string("开场卡"));
    EXPECT_EQ(call(wargs(R"({"op":"update","atSec":5.0})", transId), accept).errorCode, std::string(mcp::kErrInvalidParams));
    EXPECT_EQ(call(wargs(R"({"op":"update","durationSec":2.0})", transId), accept).errorCode, std::string(mcp::kErrInvalidParams));
    EXPECT_EQ(call(wargs(R"({"op":"update","track":0})", transId), accept).errorCode, std::string(mcp::kErrInvalidParams));
    EXPECT_EQ(call(wargs(R"({"op":"update","opacity":0.5})", transId), accept).errorCode, std::string(mcp::kErrInvalidParams));
    EXPECT_EQ(call(wargs(R"({"op":"update","fadeInSec":1.0})", transId), accept).errorCode, std::string(mcp::kErrInvalidParams));
    // Undeclared parameter / element of the clip's own template is refused on update too.
    EXPECT_EQ(call(wargs(R"({"op":"update","params":{"items":"x"}})", transId), accept).errorCode, std::string(mcp::kErrInvalidParams)); // chapter-opener has no `items`
    EXPECT_EQ(call(wargs(R"({"op":"update","elements":[{"elementId":"card","hidden":true}]})", transId), accept).errorCode, std::string(mcp::kErrInvalidParams));
    EXPECT_EQ(applies, 7);
    EXPECT_EQ(cur.clips.size(), 3u);
    {
        McpToolContext ctx = PaperContext(cur, 7);
        McpToolResult r = registry.Call(mcp::kToolHtmlMotionRead, J(R"({"includeTemplates":false})"), ctx);
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(r.structured.GetInt("transitionCount", -1), 1);
        const JsonValue& t = r.structured.Find("transitions")->arrayVal[0];
        EXPECT_EQ(t.GetString("id"), transId);
        EXPECT_EQ(t.GetString("kind"), std::string("transition"));
        EXPECT_EQ(t.GetString("template"), std::string("chapter-opener"));
        EXPECT_EQ(t.GetString("label"), std::string("开场卡"));
        EXPECT_NEAR(t.GetNumber("startSec"), 4.5, 1e-9);
        EXPECT_NEAR(t.GetNumber("durationSec"), 1.0, 1e-9);
        EXPECT_TRUE(t.Find("track") == nullptr);
        EXPECT_EQ(t.Find("params")->GetString("number"), std::string("03"));
        EXPECT_TRUE(t.Find("cameraSlot")->GetBool("show", false));
        EXPECT_NEAR(t.Find("cameraSlot")->GetNumber("cornerRadius"), 0.2, 1e-12);
        EXPECT_NEAR(t.Find("audio")->GetNumber("gain"), 0.8, 1e-12);
    }

    // Revision lock: stale / missing revision dominates even with a valid target; nothing applied.
    const int appliesBeforeLock = applies;
    {
        McpToolContext ctx = PaperContext(cur, 7);
        ctx.packageDirUtf8 = pkgUtf8;
        JsonValue staleArgs = J(R"({"revision":6,"op":"remove"})");
        staleArgs["clipId"] = JsonValue::MakeString(overlayId);
        McpToolResult stale = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion, staleArgs, ctx, accept);
        EXPECT_FALSE(stale.ok);
        EXPECT_EQ(stale.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_EQ(stale.structured.Find("error")->Find("data")->GetInt("expectedRevision", 0), 7);
        EXPECT_EQ(stale.structured.Find("error")->Find("data")->GetInt("gotRevision", 0), 6);
        JsonValue noRev = J(R"({"op":"remove"})");
        noRev["clipId"] = JsonValue::MakeString(overlayId);
        McpToolResult missing = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion, noRev, ctx, accept);
        EXPECT_EQ(missing.errorCode, std::string(mcp::kErrInvalidParams));
        EXPECT_FALSE(ctx.hasStaged);
        EXPECT_EQ(ctx.timeline.htmlMotion.overlays.size(), 2u);
        // A host-side rejection leaves the context untouched and reports the failed persistence.
        McpToolResult rejected = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion, wargs(R"({"op":"update","opacity":0.1})", overlayId), ctx, reject);
        EXPECT_FALSE(rejected.ok);
        EXPECT_EQ(rejected.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_TRUE(rejected.errorMessage.rfind("the write was not persisted", 0) == 0);
        EXPECT_FALSE(rejected.structured.GetBool("persisted", true));
        EXPECT_FALSE(ctx.hasStaged);
        EXPECT_EQ(ctx.timeline.htmlMotion.overlays.size(), 2u);
        if (const HtmlMotionClip* o = ctx.timeline.htmlMotion.Find(overlayId)) EXPECT_NEAR(o->opacity, 0.5, 1e-9);
        // No executor at all (read-only server): UNSUPPORTED, nothing staged.
        McpToolResult ro = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion, wargs(R"({"op":"update","opacity":0.1})", overlayId), ctx, nullptr);
        EXPECT_EQ(ro.errorCode, std::string(mcp::kErrUnsupported));
        EXPECT_FALSE(ctx.hasStaged);
        EXPECT_EQ(applies, appliesBeforeLock);
    }

    // remove: an overlay leaves the main track alone.
    McpToolResult rmO = call(wargs(R"({"op":"remove"})", openerId), accept);
    EXPECT_TRUE(rmO.ok);
    EXPECT_EQ(rmO.structured.GetString("kind"), std::string("overlay"));
    EXPECT_EQ(rmO.structured.GetString("clipId"), openerId);
    EXPECT_EQ(rmO.structured.GetInt("overlayCount", 0), 1);
    EXPECT_EQ(rmO.structured.GetInt("transitionCount", 0), 1);
    EXPECT_EQ(rmO.structured.GetInt("clipCount", 0), 3);
    EXPECT_TRUE(rmO.structured.Find("template") == nullptr);
    EXPECT_TRUE(cur.htmlMotion.Find(openerId) == nullptr);
    EXPECT_EQ(cur.htmlMotion.overlays.size(), 1u);
    // remove of a transition ripple-deletes the Motion clip (later clips shift back).
    McpToolResult rmT = call(wargs(R"({"op":"remove"})", transId), accept);
    EXPECT_TRUE(rmT.ok);
    EXPECT_EQ(rmT.structured.GetString("kind"), std::string("transition"));
    EXPECT_EQ(rmT.structured.GetInt("transitionCount", -1), 0);
    EXPECT_EQ(rmT.structured.GetInt("overlayCount", 0), 1);
    EXPECT_EQ(rmT.structured.GetInt("clipCount", 0), 2); // the split pieces remain
    EXPECT_NEAR(rmT.structured.GetNumber("durationSec"), 6.0, 1e-9);
    EXPECT_TRUE(cur.FindClip(transId) == nullptr);
    EXPECT_EQ(HtmlMotionTransitionCount(cur), 0u);
    EXPECT_EQ(cur.Duration100ns(), 6 * kSec);
    EXPECT_EQ(applies, appliesBeforeLock + 2);
    // Gone ids: NOT_FOUND, nothing applied.
    McpToolResult rmAgain = call(wargs(R"({"op":"remove"})", transId), accept);
    EXPECT_EQ(rmAgain.errorCode, std::string(mcp::kErrNotFound));
    McpToolResult upGone = call(wargs(R"({"op":"update","opacity":0.3})", openerId), accept);
    EXPECT_EQ(upGone.errorCode, std::string(mcp::kErrNotFound));
    EXPECT_EQ(applies, appliesBeforeLock + 2);

    // Undo round: three accepted HTML motion writes in one assistant round = ONE
    // undo step; the pre-round snapshot (empty HTML motion track) comes back
    // with a single Undo. A rejected write never reaches OnAssistantCommit.
    {
        auto s0 = std::make_shared<const EditTimeline>(paper);
        EditHistory history(s0);
        AssistantRoundTracker round;
        round.Begin();
        const int appliesBefore = applies;
        auto commit = [&](const JsonValue& args) {
            McpToolContext ctx;
            ctx.timeline = *history.Current();
            ctx.revision = 7;
            ctx.packageDirUtf8 = pkgUtf8;
            McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion, args, ctx, accept);
            if (r.ok) round.OnAssistantCommit(history, std::make_shared<const EditTimeline>(ctx.timeline));
            return r;
        };
        McpToolResult a = commit(wargs(R"({"op":"add_overlay","template":"bullet-list","atSec":1.0,"durationSec":2.0})"));
        McpToolResult b = commit(wargs(R"({"op":"add_overlay","template":"ending-follow","atSec":3.0,"durationSec":2.0})"));
        McpToolResult c = commit(wargs(R"({"op":"add_transition","template":"chapter-opener","atSec":5.0,"durationSec":1.0})"));
        EXPECT_TRUE(a.ok && b.ok && c.ok);
        EXPECT_EQ(applies, appliesBefore + 3);
        EXPECT_EQ(round.WriteCount(), 3u);
        EXPECT_EQ(history.UndoDepth(), 1u);
        EXPECT_TRUE(round.CanUndoRound(history));
        EXPECT_EQ(history.Current()->htmlMotion.overlays.size(), 2u);
        EXPECT_EQ(HtmlMotionTransitionCount(*history.Current()), 1u);
        EXPECT_EQ(history.Current()->clips.size(), 3u);
        McpToolResult bad = commit(wargs(R"({"op":"add_overlay","template":"marquee","atSec":1.0})"));
        EXPECT_FALSE(bad.ok);
        McpToolResult bad2 = commit(wargs(R"({"op":"update","opacity":0.5})", "hclip-99"));
        EXPECT_EQ(bad2.errorCode, std::string(mcp::kErrNotFound));
        EXPECT_EQ(applies, appliesBefore + 3);
        EXPECT_EQ(round.WriteCount(), 3u);
        EXPECT_EQ(history.UndoDepth(), 1u);
        auto restored = round.UndoRound(history);
        EXPECT_EQ(restored, s0);
        EXPECT_EQ(history.Current(), s0);
        EXPECT_TRUE(history.Current()->htmlMotion.overlays.empty());
        EXPECT_EQ(history.Current()->clips.size(), 1u);
        EXPECT_EQ(history.UndoDepth(), 0u);
        EXPECT_FALSE(round.CanUndoRound(history));
        EXPECT_EQ(history.RedoDepth(), 1u);
        EXPECT_TRUE(history.Redo());
        EXPECT_EQ(history.Current()->htmlMotion.overlays.size(), 2u);
        EXPECT_EQ(HtmlMotionTransitionCount(*history.Current()), 1u);
        round.End();
        EXPECT_FALSE(round.Active());
    }

    // Save / load round trip: the HTML motion track persists as schema 7 and
    // reloads with the same fingerprint; the standalone server's revision is
    // exactly that fingerprint, so a write on the reloaded document is accepted.
    {
        McpToolContext ctx = PaperContext(paper, 7);
        ctx.packageDirUtf8 = pkgUtf8;
        McpToolResult a = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion, wargs(R"({"op":"add_overlay","template":"code-explainer","atSec":1.0,"durationSec":3.0,"track":1,"params":{"code":"Ctrl+K\nCtrl+S","title":"快捷键"},"elements":[{"elementId":"title","scale":1.2,"rotation":5.0,"offsetY":-0.05},{"elementId":"camera-slot","hidden":true}],"label":"代码卡","opacity":0.9,"fadeInSec":0.0,"fadeOutSec":1.0})"), ctx, accept);
        EXPECT_TRUE(a.ok);
        if (!a.ok) std::cerr << "  round-trip add_overlay: " << a.errorMessage << "\n";
        // The transition goes in after the card ([1 s, 4 s]): inserting one inside
        // an overlay's span stretches that overlay (core insert semantics), which
        // is not what this round trip is about.
        McpToolResult b = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion, wargs(R"({"op":"add_transition","template":"ending-follow","atSec":4.5,"durationSec":1.5,"params":{"title":"thanks"},"elements":[{"elementId":"avatar","hidden":true}],"audioMuted":true})"), ctx, accept);
        EXPECT_TRUE(b.ok);
        if (!b.ok) std::cerr << "  round-trip add_transition: " << b.errorMessage << "\n";
        const EditTimeline& saved = ctx.timeline;
        EXPECT_EQ(saved.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_EQ(kCurrentEditTimelineSchemaVersion, 7);
        EXPECT_EQ(saved.Duration100ns(), 7500 * kMs); // 6 s paper + 1.5 s transition
        EXPECT_TRUE(SaveEditTimeline(pkgUtf8, saved, true).Ok());
        Result<EditTimeline> reloaded = LoadEditTimeline(pkgUtf8);
        EXPECT_TRUE(reloaded.Ok());
        EXPECT_EQ(reloaded.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_EQ(ComputeTimelineFingerprint(reloaded.value), ComputeTimelineFingerprint(saved));
        EXPECT_EQ(reloaded.value.htmlMotion.overlays.size(), 1u);
        EXPECT_EQ(HtmlMotionTransitionCount(reloaded.value), 1u);
        EXPECT_EQ(reloaded.value.clips.size(), 3u);
        if (!reloaded.value.htmlMotion.overlays.empty()) {
            const HtmlMotionClip& o = reloaded.value.htmlMotion.overlays[0];
            EXPECT_EQ(o.data.templateId, std::string("code-explainer"));
            EXPECT_EQ(o.data.params.at("code"), std::string("Ctrl+K\nCtrl+S"));
            EXPECT_EQ(o.label, std::string("代码卡"));
            EXPECT_EQ(o.track, 1);
            EXPECT_NEAR(o.opacity, 0.9, 1e-9);
            EXPECT_EQ(o.fadeIn100ns, 0);
            EXPECT_EQ(o.fadeOut100ns, 1 * kSec);
            EXPECT_EQ(o.data.edits.size(), 2u);
            const MotionElementEdit* t = o.data.FindEdit("title");
            EXPECT_TRUE(t != nullptr);
            if (t) {
                EXPECT_NEAR(t->scale, 1.2, 1e-12);
                EXPECT_NEAR(t->rotationDeg, 5.0, 1e-12);
                EXPECT_NEAR(t->offsetY, -0.05, 1e-12);
            }
            EXPECT_TRUE(o.data.FindEdit("camera-slot") != nullptr && o.data.FindEdit("camera-slot")->hidden);
        }
        Result<McpDocument> doc = McpDocument::Open(pkgUtf8);
        EXPECT_TRUE(doc.Ok());
        EXPECT_EQ(doc.value.Revision(), ComputeTimelineFingerprint(reloaded.value));
        McpToolContext rctx = PaperContext(reloaded.value, 7);
        McpToolResult read = registry.Call(mcp::kToolHtmlMotionRead, J(R"({"includeTemplates":false})"), rctx);
        EXPECT_TRUE(read.ok);
        EXPECT_EQ(read.structured.GetInt("overlayCount", -1), 1);
        EXPECT_EQ(read.structured.GetInt("transitionCount", -1), 1);
        const JsonValue& t = read.structured.Find("transitions")->arrayVal[0];
        EXPECT_EQ(t.GetString("template"), std::string("ending-follow"));
        EXPECT_EQ(t.Find("params")->GetString("title"), std::string("thanks"));
        EXPECT_TRUE(t.Find("audio")->GetBool("muted", false));
        EXPECT_TRUE(t.Find("edits")->arrayVal[0].GetBool("hidden", false));
        McpToolContext wctx = doc.value.MakeContext();
        EXPECT_EQ(wctx.revision, doc.value.Revision());
        McpToolResult w = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion,
            WriteArgs(R"({"op":"add_overlay","template":"chapter-opener","atSec":0.0,"durationSec":1.0})", wctx.revision), wctx,
            [&](EditTimeline next, const std::string& tool) { return doc.value.Apply(std::move(next), tool); });
        EXPECT_TRUE(w.ok);
        if (!w.ok) std::cerr << "  document write: " << w.errorMessage << "\n";
        EXPECT_TRUE(w.structured.GetBool("persisted", false));
        EXPECT_EQ(doc.value.Timeline().htmlMotion.overlays.size(), 2u);
        Result<EditTimeline> onDisk = LoadEditTimeline(pkgUtf8);
        EXPECT_TRUE(onDisk.Ok());
        EXPECT_EQ(onDisk.value.schemaVersion, kCurrentEditTimelineSchemaVersion);
        EXPECT_EQ(onDisk.value.htmlMotion.overlays.size(), 2u);
        EXPECT_EQ(CountFiles(imageDir), 0u); // nothing was copied so far
    }

    // Image slot replacement: the copy in <pkg>/html-motion follows the transaction.
    {
        const std::filesystem::path img = root / "shot.png";
        {
            std::ofstream ofs(img, std::ios::binary);
            const unsigned char pngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
            ofs.write(reinterpret_cast<const char*>(pngSig), 8);
            ofs << "shot"; // copied byte-for-byte, never decoded by the tool
        }
        auto imageArgs = [&](const std::string& clipId, const std::filesystem::path& path) {
            JsonValue e = JsonValue::MakeObject();
            e["elementId"] = JsonValue::MakeString("image");
            e["imagePath"] = JsonValue::MakeString(PathToUtf8(path));
            JsonValue arr = JsonValue::MakeArray();
            arr.Push(std::move(e));
            JsonValue a = J(R"({"op":"update"})");
            a["revision"] = JsonValue::MakeNumber(7.0);
            a["clipId"] = JsonValue::MakeString(clipId);
            a["elements"] = std::move(arr);
            return a;
        };
        McpToolResult add = call(wargs(R"({"op":"add_overlay","template":"code-explainer","atSec":1.0,"durationSec":2.0})"), accept);
        EXPECT_TRUE(add.ok);
        const std::string codeId = add.structured.GetString("clipId");
        EXPECT_EQ(CountFiles(imageDir), 0u);
        EXPECT_TRUE(add.structured.Find("images") == nullptr); // no image edit: no images array
        // Rejected apply: the freshly copied file is removed again, the slot stays empty.
        McpToolResult conflict = call(imageArgs(codeId, img), reject);
        EXPECT_EQ(conflict.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_EQ(CountFiles(imageDir), 0u);
        EXPECT_TRUE(cur.htmlMotion.Find(codeId)->data.FindEdit("image") == nullptr);
        // Read-only server: UNSUPPORTED, nothing kept.
        {
            McpToolContext ctx = PaperContext(cur, 7);
            ctx.packageDirUtf8 = pkgUtf8;
            McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion, imageArgs(codeId, img), ctx, nullptr);
            EXPECT_EQ(r.errorCode, std::string(mcp::kErrUnsupported));
            EXPECT_EQ(CountFiles(imageDir), 0u);
            EXPECT_FALSE(ctx.hasStaged);
        }
        // Cancelled before the copy: CANCELLED, nothing copied.
        {
            McpToolContext ctx = PaperContext(cur, 7);
            ctx.packageDirUtf8 = pkgUtf8;
            std::atomic<bool> flag{true};
            ctx.cancelFlag = &flag;
            McpToolResult r = ExecuteMcpToolCall(registry, mcp::kToolEditHtmlMotion, imageArgs(codeId, img), ctx, accept);
            EXPECT_EQ(r.errorCode, std::string(mcp::kErrCancelled));
            EXPECT_EQ(CountFiles(imageDir), 0u);
        }
        // A non-image file under an image name (and an empty file) is rejected by the
        // header / size check before anything is copied; the slot stays empty.
        for (const char* content : {"not an image at all", ""}) {
            const std::filesystem::path bogus = root / (content[0] ? "bogus.png" : "empty.png");
            {
                std::ofstream ofs(bogus, std::ios::binary | std::ios::trunc);
                if (content[0]) ofs << content;
            }
            McpToolResult r = call(imageArgs(codeId, bogus), accept);
            EXPECT_FALSE(r.ok);
            EXPECT_EQ(r.errorCode, std::string(mcp::kErrOutOfRange));
            EXPECT_TRUE(r.errorMessage.find(content[0] ? "不是受支持的图片" : "图片文件为空") != std::string::npos);
            EXPECT_EQ(CountFiles(imageDir), 0u);
            EXPECT_TRUE(cur.htmlMotion.Find(codeId)->data.FindEdit("image") == nullptr);
        }
        // Accepted: copied once under a collision-free name, stored package-relative, reported in the result.
        const int appliesBefore = applies;
        McpToolResult okImg = call(imageArgs(codeId, img), accept);
        EXPECT_TRUE(okImg.ok);
        if (!okImg.ok) std::cerr << "  image copy: " << okImg.errorMessage << "\n";
        EXPECT_TRUE(okImg.structured.GetBool("imageCopied", false));
        EXPECT_TRUE(okImg.structured.GetBool("persisted", false));
        EXPECT_EQ(okImg.structured.GetInt("editCount", 0), 1);
        const std::string stored = okImg.structured.GetString("imagePath");
        EXPECT_EQ(stored, std::string("html-motion/shot.png"));
        // structuredContent.images reports every image edit in call order
        // ({elementId, imagePath, copied}); imagePath / imageCopied above are
        // the single-image compatibility fields (every template has one image
        // slot today, so the array never exceeds one entry).
        {
            const JsonValue* images = okImg.structured.Find("images");
            EXPECT_TRUE(images != nullptr && images->IsArray() && images->arrayVal.size() == 1u);
            if (images && images->IsArray() && images->arrayVal.size() == 1u) {
                const JsonValue& e = images->arrayVal[0];
                EXPECT_EQ(e.GetString("elementId"), std::string("image"));
                EXPECT_EQ(e.GetString("imagePath"), stored);
                EXPECT_TRUE(e.GetBool("copied", false));
            }
        }
        EXPECT_EQ(CountFiles(imageDir), 1u);
        EXPECT_TRUE(std::filesystem::exists(pkg / PathFromUtf8(stored)));
        EXPECT_EQ(std::filesystem::file_size(pkg / PathFromUtf8(stored)), std::filesystem::file_size(img));
        EXPECT_EQ(applies, appliesBefore + 1);
        if (const MotionElementEdit* e = cur.htmlMotion.Find(codeId)->data.FindEdit("image")) EXPECT_EQ(e->imagePath, stored);
        // Referencing the stored file again (by its absolute path inside the package) is an
        // in-place reference: no second copy, and a rejected variant never deletes the original.
        const std::filesystem::path abs = (pkg / PathFromUtf8(stored)).lexically_normal();
        McpToolResult again = call(imageArgs(codeId, abs), accept);
        EXPECT_TRUE(again.ok);
        EXPECT_TRUE(again.structured.Find("imageCopied") == nullptr);
        EXPECT_EQ(CountFiles(imageDir), 1u);
        EXPECT_EQ(again.structured.GetString("imagePath"), std::string());
        {
            // The reference is still reported, with copied = false.
            const JsonValue* images = again.structured.Find("images");
            EXPECT_TRUE(images != nullptr && images->IsArray() && images->arrayVal.size() == 1u);
            if (images && images->IsArray() && images->arrayVal.size() == 1u) {
                EXPECT_EQ(images->arrayVal[0].GetString("elementId"), std::string("image"));
                EXPECT_EQ(images->arrayVal[0].GetString("imagePath"), stored);
                EXPECT_FALSE(images->arrayVal[0].GetBool("copied", true));
            }
        }
        McpToolResult againRejected = call(imageArgs(codeId, abs), reject);
        EXPECT_EQ(againRejected.errorCode, std::string(mcp::kErrRevisionConflict));
        EXPECT_EQ(CountFiles(imageDir), 1u);
        EXPECT_TRUE(std::filesystem::exists(pkg / PathFromUtf8(stored)));
        if (const MotionElementEdit* e = cur.htmlMotion.Find(codeId)->data.FindEdit("image")) EXPECT_EQ(e->imagePath, stored);
        // "" clears the slot (the stored file stays: package cleanup is the editor's job, never a tool's).
        JsonValue clear = J(R"({"op":"update","elements":[{"elementId":"image","imagePath":""}]})");
        clear["revision"] = JsonValue::MakeNumber(7.0);
        clear["clipId"] = JsonValue::MakeString(codeId);
        McpToolResult cleared = call(clear, accept);
        EXPECT_TRUE(cleared.ok);
        EXPECT_EQ(cleared.structured.GetInt("editCount", -1), 0);
        EXPECT_TRUE(cur.htmlMotion.Find(codeId)->data.FindEdit("image") == nullptr);
        EXPECT_EQ(CountFiles(imageDir), 1u);
        // A missing file with a package open is NOT_FOUND and copies nothing.
        McpToolResult gone = call(imageArgs(codeId, root / "missing.png"), accept);
        EXPECT_EQ(gone.errorCode, std::string(mcp::kErrNotFound));
        EXPECT_EQ(CountFiles(imageDir), 1u);
    }

    // Exactly the one accepted copy remains below <pkg>/html-motion; the package
    // gained no other directory and the tool left no temporary file behind.
    {
        std::set<std::string> dirs;
        for (std::filesystem::directory_iterator it(pkg, ec), end; it != end; it.increment(ec)) {
            if (it->is_directory(ec)) dirs.insert(PathToUtf8(it->path().filename()));
        }
        EXPECT_EQ(dirs, std::set<std::string>({"tracks", "html-motion"}));
        EXPECT_EQ(CountFiles(imageDir), 1u);
    }
    std::filesystem::remove_all(root, ec);
    EXPECT_FALSE(std::filesystem::exists(root));
}

} // namespace

int main() {
    // Isolate every profile-relative path (bridge endpoint file, snapshots, logs).
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "mortalsc_v015_profile";
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    SetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", root.c_str());
    const std::filesystem::path bridgeFile = root / "mcp-bridge.json";
    SetEnvironmentVariableW(L"MORTALSC_MCP_BRIDGE_FILE", bridgeFile.c_str());
    std::filesystem::remove(bridgeFile, ec);

    TestJsonRpcSchemaAndErrors();
    TestRevisionConflictAndAtomicApply();
    TestRoundUndoAndInterleaving();
    TestBridgeSecurityAndRoundTrip();
    TestToolValidationAndRange();
    TestCanvasSnapshotPng();
    TestMcpExecutableStdio();
    TestProtocolStrictnessAndAnnotations();
    TestToolEdgeCases();
    TestOwnedPackageFileCleanup();
    TestRoundEndSemantics();
    TestAssistantConfigValidation();
    TestBridgeHardening();
    TestCliArgsAndUnicodePackagePath();
    TestBridgeHandshakeOversizedAndQueuedStop();
    TestBridgeUnreadableClientStop();
    TestHtmlMotionTools();

    std::filesystem::remove_all(root, ec);
    SetEnvironmentVariableW(L"MORTALSC_MCP_BRIDGE_FILE", nullptr);
    SetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", nullptr);

    std::cout << "=== MortalSC v0.15 MCP & Assistant Unit Tests ===\n";
    std::cout << "Cases: " << g_cases << " | Passed: " << g_passed << " | Failed: " << g_failed << "\n";
    return g_failed == 0 ? 0 : 1;
}
