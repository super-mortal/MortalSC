#include "mortalsc/mcp_protocol.h"

#include "mortalsc/json_lite.h"

#include <atomic>
#include <memory>
#include <utility>

namespace mortalsc {

// ---------------------------------------------------------------------------
// McpToolResult
// ---------------------------------------------------------------------------

McpToolResult McpToolResult::Ok(std::string text, JsonValue structured) {
    McpToolResult r;
    r.ok = true;
    r.text = std::move(text);
    r.structured = structured.IsObject() ? std::move(structured) : JsonValue::MakeObject();
    return r;
}

McpToolResult McpToolResult::Fail(std::string code, std::string message, JsonValue data) {
    McpToolResult r;
    r.ok = false;
    r.errorCode = std::move(code);
    r.errorMessage = std::move(message);
    r.text = r.errorCode + ": " + r.errorMessage;
    r.structured = JsonValue::MakeObject();
    JsonValue err = JsonValue::MakeObject();
    err["code"] = JsonValue::MakeString(r.errorCode);
    err["message"] = JsonValue::MakeString(r.errorMessage);
    if (data.IsObject() && !data.objectVal.empty()) err["data"] = std::move(data);
    r.structured["error"] = std::move(err);
    return r;
}

JsonValue McpToolResult::ToCallResult() const {
    JsonValue result = JsonValue::MakeObject();
    JsonValue content = JsonValue::MakeArray();
    content.Push(McpMakeTextContent(text));
    result["content"] = std::move(content);
    if (!ok) result["isError"] = JsonValue::MakeBool(true);
    if (structured.IsObject() && !structured.objectVal.empty()) {
        result["structuredContent"] = structured;
    }
    return result;
}

JsonValue McpMakeTextContent(std::string text) {
    JsonValue item = JsonValue::MakeObject();
    item["type"] = JsonValue::MakeString("text");
    item["text"] = JsonValue::MakeString(std::move(text));
    return item;
}

bool McpIsValidRpcId(const JsonValue& id) {
    return id.IsNull() || id.IsNumber() || id.IsString();
}

JsonValue McpMakeRpcResult(const JsonValue& id, JsonValue result) {
    JsonValue msg = JsonValue::MakeObject();
    msg["jsonrpc"] = JsonValue::MakeString("2.0");
    msg["id"] = McpIsValidRpcId(id) ? id : JsonValue::MakeNull();
    msg["result"] = std::move(result);
    return msg;
}

JsonValue McpMakeRpcError(const JsonValue& id, int code, const std::string& message, JsonValue data) {
    JsonValue err = JsonValue::MakeObject();
    err["code"] = JsonValue::MakeNumber(static_cast<double>(code));
    err["message"] = JsonValue::MakeString(message);
    if (!data.IsNull()) err["data"] = std::move(data);
    JsonValue msg = JsonValue::MakeObject();
    msg["jsonrpc"] = JsonValue::MakeString("2.0");
    msg["id"] = McpIsValidRpcId(id) ? id : JsonValue::MakeNull();
    msg["error"] = std::move(err);
    return msg;
}

std::string McpSerializeRpcMessage(const JsonValue& message) {
    return SerializeJson(message, 0) + "\n";
}

// ---------------------------------------------------------------------------
// McpServerHandler
// ---------------------------------------------------------------------------

McpServerHandler::McpServerHandler(ToolListFn listTools, ToolCallFn callTool)
    : listTools_(std::move(listTools)), callTool_(std::move(callTool)) {}

const std::vector<McpToolDefinition>& McpServerHandler::Tools() {
    if (!toolsCached_) {
        cachedTools_ = listTools_ ? listTools_() : std::vector<McpToolDefinition>{};
        toolsCached_ = true;
    }
    return cachedTools_;
}

McpServerHandler::Outcome McpServerHandler::HandleMessage(
    const JsonValue& message,
    const std::shared_ptr<std::atomic<bool>>& cancelFlag) {
    Outcome out;
    if (!message.IsObject()) {
        out.kind = Outcome::Kind::Response;
        out.response = McpMakeRpcError(JsonValue::MakeNull(), static_cast<int>(McpRpcErrorCode::InvalidRequest),
                                       "Invalid Request: a JSON-RPC message must be an object.");
        return out;
    }
    // A request carries `id` (string / number); a notification omits it.
    // MCP 2025-06-18 forbids "id": null and JSON-RPC forbids other id types.
    const JsonValue* id = message.Find("id");
    const bool hasId = (id != nullptr);
    const bool validId = hasId && (id->IsNumber() || id->IsString());
    if (hasId && !validId) {
        out.kind = Outcome::Kind::Response;
        out.response = McpMakeRpcError(JsonValue::MakeNull(), static_cast<int>(McpRpcErrorCode::InvalidRequest),
                                       "Invalid Request: `id` must be a string or a number (null is not allowed in a request).");
        return out;
    }
    const bool isNotification = !hasId;
    const JsonValue* methodVal = message.Find("method");
    const JsonValue* jsonrpc = message.Find("jsonrpc");
    if (!jsonrpc || !jsonrpc->IsString() || jsonrpc->stringVal != "2.0" || !methodVal || !methodVal->IsString()) {
        if (isNotification) return out; // never answer malformed notifications
        out.kind = Outcome::Kind::Response;
        out.response = McpMakeRpcError(id ? *id : JsonValue::MakeNull(),
                                       static_cast<int>(McpRpcErrorCode::InvalidRequest),
                                       "Invalid Request: expected jsonrpc \"2.0\" and a string method.");
        return out;
    }
    const std::string& method = methodVal->stringVal;
    const JsonValue* params = message.Find("params");
    if (params && !params->IsNull() && !params->IsObject()) {
        // Malformed params on a notification are ignored like any other
        // malformed notification; on a request they are an error.
        if (isNotification) return out;
        out.kind = Outcome::Kind::Response;
        out.response = McpMakeRpcError(*id, static_cast<int>(McpRpcErrorCode::InvalidParams),
                                       "Invalid params: `params` must be an object when present.");
        return out;
    }
    const JsonValue emptyObject = JsonValue::MakeObject();
    const JsonValue& args = (params && params->IsObject()) ? *params : emptyObject;

    // Client -> server notifications (never answered).
    if (method == "notifications/initialized") {
        return out;
    }
    if (method == "notifications/cancelled") {
        // The transport layer owns the in-flight flag; surface the request id.
        out.kind = Outcome::Kind::Cancel;
        const JsonValue* rid = args.Find("requestId");
        out.cancelledRequestId = rid ? *rid : JsonValue::MakeNull();
        return out;
    }
    if (method.rfind("notifications/", 0) == 0) {
        return out; // unknown notifications are ignored per JSON-RPC
    }
    if (isNotification) {
        // Non-notification methods require a request `id`; a message without
        // `id` is a notification and must not dispatch request-only methods.
        return out;
    }

    auto respondError = [&](int code, const std::string& message) {
        if (isNotification) return out;
        out.kind = Outcome::Kind::Response;
        out.response = McpMakeRpcError(id ? *id : JsonValue::MakeNull(), code, message);
        return out;
    };
    auto respondResult = [&](JsonValue result) {
        if (isNotification) return out;
        out.kind = Outcome::Kind::Response;
        out.response = McpMakeRpcResult(id ? *id : JsonValue::MakeNull(), std::move(result));
        return out;
    };

    if (method == "initialize") {
        initialized_ = true;
        JsonValue result = JsonValue::MakeObject();
        result["protocolVersion"] = JsonValue::MakeString(kMcpProtocolVersion);
        JsonValue caps = JsonValue::MakeObject();
        JsonValue toolsCap = JsonValue::MakeObject();
        toolsCap["listChanged"] = JsonValue::MakeBool(false);
        caps["tools"] = std::move(toolsCap);
        result["capabilities"] = std::move(caps);
        JsonValue info = JsonValue::MakeObject();
        info["name"] = JsonValue::MakeString(kMcpServerName);
        info["version"] = JsonValue::MakeString(kMcpServerVersion);
        result["serverInfo"] = std::move(info);
        result["instructions"] = JsonValue::MakeString(
            "MortalSC timeline assistant. Every write tool takes the `revision` returned by the last read; "
            "a stale revision is rejected with REVISION_CONFLICT and nothing is persisted. "
            "Times are seconds on the output timeline unless a field ends in Ms.");
        return respondResult(std::move(result));
    }
    if (method == "ping") {
        return respondResult(JsonValue::MakeObject());
    }
    if (!initialized_) {
        return respondError(static_cast<int>(McpRpcErrorCode::InvalidRequest),
                            "Invalid Request: initialize must be answered before " + method + ".");
    }
    if (method == "tools/list") {
        JsonValue result = JsonValue::MakeObject();
        JsonValue tools = JsonValue::MakeArray();
        toolsCached_ = false;   // the host's registry is authoritative: refresh
        for (const McpToolDefinition& def : Tools()) {
            JsonValue t = JsonValue::MakeObject();
            t["name"] = JsonValue::MakeString(def.name);
            t["description"] = JsonValue::MakeString(def.description);
            t["inputSchema"] = def.inputSchema;
            // MCP tool annotations: a read-only hint lets clients skip
            // confirmation for tools that never stage a write.
            JsonValue annotations = JsonValue::MakeObject();
            annotations["readOnlyHint"] = JsonValue::MakeBool(def.readOnly);
            t["annotations"] = std::move(annotations);
            tools.Push(std::move(t));
        }
        result["tools"] = std::move(tools);
        return respondResult(std::move(result));
    }
    if (method == "tools/call") {
        const JsonValue* name = args.Find("name");
        if (!name || !name->IsString() || name->stringVal.empty()) {
            return respondError(static_cast<int>(McpRpcErrorCode::InvalidParams),
                                "Invalid params: tools/call requires a string `name`.");
        }
        // Validated against the cached list: in bridge mode a fresh
        // listTools_() would cost a full tools/list round trip per call.
        bool known = false;
        for (const McpToolDefinition& def : Tools()) {
            if (def.name == name->stringVal) { known = true; break; }
        }
        if (!known) {
            return respondError(static_cast<int>(McpRpcErrorCode::InvalidParams),
                                "Unknown tool: " + name->stringVal);
        }
        const JsonValue* arguments = args.Find("arguments");
        if (arguments && !arguments->IsNull() && !arguments->IsObject()) {
            return respondError(static_cast<int>(McpRpcErrorCode::InvalidParams),
                                "Invalid params: `arguments` must be an object when present.");
        }
        McpToolResult toolResult = callTool_
            ? callTool_(name->stringVal, (arguments && arguments->IsObject()) ? *arguments : emptyObject, cancelFlag)
            : McpToolResult::Fail("TOOL_UNAVAILABLE", "No tool executor is attached to this server.");
        return respondResult(toolResult.ToCallResult());
    }
    if (method == "resources/list") {
        JsonValue result = JsonValue::MakeObject();
        result["resources"] = JsonValue::MakeArray();
        return respondResult(std::move(result));
    }
    if (method == "resources/templates/list") {
        JsonValue result = JsonValue::MakeObject();
        result["resourceTemplates"] = JsonValue::MakeArray();
        return respondResult(std::move(result));
    }
    if (method == "prompts/list") {
        JsonValue result = JsonValue::MakeObject();
        result["prompts"] = JsonValue::MakeArray();
        return respondResult(std::move(result));
    }
    if (method == "logging/setLevel") {
        return respondResult(JsonValue::MakeObject());
    }
    return respondError(static_cast<int>(McpRpcErrorCode::MethodNotFound), "Method not found: " + method);
}

McpServerHandler::Outcome McpServerHandler::HandleLine(
    const std::string& line,
    const std::shared_ptr<std::atomic<bool>>& cancelFlag) {
    // Tolerate a trailing "\r" (Windows clients) and blank keep-alive lines.
    std::string_view text(line);
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    if (text.empty()) return Outcome{};
    JsonValue parsed;
    std::string parseError;
    if (!ParseJson(std::string(text), parsed, &parseError)) {
        Outcome out;
        out.kind = Outcome::Kind::Response;
        out.response = McpMakeRpcError(JsonValue::MakeNull(), static_cast<int>(McpRpcErrorCode::ParseError),
                                       "Parse error: " + parseError);
        return out;
    }
    if (parsed.IsArray()) {
        Outcome out;
        out.kind = Outcome::Kind::Response;
        out.response = McpMakeRpcError(JsonValue::MakeNull(), static_cast<int>(McpRpcErrorCode::InvalidRequest),
                                       "Invalid Request: batch messages are not supported by this server.");
        return out;
    }
    return HandleMessage(parsed, cancelFlag);
}

} // namespace mortalsc
