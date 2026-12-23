#include "schema/row_key.hpp"
#include "schema/sql_name.hpp"

#include <algorithm>
#include <stdexcept>

namespace petrelmesh {

namespace {

enum : int { // RDB$FIELD_TYPE
    kSmallint = 7, kInteger = 8, kDate = 12, kTime = 13, kChar = 14, kBigint = 16, kBoolean = 23, kInt128 = 26,
    kTimestamp = 35, kVarchar = 37
};
constexpr int kIgnoresCase = 2, kIgnoresAccents = 4; // RDB$COLLATION_ATTRIBUTES
constexpr int kOctetsCharset = 1;
constexpr const char* kHex = "0123456789ABCDEF";

std::string octets(const std::string& value, int bytes) {
    return "CAST(" + value + " AS VARCHAR(" + std::to_string(bytes) + ") CHARACTER SET OCTETS)";
}

const ColumnMeta* find_column(const TableMeta& table, const std::string& name) {
    const std::string up = upper_ascii(name);
    for (const auto& c : table.columns) {
        if (upper_ascii(c.name) == up) return &c;
    }
    return nullptr;
}

} // namespace

RowKey::Part RowKey::make_part(const ColumnMeta& c) {
    Part p;
    p.column = c.name;
    const bool decimals = c.scale < 0 || c.sub_type > 0;
    auto exact = [&](const char* plain, int digits, int bytes) {
        p.type = decimals ? "NUMERIC(" + std::to_string(digits) + "," + std::to_string(-c.scale) + ")" : plain;
        p.bytes = bytes;
    };
    switch (c.field_type) {
        case kSmallint: exact("SMALLINT", 4, 8); break;
        case kInteger: exact("INTEGER", 9, 13); break;
        case kBigint: exact("BIGINT", 18, 22); break;
        case kInt128: exact("INT128", 38, 42); break;
        case kDate: p.type = "DATE"; p.bytes = 10; break;
        case kTime: p.type = "TIME"; p.bytes = 13; break;
        case kTimestamp: p.type = "TIMESTAMP"; p.bytes = 24; break;
        case kBoolean: p.type = "BOOLEAN"; p.bytes = 5; break;
        case kChar:
        case kVarchar:
            p.text = true;
            p.octets = c.charset_id == kOctetsCharset;
            p.charset = c.charset.empty() ? "NONE" : c.charset;
            p.ignore_case = (c.collation_flags & kIgnoresCase) != 0;
            if (p.ignore_case) p.accents = c.accents;
            p.bytes = c.length;
            p.chars = c.char_length > 0 ? c.char_length : c.length;
            p.type = "VARCHAR(" + std::to_string(p.chars) + ") CHARACTER SET " + p.charset;
            break;
        default: break; // rejected by problem()
    }
    return p;
}

RowKey::RowKey(const TableMeta& table, const std::vector<std::string>& columns) {
    for (const auto& name : columns) {
        const ColumnMeta* c = find_column(table, name);
        if (!c) throw std::runtime_error("La tabla " + table.name + " no tiene la columna de clave " + name);
        parts_.push_back(make_part(*c));
    }
}

std::string RowKey::problem(const TableMeta& table, const std::vector<std::string>& columns, int max_bytes) {
    if (columns.empty()) return "no tiene clave primaria";
    int total = static_cast<int>(columns.size()) - 1;
    for (const auto& name : columns) {
        const ColumnMeta* c = find_column(table, name);
        if (!c) return "falta la columna de clave " + name;
        if (c->nullable) return "la columna de clave " + name + " admite nulos";
        const Part p = make_part(*c);
        if (p.type.empty()) return "la columna de clave " + name + " es de un tipo que no puede identificar filas";
        if (p.text && (c->collation_flags & kIgnoresAccents) && p.accents.empty()) {
            return "la columna de clave " + name + " ignora acentos y no se pudo saber cuales";
        }
        total += p.text ? 2 * p.bytes : p.bytes; // escaping may double a text
    }
    auto listed = [&](const std::string& col) {
        return std::any_of(columns.begin(), columns.end(), [&](const std::string& c) { return upper_ascii(c) == upper_ascii(col); });
    };
    const bool unique = std::any_of(table.unique_keys.begin(), table.unique_keys.end(), [&](const std::vector<std::string>& key) {
        return std::all_of(key.begin(), key.end(), listed);
    });
    if (!unique) return "ningun indice unico garantiza que las columnas de clave no se repitan";
    if (total > max_bytes) {
        return "la clave puede ocupar " + std::to_string(total) + " bytes y el tamano de pagina de la base admite " +
               std::to_string(max_bytes);
    }
    return "";
}

int RowKey::max_bytes_for_page(int page_size) {
    if (page_size < 8192) return 780;
    if (page_size < 16384) return 1600;
    return 3200;
}

// REPLACE, TRIM and UPPER are safe here: no external function of ib_udf or fbudf can take their place.
std::string RowKey::part_sql(const Part& p, const std::string& value) {
    if (!p.text) return octets(value, p.bytes);
    std::string v = p.ignore_case ? "UPPER(" + value + ")" : value;
    if (!p.octets) v = "TRIM(TRAILING FROM " + v + ")";
    v = octets(v, p.bytes);
    auto hex = [](const std::string& bytes) {
        std::string out;
        for (unsigned char c : bytes) { out += kHex[c >> 4]; out += kHex[c & 15]; }
        return "x'" + out + "'";
    };
    for (const auto& [accented, plain] : p.accents) v = "REPLACE(" + v + ", " + hex(accented) + ", " + hex(plain) + ")";
    return "REPLACE(REPLACE(" + v + ", x'5C', x'5C73'), x'7C', x'5C70')";
}

std::string RowKey::sql(const std::string& prefix) const {
    std::string out;
    for (size_t i = 0; i < parts_.size(); ++i) {
        out += (i ? " || x'7C' || " : "") + part_sql(parts_[i], prefix + quote_name(parts_[i].column));
    }
    return out;
}

std::string RowKey::match_sql(const std::string& prefix) const {
    std::string out;
    for (size_t i = 0; i < parts_.size(); ++i) {
        const Part& p = parts_[i];
        out += (i ? " AND " : "") + prefix + quote_name(p.column) + " = ";
        // The bytes are taken as they are, not converted from the charset of the connection.
        out += p.text ? "CAST(" + octets("?", p.bytes) + " AS " + p.type + ")" : "?";
    }
    return out;
}

bool RowKey::folds() const {
    return std::any_of(parts_.begin(), parts_.end(), [](const Part& p) { return p.ignore_case; });
}

std::string RowKey::exact_sql() const {
    return match_sql() + (folds() ? " AND " + sql("") + " = ?" : "");
}

std::vector<std::string> RowKey::exact_params(const std::string& key) const {
    auto out = split(key);
    if (folds()) out.push_back(key);
    return out;
}

std::string RowKey::convert_sql(const RowKey& from, const std::string& from_none, const std::string& own_none) const {
    auto real = [](const Part& p, const std::string& none) { return p.charset == "NONE" && !none.empty() ? none : p.charset; };
    std::string out;
    for (size_t i = 0; i < parts_.size(); ++i) {
        const Part& to = parts_[i];
        const Part& f = from.parts_[i];
        std::string v;
        if (!f.text) {
            v = "CAST(? AS VARCHAR(" + std::to_string(f.bytes) + ") CHARACTER SET ASCII)";
        } else {
            v = "CAST(" + octets("?", f.bytes) + " AS VARCHAR(" + std::to_string(f.chars) + ") CHARACTER SET " + real(f, from_none) + ")";
            if (to.text && real(to, own_none) != real(f, from_none)) {
                v = "CAST(" + v + " AS VARCHAR(" + std::to_string(to.chars) + ") CHARACTER SET " + real(to, own_none) + ")";
            }
        }
        out += (i ? " || x'7C' || " : "") + part_sql(to, "CAST(" + v + " AS " + to.type + ")");
    }
    return out;
}

bool RowKey::same_format(const RowKey& other) const {
    return std::equal(parts_.begin(), parts_.end(), other.parts_.begin(), other.parts_.end(), [](const Part& a, const Part& b) {
        if (a.text != b.text) return false;
        if (!a.text) return a.type == b.type;
        return a.charset == b.charset && a.ignore_case == b.ignore_case && a.accents == b.accents && a.bytes == b.bytes;
    });
}

bool RowKey::same_equality(const RowKey& other) const {
    return std::equal(parts_.begin(), parts_.end(), other.parts_.begin(), other.parts_.end(), [](const Part& a, const Part& b) {
        return !a.text || !b.text || (a.ignore_case == b.ignore_case && a.accents.empty() == b.accents.empty());
    });
}

int RowKey::max_length() const {
    int total = static_cast<int>(parts_.size()) - 1;
    for (const auto& p : parts_) total += p.text ? 2 * p.bytes : p.bytes;
    return total;
}

std::vector<std::string> RowKey::split(const std::string& key) {
    std::vector<std::string> out(1);
    for (size_t i = 0; i < key.size(); ++i) {
        if (key[i] == '|') {
            out.emplace_back();
        } else if (key[i] == '\\' && i + 1 < key.size()) {
            out.back() += key[++i] == 'p' ? '|' : '\\';
        } else {
            out.back() += key[i];
        }
    }
    return out;
}

std::string RowKey::describe(const std::string& key) const {
    const auto values = split(key);
    std::string out;
    for (size_t i = 0; i < values.size(); ++i) {
        out += i ? ", " : "";
        out += (i < parts_.size() ? parts_[i].column : "?") + "=";
        if (i < parts_.size() && parts_[i].octets) {
            out += "x'";
            for (unsigned char c : values[i]) { out += kHex[c >> 4]; out += kHex[c & 15]; }
            out += "'";
        } else {
            out += values[i];
        }
    }
    return out;
}

} // namespace petrelmesh
