#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace mortalsc {

// Strictly converts a JSON number to int64 only when it is finite, integral
// and representable. Returns false for fractional, NaN/Inf or out-of-range
// values (e.g. 1.5, 1e30) instead of invoking undefined behavior.
inline bool TryNumberToInt64(double v, int64_t& out) noexcept {
    if (!std::isfinite(v) || std::trunc(v) != v) {
        return false;
    }
    // 2^63 is exactly representable as a double; INT64_MAX rounds up to it.
    if (v < -9223372036854775808.0 || v >= 9223372036854775808.0) {
        return false;
    }
    out = static_cast<int64_t>(v);
    return true;
}

// Minimal self-authored JSON value/parser/serializer used by the .mortalsc
// project manifest and crash-recovery journal. No third-party dependencies.
struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolVal = false;
    double numberVal = 0.0;
    std::string stringVal;
    std::vector<JsonValue> arrayVal;
    std::map<std::string, JsonValue> objectVal;

    static JsonValue MakeNull() { return JsonValue{}; }
    static JsonValue MakeBool(bool v) {
        JsonValue j;
        j.type = Type::Bool;
        j.boolVal = v;
        return j;
    }
    static JsonValue MakeNumber(double v) {
        JsonValue j;
        j.type = Type::Number;
        j.numberVal = v;
        return j;
    }
    static JsonValue MakeString(std::string v) {
        JsonValue j;
        j.type = Type::String;
        j.stringVal = std::move(v);
        return j;
    }
    static JsonValue MakeArray() {
        JsonValue j;
        j.type = Type::Array;
        return j;
    }
    static JsonValue MakeObject() {
        JsonValue j;
        j.type = Type::Object;
        return j;
    }

    bool IsNull() const noexcept { return type == Type::Null; }
    bool IsBool() const noexcept { return type == Type::Bool; }
    bool IsNumber() const noexcept { return type == Type::Number; }
    bool IsString() const noexcept { return type == Type::String; }
    bool IsArray() const noexcept { return type == Type::Array; }
    bool IsObject() const noexcept { return type == Type::Object; }

    const JsonValue* Find(std::string_view key) const {
        if (type != Type::Object) {
            return nullptr;
        }
        auto it = objectVal.find(std::string(key));
        return it == objectVal.end() ? nullptr : &it->second;
    }
    JsonValue* FindMutable(std::string_view key) {
        if (type != Type::Object) {
            return nullptr;
        }
        auto it = objectVal.find(std::string(key));
        return it == objectVal.end() ? nullptr : &it->second;
    }
    JsonValue& operator[](const std::string& key) {
        if (type != Type::Object) {
            type = Type::Object;
            objectVal.clear();
        }
        return objectVal[key];
    }
    void Push(JsonValue v) {
        if (type != Type::Array) {
            type = Type::Array;
            arrayVal.clear();
        }
        arrayVal.push_back(std::move(v));
    }

    std::string GetString(std::string_view key, const std::string& fallback = {}) const {
        const JsonValue* v = Find(key);
        return (v && v->type == Type::String) ? v->stringVal : fallback;
    }
    bool GetBool(std::string_view key, bool fallback = false) const {
        const JsonValue* v = Find(key);
        return (v && v->type == Type::Bool) ? v->boolVal : fallback;
    }
    double GetNumber(std::string_view key, double fallback = 0.0) const {
        const JsonValue* v = Find(key);
        return (v && v->type == Type::Number && std::isfinite(v->numberVal)) ? v->numberVal : fallback;
    }
    // Returns fallback unless the value is a finite, integral, in-range number.
    int64_t GetInt(std::string_view key, int64_t fallback = 0) const {
        const JsonValue* v = Find(key);
        int64_t value = 0;
        return (v && v->type == Type::Number && TryNumberToInt64(v->numberVal, value)) ? value : fallback;
    }
    bool TryGetInt(std::string_view key, int64_t& out) const {
        const JsonValue* v = Find(key);
        return v && v->type == Type::Number && TryNumberToInt64(v->numberVal, out);
    }
};

// Parses UTF-8 JSON (tolerates a leading UTF-8 BOM). Returns false with an
// error message on malformed input.
bool ParseJson(const std::string& text, JsonValue& out, std::string* error = nullptr);

// Serializes JSON as UTF-8. indent <= 0 produces compact output.
std::string SerializeJson(const JsonValue& value, int indent = 2);

} // namespace mortalsc
