// ---------------------------------------------------------------------------
// MortalSC v0.15 — MCP protocol, revision lock, atomic rounds, bridge
// security and tool validation unit tests (independent executable, no
// dependency on the other test suites).
// ---------------------------------------------------------------------------
#include "mortalsc/acoustic_pause.h"
#include "mortalsc/app_config.h"
#include "mortalsc/app_paths.h"
#include "mortalsc/assistant_round.h"
#include "mortalsc/edit_history.h"
#include "mortalsc/edit_timeline.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/mcp_bridge.h"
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
#include <cstdint>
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
    EXPECT_EQ(registry.Definitions().size(), 13u);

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
    EXPECT_EQ(tools->arrayVal.size(), 13u);
    std::set<std::string> names;
    for (const JsonValue& t : tools->arrayVal) names.insert(t.GetString("name"));
    EXPECT_EQ(names.count(mcp::kToolEditHtmlMotion), 1u);
    EXPECT_EQ(names.count(mcp::kToolCanvasSnapshot), 1u);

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
    if (listTools) EXPECT_EQ(listTools->arrayVal.size(), 13u);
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
        {mcp::kToolEditHtmlMotion, R"({"revision":7,"op":"add"})", mcp::kErrUnsupported},
        {mcp::kToolEditHtmlMotion, R"({})", mcp::kErrUnsupported},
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
    // --list-tools: valid JSON with 13 tools and readOnly flags.
    ProcessOutput listOut = RunProcess(exe, L" --list-tools", "");
    EXPECT_EQ(listOut.exitCode, 0u);
    JsonValue list;
    std::string err;
    EXPECT_TRUE(ParseJson(listOut.out, list, &err));
    EXPECT_EQ(list.GetString("server"), std::string(kMcpServerName));
    EXPECT_EQ(list.GetString("version"), std::string(kMcpServerVersion));
    EXPECT_EQ(list.Find("tools")->arrayVal.size(), 13u);
    bool sawReserved = false, sawReadOnlyFlag = false;
    for (const JsonValue& t : list.Find("tools")->arrayVal) {
        if (t.GetString("name") == mcp::kToolEditHtmlMotion) sawReserved = true;
        if (t.GetString("name") == mcp::kToolGetProjectSummary && t.GetBool("readOnly")) sawReadOnlyFlag = true;
    }
    EXPECT_TRUE(sawReserved);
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
    EXPECT_EQ(msgs[5].Find("result")->Find("structuredContent")->Find("error")->GetString("code"), std::string(mcp::kErrUnsupported));
    EXPECT_EQ(msgs[6].Find("error")->GetInt("code", 0), static_cast<int64_t>(McpRpcErrorCode::ParseError));
    EXPECT_EQ(msgs[7].GetInt("id", 0), 7);
    EXPECT_TRUE(msgs[7].Find("result") != nullptr);
    Result<EditTimeline> persisted = LoadEditTimeline(PathToUtf8(pkg));
    EXPECT_EQ(persisted.value.clips.size(), 2u);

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

    std::filesystem::remove_all(root, ec);
    SetEnvironmentVariableW(L"MORTALSC_MCP_BRIDGE_FILE", nullptr);
    SetEnvironmentVariableW(L"MORTALSC_PROFILE_ROOT", nullptr);

    std::cout << "=== MortalSC v0.15 MCP & Assistant Unit Tests ===\n";
    std::cout << "Cases: " << g_cases << " | Passed: " << g_passed << " | Failed: " << g_failed << "\n";
    return g_failed == 0 ? 0 : 1;
}
