#include "mortalsc/mcp_bridge.h"

#include "mortalsc/app_paths.h"
#include "mortalsc/logger.h"

#include <atomic>
#include <filesystem>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>

namespace mortalsc {

namespace {

using WindowsErrorInfo = ErrorInfo;

std::string LastErrorUtf8(const char* what) {
    return std::string(what) + " (Win32 error " + std::to_string(GetLastError()) + ")";
}

ErrorInfo BridgeError(const char* code, const std::string& detail) {
    return ErrorInfo::Make(ErrorCode::RuntimeError, std::string(code) + ": " + detail);
}

ErrorInfo BridgeErrorWin32(const char* code, const char* what) {
    return BridgeError(code, LastErrorUtf8(what));
}

// Current process user SID (allocated with LocalFree by the caller).
bool QueryUserSid(HANDLE token, PSID* outSid, std::vector<uint8_t>& storage) {
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) return false;
    storage.resize(size);
    if (!GetTokenInformation(token, TokenUser, storage.data(), size, &size)) return false;
    *outSid = reinterpret_cast<TOKEN_USER*>(storage.data())->User.Sid;
    return true;
}

std::string SidToString(PSID sid) {
    LPWSTR str = nullptr;
    if (!ConvertSidToStringSidW(sid, &str) || !str) return {};
    std::string out = WideToUtf8(str);
    LocalFree(str);
    return out;
}

bool SidOfProcessUser(DWORD pid, std::string& outSid, std::vector<uint8_t>& storage) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    HANDLE token = nullptr;
    BOOL ok = OpenProcessToken(process, TOKEN_QUERY, &token);
    CloseHandle(process);
    if (!ok || !token) return false;
    PSID sid = nullptr;
    const bool got = QueryUserSid(token, &sid, storage);
    if (got) outSid = SidToString(sid);
    CloseHandle(token);
    return got && !outSid.empty();
}

// DACL with exactly one ACE (GENERIC_ALL, current user), protected against
// inheritance. `acl` must stay alive until CreateNamedPipe returned.
bool BuildCurrentUserOnlySecurity(SECURITY_DESCRIPTOR& sd, SECURITY_ATTRIBUTES& sa, PACL* outAcl) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) || !token) return false;
    std::vector<uint8_t> storage;
    PSID sid = nullptr;
    const bool got = QueryUserSid(token, &sid, storage);
    CloseHandle(token);
    if (!got) return false;
    EXPLICIT_ACCESSW ea{};
    BuildTrusteeWithSidW(&ea.Trustee, sid);
    ea.grfAccessPermissions = GENERIC_ALL;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    PACL acl = nullptr;
    if (SetEntriesInAclW(1, &ea, nullptr, &acl) != ERROR_SUCCESS || !acl) return false;
    // SE_DACL_PROTECTED: nothing inherited from the object directory may add
    // ACEs (the DACL stays exactly the one ACE below).
    if (!InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED) ||
        !SetSecurityDescriptorDacl(&sd, TRUE, acl, FALSE)) {
        LocalFree(acl);
        return false;
    }
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = &sd;
    sa.bInheritHandle = FALSE;
    *outAcl = acl;
    return true;
}

constexpr DWORD kPipeRejectRemoteClients = 0x00000008; // PIPE_REJECT_REMOTE_CLIENTS
constexpr size_t kMaxLineBytes = McpBridgeServer::kMaxLineBytes; // one bridge line at most 8 MB
constexpr size_t kMaxHandshakeLineBytes = 16u * 1024u;           // handshake JSON is ~100 bytes; cap tightly before auth

// Overlapped line reader for byte-type pipes with a residual buffer and a
// read that may stay pending across a timeout.
class LineReader {
public:
    explicit LineReader(HANDLE pipe, size_t maxLineBytes = kMaxLineBytes)
        : pipe_(pipe), maxLineBytes_(maxLineBytes) {
        event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        buf_.resize(64 * 1024);
    }
    ~LineReader() {
        if (readPending_) {
            // Cancel, then drain: the kernel writes the status into ov_ at
            // completion, so the I/O must be finished before ov_ goes away.
            CancelIoEx(pipe_, nullptr);
            DWORD ignored = 0;
            GetOverlappedResult(pipe_, &ov_, &ignored, TRUE);
            readPending_ = false;
        }
        if (event_) CloseHandle(event_);
    }
    LineReader(const LineReader&) = delete;
    LineReader& operator=(const LineReader&) = delete;

    // Returns true when a complete line (without "\n") was placed in `line`.
    // timedOut = no line within timeoutMs; eof = pipe closed / error;
    // stopped = the stop event fired (read may still be pending; it is kept);
    // oversized = the unfinished line exceeded kMaxLineBytes (caller must
    // answer with an error and disconnect: an endless stream without a
    // newline would otherwise grow `pending_` without bound).
    bool ReadLine(std::string& line, DWORD timeoutMs, HANDLE stopEvent, bool& timedOut, bool& eof, bool& stopped) {
        timedOut = false;
        eof = false;
        stopped = false;
        oversized_ = false;
        const bool hasDeadline = (timeoutMs != INFINITE);
        const auto deadline = hasDeadline
            ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs))
            : std::chrono::steady_clock::time_point::max();
        for (;;) {
            const size_t nl = pending_.find('\n');
            if (nl != std::string::npos) {
                if (nl > maxLineBytes_) {
                    pending_.clear();
                    oversized_ = true;
                    return false;
                }
                line = pending_.substr(0, nl);
                pending_.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                return true;
            }
            if (pending_.size() > maxLineBytes_) {
                // Drop the garbage so the next connection starts clean.
                pending_.clear();
                oversized_ = true;
                return false;
            }
            if (!readPending_) {
                ResetEvent(event_);
                // The OVERLAPPED the kernel completes into must outlive this
                // call: always hand out the member, never a stack copy.
                ov_ = OVERLAPPED{};
                ov_.hEvent = event_;
                DWORD got = 0;
                if (!ReadFile(pipe_, buf_.data(), static_cast<DWORD>(buf_.size()), &got, &ov_)) {
                    const DWORD err = GetLastError();
                    if (err == ERROR_IO_PENDING) {
                        readPending_ = true;
                    } else if (err == ERROR_HANDLE_EOF || err == ERROR_BROKEN_PIPE || err == ERROR_OPERATION_ABORTED ||
                               err == ERROR_NO_DATA) {
                        eof = true;
                        return false;
                    } else {
                        eof = true;
                        return false;
                    }
                } else {
                    // Synchronous completion (data already buffered).
                    pending_.append(buf_.data(), got);
                    if (got == 0) { eof = true; return false; }
                    continue;
                }
            }
            DWORD waitMs = INFINITE;
            if (hasDeadline) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    timedOut = true;
                    return false;
                }
                waitMs = static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
                if (waitMs == 0) waitMs = 1;
            }
            HANDLE waits[2] = { event_, stopEvent };
            const DWORD count = stopEvent ? 2 : 1;
            DWORD w = WaitForMultipleObjects(count, waits, FALSE, waitMs);
            if (w == WAIT_OBJECT_0) {
                DWORD got = 0;
                if (!GetOverlappedResult(pipe_, &ov_, &got, FALSE)) {
                    readPending_ = false;
                    eof = true;
                    return false;
                }
                readPending_ = false;
                if (got == 0) { eof = true; return false; }
                pending_.append(buf_.data(), got);
                continue;
            }
            if (stopEvent && w == WAIT_OBJECT_0 + 1) {
                stopped = true;
                return false;
            }
            if (w == WAIT_TIMEOUT) {
                timedOut = true;
                return false;
            }
            eof = true;
            return false;
        }
    }

    // True after ReadLine returned false because the unfinished line exceeded
    // McpBridgeServer::kMaxLineBytes (no newline within 8 MB).
    bool Oversized() const noexcept { return oversized_; }

private:
    HANDLE pipe_;
    size_t maxLineBytes_ = kMaxLineBytes;
    HANDLE event_ = nullptr;
    OVERLAPPED ov_{};
    bool readPending_ = false;
    bool oversized_ = false;
    std::string pending_;
    std::vector<char> buf_;
};

// Writes one line and returns when every byte is on the pipe. Works for
// synchronous and overlapped handles: an OVERLAPPED with its own event is
// always passed (a NULL one on an overlapped handle completes into a
// dangling stack status block) and awaited until the write finishes.
bool WriteLineBlocking(HANDLE pipe, const std::string& line) {
    std::string out = line;
    if (out.empty() || out.back() != '\n') out.push_back('\n');
    const char* p = out.data();
    size_t remaining = out.size();
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!event) return false;
    bool ok = true;
    while (remaining > 0) {
        OVERLAPPED ov{};
        ov.hEvent = event;
        DWORD written = 0;
        if (!WriteFile(pipe, p, static_cast<DWORD>(remaining), &written, &ov)) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING || !GetOverlappedResult(pipe, &ov, &written, TRUE)) { ok = false; break; }
        }
        if (written == 0) { ok = false; break; }
        p += written;
        remaining -= written;
    }
    CloseHandle(event);
    return ok;
}

std::string TrimTrailing(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    return s;
}

// DACL part of a security descriptor as SDDL ("D:P(A;;GA;;;S-1-5-...)").
Result<std::string> SddlOfSecurityDescriptor(PSECURITY_DESCRIPTOR sd) {
    LPWSTR sddl = nullptr;
    std::string out;
    if (ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &sddl, nullptr) && sddl) {
        out = WideToUtf8(sddl);
        LocalFree(sddl);
    }
    LocalFree(sd);
    if (out.empty()) return Result<std::string>::Failure(BridgeError(kMcpBridgeErrUnavailable, "cannot format the pipe DACL"));
    return Result<std::string>::Success(std::move(out));
}

JsonValue MessageId(const JsonValue& msg) {
    const JsonValue* id = msg.Find("id");
    return (id && McpIsValidRpcId(*id)) ? *id : JsonValue::MakeNull();
}

bool SameJsonScalar(const JsonValue& a, const JsonValue& b) {
    if (a.type != b.type) return false;
    switch (a.type) {
        case JsonValue::Type::Number: return a.numberVal == b.numberVal;
        case JsonValue::Type::String: return a.stringVal == b.stringVal;
        case JsonValue::Type::Bool: return a.boolVal == b.boolVal;
        case JsonValue::Type::Null: return true;
        default: return false;
    }
}

} // namespace

// ---------------------------------------------------------------------------
// Endpoint file
// ---------------------------------------------------------------------------

JsonValue McpBridgeEndpoint::ToJson() const {
    JsonValue j = JsonValue::MakeObject();
    j["pipeName"] = JsonValue::MakeString(pipeName);
    j["token"] = JsonValue::MakeString(token);
    j["pid"] = JsonValue::MakeNumber(serverPid);
    j["protocol"] = JsonValue::MakeNumber(protocol);
    j["serverVersion"] = JsonValue::MakeString(serverVersion);
    j["projectName"] = JsonValue::MakeString(projectName);
    return j;
}

Result<McpBridgeEndpoint> McpBridgeEndpoint::Parse(const JsonValue& json) {
    if (!json.IsObject()) return Result<McpBridgeEndpoint>::Failure(ErrorCode::InvalidArgument, "bridge endpoint must be a JSON object");
    McpBridgeEndpoint ep;
    ep.pipeName = json.GetString("pipeName");
    ep.token = json.GetString("token");
    ep.serverPid = static_cast<uint32_t>(json.GetInt("pid", 0));
    ep.protocol = static_cast<uint32_t>(json.GetInt("protocol", 0));
    ep.serverVersion = json.GetString("serverVersion");
    ep.projectName = json.GetString("projectName");
    if (ep.pipeName.empty() || ep.token.size() < 32 || ep.serverPid == 0 || ep.protocol == 0) {
        return Result<McpBridgeEndpoint>::Failure(ErrorCode::InvalidArgument, "bridge endpoint file is incomplete");
    }
    return Result<McpBridgeEndpoint>::Success(std::move(ep));
}

std::string GetMcpBridgeFilePathUtf8() {
    std::wstring env(1024, L'\0');
    const DWORD n = GetEnvironmentVariableW(L"MORTALSC_MCP_BRIDGE_FILE", env.data(), 1024);
    if (n > 0 && n < 1024) {
        env.resize(n);
        return WideToUtf8(env);
    }
    return PathToUtf8(PathFromUtf8(GetConfigDirUtf8()) / "mcp-bridge.json");
}

ErrorInfo WriteMcpBridgeFile(const McpBridgeEndpoint& endpoint) {
    return WriteLocalTextFileUtf8(GetMcpBridgeFilePathUtf8(), SerializeJson(endpoint.ToJson(), 2) + "\n");
}

Result<McpBridgeEndpoint> ReadMcpBridgeFile() {
    Result<std::string> text = ReadLocalTextFileUtf8(GetMcpBridgeFilePathUtf8());
    if (!text.Ok()) return Result<McpBridgeEndpoint>::Failure(text.error);
    if (text.value.empty()) {
        return Result<McpBridgeEndpoint>::Failure(ErrorCode::InvalidState,
            std::string(kMcpBridgeErrUnavailable) + ": no editor bridge is running (" + GetMcpBridgeFilePathUtf8() + " is empty)");
    }
    JsonValue json;
    std::string err;
    if (!ParseJson(text.value, json, &err)) {
        return Result<McpBridgeEndpoint>::Failure(ErrorCode::InvalidArgument, "bridge endpoint file is not valid JSON: " + err);
    }
    return McpBridgeEndpoint::Parse(json);
}

void RemoveMcpBridgeFile(const McpBridgeEndpoint& endpoint) {
    Result<McpBridgeEndpoint> current = ReadMcpBridgeFile();
    if (current.Ok() && current.value.pipeName == endpoint.pipeName && current.value.serverPid == endpoint.serverPid) {
        std::error_code ec;
        std::filesystem::remove(PathFromUtf8(GetMcpBridgeFilePathUtf8()), ec);
    }
}

std::string McpRandomTokenHex(size_t bytes) {
    std::vector<unsigned char> buf(bytes, 0);
    if (BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        // Fallback: never return a predictable token; mix the clock + QPC.
        for (size_t i = 0; i < bytes; ++i) buf[i] = static_cast<unsigned char>((NowQpc100ns() >> ((i % 8) * 8)) & 0xFF);
    }
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (unsigned char b : buf) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0xF]);
    }
    return out;
}

std::string MakeMcpPipeName() {
    return "\\\\.\\pipe\\mortalsc-mcp-" + std::to_string(GetCurrentProcessId()) + "-" + McpRandomTokenHex(8);
}

bool McpBridgeShouldRun(bool projectOpen, bool assistantConfigured) noexcept {
    return projectOpen && assistantConfigured;
}

Result<std::string> CurrentUserSidString() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) || !token) {
        return Result<std::string>::Failure(BridgeErrorWin32(kMcpBridgeErrUnavailable, "OpenProcessToken"));
    }
    std::vector<uint8_t> storage;
    PSID sid = nullptr;
    const bool got = QueryUserSid(token, &sid, storage);
    std::string out = got ? SidToString(sid) : std::string();
    CloseHandle(token);
    if (!got || out.empty()) return Result<std::string>::Failure(BridgeError(kMcpBridgeErrUnavailable, "cannot query the current user SID"));
    return Result<std::string>::Success(std::move(out));
}

Result<std::string> DescribeMcpPipeDacl(const std::string& pipeName) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    PACL dacl = nullptr;
    const DWORD rc = GetNamedSecurityInfoW(Utf8ToWide(pipeName).c_str(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION,
                                           nullptr, nullptr, &dacl, nullptr, &sd);
    if (rc != ERROR_SUCCESS || !sd) {
        return Result<std::string>::Failure(BridgeError(kMcpBridgeErrUnavailable, "GetNamedSecurityInfo failed (" + std::to_string(rc) + ")"));
    }
    return SddlOfSecurityDescriptor(sd);
}

namespace {

// SDDL (DACL part) of an open kernel object handle, e.g. the server's own
// listening pipe instance. Works while the pipe is busy; never connects.
Result<std::string> DescribeHandleDacl(HANDLE h) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    PACL dacl = nullptr;
    const DWORD rc = GetSecurityInfo(h, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd);
    if (rc != ERROR_SUCCESS || !sd) {
        return Result<std::string>::Failure(BridgeError(kMcpBridgeErrUnavailable, "GetSecurityInfo failed (" + std::to_string(rc) + ")"));
    }
    return SddlOfSecurityDescriptor(sd);
}

} // namespace

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------

struct McpBridgeServer::Impl : public std::enable_shared_from_this<McpBridgeServer::Impl> {
    std::thread thread;
    std::atomic<bool> stop{false};
    std::atomic<bool> running{false};
    HANDLE stopEvent = nullptr;
    McpBridgeEndpoint endpoint;
    Handler handler;
    std::string startError;
    std::string serverSid;                   // user SID every client must present
    std::atomic<uint64_t> connections{0};
    std::atomic<uint64_t> rejected{0};
    std::string pipeDaclSddl;             // SDDL of the current listening instance (mutex)

    // Current connection state (server thread + reply callbacks).
    std::mutex mutex;
    std::deque<JsonValue> queue;            // waiting requests
    std::shared_ptr<std::atomic<bool>> inFlightCancel;
    JsonValue inFlightId = JsonValue::MakeNull();
    bool inFlight = false;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    // Monotonic per accepted connection. A reply captured for connection N
    // is dropped when connection N is gone (the handler may still be
    // running on its own thread after the client vanished), so a stale
    // response can never be written into a newer client's pipe.
    uint64_t connectionId = 0;

    // --- helpers (server thread only unless noted) ---
    bool WriteLine(const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex);
        if (stop.load() || pipe == INVALID_HANDLE_VALUE) return false;
        return WriteLineBlocking(pipe, line);
    }

    // Marks the connection dead: flips the in-flight cancel flag and
    // invalidates `pipe` BEFORE the caller disconnects/closes the handle, so
    // no reply can write into a handle that is about to be reused.
    void RetireConnectionLocked() {
        if (inFlightCancel) inFlightCancel->store(true);
        inFlight = false;
        inFlightCancel.reset();
        inFlightId = JsonValue::MakeNull();
        pipe = INVALID_HANDLE_VALUE;
        queue.clear();
        ++connectionId;
    }

    void DispatchNext() {
        std::shared_ptr<Impl> self = shared_from_this();
        JsonValue msg;
        std::shared_ptr<std::atomic<bool>> cancel;
        uint64_t connId = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (inFlight || queue.empty() || !handler || pipe == INVALID_HANDLE_VALUE) return;
            inFlight = true;
            msg = std::move(queue.front());
            queue.pop_front();
            inFlightId = MessageId(msg);
            cancel = std::make_shared<std::atomic<bool>>(false);
            inFlightCancel = cancel;
            connId = connectionId;
        }
        const uint64_t myConnection = connId;
        Reply reply = [self, myConnection](const std::string& responseLine) {
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                // A reply of a retired connection is dropped completely: check
                // connectionId AND write under the same lock so a newer
                // connection can never receive a stale response.
                if (myConnection != self->connectionId) return;
                self->inFlight = false;
                self->inFlightCancel.reset();
                self->inFlightId = JsonValue::MakeNull();
                if (!responseLine.empty() && !self->stop.load() && self->pipe != INVALID_HANDLE_VALUE) {
                    WriteLineBlocking(self->pipe, responseLine);
                }
            }
            self->DispatchNext();
        };
        if (stop.load()) {
            reply("");
            return;
        }
        handler(msg, cancel, reply);
    }

    // Verifies the client (same user SID, correct token, known protocol).
    // Counts the rejection BEFORE answering so it is observable as soon as the
    // client reads the reply. Must be called on the server thread. `flush` is
    // cleared when the client is still writing an oversized handshake line:
    // FlushFileBuffers would then block until it reads, i.e. forever.
    bool Authenticate(HANDLE h, bool& flush) {
        bool ok = false;
        bool skipReplyWrite = false;
        do {
            ULONG clientPid = 0;
            if (!GetNamedPipeClientProcessId(h, &clientPid)) break;
            std::string clientSid;
            std::vector<uint8_t> storage;
            if (!SidOfProcessUser(clientPid, clientSid, storage)) break;
            if (serverSid.empty() || clientSid != serverSid) {
                LogWarn("[mcp-bridge] rejected a client with a different user SID (pid " + std::to_string(clientPid) + ")");
                break;
            }
            LineReader reader(h, kMaxHandshakeLineBytes);
            std::string line;
            bool timedOut = false, eof = false, stoppedFlag = false;
            const bool gotLine = reader.ReadLine(line, kMcpBridgeHandshakeTimeoutMs, stopEvent, timedOut, eof, stoppedFlag);
            if (reader.Oversized()) {
                // Check Oversized() BEFORE breaking on !gotLine: ReadLine
                // returns false on oversized input. Never call FlushFileBuffers
                // (or block writing) on a client streaming endless bytes.
                LogWarn("[mcp-bridge] rejected a client whose handshake exceeded the line limit");
                flush = false;
                skipReplyWrite = true;
                break;
            }
            if (!gotLine) {
                // Timeout, EOF, or server stop: do not block in FlushFileBuffers.
                flush = false;
                if (stoppedFlag || eof || timedOut) skipReplyWrite = true;
                break;
            }
            if (line.empty()) break;
            JsonValue hello;
            std::string err;
            if (!ParseJson(line, hello, &err) || !hello.IsObject()) break;
            std::string type = hello.GetString("type");
            std::string token = hello.GetString("token");
            uint32_t proto = static_cast<uint32_t>(hello.GetInt("protocol", 0));
            ok = type == "hello" && proto >= 1 && proto <= kMcpBridgeProtocol && token.size() == endpoint.token.size() && token == endpoint.token;
        } while (false);
        if (!ok) rejected.fetch_add(1);
        if (!skipReplyWrite) {
            JsonValue reply = JsonValue::MakeObject();
            reply["type"] = JsonValue::MakeString(ok ? "ok" : "error");
            reply["protocol"] = JsonValue::MakeNumber(kMcpBridgeProtocol);
            reply["server"] = JsonValue::MakeString("mortalsc-editor");
            reply["pid"] = JsonValue::MakeNumber(GetCurrentProcessId());
            if (!ok) reply["code"] = JsonValue::MakeString("AUTH_FAILED");
            WriteLineBlocking(h, SerializeJson(reply, 0));
        }
        return ok;
    }

    // Serves one authenticated connection until it closes. Returns false
    // when it ended because of an oversized line: such a client may still be
    // writing (an endless stream without a newline never reads), and
    // FlushFileBuffers would then block the server thread for good.
    bool ServeConnection(HANDLE h) {
        LineReader reader(h);
        std::string line;
        for (;;) {
            bool timedOut = false, eof = false, stoppedFlag = false;
            if (!reader.ReadLine(line, 250, stopEvent, timedOut, eof, stoppedFlag)) {
                if (timedOut) continue;
                if (reader.Oversized()) {
                    LogWarn("[mcp-bridge] dropping a connection whose line exceeded " + std::to_string(kMaxLineBytes) + " bytes");
                    WriteLine(McpSerializeRpcMessage(McpMakeRpcError(JsonValue::MakeNull(), static_cast<int>(McpRpcErrorCode::InvalidRequest),
                        "Invalid Request: a bridge line exceeds " + std::to_string(kMaxLineBytes) + " bytes.")));
                    return false;
                }
                return true;
            }
            if (line.empty()) continue;
            JsonValue msg;
            std::string err;
            if (!ParseJson(line, msg, &err)) {
                WriteLine(McpSerializeRpcMessage(McpMakeRpcError(JsonValue::MakeNull(), static_cast<int>(McpRpcErrorCode::ParseError), "Parse error: " + err)));
                continue;
            }
            if (!msg.IsObject()) {
                WriteLine(McpSerializeRpcMessage(McpMakeRpcError(JsonValue::MakeNull(), static_cast<int>(McpRpcErrorCode::InvalidRequest), "Invalid Request")));
                continue;
            }
            const JsonValue* method = msg.Find("method");
            const JsonValue* id = msg.Find("id");
            const bool isNotification = (id == nullptr);
            if (method && method->IsString() && method->stringVal == "notifications/cancelled") {
                const JsonValue* params = msg.Find("params");
                const JsonValue* rid = params ? params->Find("requestId") : nullptr;
                std::lock_guard<std::mutex> lock(mutex);
                if (inFlight && inFlightCancel && rid && SameJsonScalar(*rid, inFlightId)) {
                    inFlightCancel->store(true);
                    LogInfo("[mcp-bridge] cancellation requested for in-flight tool call");
                }
                continue;
            }
            if (isNotification) continue; // other notifications never answered
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (queue.size() >= 64) {
                    queue.pop_front();
                }
                queue.push_back(std::move(msg));
            }
            DispatchNext();
        }
    }

    void ThreadMain(std::shared_ptr<Impl> self) {
        bool firstInstance = true;
        while (!stop.load()) {
            SECURITY_DESCRIPTOR sd{};
            SECURITY_ATTRIBUTES sa{};
            PACL acl = nullptr;
            if (!BuildCurrentUserOnlySecurity(sd, sa, &acl)) {
                startError = "cannot build the current-user pipe DACL";
                running = false;
                return;
            }
            HANDLE h = CreateNamedPipeW(Utf8ToWide(endpoint.pipeName).c_str(),
                                        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (firstInstance ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | kPipeRejectRemoteClients,
                                        1, 64 * 1024, 64 * 1024, 0, &sa);
            const DWORD createError = GetLastError();
            if (acl) LocalFree(acl);
            if (h == INVALID_HANDLE_VALUE) {
                startError = "CreateNamedPipe failed (Win32 error " + std::to_string(createError) + ")";
                running = false;
                return;
            }
            firstInstance = false;
            {
                // Describe the DACL from our own handle (never connects).
                std::lock_guard<std::mutex> lock(mutex);
                Result<std::string> d = DescribeHandleDacl(h);
                pipeDaclSddl = d.Ok() ? d.value : std::string();
            }
            OVERLAPPED ov{};
            ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            const BOOL connected = ConnectNamedPipe(h, &ov);
            if (!connected) {
                const DWORD err = GetLastError();
                if (err == ERROR_PIPE_CONNECTED) {
                    // already connected between CreateNamedPipe and ConnectNamedPipe
                } else if (err == ERROR_IO_PENDING) {
                    HANDLE waits[2] = { stopEvent, ov.hEvent };
                    const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                    DWORD ignored = 0;
                    if (w == WAIT_OBJECT_0) {
                        CancelIo(h);
                        GetOverlappedResult(h, &ov, &ignored, TRUE); // drain: ov is a local
                        CloseHandle(ov.hEvent);
                        CloseHandle(h);
                        break;
                    }
                    GetOverlappedResult(h, &ov, &ignored, TRUE);
                } else {
                    CloseHandle(ov.hEvent);
                    CloseHandle(h);
                    if (err == ERROR_ACCESS_DENIED && !firstInstance) {
                        // Another instance holds the name; retry with a fresh one.
                        endpoint.pipeName = MakeMcpPipeName();
                        WriteMcpBridgeFile(endpoint);
                        firstInstance = true;
                        continue;
                    }
                    startError = "ConnectNamedPipe failed (Win32 error " + std::to_string(err) + ")";
                    running = false;
                    return;
                }
            }
            CloseHandle(ov.hEvent);
            if (stop.load()) {
                std::lock_guard<std::mutex> lock(mutex);
                RetireConnectionLocked();
                CloseHandle(h);
                break;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                pipe = h;
                queue.clear();
                inFlight = false;
                inFlightCancel.reset();
                inFlightId = JsonValue::MakeNull();
            }
            bool flush = true;
            if (Authenticate(h, flush)) {
                connections.fetch_add(1);
                LogInfo("[mcp-bridge] client connected (" + endpoint.pipeName + ")");
                flush = ServeConnection(h);
            } else {
                LogWarn("[mcp-bridge] rejected a client (handshake failed)");
            }
            // Retire the connection FIRST (cancel + invalidate `pipe` under
            // the lock) so a late reply from an asynchronous handler can
            // never reach this handle; then tear the pipe down.
            bool stopping = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                stopping = stop.load();
                RetireConnectionLocked();
            }
            // FlushFileBuffers blocks until the client has read everything;
            // skip it while stopping so the UI thread's Stop() returns at
            // once, and after an oversized line (that client never reads).
            if (!stopping && flush) FlushFileBuffers(h);
            DisconnectNamedPipe(h);
            CloseHandle(h);
        }
    }
};

McpBridgeServer::McpBridgeServer() : impl_(std::make_shared<Impl>()) {}
McpBridgeServer::~McpBridgeServer() { Stop(); }

ErrorInfo McpBridgeServer::Start(Handler handler, const std::string& projectName) {
    Impl& im = *impl_;
    if (im.running.load() || im.thread.joinable()) {
        return ErrorInfo::Make(ErrorCode::InvalidState, "MCP bridge server is already running");
    }
    im.handler = std::move(handler);
    im.stop = false;
    im.startError.clear();
    Result<std::string> sid = CurrentUserSidString();
    if (!sid.Ok()) return sid.error;
    im.serverSid = sid.value;
    im.endpoint = McpBridgeEndpoint{};
    im.endpoint.pipeName = MakeMcpPipeName();
    im.endpoint.token = McpRandomTokenHex(32);
    im.endpoint.serverPid = GetCurrentProcessId();
    im.endpoint.protocol = kMcpBridgeProtocol;
    im.endpoint.serverVersion = kMcpServerVersion;
    im.endpoint.projectName = projectName;
    im.stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!im.stopEvent) return BridgeErrorWin32(kMcpBridgeErrUnavailable, "CreateEvent");
    im.running = true;
    std::shared_ptr<Impl> self = impl_;
    im.thread = std::thread([self]() { self->ThreadMain(self); });
    // Wait until the pipe exists (or failed) so the endpoint file is never
    // advertised before the pipe can be connected to.
    for (int i = 0; i < 200; ++i) {
        if (!im.running.load() || WaitNamedPipeW(Utf8ToWide(im.endpoint.pipeName).c_str(), 0) || GetLastError() != ERROR_FILE_NOT_FOUND) break;
        Sleep(5);
    }
    if (!im.running.load()) {
        if (im.thread.joinable()) im.thread.join();
        // The thread never got to serve: release the event and make sure a
        // half-written endpoint is not left behind.
        if (im.stopEvent) { CloseHandle(im.stopEvent); im.stopEvent = nullptr; }
        {
            std::lock_guard<std::mutex> lock(im.mutex);
            im.pipe = INVALID_HANDLE_VALUE;
            im.queue.clear();
            im.inFlight = false;
            im.inFlightCancel.reset();
        }
        RemoveMcpBridgeFile(im.endpoint);
        return BridgeError(kMcpBridgeErrUnavailable, im.startError);
    }
    ErrorInfo written = WriteMcpBridgeFile(im.endpoint);
    if (!written.Ok()) {
        Stop();
        return written;
    }
    LogInfo("[mcp-bridge] server listening on " + im.endpoint.pipeName);
    return ErrorInfo::Success();
}

void McpBridgeServer::Stop() {
    Impl& im = *impl_;
    if (!im.thread.joinable()) return;
    im.stop = true;
    // Flip the in-flight cancel flag and retire the active connection BEFORE
    // signalling the thread so an asynchronous handler releases immediately
    // and can never write to a closing pipe.
    {
        std::lock_guard<std::mutex> lock(im.mutex);
        im.RetireConnectionLocked();
    }
    if (im.stopEvent) SetEvent(im.stopEvent);
    if (im.thread.joinable()) im.thread.join();
    {
        std::lock_guard<std::mutex> lock(im.mutex);
        if (im.inFlightCancel) im.inFlightCancel->store(true);
        im.pipe = INVALID_HANDLE_VALUE;
        im.queue.clear();
        im.inFlight = false;
        im.inFlightCancel.reset();
    }
    im.running = false;
    RemoveMcpBridgeFile(im.endpoint);
    if (im.stopEvent) { CloseHandle(im.stopEvent); im.stopEvent = nullptr; }
}

bool McpBridgeServer::Running() const noexcept { return impl_->running.load(); }
const McpBridgeEndpoint& McpBridgeServer::Endpoint() const noexcept { return impl_->endpoint; }
uint64_t McpBridgeServer::ConnectionsServed() const noexcept { return impl_->connections.load(); }
uint64_t McpBridgeServer::RejectedConnections() const noexcept { return impl_->rejected.load(); }

Result<std::string> McpBridgeServer::DescribeDacl() const {
    Impl& im = *impl_;
    std::lock_guard<std::mutex> lock(im.mutex);
    if (im.pipeDaclSddl.empty()) {
        return Result<std::string>::Failure(BridgeError(kMcpBridgeErrUnavailable, "the pipe DACL has not been captured yet"));
    }
    return Result<std::string>::Success(im.pipeDaclSddl);
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------

struct McpBridgeClient::Impl {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    std::unique_ptr<LineReader> reader;
    mutable std::mutex writeMutex;   // guards `pipe` against Close()/Connected()
};

McpBridgeClient::McpBridgeClient() : impl_(std::make_unique<Impl>()) {}
McpBridgeClient::~McpBridgeClient() { Close(); }

Result<bool> McpBridgeClient::Connect(const McpBridgeEndpoint& endpoint, uint32_t timeoutMs) {
    Impl& im = *impl_;
    Close();
    const std::wstring name = Utf8ToWide(endpoint.pipeName);
    // WaitNamedPipe fails with ERROR_FILE_NOT_FOUND while the server re-creates
    // its single instance between two connections; retry within the budget.
    const ULONGLONG deadline = GetTickCount64() + (timeoutMs ? timeoutMs : 100);
    for (;;) {
        if (WaitNamedPipeW(name.c_str(), timeoutMs ? timeoutMs : 100)) break;
        const DWORD werr = GetLastError();
        if (werr != ERROR_FILE_NOT_FOUND || GetTickCount64() >= deadline) {
            return Result<bool>::Failure(BridgeErrorWin32(kMcpBridgeErrUnavailable, "WaitNamedPipe"));
        }
        Sleep(15);
    }
    // SECURITY_IDENTIFICATION: the server may identify but never impersonate us.
    // Overlapped so that the per-call timeout can interrupt a pending read.
    HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return Result<bool>::Failure(BridgeErrorWin32(kMcpBridgeErrUnavailable, "CreateFile on the bridge pipe"));
    }
    DWORD mode = PIPE_READMODE_BYTE | PIPE_WAIT;
    SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
    // The endpoint names the editor's PID: a pipe served by a different
    // process (stale endpoint file, name collision) is refused first, before
    // any process is opened or token is presented.
    ULONG serverPid = 0;
    if (!GetNamedPipeServerProcessId(h, &serverPid)) {
        CloseHandle(h);
        return Result<bool>::Failure(BridgeError(kMcpBridgeErrUserMismatch, "cannot identify the bridge server process"));
    }
    if (endpoint.serverPid != 0 && serverPid != endpoint.serverPid) {
        CloseHandle(h);
        return Result<bool>::Failure(BridgeError(kMcpBridgeErrUserMismatch,
            "the bridge pipe is served by process " + std::to_string(serverPid) + ", not the editor (" +
            std::to_string(endpoint.serverPid) + ") announced in the endpoint file"));
    }
    // Verify the server process belongs to our own user before presenting the token.
    std::string ownSid, serverSid;
    std::vector<uint8_t> storage;
    if (!SidOfProcessUser(serverPid, serverSid, storage)) {
        CloseHandle(h);
        return Result<bool>::Failure(BridgeError(kMcpBridgeErrUserMismatch, "cannot identify the bridge server process user"));
    }
    Result<std::string> own = CurrentUserSidString();
    if (!own.Ok() || own.value != serverSid) {
        CloseHandle(h);
        return Result<bool>::Failure(BridgeError(kMcpBridgeErrUserMismatch, "the bridge pipe is served by another user account"));
    }
    JsonValue hello = JsonValue::MakeObject();
    hello["type"] = JsonValue::MakeString("hello");
    hello["protocol"] = JsonValue::MakeNumber(endpoint.protocol ? endpoint.protocol : kMcpBridgeProtocol);
    hello["token"] = JsonValue::MakeString(endpoint.token);
    hello["client"] = JsonValue::MakeString("mortalsc-mcp");
    hello["pid"] = JsonValue::MakeNumber(GetCurrentProcessId());
    if (!WriteLineBlocking(h, SerializeJson(hello, 0))) {
        CloseHandle(h);
        return Result<bool>::Failure(BridgeErrorWin32(kMcpBridgeErrClosed, "bridge handshake write"));
    }
    LineReader reader(h);
    std::string line;
    bool timedOut = false, eof = false, stoppedFlag = false;
    if (!reader.ReadLine(line, kMcpBridgeHandshakeTimeoutMs, nullptr, timedOut, eof, stoppedFlag) || line.empty()) {
        CloseHandle(h);
        return Result<bool>::Failure(BridgeError(kMcpBridgeErrAuth, timedOut ? "handshake timed out" : "the editor closed the bridge"));
    }
    JsonValue reply;
    std::string err;
    if (!ParseJson(line, reply, &err) || reply.GetString("type") != "ok") {
        CloseHandle(h);
        return Result<bool>::Failure(BridgeError(kMcpBridgeErrAuth, "token rejected by the editor (" + reply.GetString("code") + ")"));
    }
    {
        std::lock_guard<std::mutex> lock(im.writeMutex);
        im.pipe = h;
        im.reader = std::make_unique<LineReader>(h);
    }
    return Result<bool>::Success(true);
}

Result<std::string> McpBridgeClient::Call(const std::string& requestLine, uint32_t timeoutMs) {
    Impl& im = *impl_;
    // The handle is copied under the write lock so a concurrent Close() can
    // never release it while WriteLineBlocking is using it. `reader` is only
    // ever touched by the calling (main) thread.
    {
        std::lock_guard<std::mutex> lock(im.writeMutex);
        if (im.pipe == INVALID_HANDLE_VALUE || !im.reader) {
            return Result<std::string>::Failure(BridgeError(kMcpBridgeErrClosed, "not connected"));
        }
        if (!WriteLineBlocking(im.pipe, requestLine)) {
            return Result<std::string>::Failure(BridgeErrorWin32(kMcpBridgeErrClosed, "bridge write"));
        }
    }
    std::string line;
    bool timedOut = false, eof = false, stoppedFlag = false;
    if (!im.reader->ReadLine(line, timeoutMs, nullptr, timedOut, eof, stoppedFlag)) {
        if (timedOut) return Result<std::string>::Failure(BridgeError(kMcpBridgeErrTimeout, "tool call timed out after " + std::to_string(timeoutMs) + " ms"));
        Close();
        return Result<std::string>::Failure(BridgeError(kMcpBridgeErrClosed, "the editor closed the bridge"));
    }
    return Result<std::string>::Success(std::move(line));
}

void McpBridgeClient::SendCancel(const JsonValue& requestId) {
    // Never read im.pipe outside writeMutex: Connected() takes writeMutex, and
    // SendNotification() serializes before taking writeMutex to check and write.
    if (!Connected()) return;
    JsonValue n = JsonValue::MakeObject();
    n["jsonrpc"] = JsonValue::MakeString("2.0");
    n["method"] = JsonValue::MakeString("notifications/cancelled");
    JsonValue params = JsonValue::MakeObject();
    params["requestId"] = requestId;
    n["params"] = std::move(params);
    SendNotification(n);
}

void McpBridgeClient::SendNotification(const JsonValue& notification) {
    Impl& im = *impl_;
    const std::string wire = SerializeJson(notification, 0);
    std::lock_guard<std::mutex> lock(im.writeMutex);
    if (im.pipe == INVALID_HANDLE_VALUE) return;
    WriteLineBlocking(im.pipe, wire);
}

void McpBridgeClient::Close() {
    Impl& im = *impl_;
    // Take the handle away under the write lock (a SendCancel from the reader
    // thread either completes before this or sees no handle), then finish
    // the reader's pending I/O while the handle is still open, then close.
    HANDLE h = INVALID_HANDLE_VALUE;
    {
        std::lock_guard<std::mutex> lock(im.writeMutex);
        h = im.pipe;
        im.pipe = INVALID_HANDLE_VALUE;
    }
    im.reader.reset();
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
}

bool McpBridgeClient::Connected() const {
    Impl& im = *impl_;
    std::lock_guard<std::mutex> lock(im.writeMutex);
    return im.pipe != INVALID_HANDLE_VALUE;
}

} // namespace mortalsc
