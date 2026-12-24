#include "engine/row_json.hpp"
#include "core/json.hpp"
#include "fb/fb_values.hpp"
#include "core/messages.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <stdexcept>

namespace petrelmesh {

namespace {

const char* const kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

template <typename Bytes>
std::string to_base64(const Bytes& in) {
    std::string out;
    uint32_t buf = 0;
    int bits = 0;
    for (const auto c : in) {
        buf = (buf << 8) | static_cast<uint8_t>(c);
        for (bits += 8; bits >= 6; bits -= 6) out += kAlphabet[(buf >> (bits - 6)) & 63];
    }
    if (bits > 0) out += kAlphabet[(buf << (6 - bits)) & 63];
    while (out.size() % 4) out += '=';
    return out;
}

std::string from_base64(const std::string& in) {
    std::string out;
    uint32_t buf = 0;
    int bits = 0;
    for (const char c : in) {
        const char* p = std::find(kAlphabet, kAlphabet + 64, c);
        if (p == kAlphabet + 64) continue;
        buf = (buf << 6) | static_cast<uint32_t>(p - kAlphabet);
        if ((bits += 6) >= 8) out += static_cast<char>((buf >> (bits -= 8)) & 255);
    }
    return out;
}

} // namespace

std::string row_to_json(const std::vector<std::string>& columns, const std::vector<ColumnValue>& row) {
    JsonValue j = JsonValue::object();
    for (size_t i = 0; i < columns.size() && i < row.size(); ++i) {
        const ColumnValue& v = row[i];
        JsonValue& slot = j[columns[i]];
        if (v.is_null()) continue;
        if (v.kind == ColumnValue::Kind::Blob) {
            slot = JsonValue::object();
            slot["blob"] = to_base64(v.bytes_val);
            continue;
        }
        if (v.kind == ColumnValue::Kind::TimeTz || v.kind == ColumnValue::Kind::TimestampTz) {
            slot = JsonValue::object();
            slot["utc"] = value_to_pk_string(v);
            slot["zone"] = static_cast<int64_t>(v.tz_id);
            continue;
        }
        std::string s = value_to_pk_string(v);
        if (v.kind == ColumnValue::Kind::Double) { // to the last bit
            char buf[64];
            s.assign(buf, std::to_chars(buf, buf + sizeof(buf), v.double_val).ptr);
        }
        if (std::any_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 && c != '\n' && c != '\r' && c != '\t'; })) {
            slot = JsonValue::object();
            slot["base64"] = to_base64(s);
        } else {
            slot = s;
        }
    }
    return j.dump();
}

std::vector<std::pair<std::string, ColumnValue>> row_from_json(const std::string& json) {
    std::vector<std::pair<std::string, ColumnValue>> out;
    const JsonValue j = JsonValue::parse(json);
    for (const auto& [name, v] : j.as_object()) {
        ColumnValue c;
        if (const JsonValue* utc = v.is_object() ? v.find("utc") : nullptr) {
            const std::string s = utc->as_string();
            const bool date = s.find('-') != std::string::npos;
            c.kind = date ? ColumnValue::Kind::TimestampTz : ColumnValue::Kind::TimeTz;
            const int n = date ? std::sscanf(s.c_str(), "%u-%u-%u %u:%u:%u.%u", &c.year, &c.month, &c.day, &c.hour, &c.minute, &c.second, &c.fractions)
                               : std::sscanf(s.c_str(), "%u:%u:%u.%u", &c.hour, &c.minute, &c.second, &c.fractions);
            if (n != (date ? 7 : 4)) throw std::runtime_error(msg("Unreadable date or time in the conflict: {}", s));
            c.tz_id = static_cast<decltype(c.tz_id)>(v.find("zone")->as_int(0));
        } else if (v.is_object()) {
            const bool blob = v.as_object().count("blob") > 0;
            const std::string bytes = from_base64(v.as_object().begin()->second.as_string());
            c.kind = blob ? ColumnValue::Kind::Blob : ColumnValue::Kind::Text;
            if (blob) c.bytes_val.assign(bytes.begin(), bytes.end());
            else c.str_val = bytes;
        } else if (!v.is_null()) {
            c.kind = ColumnValue::Kind::Text;
            c.str_val = v.as_string();
        }
        out.emplace_back(name, std::move(c));
    }
    return out;
}

} // namespace petrelmesh
