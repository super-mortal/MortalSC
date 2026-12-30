// ---------------------------------------------------------------------------
// mortalsc-mcp.exe — v0.15 local MCP (Model Context Protocol) server for AI
// editing assistants.
//
//   stdout: newline-delimited JSON-RPC 2.0 (the ONLY thing ever written there)
//   stderr: human readable diagnostics (never parsed by the client)
//
// Modes
//   mortalsc-mcp serve --package <dir>   Standalone: the executable owns
//                                        edit_timeline.json of the package
//                                        (McpDocument, file-level optimistic
//                                        lock, atomic save).
//   mortalsc-mcp serve [--bridge]        Default: tools/* are forwarded over
//                                        the authenticated named-pipe bridge to
//                                        the OPEN editor (live revision,
//                                        history-integrated rounds). initialize /
//                                        ping are answered locally; tools/list
//                                        falls back to the built-in definitions
//                                        when no editor bridge is reachable.
//   mortalsc-mcp --list-tools            Print the tool table and exit.
//   mortalsc-mcp --version | --help
//
// Pure C++20 + Windows APIs; no third-party MCP / JSON / network stack.
// ---------------------------------------------------------------------------
#include "mortalsc/app_paths.h"
#include "mortalsc/assistant_round.h"
#include "mortalsc/json_lite.h"
#include "mortalsc/logger.h"
#include "mortalsc/mcp_bridge.h"
#include "mortalsc/mcp_document.h"
#include "mortalsc/mcp_protocol.h"
#include "mortalsc/mcp_snapshot.h"
#include "mortalsc/mcp_tools.h"
#include "mortalsc/speech_transcriber.h"
#include "mortalsc/types.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>

using namespace mortalsc;

namespace {

JsonValue JStr(std::string s) { return JsonValue::MakeString(std::move(s)); }
JsonValue JBool(bool b) { return JsonValue::MakeBool(b); }
JsonValue JInt(int64_t v) { return JsonValue::MakeNumber(static_cast<double>(v)); }

std::mutex g_stderrMutex;

void LogStderr(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_stderrMutex);
    std::fputs(("mortalsc-mcp: " + line + "\n").c_str(), stderr);
    std::fflush(stderr);
    LogInfo("[mcp] " + line);
}

void WriteStdoutLine(const std::string& line) {
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

struct Options {
    std::string mode = "serve";          // serve | list-tools | version | help
    bool bridge = true;                  // forward tools to the editor
    std::string packageDirUtf8;          // standalone package
    uint32_t toolTimeoutMs = kMcpDefaultToolTimeoutMs;
    uint32_t bridgeCallTimeoutMs = kMcpBridgeDefaultCallTimeoutMs;
    bool verbose = false;
};

std::string WideArgToUtf8(wchar_t* arg) {
    return WideToUtf8(std::wstring_view(arg));
}

void PrintVersion() {
    (void)std::fputs((std::string("mortalsc-mcp ") + kMcpServerVersion + " (MCP " + kMcpProtocolVersion + ")\n").c_str(), stdout);
}

void PrintHelp(FILE* to) {
    const std::string help =
        std::string("mortalsc-mcp ") + kMcpServerVersion + " — MortalSC local MCP server\n"
        "\n"
        "usage:\n"
        "  mortalsc-mcp [serve] [--bridge] [--tool-timeout <ms>]   forward tools to the open editor (default)\n"
        "  mortalsc-mcp serve --package <dir> [--tool-timeout <ms>]  edit the package on disk directly\n"
        "  mortalsc-mcp --list-tools                                 print tool names + schemas\n"
        "  mortalsc-mcp --version | --help\n"
        "\n"
        "protocol: newline-delimited JSON-RPC 2.0 on stdin/stdout (UTF-8); logs on stderr.\n"
        "bridge:   endpoint file " + GetMcpBridgeFilePathUtf8() + " (env MORTALSC_MCP_BRIDGE_FILE)\n";
    (void)std::fputs(help.c_str(), to);
}

bool ParseOptions(int argc, char** argv, Options& opts, std::string& error) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](std::string& value) {
            if (i + 1 >= argc) { error = a + " requires a value"; return false; }
            value = argv[++i];
            return true;
        };
        if (a == "serve") opts.mode = "serve";
        else if (a == "--bridge" || a == "--editor") opts.bridge = true;
        else if (a == "--package" || a == "--project") { if (!next(opts.packageDirUtf8)) return false; opts.bridge = false; }
        else if (a == "--tool-timeout" || a == "--timeout") {
            std::string v; if (!next(v)) return false;
            char* end = nullptr; const unsigned long ms = std::strtoul(v.c_str(), &end, 10);
            if (!end || *end || ms < 100 || ms > 3'600'000) { error = v + " is not a timeout in [100, 3600000] ms"; return false; }
            opts.toolTimeoutMs = static_cast<uint32_t>(ms);
            if (opts.bridgeCallTimeoutMs < opts.toolTimeoutMs + 5'000) opts.bridgeCallTimeoutMs = opts.toolTimeoutMs + 5'000;
        }
        else if (a == "--verbose" || a == "-v") opts.verbose = true;
        else if (a == "--list-tools" || a == "list-tools") opts.mode = "list-tools";
        else if (a == "--version" || a == "-V") opts.mode = "version";
        else if (a == "--help" || a == "-h" || a == "help") opts.mode = "help";
        else { error = "unknown argument: " + a; return false; }
    }
    if (opts.mode == "serve" && !opts.bridge && opts.packageDirUtf8.empty()) {
        error = "--package requires a directory";
        return false;
    }
    return true;
}

int PrintToolList() {
    JsonValue out = JsonValue::MakeObject();
    out["server"] = JStr(kMcpServerName);
    out["version"] = JStr(kMcpServerVersion);
    out["protocolVersion"] = JStr(kMcpProtocolVersion);
    JsonValue tools = JsonValue::MakeArray();
    for (const McpToolDefinition& def : McpServerHandler::BuiltinDefinitions()) {
        JsonValue t = JsonValue::MakeObject();
        t["name"] = JStr(def.name);
        t["description"] = JStr(def.description);
        t["readOnly"] = JBool(def.readOnly);
        t["inputSchema"] = def.inputSchema;
        tools.Push(std::move(t));
    }
    out["tools"] = std::move(tools);
    WriteStdoutLine(SerializeJson(out, 2) + "\n");
    return 0;
}

// ---------------------------------------------------------------------------
// stdin reader: own thread so notifications/cancelled reach a running tool
// call immediately; everything else is queued for the main loop.
// ---------------------------------------------------------------------------

class StdioReader {
public:
    using CancelFn = std::function<void(const JsonValue& requestId)>;

    explicit StdioReader(CancelFn onCancel) : onCancel_(std::move(onCancel)) {}

    ~StdioReader() {
        // Serve() only returns once the reader signalled EOF, so the thread is
        // finished (or about to be); a joinable std::thread must not be destroyed.
        if (thread_.joinable()) thread_.join();
    }
    StdioReader(const StdioReader&) = delete;
    StdioReader& operator=(const StdioReader&) = delete;

    void Start() {
        thread_ = std::thread([this]() { ReaderMain(); });
    }

    // Blocks until a line is available or the input ends; false = EOF.
    bool Pop(std::string& line) {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] { return !queue_.empty() || eof_; });
        if (queue_.empty()) return false;
        line = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

    void SetInFlight(const JsonValue& id, const std::shared_ptr<std::atomic<bool>>& flag) {
        std::lock_guard<std::mutex> lock(mutex_);
        inFlightId_ = id;
        inFlightCancel_ = flag;
    }

    void ClearInFlight() {
        std::lock_guard<std::mutex> lock(mutex_);
        inFlightId_ = JsonValue::MakeNull();
        inFlightCancel_.reset();
    }

private:
    static bool SameScalar(const JsonValue& a, const JsonValue& b) {
        if (a.type != b.type) return false;
        switch (a.type) {
            case JsonValue::Type::Number: return a.numberVal == b.numberVal;
            case JsonValue::Type::String: return a.stringVal == b.stringVal;
            default: return false;
        }
    }

    void ReaderMain() {
        std::vector<char> buf(1 << 16);
        std::string pending;
        for (;;) {
            const size_t got = std::fread(buf.data(), 1, buf.size(), stdin);
            if (got == 0) break;
            pending.append(buf.data(), got);
            size_t start = 0;
            for (;;) {
                const size_t nl = pending.find('\n', start);
                if (nl == std::string::npos) break;
                std::string line = pending.substr(start, nl - start);
                start = nl + 1;
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                if (line.size() > kMcpMaxMessageBytes) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    queue_.push_back("__TOO_LARGE__");
                    cv_.notify_all();
                    continue;
                }
                // Cancellation notifications bypass the queue.
                JsonValue msg;
                std::string err;
                if (ParseJson(line, msg, &err) && msg.IsObject() && msg.GetString("method") == "notifications/cancelled") {
                    const JsonValue* params = msg.Find("params");
                    const JsonValue* rid = params ? params->Find("requestId") : nullptr;
                    std::shared_ptr<std::atomic<bool>> flag;
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        if (rid && inFlightCancel_ && SameScalar(*rid, inFlightId_)) flag = inFlightCancel_;
                    }
                    if (flag) {
                        flag->store(true);
                        LogStderr("cancellation requested for in-flight request");
                        if (onCancel_) onCancel_(*rid);
                    }
                    continue;
                }
                std::lock_guard<std::mutex> lock(mutex_);
                queue_.push_back(std::move(line));
                cv_.notify_all();
            }
            pending.erase(0, start);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        eof_ = true;
        cv_.notify_all();
    }

    CancelFn onCancel_;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    bool eof_ = false;
    JsonValue inFlightId_ = JsonValue::MakeNull();
    std::shared_ptr<std::atomic<bool>> inFlightCancel_;
};

// ---------------------------------------------------------------------------
// Tool executor: standalone (McpDocument) or bridge (McpBridgeClient)
// ---------------------------------------------------------------------------

class ToolExecutor {
public:
    virtual ~ToolExecutor() = default;
    virtual std::vector<McpToolDefinition> ListTools() = 0;
    virtual McpToolResult Call(const std::string& name, const JsonValue& args,
                              const std::shared_ptr<std::atomic<bool>>& cancelFlag) = 0;
    virtual void Cancel(const JsonValue& requestId) { (void)requestId; }
    virtual std::string Mode() const = 0;
};

class StandaloneExecutor : public ToolExecutor {
public:
    explicit StandaloneExecutor(McpDocument doc) : doc_(std::move(doc)) {}

    std::vector<McpToolDefinition> ListTools() override { return McpToolRegistry::Builtin().Definitions(); }

    McpToolResult Call(const std::string& name, const JsonValue& args,
                       const std::shared_ptr<std::atomic<bool>>& cancelFlag) override {
        doc_.Refresh(); // pick up external changes so reads are never stale
        McpToolContext ctx = doc_.MakeContext();
        ctx.profileDirUtf8 = GetConfigDirUtf8();
        ctx.cancelFlag = cancelFlag.get();
        ctx.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(toolTimeoutMs_);
        ctx.renderSnapshot = MakeMcpSnapshotRenderer(doc_.PackageDir(), ctx.profileDirUtf8);
        ctx.speech = SpeechTranscribeOptions{};
        ctx.speechConfigured = false;
        ctx.speechStatusHint = "mortalsc-mcp standalone mode has no access to the editor's speech configuration; "
                               "use the editor bridge (--bridge) for transcription.";
        McpApplyFn apply = [this](EditTimeline next, const std::string& toolName) { return doc_.Apply(std::move(next), toolName); };
        McpToolResult result = ExecuteMcpToolCall(registry_, name, args, ctx, apply);
        // Tell the agent the new optimistic-lock token right away.
        if (result.ok && result.structured.IsObject() && result.structured.GetBool("persisted", false)) {
            McpAnnotateCommittedRevision(result, doc_.Revision());
        }
        return result;
    }

    std::string Mode() const override { return "standalone"; }
    void SetToolTimeout(uint32_t ms) { toolTimeoutMs_ = ms; }

private:
    McpDocument doc_;
    McpToolRegistry registry_ = McpToolRegistry::Builtin();
    uint32_t toolTimeoutMs_ = kMcpDefaultToolTimeoutMs;
};

class BridgeExecutor : public ToolExecutor {
public:
    std::vector<McpToolDefinition> ListTools() override {
        // The editor's registry is authoritative when a bridge is live.
        // McpServerHandler queries this once per tools/list (and reuses that
        // list for tools/call validation), so no extra round trip per call.
        JsonValue req = JsonValue::MakeObject();
        req["jsonrpc"] = JStr("2.0");
        req["id"] = JsonValue::MakeString("bridge-list");
        req["method"] = JStr("tools/list");
        Result<std::string> res = RoundTrip(SerializeJson(req, 0), 5'000);
        if (res.Ok()) {
            JsonValue msg;
            std::string err;
            if (ParseJson(res.value, msg, &err) && msg.IsObject()) {
                const JsonValue* result = msg.Find("result");
                const JsonValue* tools = result ? result->Find("tools") : nullptr;
                if (tools && tools->IsArray()) {
                    std::vector<McpToolDefinition> defs;
                    for (const JsonValue& t : tools->arrayVal) {
                        McpToolDefinition d;
                        d.name = t.GetString("name");
                        d.description = t.GetString("description");
                        const JsonValue* schema = t.Find("inputSchema");
                        d.inputSchema = (schema && schema->IsObject()) ? *schema : JsonValue::MakeObject();
                        const JsonValue* annotations = t.Find("annotations");
                        d.readOnly = annotations && annotations->GetBool("readOnlyHint", false);
                        if (!d.name.empty()) defs.push_back(std::move(d));
                    }
                    if (!defs.empty()) {
                        bridgeLive_ = true;
                        return defs;
                    }
                }
            }
        }
        bridgeLive_ = false;
        lastError_ = res.Ok() ? std::string() : res.error.message;
        return McpToolRegistry::Builtin().Definitions();
    }

    McpToolResult Call(const std::string& name, const JsonValue& args,
                       const std::shared_ptr<std::atomic<bool>>& cancelFlag) override {
        cancelFlag_ = cancelFlag;
        JsonValue req = JsonValue::MakeObject();
        req["jsonrpc"] = JStr("2.0");
        req["id"] = JsonValue::MakeNumber(static_cast<double>(nextId_.fetch_add(1) + 1));
        req["method"] = JStr("tools/call");
        JsonValue params = JsonValue::MakeObject();
        params["name"] = JStr(name);
        params["arguments"] = args.IsObject() ? args : JsonValue::MakeObject();
        req["params"] = std::move(params);
        const uint32_t timeout = callTimeoutMs_;
        Result<std::string> res = RoundTrip(SerializeJson(req, 0), timeout);
        if (!res.Ok()) {
            const std::string& m = res.error.message;
            if (m.rfind(kMcpBridgeErrTimeout, 0) == 0) {
                client_.SendCancel(req.Find("id") ? *req.Find("id") : JsonValue::MakeNull());
                client_.Close();
                return McpToolResult::Fail(mcp::kErrTimeout,
                    "the editor did not answer within " + std::to_string(timeout) + " ms; a cancellation was sent. The edit may still complete in the editor.");
            }
            client_.Close();
            const bool unavailable = m.rfind(kMcpBridgeErrUnavailable, 0) == 0 || m.rfind(kMcpBridgeErrAuth, 0) == 0 ||
                                     m.rfind(kMcpBridgeErrUserMismatch, 0) == 0;
            return McpToolResult::Fail(unavailable ? mcp::kErrNotConfigured : mcp::kErrInternal,
                "editor bridge: " + m + ". Open the project in MortalSC and enable the assistant (智能助手) so the bridge is announced.");
        }
        JsonValue msg;
        std::string err;
        if (!ParseJson(res.value, msg, &err) || !msg.IsObject()) {
            return McpToolResult::Fail(mcp::kErrInternal, "editor bridge returned malformed JSON: " + err);
        }
        const JsonValue* result = msg.Find("result");
        if (result && result->IsObject()) {
            // tools/call result: {content, isError?, structuredContent}
            McpToolResult out;
            out.ok = !result->GetBool("isError", false);
            const JsonValue* content = result->Find("content");
            if (content && content->IsArray() && !content->arrayVal.empty()) out.text = content->arrayVal.front().GetString("text");
            const JsonValue* structured = result->Find("structuredContent");
            out.structured = (structured && structured->IsObject()) ? *structured : JsonValue::MakeObject();
            const JsonValue* e = out.structured.Find("error");
            if (e && e->IsObject()) {
                out.errorCode = e->GetString("code");
                out.errorMessage = e->GetString("message");
            } else if (!out.ok) {
                out.errorCode = mcp::kErrInternal;
                out.errorMessage = out.text;
            }
            return out;
        }
        const JsonValue* error = msg.Find("error");
        if (error && error->IsObject()) {
            const int64_t code = error->GetInt("code", 0);
            if (code == static_cast<int>(McpRpcErrorCode::InvalidParams)) {
                return McpToolResult::Fail(mcp::kErrInvalidParams, "editor: " + error->GetString("message"));
            }
            if (code == static_cast<int>(McpRpcErrorCode::ToolUnavailable)) {
                return McpToolResult::Fail(mcp::kErrNotConfigured, "editor: " + error->GetString("message"));
            }
            return McpToolResult::Fail(mcp::kErrInternal, "editor JSON-RPC error " + std::to_string(code) + ": " + error->GetString("message"));
        }
        return McpToolResult::Fail(mcp::kErrInternal, "editor bridge returned neither result nor error");
    }

    void Cancel(const JsonValue& requestId) override {
        (void)requestId;
        // Bridge requests carry their own numeric id; cancel the last one.
        // nextId_ is atomic: the reader thread may land here while the main
        // thread is already preparing the next request.
        if (client_.Connected()) {
            JsonValue id = JsonValue::MakeNumber(static_cast<double>(nextId_.load()));
            client_.SendCancel(id);
        }
    }

    std::string Mode() const override { return "bridge"; }
    bool Live() const { return bridgeLive_; }
    void SetCallTimeout(uint32_t ms) { callTimeoutMs_ = ms; }

private:
    // Ensures the bridge connection (handshake + MCP initialize) and performs
    // one request/response round trip. Reconnects once on a stale pipe.
    Result<std::string> RoundTrip(const std::string& line, uint32_t timeoutMs) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!client_.Connected()) {
                Result<McpBridgeEndpoint> ep = ReadMcpBridgeFile();
                if (!ep.Ok()) return Result<std::string>::Failure(ep.error);
                Result<bool> connected = client_.Connect(ep.value);
                if (!connected.Ok()) return Result<std::string>::Failure(connected.error);
                JsonValue init = JsonValue::MakeObject();
                init["jsonrpc"] = JStr("2.0");
                init["id"] = JsonValue::MakeString("bridge-init");
                init["method"] = JStr("initialize");
                JsonValue p = JsonValue::MakeObject();
                p["protocolVersion"] = JStr(kMcpProtocolVersion);
                p["capabilities"] = JsonValue::MakeObject();
                JsonValue ci = JsonValue::MakeObject();
                ci["name"] = JStr(kMcpServerName);
                ci["version"] = JStr(kMcpServerVersion);
                p["clientInfo"] = std::move(ci);
                init["params"] = std::move(p);
                Result<std::string> initRes = client_.Call(SerializeJson(init, 0), kMcpBridgeHandshakeTimeoutMs);
                if (!initRes.Ok()) { client_.Close(); return Result<std::string>::Failure(initRes.error); }
                JsonValue ready = JsonValue::MakeObject();
                ready["jsonrpc"] = JStr("2.0");
                ready["method"] = JStr("notifications/initialized");
                client_.SendNotification(ready); // never answered
            }
            Result<std::string> res = client_.Call(line, timeoutMs);
            if (res.Ok()) return res;
            if (attempt == 0 && res.error.message.rfind(kMcpBridgeErrClosed, 0) == 0) {
                client_.Close();
                continue;
            }
            return res;
        }
        return Result<std::string>::Failure(ErrorCode::RuntimeError, std::string(kMcpBridgeErrClosed) + ": bridge connection lost");
    }

    McpBridgeClient client_;
    McpToolRegistry registry_ = McpToolRegistry::Builtin();
    std::shared_ptr<std::atomic<bool>> cancelFlag_;
    std::atomic<uint64_t> nextId_{ 0 };   // last bridge request id (reader thread reads it in Cancel)
    uint32_t callTimeoutMs_ = kMcpBridgeDefaultCallTimeoutMs;
    bool bridgeLive_ = false;
    std::string lastError_;
};

// ---------------------------------------------------------------------------
// serve loop
// ---------------------------------------------------------------------------

int Serve(Options& opts) {
    std::unique_ptr<ToolExecutor> executor;
    std::string announce;
    if (opts.bridge) {
        auto bridge = std::make_unique<BridgeExecutor>();
        bridge->SetCallTimeout(opts.bridgeCallTimeoutMs);
        executor = std::move(bridge);
        announce = "bridge mode: tools are forwarded to the open editor via " + GetMcpBridgeFilePathUtf8();
    } else {
        Result<McpDocument> doc = McpDocument::Open(opts.packageDirUtf8);
        if (!doc.Ok()) {
            LogStderr("cannot open package: " + doc.error.message);
            return 2;
        }
        auto standalone = std::make_unique<StandaloneExecutor>(std::move(doc.value));
        standalone->SetToolTimeout(opts.toolTimeoutMs);
        executor = std::move(standalone);
        announce = "standalone mode: editing " + opts.packageDirUtf8;
    }
    ToolExecutor* exec = executor.get();

    std::shared_ptr<std::atomic<bool>> inFlight = std::make_shared<std::atomic<bool>>(false);
    StdioReader reader([&exec](const JsonValue& requestId) { exec->Cancel(requestId); });
    McpServerHandler handler(
        [exec]() { return exec->ListTools(); },
        [exec, &inFlight](const std::string& name, const JsonValue& args, const std::shared_ptr<std::atomic<bool>>& cancelFlag) {
            return exec->Call(name, args, cancelFlag);
        });

    reader.Start();
    LogStderr("serve started (" + announce + ", tool timeout " + std::to_string(opts.toolTimeoutMs) + " ms)");

    for (;;) {
        std::string line;
        if (!reader.Pop(line)) break;
        if (line == "__TOO_LARGE__") {
            WriteStdoutLine(McpSerializeRpcMessage(McpMakeRpcError(JsonValue::MakeNull(), static_cast<int>(McpRpcErrorCode::InvalidRequest),
                                                                   "Invalid Request: message exceeds " + std::to_string(kMcpMaxMessageBytes) + " bytes.")));
            continue;
        }
        JsonValue peek;
        std::string peekErr;
        const JsonValue id = (ParseJson(line, peek, &peekErr) && peek.IsObject() && peek.Find("id") && McpIsValidRpcId(*peek.Find("id")))
                                 ? *peek.Find("id") : JsonValue::MakeNull();
        auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
        const std::string method = (peek.IsObject()) ? peek.GetString("method") : std::string();
        const bool isToolCall = method == "tools/call";
        if (isToolCall) {
            *cancelFlag = false;
            reader.SetInFlight(id, cancelFlag);
        }
        const auto t0 = std::chrono::steady_clock::now();
        McpServerHandler::Outcome outcome = handler.HandleLine(line, cancelFlag);
        if (isToolCall) reader.ClearInFlight();
        if (opts.verbose && (isToolCall || method == "initialize")) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            LogStderr(method + " took " + std::to_string(ms) + " ms");
        }
        if (outcome.kind == McpServerHandler::Outcome::Kind::Response) {
            WriteStdoutLine(McpSerializeRpcMessage(outcome.response));
        }
        if (cancelFlag->load() && isToolCall) {
            LogStderr("tool call reported after cancellation");
        }
    }
    LogStderr("stdin closed; exiting");
    return 0;
}

} // namespace

// wmain: command-line arguments are taken from the wide-character CRT entry
// point so a --package path outside the active code page (for example a
// Chinese directory name on a non-Chinese system) survives into UTF-8 instead
// of being replaced by '?' by the ANSI CRT. MSVC selects wmainCRTStartup
// automatically for a console application defining wmain (UNICODE is set for
// this target).
int wmain(int argc, wchar_t** argv) {
    // Pure binary UTF-8 channels; nothing else ever touches stdout.
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);

    // argv[0] must stay present for ParseOptions' 1-based loop; keep the
    // narrow copies alive until ParseOptions has returned.
    std::vector<std::string> utf8Args;
    utf8Args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) utf8Args.push_back(WideArgToUtf8(argv[i]));
    std::vector<char*> narrowArgv;
    narrowArgv.reserve(utf8Args.size());
    for (std::string& a : utf8Args) narrowArgv.push_back(a.empty() ? const_cast<char*>("") : &a[0]);

    Options opts;
    std::string error;
    if (!ParseOptions(argc, narrowArgv.data(), opts, error)) {
        // Usage problems are reported on stderr: stdout stays reserved for JSON-RPC.
        (void)std::fputs(("mortalsc-mcp: " + error + "\n").c_str(), stderr);
        PrintHelp(stderr);
        return 1;
    }
    if (opts.mode == "version") { PrintVersion(); return 0; }
    if (opts.mode == "help") { PrintHelp(stdout); return 0; }
    if (opts.mode == "list-tools") return PrintToolList();
    return Serve(opts);
}
