#include "fb/fb_values.hpp"
#include "fb/fb_library.hpp"
#include "core/json.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace petrelmesh {

// Trailing blanks (CHAR padding) may be dropped to fit, as Firebird itself does. Losing any other
// character is data loss: fail (the row is owed, with the error) instead of truncating.
std::string fit_text_or_throw(const std::string& s, unsigned max_len, const char* what) {
    if (s.size() <= max_len) return s;
    size_t end = s.size();
    while (end > max_len && s[end - 1] == ' ') --end;
    if (end <= max_len) return s.substr(0, end);
    throw std::runtime_error(std::string("Value too long for destination ") + what + "(" + std::to_string(max_len) +
                             " bytes): " + std::to_string(s.size()) + " bytes would be truncated");
}

namespace {

int64_t pow10_i64(int n) {
    int64_t r = 1;
    for (int i = 0; i < n; ++i) r *= 10;
    return r;
}

const char* column_kind_name(ColumnValue::Kind k) {
    switch (k) {
        case ColumnValue::Kind::Null:        return "Null";
        case ColumnValue::Kind::Int64:       return "Int64";
        case ColumnValue::Kind::Int128:      return "Int128";
        case ColumnValue::Kind::Double:      return "Double";
        case ColumnValue::Kind::Boolean:     return "Boolean";
        case ColumnValue::Kind::Text:        return "Text";
        case ColumnValue::Kind::Date:        return "Date";
        case ColumnValue::Kind::Time:        return "Time";
        case ColumnValue::Kind::Timestamp:   return "Timestamp";
        case ColumnValue::Kind::TimeTz:      return "TimeTz";
        case ColumnValue::Kind::TimestampTz: return "TimestampTz";
        case ColumnValue::Kind::Dec16:       return "Dec16";
        case ColumnValue::Kind::Dec34:       return "Dec34";
        case ColumnValue::Kind::Blob:        return "Blob";
    }
    return "Unknown";
}

// Format scaled integer (where Firebird scale is <= 0, e.g. scale = -2 for NUMERIC(18,2))
std::string format_scaled_int(int64_t v, int scale) {
    if (scale >= 0) {
        return std::to_string(v);
    }
    int dec = -scale;
    bool neg = (v < 0);
    uint64_t uv = neg ? static_cast<uint64_t>(-(v + 1)) + 1ULL : static_cast<uint64_t>(v);
    std::string digits = std::to_string(uv);
    if (digits.size() <= static_cast<size_t>(dec)) {
        digits.insert(0, static_cast<size_t>(dec) + 1 - digits.size(), '0');
    }
    size_t dot_pos = digits.size() - static_cast<size_t>(dec);
    std::string out = (neg ? "-" : "") + digits.substr(0, dot_pos) + "." + digits.substr(dot_pos);
    return out;
}

int64_t parse_scaled_int(const std::string& s, int scale) {
    std::string t = s;
    auto is_ws = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!t.empty() && is_ws(static_cast<unsigned char>(t.front()))) t.erase(t.begin());
    while (!t.empty() && is_ws(static_cast<unsigned char>(t.back()))) t.pop_back();
    if (t.empty()) {
        throw std::invalid_argument("Empty integer/numeric value");
    }

    if (scale >= 0) {
        size_t pos = 0;
        int64_t v = std::stoll(t, &pos);
        if (pos != t.size()) {
            throw std::invalid_argument("Invalid integer literal: '" + s + "'");
        }
        return v;
    }

    int dec = -scale;
    if (dec > 18) {
        throw std::overflow_error("NUMERIC scale exceeds 18: " + std::to_string(dec));
    }

    bool neg = false;
    size_t i = 0;
    if (t[i] == '-') { neg = true; ++i; }
    else if (t[i] == '+') { ++i; }

    std::string int_part;
    std::string frac_part;
    bool seen_dot = false;
    size_t digit_count = 0;
    for (; i < t.size(); ++i) {
        char c = t[i];
        if (c == '.') {
            if (seen_dot) {
                throw std::invalid_argument("Invalid NUMERIC literal (multiple decimal points): '" + s + "'");
            }
            seen_dot = true;
        } else if (c >= '0' && c <= '9') {
            ++digit_count;
            if (seen_dot) frac_part.push_back(c);
            else int_part.push_back(c);
        } else {
            throw std::invalid_argument("Invalid character in NUMERIC literal: '" + s + "'");
        }
    }
    if (digit_count == 0) {
        throw std::invalid_argument("NUMERIC literal has no digits: '" + s + "'");
    }

    if (static_cast<int>(frac_part.size()) > dec) {
        for (size_t k = static_cast<size_t>(dec); k < frac_part.size(); ++k) {
            if (frac_part[k] != '0') {
                throw std::runtime_error("NUMERIC precision loss for literal '" + s + "' at scale " + std::to_string(dec));
            }
        }
        frac_part.resize(static_cast<size_t>(dec));
    }
    while (static_cast<int>(frac_part.size()) < dec) frac_part.push_back('0');

    uint64_t uiv = 0;
    for (char c : int_part) {
        uint64_t d = static_cast<uint64_t>(c - '0');
        if (uiv > (std::numeric_limits<uint64_t>::max() - d) / 10ULL) {
            throw std::overflow_error("NUMERIC integer overflow for literal: '" + s + "'");
        }
        uiv = uiv * 10ULL + d;
    }
    uint64_t ufv = 0;
    for (char c : frac_part) {
        ufv = ufv * 10ULL + static_cast<uint64_t>(c - '0');
    }

    uint64_t uf = static_cast<uint64_t>(pow10_i64(dec));
    if (uiv > (std::numeric_limits<uint64_t>::max() - ufv) / uf) {
        throw std::overflow_error("NUMERIC scaled overflow for literal: '" + s + "'");
    }
    uint64_t mag = uiv * uf + ufv;
    uint64_t max_mag = neg ? (static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL)
                           : static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    if (mag > max_mag) {
        throw std::overflow_error("NUMERIC overflow for literal: '" + s + "'");
    }
    if (neg) {
        if (mag == max_mag) return std::numeric_limits<int64_t>::min();
        return -static_cast<int64_t>(mag);
    }
    return static_cast<int64_t>(mag);
}

void parse_date_parts(const std::string& s, unsigned& y, unsigned& m, unsigned& d) {
    y = m = d = 0;
    if (std::sscanf(s.c_str(), "%u-%u-%u", &y, &m, &d) == 3) return;
    if (std::sscanf(s.c_str(), "%u.%u.%u", &d, &m, &y) == 3) return;
    if (std::sscanf(s.c_str(), "%u/%u/%u", &d, &m, &y) == 3) return;
    throw std::runtime_error("Invalid DATE literal: " + s);
}

void parse_time_parts(const std::string& s, unsigned& h, unsigned& mi, unsigned& sec, unsigned& frac) {
    h = mi = sec = frac = 0;
    char frac_buf[16]{};
    int n = std::sscanf(s.c_str(), "%u:%u:%u.%15[0-9]", &h, &mi, &sec, frac_buf);
    if (n < 3) {
        if (std::sscanf(s.c_str(), "%u:%u:%u", &h, &mi, &sec) < 2) {
            throw std::runtime_error("Invalid TIME literal: " + s);
        }
        return;
    }
    if (n == 4) {
        // Firebird ISC_TIME fractions are in 100-microsecond units (10000 per second = 4 decimal digits)
        std::string f = frac_buf;
        while (f.size() < 4) f.push_back('0');
        if (f.size() > 4) f.resize(4);
        frac = static_cast<unsigned>(std::stoul(f));
    }
}

void parse_timestamp_parts(const std::string& s,
                           unsigned& y, unsigned& m, unsigned& d,
                           unsigned& h, unsigned& mi, unsigned& sec, unsigned& frac) {
    auto sp = s.find_first_of(" T");
    if (sp == std::string::npos) {
        parse_date_parts(s, y, m, d);
        h = mi = sec = frac = 0;
        return;
    }
    parse_date_parts(s.substr(0, sp), y, m, d);
    parse_time_parts(s.substr(sp + 1), h, mi, sec, frac);
}

void split_time_and_tz(const std::string& s, std::string& out_time, std::string& out_tz) {
    std::string t = s;
    while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.erase(t.begin());
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
    auto sp = t.find(' ');
    if (sp == std::string::npos) {
        out_time = t;
        out_tz = "UTC";
        return;
    }
    out_time = t.substr(0, sp);
    out_tz = t.substr(sp + 1);
    while (!out_tz.empty() && (out_tz.front() == ' ' || out_tz.front() == '\t')) out_tz.erase(out_tz.begin());
    if (out_tz.empty()) out_tz = "UTC";
}

void split_timestamp_and_tz(const std::string& s, std::string& out_ts, std::string& out_tz) {
    std::string t = s;
    while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.erase(t.begin());
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
    auto sp1 = t.find_first_of(" T");
    if (sp1 == std::string::npos) {
        out_ts = t;
        out_tz = "UTC";
        return;
    }
    auto sp2 = t.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) {
        out_ts = t;
        out_tz = "UTC";
        return;
    }
    out_ts = t.substr(0, sp2);
    out_tz = t.substr(sp2 + 1);
    while (!out_tz.empty() && (out_tz.front() == ' ' || out_tz.front() == '\t')) out_tz.erase(out_tz.begin());
    if (out_tz.empty()) out_tz = "UTC";
}

} // namespace

ColumnValue read_message_value(
    Firebird::IUtil* util,
    Firebird::ThrowStatusWrapper* status,
    Firebird::IAttachment* att,
    Firebird::ITransaction* tx,
    Firebird::IMessageMetadata* meta,
    const unsigned char* buffer,
    unsigned idx)
{
    ColumnValue val;
    unsigned sql_type = meta->getType(status, idx) & ~1u;
    val.sql_type = static_cast<int>(sql_type);
    val.sub_type = meta->getSubType(status, idx);
    val.scale = meta->getScale(status, idx);

    unsigned null_off = meta->getNullOffset(status, idx);
    int16_t is_null = 0;
    std::memcpy(&is_null, buffer + null_off, sizeof(int16_t));
    if (is_null != 0) {
        val.kind = ColumnValue::Kind::Null;
        return val;
    }

    unsigned off = meta->getOffset(status, idx);
    unsigned len = meta->getLength(status, idx);
    const unsigned char* ptr = buffer + off;

    switch (sql_type) {
        case SQL_SHORT: {
            int16_t v = 0;
            std::memcpy(&v, ptr, sizeof(v));
            val.kind = ColumnValue::Kind::Int64;
            val.int_val = v;
            break;
        }
        case SQL_LONG: {
            int32_t v = 0;
            std::memcpy(&v, ptr, sizeof(v));
            val.kind = ColumnValue::Kind::Int64;
            val.int_val = v;
            break;
        }
        case SQL_INT64: {
            int64_t v = 0;
            std::memcpy(&v, ptr, sizeof(v));
            val.kind = ColumnValue::Kind::Int64;
            val.int_val = v;
            break;
        }
        case SQL_INT128: {
            val.kind = ColumnValue::Kind::Int128;
            std::memcpy(val.raw16.data(), ptr, 16);
            break;
        }
        case SQL_FLOAT: {
            float v = 0.0f;
            std::memcpy(&v, ptr, sizeof(v));
            val.kind = ColumnValue::Kind::Double;
            val.double_val = static_cast<double>(v);
            break;
        }
        case SQL_DOUBLE: {
            double v = 0.0;
            std::memcpy(&v, ptr, sizeof(v));
            val.kind = ColumnValue::Kind::Double;
            val.double_val = v;
            break;
        }
        case SQL_BOOLEAN: {
            uint8_t b = *ptr;
            val.kind = ColumnValue::Kind::Boolean;
            val.bool_val = (b != 0);
            break;
        }
        case SQL_TEXT: {
            val.kind = ColumnValue::Kind::Text;
            val.str_val.assign(reinterpret_cast<const char*>(ptr), len);
            break;
        }
        case SQL_VARYING: {
            uint16_t vlen = 0;
            std::memcpy(&vlen, ptr, sizeof(uint16_t));
            if (vlen > len) vlen = static_cast<uint16_t>(len);
            val.kind = ColumnValue::Kind::Text;
            val.str_val.assign(reinterpret_cast<const char*>(ptr + 2), vlen);
            break;
        }
        case SQL_TYPE_DATE: {
            ISC_DATE d = 0;
            std::memcpy(&d, ptr, sizeof(d));
            val.kind = ColumnValue::Kind::Date;
            util->decodeDate(d, &val.year, &val.month, &val.day);
            break;
        }
        case SQL_TYPE_TIME: {
            ISC_TIME t = 0;
            std::memcpy(&t, ptr, sizeof(t));
            val.kind = ColumnValue::Kind::Time;
            util->decodeTime(t, &val.hour, &val.minute, &val.second, &val.fractions);
            break;
        }
        case SQL_TIMESTAMP: {
            ISC_TIMESTAMP ts{};
            std::memcpy(&ts, ptr, sizeof(ts));
            val.kind = ColumnValue::Kind::Timestamp;
            util->decodeDate(ts.timestamp_date, &val.year, &val.month, &val.day);
            util->decodeTime(ts.timestamp_time, &val.hour, &val.minute, &val.second, &val.fractions);
            break;
        }
        case SQL_TIME_TZ:
        case SQL_TIME_TZ_EX: {
            ISC_TIME_TZ ttz{};
            std::memcpy(&ttz, ptr, sizeof(ttz));
            val.kind = ColumnValue::Kind::TimeTz;
            util->decodeTime(ttz.utc_time, &val.hour, &val.minute, &val.second, &val.fractions);
            val.tz_id = ttz.time_zone;
            break;
        }
        case SQL_TIMESTAMP_TZ:
        case SQL_TIMESTAMP_TZ_EX: {
            ISC_TIMESTAMP_TZ tstz{};
            std::memcpy(&tstz, ptr, sizeof(tstz));
            val.kind = ColumnValue::Kind::TimestampTz;
            util->decodeDate(tstz.utc_timestamp.timestamp_date, &val.year, &val.month, &val.day);
            util->decodeTime(tstz.utc_timestamp.timestamp_time, &val.hour, &val.minute, &val.second, &val.fractions);
            val.tz_id = tstz.time_zone;
            break;
        }
        case SQL_DEC16: {
            val.kind = ColumnValue::Kind::Dec16;
            std::memcpy(val.raw16.data(), ptr, 8);
            break;
        }
        case SQL_DEC34: {
            val.kind = ColumnValue::Kind::Dec34;
            std::memcpy(val.raw16.data(), ptr, 16);
            break;
        }
        case SQL_BLOB: {
            val.kind = ColumnValue::Kind::Blob;
            ISC_QUAD blob_id{};
            std::memcpy(&blob_id, ptr, sizeof(blob_id));
            if (att && tx) {
                const unsigned char text_read_bpb[] = {
                    isc_bpb_version1,
                    isc_bpb_source_type, 1, 1,
                    isc_bpb_target_type, 1, 1,
                    isc_bpb_target_interp, 2, 127, 0
                };
                const unsigned bpb_len = (val.sub_type == 1) ? static_cast<unsigned>(sizeof(text_read_bpb)) : 0u;
                const unsigned char* bpb_ptr = (val.sub_type == 1) ? text_read_bpb : nullptr;
                Firebird::IBlob* blob = att->openBlob(status, tx, &blob_id, bpb_len, bpb_ptr);
                try {
                    unsigned char seg[16384];
                    unsigned seg_len = 0;
                    while (true) {
                        int st = blob->getSegment(status, sizeof(seg), seg, &seg_len);
                        if (seg_len > 0) {
                            val.bytes_val.insert(val.bytes_val.end(), seg, seg + seg_len);
                        }
                        if (st == Firebird::IStatus::RESULT_NO_DATA) break;
                        if (st != Firebird::IStatus::RESULT_OK && st != Firebird::IStatus::RESULT_SEGMENT) break;
                    }
                    blob->close(status);
                } catch (...) {
                    blob->release();
                    throw;
                }
            }
            break;
        }
        default: {
            throw std::runtime_error("Unsupported Firebird SQL type: " + std::to_string(sql_type));
        }
    }
    return val;
}

void write_message_value(
    Firebird::IUtil* util,
    Firebird::ThrowStatusWrapper* status,
    Firebird::IAttachment* att,
    Firebird::ITransaction* tx,
    Firebird::IMessageMetadata* meta,
    unsigned char* buffer,
    unsigned idx,
    const ColumnValue& val)
{
    unsigned null_off = meta->getNullOffset(status, idx);
    if (val.is_null()) {
        int16_t is_null = -1;
        std::memcpy(buffer + null_off, &is_null, sizeof(is_null));
        return;
    }
    int16_t not_null = 0;
    std::memcpy(buffer + null_off, &not_null, sizeof(not_null));

    unsigned sql_type = meta->getType(status, idx) & ~1u;
    unsigned off = meta->getOffset(status, idx);
    unsigned len = meta->getLength(status, idx);
    int dst_scale = meta->getScale(status, idx);
    unsigned char* ptr = buffer + off;

    auto rescale_i64 = [&](int64_t v, int src_scale) -> int64_t {
        if (src_scale == dst_scale) return v;
        if (src_scale > dst_scale) {
            if (src_scale - dst_scale > 18) throw std::runtime_error("NUMERIC rescale overflow");
            const int64_t f = pow10_i64(src_scale - dst_scale);
            if (v > std::numeric_limits<int64_t>::max() / f || v < std::numeric_limits<int64_t>::min() / f) {
                throw std::runtime_error("NUMERIC rescale overflow converting value");
            }
            return v * f;
        }
        // Destination has fewer decimals: refuse to silently drop non-zero digits.
        if (dst_scale - src_scale > 18) throw std::runtime_error("NUMERIC rescale precision loss");
        const int64_t d = pow10_i64(dst_scale - src_scale);
        if (v % d != 0) {
            throw std::runtime_error("NUMERIC precision loss: destination scale " + std::to_string(-dst_scale) +
                                     " is smaller than source scale " + std::to_string(-src_scale));
        }
        return v / d;
    };

    auto to_scaled_i64 = [&]() -> int64_t {
        if (val.kind == ColumnValue::Kind::Int64) return rescale_i64(val.int_val, val.scale);
        if (val.kind == ColumnValue::Kind::Text) return parse_scaled_int(val.str_val, dst_scale);
        if (val.kind == ColumnValue::Kind::Double) {
            return static_cast<int64_t>(std::llround(val.double_val * pow10_i64(dst_scale < 0 ? -dst_scale : 0)));
        }
        if (val.kind == ColumnValue::Kind::Boolean) return val.bool_val ? 1 : 0;
        throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to integer");
    };

    if (val.kind == ColumnValue::Kind::Text) {
        switch (sql_type) { // types whose text only the parser of parameters understands
            case SQL_TYPE_DATE: case SQL_TYPE_TIME: case SQL_TIMESTAMP: case SQL_INT128: case SQL_DEC16: case SQL_DEC34:
                write_param_from_string(util, status, meta, buffer, idx, val.str_val, false);
                return;
            default: break;
        }
    }

    switch (sql_type) {
        case SQL_SHORT: {
            int64_t raw = to_scaled_i64();
            if (raw < std::numeric_limits<int16_t>::min() || raw > std::numeric_limits<int16_t>::max()) {
                throw std::runtime_error("Integer overflow converting value to SMALLINT: " + std::to_string(raw));
            }
            int16_t v = static_cast<int16_t>(raw);
            std::memcpy(ptr, &v, sizeof(v));
            break;
        }
        case SQL_LONG: {
            int64_t raw = to_scaled_i64();
            if (raw < std::numeric_limits<int32_t>::min() || raw > std::numeric_limits<int32_t>::max()) {
                throw std::runtime_error("Integer overflow converting value to INTEGER: " + std::to_string(raw));
            }
            int32_t v = static_cast<int32_t>(raw);
            std::memcpy(ptr, &v, sizeof(v));
            break;
        }
        case SQL_INT64: {
            int64_t iv = to_scaled_i64();
            std::memcpy(ptr, &iv, sizeof(iv));
            break;
        }
        case SQL_INT128: {
            if (val.kind != ColumnValue::Kind::Int128) {
                throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to INT128");
            }
            std::memcpy(ptr, val.raw16.data(), 16);
            break;
        }
        case SQL_FLOAT: {
            double dv = 0.0;
            if (val.kind == ColumnValue::Kind::Double) dv = val.double_val;
            else if (val.kind == ColumnValue::Kind::Int64) {
                dv = static_cast<double>(val.int_val) / static_cast<double>(pow10_i64(val.scale < 0 ? -val.scale : 0));
            } else if (val.kind == ColumnValue::Kind::Text) {
                dv = std::stod(val.str_val);
            } else {
                throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to FLOAT");
            }
            float v = static_cast<float>(dv);
            std::memcpy(ptr, &v, sizeof(v));
            break;
        }
        case SQL_DOUBLE: {
            double v = 0.0;
            if (val.kind == ColumnValue::Kind::Double) v = val.double_val;
            else if (val.kind == ColumnValue::Kind::Int64) {
                v = static_cast<double>(val.int_val) / static_cast<double>(pow10_i64(val.scale < 0 ? -val.scale : 0));
            } else if (val.kind == ColumnValue::Kind::Text) {
                v = std::stod(val.str_val);
            } else {
                throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to DOUBLE");
            }
            std::memcpy(ptr, &v, sizeof(v));
            break;
        }
        case SQL_BOOLEAN: {
            bool bval = false;
            if (val.kind == ColumnValue::Kind::Boolean) {
                bval = val.bool_val;
            } else if (val.kind == ColumnValue::Kind::Int64) {
                bval = (val.int_val != 0);
            } else if (val.kind == ColumnValue::Kind::Text) {
                std::string s = val.str_val;
                while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
                while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
                for (auto& ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                if (s == "1" || s == "TRUE" || s == "T" || s == "Y") bval = true;
                else if (s == "0" || s == "FALSE" || s == "F" || s == "N") bval = false;
                else throw std::runtime_error("Invalid boolean text value: '" + val.str_val + "'");
            } else {
                throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to BOOLEAN");
            }
            *ptr = bval ? 1 : 0;
            break;
        }
        case SQL_TEXT: {
            std::string s = (val.kind == ColumnValue::Kind::Text) ? val.str_val : value_to_pk_string(val);
            s = fit_text_or_throw(s, len, "CHAR");
            std::memset(ptr, ' ', len);
            size_t copy_n = std::min<size_t>(s.size(), len);
            if (copy_n > 0) std::memcpy(ptr, s.data(), copy_n);
            break;
        }
        case SQL_VARYING: {
            std::string s = (val.kind == ColumnValue::Kind::Text) ? val.str_val : value_to_pk_string(val);
            s = fit_text_or_throw(s, len, "VARCHAR");
            uint16_t vlen = static_cast<uint16_t>(std::min<size_t>(s.size(), len));
            std::memcpy(ptr, &vlen, sizeof(uint16_t));
            if (vlen > 0) std::memcpy(ptr + 2, s.data(), vlen);
            break;
        }
        case SQL_TYPE_DATE: {
            if (val.kind != ColumnValue::Kind::Date &&
                val.kind != ColumnValue::Kind::Timestamp &&
                val.kind != ColumnValue::Kind::TimestampTz) {
                throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to DATE");
            }
            ISC_DATE d = util->encodeDate(val.year, val.month, val.day);
            std::memcpy(ptr, &d, sizeof(d));
            break;
        }
        case SQL_TYPE_TIME: {
            if (val.kind != ColumnValue::Kind::Time &&
                val.kind != ColumnValue::Kind::TimeTz &&
                val.kind != ColumnValue::Kind::Timestamp &&
                val.kind != ColumnValue::Kind::TimestampTz) {
                throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to TIME");
            }
            ISC_TIME t = util->encodeTime(val.hour, val.minute, val.second, val.fractions);
            std::memcpy(ptr, &t, sizeof(t));
            break;
        }
        case SQL_TIMESTAMP: {
            if (val.kind != ColumnValue::Kind::Timestamp &&
                val.kind != ColumnValue::Kind::TimestampTz &&
                val.kind != ColumnValue::Kind::Date) {
                throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to TIMESTAMP");
            }
            ISC_TIMESTAMP ts{};
            ts.timestamp_date = util->encodeDate(val.year, val.month, val.day);
            ts.timestamp_time = util->encodeTime(val.hour, val.minute, val.second, val.fractions);
            std::memcpy(ptr, &ts, sizeof(ts));
            break;
        }
        case SQL_TIME_TZ:
        case SQL_TIME_TZ_EX: {
            if (val.kind != ColumnValue::Kind::TimeTz &&
                val.kind != ColumnValue::Kind::Time &&
                val.kind != ColumnValue::Kind::TimestampTz) {
                throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to TIME WITH TIME ZONE");
            }
            ISC_TIME_TZ ttz{};
            ttz.utc_time = util->encodeTime(val.hour, val.minute, val.second, val.fractions);
            ttz.time_zone = val.tz_id;
            std::memcpy(ptr, &ttz, sizeof(ttz));
            break;
        }
        case SQL_TIMESTAMP_TZ:
        case SQL_TIMESTAMP_TZ_EX: {
            if (val.kind != ColumnValue::Kind::TimestampTz &&
                val.kind != ColumnValue::Kind::Timestamp) {
                throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to TIMESTAMP WITH TIME ZONE");
            }
            ISC_TIMESTAMP_TZ tstz{};
            tstz.utc_timestamp.timestamp_date = util->encodeDate(val.year, val.month, val.day);
            tstz.utc_timestamp.timestamp_time = util->encodeTime(val.hour, val.minute, val.second, val.fractions);
            tstz.time_zone = val.tz_id;
            std::memcpy(ptr, &tstz, sizeof(tstz));
            break;
        }
        case SQL_DEC16: {
            if (val.kind != ColumnValue::Kind::Dec16) {
                throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to DECFLOAT(16)");
            }
            std::memcpy(ptr, val.raw16.data(), 8);
            break;
        }
        case SQL_DEC34: {
            if (val.kind != ColumnValue::Kind::Dec34) {
                throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to DECFLOAT(34)");
            }
            std::memcpy(ptr, val.raw16.data(), 16);
            break;
        }
        case SQL_BLOB: {
            ISC_QUAD blob_id{};
            if (att && tx) {
                int dst_sub = meta->getSubType(status, idx);
                const uint8_t* payload_ptr = nullptr;
                size_t payload_size = 0;
                if (val.kind == ColumnValue::Kind::Blob) {
                    payload_ptr = val.bytes_val.data();
                    payload_size = val.bytes_val.size();
                } else if (val.kind == ColumnValue::Kind::Text && dst_sub == 1) {
                    payload_ptr = reinterpret_cast<const uint8_t*>(val.str_val.data());
                    payload_size = val.str_val.size();
                } else {
                    throw std::runtime_error("Incompatible column conversion from " + std::string(column_kind_name(val.kind)) + " to BLOB");
                }
                const unsigned char text_write_bpb[] = {
                    isc_bpb_version1,
                    isc_bpb_source_type, 1, 1,
                    isc_bpb_source_interp, 2, 127, 0,
                    isc_bpb_target_type, 1, 1
                };
                const unsigned bpb_len = (dst_sub == 1) ? static_cast<unsigned>(sizeof(text_write_bpb)) : 0u;
                const unsigned char* bpb_ptr = (dst_sub == 1) ? text_write_bpb : nullptr;
                Firebird::IBlob* blob = att->createBlob(status, tx, &blob_id, bpb_len, bpb_ptr);
                try {
                    size_t pos = 0;
                    while (pos < payload_size) {
                        unsigned chunk = static_cast<unsigned>(std::min<size_t>(32768, payload_size - pos));
                        blob->putSegment(status, chunk, payload_ptr + pos);
                        pos += chunk;
                    }
                    blob->close(status);
                } catch (...) {
                    blob->release();
                    throw;
                }
            }
            std::memcpy(ptr, &blob_id, sizeof(blob_id));
            break;
        }
        default:
            throw std::runtime_error("Unsupported destination Firebird SQL type: " + std::to_string(sql_type));
    }
}

void write_param_from_string(
    Firebird::IUtil* util,
    Firebird::ThrowStatusWrapper* status,
    Firebird::IMessageMetadata* meta,
    unsigned char* buffer,
    unsigned idx,
    const std::string& text,
    bool is_null)
{
    unsigned null_off = meta->getNullOffset(status, idx);
    if (is_null) {
        int16_t nv = -1;
        std::memcpy(buffer + null_off, &nv, sizeof(nv));
        return;
    }
    int16_t nn = 0;
    std::memcpy(buffer + null_off, &nn, sizeof(nn));

    unsigned sql_type = meta->getType(status, idx) & ~1u;
    unsigned off = meta->getOffset(status, idx);
    unsigned len = meta->getLength(status, idx);
    int scale = meta->getScale(status, idx);
    unsigned char* ptr = buffer + off;

    switch (sql_type) {
        case SQL_SHORT: {
            int64_t val64 = parse_scaled_int(text, scale);
            if (val64 < std::numeric_limits<int16_t>::min() || val64 > std::numeric_limits<int16_t>::max()) {
                throw std::overflow_error("SQL_SHORT overflow for value '" + text + "'");
            }
            int16_t v = static_cast<int16_t>(val64);
            std::memcpy(ptr, &v, sizeof(v));
            break;
        }
        case SQL_LONG: {
            int64_t val64 = parse_scaled_int(text, scale);
            if (val64 < std::numeric_limits<int32_t>::min() || val64 > std::numeric_limits<int32_t>::max()) {
                throw std::overflow_error("SQL_LONG overflow for value '" + text + "'");
            }
            int32_t v = static_cast<int32_t>(val64);
            std::memcpy(ptr, &v, sizeof(v));
            break;
        }
        case SQL_INT64: {
            int64_t v = parse_scaled_int(text, scale);
            std::memcpy(ptr, &v, sizeof(v));
            break;
        }
        case SQL_FLOAT: {
            float v = std::stof(text);
            std::memcpy(ptr, &v, sizeof(v));
            break;
        }
        case SQL_DOUBLE: {
            double v = std::stod(text);
            std::memcpy(ptr, &v, sizeof(v));
            break;
        }
        case SQL_BOOLEAN: {
            std::string bt = text;
            while (!bt.empty() && std::isspace(static_cast<unsigned char>(bt.front()))) bt.erase(bt.begin());
            while (!bt.empty() && std::isspace(static_cast<unsigned char>(bt.back()))) bt.pop_back();
            for (auto& ch : bt) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            if (bt == "1" || bt == "TRUE" || bt == "T" || bt == "Y") *ptr = 1;
            else if (bt == "0" || bt == "FALSE" || bt == "F" || bt == "N") *ptr = 0;
            else throw std::invalid_argument("Invalid boolean parameter value: '" + text + "'");
            break;
        }
        case SQL_TEXT: {
            const std::string fitted = fit_text_or_throw(text, len, "CHAR");
            std::memset(ptr, ' ', len);
            size_t copy_n = std::min<size_t>(fitted.size(), len);
            if (copy_n > 0) std::memcpy(ptr, fitted.data(), copy_n);
            break;
        }
        case SQL_VARYING: {
            const std::string fitted = fit_text_or_throw(text, len, "VARCHAR");
            uint16_t vlen = static_cast<uint16_t>(std::min<size_t>(fitted.size(), len));
            std::memcpy(ptr, &vlen, sizeof(uint16_t));
            if (vlen > 0) std::memcpy(ptr + 2, fitted.data(), vlen);
            break;
        }
        case SQL_TYPE_DATE: {
            unsigned y, m, d;
            parse_date_parts(text, y, m, d);
            ISC_DATE dv = util->encodeDate(y, m, d);
            std::memcpy(ptr, &dv, sizeof(dv));
            break;
        }
        case SQL_TYPE_TIME: {
            unsigned h, mi, sec, frac;
            parse_time_parts(text, h, mi, sec, frac);
            ISC_TIME tv = util->encodeTime(h, mi, sec, frac);
            std::memcpy(ptr, &tv, sizeof(tv));
            break;
        }
        case SQL_TIMESTAMP: {
            unsigned y, m, d, h, mi, sec, frac;
            parse_timestamp_parts(text, y, m, d, h, mi, sec, frac);
            ISC_TIMESTAMP ts{};
            ts.timestamp_date = util->encodeDate(y, m, d);
            ts.timestamp_time = util->encodeTime(h, mi, sec, frac);
            std::memcpy(ptr, &ts, sizeof(ts));
            break;
        }
        case SQL_INT128: {
            FB_I128 v128{};
            util->getInt128(status)->fromString(status, scale, text.c_str(), &v128);
            std::memcpy(ptr, &v128, sizeof(v128));
            break;
        }
        case SQL_DEC16: {
            FB_DEC16 d16{};
            util->getDecFloat16(status)->fromString(status, text.c_str(), &d16);
            std::memcpy(ptr, &d16, sizeof(d16));
            break;
        }
        case SQL_DEC34: {
            FB_DEC34 d34{};
            util->getDecFloat34(status)->fromString(status, text.c_str(), &d34);
            std::memcpy(ptr, &d34, sizeof(d34));
            break;
        }
        case SQL_TIME_TZ:
        case SQL_TIME_TZ_EX: {
            std::string tpart, tz;
            split_time_and_tz(text, tpart, tz);
            unsigned h, mi, sec, frac;
            parse_time_parts(tpart, h, mi, sec, frac);
            ISC_TIME_TZ ttz{};
            util->encodeTimeTz(status, &ttz, h, mi, sec, frac, tz.c_str());
            std::memcpy(ptr, &ttz, sizeof(ttz));
            break;
        }
        case SQL_TIMESTAMP_TZ:
        case SQL_TIMESTAMP_TZ_EX: {
            std::string tspart, tz;
            split_timestamp_and_tz(text, tspart, tz);
            unsigned y, m, d, h, mi, sec, frac;
            parse_timestamp_parts(tspart, y, m, d, h, mi, sec, frac);
            ISC_TIMESTAMP_TZ tstz{};
            util->encodeTimeStampTz(status, &tstz, y, m, d, h, mi, sec, frac, tz.c_str());
            std::memcpy(ptr, &tstz, sizeof(tstz));
            break;
        }
        default: {
            // Fall back to string binding if unexpected type
            throw std::runtime_error("Unsupported PK parameter SQL type: " + std::to_string(sql_type));
        }
    }
}

std::vector<std::pair<std::string, std::string>> parse_pk_json(
    const std::string& pk_json,
    const std::vector<std::string>& pk_columns)
{
    auto root = JsonValue::parse(pk_json);
    if (!root.is_object()) {
        throw std::runtime_error("PK_JSON is not a JSON object: " + pk_json);
    }
    std::vector<std::pair<std::string, std::string>> result;
    result.reserve(pk_columns.size());
    for (const auto& col : pk_columns) {
        const JsonValue* v = root.find(col);
        if (!v) {
            throw std::runtime_error("PK_JSON missing column '" + col + "' in: " + pk_json);
        }
        result.emplace_back(col, v->as_string_or());
    }
    return result;
}

std::string value_to_pk_string(const ColumnValue& val) {
    char buf[96];
    switch (val.kind) {
        case ColumnValue::Kind::Null: return "";
        case ColumnValue::Kind::Int64: return format_scaled_int(val.int_val, val.scale);
        case ColumnValue::Kind::Double: {
            std::snprintf(buf, sizeof(buf), "%.15g", val.double_val);
            return buf;
        }
        case ColumnValue::Kind::Boolean: return val.bool_val ? "1" : "0";
        case ColumnValue::Kind::Text: {
            // Trim trailing spaces when converting CHAR/VARCHAR to PK lookup key
            std::string s = val.str_val;
            if (val.sql_type == SQL_TEXT) {
                while (!s.empty() && s.back() == ' ') s.pop_back();
            }
            return s;
        }
        case ColumnValue::Kind::Date: {
            std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u", val.year, val.month, val.day);
            return buf;
        }
        case ColumnValue::Kind::Time:
        case ColumnValue::Kind::TimeTz: {
            std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u.%04u", val.hour, val.minute, val.second, val.fractions);
            return buf;
        }
        case ColumnValue::Kind::Timestamp:
        case ColumnValue::Kind::TimestampTz: {
            std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%04u",
                          val.year, val.month, val.day, val.hour, val.minute, val.second, val.fractions);
            return buf;
        }
        case ColumnValue::Kind::Int128: {
            if (FbLibrary::instance().is_loaded()) {
                auto* master = FbLibrary::instance().master();
                auto* util = FbLibrary::instance().util();
                Firebird::ThrowStatusWrapper st(master->getStatus());
                try {
                    FB_I128 v{};
                    std::memcpy(&v, val.raw16.data(), sizeof(v));
                    char sbuf[64]{};
                    util->getInt128(&st)->toString(&st, &v, val.scale, sizeof(sbuf), sbuf);
                    st.dispose();
                    return sbuf;
                } catch (...) {
                    st.dispose();
                }
            }
            return "";
        }
        case ColumnValue::Kind::Dec16: {
            if (FbLibrary::instance().is_loaded()) {
                auto* master = FbLibrary::instance().master();
                auto* util = FbLibrary::instance().util();
                Firebird::ThrowStatusWrapper st(master->getStatus());
                try {
                    FB_DEC16 v{};
                    std::memcpy(&v, val.raw16.data(), sizeof(v));
                    char sbuf[48]{};
                    util->getDecFloat16(&st)->toString(&st, &v, sizeof(sbuf), sbuf);
                    st.dispose();
                    return sbuf;
                } catch (...) {
                    st.dispose();
                }
            }
            return "";
        }
        case ColumnValue::Kind::Dec34: {
            if (FbLibrary::instance().is_loaded()) {
                auto* master = FbLibrary::instance().master();
                auto* util = FbLibrary::instance().util();
                Firebird::ThrowStatusWrapper st(master->getStatus());
                try {
                    FB_DEC34 v{};
                    std::memcpy(&v, val.raw16.data(), sizeof(v));
                    char sbuf[64]{};
                    util->getDecFloat34(&st)->toString(&st, &v, sizeof(sbuf), sbuf);
                    st.dispose();
                    return sbuf;
                } catch (...) {
                    st.dispose();
                }
            }
            return "";
        }
        default:
            return "";
    }
}

} // namespace petrelmesh
