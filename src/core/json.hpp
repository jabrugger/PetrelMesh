#pragma once

#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace petrelmesh {

class JsonError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class JsonValue {
public:
    using Null = std::monostate;
    using Array = std::vector<JsonValue>;
    using Object = std::map<std::string, JsonValue>;
    using Storage = std::variant<Null, bool, int64_t, double, std::string, Array, Object>;

    JsonValue() : data_(Null{}) {}
    JsonValue(std::nullptr_t) : data_(Null{}) {}
    JsonValue(bool b) : data_(b) {}
    JsonValue(int i) : data_(static_cast<int64_t>(i)) {}
    JsonValue(int64_t i) : data_(i) {}
    JsonValue(double d) : data_(d) {}
    JsonValue(const char* s) : data_(std::string(s ? s : "")) {}
    JsonValue(std::string s) : data_(std::move(s)) {}
    JsonValue(Array a) : data_(std::move(a)) {}
    JsonValue(Object o) : data_(std::move(o)) {}

    static JsonValue object() { return JsonValue(Object{}); }
    static JsonValue array() { return JsonValue(Array{}); }

    bool is_null() const noexcept { return std::holds_alternative<Null>(data_); }
    bool is_bool() const noexcept { return std::holds_alternative<bool>(data_); }
    bool is_int() const noexcept { return std::holds_alternative<int64_t>(data_); }
    bool is_double() const noexcept { return std::holds_alternative<double>(data_); }
    bool is_number() const noexcept { return is_int() || is_double(); }
    bool is_string() const noexcept { return std::holds_alternative<std::string>(data_); }
    bool is_array() const noexcept { return std::holds_alternative<Array>(data_); }
    bool is_object() const noexcept { return std::holds_alternative<Object>(data_); }

    bool as_bool(bool def = false) const noexcept {
        return is_bool() ? std::get<bool>(data_) : def;
    }
    int64_t as_int(int64_t def = 0) const noexcept {
        if (is_int()) return std::get<int64_t>(data_);
        if (is_double()) return static_cast<int64_t>(std::get<double>(data_));
        return def;
    }
    double as_double(double def = 0.0) const noexcept {
        if (is_double()) return std::get<double>(data_);
        if (is_int()) return static_cast<double>(std::get<int64_t>(data_));
        return def;
    }
    const std::string& as_string() const {
        if (!is_string()) throw JsonError("JsonValue is not a string");
        return std::get<std::string>(data_);
    }
    std::string as_string_or(const std::string& def = "") const {
        if (is_string()) return std::get<std::string>(data_);
        if (is_int()) return std::to_string(std::get<int64_t>(data_));
        if (is_bool()) return std::get<bool>(data_) ? "true" : "false";
        return def;
    }
    const Array& as_array() const {
        if (!is_array()) throw JsonError("JsonValue is not an array");
        return std::get<Array>(data_);
    }
    Array& as_array() {
        if (!is_array()) throw JsonError("JsonValue is not an array");
        return std::get<Array>(data_);
    }
    const Object& as_object() const {
        if (!is_object()) throw JsonError("JsonValue is not an object");
        return std::get<Object>(data_);
    }
    Object& as_object() {
        if (!is_object()) throw JsonError("JsonValue is not an object");
        return std::get<Object>(data_);
    }

    JsonValue& operator[](const std::string& key) {
        if (is_null()) data_ = Object{};
        if (!is_object()) throw JsonError("JsonValue is not an object");
        return std::get<Object>(data_)[key];
    }

    const JsonValue* find(const std::string& key) const {
        if (!is_object()) return nullptr;
        const auto& obj = std::get<Object>(data_);
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }

    void push_back(JsonValue v) {
        if (is_null()) data_ = Array{};
        if (!is_array()) throw JsonError("JsonValue is not an array");
        std::get<Array>(data_).push_back(std::move(v));
    }

    std::string dump(int indent = -1) const;
    static JsonValue parse(const std::string& text);

private:
    Storage data_;
    void dump_to(std::string& out, int indent, int depth) const;
};

std::string json_escape(const std::string& s);

} // namespace petrelmesh
