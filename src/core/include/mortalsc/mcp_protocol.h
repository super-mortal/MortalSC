#pragma once

#include "mortalsc/json_lite.h"
#include "mortalsc/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mortalsc {

// ---------------------------------------------------------------------------
// v0.15 AI editing assistant: JSON-RPC 2.0 + MCP (Model Context Protocol)
// message schema. Everything here is pure (no transport, no I/O) so the
// protocol layer is unit-testable; the newline-delimited stdio transport of
// mortalsc-mcp.exe and the authenticated named-pipe bridge of the editor are
// layered on top of McpServerHandler.
//
// Transport contract (both stdio and the bridge): one JSON-RPC message per
// line ("\n" terminated), UTF-8, requests answered in any order but the
// executor serializes tool calls, notifications never answered. Logs and
// diagnostics never share the stdout channel.
// ---------------------------------------------------------------------------

constexpr const char* kMcpProtocolVersion = "2025-06-18";
constexpr const char* kMcpServerName = "mortalsc-mcp";
constexpr const char* kMcpServerVersion = "0.16.0";
// Largest single incoming message accepted (protects the stdio loop).
constexpr size_t kMcpMaxMessageBytes = 8u * 1024u * 1024u;
// Default per-tool-call budget; the transport may pass a tighter deadline.
constexpr uint32_t kMcpDefaultToolTimeoutMs = 120'000;

// JSON-RPC 2.0 reserved error codes plus one server-defined MCP code.
enum class McpRpcErrorCode : int {
    ParseError = -32700,
    InvalidRequest = -32600,
    MethodNotFound = -32601,
    InvalidParams = -32602,
    InternalError = -32603,
    // Server-defined: the tool exists but cannot be served in this mode
    // (e.g. the editor bridge is not connected).
    ToolUnavailable = -32000,
};

// One entry of tools/list: name, human description, a JSON Schema object
// describing the arguments (type=object, additionalProperties=false) and the
// MCP annotation hint `readOnlyHint` (emitted as annotations.readOnlyHint).
struct McpToolDefinition {
    std::string name;
    std::string description;
    JsonValue inputSchema = JsonValue::MakeObject();
    bool readOnly = false;   // read-only per MCP annotations (never stages a write)
};

// Result of one tool execution, already MCP shaped.
struct McpToolResult {
    bool ok = true;
    std::string text;                                   // content[0].text
    JsonValue structured = JsonValue::MakeObject();     // structuredContent
    std::string errorCode;                              // "" when ok (stable machine code)
    std::string errorMessage;                           // "" when ok

    static McpToolResult Ok(std::string text, JsonValue structured = JsonValue::MakeObject());
    static McpToolResult Fail(std::string code, std::string message, JsonValue data = JsonValue::MakeObject());
    // MCP tools/call result: {content:[{type:"text",text}], isError?, structuredContent}
    JsonValue ToCallResult() const;
};

// Pure helpers shared by the stdio server, the bridge and the unit tests.
JsonValue McpMakeTextContent(std::string text);
JsonValue McpMakeRpcResult(const JsonValue& id, JsonValue result);
JsonValue McpMakeRpcError(const JsonValue& id, int code, const std::string& message,
                          JsonValue data = JsonValue::MakeNull());
// Compact serialization + "\n" (the wire form of one message).
std::string McpSerializeRpcMessage(const JsonValue& message);
// Returns true when `id` is a valid JSON-RPC id (number / string / null).
bool McpIsValidRpcId(const JsonValue& id);

class McpServerHandler {
public:
    using ToolListFn = std::function<std::vector<McpToolDefinition>()>;
    using ToolCallFn = std::function<McpToolResult(
        const std::string& toolName,
        const JsonValue& arguments,
        const std::shared_ptr<std::atomic<bool>>& cancelFlag)>;

    struct Outcome {
        enum class Kind { None, Response, Cancel };
        Kind kind = Kind::None;
        JsonValue response = JsonValue::MakeNull();     // Kind::Response
        JsonValue cancelledRequestId = JsonValue::MakeNull(); // Kind::Cancel
    };

    McpServerHandler(ToolListFn listTools, ToolCallFn callTool);

    // Handles exactly one parsed JSON-RPC message. Batch arrays are refused
    // (InvalidRequest) like the 2025-06-18 protocol revision.
    Outcome HandleMessage(const JsonValue& message, const std::shared_ptr<std::atomic<bool>>& cancelFlag = nullptr);
    // Parses + handles one line. Malformed JSON answers with ParseError.
    Outcome HandleLine(const std::string& line, const std::shared_ptr<std::atomic<bool>>& cancelFlag = nullptr);

    bool Initialized() const noexcept { return initialized_; }
    // True once initialize has been answered; tools/* before that are refused.
    // Also drops the cached tool list (the next tools/list or tools/call
    // queries the host again).
    void Reset() noexcept {
        initialized_ = false;
        toolsCached_ = false;
        cachedTools_.clear();
    }

    static std::vector<McpToolDefinition> BuiltinDefinitions();

private:
    // Returns the host's tool list, querying it at most once per session
    // (tools/list refreshes it; tools/call validates against it).
    const std::vector<McpToolDefinition>& Tools();

    ToolListFn listTools_;
    ToolCallFn callTool_;
    bool initialized_ = false;
    bool toolsCached_ = false;
    std::vector<McpToolDefinition> cachedTools_;
};

} // namespace mortalsc
