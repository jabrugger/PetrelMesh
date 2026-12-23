#include "fb/fb_metadata.hpp"
#include "fb/fb_values.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>

namespace petrelmesh {

namespace {

std::string rtrim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
    return s;
}

std::string blob_or_str(const ColumnValue& v) {
    if (v.is_null()) return "";
    if (v.kind == ColumnValue::Kind::Blob) {
        return std::string(reinterpret_cast<const char*>(v.bytes_val.data()), v.bytes_val.size());
    }
    return rtrim(v.str_val);
}

void bind_single_varchar(FbStatement& stmt, const std::string& val, std::vector<unsigned char>& buf) {
    auto* master = FbLibrary::instance().master();
    auto* util = FbLibrary::instance().util();
    Firebird::ThrowStatusWrapper st(master->getStatus());
    auto* meta = stmt.input_meta();
    unsigned len = meta->getMessageLength(&st);
    buf.assign(std::max<unsigned>(len, 1u), 0);
    write_param_from_string(util, &st, meta, buf.data(), 0, val, false);
    st.dispose();
}

} // namespace

bool FbMetadataReader::table_exists(FbConnection& conn, const std::string& table_name) {
    auto tx = conn.start_transaction(true);
    auto stmt = conn.prepare(*tx,
        "SELECT COUNT(*) FROM RDB$RELATIONS WHERE TRIM(RDB$RELATION_NAME) = ?");
    std::vector<unsigned char> in_buf;
    bind_single_varchar(*stmt, table_name, in_buf);
    auto rows = stmt->fetch_all_raw(conn, *tx, in_buf.data());
    tx->commit();
    return !rows.empty() && !rows[0].empty() && rows[0][0].int_val > 0;
}

bool FbMetadataReader::generator_exists(FbConnection& conn, const std::string& gen_name) {
    auto tx = conn.start_transaction(true);
    auto stmt = conn.prepare(*tx,
        "SELECT COUNT(*) FROM RDB$GENERATORS WHERE TRIM(RDB$GENERATOR_NAME) = ?");
    std::vector<unsigned char> in_buf;
    bind_single_varchar(*stmt, gen_name, in_buf);
    auto rows = stmt->fetch_all_raw(conn, *tx, in_buf.data());
    tx->commit();
    return !rows.empty() && !rows[0].empty() && rows[0][0].int_val > 0;
}

std::vector<std::string> FbMetadataReader::list_user_tables(FbConnection& conn) {
    auto tx = conn.start_transaction(true);
    auto stmt = conn.prepare(*tx,
        "SELECT TRIM(RDB$RELATION_NAME) "
        "FROM RDB$RELATIONS "
        "WHERE COALESCE(RDB$SYSTEM_FLAG, 0) = 0 "
        "  AND RDB$VIEW_BLR IS NULL "
        "  AND TRIM(RDB$RELATION_NAME) NOT STARTING WITH 'REPL_' "
        "  AND TRIM(RDB$RELATION_NAME) NOT STARTING WITH 'RDB$RPL_' "
        "ORDER BY 1");
    auto rows = stmt->fetch_all_raw(conn, *tx);
    tx->commit();

    std::vector<std::string> out;
    out.reserve(rows.size());
    for (const auto& r : rows) {
        if (!r.empty() && !r[0].is_null()) out.push_back(rtrim(r[0].str_val));
    }
    return out;
}

namespace {

// Rows of a catalog query, for one table or for all of them.
void for_each_catalog_row(FbConnection& conn, FbTransaction& tx, const std::string& select, const std::string& table_column,
                          const std::string& order, const std::string& table_name,
                          const std::function<void(std::vector<ColumnValue>&)>& fn) {
    const std::string where = table_name.empty() ? "" : " AND " + table_column + " = ?";
    auto stmt = conn.prepare(tx, select + where + " ORDER BY " + order);
    std::vector<unsigned char> in_buf;
    if (!table_name.empty()) bind_single_varchar(*stmt, table_name, in_buf);
    stmt->for_each_row(conn, tx, table_name.empty() ? nullptr : in_buf.data(), fn);
}

// Which accented letters a collation takes for a plain one. It has to be asked: for some of them N and Ñ are the same
// letter and for others they are not. Capitals only, because keys are upper-cased first.
std::vector<std::pair<std::string, std::string>> read_accents(FbConnection& conn, FbTransaction& tx, const ColumnMeta& c, const std::string& collation) {
    std::vector<std::string> letters;
    if (c.charset == "UTF8") {
        for (int u = 0xC0; u < 0x180; ++u) letters.push_back({static_cast<char>(0xC0 | (u >> 6)), static_cast<char>(0x80 | (u & 0x3F))});
    } else if (c.length == c.char_length) {
        for (int b = 0x80; b < 0x100; ++b) letters.push_back({static_cast<char>(b)});
    } else {
        return {};
    }
    std::string hex;
    char two[3];
    for (const auto& l : letters) for (unsigned char b : l) { std::snprintf(two, sizeof(two), "%02X", b); hex += two; }
    const std::string width = std::to_string(letters[0].size()), type = "VARCHAR(1) CHARACTER SET " + c.charset;
    const std::string var = type + " COLLATE \"" + collation + "\"";
    // A byte that means nothing in the charset raises an error, and is not a letter.
    auto stmt = conn.prepare(tx,
        "EXECUTE BLOCK RETURNS (B VARCHAR(2) CHARACTER SET OCTETS, L VARCHAR(1) CHARACTER SET OCTETS) AS "
        "DECLARE C " + var + "; DECLARE P " + var + "; DECLARE I INTEGER = 0; DECLARE J INTEGER; "
        "BEGIN WHILE (I < " + std::to_string(letters.size()) + ") DO BEGIN "
        "B = SUBSTRING(x'" + hex + "' FROM I * " + width + " + 1 FOR " + width + "); I = I + 1; J = 1; "
        "BEGIN C = CAST(B AS " + type + "); "
        "IF (CAST(UPPER(C) AS VARCHAR(4) CHARACTER SET OCTETS) = B) THEN WHILE (J <= 26) DO BEGIN "
        "L = SUBSTRING('ABCDEFGHIJKLMNOPQRSTUVWXYZ' FROM J FOR 1); P = CAST(L AS " + type + "); "
        "IF (C = P) THEN BEGIN SUSPEND; J = 26; END J = J + 1; END "
        "WHEN ANY DO BEGIN END END END END");
    std::vector<std::pair<std::string, std::string>> out;
    for (auto& r : stmt->fetch_all_raw(conn, tx)) out.emplace_back(r[0].str_val, r[1].str_val);
    return out;
}

// A fixed number of queries, however many tables there are.
std::map<std::string, TableMeta> read_tables(FbConnection& conn, const std::string& table_name) {
    std::map<std::string, TableMeta> out;
    auto tx = conn.start_transaction(true);
    auto table_of = [&](const ColumnValue& v) -> TableMeta* {
        auto it = out.find(rtrim(v.str_val));
        return it == out.end() ? nullptr : &it->second;
    };

    std::map<std::pair<std::string, std::string>, std::string> collations; // those that ignore accents, by table and column
    for_each_catalog_row(conn, *tx,
        "SELECT rf.RDB$RELATION_NAME, rf.RDB$FIELD_NAME, "
        "  COALESCE(f.RDB$FIELD_TYPE, 0), COALESCE(f.RDB$FIELD_SUB_TYPE, 0), COALESCE(f.RDB$FIELD_LENGTH, 0), "
        "  COALESCE(f.RDB$FIELD_SCALE, 0), COALESCE(f.RDB$CHARACTER_SET_ID, 0), "
        "  COALESCE(rf.RDB$NULL_FLAG, f.RDB$NULL_FLAG, 0), CASE WHEN f.RDB$COMPUTED_BLR IS NOT NULL THEN 1 ELSE 0 END, "
        "  COALESCE(f.RDB$CHARACTER_LENGTH, 0), cs.RDB$CHARACTER_SET_NAME, COALESCE(co.RDB$COLLATION_ATTRIBUTES, 0), COALESCE(rf.RDB$IDENTITY_TYPE, 1), "
        "  co.RDB$COLLATION_NAME "
        "FROM RDB$RELATION_FIELDS rf "
        "JOIN RDB$RELATIONS r ON r.RDB$RELATION_NAME = rf.RDB$RELATION_NAME "
        "JOIN RDB$FIELDS f ON f.RDB$FIELD_NAME = rf.RDB$FIELD_SOURCE "
        "LEFT JOIN RDB$CHARACTER_SETS cs ON cs.RDB$CHARACTER_SET_ID = f.RDB$CHARACTER_SET_ID "
        "LEFT JOIN RDB$COLLATIONS co ON co.RDB$CHARACTER_SET_ID = f.RDB$CHARACTER_SET_ID "
        "  AND co.RDB$COLLATION_ID = COALESCE(rf.RDB$COLLATION_ID, f.RDB$COLLATION_ID, 0) "
        "WHERE COALESCE(r.RDB$SYSTEM_FLAG, 0) = 0 AND r.RDB$VIEW_BLR IS NULL "
        "  AND r.RDB$RELATION_NAME NOT STARTING WITH 'REPL_' AND r.RDB$RELATION_NAME NOT STARTING WITH 'RDB$RPL_'",
        "rf.RDB$RELATION_NAME", "rf.RDB$RELATION_NAME, rf.RDB$FIELD_POSITION", table_name,
        [&](std::vector<ColumnValue>& r) {
            TableMeta& meta = out[rtrim(r[0].str_val)];
            meta.name = rtrim(r[0].str_val);
            ColumnMeta c;
            c.name = rtrim(r[1].str_val);
            c.field_type = static_cast<int>(r[2].int_val);
            c.sub_type = static_cast<int>(r[3].int_val);
            c.length = static_cast<int>(r[4].int_val);
            c.scale = static_cast<int>(r[5].int_val);
            c.charset_id = static_cast<int>(r[6].int_val);
            c.nullable = r[7].int_val == 0;
            c.computed = r[8].int_val != 0;
            c.identity_always = r[12].int_val == 0;
            c.char_length = static_cast<int>(r[9].int_val);
            c.charset = rtrim(r[10].str_val);
            c.collation_flags = static_cast<int>(r[11].int_val);
            if (c.collation_flags & 4) collations[{meta.name, c.name}] = rtrim(r[13].str_val);
            meta.columns.push_back(std::move(c));
        });

    std::string last_index;
    for_each_catalog_row(conn, *tx,
        std::string("SELECT i.RDB$RELATION_NAME, i.RDB$INDEX_NAME, seg.RDB$FIELD_NAME, "
        "  CASE WHEN rc.RDB$CONSTRAINT_TYPE = 'PRIMARY KEY' THEN 1 ELSE 0 END "
        "FROM RDB$INDICES i "
        "JOIN RDB$INDEX_SEGMENTS seg ON seg.RDB$INDEX_NAME = i.RDB$INDEX_NAME "
        "LEFT JOIN RDB$RELATION_CONSTRAINTS rc ON rc.RDB$INDEX_NAME = i.RDB$INDEX_NAME "
        "WHERE i.RDB$UNIQUE_FLAG = 1 AND COALESCE(i.RDB$INDEX_INACTIVE, 0) = 0 AND i.RDB$EXPRESSION_BLR IS NULL")
        + (conn.engine_major() >= 5 ? " AND i.RDB$CONDITION_BLR IS NULL" : ""),
        "i.RDB$RELATION_NAME", "i.RDB$RELATION_NAME, i.RDB$INDEX_NAME, seg.RDB$FIELD_POSITION", table_name,
        [&](std::vector<ColumnValue>& r) {
            TableMeta* meta = table_of(r[0]);
            if (!meta) return;
            const std::string index = rtrim(r[1].str_val), column = rtrim(r[2].str_val);
            if (index != last_index) meta->unique_keys.emplace_back();
            last_index = index;
            meta->unique_keys.back().push_back(column);
            if (r[3].int_val) meta->pk_columns.push_back(column);
        });

    for_each_catalog_row(conn, *tx,
        "SELECT rc.RDB$RELATION_NAME, rc.RDB$CONSTRAINT_NAME, uq.RDB$RELATION_NAME, seg.RDB$FIELD_NAME, "
        "  useg.RDB$FIELD_NAME, ref.RDB$DELETE_RULE "
        "FROM RDB$RELATION_CONSTRAINTS rc "
        "JOIN RDB$REF_CONSTRAINTS ref ON ref.RDB$CONSTRAINT_NAME = rc.RDB$CONSTRAINT_NAME "
        "JOIN RDB$RELATION_CONSTRAINTS uq ON uq.RDB$CONSTRAINT_NAME = ref.RDB$CONST_NAME_UQ "
        "JOIN RDB$INDEX_SEGMENTS seg ON seg.RDB$INDEX_NAME = rc.RDB$INDEX_NAME "
        "JOIN RDB$INDEX_SEGMENTS useg ON useg.RDB$INDEX_NAME = uq.RDB$INDEX_NAME "
        "  AND useg.RDB$FIELD_POSITION = seg.RDB$FIELD_POSITION "
        "WHERE rc.RDB$CONSTRAINT_TYPE = 'FOREIGN KEY'",
        "rc.RDB$RELATION_NAME", "rc.RDB$RELATION_NAME, rc.RDB$CONSTRAINT_NAME, seg.RDB$FIELD_POSITION", table_name,
        [&](std::vector<ColumnValue>& r) {
            TableMeta* meta = table_of(r[0]);
            if (!meta) return;
            const std::string name = rtrim(r[1].str_val);
            if (meta->foreign_keys.empty() || meta->foreign_keys.back().constraint_name != name) {
                meta->foreign_keys.push_back({name, meta->name, rtrim(r[2].str_val), {}, {}, rtrim(r[5].str_val)});
            }
            meta->foreign_keys.back().columns.push_back(rtrim(r[3].str_val));
            meta->foreign_keys.back().ref_columns.push_back(rtrim(r[4].str_val));
        });

    std::map<std::pair<std::string, std::string>, std::vector<std::pair<std::string, std::string>>> asked; // by charset and collation
    for (auto& [name, meta] : out) {
        for (auto& c : meta.columns) {
            const auto collation = collations.find({name, c.name});
            if (collation == collations.end() || std::none_of(meta.unique_keys.begin(), meta.unique_keys.end(), [&](const auto& key) {
                    return std::find(key.begin(), key.end(), c.name) != key.end(); })) continue;
            const auto [known, first] = asked.try_emplace({c.charset, collation->second});
            if (first) {
                try {
                    known->second = read_accents(conn, *tx, c, collation->second);
                } catch (const FbError& ex) {
                    if (ex.is_network_error()) throw;
                    // Without the list the table is reported as one that cannot replicate.
                }
            }
            c.accents = known->second;
        }
    }
    tx->commit();

    for (auto& [name, meta] : out) {
        for (auto& c : meta.columns) {
            c.is_pk = std::find(meta.pk_columns.begin(), meta.pk_columns.end(), c.name) != meta.pk_columns.end();
        }
    }
    return out;
}

} // namespace

TableMeta FbMetadataReader::read_table_meta(FbConnection& conn, const std::string& table_name) {
    auto all = read_tables(conn, table_name);
    auto it = all.find(table_name);
    if (it != all.end()) return std::move(it->second);
    TableMeta none;
    none.name = table_name;
    return none;
}

std::map<std::string, TableMeta> FbMetadataReader::read_all_tables_meta(FbConnection& conn) {
    return read_tables(conn, "");
}

std::vector<TriggerInfo> FbMetadataReader::list_user_triggers(FbConnection& conn, const std::string& table_name) {
    auto tx = conn.start_transaction(true);
    std::string sql =
        "SELECT "
        "  TRIM(RDB$TRIGGER_NAME), "
        "  TRIM(RDB$RELATION_NAME), "
        "  COALESCE(RDB$TRIGGER_TYPE, 0), "
        "  COALESCE(RDB$TRIGGER_SEQUENCE, 0), "
        "  COALESCE(RDB$TRIGGER_INACTIVE, 0), "
        "  RDB$TRIGGER_SOURCE "
        "FROM RDB$TRIGGERS "
        "WHERE COALESCE(RDB$SYSTEM_FLAG, 0) = 0 "
        "  AND RDB$TRIGGER_SOURCE IS NOT NULL "
        "  AND TRIM(RDB$TRIGGER_NAME) NOT STARTING WITH 'REPL_' "
        "  AND TRIM(RDB$TRIGGER_NAME) NOT STARTING WITH 'R$' ";
    if (!table_name.empty()) {
        sql += " AND TRIM(RDB$RELATION_NAME) = ? ";
    }
    sql += "ORDER BY RDB$RELATION_NAME, RDB$TRIGGER_SEQUENCE, RDB$TRIGGER_NAME";

    auto stmt = conn.prepare(*tx, sql);
    std::vector<unsigned char> in_buf;
    if (!table_name.empty()) {
        bind_single_varchar(*stmt, table_name, in_buf);
    }
    auto rows = stmt->fetch_all_raw(conn, *tx, table_name.empty() ? nullptr : in_buf.data());
    tx->commit();

    std::vector<TriggerInfo> out;
    for (const auto& r : rows) {
        TriggerInfo ti;
        ti.name = rtrim(r[0].str_val);
        ti.table_name = rtrim(r[1].str_val);
        ti.type = static_cast<int>(r[2].int_val);
        ti.sequence = static_cast<int>(r[3].int_val);
        ti.inactive = (r[4].int_val != 0);
        ti.source = blob_or_str(r[5]);
        out.push_back(std::move(ti));
    }
    return out;
}

} // namespace petrelmesh
