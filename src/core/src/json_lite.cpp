#include "mortalsc/json_lite.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace mortalsc {

namespace {

void AppendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

void AppendEscaped(std::string& out, const std::string& s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

struct Parser {
    const std::string& s;
    size_t i = 0;
    std::string error;

    void SkipWs() {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) {
            ++i;
        }
    }

    bool Fail(const std::string& msg) {
        if (error.empty()) {
            error = msg + " at offset " + std::to_string(i);
        }
        return false;
    }

    bool ParseString(std::string& out) {
        SkipWs();
        if (i >= s.size() || s[i] != '"') {
            return Fail("Expected string");
        }
        ++i;
        out.clear();
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') {
                return true;
            }
            if (c == '\\') {
                if (i >= s.size()) return Fail("Unterminated escape");
                char esc = s[i++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (i + 4 > s.size()) return Fail("Invalid unicode escape");
                        uint32_t cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            char h = s[i + static_cast<size_t>(k)];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<uint32_t>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<uint32_t>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<uint32_t>(h - 'A' + 10);
                            else return Fail("Invalid unicode escape");
                        }
                        i += 4;
                        // Handle UTF-16 surrogate pair
                        if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() &&
                            s[i] == '\\' && s[i + 1] == 'u') {
                            uint32_t lo = 0;
                            for (int k = 2; k < 6; ++k) {
                                char h = s[i + static_cast<size_t>(k)];
                                lo <<= 4;
                                if (h >= '0' && h <= '9') lo |= static_cast<uint32_t>(h - '0');
                                else if (h >= 'a' && h <= 'f') lo |= static_cast<uint32_t>(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') lo |= static_cast<uint32_t>(h - 'A' + 10);
                                else { lo = 0; break; }
                            }
                            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                                i += 6;
                            }
                        }
                        AppendUtf8Codepoint(out, cp);
                        break;
                    }
                    default:
                        return Fail("Invalid escape sequence");
                }
            } else if (static_cast<unsigned char>(c) < 0x20) {
                return Fail("Unescaped control character in string");
            } else {
                out.push_back(c);
            }
        }
        return Fail("Unterminated string");
    }

    bool ParseValue(JsonValue& out, int depth) {
        if (depth > 64) return Fail("JSON nesting too deep");
        SkipWs();
        if (i >= s.size()) return Fail("Unexpected end of JSON");
        char c = s[i];
        if (c == '{') {
            ++i;
            out = JsonValue::MakeObject();
            SkipWs();
            if (i < s.size() && s[i] == '}') {
                ++i;
                return true;
            }
            while (true) {
                std::string key;
                if (!ParseString(key)) return false;
                SkipWs();
                if (i >= s.size() || s[i] != ':') return Fail("Expected ':'");
                ++i;
                JsonValue val;
                if (!ParseValue(val, depth + 1)) return false;
                // Duplicate keys are rejected explicitly rather than silently
                // letting a later value overwrite an earlier one.
                if (out.objectVal.find(key) != out.objectVal.end()) {
                    return Fail("Duplicate object key '" + key + "'");
                }
                out.objectVal[key] = std::move(val);
                SkipWs();
                if (i >= s.size()) return Fail("Unterminated object");
                if (s[i] == ',') {
                    ++i;
                    continue;
                }
                if (s[i] == '}') {
                    ++i;
                    return true;
                }
                return Fail("Expected ',' or '}'");
            }
        }
        if (c == '[') {
            ++i;
            out = JsonValue::MakeArray();
            SkipWs();
            if (i < s.size() && s[i] == ']') {
                ++i;
                return true;
            }
            while (true) {
                JsonValue val;
                if (!ParseValue(val, depth + 1)) return false;
                out.arrayVal.push_back(std::move(val));
                SkipWs();
                if (i >= s.size()) return Fail("Unterminated array");
                if (s[i] == ',') {
                    ++i;
                    continue;
                }
                if (s[i] == ']') {
                    ++i;
                    return true;
                }
                return Fail("Expected ',' or ']'");
            }
        }
        if (c == '"') {
            std::string str;
            if (!ParseString(str)) return false;
            out = JsonValue::MakeString(std::move(str));
            return true;
        }
        if (s.compare(i, 4, "true") == 0) {
            i += 4;
            out = JsonValue::MakeBool(true);
            return true;
        }
        if (s.compare(i, 5, "false") == 0) {
            i += 5;
            out = JsonValue::MakeBool(false);
            return true;
        }
        if (s.compare(i, 4, "null") == 0) {
            i += 4;
            out = JsonValue::MakeNull();
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            // Strict RFC 8259 number grammar: no leading zeros ("01"), no bare
            // decimal point ("1."), no bare fraction ("-.5") and no empty exponent.
            size_t start = i;
            if (s[i] == '-') ++i;
            if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) {
                return Fail("Invalid number");
            }
            if (s[i] == '0') {
                ++i;
                if (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
                    return Fail("Invalid number: leading zero");
                }
            } else {
                while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
            }
            if (i < s.size() && s[i] == '.') {
                ++i;
                if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) {
                    return Fail("Invalid number: expected digits after decimal point");
                }
                while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
            }
            if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
                ++i;
                if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
                if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) {
                    return Fail("Invalid number: expected exponent digits");
                }
                while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
            }
            const std::string token = s.substr(start, i - start);
            char* endp = nullptr;
            const double num = std::strtod(token.c_str(), &endp);
            if (!endp || *endp != '\0' || !std::isfinite(num)) {
                return Fail("Invalid number");
            }
            out = JsonValue::MakeNumber(num);
            return true;
        }
        return Fail("Unexpected token");
    }
};

void SerializeInto(const JsonValue& v, std::string& out, int indent, int depth) {
    auto newline = [&]() {
        if (indent > 0) {
            out.push_back('\n');
            out.append(static_cast<size_t>(indent * depth), ' ');
        }
    };
    switch (v.type) {
        case JsonValue::Type::Null:
            out += "null";
            break;
        case JsonValue::Type::Bool:
            out += v.boolVal ? "true" : "false";
            break;
        case JsonValue::Type::Number: {
            if (!std::isfinite(v.numberVal)) {
                out += "0";
            } else {
                char buf[64];
                if (std::fabs(v.numberVal - std::floor(v.numberVal)) < 1e-9 &&
                    std::fabs(v.numberVal) < 9.0e15) {
                    std::snprintf(buf, sizeof(buf), "%.0f", v.numberVal);
                } else {
                    std::snprintf(buf, sizeof(buf), "%.10g", v.numberVal);
                }
                out += buf;
            }
            break;
        }
        case JsonValue::Type::String:
            AppendEscaped(out, v.stringVal);
            break;
        case JsonValue::Type::Array: {
            out.push_back('[');
            if (v.arrayVal.empty()) {
                out.push_back(']');
                break;
            }
            for (size_t i = 0; i < v.arrayVal.size(); ++i) {
                if (i > 0) out.push_back(',');
                if (indent > 0) {
                    out.push_back('\n');
                    out.append(static_cast<size_t>(indent * (depth + 1)), ' ');
                }
                SerializeInto(v.arrayVal[i], out, indent, depth + 1);
            }
            newline();
            out.push_back(']');
            break;
        }
        case JsonValue::Type::Object: {
            out.push_back('{');
            if (v.objectVal.empty()) {
                out.push_back('}');
                break;
            }
            bool first = true;
            for (const auto& kv : v.objectVal) {
                if (!first) out.push_back(',');
                first = false;
                newline();
                out.append(static_cast<size_t>(indent * (depth + 1)), ' ');
                AppendEscaped(out, kv.first);
                out.push_back(':');
                if (indent > 0) out.push_back(' ');
                SerializeInto(kv.second, out, indent, depth + 1);
            }
            newline();
            out.push_back('}');
            break;
        }
    }
}

} // namespace

bool ParseJson(const std::string& text, JsonValue& out, std::string* error) {
    Parser p{text};
    size_t start = 0;
    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        start = 3;
    }
    p.i = start;
    if (!p.ParseValue(out, 0)) {
        if (error) *error = p.error;
        return false;
    }
    p.SkipWs();
    if (p.i != text.size()) {
        if (error) *error = "Trailing data at offset " + std::to_string(p.i);
        return false;
    }
    return true;
}

std::string SerializeJson(const JsonValue& value, int indent) {
    std::string out;
    SerializeInto(value, out, indent, 0);
    if (indent > 0) {
        out.push_back('\n');
    }
    return out;
}

} // namespace mortalsc
