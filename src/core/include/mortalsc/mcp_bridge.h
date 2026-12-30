#pragma once

#include "mortalsc/json_lite.h"
#include "mortalsc/mcp_protocol.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.15 AI editing assistant bridge: a local named pipe that lets the
// external `mortalsc-mcp.exe` (stdio MCP server driven by a CLI agent) reach
// the OPEN editor project instead of a stale copy on disk. The editor hosts
// McpBridgeServer; the executable connects with McpBridgeClient.
//
// Security model (current user only)
//   - Pipe DACL: exactly one ACE, GENERIC_ALL for the editor's user SID,
//     protected (D:P). Nobody else can open the pipe.
//   - PIPE_REJECT_REMOTE_CLIENTS: no network clients.
//   - FILE_FLAG_FIRST_PIPE_INSTANCE on creation: no pipe squatting.
//   - Per connection: GetNamedPipeClientProcessId -> process token -> user SID
//     must equal the server's SID (MCP_AUTH_FAILED otherwise).
//   - Per session token: 32 random bytes (BCryptGenRandom) written with the
//     pipe name to %USERPROFILE%\.mortalsc\mcp-bridge.json (env override
//     MORTALSC_MCP_BRIDGE_FILE); the client must present it in the hello.
//   - The client verifies the SERVER process is owned by the same user before
//     sending the token (MCP_SERVER_USER_MISMATCH otherwise).
//
// Lifetime: the server thread exists only while a project is open AND the
// assistant is configured (McpBridgeShouldRun). Zero background process,
// thread or pipe otherwise. One assistant round = one connection.
// ---------------------------------------------------------------------------

constexpr uint32_t kMcpBridgeProtocol = 1;
constexpr uint32_t kMcpBridgeHandshakeTimeoutMs = 5'000;
constexpr uint32_t kMcpBridgeDefaultCallTimeoutMs = 120'000;
// Upper bound for ONE pipe write on the server (a reply, a protocol error,
// the handshake answer). The MCP server reads replies as they arrive, so a
// write that does not complete within this bound means the client stopped
// reading: the connection is dropped instead of pinning a thread.
constexpr uint32_t kMcpBridgeWriteTimeoutMs = 10'000;
// Stop() joins the server thread for at most this long; a thread that is
// still running afterwards (a stuck peer) is detached so the caller returns.
constexpr uint32_t kMcpBridgeStopJoinTimeoutMs = 5'000;

// Stable bridge error codes (prefix of ErrorInfo::message).
constexpr const char* kMcpBridgeErrAuth = "MCP_AUTH_FAILED";
constexpr const char* kMcpBridgeErrTimeout = "MCP_TIMEOUT";
constexpr const char* kMcpBridgeErrClosed = "MCP_PIPE_CLOSED";
constexpr const char* kMcpBridgeErrUserMismatch = "MCP_SERVER_USER_MISMATCH";
constexpr const char* kMcpBridgeErrUnavailable = "MCP_BRIDGE_UNAVAILABLE";
constexpr const char* kMcpBridgeErrProtocol = "MCP_PROTOCOL_ERROR";

struct McpBridgeEndpoint {
    std::string pipeName;     // \\.\pipe\mortalsc-mcp-<pid>-<hex>
    std::string token;        // 64 hex chars
    uint32_t serverPid = 0;
    uint32_t protocol = kMcpBridgeProtocol;
    std::string serverVersion = kMcpServerVersion;
    std::string projectName;  // display only (never a path)

    JsonValue ToJson() const;
    static Result<McpBridgeEndpoint> Parse(const JsonValue& json);
};

// %USERPROFILE%\.mortalsc\mcp-bridge.json or $MORTALSC_MCP_BRIDGE_FILE.
std::string GetMcpBridgeFilePathUtf8();
ErrorInfo WriteMcpBridgeFile(const McpBridgeEndpoint& endpoint);
Result<McpBridgeEndpoint> ReadMcpBridgeFile();
// Deletes the file only while it still describes `endpoint` (another editor
// instance may have claimed it in the meantime).
void RemoveMcpBridgeFile(const McpBridgeEndpoint& endpoint);

std::string McpRandomTokenHex(size_t bytes = 32);
std::string MakeMcpPipeName();

// Pure policy: the bridge (thread + pipe + endpoint file) runs only while a
// project is open and the assistant is configured.
bool McpBridgeShouldRun(bool projectOpen, bool assistantConfigured) noexcept;

// Diagnostics / tests.
Result<std::string> CurrentUserSidString();
Result<std::string> DescribeMcpPipeDacl(const std::string& pipeName);

// ---------------------------------------------------------------------------
// Server (editor side)
// ---------------------------------------------------------------------------
class McpBridgeServer {
public:
    // Called for every JSON-RPC request (never for notifications). The
    // handler marshals to its own execution context and must call `reply`
    // exactly once (from any thread) with the response line. `cancel` flips
    // to true when the client sends notifications/cancelled for this request.
    using Reply = std::function<void(const std::string& responseLine)>;
    using Handler = std::function<void(const JsonValue& message,
                                       const std::shared_ptr<std::atomic<bool>>& cancel,
                                       const Reply& reply)>;

    McpBridgeServer();
    ~McpBridgeServer();
    McpBridgeServer(const McpBridgeServer&) = delete;
    McpBridgeServer& operator=(const McpBridgeServer&) = delete;

    // Spawns the server thread, creates the pipe and writes the endpoint file.
    // A server thread that exited on its own (unexpected pipe error after a
    // previous Start()) is reaped first, so Start() is always the way to
    // restart; only a thread that is still running refuses with "already
    // running".
    ErrorInfo Start(Handler handler, const std::string& projectName = {});
    // Stops the thread, closes the pipe and removes the endpoint file. Safe
    // to call from any thread; never blocks on an in-flight tool call or on
    // a client that stopped reading (its I/O is cancelled before the join,
    // and the join itself is bounded by kMcpBridgeStopJoinTimeoutMs). It
    // also reaps a thread that has already exited (Running() false).
    void Stop();
    // False once the server thread exited, whether through Stop() or on its
    // own (the latter is logged by the thread and withdraws the endpoint file).
    bool Running() const noexcept;
    const McpBridgeEndpoint& Endpoint() const noexcept;
    uint64_t ConnectionsServed() const noexcept;
    uint64_t RejectedConnections() const noexcept;
    // SDDL of the pipe's DACL (captured from the server's own handle), e.g.
    // "D:P(A;;GA;;;S-1-5-21-...)": protected, one ACE, current user only.
    Result<std::string> DescribeDacl() const;
    // Raw JSON-RPC dispatch through McpServerHandler with the bridge's
    // one-in-flight serialization; exposed for the editor's in-process use.
    static constexpr uint32_t kMaxLineBytes = 8u * 1024u * 1024u;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Client (mortalsc-mcp.exe side)
// ---------------------------------------------------------------------------
class McpBridgeClient {
public:
    McpBridgeClient();
    ~McpBridgeClient();
    McpBridgeClient(const McpBridgeClient&) = delete;
    McpBridgeClient& operator=(const McpBridgeClient&) = delete;

    // Connects, verifies the server's user, performs the token handshake.
    Result<bool> Connect(const McpBridgeEndpoint& endpoint, uint32_t timeoutMs = kMcpBridgeHandshakeTimeoutMs);
    // Sends one request line and waits for its response line ("" when the
    // server closed the pipe). On MCP_TIMEOUT the request may still run on
    // the editor; call SendCancel + Close.
    Result<std::string> Call(const std::string& requestLine, uint32_t timeoutMs = kMcpBridgeDefaultCallTimeoutMs);
    void SendCancel(const JsonValue& requestId);
    // Writes a JSON-RPC notification (no id, never answered).
    void SendNotification(const JsonValue& notification);
    // Closes the pipe. Synchronised with SendNotification / SendCancel on
    // the pipe handle, so a cancellation written from the reader thread can
    // never race a Close() on the main thread.
    void Close();
    // True while a connection is open (takes the same lock as Close()).
    bool Connected() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mortalsc
