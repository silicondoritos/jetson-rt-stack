// =============================================================================
// jrt/json.hpp   small strict JSON reader + string escaping (RFC 8259 subset)
// =============================================================================
// Enough to read the detection/object messages exchanged between the device
// apps (docs/JRT_PROTOCOL.md#objects) without a third-party dependency. Strict:
// trailing garbage, unescaped control characters and nesting deeper than 32
// are rejected, because these messages arrive over UDP from other processes.
// \uXXXX escapes are decoded to UTF-8 (surrogate pairs included).
// =============================================================================
#pragma once
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace jrt::json {

struct Value {
    enum class Kind { Null, Bool, Number, String, Array, Object } kind = Kind::Null;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<Value> arr;
    std::map<std::string, Value> obj;

    const Value* get(const std::string& key) const {
        if (kind != Kind::Object) return nullptr;
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }
    double number_or(const std::string& key, double def) const {
        const Value* v = get(key);
        return v && v->kind == Kind::Number ? v->num : def;
    }
    bool is_array() const { return kind == Kind::Array; }
    bool is_number() const { return kind == Kind::Number; }
};

std::optional<Value> parse(std::string_view text);
std::string escape(std::string_view s);  // returns the quoted JSON string literal

}  // namespace jrt::json
