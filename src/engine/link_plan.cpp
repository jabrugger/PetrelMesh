#include "engine/link_plan.hpp"
#include "core/config.hpp"
#include "schema/capture.hpp"
#include "schema/control_schema.hpp"
#include "schema/sql_name.hpp"
#include "core/messages.hpp"

#include <algorithm>
#include <set>

namespace petrelmesh {

namespace {

bool contains(const std::vector<std::string>& v, const std::string& name) {
    return std::any_of(v.begin(), v.end(), [&](const std::string& x) { return upper_ascii(x) == upper_ascii(name); });
}

std::string join(const std::vector<std::string>& v, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) out += (i ? sep : "") + v[i];
    return out;
}

std::vector<std::string> quoted(const std::vector<std::string>& names) {
    std::vector<std::string> out;
    for (const auto& n : names) out.push_back(quote_name(n));
    return out;
}

void write_statements(TablePlan& t, const TableMeta& target_meta, const std::string& source_charset, const std::string& target_charset) {
    auto none = [](const std::string& cs) { return upper_ascii(cs) == "NONE" ? std::string() : upper_ascii(cs); };
    const std::string key = t.same_key ? "?" : t.target_key.convert_sql(t.source_key, none(source_charset), none(target_charset));
    t.load_sql = "INSERT INTO REPL_IN (N, T, K, OP, VER, NODE, BASE_VER, BASE_NODE, FORCED) VALUES (?, " +
                 std::to_string(t.target_number) + ", " + key + ", 'U', ?, ?, ?, ?, ?)";

    t.to_source_key_sql = "SELECT CAST(" + t.source_key.convert_sql(t.target_key, none(target_charset), none(source_charset)) +
                          " AS VARCHAR(" + std::to_string(t.source_key.max_length()) + ") CHARACTER SET OCTETS) FROM RDB$DATABASE";

    t.to_target_key_sql = "SELECT CAST(" + t.target_key.convert_sql(t.source_key, none(source_charset), none(target_charset)) +
                          " AS VARCHAR(" + std::to_string(t.target_key.max_length()) + ") CHARACTER SET OCTETS) FROM RDB$DATABASE";

    const std::string target = quote_name(t.target);
    const auto columns = quoted(t.target_columns);
    const std::string values = join(std::vector<std::string>(columns.size(), "?"), ", ");
    std::vector<std::string> keys;
    for (size_t i = 0; i < t.target_key.size(); ++i) keys.push_back(quote_name(t.target_key.column(i)));
    const bool always = std::any_of(t.target_columns.begin(), t.target_columns.end(), [&](const std::string& c) {
        const ColumnMeta* m = target_meta.find_column(c);
        return m && m->identity_always;
    });
    t.insert_sql = "INSERT INTO " + target + " (" + join(columns, ", ") + ")" + (always ? " OVERRIDING SYSTEM VALUE" : "") + " VALUES (" + values + ")";
    t.upsert_sql = "UPDATE OR " + t.insert_sql + " MATCHING (" + join(keys, ", ") + ")";
    t.delete_sql = "DELETE FROM " + target + " WHERE " + t.target_key.exact_sql();
    t.target_row_sql = "SELECT " + join(columns, ", ") + " FROM " + target + " WHERE " + t.target_key.exact_sql();

    // As many rows per round trip as fit in a message.
    t.rows_per_read = std::clamp<size_t>(48000 / static_cast<size_t>(t.source_key.max_length() + 16 * int(t.source_key.size())), 1, 50);
    const std::vector<std::string> conditions(t.rows_per_read, "(" + t.source_key.match_sql("T.") + ")");
    std::vector<std::string> read;
    for (const auto& c : quoted(t.source_columns)) read.push_back("T." + c);
    t.rows_sql = "SELECT " + t.source_key.sql("T.") + ", " + join(read, ", ") + " FROM " + quote_name(t.source) + " T WHERE " +
                 join(conditions, " OR ");
}

} // namespace

std::string node_charset(FbConnection& conn, const NodeConfig& node) {
    auto tx = conn.start_transaction(true);
    const auto rows = conn.prepare(*tx, "SELECT TRIM(RDB$CHARACTER_SET_NAME) FROM RDB$DATABASE")->fetch_all_raw(conn, *tx);
    tx->commit();
    const std::string own = rows.empty() || rows[0][0].is_null() ? "NONE" : upper_ascii(rows[0][0].str_val);
    return own == "NONE" ? upper_ascii(node.charset) : own;
}

std::map<int, int64_t> LinkPlan::scope() const {
    std::map<int, int64_t> out;
    for (const auto& t : tables) {
        std::vector<std::string> columns;
        for (size_t i = 0; i < t.source_columns.size(); ++i) columns.push_back(t.source_columns[i] + '\0' + t.target_columns[i]);
        std::sort(columns.begin(), columns.end());
        columns.push_back(t.target);
        columns.push_back(t.source_key.sql(""));
        columns.push_back(t.target_key.sql(""));
        uint64_t h = 14695981039346656037ull; // FNV-1a
        for (const auto& c : columns) {
            for (const char ch : c) h = (h ^ static_cast<unsigned char>(ch)) * 1099511628211ull;
            h = (h ^ 0xFF) * 1099511628211ull;
        }
        out[t.source_number] = static_cast<int64_t>(h);
    }
    return out;
}

LinkPlan LinkPlan::build(FbConnection& src, FbConnection& dst, const LinkConfig& link, const LinkConfig* reverse,
                         const std::string& source_charset, const std::string& target_charset,
                         const std::string& connection_charset) {
    LinkPlan plan;
    plan.charset = upper_ascii(connection_charset);
    plan.schema.load(src, dst, link);
    const auto& map = plan.schema;
    const auto source_tables = ControlSchema::tables(src), target_tables = ControlSchema::tables(dst);

    std::vector<std::string> configured;
    for (const auto& r : link.tables) configured.push_back(r.source_table);

    std::map<std::string, TablePlan> found; // by target table
    std::map<std::string, TableMeta> targets;
    for (const auto& [name, meta] : map.src_tables) {
        if (contains(link.exclude_tables, name) || (!configured.empty() && !contains(configured, name))) continue;
        TablePlan t;
        t.source = name;
        const auto target = std::find_if(map.dst_tables.begin(), map.dst_tables.end(), [&](const auto& d) {
            return upper_ascii(d.first) == upper_ascii(map.target_table_for(name));
        });
        auto reject = [&](const std::string& why) { plan.problems.emplace_back(name, why); };
        if (target == map.dst_tables.end()) { reject("it does not exist in the target"); continue; }
        t.target = target->first;
        if (reverse && policy_of(*reverse, t.target) == ConflictPolicy::OneWay) continue; // this node only receives it
        t.policy = policy_of(link, name);

        const auto source_key = map.src_pk_cols(name), target_key = map.dst_pk_cols(name);
        const int no_limit = 1 << 20; // the installer has already checked the length
        std::string why = RowKey::problem(meta, source_key, no_limit);
        if (why.empty()) why = RowKey::problem(target->second, target_key, no_limit);
        if (!why.empty()) { reject(why); continue; }
        t.source_key = RowKey(meta, source_key);
        t.target_key = RowKey(target->second, target_key);
        t.same_key = t.source_key.same_format(t.target_key);
        if (!t.source_key.same_equality(t.target_key)) {
            reject("only one of the nodes tells upper case or accents apart in its key");
            continue;
        }

        const auto s = source_tables.find(name), d = target_tables.find(t.target);
        if (s == source_tables.end() || d == target_tables.end()) {
            reject(s == source_tables.end() ? "the capture is not installed in the source" : "the capture is not installed in the target");
            continue;
        }
        if (s->second.key_format != Capture::key_format(t.source_key) || d->second.key_format != Capture::key_format(t.target_key)) {
            reject("the definition of its key changed: run petrelmesh init-db again");
            continue;
        }
        t.source_number = s->second.number;
        t.target_number = d->second.number;

        t.source_columns = map.src_select_cols(name);
        for (const auto& k : source_key) {
            if (!contains(t.source_columns, k)) t.source_columns.push_back(meta.find_column(k) ? k : upper_ascii(k));
        }
        t.target_columns = map.dst_cols_for(name, t.source_columns);
        t.can_reinsert = true;
        targets[t.target] = target->second;
        write_statements(t, target->second, source_charset, target_charset);
        found.emplace(t.target, std::move(t));
    }

    for (const auto& [name, meta] : map.dst_tables) {
        for (const auto& fk : meta.foreign_keys) {
            const auto parent = found.find(fk.ref_table_name);
            if (parent != found.end() && fk.delete_rule != "RESTRICT" && fk.delete_rule != "NO ACTION") parent->second.can_reinsert = false;
        }
    }
    for (const auto& name : topological_sort_tables(targets)) plan.tables.push_back(std::move(found.at(name)));
    std::map<std::string, size_t> position;
    for (size_t i = 0; i < plan.tables.size(); ++i) {
        position[plan.tables[i].target] = i;
        plan.by_source[plan.tables[i].source_number] = i;
        plan.by_target[plan.tables[i].target_number] = i;
    }
    for (auto& t : plan.tables) {
        for (const auto& fk : targets.at(t.target).foreign_keys) {
            const auto parent = position.find(fk.ref_table_name);
            if (parent == position.end()) continue;
            TablePlan::Parent p;
            p.table = parent->second;
            const TablePlan& pt = plan.tables[p.table];
            for (size_t i = 0; i < fk.columns.size(); ++i) {
                const auto col = std::find(t.target_columns.begin(), t.target_columns.end(), fk.columns[i]);
                const auto ref = std::find(pt.target_columns.begin(), pt.target_columns.end(), fk.ref_columns[i]);
                if (col == t.target_columns.end() || ref == pt.target_columns.end()) break;
                p.columns.push_back(static_cast<size_t>(col - t.target_columns.begin()));
                p.parent_columns.push_back(pt.source_columns[static_cast<size_t>(ref - pt.target_columns.begin())]);
            }
            if (p.columns.size() == fk.columns.size()) t.parents.push_back(std::move(p));
        }
    }
    return plan;
}

} // namespace petrelmesh
